/*
 * OceanMetal presentDrawable: and its variants on the command buffer
 * (docs/metal-cametallayer.md section 2, docs/metal-apps.md section 5).
 *
 * Metal's own -[_MTLCommandBuffer presentDrawable:] (which ours replaces:
 * our command buffer is not an _MTLCommandBuffer) adds a scheduled handler
 * that sends -present to the drawable (presentAtTime: /
 * presentAfterMinimumDuration: / presentWithOptions: for the variants) unless
 * the command buffer failed, plus a present-scheduled handler on the drawable
 * that limits the presents a queue has in flight. On AGX, presenting at
 * Scheduled is safe because the kernel orders the display's reads after the
 * GPU's writes of the drawable's IOSurface.
 *
 * Here the moment depends on OCEANMETAL_PRESENT:
 *   completion  when the command buffer completed: cmdbuf.c's retirement has
 *               then read the GPU work back into the IOSurface (copied
 *               surfaces) or invalidated it (imported ones), so whatever reads
 *               the IOSurface after -present (CAImageQueue, the render server)
 *               sees the frame. Always safe.
 *   scheduled   when it is Scheduled (every GPU range submitted), as Metal,
 *               if every presented drawable's texture is an import of its
 *               IOSurface that this command buffer's SUBMIT2s list as written
 *               and there are no CPU (blit) steps. The render server's GPU
 *               reads come later on the one in-order ring; its CPU reads
 *               (copied surfaces, surface.c) wait for the kernel's surface
 *               fence (OGPU_SURF_WAIT, API 4). Otherwise: at completion.
 *   event       scheduled, and the drawable gets a per-layer
 *               IOSurfaceSharedEvent (-setSharedEvent:), so CoreAnimation's
 *               own wait (IOSurfaceSignalEvent + notifyListener) holds the
 *               image until the kernel signals the surface's GPU writes done.
 *               Needs kernel IOSurface shared events (not there yet: without
 *               them no event is made and this is "scheduled").
 *   auto        (default) scheduled on a kernel with OGPU_SURF_WAIT, else
 *               completion.
 * The presents of a command buffer run in encode order in one work item:
 * on its completion queue before its completed handlers (completion), or
 * in our scheduled handler (scheduled). A failed command buffer does not
 * present, as in Metal. No in-flight limit.
 * SPDX-License-Identifier: MIT
 */
#include "om_ev.h"
#include "om_tx.h"

static BOOL
responds(id o, const char *sel)
{
	return o && ((BOOL (*)(id, SEL, SEL))objc_msgSend)(o, S("respondsToSelector:"), S(sel));
}

enum { PM_COMPLETION, PM_SCHEDULED, PM_EVENT, PM_AUTO };

static int
present_mode(void)
{
	static int mode = -1;
	if (mode < 0) {
		const char *e = getenv("OCEANMETAL_PRESENT");
		int m = PM_AUTO;
		if (e && om_streq(e, "completion")) {
			m = PM_COMPLETION;
		} else if (e && om_streq(e, "scheduled")) {
			m = PM_SCHEDULED;
		} else if (e && om_streq(e, "event")) {
			m = PM_EVENT;
		}
		mode = m;
	}
	if (mode == PM_AUTO) {
		return g_api >= OGPU_API_SURF_WAIT ? PM_SCHEDULED : PM_COMPLETION;
	}
	return mode;
}

/* ---- present at Scheduled */

/* D's texture is an import of its IOSurface that C's GPU work writes */
static int
drawable_ok(struct om_cb *c, id d)
{
	id tex = responds(d, "texture") ? ((id (*)(id, SEL))objc_msgSend)(d, S("texture")) : NULL;
	struct om_res *r = om_root(ST(tex, K_TEX));
	if (r == NULL || r->surf == NULL || !r->import) {
		return 0;
	}
	for (uint32_t i = 0; i < c->ntargets && i < CB_MAXTARGETS; i++) {
		if (om_root(c->targets[i]) == r && c->target_written[i]) {
			return 1;
		}
	}
	return 0;
}

/* event mode: one IOSurfaceSharedEvent per layer (CoreAnimation signals drawable ids, which only
 * increase within a layer); a small table, the least recently used entry goes when it is full */
#define EV_LAYERS 16
static os_unfair_lock g_lev_lock;
static struct {
	id layer;               /* not retained: only compared */
	id ev;                  /* retained */
	uint32_t lru;
} g_lev[EV_LAYERS];
static uint32_t g_lev_clock;

static id
layer_event(id d)
{
	static uint32_t nfail;
	Class k = objc_getClass("IOSurfaceSharedEvent");
	id layer = responds(d, "layer") ? ((id (*)(id, SEL))objc_msgSend)(d, S("layer")) : NULL;
	if (k == NULL || layer == NULL || !responds(d, "setSharedEvent:") || nfail >= 4) {
		return NULL;
	}
	id ev = NULL;
	os_unfair_lock_lock(&g_lev_lock);
	int slot = 0;
	for (int i = 0; i < EV_LAYERS; i++) {
		if (g_lev[i].layer == layer && g_lev[i].ev) {
			g_lev[i].lru = ++g_lev_clock;
			ev = g_lev[i].ev;
			break;
		}
		if (g_lev[i].lru < g_lev[slot].lru) {
			slot = i;
		}
	}
	os_unfair_lock_unlock(&g_lev_lock);
	if (ev) {
		return ev;
	}
	ev = ((id (*)(Class, SEL))objc_msgSend)(k, S("new"));
	if (ev == NULL) {
		if (nfail++ == 0) {
			om_log("present: no IOSurfaceSharedEvent (kernel IOSurface events missing): presents without one", NULL);
		}
		return NULL;
	}
	os_unfair_lock_lock(&g_lev_lock);
	id old = g_lev[slot].ev;
	g_lev[slot].layer = layer;
	g_lev[slot].ev = ev;
	g_lev[slot].lru = ++g_lev_clock;
	os_unfair_lock_unlock(&g_lev_lock);
	if (old) {
		objc_release(old);
	}
	return ev;
}

/* our scheduled handler: the GPU work of the command buffer is all submitted */
static void
sched_invoke(void *blk, id cb)
{
	(void)blk;
	static uint32_t nfirst, nwhy;
	struct om_cb *c = ST(cb, K_CB);
	int mode = present_mode();
	if (c == NULL || mode == PM_COMPLETION || __atomic_load_n(&c->status, __ATOMIC_ACQUIRE) != CB_SCHEDULED) {
		return;         /* failed, or already completed: om_ev_cb_done decides */
	}
	const char *why = NULL;
	id ds[8];
	int n = 0;
	if (c->nsteps) {
		why = "CPU (blit) steps";
	} else if (c->nsubmit == 0 || c->nsubmit2 != c->nsubmit) {
		why = "not every GPU range went through SUBMIT2 (no surface fence)";
	} else if ((n = om_ev_cb_drawables(c, ds, 8)) < 0) {
		why = "more than 8 drawables";
		n = 0;
	}
	int ok = why == NULL;
	for (int i = 0; i < n; i++) {
		if (ok && !drawable_ok(c, ds[i])) {
			ok = 0;
			why = "a drawable texture that is not an IOSurface import written by the GPU";
		}
		objc_release(ds[i]);
	}
	if (!ok) {
		if (nwhy++ < 4) {
			om_log("presentDrawable: at completion, not at Scheduled (logged 4 times): ", why);
		}
		return;
	}
	struct om_evop *ops = om_ev_cb_take_presents(c);
	if (ops && nfirst++ == 0) {
		om_log(mode == PM_EVENT ? "presentDrawable: presenting at Scheduled with an IOSurfaceSharedEvent per layer"
		       : g_api >= OGPU_API_SURF_WAIT ? "presentDrawable: presenting at Scheduled (GPU readers ordered by the ring, "
						       "CPU readers by OGPU_SURF_WAIT)"
		       : "presentDrawable: presenting at Scheduled (OCEANMETAL_PRESENT=scheduled; no OGPU_SURF_WAIT in this "
			 "kernel: CPU readers of the drawable are not fenced)",
		    NULL);
	}
	for (struct om_evop *op = ops, *nx; op; op = nx) {
		nx = op->next;
		if (mode == PM_EVENT) {
			id ev = layer_event(op->obj);
			if (ev) {
				((void (*)(id, SEL, id))objc_msgSend)(op->obj, S("setSharedEvent:"), ev);
			}
		}
		om_drawable_present(op, 1);
		om_evop_free(op);
	}
}

/* a global block (no captures): Block_copy keeps it as it is, Block_release ignores it */
extern void *_NSConcreteGlobalBlock[32];
static const struct {
	unsigned long reserved, size;
} sched_desc = { 0, sizeof(struct om_block) };
static struct om_block sched_block = {
	_NSConcreteGlobalBlock, 1 << 28 /* BLOCK_IS_GLOBAL */, 0, (void (*)(void *, ...))sched_invoke, (void *)&sched_desc,
};

static void
record(id self, id drawable, int how, double t, id opts)
{
	struct om_cb *c = ST(self, K_CB);
	if (c == NULL) {
		return;
	}
	if (drawable == NULL) {
		om_log("presentDrawable: nil drawable: ignored", NULL);
		return;
	}
	struct om_evop *op = calloc(1, sizeof(*op));
	if (op == NULL) {
		om_log("presentDrawable: out of memory: not presented", NULL);
		return;
	}
	op->kind = EVOP_PRESENT;
	op->obj = objc_retain(drawable);
	op->how = how;
	op->t = t;
	op->opts = opts ? objc_retain(opts) : NULL;
	if (om_ev_cb_add(c, op) && present_mode() != PM_COMPLETION && om_ev_cb_first_hook(c)) {
		((void (*)(id, SEL, void *))objc_msgSend)(self, S("addScheduledHandler:"), &sched_block);
	}
}

static void cb_present(id self, SEL _cmd, id d) { NOTE(self, _cmd); record(self, d, PRESENT_NOW, 0.0, NULL); }
static void cb_presentAtTime(id self, SEL _cmd, id d, double t) { NOTE(self, _cmd); record(self, d, PRESENT_AT_TIME, t, NULL); }
static void cb_presentAfterMin(id self, SEL _cmd, id d, double t) { NOTE(self, _cmd); record(self, d, PRESENT_AFTER_MIN, t, NULL); }
static void cb_presentOptions(id self, SEL _cmd, id d, id o) { NOTE(self, _cmd); record(self, d, PRESENT_OPTIONS, 0.0, o); }

void
om_drawable_present(struct om_evop *op, int ok)
{
	static uint32_t nfail, nfirst;
	id d = op->obj;
	if (!ok) {
		if (nfail++ == 0) {
			om_log("presentDrawable: the command buffer failed: drawable not presented (as in Metal)", NULL);
		}
		return;
	}
	if (nfirst++ == 0) {
		om_log("presentDrawable: presenting at command buffer completion (OCEANMETAL_PRESENT, docs/metal-apps.md)", NULL);
	}
	switch (op->how) {
	case PRESENT_AT_TIME:
		if (responds(d, "presentAtTime:")) {
			((void (*)(id, SEL, double))objc_msgSend)(d, S("presentAtTime:"), op->t);
			return;
		}
		break;
	case PRESENT_AFTER_MIN:
		if (responds(d, "presentAfterMinimumDuration:")) {
			((void (*)(id, SEL, double))objc_msgSend)(d, S("presentAfterMinimumDuration:"), op->t);
			return;
		}
		break;
	case PRESENT_OPTIONS:
		if (responds(d, "presentWithOptions:")) {
			((void (*)(id, SEL, id))objc_msgSend)(d, S("presentWithOptions:"), op->opts);
			return;
		}
		break;
	default:
		break;
	}
	if (responds(d, "present")) {
		((void (*)(id, SEL))objc_msgSend)(d, S("present"));
	} else {
		om_log("presentDrawable: the object does not respond to -present: ignored", NULL);
	}
}

int
om_drawable_init(Class cb)
{
	int ok = 1;
	ok &= om_add(cb, "presentDrawable:", (void *)cb_present, "v24@0:8@16");
	ok &= om_add(cb, "presentDrawable:atTime:", (void *)cb_presentAtTime, "v32@0:8@16d24");
	ok &= om_add(cb, "presentDrawable:afterMinimumDuration:", (void *)cb_presentAfterMin, "v32@0:8@16d24");
	ok &= om_add(cb, "presentDrawable:options:", (void *)cb_presentOptions, "v32@0:8@16@24");
	return ok;
}
