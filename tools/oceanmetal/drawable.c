/*
 * OceanMetal presentDrawable: and its variants on the command buffer
 * (docs/metal-cametallayer.md section 2).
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
 * Here the drawable is presented when the command buffer completed instead:
 * cmdbuf.c's retirement has then read the GPU work back into the IOSurface
 * (copied surfaces) or invalidated it (imported ones), so whatever reads the
 * IOSurface after -present (CAImageQueue, the render server) sees the frame.
 * The presents of a command buffer run in encode order in one work item on
 * its completion queue, dispatched before its completed handlers (so on a
 * serial queue they run first), after its scheduled handlers. A failed
 * command buffer does not present, as in Metal. No in-flight limit.
 * SPDX-License-Identifier: MIT
 */
#include "om_ev.h"

static BOOL
responds(id o, const char *sel)
{
	return o && ((BOOL (*)(id, SEL, SEL))objc_msgSend)(o, S("respondsToSelector:"), S(sel));
}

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
	(void)om_ev_cb_add(c, op);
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
		om_log("presentDrawable: presenting at command buffer completion", NULL);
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
