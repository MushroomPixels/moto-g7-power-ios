/*
 * OceanMetal: resource lifetime and memory for a long-running compositor
 * (docs/metal-m10.md section 5). The bundle side of omlife.c:
 *   - the IOSurface import cache (om_impc) over OGPU_IMPORT / OGPU_FREE,
 *     used by surface.c's om_surf_gpu / surf_destroy;
 *   - this process' GPU handles and bytes (om_usage, from gpu_alloc /
 *     gpu_free and the imports) and a periodic usage line
 *     (OCEANMETAL_USAGE_S seconds, default 20, 0 off; also after the first
 *     pressure events and memory warnings);
 *   - memory warnings (DISPATCH_SOURCE_TYPE_MEMORYPRESSURE, warn or critical):
 *     every idle import, the command stream pool (cmdbuf.c) and the
 *     set*Bytes arena pool (render.c) are released; the private
 *     -oceanSimulateMemoryWarning does the same for mtl-probe --soak;
 *   - OCEANMETAL_TEST_HANG_AT=N[,M]: a GPU hang (the CP_WAIT_REG_MEM of
 *     -oceanEncodeGPUHang:) appended to the Nth commit with draws (then every
 *     Mth) of this process, e.g. backboardd, and what became of it and of the
 *     command buffers after it logged ("test hang: ..."), for the phone test of
 *     docs/metal-m10.md 5.3;
 *   - OCEANMETAL_IMPORT_CACHE=COUNT[,MB]: the idle import limits (0: none).
 * SPDX-License-Identifier: MIT
 */
#include "om_obj.h"
#include "omlife.h"

static os_unfair_lock g_life_lock;      /* g_impc (taken after g_gpu_lock, before g_usage_lock) */
static os_unfair_lock g_usage_lock;     /* g_usage */
static struct om_impc g_impc;
static struct om_usage g_usage;
static uint32_t g_usage_gen;
static int g_life_ready;
static uint64_t g_ncommit, g_nwarn;
static uint64_t g_log_ms, g_usage_s = ~0ull;
static uint32_t g_npressure_logged;
static uint32_t g_queue_peak;

/* ------------------------------------------------------------ cache ops (life lock held) */

static int
op_import(void *ctx, uint32_t sid, uint32_t *handle, uint64_t *ga, uint64_t *size)
{
	(void)ctx;
	struct ogpu_import im = { OGPU_IMPORT_SURFACE, sid, 0, 0, 0, 0 };
	if (g_fd < 0) {
		return OM_ENXIO;
	}
	uint64_t t0 = mach_absolute_time();
	int r = ioctl(g_fd, OGPU_IMPORT, &im);
	OM_PERF_ADD(imports, 1);
	OM_PERF_ADD(import_ticks, mach_absolute_time() - t0);
	if (r != 0) {
		int e = *__error();
		return e ? e : OM_EINVAL;
	}
	*handle = im.handle;
	*ga = im.gpu_addr;
	*size = im.size;
	om_life_note(im.handle, OM_USE_IMPORT, im.size);
	return 0;
}

static void
op_free(void *ctx, uint32_t h)
{
	(void)ctx;
	uint64_t t0 = mach_absolute_time();
	gpu_free(h);
	OM_PERF_ADD(import_frees, 1);
	OM_PERF_ADD(import_free_ticks, mach_absolute_time() - t0);
}
static void op_retain(void *ctx, void *s) { (void)ctx; (void)CFRetain(s); }
static void op_release(void *ctx, void *s) { (void)ctx; CFRelease(s); }
static int op_orphan(void *ctx, void *s) { (void)ctx; return CFGetRetainCount(s) <= 1; }

static const struct om_impc_ops g_impc_ops = { op_import, op_free, op_retain, op_release, op_orphan };

int
om_life_import_private(void *surf, uint32_t *handle, uint64_t *gpu_addr, uint64_t *size)
{
	return surf ? op_import(NULL, IOSurfaceGetID(surf), handle, gpu_addr, size) : OM_EINVAL;
}

static uint64_t
env_u(const char *name, uint64_t def, const char **rest)
{
	const char *e = getenv(name);
	if (rest) {
		*rest = NULL;
	}
	if (e == NULL || *e < '0' || *e > '9') {
		return def;
	}
	uint64_t v = 0;
	for (; *e >= '0' && *e <= '9' && v < 1000000000ull; e++) {
		v = v * 10 + (uint64_t)(*e - '0');
	}
	if (rest) {
		*rest = e;
	}
	return v;
}

/* life lock held */
static void
life_setup(void)
{
	if (g_life_ready) {
		return;
	}
	g_life_ready = 1;
	om_impc_init(&g_impc, &g_impc_ops, NULL, g_gpu_gen);
	const char *rest;
	uint64_t n = env_u("OCEANMETAL_IMPORT_CACHE", OM_IMPC_IDLE_MAX, &rest);
	uint64_t mb = OM_IMPC_IDLE_MB;
	if (rest && *rest == ',' && rest[1] >= '0' && rest[1] <= '9') {
		mb = 0;
		for (const char *p = rest + 1; *p >= '0' && *p <= '9' && mb < 100000; p++) {
			mb = mb * 10 + (uint64_t)(*p - '0');
		}
	}
	om_impc_limits(&g_impc, n > 64 ? 64 : (uint32_t)n, mb << 20, OM_IMPC_IDLE_COMMITS, OM_IMPC_IDLE_MS);
	struct line l;
	line_begin(&l);
	put_s(&l, "import cache: one OGPU_IMPORT per IOSurface, shared by its textures; idle ones kept for up to ");
	put_u(&l, OM_IMPC_IDLE_COMMITS);
	put_s(&l, " commits / ");
	put_u(&l, OM_IMPC_IDLE_MS);
	put_s(&l, " ms, at most ");
	put_u(&l, g_impc.idle_max);
	put_s(&l, " and ");
	put_u(&l, mb);
	put_s(&l, " MB (OCEANMETAL_IMPORT_CACHE=COUNT[,MB]), dropped when nobody else holds the surface");
	line_emit(&l);
}

/* ------------------------------------------------------------ usage */

void
om_life_note(uint32_t h, int kind, uint64_t bytes)
{
	os_unfair_lock_lock(&g_usage_lock);
	if (g_usage_gen != g_gpu_gen) {
		om_usage_reset(&g_usage);       /* a re-open: the old client's handles are gone */
		g_usage_gen = g_gpu_gen;
	}
	om_usage_add(&g_usage, h, (uint32_t)kind, bytes);
	os_unfair_lock_unlock(&g_usage_lock);
}

void
om_life_note_free(uint32_t h)
{
	os_unfair_lock_lock(&g_usage_lock);
	if (g_usage_gen == g_gpu_gen) {
		om_usage_free(&g_usage, h);
	}
	os_unfair_lock_unlock(&g_usage_lock);
}

uint32_t
om_life_handles(uint32_t *peak)
{
	os_unfair_lock_lock(&g_usage_lock);
	uint32_t n = g_usage_gen == g_gpu_gen ? om_usage_handles(&g_usage) : 0;
	*peak = g_usage.peak_handles;
	os_unfair_lock_unlock(&g_usage_lock);
	return n;
}

/* Out of handles or GPU memory (no lock held): free what the driver keeps for later (idle imports,
 * pooled command streams, pooled set*Bytes arenas); ROUND 1 also lets in-flight command buffers
 * retire (they release what they used, cmdbuf.c om_wait_retire). Returns how many went (0: a
 * retry is pointless). Logged (the first 8 times, then every 64th). */
static uint32_t g_nrelief, g_nrelief_skipped;
static uint64_t g_relief_wait_ms;       /* the last round-1 wait */

uint32_t
om_life_relief(int round)
{
	uint32_t ni = 0, ns = 0, na = 0, nr = 0;
	if (round == 0) {
		os_unfair_lock_lock(&g_life_lock);
		ni = g_life_ready ? om_impc_trim(&g_impc, 1, OM_EVICT_PRESSURE) : 0;
		os_unfair_lock_unlock(&g_life_lock);
		ns = om_cmdbuf_trim();
		na = om_render_trim();
		na += om_res_trim();    /* empty small-resource slabs */
	} else {
		/* boot 125: 513 reliefs, each round 1 up to 100 ms of a frame. One wait per second at most:
		 * a pressure that a wait did not end a moment ago is not ended by the next one either, and
		 * the caller falls back (IOSurface backing, objects.c) or gives up at once instead */
		uint64_t now = om_now_ms(), last = __atomic_load_n(&g_relief_wait_ms, __ATOMIC_RELAXED);
		if (last && now - last < 1000) {
			uint32_t k = __atomic_fetch_add(&g_nrelief_skipped, 1, __ATOMIC_RELAXED);
			if (k < 4 || (k & 255) == 0) {
				logf2("GPU handles / memory exhausted: no second wait for in-flight work within a second",
				    "; skipped so far ", (uint64_t)k + 1, NULL, 0);
				om_res_census(" (relief wait skipped)");
			}
			return 0;
		}
		__atomic_store_n(&g_relief_wait_ms, now, __ATOMIC_RELAXED);
		nr = om_wait_retire(100);
	}
	uint32_t n = __atomic_fetch_add(&g_nrelief, 1, __ATOMIC_RELAXED);
	if (n < 8 || (n & 63) == 0) {
		struct line l;
		line_begin(&l);
		put_s(&l, "GPU handles / memory exhausted: ");
		if (round == 0) {
			put_s(&l, "freed ");
			put_u(&l, ni);
			put_s(&l, " idle imports, ");
			put_u(&l, ns);
			put_s(&l, " pooled command streams, ");
			put_u(&l, na);
			put_s(&l, " pooled arenas");
		} else {
			put_s(&l, "waited for in-flight command buffers to retire: ");
			put_u(&l, nr);
		}
		put_s(&l, "; retrying (times so far ");
		put_u(&l, n + 1);
		put_s(&l, ")");
		line_emit(&l);
		if (n < 4 || (n & 255) == 0) {
			om_res_census(" (handles / memory exhausted)");
		}
	}
	return ni + ns + na + nr;
}

static void
put_mb(struct line *l, uint64_t bytes)
{
	uint64_t t = (bytes * 10 + (1u << 19)) >> 20;   /* tenths of a MB */
	put_u(l, t / 10);
	put_s(l, ".");
	put_u(l, t % 10);
	put_s(l, " MB");
}

static void
log_usage(const char *why)
{
	os_unfair_lock_lock(&g_life_lock);
	struct {                        /* the counters, formatted without the lock */
		uint32_t nidle;
		uint64_t idle_bytes, ncreated, nreused, nreused_seed, nfailed, nretry_ok, nevict[OM_EVICT_N];
	} c = { g_impc.nidle, g_impc.idle_bytes, g_impc.ncreated, g_impc.nreused, g_impc.nreused_seed, g_impc.nfailed,
		g_impc.nretry_ok, { 0 } };
	for (int i = 0; i < OM_EVICT_N; i++) {
		c.nevict[i] = g_impc.nevict[i];
	}
	os_unfair_lock_unlock(&g_life_lock);
	os_unfair_lock_lock(&g_usage_lock);
	uint32_t na = g_usage.n[OM_USE_ALLOC], ni = g_usage.n[OM_USE_IMPORT], peak = g_usage.peak_handles;
	uint64_t ba = g_usage.bytes[OM_USE_ALLOC], bi = g_usage.bytes[OM_USE_IMPORT], bpeak = g_usage.peak_bytes;
	os_unfair_lock_unlock(&g_usage_lock);
	struct line l;
	line_begin(&l);
	put_s(&l, "usage");
	put_s(&l, why);
	put_s(&l, ": commits ");
	put_u(&l, __atomic_load_n(&g_ncommit, __ATOMIC_RELAXED));
	put_s(&l, "; handles ");
	put_u(&l, na + ni);
	put_s(&l, " (peak ");
	put_u(&l, peak);
	put_s(&l, ", kernel limit ");
	put_u(&l, g_kernel_handles);
	put_s(&l, g_kernel_handles_own ? " for this client): allocs " : " for all): allocs ");
	put_u(&l, na);
	put_s(&l, " ");
	put_mb(&l, ba);
	put_s(&l, ", imports ");
	put_u(&l, ni);
	put_s(&l, " ");
	put_mb(&l, bi);
	put_s(&l, " (idle ");
	put_u(&l, c.nidle);
	put_s(&l, " ");
	put_mb(&l, c.idle_bytes);
	put_s(&l, "), peak ");
	put_mb(&l, bpeak);
	put_s(&l, "; imports created ");
	put_u(&l, c.ncreated);
	put_s(&l, " reused ");
	put_u(&l, c.nreused);
	put_s(&l, " (seed changed ");
	put_u(&l, c.nreused_seed);
	put_s(&l, "), freed orphan/age/cap/pressure/trim/stale ");
	for (int i = 0; i < OM_EVICT_N; i++) {
		put_u(&l, c.nevict[i]);
		put_s(&l, i + 1 < OM_EVICT_N ? "/" : "");
	}
	put_s(&l, ", failed ");
	put_u(&l, c.nfailed);
	put_s(&l, " (retry ok ");
	put_u(&l, c.nretry_ok);
	put_s(&l, "); queue peak ");
	put_u(&l, __atomic_load_n(&g_queue_peak, __ATOMIC_RELAXED));
	put_s(&l, "; memory warnings ");
	put_u(&l, g_nwarn);
	line_emit(&l);
	om_res_census(why);
}

/* ------------------------------------------------------------ imports (surface.c, gpu lock held) */

int
om_life_import(void *surf, uint32_t *h, uint64_t *ga, uint64_t *size)
{
	os_unfair_lock_lock(&g_life_lock);
	life_setup();
	uint64_t np0 = g_impc.npressure;
	struct om_imp *e = NULL;
	int r = om_impc_acquire(&g_impc, IOSurfaceGetID(surf), surf, IOSurfaceGetSeed(surf), g_gpu_gen, &e);
	int pressure = g_impc.npressure != np0;
	if (r == 0) {
		*h = e->handle;
		*ga = e->gpu_addr;
		*size = e->size;
	}
	os_unfair_lock_unlock(&g_life_lock);
	if (pressure && g_npressure_logged++ < 8) {
		log_usage(r == 0 ? " (import under pressure: idle imports freed, retried: ok)"
				 : " (import under pressure: idle imports freed, retried: failed)");
	}
	return r;
}

void
om_life_unimport(void *surf, uint32_t h, uint32_t gen)
{
	if (surf == NULL || h == 0) {
		return;
	}
	uint32_t sid = IOSurfaceGetID(surf);
	os_unfair_lock_lock(&g_life_lock);
	life_setup();
	struct om_imp *e = NULL;
	for (uint32_t i = 0; i < OM_IMPC_MAX && e == NULL; i++) {
		struct om_imp *x = &g_impc.ent[i];
		if (x->refs && x->sid == sid && x->handle == h && x->gen == gen) {
			e = x;
		}
	}
	if (e) {
		om_impc_release(&g_impc, e);
	} else if (gen == g_gpu_gen) {
		gpu_free(h);    /* not the cache's (cannot happen): free it as before */
	}
	os_unfair_lock_unlock(&g_life_lock);
}

int
om_life_holds(void *surf)
{
	if (surf == NULL) {
		return 0;
	}
	uint32_t sid = IOSurfaceGetID(surf);
	int held = 0;
	os_unfair_lock_lock(&g_life_lock);
	for (uint32_t i = 0; g_life_ready && i < OM_IMPC_MAX && !held; i++) {
		held = g_impc.ent[i].surf == surf || (g_impc.ent[i].surf && g_impc.ent[i].sid == sid);
	}
	os_unfair_lock_unlock(&g_life_lock);
	return held;
}

/* free idle imports under pressure (gpu_alloc failed): how many */
uint32_t
om_life_reclaim(void)
{
	os_unfair_lock_lock(&g_life_lock);
	uint32_t n = g_life_ready ? om_impc_trim(&g_impc, 1, OM_EVICT_PRESSURE) : 0;
	if (n) {
		g_impc.npressure++;
	}
	os_unfair_lock_unlock(&g_life_lock);
	return n;
}

/* ------------------------------------------------------------ memory warnings */


#define DISPATCH_MEMORYPRESSURE_WARN     0x02ul
#define DISPATCH_MEMORYPRESSURE_CRITICAL 0x04ul

void
om_life_memory_warning(unsigned long level)
{
	os_unfair_lock_lock(&g_life_lock);
	uint64_t b0 = g_impc.idle_bytes;
	uint32_t ni = g_life_ready ? om_impc_trim(&g_impc, 1, OM_EVICT_TRIM) : 0;
	uint64_t freed = b0 - g_impc.idle_bytes;
	g_nwarn++;
	uint64_t nw = g_nwarn;
	os_unfair_lock_unlock(&g_life_lock);
	uint32_t ns = om_cmdbuf_trim();
	uint32_t na = om_render_trim() + om_res_trim();
	if (nw <= 16 || (nw & 63) == 0) {
		struct line l;
		line_begin(&l);
		put_s(&l, "memory warning (");
		put_s(&l, level & DISPATCH_MEMORYPRESSURE_CRITICAL ? "critical" : level & DISPATCH_MEMORYPRESSURE_WARN ? "warn"
			  : "simulated");
		put_s(&l, ", #");
		put_u(&l, nw);
		put_s(&l, "): freed ");
		put_u(&l, ni);
		put_s(&l, " idle imports (");
		put_mb(&l, freed);
		put_s(&l, "), ");
		put_u(&l, ns);
		put_s(&l, " pooled command streams, ");
		put_u(&l, na);
		put_s(&l, " pooled set*Bytes arenas");
		line_emit(&l);
		if (nw <= 4) {
			log_usage(" (after the memory warning)");
		}
	}
}

static void
pressure_event(void *ctx)
{
	unsigned long lv = dispatch_source_get_data(ctx);
	if (lv & (DISPATCH_MEMORYPRESSURE_WARN | DISPATCH_MEMORYPRESSURE_CRITICAL)) {
		om_life_memory_warning(lv);
	}
}

void
om_life_init(void)
{
	static int done;
	if (__atomic_exchange_n(&done, 1, __ATOMIC_ACQ_REL)) {
		return;
	}
	dispatch_queue_t q = dispatch_queue_create("com.ocean.metal.memorypressure", NULL);
	void *src = q ? dispatch_source_create(&_dispatch_source_type_memorypressure, 0,
	    DISPATCH_MEMORYPRESSURE_WARN | DISPATCH_MEMORYPRESSURE_CRITICAL, q) : NULL;
	if (src == NULL) {
		om_log("memory warnings: no DISPATCH_SOURCE_TYPE_MEMORYPRESSURE source: pools are only capped", NULL);
		return;
	}
	dispatch_set_context(src, src);
	dispatch_source_set_event_handler_f(src, pressure_event);
	dispatch_resume(src);
}

/* ------------------------------------------------------------ per commit: clock, usage line, test hang */

static struct om_hang_spec g_hang;
static int g_hang_ready;
static uint64_t g_ngpu_commits;
static struct om_cb *g_hang_cb;         /* the latest command buffer given the hang, until it finishes */
static uint64_t g_hang_ms, g_hang_k;
static uint32_t g_after_hang;           /* command buffers finished since then, until one completes */
static uint32_t g_after_fail;
static int g_watch_after;
static os_unfair_lock g_hang_lock;


void
om_life_commit(struct om_cb *c, uint32_t queued)
{
	(void)__atomic_add_fetch(&g_ncommit, 1, __ATOMIC_RELAXED);
	uint64_t now = om_now_ms();
	uint32_t pk = __atomic_load_n(&g_queue_peak, __ATOMIC_RELAXED);
	if (queued > pk) {
		__atomic_store_n(&g_queue_peak, queued, __ATOMIC_RELAXED);
	}
	os_unfair_lock_lock(&g_life_lock);
	life_setup();
	if (g_impc.gen != g_gpu_gen) {
		om_impc_new_gen(&g_impc, g_gpu_gen);
	}
	om_impc_tick(&g_impc, now);
	if (g_usage_s == ~0ull) {
		g_usage_s = env_u("OCEANMETAL_USAGE_S", 20, NULL);
		g_log_ms = now;
	}
	int dolog = g_usage_s && now - g_log_ms >= g_usage_s * 1000u;
	if (dolog) {
		g_log_ms = now;
	}
	os_unfair_lock_unlock(&g_life_lock);
	if (dolog) {
		log_usage("");
	}

	/* OCEANMETAL_TEST_HANG_AT: only commits with draws count (CoreAnimation's frames) */
	if (!__atomic_load_n(&g_hang_ready, __ATOMIC_ACQUIRE)) {
		os_unfair_lock_lock(&g_hang_lock);
		if (!g_hang_ready) {
			const char *e = getenv("OCEANMETAL_TEST_HANG_AT");
			if (om_hang_parse(&g_hang, e)) {
				logf2("OCEANMETAL_TEST_HANG_AT: a GPU hang (CP_WAIT_REG_MEM that never matches) goes into commit with draws",
				    " #", g_hang.at, g_hang.every ? ", then every " : NULL, g_hang.every);
			} else if (e) {
				om_log("OCEANMETAL_TEST_HANG_AT: not N or N,M: ignored", NULL);
			}
			__atomic_store_n(&g_hang_ready, 1, __ATOMIC_RELEASE);
		}
		os_unfair_lock_unlock(&g_hang_lock);
	}
	if (g_hang.at == 0 || c == NULL || c->ndraws == 0 || cb_dw_pos(c) == 0) {
		return;
	}
	uint64_t k = __atomic_add_fetch(&g_ngpu_commits, 1, __ATOMIC_RELAXED);
	if (!om_hang_due(&g_hang, k)) {
		return;
	}
	int ok = om_cb_encode_hang(c);
	os_unfair_lock_lock(&g_hang_lock);
	if (ok) {
		g_hang_cb = c;
		g_hang_ms = now;
		g_hang_k = k;
		g_after_hang = g_after_fail = 0;
		g_watch_after = 0;
	}
	os_unfair_lock_unlock(&g_hang_lock);
	struct line l;
	line_begin(&l);
	put_s(&l, "test hang: commit with draws #");
	put_u(&l, k);
	put_s(&l, ok ? ": GPU hang appended; expected: this command buffer Error, MTLCommandBufferError 2 (Timeout) after "
		       "about the GPU timeout + recovery (ms "
		     : ": could not append the hang (no GPU, stream full)");
	if (ok) {
		put_u(&l, om_gpu_timeout_ms());
		put_s(&l, "), the ones queued behind it Error 1 (victims), then frames Completed again");
	}
	line_emit(&l);
}

/* cmdbuf.c cb_finish: what became of the hang command buffer and the ones after it */
void
om_life_cb_done(struct om_cb *c, int ok)
{
	if (!__atomic_load_n(&g_hang_ready, __ATOMIC_ACQUIRE) || g_hang.at == 0) {
		return;
	}
	os_unfair_lock_lock(&g_hang_lock);
	int is_hang = c == g_hang_cb, watch = g_watch_after;
	uint64_t ms = om_now_ms() - g_hang_ms, k = g_hang_k;
	uint32_t after = 0, fails = 0;
	if (is_hang) {
		g_hang_cb = NULL;
		g_watch_after = 1;
	} else if (watch) {
		after = ++g_after_hang;
		fails = g_after_fail += !ok;
		if (ok || after >= 4096) {
			g_watch_after = 0;
		}
	}
	os_unfair_lock_unlock(&g_hang_lock);
	if (!is_hang && !(watch && (ok || after >= 4096 || (!ok && fails <= 4)))) {
		return;
	}
	struct line l;
	line_begin(&l);
	put_s(&l, "test hang: ");
	if (is_hang) {
		put_s(&l, "hang commit #");
		put_u(&l, k);
		put_s(&l, ok ? ": Completed (UNEXPECTED: the kernel did not end it)" : ": Error, MTLCommandBufferError ");
		if (!ok) {
			put_u(&l, (uint64_t)om_fail_code(c->fail));
			put_s(&l, c->fail == OM_FAIL_TIMEOUT ? " (Timeout: expected)" : c->fail == OM_FAIL_DEVLOST
				  ? " (GPU lost: no oceanrecover=1?)" : " (expected 2, Timeout)");
		}
	} else if (!ok && after < 4096) {
		put_s(&l, "command buffer after the hang: Error, MTLCommandBufferError ");
		put_u(&l, (uint64_t)om_fail_code(c->fail));
		put_s(&l, c->fail == OM_FAIL_VICTIM ? " (victim of the recovery: expected)" : c->fail == OM_FAIL_DEVLOST
			  ? " (GPU lost: refused)" : "");
	} else if (ok) {
		put_s(&l, "recovered: the first command buffer Completed after the hang commit #");
		put_u(&l, k);
		put_s(&l, ", ");
		put_u(&l, after - 1);
		put_s(&l, " failed in between");
	} else {
		put_s(&l, "NOT recovered: 4096 command buffers failed after the hang commit #");
		put_u(&l, k);
	}
	put_s(&l, ", ms since the hang ");
	put_u(&l, ms);
	line_emit(&l);
}

/* -oceanUsageCounters:count: (mtl-probe --soak): fills OUT[0..N) and returns how many were filled:
 * handles, alloc handles, alloc bytes, import handles, import bytes, idle imports, idle bytes,
 * imports created, reused, failed, freed (all reasons), memory warnings, peak handles, queue peak */
uint32_t
om_life_counters(uint64_t *out, uint32_t n)
{
	uint64_t v[14];
	os_unfair_lock_lock(&g_life_lock);
	life_setup();
	uint64_t freed = 0;
	for (int i = 0; i < OM_EVICT_N; i++) {
		freed += g_impc.nevict[i];
	}
	v[5] = g_impc.nidle;
	v[6] = g_impc.idle_bytes;
	v[7] = g_impc.ncreated;
	v[8] = g_impc.nreused;
	v[9] = g_impc.nfailed;
	v[10] = freed;
	v[11] = g_nwarn;
	os_unfair_lock_unlock(&g_life_lock);
	os_unfair_lock_lock(&g_usage_lock);
	v[0] = om_usage_handles(&g_usage);
	v[1] = g_usage.n[OM_USE_ALLOC];
	v[2] = g_usage.bytes[OM_USE_ALLOC];
	v[3] = g_usage.n[OM_USE_IMPORT];
	v[4] = g_usage.bytes[OM_USE_IMPORT];
	v[12] = g_usage.peak_handles;
	os_unfair_lock_unlock(&g_usage_lock);
	v[13] = __atomic_load_n(&g_queue_peak, __ATOMIC_RELAXED);
	uint32_t k = n < 14 ? n : 14;
	for (uint32_t i = 0; i < k; i++) {
		out[i] = v[i];
	}
	return k;
}

void om_life_log_usage(const char *why) { log_usage(why); }
