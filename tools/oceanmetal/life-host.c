/*
 * Long-run host check (run by check.sh): a compositor's lifetime of frames
 * through the import cache and the usage table (omlife.c) and the command
 * buffer scheduler (m10core.c), against a mock /dev/oceangpu that enforces the
 * kernel's limits (docs/gpu-uapi.md): 256 handles and 128 MB of allocations
 * shared with another client whose use wanders and spikes, surface imports in
 * a 768 MB VA window of at most 256 ranges (4 KB guard each), deferred frees
 * (a freed handle goes at once, its memory / VA only once the GPU retired
 * every submit queued before the free), in-order GPU, injected hangs whose
 * recovery aborts every unfinished submit, and now and then a dead descriptor
 * (re-open: every handle gone, handle numbers reused).
 *
 * Each frame is CoreAnimation-like: a swap surface as render target (a new
 * IOSurface most frames, ids reused as IOSurfaceRoot does once a surface is
 * gone, sometimes one of the last three again), a few layer surfaces sampled
 * (some through textures CA keeps, some wrapped anew each frame, two-plane
 * ones as two textures), layers replaced at random (churn), memory warnings,
 * a GPU that sometimes falls behind for a while (the queue bound,
 * OM_MAX_QUEUED). Checked, every frame or at the end:
 *   - the kernel never sees a free of a handle that is not ours and live, nor
 *     a submit listing one (stale, freed, another open's);
 *   - a surface is never imported while dead, and a surface the cache holds
 *     stays alive under its id (ids are reused once a surface is gone), so
 *     the id never names two surfaces;
 *   - imports never fail while the demand fits the limits (the idle ones are
 *     given back under pressure), and no frame loses a texture except when
 *     the other client really holds (nearly) everything;
 *   - the idle set stays within its count / byte caps, an idle import whose
 *     surface nobody else holds is gone after the next commit, and none is
 *     older than its age limit; our handles <= the surfaces live textures use
 *     + the idle cap + our allocations;
 *   - the usage table matches the mock kernel's count of our handles / bytes;
 *   - the queue never holds more than OM_MAX_QUEUED command buffers; every
 *     job retires, in order; the hung one fails with Timeout, the ones the
 *     recovery took with it as victims, every job queued after the recovery
 *     completes, and every swap surface's fence (SwapEnd's wait) is passed at
 *     once after a recovery;
 *   - at the end, with CA's references dropped and the queue drained, every
 *     import is freed, every surface released (no leak), counters add up.
 *
 *   life-host [FRAMES] [SEED]      (default 100000 frames) prints "life-host: ... ok", exit 1 on a failure
 * SPDX-License-Identifier: MIT
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "m10core.h"
#include "omlife.h"

static int g_bad;
#define CHECK(c, ...) do { if (!(c)) { if (g_bad++ < 25) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } } while (0)

static uint64_t g_rng = 0x2545f4914f6cdd1dull;
static uint32_t
rnd(uint32_t n)
{
	g_rng ^= g_rng << 13;
	g_rng ^= g_rng >> 7;
	g_rng ^= g_rng << 17;
	return n ? (uint32_t)(g_rng % n) : 0;
}
static int chance(uint32_t per_million) { return rnd(1000000) < per_million; }

/* ------------------------------------------------------------ mock kernel */

#define K_MAXBUF        256u
#define K_MAXTOTAL      (128ull << 20)
#define K_VA            (768ull << 20)
#define K_VARANGES      256u
#define K_MAXSUB        (1u << 16)      /* ring of per-submit state (far more than ever in flight) */
#define KI(i)           ((uint32_t)(i) & (K_MAXSUB - 1))
#define K_DEFER         4096u

struct kbuf {
	uint8_t live, ours, import;
	uint32_t gen, sid, surf;        /* imports: the surface (index into g_surf) */
	uint64_t size;
};
static struct kbuf k_buf[K_MAXBUF + 1];         /* handle 1..256 */
static uint32_t k_nlive;
static uint64_t k_alloc_bytes, k_va_bytes;      /* live + freed but not reaped */
static uint32_t k_va_ranges;
static uint32_t k_gen = 1;                      /* our open */
static struct {
	uint8_t import;
	uint32_t surf;
	uint64_t size;
	uint64_t after;                         /* reaped once every submit below this index finished */
} k_defer[K_DEFER];
static uint32_t k_ndefer;
static uint32_t k_other_h;                      /* the other client's handles / bytes */
static uint64_t k_other_b;

static const uint32_t k_base = 0xfffff000u;     /* seq of submit 0: the fence wraps during the run */
static uint64_t k_nsub, k_done;                 /* submits queued / finished or aborted */
static uint8_t k_hang[K_MAXSUB], k_aborted[K_MAXSUB];
static uint32_t k_owner[K_MAXSUB];              /* job slot */
static uint64_t k_last_recover = ~0ull;         /* k_nsub at the latest recovery */
static uint32_t k_nrecover, k_stall;            /* GPU makes no progress for k_stall more steps */
static uint32_t k_nimport, k_nimport_fail, k_nfree;

static uint32_t seq_of(uint64_t i) { return k_base + (uint32_t)i; }
static void k_culprit(uint32_t job);

/* surfaces (IOSurface objects; refs = CFRetain count: CA's + textures' + the cache's) */
#define NSURF 1024u
struct tsurf {
	uint32_t sid, refs;
	uint64_t size;
	uint8_t layer, swap, planes;
	uint32_t imports_live;          /* kernel imports of it not yet reaped (memory must stay) */
	uint32_t fence;                 /* K3: the last submit that listed it (index + 1, 0: none) */
};
static struct tsurf g_surf[NSURF];
static uint32_t g_sid_free[NSURF], g_nsid_free, g_next_sid = 6;
static uint32_t g_nsurf_live;

static void
k_reap(void)
{
	for (uint32_t i = 0; i < k_ndefer;) {
		if (k_done >= k_defer[i].after) {
			if (k_defer[i].import) {
				k_va_bytes -= k_defer[i].size + 4096;
				k_va_ranges--;
				g_surf[k_defer[i].surf].imports_live--;
			} else {
				k_alloc_bytes -= k_defer[i].size;
			}
			k_defer[i] = k_defer[--k_ndefer];
		} else {
			i++;
		}
	}
}

static uint32_t
k_handle(void)
{
	if (k_nlive + k_other_h >= K_MAXBUF) {
		return 0;
	}
	for (uint32_t h = 1; h <= K_MAXBUF; h++) {
		if (!k_buf[h].live) {
			return h;
		}
	}
	return 0;
}

static int
k_import(uint32_t surf, uint32_t *h, uint64_t *ga, uint64_t *size)
{
	k_reap();
	struct tsurf *s = &g_surf[surf];
	CHECK(s->refs > 0, "import of a dead surface (sid %u)", s->sid);
	uint64_t sz = (s->size + 4095) & ~4095ull;
	uint32_t hh = k_handle();
	if (hh == 0) {
		k_nimport_fail++;
		return OM_ENOSPC;
	}
	if (k_va_bytes + sz + 4096 > K_VA || k_va_ranges >= K_VARANGES) {
		k_nimport_fail++;
		return OM_ENOMEM;
	}
	k_buf[hh] = (struct kbuf){ 1, 1, 1, k_gen, s->sid, surf, sz };
	k_nlive++;
	k_va_bytes += sz + 4096;
	k_va_ranges++;
	s->imports_live++;
	*h = hh;
	*ga = 0x10000000u + hh * 0x100000ull;
	*size = sz;
	k_nimport++;
	return 0;
}

static int
k_alloc(uint64_t size, uint32_t *h)
{
	k_reap();
	uint32_t hh = k_handle();
	if (hh == 0) {
		return OM_ENOSPC;
	}
	if (k_alloc_bytes + k_other_b + size > K_MAXTOTAL) {
		return OM_ENOMEM;
	}
	k_buf[hh] = (struct kbuf){ 1, 1, 0, k_gen, 0, 0, size };
	k_nlive++;
	k_alloc_bytes += size;
	*h = hh;
	return 0;
}

static void
k_free(uint32_t h)
{
	k_reap();
	CHECK(h >= 1 && h <= K_MAXBUF && k_buf[h].live && k_buf[h].ours && k_buf[h].gen == k_gen,
	    "OGPU_FREE of handle %u: not a live handle of this open", h);
	if (!(h >= 1 && h <= K_MAXBUF && k_buf[h].live)) {
		return;
	}
	CHECK(k_ndefer < K_DEFER, "deferred list full");
	k_defer[k_ndefer++] = (__typeof__(k_defer[0])){ k_buf[h].import, k_buf[h].surf, k_buf[h].size, k_nsub };
	k_buf[h].live = 0;
	k_nlive--;
	k_nfree++;
}

/* the descriptor died: every handle of ours is gone (the kernel frees them as at close) */
static void
k_close_all(void)
{
	for (uint32_t h = 1; h <= K_MAXBUF; h++) {
		if (k_buf[h].live && k_buf[h].ours) {
			k_defer[k_ndefer++] = (__typeof__(k_defer[0])){ k_buf[h].import, k_buf[h].surf, k_buf[h].size, k_nsub };
			k_buf[h].live = 0;
			k_nlive--;
		}
	}
	k_gen++;
}

/* the GPU finishes (or hangs on) the oldest unfinished submit */
static void
gpu_step(void)
{
	if (k_done >= k_nsub) {
		return;
	}
	if (k_stall) {
		k_stall--;
		return;
	}
	if (k_hang[KI(k_done)]) {
		k_nrecover++;
		k_culprit(k_owner[KI(k_done)]);
		for (uint64_t i = k_done; i < k_nsub; i++) {
			k_aborted[KI(i)] = 1;
		}
		k_done = k_nsub;
		k_last_recover = k_nsub;
		return;
	}
	k_done++;
}

static int
k_wait(uint32_t seq, uint32_t timeout, uint32_t *result, uint32_t *done)
{
	uint64_t i = (uint32_t)(seq - k_base) + (k_nsub & ~0xffffffffull);
	if (i > k_nsub || (i == k_nsub && k_nsub)) {
		i -= 1ull << 32;        /* the fence wrapped */
	}
	if (k_nsub == 0 || i >= k_nsub || i + K_MAXSUB / 2 < k_nsub) {
		return -1;
	}
	for (uint32_t n = timeout ? 1 + rnd(3) : 0; n-- && i >= k_done;) {
		gpu_step();
	}
	*done = k_done ? seq_of(k_done - 1) : k_base - 1;
	*result = i < k_done ? (k_aborted[KI(i)] ? OM_WAIT_ABORTED : OM_WAIT_DONE) : OM_WAIT_BUSY;
	return 0;
}

/* ------------------------------------------------------------ surfaces and the cache's ops */

static uint32_t
surf_new(uint64_t size, int layer, int swap, int planes)
{
	uint32_t i;
	for (i = 0; i < NSURF && (g_surf[i].refs || g_surf[i].imports_live); i++) {
	}
	CHECK(i < NSURF, "out of surfaces (leak?)");
	if (i >= NSURF) {
		exit(1);
	}
	uint32_t sid = g_nsid_free && rnd(2) ? g_sid_free[--g_nsid_free] : g_next_sid++;
	g_surf[i] = (struct tsurf){ sid, 1, size, (uint8_t)layer, (uint8_t)swap, (uint8_t)planes, 0, 0 };
	g_nsurf_live++;
	return i;
}

static uint32_t
surf_by_sid(uint32_t sid)
{
	uint32_t found = NSURF, n = 0;
	for (uint32_t i = 0; i < NSURF; i++) {
		if (g_surf[i].refs && g_surf[i].sid == sid) {
			found = i;
			n++;
		}
	}
	CHECK(n == 1, "surface id %u names %u live surfaces", sid, n);
	return found;
}

static void
surf_release(uint32_t i)
{
	CHECK(g_surf[i].refs > 0, "CFRelease of a dead surface");
	if (g_surf[i].refs && --g_surf[i].refs == 0) {
		if (g_nsid_free < NSURF) {
			g_sid_free[g_nsid_free++] = g_surf[i].sid;      /* IOSurfaceRoot reuses ids */
		}
		g_nsurf_live--;
	}
}

static struct om_usage g_usage;

static int
op_import(void *ctx, uint32_t sid, uint32_t *h, uint64_t *ga, uint64_t *size)
{
	(void)ctx;
	uint32_t i = surf_by_sid(sid);
	if (i >= NSURF) {
		return OM_EINVAL;
	}
	int r = k_import(i, h, ga, size);
	if (r == 0) {
		om_usage_add(&g_usage, *h, OM_USE_IMPORT, *size);
	}
	return r;
}
static void op_free(void *ctx, uint32_t h) { (void)ctx; k_free(h); om_usage_free(&g_usage, h); }
static void op_retain(void *ctx, void *s) { (void)ctx; g_surf[(uintptr_t)s - 1].refs++; }
static void op_release(void *ctx, void *s) { (void)ctx; surf_release((uint32_t)((uintptr_t)s - 1)); }
static int op_orphan(void *ctx, void *s) { (void)ctx; return g_surf[(uintptr_t)s - 1].refs <= 1; }
static const struct om_impc_ops g_ops = { op_import, op_free, op_retain, op_release, op_orphan };
static struct om_impc g_c;

/* ------------------------------------------------------------ textures */

#define NTEX 4096u
struct ttex {
	uint8_t used;
	uint32_t surf, refs;            /* refs: CA's + every queued job's */
	uint32_t gen;
	struct om_imp *e;               /* NULL: no GPU memory (nil texture) */
};
static struct ttex g_tex[NTEX];
static uint64_t g_nnil, g_nnil_excused;

static void
tex_import(struct ttex *t)
{
	if (t->e && t->gen == k_gen) {
		return;
	}
	if (t->e) {     /* om_surf_gpu: the old open's entry goes, import again */
		om_impc_release(&g_c, t->e);
		t->e = NULL;
	}
	int r = om_impc_acquire(&g_c, g_surf[t->surf].sid, (void *)(uintptr_t)(t->surf + 1), (uint32_t)rnd(4), k_gen, &t->e);
	t->gen = k_gen;
	if (r != 0) {
		t->e = NULL;
		g_nnil++;
		/* only when the demand really does not fit: the other client holds nearly every handle */
		uint32_t busy = k_nlive - g_c.nidle;    /* handles nothing could give back */
		if (k_other_h + busy >= K_MAXBUF || k_va_ranges - g_c.nidle + 1 >= K_VARANGES ||
		    k_va_bytes - g_c.idle_bytes + g_surf[t->surf].size + (64u << 20) > K_VA) {
			g_nnil_excused++;
		} else {
			CHECK(0, "import failed (%d) with room: other %u ours %u idle %u va %llu MB", r, k_other_h, k_nlive,
			    g_c.nidle, (unsigned long long)(k_va_bytes >> 20));
		}
	}
}

static uint32_t
tex_new(uint32_t surf)
{
	uint32_t i;
	for (i = 0; i < NTEX && g_tex[i].used; i++) {
	}
	CHECK(i < NTEX, "out of textures (leak?)");
	if (i >= NTEX) {
		exit(1);
	}
	g_tex[i] = (struct ttex){ 1, surf, 1, 0, NULL };
	g_surf[surf].refs++;            /* the texture retains its IOSurface */
	tex_import(&g_tex[i]);
	return i;
}

static void
tex_unref(uint32_t i)
{
	struct ttex *t = &g_tex[i];
	CHECK(t->used && t->refs, "texture released twice");
	if (--t->refs) {
		return;
	}
	if (t->e) {     /* surf_destroy */
		om_impc_release(&g_c, t->e);
	}
	surf_release(t->surf);
	t->used = 0;
	t->e = NULL;
}

/* ------------------------------------------------------------ jobs (command buffers) */

#define NJOB 128u
#define JTEX 16u
struct tjob {
	struct om_job j;
	struct om_seg seg[2];
	uint32_t tex[JTEX], ntex;
	uint8_t used, hang, culprit;    /* culprit: the GPU hung on its submit (the recovery's cause) */
	uint64_t sub0;                  /* the first submit's index */
};
static struct tjob g_job[NJOB];
static struct om_sched g_s;
static uint64_t g_nretired, g_ncommitted, g_ntimeout, g_nvictim, g_nok, g_maxq;
static uint64_t g_nhang_inject, g_nculprit;

static int
s_submit(void *ctx, struct om_job *j, const struct om_seg *sg, uint32_t *seq)
{
	(void)ctx;
	(void)sg;
	struct tjob *t = j->owner;
	CHECK(k_nsub - k_done < K_MAXSUB / 2, "too many submits in flight");
	/* SUBMIT2's list: every handle must be a live buffer of this open */
	for (uint32_t i = 0; i < t->ntex; i++) {
		struct ttex *x = &g_tex[t->tex[i]];
		CHECK(x->used && x->refs, "a queued job's texture is gone");
		if (x->e && x->gen == k_gen) {
			uint32_t h = x->e->handle;
			CHECK(k_buf[h].live && k_buf[h].ours && k_buf[h].gen == k_gen && k_buf[h].import &&
			    k_buf[h].surf == x->surf, "SUBMIT2 lists handle %u: freed, not ours or another surface's", h);
			g_surf[x->surf].fence = (uint32_t)k_nsub + 1;
		}
	}
	k_hang[KI(k_nsub)] = t->hang && sg == &t->seg[0];
	k_aborted[KI(k_nsub)] = 0;
	k_owner[KI(k_nsub)] = (uint32_t)(t - g_job);
	*seq = seq_of(k_nsub++);
	if (t->sub0 == ~0ull) {
		t->sub0 = k_nsub - 1;
	}
	return 0;
}

static int
s_wait(void *ctx, uint32_t seq, uint32_t timeout, uint32_t *result, uint32_t *done)
{
	(void)ctx;
	return k_wait(seq, timeout, result, done);
}
static void s_post(void *ctx, struct om_job *j) { (void)ctx; (void)j; }
static void s_cpu(void *ctx, struct om_job *j, const struct om_seg *s) { (void)ctx; (void)j; (void)s; }
static int s_can_start(void *ctx, struct om_job *j) { (void)ctx; (void)j; return 1; }
static void s_scheduled(void *ctx, struct om_job *j) { (void)ctx; (void)j; }

static void
s_retired(void *ctx, struct om_job *j)
{
	(void)ctx;
	struct tjob *t = j->owner;
	int fail = om_job_fail(j, OM_FAIL_INTERNAL);
	if (t->culprit) {
		CHECK(j->failed && fail == OM_FAIL_TIMEOUT, "the hung job: failed %d kind %d, want Timeout", j->failed, fail);
		g_ntimeout++;
	} else if (j->failed) {
		CHECK(fail == OM_FAIL_VICTIM || fail == OM_FAIL_TIMEOUT, "a failed job: kind %d", fail);
		/* only a job queued before the latest recovery can be its victim */
		CHECK(k_last_recover != ~0ull && t->sub0 < k_last_recover, "job queued after the recovery failed");
		g_nvictim++;
	} else {
		g_nok++;
	}
	g_nretired++;
}

static void k_culprit(uint32_t job) { g_job[job].culprit = 1; g_nculprit++; }

static const struct om_sched_ops g_sops = { s_submit, s_wait, s_post, s_cpu, s_can_start, s_scheduled, s_retired };

/* one completion-thread iteration */
static void
completion_step(void)
{
	uint32_t seq = 0, res = OM_WAIT_BUSY, done = 0;
	int t = om_sched_wait_target(&g_s, &seq);
	if (t > 0) {
		int r = k_wait(seq, 1000, &res, &done);
		om_sched_waited(&g_s, seq, r ? -1 : 0, res, done);
	}
	struct om_job *fin = om_sched_collect(&g_s);
	om_sched_pump(&g_s);
	while (fin) {   /* cb_finish: the command buffer releases what it retained */
		struct om_job *nx = fin->next;
		struct tjob *tj = fin->owner;
		for (uint32_t i = 0; i < tj->ntex; i++) {
			tex_unref(tj->tex[i]);
		}
		tj->used = 0;
		fin = nx;
	}
}

static void
drain(void)
{
	k_stall = 0;
	for (uint32_t n = 0; g_s.njobs && n < 1000000; n++) {
		completion_step();
	}
	CHECK(g_s.njobs == 0, "queue did not drain");
}

/* ------------------------------------------------------------ the compositor */

#define NLAYER 48u
static uint32_t g_layer[NLAYER];        /* surface index */
static int32_t g_layer_tex[NLAYER][2];  /* CA's cached textures (planes), -1: none */
static uint32_t g_swap[3], g_nswap;     /* the last swap surfaces CA still holds */
static uint64_t g_now;

static uint64_t
layer_size(void)
{
	static const uint64_t sz[] = { 16u << 10, 64u << 10, 256u << 10, 1u << 20, 2u << 20, 4u << 20 };
	return sz[rnd(6)] + rnd(4096) * 16u;
}

static void
layer_replace(uint32_t k, int first)
{
	if (!first) {
		for (int p = 0; p < 2; p++) {
			if (g_layer_tex[k][p] >= 0) {
				tex_unref((uint32_t)g_layer_tex[k][p]);
			}
		}
		surf_release(g_layer[k]);
	}
	g_layer[k] = surf_new(layer_size(), 1, 0, rnd(5) == 0 ? 2 : 1);
	g_layer_tex[k][0] = g_layer_tex[k][1] = -1;
}

static void
check_cache(void)
{
	CHECK(g_c.nidle <= g_c.idle_max, "idle %u > %u", g_c.nidle, g_c.idle_max);
	CHECK(g_c.nidle <= 1 || g_c.idle_bytes <= g_c.idle_bytes_max, "idle bytes over the cap");
	uint32_t nidle = 0, nlive = 0, our_imports = 0;
	uint64_t ib = 0;
	for (uint32_t i = 0; i < OM_IMPC_MAX; i++) {
		const struct om_imp *e = &g_c.ent[i];
		if (!e->handle) {
			continue;
		}
		nlive++;
		if (e->idle) {
			nidle++;
			ib += e->size;
			CHECK(e->refs == 0, "idle entry with refs");
			CHECK(g_surf[(uintptr_t)e->surf - 1].refs > 1, "orphaned idle import kept past a commit");
			CHECK(g_c.tick - e->idle_tick <= g_c.idle_ticks + 1, "idle import older than its limit");
		}
		const struct tsurf *ts = &g_surf[(uintptr_t)e->surf - 1];
		CHECK(ts->refs > 0 && ts->sid == e->sid, "the cache's surface %u is not alive under its id (surf %lu refs %u sid %u idle %d dead %d gen %u/%u handle %u)", e->sid, (unsigned long)(uintptr_t)e->surf, ts->refs, ts->sid, e->idle, e->dead, e->gen, k_gen, e->handle);
	}
	for (uint32_t h = 1; h <= K_MAXBUF; h++) {
		our_imports += k_buf[h].live && k_buf[h].ours && k_buf[h].import;
	}
	CHECK(nidle == g_c.nidle && ib == g_c.idle_bytes, "idle accounting");
	CHECK(nlive == g_c.nlive, "live accounting %u vs %u", nlive, g_c.nlive);
	/* every live import of this open is the cache's */
	uint32_t cur = 0;
	for (uint32_t i = 0; i < OM_IMPC_MAX; i++) {
		cur += g_c.ent[i].handle && g_c.ent[i].gen == k_gen;
	}
	CHECK(cur == our_imports, "kernel has %u imports of ours, the cache %u", our_imports, cur);
	CHECK(g_usage.n[OM_USE_IMPORT] == our_imports, "usage table: %u imports, kernel %u", g_usage.n[OM_USE_IMPORT],
	    our_imports);
	/* bounded by what is in use: distinct surfaces of live textures + the idle cap */
	uint8_t seen[NSURF];
	memset(seen, 0, sizeof(seen));
	uint32_t ndist = 0;
	for (uint32_t i = 0; i < NTEX; i++) {
		if (g_tex[i].used && g_tex[i].e && g_tex[i].gen == k_gen && !seen[g_tex[i].surf]) {
			seen[g_tex[i].surf] = 1;
			ndist++;
		}
	}
	CHECK(our_imports <= ndist + g_c.idle_max, "imports %u > in use %u + idle cap", our_imports, ndist);
}

static int
run(uint64_t frames)
{
	om_impc_init(&g_c, &g_ops, NULL, k_gen);
	om_sched_init(&g_s, &g_sops, NULL);
	memset(g_layer_tex, 0xff, sizeof(g_layer_tex));
	for (uint32_t k = 0; k < NLAYER; k++) {
		layer_replace(k, 1);
	}
	/* our allocations: the control buffers, IB ring, a few arenas */
	uint32_t ah[12];
	for (uint32_t i = 0; i < 12; i++) {
		CHECK(k_alloc(i < 4 ? (1u << 20) : (64u << 10), &ah[i]) == 0, "alloc");
		om_usage_add(&g_usage, ah[i], OM_USE_ALLOC, i < 4 ? (1u << 20) : (64u << 10));
	}
	uint64_t nwarn = 0, nreopen = 0, nstall = 0, other_spikes = 0, nswap_reuse = 0;
	uint32_t spike_left = 0;
	for (uint64_t f = 0; f < frames; f++) {
		g_now += 16;
		om_impc_new_gen(&g_c, k_gen);   /* as life.c om_life_commit */
		om_impc_tick(&g_c, g_now);
		check_cache();

		/* the other client wanders; now and then it takes nearly everything for a while */
		if (spike_left) {
			spike_left--;
		} else if (chance(300)) {
			spike_left = 50 + rnd(300);
			other_spikes++;
		}
		uint32_t want = spike_left ? 200 + rnd(50) : rnd(40);
		while (k_other_h < want && k_nlive + k_other_h < K_MAXBUF) {
			k_other_h++;
		}
		while (k_other_h > want) {
			k_other_h--;
		}
		k_other_b = (uint64_t)k_other_h * (64u << 10);

		/* the queue bound (wait_room) */
		while (g_s.njobs >= OM_MAX_QUEUED) {
			completion_step();
			if (g_s.njobs >= OM_MAX_QUEUED && k_stall) {
				k_stall--;
			}
		}
		uint32_t slot;
		for (slot = 0; slot < NJOB && g_job[slot].used; slot++) {
		}
		CHECK(slot < NJOB, "no job slot (queue unbounded?)");
		if (slot >= NJOB) {
			return 0;
		}
		struct tjob *t = &g_job[slot];
		memset(t, 0, sizeof(*t));
		t->used = 1;
		t->sub0 = ~0ull;

		/* the swap surface: a new one most frames, sometimes one CA still holds */
		uint32_t sw;
		if (g_nswap && rnd(4) == 0) {
			sw = g_swap[rnd(g_nswap)];
			nswap_reuse++;
			g_surf[sw].refs++;      /* CA's reference for this frame */
		} else {
			sw = surf_new(720u * 1520u * 4u, 0, 1, 1);
		}
		uint32_t tx = tex_new(sw);
		surf_release(sw);       /* the texture holds it now; the swap chain below holds the last three */
		if (g_nswap == 3) {
			surf_release(g_swap[0]);
			g_swap[0] = g_swap[1];
			g_swap[1] = g_swap[2];
			g_nswap = 2;
		}
		g_swap[g_nswap++] = sw;
		g_surf[sw].refs++;
		t->tex[t->ntex++] = tx;         /* CA drops the texture after the commit: the job's reference */

		/* layers: CA's cached textures, or wrapped anew */
		for (uint32_t n = rnd(7); n--;) {
			uint32_t k = rnd(NLAYER);
			for (uint32_t p = 0; p < g_surf[g_layer[k]].planes && t->ntex < JTEX; p++) {
				uint32_t ti;
				if (g_layer_tex[k][p] >= 0 && rnd(2)) {
					ti = (uint32_t)g_layer_tex[k][p];
					g_tex[ti].refs++;
					tex_import(&g_tex[ti]);         /* re-imports after a re-open */
				} else {
					ti = tex_new(g_layer[k]);
					if (rnd(3) == 0) {      /* CA keeps this one */
						if (g_layer_tex[k][p] >= 0) {
							tex_unref((uint32_t)g_layer_tex[k][p]);
						}
						g_layer_tex[k][p] = (int32_t)ti;
						g_tex[ti].refs++;
					}
				}
				t->tex[t->ntex++] = ti;
			}
		}
		if (chance(20000)) {
			layer_replace(rnd(NLAYER), 0);
		}

		/* the commit */
		t->hang = chance(500);
		g_nhang_inject += t->hang;
		uint32_t nseg = chance(100000) ? 2 : 1;
		for (uint32_t i = 0; i < nseg; i++) {
			t->seg[i] = (struct om_seg){ OM_SEG_GPU, i * 100u, i * 100u + 100u, NULL, 0, 0 };
		}
		t->j.owner = t;
		t->j.seg = t->seg;
		t->j.nseg = nseg;
		om_sched_add(&g_s, &t->j);
		g_ncommitted++;
		if (g_s.njobs > g_maxq) {
			g_maxq = g_s.njobs;
		}
		CHECK(g_s.njobs <= OM_MAX_QUEUED, "queue %u > %u", g_s.njobs, OM_MAX_QUEUED);

		/* the GPU and the completion thread */
		if (chance(1000)) {
			k_stall = 40 + rnd(200);
			nstall++;
		}
		uint64_t rec0 = k_nrecover;
		for (uint32_t n = rnd(4); n--;) {
			completion_step();
		}
		if (k_nrecover != rec0) {
			/* SwapEnd's wait (K3): an aborted submit counts as finished, so no surface waits */
			for (uint32_t i = 0; i < NSURF; i++) {
				if (g_surf[i].refs && g_surf[i].fence) {
					CHECK(g_surf[i].fence <= k_done, "surface still waits for an aborted submit");
				}
			}
		}

		/* memory warnings */
		if (chance(400)) {
			(void)om_impc_trim(&g_c, 1, OM_EVICT_TRIM);
			CHECK(g_c.nidle == 0, "memory warning left idle imports");
			nwarn++;
		}
		/* a dead descriptor: re-open with nothing in flight (om_gpu_reopen) */
		if (chance(30)) {
			drain();
			k_close_all();
			om_usage_reset(&g_usage);
			for (uint32_t i = 0; i < 12; i++) {
				CHECK(k_alloc(i < 4 ? (1u << 20) : (64u << 10), &ah[i]) == 0, "alloc after re-open");
				om_usage_add(&g_usage, ah[i], OM_USE_ALLOC, i < 4 ? (1u << 20) : (64u << 10));
			}
			nreopen++;
		}
	}
	drain();
	/* CA lets go of everything */
	for (uint32_t k = 0; k < NLAYER; k++) {
		for (int p = 0; p < 2; p++) {
			if (g_layer_tex[k][p] >= 0) {
				tex_unref((uint32_t)g_layer_tex[k][p]);
			}
		}
		surf_release(g_layer[k]);
	}
	for (uint32_t i = 0; i < g_nswap; i++) {
		surf_release(g_swap[i]);
	}
	g_now += 16;
	om_impc_tick(&g_c, g_now);      /* orphans go at the next commit */
	check_cache();
	CHECK(g_c.nlive == 0 && g_c.nidle == 0, "imports left at the end: live %u idle %u", g_c.nlive, g_c.nidle);
	uint32_t ours = 0;
	for (uint32_t h = 1; h <= K_MAXBUF; h++) {
		ours += k_buf[h].live && k_buf[h].ours && k_buf[h].import;
	}
	CHECK(ours == 0, "kernel still has %u imports of ours", ours);
	CHECK(g_nsurf_live == 0, "%u surfaces never released (leak)", g_nsurf_live);
	for (uint32_t i = 0; i < NTEX; i++) {
		CHECK(!g_tex[i].used, "texture %u left", i);
	}
	k_reap();
	CHECK(g_usage.n[OM_USE_ALLOC] == 12 && g_usage.n[OM_USE_IMPORT] == 0, "usage at the end");
	CHECK(g_c.ncreated + g_c.nreused + g_c.nfailed == g_c.nacquire, "acquire counters");
	CHECK(g_nretired == g_ncommitted, "retired %llu of %llu", (unsigned long long)g_nretired,
	    (unsigned long long)g_ncommitted);
	CHECK(g_ntimeout == g_nculprit && g_nculprit == k_nrecover && g_nculprit > 0 && g_nculprit <= g_nhang_inject,
	    "hangs injected %llu, hit %llu, Timeout %llu", (unsigned long long)g_nhang_inject,
	    (unsigned long long)g_nculprit, (unsigned long long)g_ntimeout);
	CHECK(g_c.nreused > g_c.ncreated / 4, "too little reuse");
	CHECK(g_nnil == g_nnil_excused, "textures lost");
	/* the age rule: an idle import whose surface CA still holds goes after idle_ticks commits, or idle_ms */
	for (int by_ms = 0; by_ms < 2; by_ms++) {
		uint64_t age0 = g_c.nevict[OM_EVICT_AGE];
		uint32_t s0 = surf_new(1u << 20, 1, 0, 1);
		tex_unref(tex_new(s0));
		CHECK(g_c.nidle == 1, "not idle");
		for (uint64_t i = 0; i <= (by_ms ? 1 : g_c.idle_ticks) && g_c.nidle; i++) {
			CHECK(i < (by_ms ? 1 : g_c.idle_ticks) || g_c.nidle, "freed too early");
			g_now += by_ms ? g_c.idle_ms + 1 : 1;
			om_impc_tick(&g_c, g_now);
		}
		CHECK(g_c.nidle == 0 && g_c.nevict[OM_EVICT_AGE] == age0 + 1, "the age rule (%s)", by_ms ? "ms" : "commits");
		surf_release(s0);
	}
	CHECK(g_nsurf_live == 0 && g_c.nlive == 0, "age rule leak");
	uint64_t ev = 0;
	for (int i = 0; i < OM_EVICT_N; i++) {
		ev += g_c.nevict[i];
	}
	printf("life-host: %llu frames, %llu commits (%llu ok, %llu Timeout, %llu victims), %u recoveries, %llu GPU stalls, "
	       "queue peak %llu of %u: ok\n",
	    (unsigned long long)frames, (unsigned long long)g_ncommitted, (unsigned long long)g_nok,
	    (unsigned long long)g_ntimeout, (unsigned long long)g_nvictim, k_nrecover, (unsigned long long)nstall,
	    (unsigned long long)g_maxq, OM_MAX_QUEUED);
	printf("life-host: imports %u (created %llu, reused %llu, %llu with a new seed, peak %u live), freed %llu "
	       "(orphan %llu age %llu cap %llu pressure %llu trim %llu stale %llu), %llu pressure events (%llu retried ok), "
	       "%u kernel refusals, %llu nil textures while the other client held nearly all (%llu spikes): ok\n",
	    k_nimport, (unsigned long long)g_c.ncreated, (unsigned long long)g_c.nreused,
	    (unsigned long long)g_c.nreused_seed, g_c.peak_live, (unsigned long long)ev,
	    (unsigned long long)g_c.nevict[OM_EVICT_ORPHAN], (unsigned long long)g_c.nevict[OM_EVICT_AGE],
	    (unsigned long long)g_c.nevict[OM_EVICT_CAP], (unsigned long long)g_c.nevict[OM_EVICT_PRESSURE],
	    (unsigned long long)g_c.nevict[OM_EVICT_TRIM], (unsigned long long)g_c.nevict[OM_EVICT_STALE],
	    (unsigned long long)g_c.npressure, (unsigned long long)g_c.nretry_ok, k_nimport_fail,
	    (unsigned long long)g_nnil, (unsigned long long)other_spikes);
	printf("life-host: %llu memory warnings, %llu re-opens, %llu swap surfaces wrapped again, usage peak %u handles: "
	       "nothing leaked: ok\n",
	    (unsigned long long)nwarn, (unsigned long long)nreopen, (unsigned long long)nswap_reuse, g_usage.peak_handles);
	return 1;
}

/* ------------------------------------------------------------ unit checks */

static void
unit_usage(void)
{
	static struct om_usage u;
	static uint64_t ref[1024];
	for (int it = 0; it < 200000; it++) {
		uint32_t h = 1 + rnd(1023);
		if (ref[h]) {
			om_usage_free(&u, h);
			ref[h] = 0;
		} else if (om_usage_handles(&u) < 400) {
			ref[h] = 1 + rnd(1u << 20);
			om_usage_add(&u, h, 1 + rnd(2), ref[h]);
		}
	}
	uint32_t n = 0;
	for (int h = 0; h < 1024; h++) {
		n += ref[h] != 0;
	}
	CHECK(om_usage_handles(&u) == n, "usage table %u, reference %u", om_usage_handles(&u), n);
	for (int h = 0; h < 1024; h++) {
		if (ref[h]) {
			om_usage_free(&u, (uint32_t)h);
		}
	}
	CHECK(om_usage_handles(&u) == 0 && u.bytes[1] == 0 && u.bytes[2] == 0 && u.nunknown == 0, "usage table not empty");

	struct om_hang_spec hs;
	CHECK(om_hang_parse(&hs, "600") && hs.at == 600 && hs.every == 0, "parse N");
	CHECK(om_hang_parse(&hs, "10,3") && om_hang_due(&hs, 10) && om_hang_due(&hs, 13) && !om_hang_due(&hs, 12) &&
	    !om_hang_due(&hs, 9), "parse N,M");
	CHECK(!om_hang_parse(&hs, "0") && !om_hang_parse(&hs, "x") && !om_hang_parse(&hs, "5,") &&
	    !om_hang_parse(&hs, NULL) && !om_hang_due(&hs, 5), "parse junk");
	CHECK(om_hang_parse(&hs, "1") && om_hang_due(&hs, 1) && !om_hang_due(&hs, 2), "parse 1");
	printf("life-host: usage table (200000 random adds / frees against a reference), OCEANMETAL_TEST_HANG_AT parsing: ok\n");
}

int
main(int argc, char **argv)
{
	uint64_t frames = argc > 1 ? strtoull(argv[1], NULL, 10) : 100000;
	if (argc > 2) {
		g_rng = strtoull(argv[2], NULL, 10) | 1;
	}
	unit_usage();
	(void)run(frames);
	if (g_bad) {
		printf("life-host: %d failures\n", g_bad);
		return 1;
	}
	return 0;
}
