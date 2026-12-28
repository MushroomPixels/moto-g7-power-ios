/*
 * mtl-probe drawable test: MTLSharedEvent / MTLEvent and presentDrawable: on
 * OceanMetal (docs/metal-cametallayer.md section 5), no window server needed.
 *
 * Events (no GPU work: empty command buffers, also without /dev/oceangpu):
 *  1. "shared event": newSharedEvent conforms to MTLSharedEvent, signaledValue
 *     starts at 0, setSignaledValue: / label round-trip.
 *  2. "notifyListener": a block for value 7 (MTLSharedEventListener with a
 *     serial queue) has not run 50 ms later, runs once with 7 after
 *     setSignaledValue:7; a block for an already passed value runs at once.
 *  3. "encodeSignalEvent": the value is set when waitUntilCompleted returns,
 *     and the completed handler already sees it.
 *  4. "encodeWaitForEvent": a command buffer waiting for 20 stays Committed
 *     for 200 ms, and so does one committed after it on the same queue; one on
 *     another queue completes meanwhile; after setSignaledValue:20 both
 *     complete, in commit order.
 *  5. "MTLEvent": newEvent conforms to MTLEvent; a command buffer on queue B
 *     waiting for 1 (committed first) completes after the one on queue A that
 *     signals 1.
 *  6. "event handle": newSharedEventHandle -> newSharedEventWithHandle: gives
 *     the same event back.
 * presentDrawable: (needs the GPU: each frame clears a 64x64 target):
 *  7. "fake drawable": an object of our own class conforming to MTLDrawable,
 *     4 frames with presentDrawable:, presentDrawable:atTime:,
 *     presentDrawable:afterMinimumDuration: and presentDrawable:options:. Each
 *     present must arrive once, as the right variant with its argument, after
 *     the scheduled handler and before the completed handler, with the command
 *     buffer Completed and the frame's clear colour already in the texture.
 *  8. "CAMetalLayer" (QuartzCore dlopen'ed, the layer in no CAContext): 3
 *     frames of nextDrawable (BGRA8Unorm, 64x64), the drawable's texture must
 *     be IOSurface-backed and of the drawable size, cleared by the GPU (read
 *     back through the IOSurface), then presentDrawable:. Whether the
 *     drawable's present-scheduled / presented handlers run without a render
 *     server, and whether a 4th nextDrawable gets a drawable, is reported
 *     ("info"), not required.
 * Each step prints PASS / FAIL, then "mtl-probe: drawable PASS" or "FAIL".
 * SPDX-License-Identifier: MIT
 */
#include "runtime.h"

int mtl_probe_drawable(id dev, int gpu, void (*say)(const char *));

static void (*g_say)(const char *);
static void say(const char *s) { g_say(s); }

static void
sayu(const char *label, uint64_t v)
{
	char b[24];
	int i = 23;
	b[i] = 0;
	do {
		b[--i] = (char)('0' + v % 10);
		v /= 10;
	} while (v);
	say(label);
	say(&b[i]);
}

static void
sayx(const char *label, uint64_t v)
{
	char b[20];
	int i = 0, started = 0;
	b[i++] = '0';
	b[i++] = 'x';
	for (int sh = 60; sh >= 0; sh -= 4) {
		unsigned d = (unsigned)(v >> sh) & 0xfu;
		if (d || started || sh == 0) {
			b[i++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
			started = 1;
		}
	}
	b[i] = 0;
	say(label);
	say(b);
}

static int
result(const char *name, int pass)
{
	say("mtl-probe: drawable: ");
	say(name);
	say(pass ? ": PASS\n" : ": FAIL\n");
	return pass;
}

static SEL S(const char *n) { return sel_registerName(n); }
static id msg_id(id o, const char *s) { return ((id (*)(id, SEL))objc_msgSend)(o, S(s)); }
static uint64_t msg_u64(id o, const char *s) { return ((uint64_t (*)(id, SEL))objc_msgSend)(o, S(s)); }
static void msg_v(id o, const char *s) { ((void (*)(id, SEL))objc_msgSend)(o, S(s)); }
static void msg_v_id(id o, const char *s, id a) { ((void (*)(id, SEL, id))objc_msgSend)(o, S(s), a); }
static void msg_v_u64(id o, const char *s, uint64_t a) { ((void (*)(id, SEL, uint64_t))objc_msgSend)(o, S(s), a); }
static void msg_v_id_u64(id o, const char *s, id a, uint64_t v) { ((void (*)(id, SEL, id, uint64_t))objc_msgSend)(o, S(s), a, v); }
static id msg_id_id(id o, const char *s, id a) { return ((id (*)(id, SEL, id))objc_msgSend)(o, S(s), a); }
static id msg_id_u64(id o, const char *s, uint64_t a) { return ((id (*)(id, SEL, uint64_t))objc_msgSend)(o, S(s), a); }
static BOOL msg_b_sel(id o, const char *s, SEL a) { return ((BOOL (*)(id, SEL, SEL))objc_msgSend)(o, S(s), a); }
static BOOL msg_b_proto(id o, const char *s, Protocol *a) { return ((BOOL (*)(id, SEL, Protocol *))objc_msgSend)(o, S(s), a); }
static BOOL responds(id o, const char *sel) { return o && msg_b_sel(o, "respondsToSelector:", S(sel)); }
static BOOL conforms(id o, const char *proto)
{
	Protocol *p = objc_getProtocol(proto);
	return o && p && msg_b_proto(o, "conformsToProtocol:", p);
}

#define CB_COMMITTED 2
#define CB_COMPLETED 4
#define PF_BGRA8 80
#define USAGE_RT_READ 5         /* ShaderRead | RenderTarget */
#define LOAD_CLEAR 2
#define STORE_STORE 1
#define W 64
#define H 64

struct clear_color {
	double r, g, b, a;
};
struct region {
	uint64_t x, y, z, w, h, d;
};
struct cgsize {
	double w, h;
};

static uint32_t g_seq;
static uint32_t next_seq(void) { return __atomic_add_fetch(&g_seq, 1, __ATOMIC_ACQ_REL); }

/* poll STATUS of CB up to MS milliseconds */
static uint64_t
wait_status(id cb, uint64_t want, uint32_t ms)
{
	uint64_t st = msg_u64(cb, "status");
	for (uint32_t i = 0; i < ms && st < want; i++) {
		(void)usleep(1000);
		st = msg_u64(cb, "status");
	}
	return st;
}

static void
wait_flag(volatile uint32_t *v, uint32_t want, uint32_t ms)
{
	for (uint32_t i = 0; i < ms && __atomic_load_n(v, __ATOMIC_ACQUIRE) < want; i++) {
		(void)usleep(1000);
	}
}

/* ------------------------------------------------------------ events */

static int
t_shared(id dev, id *out)
{
	id ev = msg_id(dev, "newSharedEvent");
	*out = ev;
	if (ev == NULL) {
		return result("shared event (newSharedEvent nil)", 0);
	}
	int ok = conforms(ev, "MTLSharedEvent") && conforms(ev, "MTLEvent");
	ok &= msg_u64(ev, "signaledValue") == 0;
	msg_v_u64(ev, "setSignaledValue:", 5);
	ok &= msg_u64(ev, "signaledValue") == 5;
	id lbl = (id)__builtin___CFStringMakeConstantString("probe.event");
	msg_v_id(ev, "setLabel:", lbl);
	ok &= ((BOOL (*)(id, SEL, id))objc_msgSend)(msg_id(ev, "label"), S("isEqualToString:"), lbl);
	ok &= msg_id(ev, "device") == dev;
	return result("shared event (protocols, signaledValue, label, device)", ok);
}

static volatile uint32_t g_n7, g_n3;
static volatile uint64_t g_v7, g_v3;

static int
t_notify(id ev)
{
	Class lc = objc_getClass("MTLSharedEventListener");
	id l = NULL;
	if (lc) {
		dispatch_queue_t q = dispatch_queue_create("com.ocean.probe.listener", NULL);
		l = ((id (*)(id, SEL, dispatch_queue_t))objc_msgSend)(msg_id((id)lc, "alloc"), S("initWithDispatchQueue:"), q);
	}
	if (l == NULL) {
		return result("notifyListener (no MTLSharedEventListener)", 0);
	}
	((void (*)(id, SEL, id, uint64_t, void (^)(id, uint64_t)))objc_msgSend)(ev, S("notifyListener:atValue:block:"), l, 7,
	    ^(id e, uint64_t v) {
		    (void)e;
		    g_v7 = v;
		    __atomic_add_fetch(&g_n7, 1, __ATOMIC_ACQ_REL);
	    });
	(void)usleep(50000);
	int early = __atomic_load_n(&g_n7, __ATOMIC_ACQUIRE) != 0;
	msg_v_u64(ev, "setSignaledValue:", 7);
	wait_flag(&g_n7, 1, 2000);
	((void (*)(id, SEL, id, uint64_t, void (^)(id, uint64_t)))objc_msgSend)(ev, S("notifyListener:atValue:block:"), l, 3,
	    ^(id e, uint64_t v) {
		    (void)e;
		    g_v3 = v;
		    __atomic_add_fetch(&g_n3, 1, __ATOMIC_ACQ_REL);
	    });
	wait_flag(&g_n3, 1, 2000);
	(void)usleep(20000);
	int ok = !early && g_n7 == 1 && g_v7 == 7 && g_n3 == 1 && g_v3 == 7;
	if (!ok) {
		sayu("mtl-probe: drawable: notify early=", (uint64_t)early);
		sayu(" n7=", g_n7);
		sayu(" v7=", g_v7);
		sayu(" n3=", g_n3);
		sayu(" v3=", g_v3);
		say("\n");
	}
	return result("notifyListener (not early, once, value; passed value at once)", ok);
}

static volatile uint64_t g_seen_in_handler;
static volatile uint32_t g_ndone;
static id g_sig_ev;             /* blocks capture nothing (no _NSConcreteStackBlock in the stubs) */

static int
t_signal(id q, id ev)
{
	g_sig_ev = ev;
	id cb = msg_id(q, "commandBuffer");
	((void (*)(id, SEL, void (^)(id)))objc_msgSend)(cb, S("addCompletedHandler:"), ^(id c) {
		(void)c;
		g_seen_in_handler = msg_u64(g_sig_ev, "signaledValue");
		__atomic_add_fetch(&g_ndone, 1, __ATOMIC_ACQ_REL);
	});
	msg_v_id_u64(cb, "encodeSignalEvent:value:", ev, 10);
	msg_v(cb, "commit");
	msg_v(cb, "waitUntilCompleted");
	uint64_t after = msg_u64(ev, "signaledValue");
	wait_flag(&g_ndone, 1, 2000);
	int ok = after == 10 && g_seen_in_handler == 10 && msg_u64(cb, "status") == CB_COMPLETED;
	return result("encodeSignalEvent (set by completion, seen by the completed handler)", ok);
}

static volatile uint32_t g_seq_w, g_seq_n;

static int
t_wait(id dev, id q, id ev)
{
	id q2 = msg_id(dev, "newCommandQueue");
	id cw = msg_id(q, "commandBuffer");
	id cn = msg_id(q, "commandBuffer");
	((void (*)(id, SEL, void (^)(id)))objc_msgSend)(cw, S("addCompletedHandler:"), ^(id c) {
		(void)c;
		g_seq_w = next_seq();
	});
	((void (*)(id, SEL, void (^)(id)))objc_msgSend)(cn, S("addCompletedHandler:"), ^(id c) {
		(void)c;
		g_seq_n = next_seq();
	});
	msg_v_id_u64(cw, "encodeWaitForEvent:value:", ev, 20);
	msg_v(cw, "commit");
	msg_v(cn, "commit");
	id cx = msg_id(q2, "commandBuffer");
	msg_v(cx, "commit");
	uint64_t sx = wait_status(cx, CB_COMPLETED, 2000);
	(void)usleep(200000);
	uint64_t sw = msg_u64(cw, "status"), sn = msg_u64(cn, "status");
	msg_v_u64(ev, "setSignaledValue:", 20);
	uint64_t sw2 = wait_status(cw, CB_COMPLETED, 3000), sn2 = wait_status(cn, CB_COMPLETED, 3000);
	wait_flag(&g_seq_n, 1, 2000);
	wait_flag(&g_seq_w, 1, 2000);
	int ok = sw == CB_COMMITTED && sn == CB_COMMITTED && sx == CB_COMPLETED && sw2 == CB_COMPLETED &&
		 sn2 == CB_COMPLETED && g_seq_w && g_seq_n && g_seq_w < g_seq_n;
	if (!ok) {
		sayu("mtl-probe: drawable: wait held=", sw);
		sayu(" behind=", sn);
		sayu(" other queue=", sx);
		sayu(" after=", sw2);
		sayu("/", sn2);
		sayu(" order=", g_seq_w);
		sayu("<", g_seq_n);
		say("\n");
	}
	objc_release(q2);
	return result("encodeWaitForEvent (held, same queue held behind, other queue not, order)", ok);
}

static volatile uint32_t g_seq_a, g_seq_b;

static int
t_event(id dev, id q)
{
	id e = msg_id(dev, "newEvent");
	if (e == NULL) {
		return result("MTLEvent (newEvent nil)", 0);
	}
	int proto = conforms(e, "MTLEvent");
	id q2 = msg_id(dev, "newCommandQueue");
	id cb_b = msg_id(q2, "commandBuffer");
	id cb_a = msg_id(q, "commandBuffer");
	((void (*)(id, SEL, void (^)(id)))objc_msgSend)(cb_b, S("addCompletedHandler:"), ^(id c) {
		(void)c;
		g_seq_b = next_seq();
	});
	((void (*)(id, SEL, void (^)(id)))objc_msgSend)(cb_a, S("addCompletedHandler:"), ^(id c) {
		(void)c;
		g_seq_a = next_seq();
	});
	msg_v_id_u64(cb_b, "encodeWaitForEvent:value:", e, 1);
	msg_v(cb_b, "commit");
	(void)usleep(50000);
	uint64_t held = msg_u64(cb_b, "status");
	msg_v_id_u64(cb_a, "encodeSignalEvent:value:", e, 1);
	msg_v(cb_a, "commit");
	uint64_t sa = wait_status(cb_a, CB_COMPLETED, 3000), sb = wait_status(cb_b, CB_COMPLETED, 3000);
	wait_flag(&g_seq_b, 1, 2000);
	int ok = proto && held == CB_COMMITTED && sa == CB_COMPLETED && sb == CB_COMPLETED && g_seq_a && g_seq_a < g_seq_b;
	objc_release(q2);
	objc_release(e);
	return result("MTLEvent (wait on queue B released by a signal on queue A)", ok);
}

static int
t_handle(id dev, id ev)
{
	id h = msg_id(ev, "newSharedEventHandle");
	id ev2 = h ? msg_id_id(dev, "newSharedEventWithHandle:", h) : NULL;
	int ok = h && ev2 == ev && msg_u64(ev2, "signaledValue") == msg_u64(ev, "signaledValue");
	if (ev2) {
		objc_release(ev2);
	}
	if (h) {
		objc_release(h);
	}
	return result("event handle (newSharedEventHandle -> newSharedEventWithHandle:)", ok);
}

/* ------------------------------------------------------------ presentDrawable: */

static uint32_t g_pix[W * H];

static id
new_target(id dev)
{
	id td = ((id (*)(id, SEL, uint64_t, uint64_t, uint64_t, BOOL))objc_msgSend)((id)objc_getClass("MTLTextureDescriptor"),
	    S("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"), PF_BGRA8, W, H, NO);
	msg_v_u64(td, "setUsage:", USAGE_RT_READ);
	return msg_id_id(dev, "newTextureWithDescriptor:", td);
}

static uint32_t
tex_pixel0(id tex)
{
	g_pix[0] = 0xdeadbeef;
	struct region rg = { 0, 0, 0, 1, 1, 1 };
	((void (*)(id, SEL, void *, uint64_t, struct region, uint64_t))objc_msgSend)(tex,
	    S("getBytes:bytesPerRow:fromRegion:mipmapLevel:"), g_pix, W * 4, rg, 0);
	return g_pix[0];
}

static int
near(uint32_t got, uint32_t want)
{
	for (int sh = 0; sh < 32; sh += 8) {
		int a = (int)(got >> sh & 0xff), b = (int)(want >> sh & 0xff);
		if (a - b > 1 || b - a > 1) {
			return 0;
		}
	}
	return 1;
}

/* frame I's clear colour and its BGRA8 value */
static struct clear_color
frame_cc(int i, uint32_t *bgra)
{
	static const uint32_t r8[4] = { 0x33, 0xcc, 0x00, 0xff }, g8[4] = { 0x66, 0x00, 0xff, 0x80 },
			      b8[4] = { 0xcc, 0x33, 0x00, 0x00 };
	int k = i & 3;
	*bgra = 0xff000000u | r8[k] << 16 | g8[k] << 8 | b8[k];
	struct clear_color cc = { r8[k] / 255.0, g8[k] / 255.0, b8[k] / 255.0, 1.0 };
	return cc;
}

static id
clear_encoder(id cb, id tex, struct clear_color cc)
{
	id rpd = msg_id((id)objc_getClass("MTLRenderPassDescriptor"), "renderPassDescriptor");
	id ca = msg_id_u64(msg_id(rpd, "colorAttachments"), "objectAtIndexedSubscript:", 0);
	msg_v_id(ca, "setTexture:", tex);
	msg_v_u64(ca, "setLoadAction:", LOAD_CLEAR);
	msg_v_u64(ca, "setStoreAction:", STORE_STORE);
	((void (*)(id, SEL, struct clear_color))objc_msgSend)(ca, S("setClearColor:"), cc);
	id enc = msg_id_id(cb, "renderCommandEncoderWithDescriptor:", rpd);
	msg_v(enc, "endEncoding");
	return enc;
}

/* the fake drawable */
static id g_fake_tex, g_fake_cb;
static volatile uint32_t g_fp_n, g_fp_seq, g_fp_how;
static volatile uint64_t g_fp_status;
static volatile uint32_t g_fp_pixel;
static volatile double g_fp_t;
static volatile id g_fp_opts;

static void
fake_note(uint32_t how, double t, id opts)
{
	g_fp_how = how;
	g_fp_t = t;
	g_fp_opts = opts;
	g_fp_status = msg_u64(g_fake_cb, "status");
	g_fp_pixel = tex_pixel0(g_fake_tex);
	g_fp_seq = next_seq();
	__atomic_add_fetch(&g_fp_n, 1, __ATOMIC_ACQ_REL);
}

static void fake_present(id self, SEL _cmd) { (void)self; (void)_cmd; fake_note(0, 0.0, NULL); }
static void fake_presentAtTime(id self, SEL _cmd, double t) { (void)self; (void)_cmd; fake_note(1, t, NULL); }
static void fake_presentAfter(id self, SEL _cmd, double t) { (void)self; (void)_cmd; fake_note(2, t, NULL); }
static void fake_presentOptions(id self, SEL _cmd, id o) { (void)self; (void)_cmd; fake_note(3, 0.0, o); }
static uint64_t fake_drawableID(id self, SEL _cmd) { (void)self; (void)_cmd; return 1; }
static id fake_texture(id self, SEL _cmd) { (void)self; (void)_cmd; return g_fake_tex; }

static Class
fake_class(void)
{
	static Class c;
	if (c) {
		return c;
	}
	c = objc_allocateClassPair(objc_getClass("NSObject"), "OceanProbeDrawable", 0);
	if (c == NULL) {
		return NULL;
	}
	(void)class_addMethod(c, S("present"), (IMP)fake_present, "v16@0:8");
	(void)class_addMethod(c, S("presentAtTime:"), (IMP)fake_presentAtTime, "v24@0:8d16");
	(void)class_addMethod(c, S("presentAfterMinimumDuration:"), (IMP)fake_presentAfter, "v24@0:8d16");
	(void)class_addMethod(c, S("presentWithOptions:"), (IMP)fake_presentOptions, "v24@0:8@16");
	(void)class_addMethod(c, S("drawableID"), (IMP)fake_drawableID, "Q16@0:8");
	(void)class_addMethod(c, S("texture"), (IMP)fake_texture, "@16@0:8");
	Protocol *p = objc_getProtocol("MTLDrawable");
	if (p) {
		(void)class_addProtocol(c, p);
	}
	objc_registerClassPair(c);
	return c;
}

static volatile uint32_t g_f_sched, g_f_done;

static int
t_fake(id dev, id q)
{
	Class fc = fake_class();
	g_fake_tex = new_target(dev);
	if (fc == NULL || g_fake_tex == NULL) {
		return result("fake drawable (no class or texture)", 0);
	}
	id d = msg_id(msg_id((id)fc, "alloc"), "init");
	id opts = msg_id((id)objc_getClass("NSDictionary"), "dictionary");
	static const char *const names[4] = { "presentDrawable:", "presentDrawable:atTime:",
					      "presentDrawable:afterMinimumDuration:", "presentDrawable:options:" };
	static const double targ[4] = { 0.0, 1234.5, 0.016, 0.0 };
	int all = 1;
	for (int i = 0; i < 4; i++) {
		uint32_t want;
		struct clear_color cc = frame_cc(i, &want);
		g_fp_n = 0;
		g_f_sched = g_f_done = 0;
		id cb = msg_id(q, "commandBuffer");
		g_fake_cb = cb;
		((void (*)(id, SEL, void (^)(id)))objc_msgSend)(cb, S("addScheduledHandler:"), ^(id c) {
			(void)c;
			g_f_sched = next_seq();
		});
		((void (*)(id, SEL, void (^)(id)))objc_msgSend)(cb, S("addCompletedHandler:"), ^(id c) {
			(void)c;
			g_f_done = next_seq();
		});
		(void)clear_encoder(cb, g_fake_tex, cc);
		switch (i) {
		case 0:
			msg_v_id(cb, "presentDrawable:", d);
			break;
		case 1:
		case 2:
			((void (*)(id, SEL, id, double))objc_msgSend)(cb, S(names[i]), d, targ[i]);
			break;
		default:
			((void (*)(id, SEL, id, id))objc_msgSend)(cb, S("presentDrawable:options:"), d, opts);
			break;
		}
		msg_v(cb, "commit");
		msg_v(cb, "waitUntilCompleted");
		wait_flag(&g_f_done, 1, 2000);
		(void)usleep(20000);    /* a second present would show up here */
		int ok = msg_u64(cb, "status") == CB_COMPLETED && g_fp_n == 1 && g_fp_how == (uint32_t)i &&
			 g_fp_t == targ[i] && (i != 3 || g_fp_opts == opts) && g_fp_status == CB_COMPLETED &&
			 near(g_fp_pixel, want) && g_f_sched && g_f_sched < g_fp_seq && g_fp_seq < g_f_done;
		if (!ok) {
			say("mtl-probe: drawable: ");
			say(names[i]);
			sayu(" presents=", g_fp_n);
			sayu(" how=", g_fp_how);
			sayu(" status at present=", g_fp_status);
			sayx(" pixel=", g_fp_pixel);
			sayx(" want=", want);
			sayu(" order sched/present/done=", g_f_sched);
			sayu("/", g_fp_seq);
			sayu("/", g_f_done);
			say("\n");
		}
		say("mtl-probe: drawable: fake drawable ");
		say(names[i]);
		say(ok ? ": PASS\n" : ": FAIL\n");
		all &= ok;
	}
	objc_release(d);
	objc_release(g_fake_tex);
	g_fake_tex = NULL;
	return result("fake drawable (4 present variants after completion, in handler order)", all);
}

/* CAMetalLayer, in process */
static volatile uint32_t g_l_psched, g_l_presented, g_l_done[3], g_l_ps_seq[3];
static volatile int g_l_frame;  /* the frame the handlers belong to (they are not expected to overlap) */

static int
t_layer(id dev, id q)
{
	if (dlopen("/System/Library/Frameworks/QuartzCore.framework/QuartzCore", RTLD_NOW) == NULL) {
		return result("CAMetalLayer (QuartzCore did not load)", 0);
	}
	Class lc = objc_getClass("CAMetalLayer");
	if (lc == NULL) {
		return result("CAMetalLayer (no class)", 0);
	}
	say("mtl-probe: drawable: CAMetalLayer: init\n");
	id layer = msg_id(msg_id((id)lc, "alloc"), "init");
	msg_v_id(layer, "setDevice:", dev);
	msg_v_u64(layer, "setPixelFormat:", PF_BGRA8);
	((void (*)(id, SEL, BOOL))objc_msgSend)(layer, S("setFramebufferOnly:"), NO);
	struct cgsize sz = { W, H };
	((void (*)(id, SEL, struct cgsize))objc_msgSend)(layer, S("setDrawableSize:"), sz);
	int all = 1, frames = 0;
	for (int i = 0; i < 3; i++) {
		say("mtl-probe: drawable: CAMetalLayer: nextDrawable\n");
		void *pool = objc_autoreleasePoolPush();
		id d = msg_id(layer, "nextDrawable");
		if (d == NULL) {
			objc_autoreleasePoolPop(pool);
			sayu("mtl-probe: drawable: CAMetalLayer: nextDrawable nil at frame ", (uint64_t)i);
			say("\n");
			all = 0;
			break;
		}
		g_l_frame = i;
		id tex = msg_id(d, "texture");
		IOSurfaceRef surf = tex && responds(tex, "iosurface") ? (IOSurfaceRef)msg_id(tex, "iosurface") : NULL;
		int shape = tex && msg_u64(tex, "width") == W && msg_u64(tex, "height") == H &&
			    msg_u64(tex, "pixelFormat") == PF_BGRA8 && surf != NULL;
		if (responds(d, "addPresentScheduledHandler:")) {
			((void (*)(id, SEL, void (^)(id)))objc_msgSend)(d, S("addPresentScheduledHandler:"), ^(id x) {
				(void)x;
				g_l_ps_seq[g_l_frame] = next_seq();
				__atomic_add_fetch(&g_l_psched, 1, __ATOMIC_ACQ_REL);
			});
		}
		if (responds(d, "addPresentedHandler:")) {
			((void (*)(id, SEL, void (^)(id)))objc_msgSend)(d, S("addPresentedHandler:"), ^(id x) {
				(void)x;
				__atomic_add_fetch(&g_l_presented, 1, __ATOMIC_ACQ_REL);
			});
		}
		uint32_t want;
		struct clear_color cc = frame_cc(i, &want);
		id cb = msg_id(q, "commandBuffer");
		((void (*)(id, SEL, void (^)(id)))objc_msgSend)(cb, S("addCompletedHandler:"), ^(id c) {
			(void)c;
			g_l_done[g_l_frame] = next_seq();
		});
		if (tex) {
			(void)clear_encoder(cb, tex, cc);
		}
		msg_v_id(cb, "presentDrawable:", d);
		msg_v(cb, "commit");
		msg_v(cb, "waitUntilCompleted");
		uint32_t px = 0xdeadbeef;
		if (surf && IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL) == 0) {
			uint32_t *base = IOSurfaceGetBaseAddress(surf);
			px = base ? base[0] : px;
			(void)IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
		}
		int ok = shape && msg_u64(cb, "status") == CB_COMPLETED && near(px, want);
		say("mtl-probe: drawable: CAMetalLayer frame ");
		sayu("", (uint64_t)i);
		sayx(" iosurface pixel=", px);
		sayx(" want=", want);
		say(ok ? ": PASS\n" : ": FAIL\n");
		all &= ok;
		frames++;
		objc_autoreleasePoolPop(pool);
	}
	(void)usleep(300000);
	sayu("mtl-probe: drawable: CAMetalLayer info: frames=", (uint64_t)frames);
	sayu(" present-scheduled handlers=", g_l_psched);
	sayu(" presented handlers=", g_l_presented);
	for (int i = 0; i < frames; i++) {
		sayu(i ? ", " : " order (present-scheduled/completed)=", g_l_ps_seq[i]);
		sayu("/", g_l_done[i]);
	}
	say("\n");
	if (all) {
		say("mtl-probe: drawable: CAMetalLayer: 4th nextDrawable (up to 1 s without a render server)\n");
		void *pool = objc_autoreleasePoolPush();
		id d = msg_id(layer, "nextDrawable");
		say(d ? "mtl-probe: drawable: CAMetalLayer info: a 4th drawable was available\n"
		      : "mtl-probe: drawable: CAMetalLayer info: no 4th drawable (nothing consumed the presented ones)\n");
		objc_autoreleasePoolPop(pool);
	}
	objc_release(layer);
	return result("CAMetalLayer (3 frames: nextDrawable, IOSurface texture, GPU clear, presentDrawable:)", all);
}

int
mtl_probe_drawable(id dev, int gpu, void (*sayfn)(const char *))
{
	g_say = sayfn;
	void *pool = objc_autoreleasePoolPush();
	id q = msg_id(dev, "newCommandQueue");
	if (q == NULL) {
		say("mtl-probe: drawable: no command queue: FAIL\n");
		objc_autoreleasePoolPop(pool);
		return 0;
	}
	id ev = NULL;
	int ok = t_shared(dev, &ev);
	if (ev) {
		ok &= t_notify(ev);
		ok &= t_signal(q, ev);
		ok &= t_wait(dev, q, ev);
		ok &= t_handle(dev, ev);
		objc_release(ev);
	}
	ok &= t_event(dev, q);
	if (gpu) {
		ok &= t_fake(dev, q);
		ok &= t_layer(dev, q);
	} else {
		say("mtl-probe: drawable: no /dev/oceangpu: presentDrawable: tests skipped: FAIL\n");
		ok = 0;
	}
	objc_release(q);
	objc_autoreleasePoolPop(pool);
	say(ok ? "mtl-probe: drawable PASS\n" : "mtl-probe: drawable FAIL\n");
	return ok;
}
