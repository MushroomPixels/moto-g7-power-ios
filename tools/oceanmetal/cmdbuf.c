/*
 * OceanMetal command queue and command buffer: the contract CoreAnimation's
 * MetalContext relies on (docs/metal-ca-compositing.md sections 1.3, 1.6, 3).
 *
 * Bring-up semantics: -commit runs the whole command buffer on the calling
 * thread and returns after the GPU finished (OGPU_SUBMIT waits), so
 * -commitAndWaitUntilSubmitted (YES) also means "the GPU wrote the IOSurface",
 * which the display path needs until the kernel fences swaps (K3).
 *
 * A command buffer is a list of steps: GPU work (a range of the indirect
 * buffer the render encoder fills) and CPU work (blit.c's copies), run in
 * the order they were encoded. Before each GPU range every live buffer and
 * every resource the command buffer uses that the CPU changed is copied to
 * the GPU (res_flush; IOSurface textures are re-read at every commit), after
 * it the resources the GPU wrote are copied back (res_invalidate).
 *
 * Handlers: the scheduled handlers and then the completed handlers run once
 * each, in the order they were added, in one work item dispatched to the
 * queue's completion queue (-setCompletionQueue:) or to the driver's own
 * serial queue, never on the thread that called -commit (CoreAnimation's
 * render thread holds locks its handlers take). A handler added after
 * completion is dispatched the same way. -waitUntilCompleted waits for the
 * status, not for the handlers (as in Metal).
 *
 * Status: NotEnqueued 0 -> Enqueued 1 (enqueue) -> Committed 2 -> Scheduled 3
 * (GPU work starts) -> Completed 4 or Error 5 (-error is then an NSError in
 * MTLCommandBufferErrorDomain: 1 Internal, 2 Timeout). kernelStartTime /
 * kernelEndTime are commit and the start of GPU work, GPUStartTime /
 * GPUEndTime the GPU work itself, in seconds of the host time base
 * (mach_absolute_time), as CACurrentMediaTime counts.
 *
 * With the kernel's asynchronous submits (API 2: SUBMIT_ASYNC + WAIT) commit
 * can return after queueing and a completion thread can retire command
 * buffers instead (docs/gpu-uapi.md "Metal mapping"); nothing outside this
 * file changes then.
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

/* One work item: every scheduled handler, then every completed handler. */
static void
run_handlers(void *ctx)
{
	id self = ctx;
	struct om_cb *c = ST(self, K_CB);
	void *sched[CB_MAXBLOCKS], *done[CB_MAXBLOCKS];
	uint32_t ns = 0, nd = 0;
	if (c) {
		os_unfair_lock_lock(&c->hlock);
		for (; ns < c->nsched; ns++) {
			sched[ns] = c->sched[ns];
		}
		for (; nd < c->ndone; nd++) {
			done[nd] = c->done[nd];
		}
		c->nsched = c->ndone = 0;
		os_unfair_lock_unlock(&c->hlock);
	}
	void *pool = objc_autoreleasePoolPush();
	for (uint32_t i = 0; i < ns; i++) {
		call_block(sched[i], self);
		_Block_release(sched[i]);
	}
	for (uint32_t i = 0; i < nd; i++) {
		call_block(done[i], self);
		_Block_release(done[i]);
	}
	objc_autoreleasePoolPop(pool);
	objc_release(self);
}

static void
dispatch_handlers(id self, struct om_cb *c)
{
	dispatch_queue_t dq = completion_queue(c);
	objc_retain(self);
	if (dq) {
		dispatch_async_f(dq, self, run_handlers);
	} else {
		run_handlers(self);     /* no libdispatch queue: call them here */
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
	int full = *n >= CB_MAXBLOCKS, fired = c->fired;
	if (!full) {
		(done ? c->done : c->sched)[(*n)++] = _Block_copy(block);
	}
	os_unfair_lock_unlock(&c->hlock);
	if (full) {
		om_log("addCompletedHandler/addScheduledHandler: more than 16: dropped", NULL);
		return;
	}
	if (fired) {            /* already finished: dispatch it now */
		dispatch_handlers(self, c);
	}
}

static void cb_addCompleted(id self, SEL _cmd, void *b) { cb_add_handler(self, _cmd, b, 1); }
static void cb_addScheduled(id self, SEL _cmd, void *b) { cb_add_handler(self, _cmd, b, 0); }

/* ------------------------------------------------------------ command buffer: commit */

static int
make_error(struct om_cb *c, long code, const char *why)
{
	Class ke = objc_getClass("NSError"), kd = objc_getClass("NSDictionary"), ks = objc_getClass("NSString");
	if (ke == NULL || c->error) {
		return 0;
	}
	id info = NULL;
	if (kd && ks) {
		id str = ((id (*)(id, SEL, const char *))objc_msgSend)((id)ks, S("stringWithUTF8String:"), why);
		info = str ? ((id (*)(id, SEL, id, id))objc_msgSend)((id)kd, S("dictionaryWithObject:forKey:"), str,
		    OCEAN_CFSTR("NSLocalizedDescription")) : NULL;
	}
	c->error = ((id (*)(id, SEL, id, long, id))objc_msgSend)(msg_id((id)ke, "alloc"), S("initWithDomain:code:userInfo:"),
	    OCEAN_CFSTR("MTLCommandBufferErrorDomain"), code, info);
	return 1;
}

/* GPU range [from, to) of the IB (gpu lock held). */
static int
run_gpu(struct om_cb *c, uint32_t from, uint32_t to, long *err, uint32_t *nsubmit)
{
	int ok = 1;
	for (uint32_t i = 0; ok && i < c->ntargets; i++) {
		struct om_res *r = om_root(c->targets[i]);
		if (r->dirty) {
			ok = res_flush(r);
		}
	}
	os_unfair_lock_lock(&g_live_lock);
	for (int i = 0; ok && i < OM_MAXLIVE; i++) {
		struct om_res *r = g_live[i];
		if (r && r->h) {
			ok = res_flush(r);
		}
	}
	os_unfair_lock_unlock(&g_live_lock);
	if (!ok) {
		return 0;
	}
	ok = gpu_xfer(OGPU_WRITE, g_ring.handle, RING_IB, c->dw + from, (uint64_t)(to - from) * 4u);
	if (!ok) {
		return 0;
	}
	struct ogpu_submit sb = { g_ring.handle, to - from, RING_IB, SUBMIT_TIMEOUT_MS, 0, 0, 0 };
	*err = ioctl(g_fd, OGPU_SUBMIT, &sb);
	(*nsubmit)++;
	c->seq = sb.seq;
	c->rbbm = sb.rbbm_status;
	ok = *err == 0;
	/* what the GPU wrote, back to the CPU copies (also after a failed submit: shows what the GPU did) */
	for (uint32_t i = 0; i < c->ntargets; i++) {
		if (c->target_written[i] && !res_invalidate(c->targets[i])) {
			ok = 0;
		}
	}
	return ok;
}

static uint32_t g_commits;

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
	c->t_kernel_start = mach_absolute_time();
	c->group = dispatch_group_create();
	if (c->group) {
		dispatch_group_enter(c->group);
	}
	cb_status_set(c, CB_COMMITTED);
	int ok = !c->bad, gpu = c->s.n != 0;
	long err = 0;
	uint32_t nsubmit = 0;
	const char *why = c->bad ? "the command buffer used something the driver does not support (see the log)" : NULL;
	if (ok && gpu && !om_gpu_open(0)) {
		ok = 0;
		why = "no GPU (/dev/oceangpu not open)";
	}
	os_unfair_lock_lock(&g_gpu_lock);
	c->t_kernel_end = c->t_gpu_start = mach_absolute_time();
	cb_status_set(c, CB_SCHEDULED);
	if (ok) {
		/* IOSurfaces may have been drawn by anyone since the last commit */
		for (uint32_t i = 0; i < c->ntargets; i++) {
			struct om_res *r = om_root(c->targets[i]);
			if (r->surf) {
				r->dirty = 1;
			}
		}
		for (uint32_t i = 0; ok && i < c->nfs; i++) {
			ok = gpu_xfer(OGPU_WRITE, g_ring.handle, i * 0x1000u, c->fs[i], sizeof(c->fs[i]));
		}
		uint32_t pos = 0;
		for (struct om_step *st = c->steps; ok && st; st = st->next) {
			if (st->dw_end > pos) {
				ok = run_gpu(c, pos, st->dw_end, &err, &nsubmit);
				pos = st->dw_end;
			}
			if (ok && st->run) {
				st->run(st);
			}
		}
		if (ok && c->s.n > pos) {
			ok = run_gpu(c, pos, c->s.n, &err, &nsubmit);
		}
		if (!ok && why == NULL) {
			why = err ? "GPU submit failed or timed out (see the kernel log)" : "copying data to or from the GPU failed";
		}
	}
	os_unfair_lock_unlock(&g_gpu_lock);
	c->t_gpu_end = mach_absolute_time();
	for (uint32_t i = 0; i < c->ntargets; i++) {
		if (c->target_counted[i]) {
			IOSurfaceDecrementUseCount(om_root(c->targets[i])->surf);
			c->target_counted[i] = 0;
		}
	}
	if (!ok) {
		(void)make_error(c, err == 60 /* ETIMEDOUT */ ? 2 : 1, why);
	}
	cb_status_set(c, ok ? CB_COMPLETED : CB_ERROR);
	if (g_commits++ < 16 || !ok) {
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
		if (nsubmit) {
			put_s(&l, nsubmit > 1 ? ", SUBMITs " : ", SUBMIT ");
			put_s(&l, err ? "failed" : "ok");
			put_s(&l, " seq ");
			put_u(&l, c->seq);
			put_s(&l, " rbbm ");
			put_x(&l, c->rbbm);
		}
		put_s(&l, ok ? ": Completed" : ": Error: ");
		if (!ok) {
			put_s(&l, why);
		}
		line_emit(&l);
	}
	if (c->group) {
		dispatch_group_leave(c->group);
	}
	os_unfair_lock_lock(&c->hlock);
	c->fired = 1;
	int any = c->nsched || c->ndone;
	os_unfair_lock_unlock(&c->hlock);
	if (any) {
		dispatch_handlers(self, c);
	}
}

static BOOL cb_commitAndWait(id self, SEL _cmd) { cb_commit(self, _cmd); return YES; }

static void
cb_enqueue(id self, SEL _cmd)
{
	NOTE(self, _cmd);
	struct om_cb *c = ST(self, K_CB);
	if (c && cb_status_get(c) == CB_NOT_ENQUEUED) {
		cb_status_set(c, CB_ENQUEUED);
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
	if (cb_status_get(c) < CB_COMPLETED && c->group) {      /* commit is running on another thread */
		(void)dispatch_group_wait(c->group, DISPATCH_TIME_FOREVER);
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
		for (struct om_step *st = c->steps, *n; st; st = n) {
			n = st->next;
			step_drop(st);
		}
		if (c->group) {
			dispatch_release(c->group);
		}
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
	ok &= om_add(c, "waitUntilScheduled", (void *)cb_wait, "v16@0:8");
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
