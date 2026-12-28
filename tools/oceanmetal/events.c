/*
 * OceanMetal events: MTLEvent, MTLSharedEvent (+ handle), and the command
 * buffer's encodeSignalEvent:value: / encodeWaitForEvent:value:, all on the
 * CPU for now (docs/metal-cametallayer.md section 3):
 *   - an event is a 64-bit value with waiters (evcore.c). -setSignaledValue:
 *     and command buffer signals set it; notifyListener:atValue:block: runs
 *     its block on the listener's dispatch queue once value >= atValue (at
 *     once if it already is).
 *   - encodeSignalEvent:value: sets the value when the command buffer
 *     completes (cmdbuf.c cb_finish -> om_ev_cb_done), after its GPU work
 *     was read back and before -waitUntilCompleted returns and the completed
 *     handlers run. Also on failure, so that waiters do not hang.
 *   - encodeWaitForEvent:value: holds the -commit (status Committed,
 *     -waitUntilCompleted blocks) until every wait of the command buffer is
 *     met; then the GPU work is submitted (om_cb_commit_now) from the
 *     driver's serial events queue. Command buffers committed later on the
 *     same queue are held behind it, in order. Waits and signals are not
 *     positioned between encoders: every wait is at the start, every signal
 *     at the end.
 *   - MTLSharedEventHandle: a same-process token (OceanMTLSharedEventHandle)
 *     that -newSharedEventWithHandle: turns back into the event. There is no
 *     mach port: such a handle cannot cross processes, and
 *     -newSharedEventWithMachPort: returns nil.
 * Events are not IOSurfaceSharedEvents, so CoreAnimation's
 * IOSurfaceSignalEvent path for a drawable's sharedEvent (nobody sets one on
 * iOS 16) does not apply. A foreign event (not ours) given to a command
 * buffer: signals send -setSignaledValue:, waits are treated as met.
 * SPDX-License-Identifier: MIT
 */
#include "om_ev.h"
#include "evcore.h"

static os_unfair_lock g_ev_lock;        /* every om_ev, g_recs, g_dcl */
static dispatch_queue_t g_evq;          /* held commits leave here; default listener queue */
static Class g_ev_cls, g_sev_cls, g_hnd_cls;
static long g_ev_off, g_sev_off, g_hnd_off;
static uint32_t g_nrec, g_nheld;        /* fast paths of the hooks (atomic) */

struct om_event {
	struct om_ev ev;
	id label;
};

static struct om_event *
ev_state(id o)
{
	Class k = o ? object_getClass(o) : NULL;
	if (k && k == g_sev_cls) {
		return *(struct om_event **)(void *)((char *)o + g_sev_off);
	}
	if (k && k == g_ev_cls) {
		return *(struct om_event **)(void *)((char *)o + g_ev_off);
	}
	return NULL;
}

static void ev_free(void *p) { free(p); }

static dispatch_queue_t
evq(void)
{
	static os_unfair_lock once;
	os_unfair_lock_lock(&once);
	if (g_evq == NULL) {
		g_evq = dispatch_queue_create("com.ocean.metal.events", NULL);
	}
	os_unfair_lock_unlock(&once);
	return g_evq;
}

static BOOL
responds(id o, const char *sel)
{
	return o && ((BOOL (*)(id, SEL, SEL))objc_msgSend)(o, S("respondsToSelector:"), S(sel));
}

/* set E's value, then run the waiters it reached (without the lock) */
static void
ev_signal(id ev, uint64_t v)
{
	struct om_event *e = ev_state(ev);
	if (e == NULL) {
		if (responds(ev, "setSignaledValue:")) {
			((void (*)(id, SEL, uint64_t))objc_msgSend)(ev, S("setSignaledValue:"), v);
		}
		return;
	}
	os_unfair_lock_lock(&g_ev_lock);
	struct om_evw *run = om_ev_set(&e->ev, v);
	os_unfair_lock_unlock(&g_ev_lock);
	om_ev_run(run, ev_free);
}

/* ------------------------------------------------------------ notifyListener:atValue:block: */

struct notify {
	void *block;            /* copied: void (^)(id<MTLSharedEvent>, uint64_t) */
	dispatch_queue_t q;     /* retained */
	id ev;                  /* not retained while waiting (the event owns the waiter); retained once dispatched */
	uint64_t value;
};

static void
notify_run(void *ctx)
{
	struct notify *n = ctx;
	void *pool = objc_autoreleasePoolPush();
	((void (*)(void *, id, uint64_t))((struct om_block *)n->block)->invoke)(n->block, n->ev, n->value);
	objc_autoreleasePoolPop(pool);
	_Block_release(n->block);
	objc_release(n->ev);
	dispatch_release((id)n->q);
	free(n);
}

/* reached: the event is alive here (its own method or a command buffer holding it is running) */
static void
notify_fire(void *ctx, uint64_t value)
{
	struct notify *n = ctx;
	n->value = value;
	objc_retain(n->ev);
	dispatch_async_f(n->q, n, notify_run);
}

static void
notify_drop(void *ctx)
{
	struct notify *n = ctx;
	_Block_release(n->block);
	dispatch_release((id)n->q);
	free(n);
}

static void
sev_notifyListener(id self, SEL _cmd, id listener, uint64_t value, void *block)
{
	NOTE(self, _cmd);
	struct om_event *e = ev_state(self);
	if (e == NULL || block == NULL) {
		return;
	}
	dispatch_queue_t q = responds(listener, "dispatchQueue") ? (dispatch_queue_t)msg_id(listener, "dispatchQueue") : NULL;
	if (q == NULL) {
		q = evq();
	}
	struct notify *n = calloc(1, sizeof(*n));
	struct om_evw *w = calloc(1, sizeof(*w));
	if (n == NULL || w == NULL || q == NULL) {
		free(n);
		free(w);
		om_log("notifyListener:atValue:block: out of memory: dropped", NULL);
		return;
	}
	n->block = _Block_copy(block);
	dispatch_retain((id)q);
	n->q = q;
	n->ev = self;
	w->target = value;
	w->fn = notify_fire;
	w->drop = notify_drop;
	w->ctx = n;
	os_unfair_lock_lock(&g_ev_lock);
	int now = om_ev_wait(&e->ev, w);
	os_unfair_lock_unlock(&g_ev_lock);
	if (now) {
		notify_fire(n, w->value);
		free(w);
	}
}

/* ------------------------------------------------------------ waitUntilSignaledValue:timeoutMS: */

struct cpuwait {
	dispatch_semaphore_t sem;
	uint32_t refs;          /* the waiter and the waiting thread */
};

static void
cpuwait_unref(struct cpuwait *cw)
{
	if (__atomic_sub_fetch(&cw->refs, 1, __ATOMIC_ACQ_REL) == 0) {
		dispatch_release((id)cw->sem);
		free(cw);
	}
}

static void cpuwait_fire(void *ctx, uint64_t v) { (void)v; struct cpuwait *cw = ctx; (void)dispatch_semaphore_signal(cw->sem); cpuwait_unref(cw); }
static void cpuwait_drop(void *ctx) { cpuwait_unref(ctx); }

static BOOL
sev_waitUntilSignaledValue(id self, SEL _cmd, uint64_t value, uint64_t ms)
{
	NOTE(self, _cmd);
	struct om_event *e = ev_state(self);
	if (e == NULL) {
		return NO;
	}
	struct cpuwait *cw = calloc(1, sizeof(*cw));
	struct om_evw *w = calloc(1, sizeof(*w));
	dispatch_semaphore_t sem = dispatch_semaphore_create(0);
	if (cw == NULL || w == NULL || sem == NULL) {
		free(cw);
		free(w);
		return NO;
	}
	cw->sem = sem;
	cw->refs = 2;
	w->target = value;
	w->fn = cpuwait_fire;
	w->drop = cpuwait_drop;
	w->ctx = cw;
	os_unfair_lock_lock(&g_ev_lock);
	int now = om_ev_wait(&e->ev, w);
	os_unfair_lock_unlock(&g_ev_lock);
	if (now) {
		free(w);
		cw->refs = 1;
		cpuwait_unref(cw);
		return YES;
	}
	long r = dispatch_semaphore_wait(sem, ms == ~0ull ? DISPATCH_TIME_FOREVER
							 : dispatch_time(DISPATCH_TIME_NOW, (int64_t)(ms * 1000000ull)));
	cpuwait_unref(cw);      /* a timed-out waiter stays on the event until reached or dropped */
	return r == 0 ? YES : NO;
}

/* ------------------------------------------------------------ event classes */

static id
new_event(int shared)
{
	struct om_event *e = calloc(1, sizeof(*e));
	if (e == NULL) {
		return NULL;
	}
	Class k = shared ? g_sev_cls : g_ev_cls;
	id o = msg_id(msg_id((id)k, "alloc"), "init");
	if (o == NULL) {
		free(e);
		return NULL;
	}
	*(struct om_event **)(void *)((char *)o + (shared ? g_sev_off : g_ev_off)) = e;
	return o;
}

static uint64_t
sev_signaledValue(id self, SEL _cmd)
{
	NOTE(self, _cmd);
	struct om_event *e = ev_state(self);
	if (e == NULL) {
		return 0;
	}
	os_unfair_lock_lock(&g_ev_lock);
	uint64_t v = e->ev.value;
	os_unfair_lock_unlock(&g_ev_lock);
	return v;
}

static void sev_setSignaledValue(id self, SEL _cmd, uint64_t v) { NOTE(self, _cmd); ev_signal(self, v); }

static id
sev_newSharedEventHandle(id self, SEL _cmd)
{
	NOTE(self, _cmd);
	id h = msg_id(msg_id((id)g_hnd_cls, "alloc"), "init");
	if (h) {
		*(id *)(void *)((char *)h + g_hnd_off) = objc_retain(self);
	}
	return h;
}

static id ev_label(id self, SEL _cmd) { NOTE(self, _cmd); struct om_event *e = ev_state(self); return e ? e->label : NULL; }
static void
ev_setLabel(id self, SEL _cmd, id l)
{
	NOTE(self, _cmd);
	struct om_event *e = ev_state(self);
	if (e) {
		id copy = l ? msg_id(l, "copy") : NULL;  /* +1, owned by the event */
		if (e->label) {
			objc_release(e->label);
		}
		e->label = copy;
	}
}
static id ev_device(id self, SEL _cmd) { NOTE(self, _cmd); return g_device; }

static id
ev_forward(id self, SEL _cmd, SEL sel)
{
	(void)_cmd;
	om_note(ORIG_FWD, self, sel, "not implemented: forwarded to the null sink (returns 0/nil)", NULL);
	return g_sink;
}

static void
ev_dealloc(id self, SEL _cmd)
{
	(void)_cmd;
	struct om_event *e = ev_state(self);
	if (e) {
		os_unfair_lock_lock(&g_ev_lock);
		struct om_evw *left = om_ev_take_all(&e->ev);
		os_unfair_lock_unlock(&g_ev_lock);
		om_ev_drop(left, ev_free);
		set_obj(&e->label, NULL);
		free(e);
	}
	super_dealloc(self);
}

/* the handle */
static id hnd_event(id self) { return *(id *)(void *)((char *)self + g_hnd_off); }
static id hnd_label(id self, SEL _cmd) { NOTE(self, _cmd); id ev = hnd_event(self); return ev ? ev_label(ev, _cmd) : NULL; }
static uint32_t hnd_eventPort(id self, SEL _cmd) { NOTE(self, _cmd); return 0; }
static void
hnd_dealloc(id self, SEL _cmd)
{
	(void)_cmd;
	id ev = hnd_event(self);
	if (ev) {
		objc_release(ev);
	}
	super_dealloc(self);
}

/* device */
static id dev_newEvent(id self, SEL _cmd) { NOTE(self, _cmd); return new_event(0); }
static id dev_newSharedEvent(id self, SEL _cmd) { NOTE(self, _cmd); return new_event(1); }
static id
dev_newSharedEventWithHandle(id self, SEL _cmd, id h)
{
	if (h && object_getClass(h) == g_hnd_cls && hnd_event(h)) {
		NOTE(self, _cmd);
		return objc_retain(hnd_event(h));
	}
	om_note(ORIG_IMPL, self, _cmd, "not an OceanMetal handle (cross-process events are not supported): nil", NULL);
	return NULL;
}
static id
dev_newSharedEventWithMachPort(id self, SEL _cmd, uint32_t port)
{
	(void)port;
	om_note(ORIG_IMPL, self, _cmd, "cross-process events are not supported: nil", NULL);
	return NULL;
}

/* ------------------------------------------------------------ per command buffer records */

struct om_evrec {
	struct om_evrec *next;
	struct om_cb *c;
	struct om_evop *ops, **tail;
	int hooked;             /* drawable.c added its scheduled handler (om_ev_cb_first_hook) */
};
static struct om_evrec *g_recs;         /* ev lock */
static struct om_dcl g_dcl;             /* ev lock */

void
om_evop_free(struct om_evop *op)
{
	if (op) {
		if (op->obj) {
			objc_release(op->obj);
		}
		if (op->opts) {
			objc_release(op->opts);
		}
		free(op);
	}
}

static struct om_evrec *
rec_take(struct om_cb *c)
{
	for (struct om_evrec **p = &g_recs; *p; p = &(*p)->next) {
		if ((*p)->c == c) {
			struct om_evrec *r = *p;
			*p = r->next;
			__atomic_sub_fetch(&g_nrec, 1, __ATOMIC_RELEASE);
			return r;
		}
	}
	return NULL;
}

static void
rec_free(struct om_evrec *r)
{
	for (struct om_evop *op = r->ops, *n; op; op = n) {
		n = op->next;
		om_evop_free(op);
	}
	free(r);
}

int
om_ev_cb_add(struct om_cb *c, struct om_evop *op)
{
	if (__atomic_load_n(&c->status, __ATOMIC_ACQUIRE) >= CB_COMMITTED) {
		om_log("encodeSignalEvent/encodeWaitForEvent/presentDrawable: after commit: ignored", NULL);
		om_evop_free(op);
		return 0;
	}
	op->next = NULL;
	os_unfair_lock_lock(&g_ev_lock);
	struct om_evrec *r = g_recs;
	while (r && r->c != c) {
		r = r->next;
	}
	if (r == NULL && (r = calloc(1, sizeof(*r))) != NULL) {
		r->c = c;
		r->tail = &r->ops;
		r->next = g_recs;
		g_recs = r;
		__atomic_add_fetch(&g_nrec, 1, __ATOMIC_RELEASE);
	}
	if (r) {
		*r->tail = op;
		r->tail = &op->next;
	}
	os_unfair_lock_unlock(&g_ev_lock);
	if (r == NULL) {
		om_evop_free(op);
		return 0;
	}
	return 1;
}

static struct om_evrec *
rec_find(struct om_cb *c)
{
	struct om_evrec *r = g_recs;
	while (r && r->c != c) {
		r = r->next;
	}
	return r;
}

int
om_ev_cb_first_hook(struct om_cb *c)
{
	os_unfair_lock_lock(&g_ev_lock);
	struct om_evrec *r = rec_find(c);
	int first = r && !r->hooked;
	if (r) {
		r->hooked = 1;
	}
	os_unfair_lock_unlock(&g_ev_lock);
	return first;
}

int
om_ev_cb_drawables(struct om_cb *c, id *out, int max)
{
	int n = 0;
	os_unfair_lock_lock(&g_ev_lock);
	struct om_evrec *r = rec_find(c);
	for (struct om_evop *op = r ? r->ops : NULL; op; op = op->next) {
		if (op->kind == EVOP_PRESENT) {
			if (n == max) {
				n = max + 1;    /* too many: the caller leaves them to completion */
				break;
			}
			out[n++] = objc_retain(op->obj);
		}
	}
	os_unfair_lock_unlock(&g_ev_lock);
	if (r == NULL || n > max) {
		for (int i = 0; i < n && i < max; i++) {
			objc_release(out[i]);
		}
		return -1;
	}
	return n;
}

struct om_evop *
om_ev_cb_take_presents(struct om_cb *c)
{
	struct om_evop *pl = NULL, **pt = &pl;
	os_unfair_lock_lock(&g_ev_lock);
	struct om_evrec *r = rec_find(c);
	for (struct om_evop **p = r ? &r->ops : NULL; p && *p;) {
		struct om_evop *op = *p;
		if (op->kind != EVOP_PRESENT) {
			p = &op->next;
			continue;
		}
		*p = op->next;
		op->next = NULL;
		*pt = op;
		pt = &op->next;
	}
	if (r) {
		r->tail = &r->ops;
		while (*r->tail) {
			r->tail = &(*r->tail)->next;
		}
	}
	os_unfair_lock_unlock(&g_ev_lock);
	return pl;
}

static void
cb_record(id self, int kind, id ev, uint64_t value)
{
	struct om_cb *c = ST(self, K_CB);
	if (c == NULL || ev == NULL) {
		return;
	}
	struct om_evop *op = calloc(1, sizeof(*op));
	if (op == NULL) {
		cb_fail(c, "out of memory recording an event");
		return;
	}
	op->kind = kind;
	op->obj = objc_retain(ev);
	op->value = value;
	(void)om_ev_cb_add(c, op);
}

static void cb_encodeSignalEvent(id self, SEL _cmd, id ev, uint64_t v) { NOTE(self, _cmd); cb_record(self, EVOP_SIGNAL, ev, v); }
static void cb_encodeWaitForEvent(id self, SEL _cmd, id ev, uint64_t v) { NOTE(self, _cmd); cb_record(self, EVOP_WAIT, ev, v); }

/* ------------------------------------------------------------ held commits */

struct held {
	struct om_dc dc;        /* first: the core hands these back */
	struct held *fl_next;   /* g_inflight */
	id cb;                  /* retained */
	uint32_t nev;
	id ev[];                /* retained: the events waited for stay alive while held */
};

static void
held_free(struct held *h)
{
	for (uint32_t i = 0; i < h->nev; i++) {
		objc_release(h->ev[i]);
	}
	free(h);
}

/* Released, dispatched to the events queue, not yet committed (ev lock). A commit on a queue with
 * one of these also goes through the events queue, behind it, so that it cannot overtake it. */
static struct held *g_inflight;

static int
inflight_on(const void *queue)
{
	for (struct held *h = g_inflight; h; h = h->fl_next) {
		if (h->dc.queue == queue) {
			return 1;
		}
	}
	return 0;
}

static void
held_run(void *ctx)
{
	struct held *h = ctx;
	void *pool = objc_autoreleasePoolPush();
	om_cb_commit_now(h->cb);
	objc_autoreleasePoolPop(pool);
	os_unfair_lock_lock(&g_ev_lock);
	for (struct held **p = &g_inflight; *p; p = &(*p)->fl_next) {
		if (*p == h) {
			*p = h->fl_next;
			break;
		}
	}
	os_unfair_lock_unlock(&g_ev_lock);
	__atomic_sub_fetch(&g_nheld, 1, __ATOMIC_RELEASE);      /* held or in flight: the hooks' fast path */
	objc_release(h->cb);
	held_free(h);
}

/* (ev lock held) take what may leave now, in flight from here; the caller dispatches it after unlocking */
static struct om_dc *
held_release_locked(void)
{
	struct om_dc *out = om_dcl_release(&g_dcl);
	for (struct om_dc *d = out; d; d = d->next) {
		struct held *h = (struct held *)d;
		h->fl_next = g_inflight;
		g_inflight = h;
	}
	return out;
}

static void
held_dispatch(struct om_dc *list)
{
	while (list) {
		struct om_dc *n = list->next;
		dispatch_async_f(evq(), list, held_run);        /* serial: commit order kept */
		list = n;
	}
}

static void
held_met(void *ctx, uint64_t v)
{
	(void)v;
	os_unfair_lock_lock(&g_ev_lock);
	om_dc_met(ctx);
	struct om_dc *go = held_release_locked();
	os_unfair_lock_unlock(&g_ev_lock);
	held_dispatch(go);
}

int
om_ev_commit_hook(id self, struct om_cb *c)
{
	if (__atomic_load_n(&g_nrec, __ATOMIC_ACQUIRE) == 0 && __atomic_load_n(&g_nheld, __ATOMIC_ACQUIRE) == 0) {
		return 0;
	}
	static uint32_t nforeign, nlog;
	os_unfair_lock_lock(&g_ev_lock);
	struct om_evrec *r = g_recs;
	while (r && r->c != c) {
		r = r->next;
	}
	uint32_t nw = 0;
	for (struct om_evop *op = r ? r->ops : NULL; op; op = op->next) {
		nw += op->kind == EVOP_WAIT;
	}
	int blocked = om_dcl_blocked(&g_dcl, c->queue), fl = inflight_on(c->queue);
	if (nw == 0 && !blocked && !fl) {
		os_unfair_lock_unlock(&g_ev_lock);
		return 0;
	}
	struct held *h = calloc(1, sizeof(*h) + nw * sizeof(id));
	if (h == NULL) {
		os_unfair_lock_unlock(&g_ev_lock);
		om_log("commit: out of memory holding a command buffer for its event waits: not held", NULL);
		return 0;
	}
	h->dc.queue = c->queue;
	h->dc.cb = h;
	/* the waits move from the record to the held commit; signals and presents stay for completion */
	for (struct om_evop **p = r ? &r->ops : NULL; p && *p;) {
		struct om_evop *op = *p;
		if (op->kind != EVOP_WAIT) {
			p = &op->next;
			continue;
		}
		*p = op->next;
		struct om_event *e = ev_state(op->obj);
		struct om_evw *w = e ? calloc(1, sizeof(*w)) : NULL;
		if (e && w) {
			w->target = op->value;
			w->fn = held_met;
			w->ctx = &h->dc;
			h->dc.unmet++;  /* before the waiter can fire: it needs the lock held here */
			if (om_ev_wait(&e->ev, w)) {
				h->dc.unmet--;
				free(w);
			}
		} else if (e == NULL) {
			nforeign++;     /* not ours: cannot be waited for on the CPU */
		}
		h->ev[h->nev++] = op->obj;
		op->obj = NULL;
		om_evop_free(op);
	}
	if (r) {
		r->tail = &r->ops;
		while (*r->tail) {
			r->tail = &(*r->tail)->next;
		}
	}
	if (h->dc.unmet == 0 && !blocked && !fl) {
		os_unfair_lock_unlock(&g_ev_lock);
		held_free(h);
		return 0;
	}
	h->cb = objc_retain(self);
	__atomic_add_fetch(&g_nheld, 1, __ATOMIC_RELEASE);
	if (h->dc.unmet == 0 && !blocked) {
		/* only an earlier one in flight on its queue: straight behind it on the serial events queue */
		h->fl_next = g_inflight;
		g_inflight = h;
		os_unfair_lock_unlock(&g_ev_lock);
		h->dc.next = NULL;
		held_dispatch(&h->dc);
		return 1;
	}
	om_dcl_add(&g_dcl, &h->dc);
	uint32_t first = nlog++ == 0, nf = nforeign;
	os_unfair_lock_unlock(&g_ev_lock);
	if (first) {
		om_log("commit: held until its encodeWaitForEvent: values are reached (CPU-side event wait)", NULL);
	}
	if (nf == 1) {
		om_log("encodeWaitForEvent: an event that is not OceanMetal's: treated as met", NULL);
	}
	return 1;
}

/* ------------------------------------------------------------ completion */

struct presents {
	struct om_evop *ops;
	int ok;
};

static void
presents_run(void *ctx)
{
	struct presents *p = ctx;
	void *pool = objc_autoreleasePoolPush();
	for (struct om_evop *op = p->ops, *n; op; op = n) {
		n = op->next;
		om_drawable_present(op, p->ok);
		om_evop_free(op);
	}
	objc_autoreleasePoolPop(pool);
	free(p);
}

void
om_ev_cb_done(struct om_cb *c, dispatch_queue_t dq)
{
	if (__atomic_load_n(&g_nrec, __ATOMIC_ACQUIRE) == 0) {
		return;
	}
	os_unfair_lock_lock(&g_ev_lock);
	struct om_evrec *r = rec_take(c);
	os_unfair_lock_unlock(&g_ev_lock);
	if (r == NULL) {
		return;
	}
	int ok = __atomic_load_n(&c->status, __ATOMIC_ACQUIRE) == CB_COMPLETED;
	struct om_evop *pl = NULL, **pt = &pl;
	for (struct om_evop *op = r->ops, *n; op; op = n) {
		n = op->next;
		if (op->kind == EVOP_SIGNAL) {
			ev_signal(op->obj, op->value);
			om_evop_free(op);
		} else if (op->kind == EVOP_PRESENT) {
			op->next = NULL;
			*pt = op;
			pt = &op->next;
		} else {
			om_evop_free(op);       /* a wait recorded but never committed through the hook */
		}
	}
	free(r);
	if (pl) {
		struct presents *p = calloc(1, sizeof(*p));
		if (p == NULL) {
			for (struct om_evop *op = pl, *n; op; op = n) {
				n = op->next;
				om_evop_free(op);
			}
			om_log("presentDrawable: out of memory at completion: not presented", NULL);
			return;
		}
		p->ops = pl;
		p->ok = ok;
		/* before the completed handlers (dispatched after this on the same queue) */
		if (dq == NULL) {
			dq = evq();
		}
		if (dq) {
			dispatch_async_f(dq, p, presents_run);
		} else {
			presents_run(p);
		}
	}
}

void
om_ev_cb_dealloc(struct om_cb *c)
{
	if (__atomic_load_n(&g_nrec, __ATOMIC_ACQUIRE) == 0) {
		return;
	}
	os_unfair_lock_lock(&g_ev_lock);
	struct om_evrec *r = rec_take(c);
	os_unfair_lock_unlock(&g_ev_lock);
	if (r) {
		rec_free(r);
	}
}

/* ------------------------------------------------------------ registration */

static Class
new_class(const char *name)
{
	Class c = objc_allocateClassPair(objc_getClass("NSObject"), name, 0);
	if (c == NULL) {
		om_log("objc_allocateClassPair failed for ", name);
		return NULL;
	}
	(void)class_addIvar(c, "_om", sizeof(void *), 3, "^v");
	return c;
}

static int
finish_class(Class c, long *off)
{
	objc_registerClassPair(c);
	Ivar iv = class_getInstanceVariable(c, "_om");
	if (iv == NULL) {
		return 0;
	}
	*off = ivar_getOffset(iv);
	return 1;
}

int
om_events_init(Class dev, Class cb)
{
	int ok = 1;
	om_dcl_init(&g_dcl);
	Class ev = new_class("OceanMTLEvent");
	Class sev = new_class("OceanMTLSharedEvent");
	Class hnd = new_class("OceanMTLSharedEventHandle");
	if (ev == NULL || sev == NULL || hnd == NULL) {
		return 0;
	}
	for (int i = 0; i < 2; i++) {
		Class c = i ? sev : ev;
		ok &= om_add(c, "label", (void *)ev_label, "@16@0:8");
		ok &= om_add(c, "setLabel:", (void *)ev_setLabel, "v24@0:8@16");
		ok &= om_add(c, "device", (void *)ev_device, "@16@0:8");
		ok &= om_add(c, "forwardingTargetForSelector:", (void *)ev_forward, "@24@0:8:16");
		ok &= om_add(c, "formattedDescription:", (void *)om_formattedDescription, "@24@0:8Q16");
		ok &= om_add(c, "dealloc", (void *)ev_dealloc, "v16@0:8");
		om_adopt(c, "MTLEvent");
	}
	ok &= om_add(sev, "signaledValue", (void *)sev_signaledValue, "Q16@0:8");
	ok &= om_add(sev, "setSignaledValue:", (void *)sev_setSignaledValue, "v24@0:8Q16");
	ok &= om_add(sev, "notifyListener:atValue:block:", (void *)sev_notifyListener, "v40@0:8@16Q24@?32");
	ok &= om_add(sev, "newSharedEventHandle", (void *)sev_newSharedEventHandle, "@16@0:8");
	ok &= om_add(sev, "waitUntilSignaledValue:timeoutMS:", (void *)sev_waitUntilSignaledValue, "B32@0:8Q16Q24");
	om_adopt(sev, "MTLSharedEvent");
	ok &= om_add(hnd, "label", (void *)hnd_label, "@16@0:8");
	ok &= om_add(hnd, "eventPort", (void *)hnd_eventPort, "I16@0:8");
	ok &= om_add(hnd, "forwardingTargetForSelector:", (void *)ev_forward, "@24@0:8:16");
	ok &= om_add(hnd, "formattedDescription:", (void *)om_formattedDescription, "@24@0:8Q16");
	ok &= om_add(hnd, "dealloc", (void *)hnd_dealloc, "v16@0:8");
	ok &= finish_class(ev, &g_ev_off) & finish_class(sev, &g_sev_off) & finish_class(hnd, &g_hnd_off);
	g_ev_cls = ev;
	g_sev_cls = sev;
	g_hnd_cls = hnd;

	ok &= om_add(dev, "newEvent", (void *)dev_newEvent, "@16@0:8");
	ok &= om_add(dev, "newSharedEvent", (void *)dev_newSharedEvent, "@16@0:8");
	ok &= om_add(dev, "newSharedEventWithHandle:", (void *)dev_newSharedEventWithHandle, "@24@0:8@16");
	ok &= om_add(dev, "newSharedEventWithMachPort:", (void *)dev_newSharedEventWithMachPort, "@20@0:8I16");
	ok &= om_add(cb, "encodeSignalEvent:value:", (void *)cb_encodeSignalEvent, "v32@0:8@16Q24");
	ok &= om_add(cb, "encodeWaitForEvent:value:", (void *)cb_encodeWaitForEvent, "v32@0:8@16Q24");
	ok &= om_drawable_init(cb);
	return ok;
}
