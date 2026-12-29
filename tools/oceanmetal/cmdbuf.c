/*
 * OceanMetal command queue and command buffer: the contract CoreAnimation's
 * MetalContext relies on (docs/metal-ca-compositing.md sections 1.3, 1.6, 3),
 * and how command buffers reach the GPU (docs/metal-m10.md).
 *
 * A command buffer is a list of steps: GPU work (a range of the indirect
 * buffer the render encoder fills) and CPU work (blit.c's copies), run in
 * the order they were encoded. Around each GPU range the resources the
 * command buffer references (cb_use: render targets, sampled textures, and
 * the buffers M8 draws read) are synced: before it, those the CPU changed are
 * cleaned / copied to the GPU (res_flush; IOSurface textures are re-read on
 * the first range of every commit, shadow buffers on every range because
 * -contents writes are not tracked); after it, those the GPU wrote are
 * invalidated / copied back (res_invalidate). Nothing else is touched.
 *
 * Asynchronous path (M10; /dev/oceangpu API >= 2 with OGPU_SUBMIT_ASYNC +
 * OGPU_WAIT, the IB ring allocated, not -oceanSetLegacyCommits:YES):
 *   - -commit turns the steps into m10core.c segments and appends the command
 *     buffer to the device-wide om_sched queue, which submits every GPU range
 *     that may start (copying it into the IB ring g_ib) and returns; the
 *     command buffer is retained until it retired.
 *   - CPU steps: a step runs only once its command buffer is the oldest
 *     unfinished one and its own earlier GPU work has finished and been
 *     invalidated / copied back; until then the queue stops there, so later
 *     GPU ranges, and every later command buffer, start after it. Command
 *     buffers whose GPU work writes a copied resource (a shadow, or an
 *     IOSurface the kernel could not import) also keep later command buffers
 *     that reference that resource from starting until they retired, so that
 *     a copy-in never races the GPU writing the copy.
 *   - One completion thread per process (pthread, started at the first such
 *     commit) loops: OGPU_WAIT (1 s steps) on the oldest unfinished command
 *     buffer's fence, then retires every finished command buffer in commit
 *     order (copy-back / invalidate, status, IOSurface use counts, completed
 *     handlers) and starts what became startable (CPU steps, later ranges).
 *     With nothing queued it sleeps on a semaphore that -commit signals.
 *   - API 3: every GPU range goes out with OGPU_SUBMIT2 instead, listing each
 *     imported IOSurface the command buffer uses (READ, plus WRITE when the
 *     GPU writes it; m10core.c om_reslist_build). The kernel then does the
 *     cache maintenance for those (the driver's OGPU_SYNC clean is skipped)
 *     and records the submit on each surface, so SwapEnd waits for it. The
 *     invalidate after completion stays (CPU readers). A kernel answering
 *     ENOTTY switches the process back to SUBMIT_ASYNC.
 *   - -waitUntilCompleted waits on the command buffer's fence (OGPU_WAIT) and
 *     then for its retirement; -commitAndWaitUntilSubmitted (YES) returns
 *     once the command buffer is queued when the kernel fences the display
 *     for it (om_submit_return_early: SUBMIT2 only, every written IOSurface
 *     imported), else after completion as before (K3).
 * Synchronous path (API 1 kernels, legacy mode, no IB ring or no thread):
 * -commit runs everything on the calling thread with OGPU_SUBMIT through
 * g_ring and returns after the GPU finished, as in M6-M9 (after draining the
 * asynchronous queue, so order holds when the mode changes).
 *
 * Handlers: the scheduled handlers when every segment has started (or at the
 * end of a synchronous commit), the completed handlers at retirement; each
 * runs once, in the order added, in a work item on the queue's completion
 * queue (-setCompletionQueue:) or the driver's own serial queue, never on the
 * thread that called -commit (CoreAnimation's render thread holds locks its
 * handlers take). On a serial queue the scheduled ones come first. A handler
 * added later is dispatched at once. -waitUntilCompleted waits for the
 * status, not for the handlers (as in Metal).
 *
 * Status: NotEnqueued 0 -> Enqueued 1 (enqueue) -> Committed 2 -> Scheduled 3
 * (every segment started) -> Completed 4 or Error 5 (-error is then an NSError
 * in MTLCommandBufferErrorDomain with Metal's codes, m10core.h om_fail_code:
 * 2 Timeout: the kernel aborted it after it hung / ran past its limit, or the
 * driver's watchdog gave up on it; 1 Internal: aborted as the victim of
 * another submit's recovery, or a driver error; 4 AccessRevoked: refused at
 * once because the GPU is hung / not ready / /dev/oceangpu is gone; 8
 * OutOfMemory; 9 InvalidResource).
 *
 * Robustness (docs/metal-m10.md "Robustness"): every submit carries the
 * per-command-buffer GPU timeout (OCEANMETAL_GPU_TIMEOUT_MS, default 2000,
 * 1..10000) as the kernel's time limit; the completion thread and every
 * waiter wait in bounded steps, and a watchdog (2 x timeout + 1 s without
 * the head command buffer's fence moving) fails it if the kernel does not.
 * While the device is lost (om_health: EIO / ENXIO / EBADF from a submit,
 * OGPU_INFO ready 0 after an abort, or the watchdog) new command buffers fail
 * at once with AccessRevoked; an OGPU_INFO probe at most every 500 ms (from
 * -commit) lifts that when the kernel says ready again (re-opening
 * /dev/oceangpu if the descriptor died). kernelStartTime is commit,
 * kernelEndTime = GPUStartTime the first submit, GPUEndTime retirement, in
 * seconds of the host time base (mach_absolute_time), as CACurrentMediaTime
 * counts.
 *
 * SPDX-License-Identifier: MIT
 */
#include "om_obj.h"
#include "omlife.h"
#include "om_surfplan.h"     /* OM_SURF_SCANOUT */

/* ------------------------------------------------------------ time */

static struct mach_timebase_info g_tb;

static double
host_seconds(uint64_t t)
{
	if (g_tb.denom == 0) {
		(void)mach_timebase_info(&g_tb);
		if (g_tb.denom == 0) {
			g_tb.numer = g_tb.denom = 1;
		}
	}
	return (double)t * (double)g_tb.numer / (double)g_tb.denom * 1e-9;
}

uint64_t
om_now_ms(void)
{
	return (uint64_t)(host_seconds(mach_absolute_time()) * 1000.0);
}

/* the per-command-buffer GPU time limit: every submit's timeout_ms (the kernel's limit, counted
 * from when it is the oldest unfinished submit), from OCEANMETAL_GPU_TIMEOUT_MS (1..10000) */
static uint32_t g_timeout_ms;

uint32_t
om_gpu_timeout_ms(void)
{
	uint32_t t = __atomic_load_n(&g_timeout_ms, __ATOMIC_RELAXED);
	if (t) {
		return t;
	}
	const char *e = getenv("OCEANMETAL_GPU_TIMEOUT_MS");
	uint64_t v = 0;
	for (; e && *e >= '0' && *e <= '9' && v <= 10000; e++) {
		v = v * 10 + (uint64_t)(*e - '0');
	}
	t = v >= 1 && v <= 10000 ? (uint32_t)v : SUBMIT_TIMEOUT_MS;
	__atomic_store_n(&g_timeout_ms, t, __ATOMIC_RELAXED);
	logf2("GPU timeout per command buffer (OCEANMETAL_GPU_TIMEOUT_MS)", ": ms ", t, ", watchdog ms ", 2ull * t + 1000);
	return t;
}

/* the driver's own limit on one fence: the kernel ends a submit after its limit plus the hang
 * decode and recovery; beyond this it is not going to (OM_LOST_STUCK) */
static uint64_t watchdog_ms(void) { return 2ull * om_gpu_timeout_ms() + 1000; }

/* ------------------------------------------------------------ queue */

static id
new_queue(void)
{
	struct om_queue *q = calloc(1, sizeof(*q));
	om_ca_runtime_pipelines();      /* again, in case the global flags were reset since the device was made */
	return q ? om_create(K_QUEUE, q) : NULL;
}

static id dev_newCommandQueue(id self, SEL _cmd) { NOTE(self, _cmd); return new_queue(); }
static id dev_newCommandQueueWithMax(id self, SEL _cmd, uint64_t n) { (void)n; NOTE(self, _cmd); return new_queue(); }
static id dev_newCommandQueueWithDescriptor(id self, SEL _cmd, id d) { (void)d; NOTE(self, _cmd); return new_queue(); }

static void
set_dq(dispatch_queue_t *slot, dispatch_queue_t v)
{
	if (v) {
		dispatch_retain(v);
	}
	if (*slot) {
		dispatch_release(*slot);
	}
	*slot = v;
}

static void
queue_dealloc(id self, SEL _cmd)
{
	(void)_cmd;
	struct om_queue *q = ST(self, K_QUEUE);
	if (q) {
		set_obj(&q->label, NULL);
		set_dq(&q->completion, NULL);
		set_dq(&q->submission, NULL);
		free(q);
	}
	super_dealloc(self);
}

#define QSET(name, field) \
	static void queue_set_##name(id self, SEL _cmd, uint64_t v) { NOTE(self, _cmd); struct om_queue *q = ST(self, K_QUEUE); if (q) { q->field = v; } } \
	static uint64_t queue_get_##name(id self, SEL _cmd) { NOTE(self, _cmd); struct om_queue *q = ST(self, K_QUEUE); return q ? q->field : 0; }
QSET(gpuPriority, gpu_priority)
QSET(bgPriority, bg_priority)

static void
queue_setCompletionQueue(id self, SEL _cmd, dispatch_queue_t dq)
{
	NOTE(self, _cmd);
	struct om_queue *q = ST(self, K_QUEUE);
	if (q) {
		set_dq(&q->completion, dq);
	}
}

static void
queue_setSubmissionQueue(id self, SEL _cmd, dispatch_queue_t dq)
{
	NOTE(self, _cmd);
	struct om_queue *q = ST(self, K_QUEUE);
	if (q) {
		set_dq(&q->submission, dq);
	}
}

static dispatch_queue_t queue_completionQueue(id self, SEL _cmd) { NOTE(self, _cmd); struct om_queue *q = ST(self, K_QUEUE); return q ? q->completion : NULL; }
static dispatch_queue_t queue_submissionQueue(id self, SEL _cmd) { NOTE(self, _cmd); struct om_queue *q = ST(self, K_QUEUE); return q ? q->submission : NULL; }
static void queue_nop(id self, SEL _cmd) { NOTE(self, _cmd); }

static id
queue_commandBuffer(id self, SEL _cmd)
{
	uint64_t t0 = mach_absolute_time();
	NOTE(self, _cmd);
	struct om_queue *q = ST(self, K_QUEUE);
	struct om_cb *c = calloc(1, sizeof(*c));
	if (q == NULL || c == NULL) {
		free(c);
		return NULL;
	}
	q->ncb++;
	c->queue = objc_retain(self);
	c->steps_tail = &c->steps;
	id o = objc_autorelease(om_create(K_CB, c));
	OM_PERF_ADD(cb_new, 1);
	OM_PERF_ADD(cb_new_ticks, mach_absolute_time() - t0);
	return o;
}

static id queue_commandBufferWithDescriptor(id self, SEL _cmd, id d) { (void)d; return queue_commandBuffer(self, _cmd); }


/* ------------------------------------------------------------ command buffer: recording */

static int cb_status_get(struct om_cb *c) { return __atomic_load_n(&c->status, __ATOMIC_ACQUIRE); }
static void cb_status_set(struct om_cb *c, int st) { __atomic_store_n(&c->status, st, __ATOMIC_RELEASE); }

static void str_cat(char *d, uint32_t cap, uint32_t *n, const char *s);

void
cb_fail(struct om_cb *c, const char *why)
{
	if (!c->bad) {
		om_log("command buffer will fail: ", why);
		/* copied: WHY may be an emitter's message buffer (boot 119: the commit only said "something
		 * the driver does not support") */
		uint32_t n = 0;
		str_cat(c->bad_why, sizeof(c->bad_why), &n, "encode failed: ");
		str_cat(c->bad_why, sizeof(c->bad_why), &n, why ? why : "unknown");
	}
	c->bad = 1;
}

int
cb_use(struct om_cb *c, id obj, struct om_res *r, int gpu_writes)
{
	if (res_stale(r)) {     /* its handle belonged to a /dev/oceangpu open that is gone */
		if (!c->bad) {
			c->bad_fail = OM_FAIL_INVALID;
		}
		cb_fail(c, "a buffer or texture made before /dev/oceangpu was re-opened: its GPU memory is gone, recreate it");
		return 1;       /* the command buffer fails (InvalidResource); not a list overflow */
	}
	if (gpu_writes && om_root(r)->surf_mode == OM_SURF_SCANOUT) {
		c->sd_full = 1;         /* a GPU write other than a render pass's draws (cb_add_target) */
	}
	for (uint32_t i = 0; i < c->ntargets; i++) {
		if (c->targets[i] == r) {
			c->target_written[i] |= (uint8_t)(gpu_writes != 0);
			if (gpu_writes) {
				om_tl_cb_write(c, i, r);        /* tiled.c: a pending write of a texture with a copy */
			}
			return 1;
		}
	}
	if (c->ntargets >= CB_MAXTARGETS) {
		return 0;
	}
	uint32_t i = c->ntargets++;
	c->targets[i] = r;
	c->target_objs[i] = objc_retain(obj);
	c->target_written[i] = (uint8_t)(gpu_writes != 0);
	if (gpu_writes) {
		om_tl_cb_write(c, i, r);
	}
	struct om_res *root = om_root(r);
	if (root->surf) {       /* "in use" while this command buffer may touch it (CA's buffer reuse test) */
		IOSurfaceIncrementUseCount(root->surf);
		c->target_counted[i] = 1;
	}
	return 1;
}

int
cb_use_read(struct om_cb *c, id obj, struct om_res *r)
{
	struct om_res *root = om_root(r);
	if (root->mapped && !root->cached && !root->surf) {
		return 1;       /* write-combined GPU memory: nothing to sync (the caller keeps it alive) */
	}
	return cb_use(c, obj, r, 0);
}

/* a render pass's target: what it writes of the scanout private copy is its clear (objects.c) and
 * its draws' rectangles (om_cb_scan_rect), not the whole surface */
int
cb_add_target(struct om_cb *c, id tex, struct om_res *r)
{
	uint8_t full = c->sd_full;
	int ok = cb_use(c, tex, r, 1);
	c->sd_full = full;
	return ok;
}

void
om_cb_scan_rect(struct om_cb *c, struct om_res *rt, const uint32_t rect[4])
{
	if (c == NULL || rt == NULL || om_root(rt)->surf_mode != OM_SURF_SCANOUT || rect[2] <= rect[0] ||
	    rect[3] <= rect[1]) {
		return;
	}
	if (!c->sd_any) {
		c->sd_x0 = rect[0], c->sd_y0 = rect[1], c->sd_x1 = rect[2], c->sd_y1 = rect[3];
		c->sd_any = 1;
		return;
	}
	c->sd_x0 = rect[0] < c->sd_x0 ? rect[0] : c->sd_x0;
	c->sd_y0 = rect[1] < c->sd_y0 ? rect[1] : c->sd_y0;
	c->sd_x1 = rect[2] > c->sd_x1 ? rect[2] : c->sd_x1;
	c->sd_y1 = rect[3] > c->sd_y1 ? rect[3] : c->sd_y1;
}

/* OBJ stays alive (retained) until C retired: cb_finish / cb_dealloc release it. Each object once
 * per command buffer. Before, render.c kept these with objc_setAssociatedObject (the runtime's
 * global association lock and a hash map node per object and encoder). */
static int
cb_keep(struct om_cb *c, id obj)
{
	id *k = c->keep ? c->keep : c->keep_inline;
	for (uint32_t i = 0; i < c->nkeep; i++) {
		if (k[i] == obj) {
			return 1;
		}
	}
	uint32_t cap = c->keep ? c->keep_cap : (uint32_t)(sizeof(c->keep_inline) / sizeof(c->keep_inline[0]));
	if (c->nkeep == cap) {
		id *n = malloc((size_t)cap * 2u * sizeof(id));
		if (n == NULL) {
			return 0;
		}
		for (uint32_t i = 0; i < c->nkeep; i++) {
			n[i] = k[i];
		}
		free(c->keep);
		c->keep = k = n;
		c->keep_cap = cap * 2u;
	}
	k[c->nkeep++] = objc_retain(obj);
	return 1;
}

/* release what cb_keep holds (the GPU is done with it, or never ran) */
static void
cb_keep_release(struct om_cb *c)
{
	id *k = c->keep ? c->keep : c->keep_inline;
	uint32_t n = c->nkeep;
	c->nkeep = 0;
	for (uint32_t i = 0; i < n; i++) {
		objc_release(k[i]);
	}
}

int
cb_hold(struct om_cb *c, id obj, struct om_res *r)
{
	struct om_res *root = om_root(r);
	if (root->mapped && !root->cached && !root->surf) {
		return cb_keep(c, obj);         /* nothing to sync: only kept alive */
	}
	return cb_use(c, obj, r, 0);    /* listed: retained in target_objs, synced before the GPU */
}

/*
 * Command streams (IB_MAX_DW dwords, 192 KB) are reused: a command buffer
 * takes one at its first draw and gives it back at dealloc (after its GPU
 * work), so a frame costs no large malloc (on iOS a fresh mapping each time,
 * zero-filled page faults as the draws touch it) and no free.
 * On the asynchronous path the stream is GPU memory (OGPU_ALLOC, mapped
 * write-combined: the emitters only write it): its GPU ranges are submitted
 * from the stream itself, so commit copies nothing into the IB ring. Such a
 * stream is reused only after dealloc, which comes after the command buffer
 * retired (commit retains it until then). At most IB_GPU_MAX exist; beyond
 * that (many command buffers in flight), when the GPU is not open, on the
 * synchronous path, or when OGPU_MAP fails, the stream is malloc'ed and
 * copied into the IB ring at submit as before.
 * A stream grows by chunks (cb_stream_chain, docs/metal-m10.md "Growable
 * command streams"): when the chunk being written is full, the command
 * buffer takes another, a big one (IB_BIG_DW, GPU memory, at most
 * IB_BIG_MAX exist) when it can, else one of IB_MAX_DW. After a command
 * buffer whose stream was longer than IB_MAX_DW, the next IB_BIG_HINT ones start
 * with a big chunk, so a run of busy frames costs no extra submit.
 */
#define IB_POOL 8
#define IB_GPU_MAX 12
#define IB_BIG_DW (4u * IB_MAX_DW)      /* 768 KB */
#define IB_BIG_MAX 4
#define IB_BIG_POOL 2
#define IB_BIG_HINT 8u
struct ib_stream {
	uint32_t *dw;
	uint32_t h, gen;        /* h 0: malloc'ed */
	uint32_t cap;           /* dwords: IB_MAX_DW, or IB_BIG_DW (GPU only) */
	uint64_t ga;
};
static os_unfair_lock g_ibpool_lock;
static struct ib_stream g_ibpool[IB_POOL];
static uint32_t g_nibpool, g_nibgpu;    /* pooled; GPU streams of IB_MAX_DW that exist (pooled or in use) */
static uint32_t g_nibbig;               /* big GPU streams that exist (pooled or in use) */
static uint32_t g_big_hint;             /* command buffers that still start with a big chunk (relaxed) */

/* a stream of IB_BIG_DW (BIG, GPU memory only) or IB_MAX_DW dwords: pooled, else made; 0: none */
static int
stream_get(int big, struct ib_stream *out)
{
	struct ib_stream e = { NULL, 0, 0, 0, 0 };
	int gpu_ok = om_async_ok();
	big = big && gpu_ok;
	os_unfair_lock_lock(&g_ibpool_lock);
	for (uint32_t i = g_nibpool; i-- > 0;) {
		if (g_ibpool[i].h && g_ibpool[i].gen != g_gpu_gen) {    /* went with an old /dev/oceangpu open */
			if (g_ibpool[i].cap == IB_BIG_DW) {
				g_nibbig--;
			} else {
				g_nibgpu--;
			}
			g_ibpool[i] = g_ibpool[--g_nibpool];
		}
	}
	/* a pooled one of the kind wanted (2 big, 1 GPU when the asynchronous path will take it, 0
	 * malloc'ed), else one made of that kind while fewer than the limit exist, else the next kind */
	int make = 0;
	for (int want = big ? 2 : 1; want >= 0 && e.dw == NULL && !make; want--) {
		if (want > 0 && !gpu_ok) {
			continue;
		}
		uint32_t cap = want == 2 ? IB_BIG_DW : IB_MAX_DW;
		for (uint32_t i = 0; i < g_nibpool; i++) {
			if ((g_ibpool[i].h != 0) == (want > 0) && g_ibpool[i].cap == cap) {
				e = g_ibpool[i];
				g_ibpool[i] = g_ibpool[--g_nibpool];
				break;
			}
		}
		if (e.dw == NULL && want == 2 && g_nibbig < IB_BIG_MAX) {
			make = 2;
			g_nibbig++;
		} else if (e.dw == NULL && want == 1 && g_nibgpu < IB_GPU_MAX) {
			make = 1;
			g_nibgpu++;
		}
	}
	os_unfair_lock_unlock(&g_ibpool_lock);
	if (make) {
		uint32_t cap = make == 2 ? IB_BIG_DW : IB_MAX_DW;
		os_unfair_lock_lock(&g_gpu_lock);
		if (gpu_alloc(cap * 4u, &e.h, &e.ga)) {
			e.dw = gpu_map(e.h, 0);
			if (e.dw == NULL) {
				gpu_free(e.h);
				e.h = 0;
			}
			e.gen = g_gpu_gen;
			e.cap = cap;
		}
		os_unfair_lock_unlock(&g_gpu_lock);
		if (e.dw == NULL) {
			e.h = 0;
			os_unfair_lock_lock(&g_ibpool_lock);
			if (make == 2) {
				g_nibbig--;
			} else {
				g_nibgpu--;
			}
			os_unfair_lock_unlock(&g_ibpool_lock);
			if (make == 2) {
				return stream_get(0, out);      /* no big one to be had: one of IB_MAX_DW */
			}
		}
	}
	if (e.dw == NULL) {
		e.dw = malloc(IB_MAX_DW * 4u);
		if (e.dw == NULL) {
			return 0;
		}
		e.h = 0;
		e.cap = IB_MAX_DW;
	}
	*out = e;
	return 1;
}

static void
stream_put(struct ib_stream e)
{
	if (e.dw == NULL) {
		return;
	}
	int big = e.h && e.cap == IB_BIG_DW;
	int stale = e.h && e.gen != g_gpu_gen;  /* its /dev/oceangpu open is gone: so is the memory */
	os_unfair_lock_lock(&g_ibpool_lock);
	uint32_t nbig = 0;
	for (uint32_t i = 0; big && i < g_nibpool; i++) {
		nbig += g_ibpool[i].h && g_ibpool[i].cap == IB_BIG_DW;
	}
	if (!stale && g_nibpool < IB_POOL && (!big || nbig < IB_BIG_POOL)) {
		g_ibpool[g_nibpool++] = e;
		e.dw = NULL;
	} else if (big) {
		g_nibbig--;
	} else if (e.h) {
		g_nibgpu--;
	}
	os_unfair_lock_unlock(&g_ibpool_lock);
	if (e.dw && e.h) {
		if (!stale) {
			os_unfair_lock_lock(&g_gpu_lock);
			gpu_free(e.h);  /* also removes the mapping */
			os_unfair_lock_unlock(&g_gpu_lock);
		}
	} else if (e.dw) {
		free(e.dw);
	}
}

static void
cb_set_chunk(struct om_cb *c, const struct ib_stream *e)
{
	c->dw = e->dw;
	c->dw_h = e->h;
	c->dw_gen = e->gen;
	c->dw_ga = e->ga;
	c->s.dw = c->dw;
	c->s.n = 0;
	c->s.cap = e->cap;
	c->s.overflow = 0;
}

int
cb_stream(struct om_cb *c)
{
	if (c->dw) {
		return 1;
	}
	struct ib_stream e;
	uint32_t hint = __atomic_load_n(&g_big_hint, __ATOMIC_RELAXED);
	if (!stream_get(hint != 0, &e)) {
		return 0;
	}
	if (hint) {
		__atomic_store_n(&g_big_hint, hint - 1, __ATOMIC_RELAXED);
	}
	cb_set_chunk(c, &e);
	return 1;
}

int
cb_stream_chain(struct om_cb *c)
{
	if (c->dw == NULL) {
		return cb_stream(c);
	}
	if (c->s.n == 0 || c->nchunks + 1 >= CB_MAXCHUNKS) {
		return 0;       /* an empty chunk: a new one has no more room */
	}
	if (c->nchunks == c->chunks_cap) {
		uint32_t cap = c->chunks_cap ? 2u * c->chunks_cap : 4u;
		struct om_chunk *n = malloc((size_t)cap * sizeof(*n));
		if (n == NULL) {
			return 0;
		}
		for (uint32_t i = 0; i < c->nchunks; i++) {
			n[i] = c->chunks[i];
		}
		free(c->chunks);
		c->chunks = n;
		c->chunks_cap = cap;
	}
	struct ib_stream e;
	if (!stream_get(1, &e)) {
		return 0;
	}
	c->chunks[c->nchunks++] = (struct om_chunk){ c->dw, c->dw_ga, c->dw_h, c->dw_gen, c->s.cap, c->dw_base, c->s.n };
	c->dw_base += c->s.n;
	cb_set_chunk(c, &e);
	OM_PERF_ADD(stream_chains, 1);
	return 1;
}

int
cb_stream_room(struct om_cb *c, uint32_t need)
{
	if (!cb_stream(c)) {
		return 0;
	}
	if (c->s.cap - c->s.n >= need) {
		return 1;
	}
	return cb_stream_chain(c) && c->s.cap - c->s.n >= need;
}

static void
cb_stream_put(struct om_cb *c)
{
	if (c->dw == NULL) {
		return;
	}
	if (cb_dw_pos(c) > IB_MAX_DW) {        /* a busy frame: the next ones start with a big chunk */
		__atomic_store_n(&g_big_hint, IB_BIG_HINT, __ATOMIC_RELAXED);
	}
	for (uint32_t i = 0; i < c->nchunks; i++) {
		const struct om_chunk *k = &c->chunks[i];
		stream_put((struct ib_stream){ k->dw, k->h, k->gen, k->cap, k->ga });
	}
	free(c->chunks);
	c->chunks = NULL;
	c->nchunks = c->chunks_cap = 0;
	c->dw_base = 0;
	stream_put((struct ib_stream){ c->dw, c->dw_h, c->dw_gen, c->s.cap, c->dw_ga });
	c->dw = NULL;
	c->dw_h = 0;
}

/* the chunk holding stream positions [FROM, TO) of C: its dwords at FROM, handle, open and the
 * dword offset of FROM in it; 0 when the range is not inside one chunk */
static int
cb_chunk_of(const struct om_cb *c, uint32_t from, uint32_t to, uint32_t **dw, uint32_t *h, uint32_t *gen,
            uint32_t *off)
{
	int k = om_stream_find(c->chunks, c->nchunks, from, to);
	if (k < 0 || (k == (int)c->nchunks && (from < c->dw_base || to > cb_dw_pos(c)))) {
		return 0;
	}
	if (k < (int)c->nchunks) {
		const struct om_chunk *ch = &c->chunks[k];
		*off = from - ch->base;
		*dw = ch->dw + *off;
		*h = ch->h;
		*gen = ch->gen;
	} else {
		*off = from - c->dw_base;
		*dw = c->dw + *off;
		*h = c->dw_h;
		*gen = c->dw_gen;
	}
	return 1;
}

/* memory warning (life.c): the pooled streams go, GPU ones (a handle each) and malloc'ed ones; the
 * next command buffers make theirs again */
uint32_t
om_cmdbuf_trim(void)
{
	struct ib_stream spare[IB_POOL];
	os_unfair_lock_lock(&g_ibpool_lock);
	uint32_t n = g_nibpool;
	for (uint32_t i = 0; i < n; i++) {
		spare[i] = g_ibpool[i];
		if (spare[i].h && spare[i].cap == IB_BIG_DW) {
			g_nibbig--;
		} else if (spare[i].h) {
			g_nibgpu--;
		}
	}
	g_nibpool = 0;
	os_unfair_lock_unlock(&g_ibpool_lock);
	for (uint32_t i = 0; i < n; i++) {
		if (spare[i].h) {
			if (spare[i].gen == g_gpu_gen) {
				os_unfair_lock_lock(&g_gpu_lock);
				gpu_free(spare[i].h);   /* also removes the mapping */
				os_unfair_lock_unlock(&g_gpu_lock);
			}
		} else {
			free(spare[i].dw);
		}
	}
	return n;
}

/* the segment list build_segs made: c->seg_inline (part of the command buffer) or malloc'ed.
 * Every free of job.seg goes through here (boot 101: the completion thread's free() of the
 * inline list aborted in libmalloc at the first asynchronous commit) */
static void
cb_segs_free(struct om_cb *c)
{
	if (c->job.seg != c->seg_inline) {
		free(c->job.seg);
	}
	c->job.seg = NULL;
}

#define CB_EMIT_TMP 1024u     /* dwords: an M5 clear is ~575 */
int
cb_emit(struct om_cb *c, const struct om_draw *d)
{
	if (!cb_stream(c)) {
		return 0;
	}
	uint32_t n0 = c->s.n;
	/* into cached memory first, then one copy (docs/60fps-plan.md section 15): the stream is GPU
	 * memory mapped write-combined, and om_emit_draw writes it a dword at a time (a render pass's
	 * clear: ~575 dwords at the first draw of every Clear pass). The stream is position independent
	 * (om_pm4.h only appends), so the bytes are the same. */
	uint32_t room = c->s.cap > n0 ? c->s.cap - n0 : 0;
	uint32_t tmp[CB_EMIT_TMP];
	struct om_pm4 t = { tmp, 0, room < CB_EMIT_TMP ? room : CB_EMIT_TMP, 0 };
	if (om_emit_draw(&t, d) != 0) {
		return 0;
	}
	if (!t.overflow) {
		__builtin_memcpy(c->dw + n0, tmp, (unsigned long)t.n * 4u);
		c->s.n = n0 + t.n;
		c->ndraws++;
		OM_PERF_ADD(clear_emits, 1);
		return 1;
	}
	if (room >= CB_EMIT_TMP) {      /* larger than the scratch (not the M5 clear): straight in, as before */
		if (om_emit_draw(&c->s, d) != 0) {
			return 0;
		}
	} else {
		c->s.overflow = 1;      /* the chunk has no room for it */
	}
	if (c->s.overflow) {
		/* the chunk is full: it ends before this draw, which goes into a new one */
		c->s.n = n0;
		c->s.overflow = 0;
		if (!cb_stream_chain(c) || om_emit_draw(&c->s, d) != 0 || c->s.overflow) {
			c->s.overflow = 0;
			return 0;
		}
	}
	c->ndraws++;
	return 1;
}

static void
step_drop(struct om_step *st)
{
	om_tl_step_end(st);     /* never ran (or ran: nothing left) */
	if (st->drop) {
		st->drop(st);
	}
	for (int i = 0; i < 2; i++) {
		if (st->obj[i]) {
			objc_release(st->obj[i]);
		}
	}
	free(st);
}

int
cb_add_step(struct om_cb *c, struct om_step *st)
{
	if (c == NULL || cb_status_get(c) >= CB_COMMITTED || c->nsteps >= 4096) {
		if (c) {
			cb_fail(c, c->nsteps >= 4096 ? "more than 4096 blit operations" : "blit encoded after commit");
		}
		step_drop(st);
		return 0;
	}
	st->next = NULL;
	om_tsc_step(c, st);     /* tscan.c: the tiled scanout copy untiled for it first (in the range before) */
	st->dw_end = cb_dw_pos(c);
	om_tl_step_begin(c, st);        /* tiled.c: its destination's write is pending until it runs */
	*c->steps_tail = st;
	c->steps_tail = &st->next;
	c->nsteps++;
	return 1;
}

/* ------------------------------------------------------------ handlers */

static void
call_block(void *b, id cb)
{
	((void (*)(void *, id))((struct om_block *)b)->invoke)(b, cb);
}

static os_unfair_lock g_cq_lock;
static dispatch_queue_t g_default_cq;

static dispatch_queue_t
completion_queue(struct om_cb *c)
{
	struct om_queue *q = ST(c->queue, K_QUEUE);
	if (q && q->completion) {
		return q->completion;
	}
	os_unfair_lock_lock(&g_cq_lock);
	if (g_default_cq == NULL) {
		g_default_cq = dispatch_queue_create("com.ocean.metal.completion", NULL);
	}
	os_unfair_lock_unlock(&g_cq_lock);
	return g_default_cq;
}

/* One work item: the scheduled (DONE 0) or completed (1) handlers added so far, in order. */
static void
run_handlers(id self, int done)
{
	struct om_cb *c = ST(self, K_CB);
	struct om_hlist list;
	om_hlist_init(&list);
	if (c) {
		os_unfair_lock_lock(&c->hlock);
		om_hlist_take(done ? &c->done : &c->sched, &list);
		os_unfair_lock_unlock(&c->hlock);
	}
	void *pool = objc_autoreleasePoolPush();
	void **v = om_hlist_items(&list);
	for (uint32_t i = 0; i < list.n; i++) {
		call_block(v[i], self);
		_Block_release(v[i]);
	}
	objc_autoreleasePoolPop(pool);
	om_hlist_free(&list);
	objc_release(self);
}

static void run_sched_handlers(void *ctx) { run_handlers(ctx, 0); }
static void run_done_handlers(void *ctx) { run_handlers(ctx, 1); }

static void
dispatch_handlers(id self, struct om_cb *c, int done)
{
	dispatch_queue_t dq = completion_queue(c);
	objc_retain(self);
	if (dq) {
		dispatch_async_f(dq, self, done ? run_done_handlers : run_sched_handlers);
	} else {
		run_handlers(self, done);       /* no libdispatch queue: call them here */
	}
}

/* the command buffer reached Scheduled (DONE 0) / Completed or Error (1) */
static void
fire_handlers(struct om_cb *c, int done)
{
	os_unfair_lock_lock(&c->hlock);
	if (done) {
		c->fired = 1;
	} else {
		c->fired_sched = 1;
	}
	int any = (done ? c->done.n : c->sched.n) != 0;
	os_unfair_lock_unlock(&c->hlock);
	if (any) {
		dispatch_handlers(c->self, c, done);
	}
}

static void
cb_add_handler(id self, SEL _cmd, void *block, int done)
{
	NOTE(self, _cmd);
	struct om_cb *c = ST(self, K_CB);
	if (c == NULL || block == NULL) {
		return;
	}
	void *copy = _Block_copy(block);
	os_unfair_lock_lock(&c->hlock);
	int added = copy && om_hlist_push(done ? &c->done : &c->sched, copy), fired = done ? c->fired : c->fired_sched;
	os_unfair_lock_unlock(&c->hlock);
	if (!added) {           /* out of memory: Metal would not lose it, but there is nowhere to keep it */
		om_log("addCompletedHandler/addScheduledHandler: out of memory: dropped", NULL);
		if (copy) {
			_Block_release(copy);
		}
		return;
	}
	if (fired) {            /* that point was already reached: dispatch it now */
		dispatch_handlers(self, c, done);
	}
}

static void cb_addCompleted(id self, SEL _cmd, void *b) { cb_add_handler(self, _cmd, b, 1); }
static void cb_addScheduled(id self, SEL _cmd, void *b) { cb_add_handler(self, _cmd, b, 0); }

/* ------------------------------------------------------------ command buffer: common commit parts */

static void
str_cat(char *d, uint32_t cap, uint32_t *n, const char *s)
{
	while (s && *s && *n + 1 < cap) {
		d[(*n)++] = *s++;
	}
	d[*n] = 0;
}

/* -error: an NSError in MTLCommandBufferErrorDomain with Metal's code for FAIL (om_fail_code),
 * NSLocalizedDescription "<Metal's words> (<code>:<kIOAccel name>): <why>" and
 * NSLocalizedFailureReason the driver's reason alone */
static int
make_error(struct om_cb *c, int fail, const char *why)
{
	Class ke = objc_getClass("NSError"), kd = objc_getClass("NSDictionary"), ks = objc_getClass("NSString");
	if (ke == NULL || c->error) {
		return 0;
	}
	char text[512];
	uint32_t n = 0;
	str_cat(text, sizeof(text), &n, "OceanMetal command buffer failed: ");
	str_cat(text, sizeof(text), &n, om_fail_desc(fail));
	str_cat(text, sizeof(text), &n, ": ");
	str_cat(text, sizeof(text), &n, why);
	void *pool = objc_autoreleasePoolPush();
	id info = NULL;
	if (kd && ks) {
		id desc = ((id (*)(id, SEL, const char *))objc_msgSend)((id)ks, S("stringWithUTF8String:"), text);
		id reason = ((id (*)(id, SEL, const char *))objc_msgSend)((id)ks, S("stringWithUTF8String:"), why);
		id vals[2] = { desc, reason };
		id keys[2] = { OCEAN_CFSTR("NSLocalizedDescription"), OCEAN_CFSTR("NSLocalizedFailureReason") };
		info = desc && reason ? ((id (*)(id, SEL, const id *, const id *, uint64_t))objc_msgSend)((id)kd,
		    S("dictionaryWithObjects:forKeys:count:"), vals, keys, 2) : NULL;
	}
	c->error = ((id (*)(id, SEL, id, long, id))objc_msgSend)(msg_id((id)ke, "alloc"), S("initWithDomain:code:userInfo:"),
	    OCEAN_CFSTR("MTLCommandBufferErrorDomain"), om_fail_code(fail), info);
	c->fail = fail;
	objc_autoreleasePoolPop(pool);
	return 1;
}

static int *errno_ptr(void) { return __error(); }

/* OCEANMETAL_SCAN_CLEAN=1: clean the scanout private copy before every command buffer (boot 147's way) */
static int
om_scan_clean_always(void)
{
	static int v = -1;
	int o = __atomic_load_n(&v, __ATOMIC_RELAXED);
	if (o < 0) {
		const char *e = getenv("OCEANMETAL_SCAN_CLEAN");
		o = e && e[0] == '1' && e[1] == 0;
		__atomic_store_n(&v, o, __ATOMIC_RELAXED);
	}
	return o;
}

/* Before a GPU range: what the CPU changed, to the GPU (IOSurfaces re-read on
 * the first range of the commit: anyone may have drawn into them). KERNEL:
 * the range goes out with OGPU_SUBMIT2 listing every imported IOSurface, so
 * the kernel cleans (read) / cleans + invalidates (written) them itself and
 * the driver skips its own OGPU_SYNC for those. */
static int
flush_targets(struct om_cb *c, int kernel)
{
	int ok = 1;
	if (!c->prepared) {
		c->prepared = 1;
		for (uint32_t i = 0; i < c->ntargets; i++) {
			struct om_res *r = om_root(c->targets[i]);
			/* the scanout private copy is our own memory: only our CPU writes it, and those set
			 * dirty (blit.c, replaceRegion:); boot 147 cleaned its 4.4 MB before every frame
			 * (pre-GPU sync ~1 ms per frame). OCEANMETAL_SCAN_CLEAN=1: as before */
			if (r->surf && (r->surf_mode != OM_SURF_SCANOUT || om_scan_clean_always())) {
				r->dirty = 1;
			}
		}
	}
	for (uint32_t i = 0; ok && i < c->ntargets; i++) {
		struct om_res *r = om_root(c->targets[i]);
		if (kernel && r->import) {
			r->dirty = 0;           /* in the SUBMIT2 list (s_submit) */
		} else if (r->dirty || !r->is_tex) {    /* buffers: -contents writes are not tracked */
			ok = res_flush(r);
		}
	}
	return ok;
}

/* After GPU work (finished): what the GPU wrote, back to the CPU's view
 * (also after a failure: shows what the GPU did). Imported IOSurfaces too,
 * with SUBMIT2 as well: the kernel only invalidates before the GPU work (and
 * SwapEnd for the display's own copy), so a CPU reader of the surface
 * (getBytes:, a CPU blit, IOSurface base-address reads after
 * waitUntilCompleted) still needs OGPU_SYNC_INVAL after the fence: a cached
 * line may have been fetched (speculatively) while the GPU was writing. */
static int
post_targets(struct om_cb *c)
{
	int ok = 1;
	for (uint32_t i = 0; i < c->ntargets; i++) {
		if (c->target_written[i] && !res_after_gpu(c->targets[i])) {
			ok = 0;
		}
	}
	return ok;
}

/* The command buffer is done (OK: without a failure): the display's scanout surface it drew has the
 * finished frame (its GPU blit ran: statistics, CPU caches) or gets it now (CPU copy, surface.c
 * om_surf_publish); nothing for other targets */
static void
publish_targets(struct om_cb *c, int ok)
{
	if (c->tsc_nopub) {
		return;         /* tscan.c: an untile for a CPU reader, not a frame */
	}
	for (uint32_t i = 0; i < c->ntargets; i++) {
		if (c->scan_pub == i + 1) {
			om_surf_published(c->targets[i], c->scan_slot, ok);
		} else if (c->target_written[i]) {
			om_surf_publish(c->targets[i]);
		}
	}
}

/* At -commit: a render target that is the display's scanout surface (its private copy) gets its
 * GPU publish appended, after everything else in the stream (surface.c om_surf_publish_emit). One
 * per command buffer; any other one is published by CPU copy at retirement. */
static void
publish_emit(struct om_cb *c)
{
	c->scan_pub = 0;
	for (uint32_t i = 0; !c->bad && !c->tsc_nopub && i < c->ntargets; i++) {
		struct om_res *r = om_root(c->targets[i]);
		if (c->target_written[i] && r->surf_mode == OM_SURF_SCANOUT) {
			if (om_surf_publish_emit(c, r, &c->scan_slot)) {
				c->scan_pub = i + 1;
			}
			return;
		}
	}
}

static uint32_t g_commits;

static void
log_commit(struct om_cb *c, int ok, int async)
{
	if (g_commits++ >= 16 && ok) {
		return;
	}
	struct line l;
	line_begin(&l);
	put_s(&l, "commit: ");
	put_u(&l, c->ndraws);
	put_s(&l, " draws, ");
	put_u(&l, cb_dw_pos(c));
	put_s(&l, " dwords");
	if (c->nchunks) {
		put_s(&l, " in ");
		put_u(&l, c->nchunks + 1);
		put_s(&l, " stream chunks");
	}
	if (c->nsteps) {
		put_s(&l, ", ");
		put_u(&l, c->nsteps);
		put_s(&l, " CPU steps");
	}
	if (c->nsubmit) {
		put_s(&l, !async ? ", SUBMIT x" : c->nsubmit2 == c->nsubmit ? ", SUBMIT2 x" : ", SUBMIT_ASYNC x");
		put_u(&l, c->nsubmit);
		put_s(&l, " seq ");
		put_u(&l, c->seq);
		if (!async) {
			put_s(&l, " rbbm ");
			put_x(&l, c->rbbm);
		}
	}
	put_s(&l, ok ? ": Completed" : ": Error: ");
	if (!ok) {
		put_s(&l, c->why ? c->why : "unknown");
	}
	line_emit(&l);
}

static os_unfair_lock g_sched_lock;     /* g_sched, g_ibr, g_ib's contents, om_res.busy, g_health */

/* OCEANMETAL_DUMP (objects.c om_dump_limit): at completion, after the CPU caches over them were
 * invalidated, a few pixels of every render target the GPU wrote (level 0), and of a 16-pixel grid
 * how many have non-zero colour / alpha: says whether the draws wrote anything into the surface
 * the display shows */
static void
dump_targets(struct om_cb *c, int ok)
{
	static uint32_t g_nframes;
	uint32_t lim = om_dump_limit();
	if (lim == 0 || c->ntargets == 0 || __atomic_fetch_add(&g_nframes, 1, __ATOMIC_RELAXED) >= lim) {
		return;
	}
	for (uint32_t i = 0; i < c->ntargets; i++) {
		struct om_res *r = c->targets[i], *o = om_root(r);
		if (!c->target_written[i] || r == NULL || o->cpu == NULL || !r->is_tex) {
			continue;
		}
		(void)res_cpu_view(r);  /* nothing is deferred while the dump is on; for safety */
		uint32_t bpp = om_bpp(r), w = r->w, h = r->ht, pitch = r->level_pitch[0] ? r->level_pitch[0] : r->pitch;
		const uint8_t *base = o->cpu + r->view_off + r->level_off[0];
		if (w == 0 || h == 0 || (uint64_t)pitch * (h - 1) + (uint64_t)w * bpp > o->len - r->view_off) {
			continue;
		}
		struct line l;
		line_begin(&l);
		put_s(&l, "dump readback seq ");
		put_u(&l, c->seq);
		put_s(&l, ok ? " (Completed)" : " (Error)");
		put_s(&l, " target ");
		put_u(&l, i);
		put_s(&l, ": ");
		om_res_describe(&l, r);
		static const uint32_t pts[5][2] = { { 1, 1 }, { 2, 2 }, { 3, 3 }, { 1, 3 }, { 3, 1 } };  /* quarters */
		for (int k = 0; k < 5; k++) {
			uint32_t x = w * pts[k][0] / 4, y = h * pts[k][1] / 4;
			const uint8_t *p = base + (uint64_t)y * pitch + (uint64_t)x * bpp;
			uint64_t v = 0;
			for (uint32_t b = 0; b < bpp && b < 8; b++) {
				v |= (uint64_t)p[b] << (8 * b);
			}
			put_s(&l, k ? " " : "; (");
			put_u(&l, x);
			put_s(&l, ",");
			put_u(&l, y);
			put_s(&l, ")=");
			put_x(&l, v);
		}
		uint32_t tot = 0, col = 0, alpha = 0;
		for (uint32_t y = 0; y < h; y += 16) {
			for (uint32_t x = 0; x < w; x += 16) {
				const uint8_t *p = base + (uint64_t)y * pitch + (uint64_t)x * bpp;
				tot++;
				if (bpp == 4) {
					col += (p[0] | p[1] | p[2]) != 0;       /* BGRA / RGBA: the three colour bytes */
					alpha += p[3] != 0;
				} else {
					uint32_t any = 0;
					for (uint32_t b = 0; b < bpp; b++) {
						any |= p[b];
					}
					col += any != 0;
				}
			}
		}
		put_s(&l, "; grid: colour ");
		put_u(&l, col);
		put_s(&l, " alpha ");
		put_u(&l, alpha);
		put_s(&l, " of ");
		put_u(&l, tot);
		line_emit(&l);
	}
}

/*
 * The frame line (OCEANMETAL_FRAMELOG_S seconds, default 10, 0 off), one per
 * window in which command buffers with GPU work retired:
 *   frames: N in T s (F fps); GPU avg A max M ms; encode avg A max M ms;
 *   submit ioctl avg A ms; draws/frame D; wait avg A max M ms (K waits);
 *   fallback draws X; errors E
 * GPU: first submit to retirement (fence seen, post-GPU sync done). Encode:
 * the first render encoder to commit. Submit ioctl: OGPU_SUBMIT2 / SUBMIT_ASYNC
 * per frame (with SUBMIT2 the kernel's cache maintenance of the listed
 * IOSurfaces is inside it). Wait: commitAndWaitUntilSubmitted calls that
 * blocked until completion (no early return). Fallback: M8 draws through a
 * generic function-constant fallback pipeline (slower shaders). At the end:
 *   GPU handles H (peak P, kernel limit 256 for all; with patch 2105: 768 for this client)
 * this process' OGPU handles now (allocations and imports, life.c).
 *
 * And right after it, the frames2 line (the same frames):
 *   frames2: GPU exec avg A max M ms (K of N frames timed, render pass timestamps); GPU window avg W =
 *   exec A + submit ioctl S + CPU steps C + post-GPU sync P + other Q ms;
 *   per frame: render passes R, fb-fetch barriers B (left out L: no overlap), blits GPU G / CPU X
 *   (mipmaps M, fills F; CPU steps K, T ms), waitUntilCompleted W (T ms), driver encode D of
 *   encode E ms, IOSurface textures I (T ms)
 * GPU exec: the render passes' GPU timestamps (gputime.c: the always-on
 * counter before and after every pass and GPU blit), the real GPU time; "other" is the rest of the window: waiting
 * behind earlier submits, the fence interrupt and the completion thread's
 * wake-up. Per frame: om_perf counters over the window / N: render encoders
 * made, draws that got the framebuffer-fetch barrier (and continued draws that
 * read the render target without it: nothing drawn since the last colour flush
 * overlaps them, render.c OCEANMETAL_FB_OVERLAP), blit copies on the 2D
 * engine / blit operations left to CPU steps (of those, generateMipmaps and
 * fillBuffer steps; and the CPU steps run, their time), waitUntilCompleted calls and the time blocked in them, the driver's
 * own encode work (M8 draws, command buffers and render encoders made) next
 * to the encode window it is part of (the rest is CoreAnimation's), IOSurface
 * textures made (CA's swap surfaces: the import included).
 */
static os_unfair_lock g_fl_lock;
/* om_perf fields the frames2 line takes per window (deltas) */
enum { FLP_PASSES, FLP_FB, FLP_BGPU, FLP_BCPU, FLP_STEPS, FLP_STEP_T, FLP_WAITS, FLP_WAIT_T, FLP_DRAW_T, FLP_CB_T,
       FLP_RENC_T, FLP_SURF, FLP_SURF_T, FLP_FLUSH_T, FLP_FLUSH_IO, FLP_RIMP, FLP_SKIP, FLP_SKIP_B,
       FLP_WAIT_DONE, FLP_WAIT_LONG, FLP_TEX_WAIT, FLP_GO_N, FLP_GO_B, FLP_SWAP_N, FLP_SWAP_B, FLP_COMMITS,
       FLP_FBSKIP, FLP_BMIPS, FLP_BFILLS, FLP_N };
/* the longest waitUntilCompleted of the window (ticks; cb_wait, reset by fl_emit) */
static uint64_t g_wait_max;
static struct {
	uint64_t t0, every;             /* window start; length in ticks (0: off, ~0: not read yet) */
	uint32_t frames, errors;
	uint64_t draws, gpu, gpu_max, enc, enc_max, nenc, ioctl, wait, wait_max, nwait, fb0;
	uint64_t gx, gx_max, ngx, gpass, gpx;   /* OCEANMETAL_GPU_TIME (gputime.c): 19.2 MHz ticks, passes, pixels */
	uint64_t steps, post;                   /* CPU steps, post-GPU sync (host ticks) */
	uint64_t p0[FLP_N];
} g_fl = { .every = ~0ull };

/*
 * The frames4 line (docs/60fps-plan.md section 14): the GPU window of the frames whose passes were
 * timed, cut at the first submit ioctl, the first pass's start and the last pass's end on the GPU
 * (always-on counter), and the completion thread's OGPU_WAIT:
 *   frames4: per frame (K of N timed): GPU window W = setup S (resource list, pre-GPU sync, IB copy) +
 *   submit ioctl I + to the first pass Q (behind earlier GPU work B, in J frames) + passes P (gaps
 *   between them G) + fence to the completion thread F (of it busy with earlier frames C) + retirement R
 *   (post-GPU sync, publish, status) ms; in flight at submit avg A max X; GPU idle before a frame avg D
 *   ms (back to back M); commit to commit avg T ms (<= 18 ms a, <= 35 ms b, longer c); slowest window
 *   Y = S + I + Q + P + F + R; clock offset from the window's best fence-to-wake (jumps Z)
 * The GPU clock and the host clock tick from the same 19.2 MHz crystal but from different origins:
 * the offset is taken as the smallest (completion thread wake - last pass end) of the window, so Q
 * is too long and F too short by the best wake-up latency (tens of us); Q + F is exact. B: the
 * previous timed command buffer's last pass ended after this one's submit (it queued behind it). C:
 * the completion thread entered its OGPU_WAIT after the frame's last pass ended (it was retiring
 * earlier work). All sums in ns.
 */
static struct {
	uint64_t n, w, s, ioc, q, b, nb, p, g, f, cbusy, r, inflight, inflight_max, idle, nidle, b2b;
	uint64_t c2c, nc2c, c2c_bin[3], jumps;
	int64_t sum_a, sum_bq, min_a;                   /* a = wake - last end (host - GPU), bq = first start - ioctl end */
	uint64_t slow_w, slow_s, slow_i, slow_q, slow_p, slow_f, slow_r;
} g_f4;
static struct {
	uint64_t prev_last, prev_commit;                /* the previous timed frame's last pass end (GPU ticks), commit (host ticks) */
	int64_t off;                                    /* host ns - GPU ns, the last window's estimate */
	int off_ok;
} g_f4p;

static int64_t
f4_ns(uint64_t host)
{
	return (int64_t)(host_seconds(host) * 1e9);
}

static int64_t
f4_gns(uint64_t gpu)
{
	return (int64_t)(gpu * 625u / 12u);     /* 19.2 MHz ticks: 52.083 ns */
}

/* g_fl_lock held: a retired frame's timeline (fl_frame) */
static void
f4_frame(const struct om_cb *c, uint64_t gwin)
{
	if (c->t_kernel_start && g_f4p.prev_commit && c->t_kernel_start > g_f4p.prev_commit) {
		uint64_t d = (uint64_t)(f4_ns(c->t_kernel_start - g_f4p.prev_commit));
		g_f4.c2c += d;
		g_f4.nc2c++;
		g_f4.c2c_bin[d <= 18000000u ? 0 : d <= 35000000u ? 1 : 2]++;
	}
	if (c->t_kernel_start) {
		g_f4p.prev_commit = c->t_kernel_start;
	}
	if (!c->gt_exec || !c->gt_first || c->gt_last <= c->gt_first || !c->t_ioc1 || !c->t_kw ||
	    c->t_kw < c->t_ioc1 || c->t_gpu_end < c->t_kw || c->t_ioc0 < c->t_gpu_start) {
		return;
	}
	int64_t kw = f4_ns(c->t_kw), kwe = f4_ns(c->t_kwe), ioc1 = f4_ns(c->t_ioc1);
	int64_t first = f4_gns(c->gt_first), last = f4_gns(c->gt_last);
	int64_t a = kw - last, bq = first - ioc1;
	if (!g_f4p.off_ok || a < g_f4p.off - 1000000000ll || a > g_f4p.off + 1000000000ll) {
		if (g_f4p.off_ok) {
			g_f4.jumps++;   /* the GPU counter restarted (power collapse?) or nonsense: a new origin */
		}
		g_f4p.off = a;
		g_f4p.off_ok = 1;
		g_f4p.prev_last = 0;
		uint64_t c2c = g_f4.c2c, nc2c = g_f4.nc2c, b0 = g_f4.c2c_bin[0], b1 = g_f4.c2c_bin[1], b2 = g_f4.c2c_bin[2];
		uint64_t jumps = g_f4.jumps;
		om_memset(&g_f4, 0, sizeof(g_f4));      /* the timeline sums of this window start again */
		g_f4.c2c = c2c;
		g_f4.nc2c = nc2c;
		g_f4.c2c_bin[0] = b0;
		g_f4.c2c_bin[1] = b1;
		g_f4.c2c_bin[2] = b2;
		g_f4.jumps = jumps;
		g_f4.min_a = a;
	}
	if (g_f4.n == 0 || a < g_f4.min_a) {
		g_f4.min_a = a;
	}
	int64_t off = g_f4.min_a < g_f4p.off ? g_f4.min_a : g_f4p.off;
	g_f4.n++;
	gwin = (uint64_t)f4_ns(gwin);
	g_f4.w += gwin;
	uint64_t s = (uint64_t)f4_ns(c->t_ioc0 - c->t_gpu_start), ioc = (uint64_t)(ioc1 - f4_ns(c->t_ioc0));
	uint64_t p = (uint64_t)(last - first), x = (uint64_t)f4_gns(c->gt_exec), g = p > x ? p - x : 0;
	uint64_t r = (uint64_t)f4_ns(c->t_gpu_end - c->t_kw);
	int64_t q = bq + off, f = a - off;
	g_f4.s += s;
	g_f4.ioc += ioc;
	g_f4.p += p;
	g_f4.g += g;
	g_f4.r += r;
	g_f4.sum_a += a;
	g_f4.sum_bq += bq;
	if (g_f4p.prev_last) {
		int64_t pl = f4_gns(g_f4p.prev_last);
		if (pl + off > ioc1) {          /* the GPU was still on earlier work when this one was submitted */
			g_f4.b += (uint64_t)(pl + off - ioc1);
			g_f4.nb++;
		}
		if (first >= pl && first - pl < 1000000000ll) {
			g_f4.idle += (uint64_t)(first - pl);
			g_f4.nidle++;
			g_f4.b2b += first - pl < 200000 ? 1u : 0u;
		}
	}
	g_f4p.prev_last = c->gt_last;
	if (kwe > last + off) {                 /* the completion thread was not waiting yet: retiring earlier work */
		int64_t cb = kwe - (last + off);
		int64_t cbf = cb < f ? cb : (f > 0 ? f : 0);
		g_f4.cbusy += (uint64_t)cbf;
	}
	g_f4.inflight += c->inflight;
	g_f4.inflight_max = c->inflight > g_f4.inflight_max ? c->inflight : g_f4.inflight_max;
	if (gwin > g_f4.slow_w) {
		g_f4.slow_w = gwin;
		g_f4.slow_s = s;
		g_f4.slow_i = ioc;
		g_f4.slow_q = q > 0 ? (uint64_t)q : 0;
		g_f4.slow_p = p;
		g_f4.slow_f = f > 0 ? (uint64_t)f : 0;
		g_f4.slow_r = r;
	}
}

/* NS (nanoseconds) as milliseconds with two decimals */
static void
put_nms(struct line *l, uint64_t ns)
{
	uint64_t us = (ns + 500u) / 1000u;
	char b[4] = { '.', (char)('0' + us % 1000 / 100), (char)('0' + us % 100 / 10), 0 };
	put_u(l, us / 1000);
	put_s(l, b);
}

static void put_per(struct line *l, uint64_t v, uint64_t n);

/* g_fl_lock held: the frames4 line of the window (N frames), then a new window of it */
static void
f4_emit(uint64_t nframes)
{
	struct line l;
	uint64_t n = g_f4.n, k = n ? n : 1;
	int64_t qa = n ? g_f4.sum_bq / (int64_t)n + g_f4.min_a : 0, fa = n ? g_f4.sum_a / (int64_t)n - g_f4.min_a : 0;
	line_begin(&l);
	put_s(&l, "frames4: per frame (");
	put_u(&l, n);
	put_s(&l, " of ");
	put_u(&l, nframes);
	put_s(&l, " timed): GPU window ");
	put_nms(&l, g_f4.w / k);
	put_s(&l, " = setup ");
	put_nms(&l, g_f4.s / k);
	put_s(&l, " (resource list, pre-GPU sync, IB copy) + submit ioctl ");
	put_nms(&l, g_f4.ioc / k);
	put_s(&l, " + to the first pass ");
	put_nms(&l, qa > 0 ? (uint64_t)qa : 0);
	put_s(&l, " (behind earlier GPU work ");
	put_nms(&l, g_f4.b / k);
	put_s(&l, ", in ");
	put_u(&l, g_f4.nb);
	put_s(&l, " frames) + passes ");
	put_nms(&l, g_f4.p / k);
	put_s(&l, " (gaps ");
	put_nms(&l, g_f4.g / k);
	put_s(&l, ") + fence to the completion thread ");
	put_nms(&l, fa > 0 ? (uint64_t)fa : 0);
	put_s(&l, " (of it busy with earlier frames ");
	put_nms(&l, g_f4.cbusy / k);
	put_s(&l, ") + retirement ");
	put_nms(&l, g_f4.r / k);
	put_s(&l, " ms; in flight at submit avg ");
	put_per(&l, g_f4.inflight, k);
	put_s(&l, " max ");
	put_u(&l, g_f4.inflight_max);
	put_s(&l, "; GPU idle before a frame avg ");
	put_nms(&l, g_f4.nidle ? g_f4.idle / g_f4.nidle : 0);
	put_s(&l, " ms (back to back ");
	put_u(&l, g_f4.b2b);
	put_s(&l, " of ");
	put_u(&l, g_f4.nidle);
	put_s(&l, ")");
	line_emit(&l);
	line_begin(&l);
	put_s(&l, "frames4: commit to commit avg ");
	put_nms(&l, g_f4.nc2c ? g_f4.c2c / g_f4.nc2c : 0);
	put_s(&l, " ms (<= 18 ms ");
	put_u(&l, g_f4.c2c_bin[0]);
	put_s(&l, ", <= 35 ms ");
	put_u(&l, g_f4.c2c_bin[1]);
	put_s(&l, ", longer ");
	put_u(&l, g_f4.c2c_bin[2]);
	put_s(&l, "); slowest GPU window ");
	put_nms(&l, g_f4.slow_w);
	put_s(&l, " = setup ");
	put_nms(&l, g_f4.slow_s);
	put_s(&l, " + ioctl ");
	put_nms(&l, g_f4.slow_i);
	put_s(&l, " + to the first pass ");
	put_nms(&l, g_f4.slow_q);
	put_s(&l, " + passes ");
	put_nms(&l, g_f4.slow_p);
	put_s(&l, " + fence to the completion thread ");
	put_nms(&l, g_f4.slow_f);
	put_s(&l, " + retirement ");
	put_nms(&l, g_f4.slow_r);
	put_s(&l, " ms; GPU clock offset from the best fence-to-wake (clock jumps ");
	put_u(&l, g_f4.jumps);
	put_s(&l, ")");
	line_emit(&l);
	if (n) {
		g_f4p.off = g_f4.min_a;
	}
	om_memset(&g_f4, 0, sizeof(g_f4));
}

static void
fl_perf(uint64_t *v)
{
	const uint64_t *src[FLP_N] = { &g_perf.renc_new, &g_perf.fb_barriers, &g_perf.blit_gpu, &g_perf.blit_cpu,
		&g_perf.cpu_steps, &g_perf.cpu_step_ticks, &g_perf.wait_calls, &g_perf.wait_ticks, &g_perf.draw_ticks,
		&g_perf.cb_new_ticks, &g_perf.renc_new_ticks, &g_perf.tex_surf, &g_perf.tex_surf_ticks, &g_perf.flush_ticks,
		&g_perf.flush_ioctls, &g_perf.res_read_imports, &g_perf.res_seed_skips, &g_perf.res_seed_skip_bytes,
		&g_perf.wait_done_calls, &g_perf.wait_long_calls, &g_perf.tex_wait_calls, &g_perf.go_hinted,
		&g_perf.go_hint_bytes, &g_perf.go_swap_invals, &g_perf.go_swap_bytes, &g_perf.commits,
		&g_perf.fb_skipped, &g_perf.blit_cpu_mips, &g_perf.blit_cpu_fills };
	for (int i = 0; i < FLP_N; i++) {
		v[i] = __atomic_load_n(src[i], __ATOMIC_RELAXED);
	}
}

/* V / N with two decimals */
static void
put_per(struct line *l, uint64_t v, uint64_t n)
{
	uint64_t h = n ? (v * 100u + n / 2) / n : 0;
	char b[4] = { '.', (char)('0' + h % 100 / 10), (char)('0' + h % 10), 0 };
	put_u(l, h / 100);
	put_s(l, b);
}

/* always-on counter ticks (19.2 MHz) as milliseconds with two decimals */
static void
put_aon_ms(struct line *l, uint64_t t)
{
	put_per(l, t, 19200u);
}

static uint64_t
ticks_per_s(void)
{
	if (g_tb.denom == 0) {
		(void)host_seconds(0);
	}
	return (uint64_t)(1e9 * (double)g_tb.denom / (double)g_tb.numer);
}

/* TICKS as milliseconds with two decimals */
static void
put_ms(struct line *l, uint64_t ticks)
{
	uint64_t us = (uint64_t)(host_seconds(ticks) * 1e6 + 0.5);
	char b[4] = { '.', (char)('0' + us % 1000 / 100), (char)('0' + us % 100 / 10), 0 };
	put_u(l, us / 1000);
	put_s(l, b);
}

/* lock held: the line for the window ending NOW, and a new window */
static void
fl_emit(uint64_t now)
{
	if (g_fl.frames) {
		uint64_t n = g_fl.frames, win = now - g_fl.t0;
		double secs = host_seconds(win);
		struct line l;
		line_begin(&l);
		put_s(&l, "frames: ");
		put_u(&l, n);
		put_s(&l, " in ");
		put_u(&l, (uint64_t)(secs + 0.5));
		put_s(&l, " s (");
		uint64_t fps10 = secs > 0 ? (uint64_t)(n * 10.0 / secs + 0.5) : 0;
		put_u(&l, fps10 / 10);
		put_s(&l, fps10 % 10 ? "." : "");
		if (fps10 % 10) {
			put_u(&l, fps10 % 10);
		}
		put_s(&l, " fps); GPU avg ");
		put_ms(&l, g_fl.gpu / n);
		put_s(&l, " max ");
		put_ms(&l, g_fl.gpu_max);
		put_s(&l, " ms; encode avg ");
		put_ms(&l, g_fl.nenc ? g_fl.enc / g_fl.nenc : 0);
		put_s(&l, " max ");
		put_ms(&l, g_fl.enc_max);
		put_s(&l, " ms; submit ioctl avg ");
		put_ms(&l, g_fl.ioctl / n);
		put_s(&l, " ms; draws/frame ");
		put_u(&l, (g_fl.draws + n / 2) / n);
		put_s(&l, "; wait avg ");
		put_ms(&l, g_fl.nwait ? g_fl.wait / g_fl.nwait : 0);
		put_s(&l, " max ");
		put_ms(&l, g_fl.wait_max);
		put_s(&l, " ms (");
		put_u(&l, g_fl.nwait);
		put_s(&l, " waits); fallback draws ");
		uint64_t fb = __atomic_load_n(&g_perf.fallback_draws, __ATOMIC_RELAXED);
		put_u(&l, fb - g_fl.fb0);
		put_s(&l, "; errors ");
		put_u(&l, g_fl.errors);
		if (om_gt_enabled()) {
			/* gputime.c: GPU execution (pass timestamps, 19.2 MHz) of the frames that have it */
			uint64_t k = g_fl.ngx ? g_fl.ngx : 1;
			put_s(&l, "; GPU exec avg ");
			put_ms(&l, g_fl.gx / k * ticks_per_s() / 19200000u);
			put_s(&l, " max ");
			put_ms(&l, g_fl.gx_max * ticks_per_s() / 19200000u);
			put_s(&l, " ms (");
			put_u(&l, g_fl.ngx);
			put_s(&l, " timed), passes/frame ");
			put_u(&l, (g_fl.gpass + k / 2) / k);
			put_s(&l, ", target kpx/frame ");
			put_u(&l, (g_fl.gpx / k + 500) / 1000);
		}
		uint32_t hpeak = 0, h = om_life_handles(&hpeak);
		put_s(&l, "; GPU handles ");
		put_u(&l, h);
		put_s(&l, " (peak ");
		put_u(&l, hpeak);
		put_s(&l, ", kernel limit ");
		put_u(&l, g_kernel_handles);
		put_s(&l, g_kernel_handles_own ? " for this client)" : " for all)");
		line_emit(&l);

		uint64_t p[FLP_N];
		fl_perf(p);
		for (int i = 0; i < FLP_N; i++) {
			p[i] -= g_fl.p0[i];
		}
		uint64_t tps = ticks_per_s();
		/* the window's parts per frame, in host ticks (exec converted from the always-on counter) */
		uint64_t exec = g_fl.ngx ? g_fl.gx / g_fl.ngx * tps / 19200000u : 0;
		uint64_t gwin = g_fl.gpu / n, parts = exec + g_fl.ioctl / n + g_fl.steps / n + g_fl.post / n;
		line_begin(&l);
		put_s(&l, "frames2: GPU exec avg ");
		put_aon_ms(&l, g_fl.ngx ? g_fl.gx / g_fl.ngx : 0);
		put_s(&l, " max ");
		put_aon_ms(&l, g_fl.gx_max);
		put_s(&l, " ms (");
		put_u(&l, g_fl.ngx);
		put_s(&l, " of ");
		put_u(&l, n);
		put_s(&l, " frames timed, render pass timestamps); GPU window avg ");
		put_ms(&l, gwin);
		put_s(&l, " = exec ");
		put_ms(&l, exec);
		put_s(&l, " + submit ioctl ");
		put_ms(&l, g_fl.ioctl / n);
		put_s(&l, " + CPU steps ");
		put_ms(&l, g_fl.steps / n);
		put_s(&l, " + post-GPU sync ");
		put_ms(&l, g_fl.post / n);
		put_s(&l, " + other ");
		put_ms(&l, gwin > parts ? gwin - parts : 0);
		put_s(&l, " ms; per frame: render passes ");
		put_per(&l, p[FLP_PASSES], n);
		put_s(&l, ", fb-fetch barriers ");
		put_per(&l, p[FLP_FB], n);
		put_s(&l, " (left out ");
		put_per(&l, p[FLP_FBSKIP], n);
		put_s(&l, ": no overlap), blits GPU ");
		put_per(&l, p[FLP_BGPU], n);
		put_s(&l, " / CPU ");
		put_per(&l, p[FLP_BCPU], n);
		put_s(&l, " (mipmaps ");
		put_per(&l, p[FLP_BMIPS], n);
		put_s(&l, ", fills ");
		put_per(&l, p[FLP_BFILLS], n);
		put_s(&l, "; CPU steps ");
		put_per(&l, p[FLP_STEPS], n);
		put_s(&l, ", ");
		put_ms(&l, p[FLP_STEP_T] / n);
		put_s(&l, " ms), waitUntilCompleted ");
		put_per(&l, p[FLP_WAITS], n);
		put_s(&l, " (");
		put_ms(&l, p[FLP_WAIT_T] / n);
		put_s(&l, " ms), driver encode ");
		put_ms(&l, (p[FLP_DRAW_T] + p[FLP_CB_T] + p[FLP_RENC_T]) / n);
		put_s(&l, " of encode ");
		put_ms(&l, g_fl.nenc ? g_fl.enc / g_fl.nenc : 0);
		put_s(&l, " ms, IOSurface textures ");
		put_per(&l, p[FLP_SURF], n);
		put_s(&l, " (");
		put_ms(&l, p[FLP_SURF_T] / n);
		put_s(&l, " ms), pre-GPU sync ");
		put_ms(&l, p[FLP_FLUSH_T] / n);
		put_s(&l, " ms (");
		put_per(&l, p[FLP_FLUSH_IO], n);
		put_s(&l, " OGPU_SYNC), read imports ");
		put_per(&l, p[FLP_RIMP], n);
		put_s(&l, " (seed-skipped ");
		put_per(&l, p[FLP_SKIP], n);
		put_s(&l, ", ");
		put_u(&l, p[FLP_SKIP_B] / n >> 10);
		put_s(&l, " KB), invalidates left out ");
		static uint64_t lazy0;
		uint64_t lz = om_lazy_inval_skipped();
		put_u(&l, (lz - lazy0) / n >> 10);
		lazy0 = lz;
		put_s(&l, " KB");
		line_emit(&l);

		/* frames3 (docs/60fps-plan.md section 12): where CPU waits for the GPU sit (item 4:
		 * CA_FORCE_RESOURCE_SYNC makes finish_image call waitUntilCompleted + the texture's
		 * waitUntilComplete), and what the API 5 GPU-only hints left to the kernel (item 3) */
		uint64_t wmax = __atomic_exchange_n(&g_wait_max, 0, __ATOMIC_RELAXED);
		line_begin(&l);
		put_s(&l, "frames3: per frame: waitUntilCompleted ");
		put_per(&l, p[FLP_WAITS] + p[FLP_WAIT_DONE], n);
		put_s(&l, " calls (blocked ");
		put_per(&l, p[FLP_WAITS], n);
		put_s(&l, ", of them >= 1 ms ");
		put_per(&l, p[FLP_WAIT_LONG], n);
		put_s(&l, "; already completed ");
		put_per(&l, p[FLP_WAIT_DONE], n);
		put_s(&l, "), blocked ");
		put_ms(&l, p[FLP_WAIT_T] / n);
		put_s(&l, " ms (window max ");
		put_ms(&l, wmax);
		put_s(&l, " ms) of encode ");
		put_ms(&l, g_fl.nenc ? g_fl.enc / g_fl.nenc : 0);
		put_s(&l, " ms; texture waitUntilComplete ");
		put_per(&l, p[FLP_TEX_WAIT], n);
		put_s(&l, "; command buffers committed ");
		put_per(&l, p[FLP_COMMITS], n);
		put_s(&l, "; GPU-only hints (API 5) ");
		put_s(&l, om_gpu_only_on() ? "on" : g_api >= OGPU_API_GPU_ONLY ? "off (OCEANMETAL_GPU_ONLY=0)" : "off (kernel API < 5)");
		put_s(&l, ": SUBMIT2 entries ");
		put_per(&l, p[FLP_GO_N], n);
		put_s(&l, " (");
		put_u(&l, p[FLP_GO_B] / n >> 10);
		put_s(&l, " KB), post-GPU invalidates marked SWAP ");
		put_per(&l, p[FLP_SWAP_N], n);
		put_s(&l, " (");
		put_u(&l, p[FLP_SWAP_B] / n >> 10);
		put_s(&l, " KB)");
		line_emit(&l);
		f4_emit(n);     /* the frames4 lines: where the GPU window goes, frames in flight, frame pacing */
	}
	om_gt_window_emit();    /* gputime.c: the window's "GPU passes" line (OCEANMETAL_GPU_TIME), a new window */
	/* omperf.c: the window's per-frame CPU breakdown (frame CPU: ...), the next window's start */
	om_perf_window(g_fl.frames, g_fl.nenc ? g_fl.enc / g_fl.nenc : 0);
	uint64_t every = g_fl.every;
	om_memset(&g_fl, 0, sizeof(g_fl));
	g_fl.every = every;
	g_fl.t0 = now;
	g_fl.fb0 = __atomic_load_n(&g_perf.fallback_draws, __ATOMIC_RELAXED);
	fl_perf(g_fl.p0);
}

/* lock held: is the window over (and the line due)? */
static int
fl_on(uint64_t now)
{
	if (g_fl.every == ~0ull) {
		const char *e = getenv("OCEANMETAL_FRAMELOG_S");
		uint64_t v = 10;
		if (e && *e) {
			v = 0;
			for (; *e >= '0' && *e <= '9' && v < 100000; e++) {
				v = v * 10 + (uint64_t)(*e - '0');
			}
		}
		g_fl.every = v * ticks_per_s();
		g_fl.t0 = now;
		om_perf_window(0, 0);
		fl_perf(g_fl.p0);
	}
	if (g_fl.every && now - g_fl.t0 >= g_fl.every) {
		fl_emit(now);
	}
	return g_fl.every != 0;
}

/* a command buffer retired (C's GPU work, if any, is done) */
static void
fl_frame(struct om_cb *c, int ok)
{
	if (c->ndraws == 0) {
		return;         /* blits (CPU or GPU) / empty command buffers are not frames */
	}
	uint64_t now = mach_absolute_time();
	os_unfair_lock_lock(&g_fl_lock);
	if (fl_on(now)) {
		uint64_t gpu = c->t_gpu_start && c->t_gpu_end > c->t_gpu_start ? c->t_gpu_end - c->t_gpu_start : 0;
		g_fl.frames++;
		g_fl.errors += !ok;
		g_fl.draws += c->ndraws;
		g_fl.gpu += gpu;
		g_fl.gpu_max = gpu > g_fl.gpu_max ? gpu : g_fl.gpu_max;
		if (c->t_enc0 && c->t_kernel_start > c->t_enc0) {
			uint64_t enc = c->t_kernel_start - c->t_enc0;
			g_fl.enc += enc;
			g_fl.nenc++;
			g_fl.enc_max = enc > g_fl.enc_max ? enc : g_fl.enc_max;
		}
		g_fl.ioctl += c->t_ioctl;
		if (c->gt_exec) {
			g_fl.gx += c->gt_exec;
			g_fl.gx_max = c->gt_exec > g_fl.gx_max ? c->gt_exec : g_fl.gx_max;
			g_fl.ngx++;
			g_fl.gpass += c->ngt;
			g_fl.gpx += c->gt_px;
		}
		g_fl.steps += c->t_steps;
		g_fl.post += c->t_post;
		f4_frame(c, gpu);
	}
	os_unfair_lock_unlock(&g_fl_lock);
}

/* commitAndWaitUntilSubmitted blocked for TICKS until completion */
static void
fl_wait(uint64_t ticks)
{
	os_unfair_lock_lock(&g_fl_lock);
	if (fl_on(mach_absolute_time())) {
		g_fl.wait += ticks;
		g_fl.nwait++;
		g_fl.wait_max = ticks > g_fl.wait_max ? ticks : g_fl.wait_max;
	}
	os_unfair_lock_unlock(&g_fl_lock);
}

/* Completed or Error: IOSurface use counts, the resources (released now, as Metal does at
 * completion: a texture the client already dropped goes at once, and with it its OGPU_IMPORT
 * handle, of which the kernel has only 256 for everyone), log, waiters, completed handlers. */
static void
cb_finish(struct om_cb *c, int ok, int async)
{
	id objs[CB_MAXTARGETS];
	if (!ok) {
		om_tl_cb_failed(c);     /* tiled.c: copies this command buffer built hold anything */
		om_tsc_cb_failed(c);    /* tscan.c: its retile / untile of the scanout copy did not happen */
	}
	c->ntl_bld = 0;         /* their textures are released below */
	dump_targets(c, ok);
	os_unfair_lock_lock(&g_sched_lock);     /* commitAndWaitUntilSubmitted reads the list under it */
	uint32_t n = c->ntargets;
	for (uint32_t i = 0; i < n; i++) {
		if (c->target_counted[i]) {
			IOSurfaceDecrementUseCount(om_root(c->targets[i])->surf);
			c->target_counted[i] = 0;
		}
		objs[i] = c->target_objs[i];
		c->target_objs[i] = NULL;
		c->targets[i] = NULL;
	}
	c->ntargets = 0;
	struct om_step *steps = c->steps;
	c->steps = NULL;
	c->steps_tail = &c->steps;
	os_unfair_lock_unlock(&g_sched_lock);
	for (uint32_t i = 0; i < n; i++) {
		objc_release(objs[i]);
	}
	cb_keep_release(c);     /* arenas go back to their pool's reach now, not at dealloc */
	for (struct om_step *st = steps, *nx; st; st = nx) {
		nx = st->next;
		step_drop(st);
	}
	log_commit(c, ok, async);
	if (!ok) {
		om_gm_cb_failed(c);     /* objects.c: GMEM passes off after one failed on the GPU */
	}
	om_gt_finish(c, ok);    /* gputime.c: the passes' GPU time, before the frame line and the handlers */
	fl_frame(c, ok);
	om_life_cb_done(c, ok);                 /* life.c: OCEANMETAL_TEST_HANG_AT's report */
	om_ev_cb_done(c, completion_queue(c));  /* events.c: encodeSignalEvent:, presentDrawable: */
	if (c->group) {
		dispatch_group_leave(c->group);
	}
	fire_handlers(c, 1);
}

static void
cb_scheduled(struct om_cb *c)
{
	uint64_t now = mach_absolute_time();
	if (c->t_kernel_end == 0) {
		c->t_kernel_end = c->t_gpu_start = now;
	}
	cb_status_set(c, CB_SCHEDULED);
	if (c->sgroup) {
		dispatch_group_leave(c->sgroup);
	}
	fire_handlers(c, 0);
}

/* ------------------------------------------------------------ device health */

static struct om_sched g_sched;
static struct om_ibring g_ibr;
static dispatch_semaphore_t g_wake;
static pthread_t g_ct_thread;           /* the completion thread (om_wait_retire never waits on it) */
static int g_thread_state;              /* 0 not started, 1 running, -1 could not start */
static int g_ct_idle;                   /* sched lock: the completion thread sleeps on g_wake (commit signals) */
static struct om_health g_health;       /* sched lock */
static uint64_t g_progress_ms;          /* the completion thread's last progress (atomic) */
/* the frames4 line: when the completion thread entered and left its latest OGPU_WAIT (sched lock;
 * s_retired copies them into the command buffers that wait retired) */
static uint64_t g_kwe_at, g_kw_at;

_Static_assert(OM_EIO == 5 && OM_ENXIO == 6 && OM_EBADF == 9 && OM_ENOMEM == 12 && OM_EINVAL == 22 &&
    OM_ENOTTY == 25 && OM_ENOSPC == 28 && OM_ETIMEDOUT == 60, "m10core.h's errno values are Darwin's");
_Static_assert(OM_WAIT_DONE == OGPU_WAIT_DONE && OM_WAIT_BUSY == OGPU_WAIT_BUSY && OM_WAIT_ABORTED == OGPU_WAIT_ABORTED,
    "m10core.h's OGPU_WAIT results");

/* sched lock held: the GPU cannot run command buffers (WHY, SEQ: the stuck submit) */
static void
health_lose(int why, uint32_t seq)
{
	uint64_t now = om_now_ms();
	if (om_health_lose(&g_health, why, seq, now)) {
		struct line l;
		line_begin(&l);
		put_s(&l, "GPU lost: ");
		put_s(&l, om_lost_desc(why));
		if (why == OM_LOST_STUCK) {
			put_s(&l, " (submit ");
			put_u(&l, seq);
			put_s(&l, ")");
		}
		put_s(&l, ": new command buffers fail at once (MTLCommandBufferErrorAccessRevoked) until /dev/oceangpu "
			  "reports ready (probed every 500 ms)");
		line_emit(&l);
	}
}

/* OGPU_WAIT: 0 with *result / *done, or -errno */
static int
kwait(uint32_t seq, uint32_t timeout_ms, uint32_t *result, uint32_t *done)
{
	struct ogpu_wait w = { seq, timeout_ms, OGPU_WAIT_BUSY, 0 };
	if (ioctl(g_fd, OGPU_WAIT, &w) != 0) {
		int e = *errno_ptr();
		return -(e ? e : 1);
	}
	*result = w.result;
	*done = w.done;
	return 0;
}

/* om_health_check's probe (sched lock held): is the GPU usable again? */
static int
health_probe(void *ctx, const struct om_health *h)
{
	(void)ctx;
	struct ogpu_info info = { 0, 0, 0, 0 };
	int fd_gone = h->why == OM_LOST_FD || g_fd < 0;
	if (!fd_gone && ioctl(g_fd, OGPU_INFO, &info) != 0) {
		fd_gone = *errno_ptr() == OM_EBADF;
		if (!fd_gone) {
			return 0;
		}
	}
	if (fd_gone) {
		/* a new client: every handle of the old one is gone, so only with nothing in flight;
		 * resources made before are refused from now on (res_stale), IOSurfaces re-imported */
		if (g_sched.head != NULL || !om_gpu_reopen()) {
			return 0;
		}
		om_ibring_init(&g_ibr, g_ib.size);
		return 1;
	}
	if (!info.ready) {
		return 0;
	}
	if (h->has_stuck) {     /* the kernel must have ended the submit the watchdog gave up on */
		uint32_t res = OGPU_WAIT_BUSY, done = 0;
		if (kwait(h->stuck_seq, 0, &res, &done) == 0 && res == OGPU_WAIT_BUSY) {
			return 0;
		}
	}
	return 1;
}

/* the committing thread takes the scheduler lock: waits for it (the completion thread holds it
 * across OGPU_SUBMIT2 and the post-GPU sync) counted in om_perf (sched_waits: those over 5 us) */
static uint64_t g_wait_min;

static void
sched_lock_commit(void)
{
	uint64_t t0 = mach_absolute_time();
	os_unfair_lock_lock(&g_sched_lock);
	uint64_t dt = mach_absolute_time() - t0;
	if (g_wait_min == 0) {
		const struct om_perf *p = om_perf_counters();
		g_wait_min = (uint64_t)(5000.0 * p->tb_denom / p->tb_numer) + 1;
	}
	if (dt >= g_wait_min) {
		OM_PERF_ADD(sched_waits, 1);
		OM_PERF_ADD(sched_wait_ticks, dt);
	}
}

/* before a commit: 1 when it must fail at once (the device is lost) */
static int
health_commit_check(void)
{
	int back = 0, fast;
	sched_lock_commit();
	uint64_t since = g_health.since_ms;
	uint32_t nfast = g_health.nfast;
	fast = om_health_check(&g_health, om_now_ms(), health_probe, NULL, &back);
	os_unfair_lock_unlock(&g_sched_lock);
	if (back) {
		logf2("GPU usable again (OGPU_INFO ready): command buffers run again", ", lost for ms ", om_now_ms() - since,
		    ", failed at once meanwhile ", nfast);
	}
	return fast;
}

/* an OGPU_INFO look after the kernel aborted work: ready 0 means hung for good (no oceanrecover=1) */
static void
health_after_abort(void)
{
	struct ogpu_info info = { 0, 0, 0, 0 };
	int r = ioctl(g_fd, OGPU_INFO, &info);
	int e = r ? *errno_ptr() : 0;
	os_unfair_lock_lock(&g_sched_lock);
	if (r != 0 && e == OM_EBADF) {
		health_lose(OM_LOST_FD, 0);
	} else if (r == 0 && !info.ready) {
		health_lose(OM_LOST_HUNG, 0);
	}
	os_unfair_lock_unlock(&g_sched_lock);
}

/* ------------------------------------------------------------ synchronous path (API 1, legacy) */

/* GPU range [from, to) of the stream (inside one chunk) through g_ring and OGPU_SUBMIT (gpu lock
 * held); a range longer than g_ring's IB space (a big chunk) is submitted from its chunk */
static int
run_gpu_sync(struct om_cb *c, uint32_t from, uint32_t to, int *err)
{
	uint32_t *src, h, gen, off;
	if (!cb_chunk_of(c, from, to, &src, &h, &gen, &off)) {
		c->why = "a GPU range crosses a command stream chunk (driver bug)";
		return 0;
	}
	int ref = to - from > IB_MAX_DW;
	if (ref && (h == 0 || gen != g_gpu_gen)) {
		c->why = "the command stream's GPU memory went with an old /dev/oceangpu open";
		return 0;
	}
	if (!flush_targets(c, 0)) {
		c->why = "copying data to the GPU failed";
		return 0;
	}
	if (!ref && !gpu_xfer(OGPU_WRITE, g_ring.handle, RING_IB, src, (uint64_t)(to - from) * 4u)) {
		c->why = "copying the command stream to the GPU failed";
		return 0;
	}
	struct ogpu_submit sb = { ref ? h : g_ring.handle, to - from, ref ? (uint64_t)off * 4u : RING_IB,
		om_gpu_timeout_ms(), 0, 0, 0 };
	int r = ioctl(g_fd, OGPU_SUBMIT, &sb);
	*err = r ? *errno_ptr() : 0;
	c->nsubmit++;
	c->seq = sb.seq;
	c->rbbm = sb.rbbm_status;
	int ok = r == 0;
	if (!ok) {
		c->why = *err == OM_ETIMEDOUT ? "GPU submit hung / ran past its time limit and was aborted (see the kernel log)"
		       : om_errno_lost(*err) ? "the GPU refused the submit: hung, not ready, or /dev/oceangpu gone"
					    : "GPU submit failed (see the kernel log)";
	}
	if (!post_targets(c) && ok) {
		c->why = "copying data from the GPU failed";
		ok = 0;
	}
	return ok;
}

static void async_drain(void);

/* a CPU step of C (blit.c's CPU copies): run and timed (the GPU is idle for it: frames2 line) */
static void
run_step(struct om_cb *c, struct om_step *st)
{
	if (st == NULL || st->run == NULL) {
		return;
	}
	uint64_t t0 = mach_absolute_time();
	for (int i = 0; i < 2; i++) {   /* the invalidates res_after_gpu left out (both: a partial-line write too) */
		struct om_res *r = ST(st->obj[i], K_TEX);
		if (r) {
			(void)res_cpu_view(r);
		}
	}
	st->run(st);
	om_tl_step_end(st);
	struct om_res *d = ST(st->obj[1], K_TEX);
	if (d) {
		om_surf_cpu_wrote(d);   /* an IOSurface destination: its seed (seed_skip) */
	}
	uint64_t dt = mach_absolute_time() - t0;
	c->t_steps += dt;
	OM_PERF_ADD(cpu_steps, 1);
	OM_PERF_ADD(cpu_step_ticks, dt);
}

/* FAST: the device is lost, fail without touching the GPU */
static void
commit_sync(struct om_cb *c, int fast)
{
	async_drain();
	int ok = !c->bad && !fast, err = 0, fail = OM_FAIL_INTERNAL;
	if (fast) {
		c->why = "the GPU is lost (hung, not ready, or /dev/oceangpu gone): refused without running";
		fail = OM_FAIL_DEVLOST;
	} else if (!ok) {
		c->why = c->bad_why[0] ? c->bad_why : "the command buffer used something the driver does not support (see the log)";
		fail = c->bad_fail ? c->bad_fail : OM_FAIL_INTERNAL;
	} else if (cb_dw_pos(c) && !om_gpu_open(0)) {
		ok = 0;
		c->why = "no GPU (/dev/oceangpu not open, or the GPU not ready)";
		fail = OM_FAIL_DEVLOST;
	}
	os_unfair_lock_lock(&g_gpu_lock);
	c->t_kernel_end = c->t_gpu_start = mach_absolute_time();
	cb_scheduled(c);
	if (ok) {
		uint32_t pos = 0;
		struct om_seg cut[CB_MAXCHUNKS];
		for (struct om_step *st = c->steps;; st = st->next) {
			uint32_t end = st ? st->dw_end : cb_dw_pos(c);
			if (end > pos) {
				uint32_t k = om_stream_cut(c->chunks, c->nchunks, pos, end, cut);
				for (uint32_t i = 0; ok && i < k; i++) {
					ok = run_gpu_sync(c, cut[i].from, cut[i].to, &err);
				}
				pos = end;
			}
			if (!ok || st == NULL) {
				break;
			}
			if (st->run) {
				run_step(c, st);
			}
		}
		if (!ok && err) {
			fail = om_fail_from_errno(err);
		}
	}
	os_unfair_lock_unlock(&g_gpu_lock);
	publish_targets(c, ok);
	c->t_gpu_end = mach_absolute_time();
	if (err == OM_ETIMEDOUT) {
		health_after_abort();   /* hung for good, or recovered (oceanrecover=1) */
	} else if (om_errno_lost(err)) {
		os_unfair_lock_lock(&g_sched_lock);
		health_lose(om_errno_lost(err), 0);
		os_unfair_lock_unlock(&g_sched_lock);
	}
	if (!ok) {
		(void)make_error(c, fail, c->why ? c->why : "failed");
	}
	cb_status_set(c, ok ? CB_COMPLETED : CB_ERROR);
	cb_finish(c, ok, 0);
}

/* ------------------------------------------------------------ asynchronous path (API 2) */

/* om_ibring's wait: 1 finished, 0 still running (BLOCK 0), -1 error or the watchdog limit
 * (sched lock held: a ring full of submits the kernel never ends must not block forever) */
static int
ring_wait(void *ctx, uint32_t seq, int block)
{
	(void)ctx;
	if (om_sched_seq_done(&g_sched, seq)) {
		return 1;
	}
	if (block) {
		OM_PERF_ADD(ring_full, 1);      /* the IB ring is full: commit waits for an older submit */
	}
	uint64_t t0 = om_now_ms(), lim = watchdog_ms();
	for (;;) {
		uint32_t res = OGPU_WAIT_BUSY, done = 0;
		int r = kwait(seq, block ? 1000u : 0u, &res, &done);
		if (r != 0) {
			if (om_errno_lost(-r)) {
				health_lose(om_errno_lost(-r), 0);
			}
			return -1;
		}
		if (res != OGPU_WAIT_BUSY) {
			return 1;
		}
		if (!block) {
			return 0;
		}
		if (om_now_ms() - t0 >= lim) {
			health_lose(OM_LOST_STUCK, seq);
			return -1;
		}
	}
}

/* ---- OGPU_SUBMIT2 (API 3) */

_Static_assert(sizeof(struct om_resent) == sizeof(struct ogpu_res) && OM_RES_READ == OGPU_RES_READ &&
    OM_RES_WRITE == OGPU_RES_WRITE && OM_MAXRES == OGPU_MAXRES, "m10core.h's SUBMIT2 list is struct ogpu_res");
/* a command buffer lists up to CB_MAXTARGETS resources; a SUBMIT2 at most OGPU_MAXRES imports
 * (om_reslist_split: the written ones first, the driver cleans the read ones left out) */

static int g_submit2_off;       /* the kernel answered ENOTTY to OGPU_SUBMIT2: SUBMIT_ASYNC from then on */

/* GPU ranges go out with OGPU_SUBMIT2 (sched lock held) */
static int use_submit2(void) { return g_api >= 3 && !g_submit2_off; }

/* C's resource list as m10core sees it (IN has room for CB_RESIN). The GPU publish (publish_emit):
 * the display surface's import is one more entry, written (its SUBMIT2 surface fence: SwapEnd waits
 * for the blit), and the private copy counts as no IOSurface (the frame reaches the surface with
 * the GPU work, not at retirement: -commitAndWaitUntilSubmitted may return once queued). */
#define CB_RESIN (CB_MAXTARGETS + 1)
static uint32_t
cb_resin(struct om_cb *c, struct om_resin *in)
{
	for (uint32_t i = 0; i < c->ntargets; i++) {
		struct om_res *r = om_root(c->targets[i]);
		in[i].handle = r->h;
		in[i].import = (uint8_t)(r->import && r->h);
		in[i].surf = (uint8_t)(r->surf != NULL);
		in[i].written = c->target_written[i];
	}
	uint32_t n = c->ntargets;
	if (c->scan_pub && c->scan_pub <= n) {
		struct om_res *r = om_root(c->targets[c->scan_pub - 1]);
		uint32_t h = om_surf_scan_handle(r);
		in[c->scan_pub - 1].surf = 0;
		if (h) {
			in[n++] = (struct om_resin){ h, 1, 1, 1 };
		} else {
			in[c->scan_pub - 1].surf = 1;   /* (cannot happen: the import goes only with the open) */
		}
	}
	return n;
}

/*
 * OCEANMETAL_SEED_SKIP=1 (off by default; docs/60fps-plan.md section 8): the kernel cleans every
 * listed import before each GPU range (ocean_gpudev.c od_submit2, K5), about 0.7 ms per MB by
 * cache line (mtl-probe CA frame: 3.2 ms per 720x1520 surface). An import the GPU only reads
 * needs that clean only when a CPU wrote it since the last one. CPU writers of an IOSurface lock
 * it, and SweetSurface bumps the seed at every unlock that was not read-only (trapUnlock); the
 * driver's own CPU writes set r->dirty. So a read import whose seed is the one read before its
 * last clean (same open), and that the driver has not written, is left out of the list (and not
 * cleaned by the driver either): IN[i].import is cleared for it. Written imports are always
 * listed. The risk is a writer that never unlocks: its writes would reach the GPU late.
 */
int
om_seed_skip_on(void)
{
	static int v = -1;
	int o = __atomic_load_n(&v, __ATOMIC_RELAXED);
	if (o < 0) {
		const char *e = getenv("OCEANMETAL_SEED_SKIP");
		o = e && e[0] == '1' && e[1] == 0;
		__atomic_store_n(&v, o, __ATOMIC_RELAXED);
	}
	return o;
}

/*
 * Boots 149/150 (seed skip on): Control Center's buttons cut by a horizontal band and its
 * "Not Playing" text missing: some writer changes its surfaces without a seed bump (no locked
 * unlock reaches SweetSurface's trapUnlock). Which one is not known; the seed alone is not
 * enough. So a sampled hash of the surface's CPU view (one 8-byte word every SEED_STRIDE bytes,
 * at most SEED_SAMPLES: the CPU caches are coherent, so a write still in another core's cache is
 * seen) must match too, and a surface whose hash changed under an unchanged seed is never skipped
 * again (logged: "changed without a seed bump"). A small change between two samples can still
 * be missed: SEED_SKIP stays opt-in.
 */
#define SEED_SAMPLES 256u
static uint64_t
seed_hash(const struct om_res *r)
{
	const uint8_t *p = r->cpu;
	uint64_t len = r->len & ~7ull;
	if (p == NULL || len == 0) {
		return 0;
	}
	uint64_t stride = len / SEED_SAMPLES;
	stride = stride < 64u ? 64u : stride & ~7ull;
	uint64_t h = 0xcbf29ce484222325ull;
	for (uint64_t o = 0; o < len; o += stride) {
		h = (h ^ *(const volatile uint64_t *)(const void *)(p + o)) * 0x100000001b3ull;
	}
	return (h ^ *(const volatile uint64_t *)(const void *)(p + len - 8)) * 0x100000001b3ull;
}

static uint32_t g_seed_bad_logged;
static int gpu_only_ok(const struct om_res *r);

/* sched lock held: before the list is split; SEEDS[i] / HASHES[i] get the seed and the sampled
 * hash of each read import */
static void
seed_skip(struct om_cb *c, struct om_resin *in, uint32_t n, uint32_t *seeds, uint64_t *hashes)
{
	int on = om_seed_skip_on();
	for (uint32_t i = 0; i < n; i++) {
		seeds[i] = 0;
		hashes[i] = 0;
		if (i >= c->ntargets || !in[i].import || in[i].written) {
			continue;
		}
		struct om_res *r = om_root(c->targets[i]);
		if (r->surf == NULL) {
			continue;
		}
		OM_PERF_ADD(res_read_imports, 1);
		uint32_t sd = IOSurfaceGetSeed(r->surf);
		seeds[i] = sd;
		if (!on || r->seed_bad || gpu_only_ok(r)) {     /* GPU-only: the kernel's hint instead */
			continue;
		}
		uint64_t hs = seed_hash(r);
		hashes[i] = hs;
		if (r->dirty || r->cl_gen != g_gpu_gen + 1 || r->cl_seed != sd) {
			continue;
		}
		if (hs != r->cl_hash) {
			r->seed_bad = 1;        /* changed under the same seed: this writer does not bump it */
			if (__atomic_fetch_add(&g_seed_bad_logged, 1, __ATOMIC_RELAXED) < 16) {
				struct line l;
				line_begin(&l);
				put_s(&l, "seed skip: IOSurface ");
				put_u(&l, IOSurfaceGetID(r->surf));
				put_s(&l, " (");
				put_u(&l, r->w);
				put_s(&l, "x");
				put_u(&l, r->ht);
				put_s(&l, ", ");
				put_u(&l, r->len >> 10);
				put_s(&l, " KB) changed without a seed bump: cleaned every time from now on");
				line_emit(&l);
			}
			continue;
		}
		in[i].import = 0;       /* neither listed nor cleaned by us: nothing changed it */
		OM_PERF_ADD(res_seed_skips, 1);
		OM_PERF_ADD(res_seed_skip_bytes, r->len);
	}
}

/*
 * API 5 GPU-only hints (xnu patch 2170; docs/60fps-plan.md section 12; OCEANMETAL_GPU_ONLY=0:
 * off). CoreAnimation's swap surfaces are written by the GPU only, yet each frame paid the
 * kernel's clean + invalidate of the 4.4 MB surface inside SUBMIT2 and our OGPU_SYNC_INVAL after
 * the fence. An import a SUBMIT2 listed as written (so the kernel cleaned it), and that no CPU
 * write of ours touched since (om_surf_cpu_wrote clears r->gpu_only and bumps the seed), is
 * listed with OGPU_RES_GPU_ONLY: the kernel then skips the clean if its seed is unchanged too
 * (a writer elsewhere that locks bumps it). The post-GPU invalidate goes out with
 * OGPU_SYNC_SWAP (surface.c om_surf_sync): the kernel leaves it out for a display swap surface.
 */
int
om_gpu_only_on(void)
{
	static int v = -1;
	int o = __atomic_load_n(&v, __ATOMIC_RELAXED);
	if (o < 0) {
		const char *e = getenv("OCEANMETAL_GPU_ONLY");
		o = !(e && e[0] == '0' && e[1] == 0);
		__atomic_store_n(&v, o, __ATOMIC_RELAXED);
	}
	return o && g_api >= OGPU_API_GPU_ONLY;
}

static int
gpu_only_ok(const struct om_res *r)
{
	return r->gpu_only && r->import && r->surf && r->surf_mode == OM_SURF_IMPORT && r->h && r->h == r->go_h &&
	       r->gen == g_gpu_gen && r->go_gen == g_gpu_gen;
}

/* sched lock held: RES[0..NRES) entries whose every user in IN is a GPU-only import get the hint */
static void
gpu_only_hint(struct om_cb *c, const struct om_resin *in, uint32_t nin, struct om_resent *res, int nres)
{
	if (!om_gpu_only_on()) {
		return;
	}
	for (int e = 0; e < nres; e++) {
		int all = 0;
		uint64_t len = 0;
		for (uint32_t i = 0; i < nin; i++) {
			if (!in[i].import || in[i].handle != res[e].handle) {
				continue;
			}
			struct om_res *r = i < c->ntargets ? om_root(c->targets[i]) : NULL;
			if (r == NULL || !gpu_only_ok(r)) {
				all = 0;
				break;
			}
			all = 1;
			len = r->len;
		}
		if (all) {
			res[e].flags |= OGPU_RES_GPU_ONLY;
			OM_PERF_ADD(go_hinted, 1);
			OM_PERF_ADD(go_hint_bytes, len);
		}
	}
}

/* after a successful SUBMIT2: the written imports it listed were cleaned by the kernel (or skipped
 * under the hint): GPU-only from now on, until a CPU write of ours */
static void
gpu_only_mark(struct om_cb *c, const struct om_resin *in, uint32_t nin, const uint8_t *drv)
{
	for (uint32_t i = 0; i < nin && i < c->ntargets; i++) {
		if (in[i].import && in[i].written && !drv[i]) {
			struct om_res *r = om_root(c->targets[i]);
			if (r->surf && r->surf_mode == OM_SURF_IMPORT) {
				r->gpu_only = 1;
				r->go_h = r->h;
				r->go_gen = g_gpu_gen;
			}
		}
	}
}

/* after a successful submit: the read imports the kernel (listed) or the driver cleaned now hold
 * what their seed SEEDS[i] (and hash HASHES[i]) says */
static void
seed_cleaned(struct om_cb *c, const struct om_resin *in, uint32_t n, const uint32_t *seeds, const uint64_t *hashes)
{
	for (uint32_t i = 0; i < n && i < c->ntargets; i++) {
		struct om_res *r = om_root(c->targets[i]);
		if (in[i].import && !in[i].written && r->surf) {
			r->cl_seed = seeds[i];
			r->cl_hash = hashes[i];
			r->cl_gen = g_gpu_gen + 1;
		} else if (in[i].import && in[i].written) {
			r->cl_gen = 0;  /* the GPU writes it: clean it again before the next read */
		}
	}
}

/* SUBMIT2 of 4N bytes at OFF in g_ib listing RES[0..NRES): 0 and *seq, or the errno */
static int
submit2(uint32_t h, uint64_t off, uint32_t n, const struct om_resent *res, int nres, uint32_t *seq)
{
	struct ogpu_submit2 s2 = { h, n, off, om_gpu_timeout_ms(), 0, (uint32_t)nres, 0, (uint64_t)(uintptr_t)res };
	if (ioctl(g_fd, OGPU_SUBMIT2, &s2) != 0) {
		int e = *errno_ptr();
		return e ? e : 1;
	}
	*seq = s2.seq;
	return 0;
}

static int
s_submit(void *ctx, struct om_job *j, const struct om_seg *sg, uint32_t *seq)
{
	(void)ctx;
	uint64_t ts0 = mach_absolute_time();
	struct om_cb *c = j->owner;
	uint32_t n = sg->to - sg->from;
	if (c->t_kernel_end == 0) {
		c->t_kernel_end = c->t_gpu_start = mach_absolute_time();
	}
	/* API 3: every import the command buffer uses, on each of its GPU ranges (a CPU step between
	 * two ranges may have written one: the kernel cleans it again); beyond OGPU_MAXRES the written
	 * ones first, the read ones left out are cleaned here (flush_targets, as on API 2) */
	int k2 = use_submit2();
	static struct om_resin in[CB_RESIN];    /* sched lock held */
	static uint8_t drv[CB_RESIN];
	struct om_resent res[OM_MAXRES];
	int unfenced = 0;
	static uint32_t seeds[CB_RESIN];
	static uint64_t hashes[CB_RESIN];
	uint32_t nin = k2 ? cb_resin(c, in) : 0;
	seed_skip(c, in, nin, seeds, hashes);
	int nres = k2 ? om_reslist_split(in, nin, res, OM_MAXRES, drv, &unfenced) : 0;
	gpu_only_hint(c, in, nin, res, nres);
	uint32_t *src, ch_h, ch_gen, ch_off;
	if (!cb_chunk_of(c, sg->from, sg->to, &src, &ch_h, &ch_gen, &ch_off)) {
		c->why = "a GPU range crosses a command stream chunk (driver bug)";
		return 1;
	}
	uint64_t t0 = mach_absolute_time(), io0 = g_gpu_ioctls;
	int flushed = flush_targets(c, k2);
	for (uint32_t i = 0; flushed && i < nin; i++) {
		uint32_t j = 0;
		while (drv[i] && j < i && !(drv[j] && in[j].handle == in[i].handle)) {
			j++;
		}
		if (drv[i] && j == i) {         /* each handle once */
			if (i < c->ntargets) {
				flushed = res_flush(om_root(c->targets[i]));    /* not listed: the kernel does not clean it */
			} else {
				om_surf_scan_clean(c->targets[c->scan_pub - 1]);        /* the GPU publish's destination */
			}
			OM_PERF_ADD(res_unlisted, 1);
		}
	}
	c->unfenced |= unfenced;
	uint64_t t1 = mach_absolute_time();
	OM_PERF_ADD(flush_ticks, t1 - t0);
	OM_PERF_ADD(flush_ioctls, g_gpu_ioctls - io0);
	if (!flushed) {
		c->why = "copying data to the GPU failed";
		return 1;
	}
	/* the stream is GPU memory (cb_stream): the IB is the stream itself, nothing copied; else a
	 * copy in the IB ring */
	int ref = ch_h && ch_gen == g_gpu_gen;
	uint32_t ibh = ref ? ch_h : g_ib.handle;
	int64_t off = (int64_t)ch_off * 4;
	if (!ref) {
		off = om_ibring_alloc(&g_ibr, (uint64_t)n * 4u, ring_wait, NULL);
		if (off < 0) {
			c->why = g_health.lost ? "no room in the IB ring: the GPU did not finish an earlier submit (watchdog)"
					       : "no room for the command stream in the IB ring (or a fence wait failed)";
			return g_health.lost ? OM_EIO : OM_ENOMEM;
		}
		if (g_ib_cpu) {
			om_memcpy(g_ib_cpu + off, src, (uint64_t)n * 4u);    /* write-combined: the ioctl orders it */
		} else if (!gpu_xfer(OGPU_WRITE, g_ib.handle, (uint64_t)off, src, (uint64_t)n * 4u)) {
			c->why = "copying the command stream to the GPU failed";
			return 1;
		}
		OM_PERF_ADD(copy_bytes, (uint64_t)n * 4u);
	} else {
		OM_PERF_ADD(zero_copy, 1);
	}
	uint64_t t2 = mach_absolute_time();
	OM_PERF_ADD(copy_ticks, t2 - t1);
	uint32_t s = 0;
	int e = k2 ? submit2(ibh, (uint64_t)off, n, res, nres, &s) : -1;
	if (e == OM_ENOTTY /* a kernel that answers 3 but has no SUBMIT2 */) {
		g_submit2_off = 1;
		om_log("OGPU_SUBMIT2: ENOTTY: SUBMIT_ASYNC and the driver's own IOSurface cache maintenance from now on", NULL);
		for (uint32_t i = 0; i < c->ntargets; i++) {
			struct om_res *r = om_root(c->targets[i]);
			if (r->import && !res_flush(r)) {       /* what the kernel would have cleaned */
				c->why = "copying data to the GPU failed";
				return 1;
			}
		}
	} else if (e > 0) {
		c->why = e == OM_EINVAL ? "OGPU_SUBMIT2 failed: EINVAL (a listed buffer not live?)"
		       : om_errno_lost(e) ? "OGPU_SUBMIT2 refused: the GPU is hung (EIO), not ready (ENXIO) or /dev/oceangpu is gone"
					  : "OGPU_SUBMIT2 failed (see the kernel log)";
		health_lose(om_errno_lost(e), 0);
		return e;
	}
	if (e != 0) {
		struct ogpu_submit sb = { ibh, n, (uint64_t)off, om_gpu_timeout_ms(), 0, 0, 0 };
		if (ioctl(g_fd, OGPU_SUBMIT_ASYNC, &sb) != 0) {
			e = *errno_ptr();
			c->why = om_errno_lost(e) ? "OGPU_SUBMIT_ASYNC refused: the GPU is hung (EIO), not ready (ENXIO) or /dev/oceangpu is gone"
						  : "OGPU_SUBMIT_ASYNC failed (see the kernel log)";
			health_lose(om_errno_lost(e), 0);
			return e ? e : 1;
		}
		s = sb.seq;
	} else {
		c->nsubmit2++;
		seed_cleaned(c, in, nin, seeds, hashes);
		gpu_only_mark(c, in, nin, drv);
	}
	if (!ref) {
		om_ibring_push(&g_ibr, (uint64_t)off, (uint64_t)n * 4u, s);
	}
	uint64_t t3 = mach_absolute_time();
	OM_PERF_ADD(ioctl_ticks, t3 - t2);
	OM_PERF_ADD(submits, 1);
	OM_PERF_ADD(submit_ticks, t3 - t0);
	if (c->nsubmit == 0) {          /* frames4: the first range's ioctl, and what was in flight then */
		c->t_ioc0 = t2;
		c->t_ioc1 = t3;
		c->inflight = g_sched.njobs;
	}
	if (!om_on_completion_thread()) {       /* inside -commit (om_sched_add pumped): the render thread's */
		OM_PERF_ADD(commit_submits, 1);
		OM_PERF_ADD(commit_submit_ticks, t3 - ts0);
		OM_PERF_ADD(commit_flush_ticks, t1 - t0);
		OM_PERF_ADD(commit_ioctl_ticks, t3 - t2);
	}
	c->t_ioctl += t3 - t2;
	c->nsubmit++;
	c->seq = s;
	/* copied resources this GPU work writes: later command buffers that use them wait for our retirement */
	for (uint32_t i = 0; i < c->ntargets; i++) {
		struct om_res *r = om_root(c->targets[i]);
		if (c->target_written[i] && !c->target_busy[i] && res_copied(r)) {
			r->busy++;
			c->target_busy[i] = 1;
		}
	}
	*seq = s;
	return 0;
}

static int
s_wait(void *ctx, uint32_t seq, uint32_t timeout_ms, uint32_t *result, uint32_t *done)
{
	(void)ctx;
	int r = kwait(seq, timeout_ms, result, done);
	if (r != 0 && om_errno_lost(-r)) {
		health_lose(om_errno_lost(-r), 0);
	}
	return r ? -1 : 0;
}

static void
s_post(void *ctx, struct om_job *j)
{
	(void)ctx;
	struct om_cb *c = j->owner;
	uint64_t t0 = mach_absolute_time(), io0 = g_gpu_ioctls;
	int ok = post_targets(c);
	uint64_t dt = mach_absolute_time() - t0;
	c->t_post += dt;
	OM_PERF_ADD(post_ticks, dt);
	OM_PERF_ADD(post_ioctls, g_gpu_ioctls - io0);
	if (!ok && !j->failed) {
		j->failed = 1;
		j->err = 1;
		c->why = "copying data from the GPU failed";
	}
}

static void
s_cpu(void *ctx, struct om_job *j, const struct om_seg *sg)
{
	(void)ctx;
	run_step(j->owner, sg->step);
}

static int
s_can_start(void *ctx, struct om_job *j)
{
	(void)ctx;
	struct om_cb *c = j->owner;
	for (uint32_t i = 0; i < c->ntargets; i++) {
		struct om_res *r = om_root(c->targets[i]);
		if (res_copied(r) && r->busy > (int)c->target_busy[i]) {
			return 0;
		}
	}
	return 1;
}

static void
s_scheduled(void *ctx, struct om_job *j)
{
	(void)ctx;
	cb_scheduled(j->owner);
}

static void
s_retired(void *ctx, struct om_job *j)
{
	(void)ctx;
	struct om_cb *c = j->owner;
	publish_targets(c, !j->failed); /* before the status: -waitUntilCompleted (and SwapEnd, CPU copy) come after it */
	for (uint32_t i = 0; i < c->ntargets; i++) {
		if (c->target_busy[i]) {
			om_root(c->targets[i])->busy--;
			c->target_busy[i] = 0;
		}
	}
	c->t_gpu_end = mach_absolute_time();
	c->t_kwe = g_kwe_at;    /* frames4: the OGPU_WAIT that saw it finish */
	c->t_kw = g_kw_at;
	int fail = om_job_fail(j, c->bad_fail ? c->bad_fail : OM_FAIL_INTERNAL);
	if (fail == OM_FAIL_TIMEOUT && j->aborted) {
		c->why = "the kernel aborted its GPU work: it held the oldest submit when the GPU hung, faulted or ran past "
			 "its time limit (OCEANMETAL_GPU_TIMEOUT_MS; the kernel log has the hang decode)";
	} else if (fail == OM_FAIL_VICTIM) {
		c->why = "the kernel aborted its GPU work while recovering from an earlier submit's hang";
	} else if (fail == OM_FAIL_EXPIRED) {
		c->why = "the kernel did not end its GPU work within the driver's watchdog limit (2 x the GPU timeout + 1 s): "
			 "the GPU is treated as lost";
	} else if (fail == OM_FAIL_DEVLOST && c->why == NULL) {
		c->why = "the GPU is lost (hung, not ready, or /dev/oceangpu gone): refused without running";
	}
	if (fail != OM_FAIL_NONE) {
		(void)make_error(c, fail, c->why ? c->why : "failed");
	}
	cb_status_set(c, j->failed ? CB_ERROR : CB_COMPLETED);
}

static const struct om_sched_ops g_sched_ops = {
	s_submit, s_wait, s_post, s_cpu, s_can_start, s_scheduled, s_retired,
};

static void *
completion_main(void *arg)
{
	(void)arg;
	for (;;) {
		void *pool = objc_autoreleasePoolPush();
		uint32_t seq = 0;
		os_unfair_lock_lock(&g_sched_lock);
		int t = om_sched_wait_target(&g_sched, &seq);
		if (t < 0) {
			g_ct_idle = 1;  /* the next commit signals g_wake (only then: no wake-ups while busy) */
		}
		/* while the GPU is stuck (the watchdog fired) nothing queued behind it can finish: give up on
		 * each at once instead of a full limit apiece */
		uint64_t lim = g_health.lost && g_health.why == OM_LOST_STUCK ? 0 : watchdog_ms();
		os_unfair_lock_unlock(&g_sched_lock);
		if (t < 0) {
			__atomic_store_n(&g_progress_ms, om_now_ms(), __ATOMIC_RELEASE);
			objc_autoreleasePoolPop(pool);
			(void)dispatch_semaphore_wait(g_wake, DISPATCH_TIME_FOREVER);
			continue;
		}
		uint32_t res = OGPU_WAIT_BUSY, done = 0;
		OM_PERF_ADD(ct_loops, 1);
		OM_PERF_ADD(ct_kwaits, t > 0);
		/* bounded steps: the kernel ends every submit itself (its time limit), the watchdog covers
		 * a kernel that does not */
		uint64_t kwe = mach_absolute_time();
		int r = t > 0 ? kwait(seq, lim ? 1000u : 0u, &res, &done) : 0;
		uint64_t kw = mach_absolute_time();
		os_unfair_lock_lock(&g_sched_lock);
		g_kwe_at = kwe;
		g_kw_at = kw;
		if (t > 0) {
			if (r != 0 && om_errno_lost(-r)) {
				health_lose(om_errno_lost(-r), 0);
			}
			om_sched_waited(&g_sched, seq, r ? -1 : 0, res, done);
		}
		uint32_t nexp0 = g_sched.nexpired;
		if (om_sched_watchdog(&g_sched, om_now_ms(), lim)) {
			health_lose(OM_LOST_STUCK, g_sched.expired_hi);
			if (g_sched.nexpired - nexp0 == 1 && g_sched.nexpired <= 8) {
				logf2("watchdog: the kernel did not end a submit in time: command buffer failed", " (seq ",
				    g_sched.expired_hi, ", ms ", lim);
			}
		}
		const struct om_job *h0 = g_sched.head;
		uint32_t cur0 = h0 ? h0->cur : 0, nab0 = g_sched.naborted;
		struct om_job *fin = om_sched_collect(&g_sched);
		om_sched_pump(&g_sched);
		int stuck = t == 0 && fin == NULL && g_sched.head == h0 && (h0 == NULL || h0->cur == cur0);
		int aborted = g_sched.naborted != nab0 && !g_health.lost;
		os_unfair_lock_unlock(&g_sched_lock);
		if (!stuck) {
			__atomic_store_n(&g_progress_ms, om_now_ms(), __ATOMIC_RELEASE);
		}
		if (aborted) {
			health_after_abort();   /* recovered (oceanrecover=1: ready) or hung for good */
		}
		while (fin) {
			struct om_job *next = fin->next;
			struct om_cb *c = fin->owner;
			id self = c->self;
			cb_segs_free(c);
			uint64_t f0 = mach_absolute_time();
			cb_finish(c, !fin->failed, 1);
			OM_PERF_ADD(finish_ticks, mach_absolute_time() - f0);
			OM_PERF_ADD(retired, 1);
			objc_release(self);     /* commit's retain */
			fin = next;
		}
		objc_autoreleasePoolPop(pool);
		if (stuck) {
			(void)usleep(1000);     /* not expected (m10core's rules always let the oldest progress) */
		}
	}
	return NULL;
}

/* sched lock held */
static int
start_thread(void)
{
	if (g_thread_state) {
		return g_thread_state > 0;
	}
	g_wake = dispatch_semaphore_create(0);
	om_sched_init(&g_sched, &g_sched_ops, NULL);
	om_ibring_init(&g_ibr, g_ib.size);
	pthread_t t;
	if (g_wake == NULL || pthread_create(&t, NULL, completion_main, NULL) != 0) {
		om_log("cannot start the completion thread: synchronous commits", NULL);
		g_thread_state = -1;
		return 0;
	}
	g_ct_thread = t;
	(void)pthread_detach(t);
	g_thread_state = 1;
	return 1;
}

/* wait until every asynchronous command buffer retired (before a synchronous commit); the
 * completion thread's watchdog bounds this */
static void
async_drain(void)
{
	for (;;) {
		os_unfair_lock_lock(&g_sched_lock);
		int empty = g_thread_state <= 0 || g_sched.head == NULL;
		os_unfair_lock_unlock(&g_sched_lock);
		if (empty) {
			return;
		}
		(void)usleep(200);
	}
}


int
om_on_completion_thread(void)
{
	return __atomic_load_n(&g_thread_state, __ATOMIC_RELAXED) > 0 && pthread_self() == g_ct_thread;
}

/* handle / memory pressure (life.c om_life_relief): wait at most MS for the command buffers in
 * flight now to retire (each releases the resources it used); how many did. Never on the
 * completion thread itself (it would wait for itself). */
uint32_t
om_wait_retire(uint32_t ms)
{
	os_unfair_lock_lock(&g_sched_lock);
	int ok = g_thread_state > 0 && pthread_self() != g_ct_thread;
	uint32_t n0 = ok ? g_sched.njobs : 0;
	os_unfair_lock_unlock(&g_sched_lock);
	if (n0 == 0) {
		return 0;
	}
	uint64_t r0 = __atomic_load_n(&g_perf.retired, __ATOMIC_RELAXED), t0 = om_now_ms();
	for (;;) {
		uint64_t r = __atomic_load_n(&g_perf.retired, __ATOMIC_RELAXED) - r0;
		if (r >= n0 || om_now_ms() - t0 >= ms) {
			return (uint32_t)r;
		}
		(void)usleep(500);
	}
}

/* the steps as segments: GPU ranges between CPU steps */
static int
build_segs(struct om_cb *c)
{
	uint32_t cap = 2 * c->nsteps + 1 + c->nchunks, n = 0, pos = 0;
	/* the usual command buffer (render passes, no blits) needs one: no malloc per commit */
	struct om_seg *sg = cap <= CB_INLINE_SEGS ? c->seg_inline : malloc(cap * sizeof(*sg));
	if (sg == NULL) {
		return 0;
	}
	/* each GPU range from one chunk (a full chunk ended it: one more submit) */
	for (struct om_step *st = c->steps; st; st = st->next) {
		if (st->dw_end > pos) {
			n += om_stream_cut(c->chunks, c->nchunks, pos, st->dw_end, sg + n);
			pos = st->dw_end;
		}
		sg[n++] = (struct om_seg){ OM_SEG_CPU, 0, 0, st, 0, 0 };
	}
	if (cb_dw_pos(c) > pos) {
		n += om_stream_cut(c->chunks, c->nchunks, pos, cb_dw_pos(c), sg + n);
	}
	c->job.seg = sg;
	c->job.nseg = n;
	return 1;
}

/* 0: take the synchronous path instead. FAST: the device is lost: the command buffer fails
 * without touching the GPU, in order behind the ones before it. */
static int
commit_async(id self, struct om_cb *c, int fast)
{
	if (!(cb_dw_pos(c) == 0 || fast || om_gpu_open(0)) || !om_async_ok()) {
		return 0;
	}
	sched_lock_commit();
	int ok = start_thread();
	os_unfair_lock_unlock(&g_sched_lock);
	if (!ok) {
		return 0;
	}
	c->job.owner = c;
	c->job.failed = 0;
	c->job.err = 0;
	c->job.fail = 0;
	if (fast) {
		c->job.failed = 1;
		c->job.err = OM_EIO;
		c->job.fail = OM_FAIL_DEVLOST;
		c->job.nseg = 0;
		c->why = "the GPU is lost (hung, not ready, or /dev/oceangpu gone): refused without running";
	} else if (c->bad || !build_segs(c)) {
		c->job.failed = 1;
		c->job.err = 1;
		c->job.nseg = 0;
		c->why = c->bad ? (c->bad_why[0] ? c->bad_why : "the command buffer used something the driver does not support")
				: "out of memory at commit";
		if (!c->bad) {
			c->job.fail = OM_FAIL_NOMEM;
		}
	}
	objc_retain(self);      /* released by the completion thread at retirement */
	sched_lock_commit();
	om_sched_add(&g_sched, &c->job);
	int wake = g_ct_idle;
	g_ct_idle = 0;
	os_unfair_lock_unlock(&g_sched_lock);
	if (wake) {
		OM_PERF_ADD(wake_signals, 1);
		(void)dispatch_semaphore_signal(g_wake);
	}
	return 1;
}

/* ------------------------------------------------------------ command buffer: commit, wait */

/* Metal's maxCommandBufferCount: a commit waits while OM_MAX_QUEUED command buffers are queued
 * (bounded by the watchdog limit + 2 s, then it goes ahead, logged), so a GPU that falls behind
 * cannot grow the completion queue, and what its command buffers retain, without end. The
 * completion thread never commits, so it cannot wait on itself. Returns the queue length. */
static uint32_t g_nroom_gaveup;

static uint32_t
wait_room(void)
{
	uint64_t t0 = 0;
	for (;;) {
		/* no scheduler lock: the completion thread holds it across OGPU_SUBMIT2 and the post-GPU
		 * sync (ms), and this is a soft limit (a stale count only shifts the wait by a frame) */
		uint32_t n = __atomic_load_n(&g_thread_state, __ATOMIC_RELAXED) > 0 ?
		    __atomic_load_n(&g_sched.njobs, __ATOMIC_RELAXED) : 0;
		if (n < OM_MAX_QUEUED) {
			return n;
		}
		uint64_t now = om_now_ms();
		if (t0 == 0) {
			t0 = now;
		} else if (now - t0 > watchdog_ms() + 2000) {
			if (g_nroom_gaveup++ < 8) {
				logf2("commit: the completion queue stayed full: committed anyway", ", queued ", n, ", ms ", now - t0);
			}
			return n;
		}
		(void)usleep(500);
	}
}

static void
cb_commit(id self, SEL _cmd)
{
	NOTE(self, _cmd);
	struct om_cb *c = ST(self, K_CB);
	if (c == NULL) {
		return;
	}
	if (cb_status_get(c) >= CB_COMMITTED) {
		om_log("commit: command buffer already committed: ignored", NULL);
		return;
	}
	/* life.c: the import cache's clock, the usage line, OCEANMETAL_TEST_HANG_AT (appends to the stream) */
	uint64_t tp = mach_absolute_time();
	om_tl_cb_end(c, !c->bad);       /* tiled.c: its writes are in submission order now, its copies made */
	publish_emit(c);        /* the display's scanout surface: its GPU publish ends the stream */
	om_life_commit(c, wait_room());
	c->self = self;
	uint64_t t0 = c->t_kernel_start = mach_absolute_time();
	OM_PERF_ADD(precommit_ticks, t0 - tp);
	c->group = dispatch_group_create();
	if (c->group) {
		dispatch_group_enter(c->group);
	}
	c->sgroup = dispatch_group_create();
	if (c->sgroup) {
		dispatch_group_enter(c->sgroup);
	}
	cb_status_set(c, CB_COMMITTED);
	if (!om_ev_commit_hook(self, c)) {     /* else held until its encodeWaitForEvent: values (events.c) */
		om_cb_commit_now(self);
	}
	OM_PERF_ADD(commits, 1);
	OM_PERF_ADD(commit_ticks, mach_absolute_time() - t0);
}

void
om_cb_commit_now(id self)
{
	struct om_cb *c = ST(self, K_CB);
	if (c == NULL) {
		return;
	}
	int fast = g_fd >= 0 && health_commit_check();
	if (!commit_async(self, c, fast)) {
		commit_sync(c, fast);
	}
}

static uint32_t g_nwait_gaveup;

/* Wait for G (left at Scheduled / completion). Never forever: the completion thread's watchdog
 * ends every command buffer in its queue, so give up (logged) only if C is in that queue and the
 * thread made no progress for the watchdog limit plus 2 s (a completion thread that is itself
 * stuck). A command buffer held by encodeWaitForEvent: (not queued yet) is waited for as long as
 * it takes, as in Metal. 1: G was left. */
static int
bounded_group_wait(struct om_cb *c, dispatch_group_t g, const char *what)
{
	uint64_t start = om_now_ms(), lim = watchdog_ms() + 2000;
	for (;;) {
		if (dispatch_group_wait(g, dispatch_time(DISPATCH_TIME_NOW, 100ll * 1000000ll)) == 0) {
			return 1;
		}
		uint64_t now = om_now_ms(), p = __atomic_load_n(&g_progress_ms, __ATOMIC_ACQUIRE);
		os_unfair_lock_lock(&g_sched_lock);
		int queued = c->job.owner == c && g_sched.head != NULL;
		os_unfair_lock_unlock(&g_sched_lock);
		if (!queued) {
			start = now;
		}
		if (p < start) {
			p = start;
		}
		if (now - p > lim) {
			if (g_nwait_gaveup++ < 8) {
				logf2(what, ": the completion thread made no progress: returning without the command buffer "
					    "finishing, ms ", now - p, NULL, 0);
			}
			return 0;
		}
	}
}

static void
cb_wait(id self, SEL _cmd)
{
	NOTE(self, _cmd);
	struct om_cb *c = ST(self, K_CB);
	if (c == NULL) {
		return;
	}
	if (cb_status_get(c) < CB_COMMITTED) {
		om_note(ORIG_IMPL, self, _cmd, "called before commit: returns at once (Metal would block forever)", NULL);
		return;
	}
	if (cb_status_get(c) >= CB_COMPLETED) {
		OM_PERF_ADD(wait_done_calls, 1);
		return;
	}
	/* the fence first (the kernel wakes us at its interrupt; at most the watchdog limit), then the
	 * completion thread's retirement */
	uint64_t w0 = mach_absolute_time();
	os_unfair_lock_lock(&g_sched_lock);
	int fence = c->job.full && c->job.has_gpu && !c->job.failed;
	uint32_t seq = c->job.seq;
	os_unfair_lock_unlock(&g_sched_lock);
	uint64_t t0 = om_now_ms(), lim = watchdog_ms();
	for (uint32_t res = OGPU_WAIT_BUSY, done; fence && res == OGPU_WAIT_BUSY;) {
		uint64_t el = om_now_ms() - t0;
		if (el >= lim || kwait(seq, (uint32_t)(lim - el < 1000 ? lim - el : 1000), &res, &done) != 0) {
			break;
		}
	}
	if (c->group) {
		(void)bounded_group_wait(c, c->group, "waitUntilCompleted");
	}
	uint64_t wt = mach_absolute_time() - w0;
	OM_PERF_ADD(wait_calls, 1);
	OM_PERF_ADD(wait_ticks, wt);
	if (host_seconds(wt) >= 0.001) {
		OM_PERF_ADD(wait_long_calls, 1);
	}
	for (uint64_t m = __atomic_load_n(&g_wait_max, __ATOMIC_RELAXED);
	     wt > m && !__atomic_compare_exchange_n(&g_wait_max, &m, wt, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED);) {
	}
}

static void
cb_waitScheduled(id self, SEL _cmd)
{
	NOTE(self, _cmd);
	struct om_cb *c = ST(self, K_CB);
	if (c == NULL || cb_status_get(c) < CB_COMMITTED) {
		return;
	}
	if (cb_status_get(c) < CB_SCHEDULED && c->sgroup) {
		(void)bounded_group_wait(c, c->sgroup, "waitUntilScheduled");
	}
}

/*
 * YES. When it returns (docs/metal-m10.md "API 3: OGPU_SUBMIT2", om_submit_return_early):
 *   - API 3, asynchronous path, every GPU range of the command buffer went out
 *     with OGPU_SUBMIT2, it has not failed, and every IOSurface its GPU work
 *     writes is imported: once every segment is queued (Scheduled). The
 *     kernel recorded the submit on each listed surface and SwapEnd waits for
 *     it (up to 100 ms) before the display reads the surface, which is what
 *     the display path needs the wait for (K3).
 *   - otherwise after completion, as before: a copied surface only reaches its
 *     IOSurface at retirement (OGPU_READ), and SUBMIT_ASYNC arms no fence.
 * Status, completed handlers and IOSurface use counts follow completion
 * either way.
 */
static uint32_t g_nearly, g_nlate, g_nslow;

/*
 * SwapEnd waits 100 ms at most for the surface's submit, then shows it anyway, and the
 * presenter copies it once, without waiting (patch 2084). Boot 100: CA's generic frames take
 * longer than that on the GPU, so every frame was copied before the GPU drew it (black). So the
 * early return is only taken while frames are fast: OCEANMETAL_SWAP_EARLY 0 never, 1 always
 * (as before), unset/other: while the last measured frame (commit to completion, measured every
 * 16th early frame) took under SWAP_FAST_MS. OCEANMETAL_DUMP also waits (its readback).
 */
#define SWAP_FAST_MS 50
static uint32_t g_swap_last_ms = ~0u, g_swap_early_run;

static int
swap_early_mode(void)
{
	static int mode = -1;
	int m = __atomic_load_n(&mode, __ATOMIC_RELAXED);
	if (m < 0) {
		const char *e = getenv("OCEANMETAL_SWAP_EARLY");
		m = e && e[0] == '0' && e[1] == 0 ? 0 : e && e[0] == '1' && e[1] == 0 ? 1 : 2;
		__atomic_store_n(&mode, m, __ATOMIC_RELAXED);
	}
	return m;
}

static BOOL
cb_commitAndWait(id self, SEL _cmd)
{
	uint64_t t0 = om_now_ms();
	cb_commit(self, _cmd);
	struct om_cb *c = ST(self, K_CB);
	int measure = 0;
	if (c && c->job.owner == c) {   /* the asynchronous path took it */
		cb_waitScheduled(self, _cmd);
		struct om_resin in[CB_RESIN];
		os_unfair_lock_lock(&g_sched_lock);
		int early = om_submit_return_early(g_api, c->nsubmit, c->nsubmit2, c->job.failed, in, cb_resin(c, in)) &&
		    !c->unfenced;       /* a written import left out of a SUBMIT2 list has no surface fence */
		os_unfair_lock_unlock(&g_sched_lock);
		if (early) {
			int mode = swap_early_mode();
			uint32_t last = __atomic_load_n(&g_swap_last_ms, __ATOMIC_RELAXED);
			if (om_dump_limit() || mode == 0 ||
			    (mode == 2 && (last >= SWAP_FAST_MS || __atomic_fetch_add(&g_swap_early_run, 1, __ATOMIC_RELAXED) % 16 == 15))) {
				early = 0;
				measure = 1;
				if (mode == 2 && last >= SWAP_FAST_MS && last != ~0u && g_nslow++ == 0) {
					struct line l;
					line_begin(&l);
					put_s(&l, "commitAndWaitUntilSubmitted: waits for completion: a frame took ");
					put_u(&l, last);
					put_s(&l, " ms on the GPU, and SwapEnd shows a surface after 100 ms even if the GPU is not done "
						  "(OCEANMETAL_SWAP_EARLY=1: return once queued anyway)");
					line_emit(&l);
				}
			}
		}
		uint32_t *cnt = early ? &g_nearly : &g_nlate;
		if ((*cnt)++ == 0) {
			om_log(early ? "commitAndWaitUntilSubmitted: returns once queued (SUBMIT2: SwapEnd waits for the surface's submit)"
				     : measure ? "commitAndWaitUntilSubmitted: waits for completion (frame time measured: OCEANMETAL_SWAP_EARLY, OCEANMETAL_DUMP)"
				     : "commitAndWaitUntilSubmitted: waits for completion (no SUBMIT2, a failure, or a copied IOSurface written)",
			    NULL);
		}
		if (early) {
			return YES;
		}
	}
	uint64_t w0 = mach_absolute_time();
	cb_wait(self, _cmd);
	fl_wait(mach_absolute_time() - w0);
	if (measure) {
		uint64_t ms = om_now_ms() - t0;
		__atomic_store_n(&g_swap_last_ms, ms > 0xfffffffeu ? 0xfffffffeu : (uint32_t)ms, __ATOMIC_RELAXED);
	}
	return YES;
}

static void
cb_enqueue(id self, SEL _cmd)
{
	NOTE(self, _cmd);
	struct om_cb *c = ST(self, K_CB);
	if (c && cb_status_get(c) == CB_NOT_ENQUEUED) {
		cb_status_set(c, CB_ENQUEUED);
	}
}

static uint64_t cb_status(id self, SEL _cmd) { NOTE(self, _cmd); struct om_cb *c = ST(self, K_CB); return c ? (uint64_t)cb_status_get(c) : CB_ERROR; }
static id cb_error(id self, SEL _cmd) { NOTE(self, _cmd); struct om_cb *c = ST(self, K_CB); return c && cb_status_get(c) >= CB_COMPLETED ? c->error : NULL; }
static id cb_commandQueue(id self, SEL _cmd) { NOTE(self, _cmd); struct om_cb *c = ST(self, K_CB); return c ? c->queue : NULL; }
static BOOL cb_retainedReferences(id self, SEL _cmd) { NOTE(self, _cmd); return YES; }
static uint64_t cb_zero(id self, SEL _cmd) { NOTE(self, _cmd); return 0; }
static id cb_nil(id self, SEL _cmd) { NOTE(self, _cmd); return NULL; }
static void cb_nop(id self, SEL _cmd) { NOTE(self, _cmd); }
static void cb_nop_id(id self, SEL _cmd, id a) { (void)a; NOTE(self, _cmd); }
static uint64_t cb_protectionOptions(id self, SEL _cmd) { NOTE(self, _cmd); struct om_cb *c = ST(self, K_CB); return c ? c->protection : 0; }
static void cb_setProtectionOptions(id self, SEL _cmd, uint64_t v) { NOTE(self, _cmd); struct om_cb *c = ST(self, K_CB); if (c) { c->protection = v; } }

#define CBTIME(name, field) \
	static double cb_##name(id self, SEL _cmd) { NOTE(self, _cmd); struct om_cb *c = ST(self, K_CB); \
		return c && cb_status_get(c) >= CB_SCHEDULED && c->field ? host_seconds(c->field) : 0.0; }
CBTIME(kernelStartTime, t_kernel_start)
CBTIME(kernelEndTime, t_kernel_end)
CBTIME(GPUStartTime, t_gpu_start)
CBTIME(GPUEndTime, t_gpu_end)

static void
cb_dealloc(id self, SEL _cmd)
{
	(void)_cmd;
	struct om_cb *c = ST(self, K_CB);
	if (c) {
		om_ev_cb_dealloc(c);
		om_tl_cb_end(c, 0);     /* never committed: its pending writes and copies go */
		for (int k = 0; k < 2; k++) {   /* handlers never dispatched (a command buffer never committed) */
			struct om_hlist *hl = k ? &c->sched : &c->done;
			void **v = om_hlist_items(hl);
			for (uint32_t i = 0; i < hl->n; i++) {
				_Block_release(v[i]);
			}
			om_hlist_free(hl);
		}
		for (uint32_t i = 0; i < c->ntargets; i++) {
			if (c->target_counted[i]) {
				IOSurfaceDecrementUseCount(om_root(c->targets[i])->surf);
			}
			objc_release(c->target_objs[i]);
		}
		for (uint32_t i = 0; i < c->nfs; i++) {
			om_clear_fs_unpin(c->fs_slot[i]);       /* the GPU is done with it (or never ran it) */
		}
		for (struct om_step *st = c->steps, *n; st; st = n) {
			n = st->next;
			step_drop(st);
		}
		if (c->group) {
			dispatch_release(c->group);
		}
		if (c->sgroup) {
			dispatch_release(c->sgroup);
		}
		cb_segs_free(c);
		set_obj(&c->queue, NULL);
		set_obj(&c->label, NULL);
		set_obj(&c->error, NULL);
		cb_keep_release(c);
		free(c->keep);
		cb_stream_put(c);
		free(c);
	}
	super_dealloc(self);
}

/* ------------------------------------------------------------ private test methods (mtl-probe --robust) */

/* -oceanEncodeGPUHang: (BOOL): append a CP_WAIT_REG_MEM to CB that waits for a word nothing
 * writes (g_ctl's scratch page + 0x800 stays 0) to equal 0x0badf00d, so the CP spins until the
 * kernel's time limit for the submit ends it: hang decode, recovery (oceanrecover=1) or a hung
 * GPU, and the command buffer fails with Timeout. Only for testing the failure paths. */
static BOOL
dev_oceanEncodeGPUHang(id self, SEL _cmd, id cb)
{
	NOTE(self, _cmd);
	struct om_cb *c = ST(cb, K_CB);
	if (c == NULL || cb_status_get(c) >= CB_COMMITTED) {
		return NO;
	}
	return om_cb_encode_hang(c) ? YES : NO;
}

/* the hang itself, also for OCEANMETAL_TEST_HANG_AT (life.c, at commit before Committed) */
int
om_cb_encode_hang(struct om_cb *c)
{
	if (!om_gpu_open(0) || g_ctl.gpu_addr == 0 || !cb_stream_room(c, 8)) {
		return 0;
	}
	uint64_t poll = g_ctl.gpu_addr + CTL_SCR + 0x800u;
	/* CP_WAIT_REG_MEM (0x3c): FUNCTION WRITE_EQ (3) | POLL POLL_MEMORY (1 << 4), POLL_ADDR, REF,
	 * MASK, DELAY_LOOP_CYCLES (adreno_pm4.xml) */
	om_p7(&c->s, 0x3cu, 6, 0x13u, (uint32_t)poll, (uint32_t)(poll >> 32), 0x0badf00du, 0xffffffffu, 0x10u);
	if (c->s.overflow) {
		return 0;
	}
	c->ndraws++;
	static uint32_t nlog;
	if (__atomic_fetch_add(&nlog, 1, __ATOMIC_RELAXED) < 8) {
		logf2("oceanEncodeGPUHang: a CP_WAIT_REG_MEM that never matches: the kernel's time limit must end it", ", ms ",
		    om_gpu_timeout_ms(), NULL, 0);
	}
	return 1;
}

/* -oceanSimulateMemoryWarning (mtl-probe --soak): what a DISPATCH_SOURCE_TYPE_MEMORYPRESSURE warning does */
static void
dev_oceanSimulateMemoryWarning(id self, SEL _cmd)
{
	NOTE(self, _cmd);
	om_life_memory_warning(0);
}

/* -oceanUsageCounters:count: (mtl-probe --soak): life.c om_life_counters */
static uint32_t
dev_oceanUsageCounters(id self, SEL _cmd, uint64_t *out, uint32_t n)
{
	NOTE(self, _cmd);
	return out ? om_life_counters(out, n) : 0;
}

static uint32_t dev_oceanGPUTimeoutMS(id self, SEL _cmd) { NOTE(self, _cmd); return om_gpu_timeout_ms(); }

static BOOL
dev_oceanGPULost(id self, SEL _cmd)
{
	NOTE(self, _cmd);
	os_unfair_lock_lock(&g_sched_lock);
	int lost = g_health.lost;
	os_unfair_lock_unlock(&g_sched_lock);
	return lost ? YES : NO;
}

/* ------------------------------------------------------------ registration */

int
om_cmdbuf_init(Class dev)
{
	int ok = 1;
	Class c = g_cls[K_QUEUE];
	ok &= om_add(c, "commandBuffer", (void *)queue_commandBuffer, "@16@0:8");
	ok &= om_add(c, "commandBufferWithUnretainedReferences", (void *)queue_commandBuffer, "@16@0:8");
	ok &= om_add(c, "commandBufferWithDescriptor:", (void *)queue_commandBufferWithDescriptor, "@24@0:8@16");
	ok &= om_add(c, "setGPUPriority:", (void *)queue_set_gpuPriority, "v24@0:8Q16");
	ok &= om_add(c, "GPUPriority", (void *)queue_get_gpuPriority, "Q16@0:8");
	ok &= om_add(c, "setBackgroundGPUPriority:", (void *)queue_set_bgPriority, "v24@0:8Q16");
	ok &= om_add(c, "backgroundGPUPriority", (void *)queue_get_bgPriority, "Q16@0:8");
	ok &= om_add(c, "setCompletionQueue:", (void *)queue_setCompletionQueue, "v24@0:8@16");
	ok &= om_add(c, "completionQueue", (void *)queue_completionQueue, "@16@0:8");
	ok &= om_add(c, "setSubmissionQueue:", (void *)queue_setSubmissionQueue, "v24@0:8@16");
	ok &= om_add(c, "submissionQueue", (void *)queue_submissionQueue, "@16@0:8");
	ok &= om_add(c, "insertDebugCaptureBoundary", (void *)queue_nop, "v16@0:8");
	ok &= om_add(c, "finish", (void *)queue_nop, "v16@0:8");
	ok &= om_add(c, "dealloc", (void *)queue_dealloc, "v16@0:8");
	om_adopt(c, "MTLCommandQueue");

	c = g_cls[K_CB];
	ok &= om_add(c, "commit", (void *)cb_commit, "v16@0:8");
	ok &= om_add(c, "commitAndWaitUntilSubmitted", (void *)cb_commitAndWait, "B16@0:8");
	ok &= om_add(c, "enqueue", (void *)cb_enqueue, "v16@0:8");
	ok &= om_add(c, "waitUntilCompleted", (void *)cb_wait, "v16@0:8");
	ok &= om_add(c, "waitUntilScheduled", (void *)cb_waitScheduled, "v16@0:8");
	ok &= om_add(c, "addCompletedHandler:", (void *)cb_addCompleted, "v24@0:8@?16");
	ok &= om_add(c, "addScheduledHandler:", (void *)cb_addScheduled, "v24@0:8@?16");
	ok &= om_add(c, "status", (void *)cb_status, "Q16@0:8");
	ok &= om_add(c, "error", (void *)cb_error, "@16@0:8");
	ok &= om_add(c, "errorOptions", (void *)cb_zero, "Q16@0:8");
	ok &= om_add(c, "logs", (void *)cb_nil, "@16@0:8");
	ok &= om_add(c, "commandQueue", (void *)cb_commandQueue, "@16@0:8");
	ok &= om_add(c, "retainedReferences", (void *)cb_retainedReferences, "B16@0:8");
	ok &= om_add(c, "protectionOptions", (void *)cb_protectionOptions, "Q16@0:8");
	ok &= om_add(c, "setProtectionOptions:", (void *)cb_setProtectionOptions, "v24@0:8Q16");
	ok &= om_add(c, "kernelStartTime", (void *)cb_kernelStartTime, "d16@0:8");
	ok &= om_add(c, "kernelEndTime", (void *)cb_kernelEndTime, "d16@0:8");
	ok &= om_add(c, "GPUStartTime", (void *)cb_GPUStartTime, "d16@0:8");
	ok &= om_add(c, "GPUEndTime", (void *)cb_GPUEndTime, "d16@0:8");
	ok &= om_add(c, "pushDebugGroup:", (void *)cb_nop_id, "v24@0:8@16");
	ok &= om_add(c, "popDebugGroup", (void *)cb_nop, "v16@0:8");
	ok &= om_add(c, "dealloc", (void *)cb_dealloc, "v16@0:8");
	ok &= om_gt_init(c, dev);    /* gputime.c: oceanGPUExecTime */
	om_adopt(c, "MTLCommandBuffer");

	ok &= om_add(dev, "newCommandQueue", (void *)dev_newCommandQueue, "@16@0:8");
	ok &= om_add(dev, "newCommandQueueWithMaxCommandBufferCount:", (void *)dev_newCommandQueueWithMax, "@24@0:8Q16");
	ok &= om_add(dev, "newCommandQueueWithDescriptor:", (void *)dev_newCommandQueueWithDescriptor, "@24@0:8@16");
	ok &= om_events_init(dev, c);   /* events.c, drawable.c: events and presentDrawable: on this class */
	ok &= om_add(dev, "oceanEncodeGPUHang:", (void *)dev_oceanEncodeGPUHang, "B24@0:8@16");
	ok &= om_add(dev, "oceanGPUTimeoutMS", (void *)dev_oceanGPUTimeoutMS, "I16@0:8");
	ok &= om_add(dev, "oceanGPULost", (void *)dev_oceanGPULost, "B16@0:8");
	ok &= om_add(dev, "oceanSimulateMemoryWarning", (void *)dev_oceanSimulateMemoryWarning, "v16@0:8");
	ok &= om_add(dev, "oceanUsageCounters:count:", (void *)dev_oceanUsageCounters, "I28@0:8^Q16I24");
	om_life_init();         /* life.c: memory warnings release the pools and idle imports */
	return ok;
}
