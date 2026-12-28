/*
 * Host check of m10core.c (run by check.sh): the command buffer scheduler and
 * the indirect buffer ring against a mock of the kernel's OGPU_SUBMIT_ASYNC /
 * OGPU_SUBMIT2 / OGPU_WAIT (docs/gpu-uapi.md): submits run in order, one at a time, the
 * fence counter wraps (it starts just below 2^32), WAIT with a timeout lets
 * the mock GPU make progress, and an injected hang aborts every unfinished
 * submit as the kernel's recovery does.
 *
 * Randomised rounds of jobs (GPU ranges and CPU steps in any order, submit
 * errors and hangs injected) are committed interleaved with iterations of the
 * completion thread's loop and spontaneous GPU progress. Checked:
 *   - segments start in program order (commit order, then encode order) and
 *     at most once; nothing after a known failure starts;
 *   - a CPU step runs only after every earlier GPU submit has finished, every
 *     earlier job has retired and post_gpu ran for its own GPU work;
 *   - jobs retire once each, in commit order, after their GPU work finished,
 *     with failed set exactly when a submit failed or one of theirs was aborted;
 *   - no livelock: every round ends with all jobs retired;
 *   - the ring never hands out bytes an unfinished submit still uses;
 *   - API 3 rounds (most): every GPU segment is an OGPU_SUBMIT2 whose list
 *     (om_reslist_build over the job's resources: imported and copied
 *     IOSurfaces, plain buffers, repeats as views make them) passes the
 *     kernel's checks and holds each import once with the right READ / WRITE
 *     flags; the mock arms each listed surface's fence, and whenever
 *     om_submit_return_early lets -commitAndWaitUntilSubmitted return at
 *     Scheduled, a SwapEnd of every surface the job wrote would wait for the
 *     job's last submit; API 2 rounds never return early. Separately: the
 *     OGPU_MAXRES limit (64 distinct imports fit, 65 fail) and the rule's cases.
 *
 *   m10-host [ROUNDS]       prints "m10-host: ... ok" lines, exit 1 on a failure
 * SPDX-License-Identifier: MIT
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "m10core.h"

static int g_bad;
#define CHECK(c, ...) do { if (!(c)) { if (g_bad++ < 20) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } } while (0)

static uint64_t g_rng = 0x9e3779b97f4a7c15ull;
static uint32_t
rnd(uint32_t n)
{
	g_rng ^= g_rng << 13;
	g_rng ^= g_rng >> 7;
	g_rng ^= g_rng << 17;
	return n ? (uint32_t)(g_rng % n) : 0;
}

/* ------------------------------------------------------------ mock kernel */

#define MAXSUB 4096
static uint32_t k_base;         /* seq of sub[0] */
static uint32_t k_nsub;         /* submits so far */
static uint32_t k_done;         /* submits finished or aborted */
static uint8_t k_abort_at[MAXSUB];      /* injected: the GPU hangs on this submit */
static uint8_t k_aborted[MAXSUB];
static int k_owner[MAXSUB];     /* job index */

/* API 3 (OGPU_SUBMIT2): handles 1..NSURF are IOSurfaces (1..NIMPORT imported, the rest copied),
 * NSURF+1..NHANDLE plain buffers; the kernel's surface fence is the seq of the last SUBMIT2 that
 * listed the import (docs/gpu-uapi.md, K3) */
#define NIMPORT 14u
#define NSURF   20u
#define NHANDLE 40u
static uint32_t k_api;                  /* this round's OGPU_VERSION: 2 or 3 */
static uint32_t k_fence[NHANDLE + 1];
static uint8_t k_fenced[NHANDLE + 1];
static uint32_t k_nsubmit2, k_nlisted, k_nearly, k_nlate;

static uint32_t seq_of(uint32_t i) { return k_base + i; }

/* the GPU finishes (or hangs on) the oldest unfinished submit */
static void
gpu_step(void)
{
	if (k_done >= k_nsub) {
		return;
	}
	if (k_abort_at[k_done]) {       /* hang: recovery aborts everything queued */
		for (uint32_t i = k_done; i < k_nsub; i++) {
			k_aborted[i] = 1;
		}
		k_done = k_nsub;
		return;
	}
	k_done++;
}

static int
k_wait(uint32_t seq, uint32_t timeout, uint32_t *result, uint32_t *done)
{
	uint32_t i = seq - k_base;
	if (k_nsub == 0 || i >= k_nsub) {
		return -1;      /* never queued: EINVAL */
	}
	if (timeout && i >= k_done) {
		uint32_t n = 1 + rnd(3);
		while (n-- && i >= k_done) {
			gpu_step();
		}
	}
	*done = k_done ? seq_of(k_done - 1) : k_base - 1;
	*result = i < k_done ? (k_aborted[i] ? OM_WAIT_ABORTED : OM_WAIT_DONE) : OM_WAIT_BUSY;
	return 0;
}

/* ------------------------------------------------------------ jobs */

#define MAXJOBS 16
#define MAXSEGS 8

struct tjob {
	struct om_job j;
	struct om_seg seg[MAXSEGS];
	int idx;
	uint8_t started[MAXSEGS];
	uint8_t submit_fail[MAXSEGS];   /* injected submit error */
	uint8_t abort_seg[MAXSEGS];     /* injected hang on this GPU segment */
	struct om_resin rin[12];        /* the command buffer's resource list (cmdbuf.c cb_resin) */
	uint32_t nrin, nsub, nsub2;
	int any_fail_injected, saw_abort;
	int posted;                     /* post_gpu after the latest submit */
	int retired, committed;
	int last_started;               /* highest segment index started */
};

static struct tjob g_jobs[MAXJOBS];
static int g_njobs, g_ncommitted, g_nretired;
static struct om_sched g_s;

static struct tjob *T(struct om_job *j) { return (struct tjob *)j->owner; }

static int g_last_job = -1, g_last_seg = -1;

static void
started(struct tjob *t, const struct om_seg *s)
{
	int si = (int)(s - t->seg);
	CHECK(!t->started[si], "job %d seg %d started twice", t->idx, si);
	CHECK(t->idx > g_last_job || (t->idx == g_last_job && si > g_last_seg),
	    "job %d seg %d started after job %d seg %d", t->idx, si, g_last_job, g_last_seg);
	CHECK(!t->j.failed, "job %d seg %d started after its failure", t->idx, si);
	t->started[si] = 1;
	g_last_job = t->idx;
	g_last_seg = si;
	t->last_started = si;
}

/* the kernel's checks of a SUBMIT2 list (EINVAL cases) plus what the driver promises: every
 * import the command buffer uses is listed once, READ always, WRITE iff the GPU writes it,
 * nothing else is listed */
static void
k_check_list(const struct tjob *t, const struct om_resent *res, int nres)
{
	CHECK(nres <= (int)OM_MAXRES, "job %d: %d entries > OGPU_MAXRES", t->idx, nres);
	for (int e = 0; e < nres; e++) {
		uint32_t h = res[e].handle, f = res[e].flags;
		CHECK(h >= 1 && h <= NIMPORT, "job %d: listed handle %u is not an import", t->idx, h);
		CHECK((f & ~(OM_RES_READ | OM_RES_WRITE)) == 0 && (f & OM_RES_READ), "job %d: handle %u flags %u", t->idx, h, f);
		for (int x = 0; x < e; x++) {
			CHECK(res[x].handle != h, "job %d: handle %u listed twice", t->idx, h);
		}
		int used = 0, written = 0;
		for (uint32_t i = 0; i < t->nrin; i++) {
			if (t->rin[i].handle == h) {
				used = 1;
				written |= t->rin[i].written;
			}
		}
		CHECK(used, "job %d: handle %u listed but not used", t->idx, h);
		CHECK(!!(f & OM_RES_WRITE) == written, "job %d: handle %u WRITE %u, written %d", t->idx, h, f & OM_RES_WRITE, written);
	}
	for (uint32_t i = 0; i < t->nrin; i++) {
		int found = 0;
		for (int e = 0; e < nres; e++) {
			found |= res[e].handle == t->rin[i].handle;
		}
		CHECK(found == (t->rin[i].import && t->rin[i].handle), "job %d: handle %u import %u listed %d", t->idx,
		    t->rin[i].handle, t->rin[i].import, found);
	}
}

static int
op_submit(void *ctx, struct om_job *j, const struct om_seg *s, uint32_t *seq)
{
	(void)ctx;
	struct tjob *t = T(j);
	started(t, s);
	CHECK(s->kind == OM_SEG_GPU, "submit of a CPU segment");
	int si = (int)(s - t->seg);
	if (t->submit_fail[si]) {
		return 5;
	}
	if (k_nsub >= MAXSUB) {
		CHECK(0, "mock: too many submits");
		return 1;
	}
	struct om_resent res[OM_MAXRES];
	int nres = 0;
	if (k_api >= 3) {       /* as cmdbuf.c s_submit: the list, then OGPU_SUBMIT2 */
		nres = om_reslist_build(t->rin, t->nrin, res, OM_MAXRES);
		CHECK(nres >= 0, "job %d: resource list of %u entries refused", t->idx, t->nrin);
		k_check_list(t, res, nres);
	}
	uint32_t i = k_nsub++;
	k_owner[i] = t->idx;
	k_abort_at[i] = t->abort_seg[si];
	k_aborted[i] = 0;
	*seq = seq_of(i);
	for (int e = 0; e < nres; e++) {        /* the kernel arms each listed surface's fence */
		k_fence[res[e].handle] = *seq;
		k_fenced[res[e].handle] = 1;
	}
	t->nsub++;
	if (k_api >= 3) {
		t->nsub2++;
		k_nsubmit2++;
		k_nlisted += (uint32_t)nres;
	}
	t->posted = 0;
	return 0;
}

static int
op_wait(void *ctx, uint32_t seq, uint32_t timeout, uint32_t *result, uint32_t *done)
{
	(void)ctx;
	int r = k_wait(seq, timeout, result, done);
	if (r == 0 && *result == OM_WAIT_ABORTED) {
		/* remember which jobs lost work */
	}
	return r;
}

static void
op_post(void *ctx, struct om_job *j)
{
	(void)ctx;
	struct tjob *t = T(j);
	CHECK(!j->has_gpu || k_done > j->last_seq - k_base, "post_gpu of job %d before its GPU work finished", t->idx);
	t->posted = 1;
}

static void
op_cpu(void *ctx, struct om_job *j, const struct om_seg *s)
{
	(void)ctx;
	struct tjob *t = T(j);
	started(t, s);
	CHECK(s->kind == OM_SEG_CPU, "cpu() of a GPU segment");
	CHECK(k_done == k_nsub, "job %d CPU step with GPU work in flight (%u of %u done)", t->idx, k_done, k_nsub);
	CHECK(g_nretired == t->idx, "job %d CPU step before earlier jobs retired (%d retired)", t->idx, g_nretired);
	CHECK(!j->has_gpu || t->posted, "job %d CPU step before post_gpu", t->idx);
}

static int
op_can_start(void *ctx, struct om_job *j)
{
	(void)ctx;
	/* sometimes refuse unless the job is the oldest (like a busy copy resource) */
	return j == g_s.head || rnd(4) != 0;
}

static void
op_scheduled(void *ctx, struct om_job *j)
{
	(void)ctx;
	CHECK(j->cur == j->nseg, "scheduled before every segment started");
	/* -commitAndWaitUntilSubmitted returns here (cmdbuf.c) when om_submit_return_early says so */
	struct tjob *t = T(j);
	int copied_written = 0;
	for (uint32_t i = 0; i < t->nrin; i++) {
		copied_written |= t->rin[i].surf && t->rin[i].written && !t->rin[i].import;
	}
	int early = om_submit_return_early(k_api, t->nsub, t->nsub2, j->failed, t->rin, t->nrin);
	int want = k_api >= 3 && !j->failed && !copied_written;
	CHECK(early == want, "job %d: early return %d, expected %d (API %u, failed %d, copied surface written %d)", t->idx,
	    early, want, k_api, j->failed, copied_written);
	if (!early) {
		k_nlate++;
		return;
	}
	k_nearly++;
	/* SwapEnd of a surface this job wrote, right now: the kernel's fence on it covers the job's GPU work */
	for (uint32_t i = 0; i < t->nrin && j->has_gpu; i++) {
		uint32_t h = t->rin[i].handle;
		if (t->rin[i].written && t->rin[i].import) {
			CHECK(k_fenced[h] && om_seq_ge(k_fence[h], j->last_seq),
			    "job %d: SwapEnd of surface %u would not wait for its submit %u (fence %u)", t->idx, h, j->last_seq,
			    k_fence[h]);
		}
	}
}

static void
op_retired(void *ctx, struct om_job *j)
{
	(void)ctx;
	struct tjob *t = T(j);
	CHECK(!t->retired, "job %d retired twice", t->idx);
	CHECK(g_nretired == t->idx, "job %d retired out of order (%d retired)", t->idx, g_nretired);
	CHECK(j->full, "job %d retired before it was fully started", t->idx);
	CHECK(!j->has_gpu || k_done > j->last_seq - k_base, "job %d retired with GPU work in flight", t->idx);
	CHECK(!j->has_gpu || t->posted, "job %d retired without post_gpu", t->idx);
	int aborted = 0;
	for (uint32_t i = 0; i < k_nsub; i++) {
		aborted |= k_owner[i] == t->idx && k_aborted[i];
	}
	int want = t->any_fail_injected || aborted;
	CHECK(!!j->failed == want, "job %d failed %d, expected %d (injected %d, aborted %d)", t->idx, j->failed, want,
	    t->any_fail_injected, aborted);
	if (!j->failed) {
		for (uint32_t i = 0; i < j->nseg; i++) {
			CHECK(t->started[i] || (t->seg[i].kind == OM_SEG_GPU && t->seg[i].to <= t->seg[i].from),
			    "job %d completed without running segment %u", t->idx, i);
		}
	}
	t->retired = 1;
	g_nretired++;
}

static const struct om_sched_ops g_ops = {
	op_submit, op_wait, op_post, op_cpu, op_can_start, op_scheduled, op_retired,
};

static void
make_jobs(void)
{
	g_njobs = 1 + (int)rnd(MAXJOBS);
	memset(g_jobs, 0, sizeof(g_jobs));
	for (int n = 0; n < g_njobs; n++) {
		struct tjob *t = &g_jobs[n];
		t->idx = n;
		t->j.owner = t;
		t->j.seg = t->seg;
		t->j.nseg = rnd(MAXSEGS + 1);
		uint32_t pos = 0;
		for (uint32_t i = 0; i < t->j.nseg; i++) {
			if (rnd(2)) {
				t->seg[i].kind = OM_SEG_GPU;
				t->seg[i].from = pos;
				pos += rnd(8) ? 1 + rnd(100) : 0;     /* sometimes an empty range */
				t->seg[i].to = pos;
				if (t->seg[i].to > t->seg[i].from) {
					if (rnd(25) == 0) {
						t->submit_fail[i] = 1;
						t->any_fail_injected = 1;
					} else if (rnd(25) == 0) {
						t->abort_seg[i] = 1;
					}
				}
			} else {
				t->seg[i].kind = OM_SEG_CPU;
			}
		}
		t->last_started = -1;
		t->nrin = rnd(13);
		for (uint32_t i = 0; i < t->nrin; i++) {
			uint32_t h = 1 + rnd(NHANDLE);  /* repeats: views of one surface */
			t->rin[i].handle = h;
			t->rin[i].surf = h <= NSURF;
			t->rin[i].import = h <= NIMPORT;
			t->rin[i].written = (uint8_t)(rnd(3) == 0);
		}
		if (rnd(30) == 0) {     /* a command buffer that failed while encoding */
			t->j.failed = 1;
			t->j.err = 1;
			t->any_fail_injected = 1;
		}
	}
}

/* a submit error is only "injected" if the segment is reached: everything before it must not fail */
static void
fix_expectations(void)
{
	for (int n = 0; n < g_njobs; n++) {
		struct tjob *t = &g_jobs[n];
		if (t->j.failed) {
			continue;
		}
		int any = 0;
		for (uint32_t i = 0; i < t->j.nseg; i++) {
			any |= t->submit_fail[i];
		}
		t->any_fail_injected = any;
	}
}

static void
completion_iteration(void)
{
	uint32_t seq = 0;
	int t = om_sched_wait_target(&g_s, &seq);
	if (t < 0) {
		return;
	}
	if (t > 0) {
		uint32_t res = 0, done = 0;
		int r = k_wait(seq, 1000, &res, &done);
		om_sched_waited(&g_s, seq, r, res, done);
	}
	struct om_job *out = om_sched_collect(&g_s);
	int prev = -1;
	for (struct om_job *j = out; j; j = j->next) {
		CHECK(T(j)->idx > prev, "collect list out of order");
		prev = T(j)->idx;
	}
	om_sched_pump(&g_s);
}

static void
sched_rounds(int rounds)
{
	uint32_t submits = 0, cpus = 0, fails = 0;
	for (int r = 0; r < rounds && g_bad == 0; r++) {
		k_base = 0xffffff00u + (uint32_t)rnd(0x200);    /* wraps inside many rounds */
		k_nsub = k_done = 0;
		k_api = rnd(4) ? 3 : 2;
		memset(k_fenced, 0, sizeof(k_fenced));
		make_jobs();
		fix_expectations();
		g_ncommitted = g_nretired = 0;
		g_last_job = g_last_seg = -1;
		om_sched_init(&g_s, &g_ops, NULL);
		int it = 0;
		while (g_nretired < g_njobs && it++ < 100000) {
			uint32_t a = rnd(10);
			if (a < 4 && g_ncommitted < g_njobs) {
				om_sched_add(&g_s, &g_jobs[g_ncommitted++].j);
			} else if (a < 8) {
				completion_iteration();
			} else {
				gpu_step();
			}
			if (g_ncommitted == g_njobs && om_sched_wait_target(&g_s, &(uint32_t){ 0 }) < 0) {
				CHECK(g_nretired == g_njobs, "queue empty with %d of %d jobs retired", g_nretired, g_njobs);
				break;
			}
		}
		CHECK(g_nretired == g_njobs, "round %d: livelock, %d of %d jobs retired", r, g_nretired, g_njobs);
		CHECK(g_s.njobs == 0 && g_s.head == NULL, "round %d: queue not empty", r);
		submits += k_nsub;
		for (int n = 0; n < g_njobs; n++) {
			fails += g_jobs[n].j.failed;
			for (uint32_t i = 0; i < g_jobs[n].j.nseg; i++) {
				cpus += g_jobs[n].started[i] && g_jobs[n].seg[i].kind == OM_SEG_CPU;
			}
		}
	}
	printf("m10-host: scheduler: %d rounds, %u submits, %u CPU steps, %u failed jobs: %s\n", rounds, submits, cpus,
	    fails, g_bad ? "FAIL" : "ok");
	printf("m10-host: SUBMIT2: %u submits listing %u imports, %u early / %u completion waits in "
	       "commitAndWaitUntilSubmitted: %s\n", k_nsubmit2, k_nlisted, k_nearly, k_nlate, g_bad ? "FAIL" : "ok");
}

/* ------------------------------------------------------------ ring */

static int
ring_wait(void *ctx, uint32_t seq, int block)
{
	(void)ctx;
	uint32_t i = seq - k_base;
	if (i >= k_nsub) {
		return -1;
	}
	while (block && i >= k_done) {
		gpu_step();
	}
	return i < k_done;
}

static void
ring_test(int rounds)
{
	static struct om_ibring r;
	static struct {
		uint64_t start, end;
	} use[MAXSUB];
	uint64_t total = 0;
	for (int round = 0; round < rounds && g_bad == 0; round++) {
		k_base = 0xfffff000u + (uint32_t)rnd(0x2000);
		k_nsub = k_done = 0;
		memset(k_abort_at, 0, sizeof(k_abort_at));
		uint64_t size = 4096 + 64 * (uint64_t)rnd(1024);
		om_ibring_init(&r, size);
		CHECK(om_ibring_alloc(&r, size + 64, ring_wait, NULL) == -1, "oversized allocation succeeded");
		for (int n = 0; n < 1500 && k_nsub < MAXSUB; n++) {
			uint64_t len = rnd(8) ? 4 + rnd(2048) : 1 + rnd((uint32_t)r.size);
			int64_t off = om_ibring_alloc(&r, len, ring_wait, NULL);
			CHECK(off >= 0 && (off & 63) == 0 && (uint64_t)off + len <= r.size, "alloc %llu: %lld (size %llu)",
			    (unsigned long long)len, (long long)off, (unsigned long long)r.size);
			if (off < 0) {
				break;
			}
			uint64_t end = (uint64_t)off + ((len + 63) & ~63ull);
			for (uint32_t i = k_done; i < k_nsub; i++) {
				CHECK(end <= use[i].start || (uint64_t)off >= use[i].end,
				    "ring: [%llx,%llx) overlaps unfinished submit %u [%llx,%llx)", (unsigned long long)off,
				    (unsigned long long)end, i, (unsigned long long)use[i].start, (unsigned long long)use[i].end);
			}
			uint32_t i = k_nsub++;
			k_aborted[i] = 0;
			use[i].start = (uint64_t)off;
			use[i].end = end;
			om_ibring_push(&r, (uint64_t)off, len, seq_of(i));
			total += len;
			for (uint32_t s = rnd(3); s; s--) {
				gpu_step();
			}
		}
	}
	printf("m10-host: IB ring: %d rounds, %llu bytes allocated: %s\n", rounds, (unsigned long long)total,
	    g_bad ? "FAIL" : "ok");
}

/* ------------------------------------------------------------ SUBMIT2 list limits */

static void
reslist_test(void)
{
	static struct om_resin in[3 * OM_MAXRES];
	static struct om_resent out[OM_MAXRES];
	/* OGPU_MAXRES distinct imports fit, one more does not (the command buffer fails cleanly) */
	for (uint32_t i = 0; i <= OM_MAXRES; i++) {
		in[i] = (struct om_resin){ 100 + i, 1, 1, (uint8_t)(i & 1) };
	}
	CHECK(om_reslist_build(in, OM_MAXRES, out, OM_MAXRES) == (int)OM_MAXRES, "64 imports not listed");
	CHECK(om_reslist_build(in, OM_MAXRES + 1, out, OM_MAXRES) == -1, "65 imports listed");
	/* repeats (views) and non-imports do not count; flags are ORed */
	uint32_t n = 0;
	for (uint32_t i = 0; i < OM_MAXRES; i++) {
		in[n++] = (struct om_resin){ 100 + i, 1, 1, 0 };
		in[n++] = (struct om_resin){ 500 + i, 0, (uint8_t)(i & 1), 1 };     /* buffer / copied surface */
		in[n++] = (struct om_resin){ 100 + i, 1, 1, (uint8_t)(i == 7) };    /* a view of it */
	}
	in[n++] = (struct om_resin){ 0, 1, 1, 1 };      /* no GPU memory */
	int k = om_reslist_build(in, n, out, OM_MAXRES);
	CHECK(k == (int)OM_MAXRES, "with repeats: %d entries", k);
	for (int e = 0; e < k; e++) {
		uint32_t want = OM_RES_READ | (out[e].handle == 107 ? OM_RES_WRITE : 0u);
		CHECK(out[e].handle == 100u + (uint32_t)e && out[e].flags == want, "entry %d: handle %u flags %u", e,
		    out[e].handle, out[e].flags);
	}
	CHECK(om_reslist_build(in, 0, out, OM_MAXRES) == 0, "empty list");
	/* the early-return rule */
	struct om_resin w[2] = { { 1, 1, 1, 1 }, { 2, 0, 1, 0 } };
	CHECK(om_submit_return_early(3, 2, 2, 0, w, 2), "SUBMIT2, imported target, copied surface only read");
	CHECK(!om_submit_return_early(2, 2, 0, 0, w, 2), "API 2");
	CHECK(!om_submit_return_early(3, 2, 1, 0, w, 2), "one SUBMIT_ASYNC (ENOTTY fallback)");
	CHECK(!om_submit_return_early(3, 2, 2, 1, w, 2), "failed");
	w[1].written = 1;
	CHECK(!om_submit_return_early(3, 2, 2, 0, w, 2), "copied surface written");
	w[1].surf = 0;
	CHECK(om_submit_return_early(3, 2, 2, 0, w, 2), "written plain buffer");
	printf("m10-host: SUBMIT2 lists: OGPU_MAXRES limit, repeats, flags, early-return rule: %s\n", g_bad ? "FAIL" : "ok");
}

int
main(int argc, char **argv)
{
	reslist_test();
	int rounds = argc > 1 ? atoi(argv[1]) : 3000;
	sched_rounds(rounds);
	ring_test(rounds / 30 + 1);
	return g_bad ? 1 : 0;
}
