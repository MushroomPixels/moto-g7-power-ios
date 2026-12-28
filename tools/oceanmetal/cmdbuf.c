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
 * in MTLCommandBufferErrorDomain: 1 Internal, 2 Timeout: a submit timed out or
 * the kernel aborted it after a hang). kernelStartTime is commit,
 * kernelEndTime = GPUStartTime the first submit, GPUEndTime retirement, in
 * seconds of the host time base (mach_absolute_time), as CACurrentMediaTime
 * counts.
 *
 * SPDX-License-Identifier: MIT
 */
#include "om_obj.h"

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

/* ------------------------------------------------------------ queue */

static id
new_queue(void)
{
	struct om_queue *q = calloc(1, sizeof(*q));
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
	return objc_autorelease(om_create(K_CB, c));
}

static id queue_commandBufferWithDescriptor(id self, SEL _cmd, id d) { (void)d; return queue_commandBuffer(self, _cmd); }


/* ------------------------------------------------------------ command buffer: recording */

static int cb_status_get(struct om_cb *c) { return __atomic_load_n(&c->status, __ATOMIC_ACQUIRE); }
static void cb_status_set(struct om_cb *c, int st) { __atomic_store_n(&c->status, st, __ATOMIC_RELEASE); }

void
cb_fail(struct om_cb *c, const char *why)
{
	if (!c->bad) {
		om_log("command buffer will fail: ", why);
	}
	c->bad = 1;
}

int
cb_use(struct om_cb *c, id obj, struct om_res *r, int gpu_writes)
{
	for (uint32_t i = 0; i < c->ntargets; i++) {
		if (c->targets[i] == r) {
			c->target_written[i] |= (uint8_t)(gpu_writes != 0);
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

int cb_add_target(struct om_cb *c, id tex, struct om_res *r) { return cb_use(c, tex, r, 1); }

int
cb_emit(struct om_cb *c, const struct om_draw *d)
{
	if (c->dw == NULL) {
		c->dw = malloc(IB_MAX_DW * 4u);
		if (c->dw == NULL) {
			return 0;
		}
		c->s.dw = c->dw;
		c->s.n = 0;
		c->s.cap = IB_MAX_DW;
		c->s.overflow = 0;
	}
	if (om_emit_draw(&c->s, d) != 0 || c->s.overflow) {
		return 0;
	}
	c->ndraws++;
	return 1;
}

static void
step_drop(struct om_step *st)
{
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
	st->dw_end = c->s.n;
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

/* One work item: the scheduled (DONE 0) or completed (1) handlers added so far. */
static void
run_handlers(id self, int done)
{
	struct om_cb *c = ST(self, K_CB);
	void *list[CB_MAXBLOCKS];
	uint32_t n = 0;
	if (c) {
		os_unfair_lock_lock(&c->hlock);
		uint32_t *cnt = done ? &c->ndone : &c->nsched;
		for (; n < *cnt; n++) {
			list[n] = (done ? c->done : c->sched)[n];
		}
		*cnt = 0;
		os_unfair_lock_unlock(&c->hlock);
	}
	void *pool = objc_autoreleasePoolPush();
	for (uint32_t i = 0; i < n; i++) {
		call_block(list[i], self);
		_Block_release(list[i]);
	}
	objc_autoreleasePoolPop(pool);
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
	int any = done ? c->ndone != 0 : c->nsched != 0;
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
	os_unfair_lock_lock(&c->hlock);
	uint32_t *n = done ? &c->ndone : &c->nsched;
	int full = *n >= CB_MAXBLOCKS, fired = done ? c->fired : c->fired_sched;
	if (!full) {
		(done ? c->done : c->sched)[(*n)++] = _Block_copy(block);
	}
	os_unfair_lock_unlock(&c->hlock);
	if (full) {
		om_log("addCompletedHandler/addScheduledHandler: more than 16: dropped", NULL);
		return;
	}
	if (fired) {            /* that point was already reached: dispatch it now */
		dispatch_handlers(self, c, done);
	}
}

static void cb_addCompleted(id self, SEL _cmd, void *b) { cb_add_handler(self, _cmd, b, 1); }
static void cb_addScheduled(id self, SEL _cmd, void *b) { cb_add_handler(self, _cmd, b, 0); }

/* ------------------------------------------------------------ command buffer: common commit parts */

static int
make_error(struct om_cb *c, long code, const char *why)
{
	Class ke = objc_getClass("NSError"), kd = objc_getClass("NSDictionary"), ks = objc_getClass("NSString");
	if (ke == NULL || c->error) {
		return 0;
	}
	void *pool = objc_autoreleasePoolPush();
	id info = NULL;
	if (kd && ks) {
		id str = ((id (*)(id, SEL, const char *))objc_msgSend)((id)ks, S("stringWithUTF8String:"), why);
		info = str ? ((id (*)(id, SEL, id, id))objc_msgSend)((id)kd, S("dictionaryWithObject:forKey:"), str,
		    OCEAN_CFSTR("NSLocalizedDescription")) : NULL;
	}
	c->error = ((id (*)(id, SEL, id, long, id))objc_msgSend)(msg_id((id)ke, "alloc"), S("initWithDomain:code:userInfo:"),
	    OCEAN_CFSTR("MTLCommandBufferErrorDomain"), code, info);
	objc_autoreleasePoolPop(pool);
	return 1;
}

static int *errno_ptr(void) { return __error(); }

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
			if (r->surf) {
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
		if (c->target_written[i] && !res_invalidate(c->targets[i])) {
			ok = 0;
		}
	}
	return ok;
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
	put_u(&l, c->s.n);
	put_s(&l, " dwords");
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

/* Completed or Error: IOSurface use counts, log, waiters, completed handlers. */
static void
cb_finish(struct om_cb *c, int ok, int async)
{
	for (uint32_t i = 0; i < c->ntargets; i++) {
		if (c->target_counted[i]) {
			IOSurfaceDecrementUseCount(om_root(c->targets[i])->surf);
			c->target_counted[i] = 0;
		}
	}
	log_commit(c, ok, async);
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

/* ------------------------------------------------------------ synchronous path (API 1, legacy) */

/* GPU range [from, to) of the IB through g_ring and OGPU_SUBMIT (gpu lock held). */
static int
run_gpu_sync(struct om_cb *c, uint32_t from, uint32_t to, int *err)
{
	if (!flush_targets(c, 0)) {
		c->why = "copying data to the GPU failed";
		return 0;
	}
	if (!gpu_xfer(OGPU_WRITE, g_ring.handle, RING_IB, c->dw + from, (uint64_t)(to - from) * 4u)) {
		c->why = "copying the command stream to the GPU failed";
		return 0;
	}
	struct ogpu_submit sb = { g_ring.handle, to - from, RING_IB, SUBMIT_TIMEOUT_MS, 0, 0, 0 };
	int r = ioctl(g_fd, OGPU_SUBMIT, &sb);
	*err = r ? *errno_ptr() : 0;
	c->nsubmit++;
	c->seq = sb.seq;
	c->rbbm = sb.rbbm_status;
	int ok = r == 0;
	if (!ok) {
		c->why = *err == 60 ? "GPU submit timed out (see the kernel log)" : "GPU submit failed (see the kernel log)";
	}
	if (!post_targets(c) && ok) {
		c->why = "copying data from the GPU failed";
		ok = 0;
	}
	return ok;
}

static void async_drain(void);

static void
commit_sync(struct om_cb *c)
{
	async_drain();
	int ok = !c->bad, err = 0;
	if (!ok) {
		c->why = "the command buffer used something the driver does not support (see the log)";
	} else if (c->s.n && !om_gpu_open(0)) {
		ok = 0;
		c->why = "no GPU (/dev/oceangpu not open)";
	}
	os_unfair_lock_lock(&g_gpu_lock);
	c->t_kernel_end = c->t_gpu_start = mach_absolute_time();
	cb_scheduled(c);
	if (ok) {
		uint32_t pos = 0;
		for (struct om_step *st = c->steps; ok && st; st = st->next) {
			if (st->dw_end > pos) {
				ok = run_gpu_sync(c, pos, st->dw_end, &err);
				pos = st->dw_end;
			}
			if (ok && st->run) {
				st->run(st);
			}
		}
		if (ok && c->s.n > pos) {
			ok = run_gpu_sync(c, pos, c->s.n, &err);
		}
	}
	os_unfair_lock_unlock(&g_gpu_lock);
	c->t_gpu_end = mach_absolute_time();
	if (!ok) {
		(void)make_error(c, err == 60 /* ETIMEDOUT */ ? 2 : 1, c->why ? c->why : "failed");
	}
	cb_status_set(c, ok ? CB_COMPLETED : CB_ERROR);
	cb_finish(c, ok, 0);
}

/* ------------------------------------------------------------ asynchronous path (API 2) */

static os_unfair_lock g_sched_lock;     /* g_sched, g_ibr, g_ib's contents, om_res.busy */
static struct om_sched g_sched;
static struct om_ibring g_ibr;
static dispatch_semaphore_t g_wake;
static int g_thread_state;              /* 0 not started, 1 running, -1 could not start */

static int
kwait(uint32_t seq, uint32_t timeout_ms, uint32_t *result, uint32_t *done)
{
	struct ogpu_wait w = { seq, timeout_ms, OGPU_WAIT_BUSY, 0 };
	if (ioctl(g_fd, OGPU_WAIT, &w) != 0) {
		return -1;
	}
	*result = w.result;
	*done = w.done;
	return 0;
}

/* om_ibring's wait: 1 finished, 0 still running (BLOCK 0), -1 error */
static int
ring_wait(void *ctx, uint32_t seq, int block)
{
	(void)ctx;
	if (om_sched_seq_done(&g_sched, seq)) {
		return 1;
	}
	for (;;) {
		uint32_t res = OGPU_WAIT_BUSY, done = 0;
		if (kwait(seq, block ? 1000u : 0u, &res, &done) != 0) {
			return -1;
		}
		if (res != OGPU_WAIT_BUSY) {
			return 1;
		}
		if (!block) {
			return 0;
		}
	}
}

/* ---- OGPU_SUBMIT2 (API 3) */

_Static_assert(sizeof(struct om_resent) == sizeof(struct ogpu_res) && OM_RES_READ == OGPU_RES_READ &&
    OM_RES_WRITE == OGPU_RES_WRITE && OM_MAXRES == OGPU_MAXRES, "m10core.h's SUBMIT2 list is struct ogpu_res");
/* a command buffer lists at most CB_MAXTARGETS resources, so its imports always fit one SUBMIT2;
 * om_reslist_build's -1 (the command buffer fails) guards against either limit changing */
_Static_assert(CB_MAXTARGETS <= OGPU_MAXRES, "more resources per command buffer than OGPU_MAXRES");

static int g_submit2_off;       /* the kernel answered ENOTTY to OGPU_SUBMIT2: SUBMIT_ASYNC from then on */

/* GPU ranges go out with OGPU_SUBMIT2 (sched lock held) */
static int use_submit2(void) { return g_api >= 3 && !g_submit2_off; }

/* C's resource list as m10core sees it (IN has room for CB_MAXTARGETS) */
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
	return c->ntargets;
}

/* SUBMIT2 of 4N bytes at OFF in g_ib listing RES[0..NRES): 0 and *seq, or the errno */
static int
submit2(uint64_t off, uint32_t n, const struct om_resent *res, int nres, uint32_t *seq)
{
	struct ogpu_submit2 s2 = { g_ib.handle, n, off, SUBMIT_TIMEOUT_MS, 0, (uint32_t)nres, 0, (uint64_t)(uintptr_t)res };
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
	struct om_cb *c = j->owner;
	uint32_t n = sg->to - sg->from;
	if (c->t_kernel_end == 0) {
		c->t_kernel_end = c->t_gpu_start = mach_absolute_time();
	}
	/* API 3: every import the command buffer uses, on each of its GPU ranges (a CPU step between
	 * two ranges may have written one: the kernel cleans it again) */
	int k2 = use_submit2();
	struct om_resin in[CB_MAXTARGETS];
	struct om_resent res[OM_MAXRES];
	int nres = k2 ? om_reslist_build(in, cb_resin(c, in), res, OM_MAXRES) : 0;
	if (nres < 0) {
		c->why = "more imported IOSurfaces in one command buffer than OGPU_SUBMIT2 can list (OGPU_MAXRES)";
		return 1;
	}
	if (!flush_targets(c, k2)) {
		c->why = "copying data to the GPU failed";
		return 1;
	}
	int64_t off = om_ibring_alloc(&g_ibr, (uint64_t)n * 4u, ring_wait, NULL);
	if (off < 0) {
		c->why = "no room for the command stream in the IB ring (or a fence wait failed)";
		return 1;
	}
	if (g_ib_cpu) {
		om_memcpy(g_ib_cpu + off, c->dw + sg->from, (uint64_t)n * 4u);    /* write-combined: the ioctl orders it */
	} else if (!gpu_xfer(OGPU_WRITE, g_ib.handle, (uint64_t)off, c->dw + sg->from, (uint64_t)n * 4u)) {
		c->why = "copying the command stream to the GPU failed";
		return 1;
	}
	uint32_t s = 0;
	int e = k2 ? submit2((uint64_t)off, n, res, nres, &s) : -1;
	if (e == 25 /* ENOTTY: a kernel that answers 3 but has no SUBMIT2 */) {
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
		c->why = e == 22 ? "OGPU_SUBMIT2 failed: EINVAL (a listed buffer not live?)" : "OGPU_SUBMIT2 failed (see the kernel log)";
		return e;
	}
	if (e != 0) {
		struct ogpu_submit sb = { g_ib.handle, n, (uint64_t)off, SUBMIT_TIMEOUT_MS, 0, 0, 0 };
		if (ioctl(g_fd, OGPU_SUBMIT_ASYNC, &sb) != 0) {
			e = *errno_ptr();
			c->why = "OGPU_SUBMIT_ASYNC failed (see the kernel log)";
			return e ? e : 1;
		}
		s = sb.seq;
	} else {
		c->nsubmit2++;
	}
	om_ibring_push(&g_ibr, (uint64_t)off, (uint64_t)n * 4u, s);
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
	return kwait(seq, timeout_ms, result, done);
}

static void
s_post(void *ctx, struct om_job *j)
{
	(void)ctx;
	struct om_cb *c = j->owner;
	if (!post_targets(c) && !j->failed) {
		j->failed = 1;
		j->err = 1;
		c->why = "copying data from the GPU failed";
	}
}

static void
s_cpu(void *ctx, struct om_job *j, const struct om_seg *sg)
{
	(void)ctx;
	(void)j;
	struct om_step *st = sg->step;
	if (st && st->run) {
		st->run(st);
	}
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
	for (uint32_t i = 0; i < c->ntargets; i++) {
		if (c->target_busy[i]) {
			om_root(c->targets[i])->busy--;
			c->target_busy[i] = 0;
		}
	}
	c->t_gpu_end = mach_absolute_time();
	if (j->failed) {
		if (j->aborted) {
			c->why = "GPU work aborted after a hang or timeout (see the kernel log)";
		}
		(void)make_error(c, j->aborted || j->err == 60 /* ETIMEDOUT */ ? 2 : 1, c->why ? c->why : "failed");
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
		os_unfair_lock_unlock(&g_sched_lock);
		if (t < 0) {
			objc_autoreleasePoolPop(pool);
			(void)dispatch_semaphore_wait(g_wake, DISPATCH_TIME_FOREVER);
			continue;
		}
		uint32_t res = OGPU_WAIT_BUSY, done = 0;
		int r = t > 0 ? kwait(seq, 1000, &res, &done) : 0;
		os_unfair_lock_lock(&g_sched_lock);
		if (t > 0) {
			om_sched_waited(&g_sched, seq, r, res, done);
		}
		const struct om_job *h0 = g_sched.head;
		uint32_t cur0 = h0 ? h0->cur : 0;
		struct om_job *fin = om_sched_collect(&g_sched);
		om_sched_pump(&g_sched);
		int stuck = t == 0 && fin == NULL && g_sched.head == h0 && (h0 == NULL || h0->cur == cur0);
		os_unfair_lock_unlock(&g_sched_lock);
		while (fin) {
			struct om_job *next = fin->next;
			struct om_cb *c = fin->owner;
			id self = c->self;
			free(fin->seg);
			fin->seg = NULL;
			cb_finish(c, !fin->failed, 1);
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
	(void)pthread_detach(t);
	g_thread_state = 1;
	return 1;
}

/* wait until every asynchronous command buffer retired (before a synchronous commit) */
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

/* the steps as segments: GPU ranges between CPU steps */
static int
build_segs(struct om_cb *c)
{
	uint32_t cap = 2 * c->nsteps + 1, n = 0, pos = 0;
	struct om_seg *sg = malloc(cap * sizeof(*sg));
	if (sg == NULL) {
		return 0;
	}
	for (struct om_step *st = c->steps; st; st = st->next) {
		if (st->dw_end > pos) {
			sg[n++] = (struct om_seg){ OM_SEG_GPU, pos, st->dw_end, NULL };
			pos = st->dw_end;
		}
		sg[n++] = (struct om_seg){ OM_SEG_CPU, 0, 0, st };
	}
	if (c->s.n > pos) {
		sg[n++] = (struct om_seg){ OM_SEG_GPU, pos, c->s.n, NULL };
	}
	c->job.seg = sg;
	c->job.nseg = n;
	return 1;
}

/* 0: take the synchronous path instead */
static int
commit_async(id self, struct om_cb *c)
{
	if (!(c->s.n == 0 || om_gpu_open(0)) || !om_async_ok()) {
		return 0;
	}
	os_unfair_lock_lock(&g_sched_lock);
	int ok = start_thread();
	os_unfair_lock_unlock(&g_sched_lock);
	if (!ok) {
		return 0;
	}
	c->job.owner = c;
	c->job.failed = 0;
	c->job.err = 0;
	if (c->bad || !build_segs(c)) {
		c->job.failed = 1;
		c->job.err = 1;
		c->job.nseg = 0;
		c->why = c->bad ? "the command buffer used something the driver does not support (see the log)"
				: "out of memory at commit";
	}
	objc_retain(self);      /* released by the completion thread at retirement */
	os_unfair_lock_lock(&g_sched_lock);
	om_sched_add(&g_sched, &c->job);
	os_unfair_lock_unlock(&g_sched_lock);
	(void)dispatch_semaphore_signal(g_wake);
	return 1;
}

/* ------------------------------------------------------------ command buffer: commit, wait */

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
	c->self = self;
	c->t_kernel_start = mach_absolute_time();
	c->group = dispatch_group_create();
	if (c->group) {
		dispatch_group_enter(c->group);
	}
	c->sgroup = dispatch_group_create();
	if (c->sgroup) {
		dispatch_group_enter(c->sgroup);
	}
	cb_status_set(c, CB_COMMITTED);
	if (!commit_async(self, c)) {
		commit_sync(c);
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
		return;
	}
	/* the fence first (the kernel wakes us at its interrupt), then the completion thread's retirement */
	os_unfair_lock_lock(&g_sched_lock);
	int fence = c->job.full && c->job.has_gpu;
	uint32_t seq = c->job.seq;
	os_unfair_lock_unlock(&g_sched_lock);
	for (uint32_t res = OGPU_WAIT_BUSY, done; fence && res == OGPU_WAIT_BUSY;) {
		if (kwait(seq, 10000, &res, &done) != 0) {
			break;
		}
	}
	if (c->group) {
		(void)dispatch_group_wait(c->group, DISPATCH_TIME_FOREVER);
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
		(void)dispatch_group_wait(c->sgroup, DISPATCH_TIME_FOREVER);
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
static uint32_t g_nearly, g_nlate;

static BOOL
cb_commitAndWait(id self, SEL _cmd)
{
	cb_commit(self, _cmd);
	struct om_cb *c = ST(self, K_CB);
	if (c && c->job.owner == c) {   /* the asynchronous path took it */
		cb_waitScheduled(self, _cmd);
		struct om_resin in[CB_MAXTARGETS];
		os_unfair_lock_lock(&g_sched_lock);
		int early = om_submit_return_early(g_api, c->nsubmit, c->nsubmit2, c->job.failed, in, cb_resin(c, in));
		os_unfair_lock_unlock(&g_sched_lock);
		uint32_t *cnt = early ? &g_nearly : &g_nlate;
		if ((*cnt)++ == 0) {
			om_log(early ? "commitAndWaitUntilSubmitted: returns once queued (SUBMIT2: SwapEnd waits for the surface's submit)"
				     : "commitAndWaitUntilSubmitted: waits for completion (no SUBMIT2, a failure, or a copied IOSurface written)",
			    NULL);
		}
		if (early) {
			return YES;
		}
	}
	cb_wait(self, _cmd);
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
static void cb_nop_id_d(id self, SEL _cmd, id a, double t) { (void)a; (void)t; NOTE(self, _cmd); }
static void cb_nop_id_q(id self, SEL _cmd, id a, uint64_t v) { (void)a; (void)v; NOTE(self, _cmd); }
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
		for (uint32_t i = 0; i < c->ndone; i++) {
			_Block_release(c->done[i]);
		}
		for (uint32_t i = 0; i < c->nsched; i++) {
			_Block_release(c->sched[i]);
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
		free(c->job.seg);
		set_obj(&c->queue, NULL);
		set_obj(&c->label, NULL);
		set_obj(&c->error, NULL);
		free(c->dw);
		free(c);
	}
	super_dealloc(self);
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
	ok &= om_add(c, "presentDrawable:", (void *)cb_nop_id, "v24@0:8@16");
	ok &= om_add(c, "presentDrawable:atTime:", (void *)cb_nop_id_d, "v32@0:8@16d24");
	ok &= om_add(c, "presentDrawable:afterMinimumDuration:", (void *)cb_nop_id_d, "v32@0:8@16d24");
	ok &= om_add(c, "encodeSignalEvent:value:", (void *)cb_nop_id_q, "v32@0:8@16Q24");
	ok &= om_add(c, "encodeWaitForEvent:value:", (void *)cb_nop_id_q, "v32@0:8@16Q24");
	ok &= om_add(c, "dealloc", (void *)cb_dealloc, "v16@0:8");
	om_adopt(c, "MTLCommandBuffer");

	ok &= om_add(dev, "newCommandQueue", (void *)dev_newCommandQueue, "@16@0:8");
	ok &= om_add(dev, "newCommandQueueWithMaxCommandBufferCount:", (void *)dev_newCommandQueueWithMax, "@24@0:8Q16");
	ok &= om_add(dev, "newCommandQueueWithDescriptor:", (void *)dev_newCommandQueueWithDescriptor, "@24@0:8@16");
	return ok;
}
