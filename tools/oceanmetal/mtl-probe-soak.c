/*
 * mtl-probe --soak N [--soak-hang=M]: N CoreAnimation-like frames on the phone
 * (docs/metal-m10.md section 5.4), to watch the driver's resource lifetime over
 * a long run without backboardd:
 *   - each frame renders (a clear) into a 256x256 BGRA IOSurface wrapped by a
 *     new MTLTexture: a new surface three frames in four, else one of the
 *     last three again (CA's swap surfaces);
 *   - and into 1..4 of 12 "layer" IOSurfaces (64..512 px), each wrapped anew
 *     (the import cache must reuse their imports); a layer is replaced by a
 *     new surface every 500 frames;
 *   - three frames in flight; every frame's status is checked when its slot
 *     comes round, its swap surface's pixels every 97th frame;
 *   - --soak-hang=M: every Mth frame gets -oceanEncodeGPUHang: (boot-arg
 *     oceanrecover=1): it must fail with Timeout (2), the frames in flight
 *     with it may fail as victims (1), and the next frames must complete;
 *   - every 1000 frames -oceanSimulateMemoryWarning and a usage line from
 *     -oceanUsageCounters:count:.
 * At the end, with every surface released: the driver's imports must be gone
 * (orphans at the next commit, else by the age rule after 3 s), its handles
 * back to the warm-up count, and no import may have failed.
 *   "mtl-probe: soak: ... PASS|FAIL" lines, then "mtl-probe: soak PASS" or "soak FAIL".
 * SPDX-License-Identifier: MIT
 */
#include "runtime.h"

int mtl_probe_soak(id dev, uint64_t frames, uint32_t hang_every, void (*say)(const char *));

static void (*say)(const char *);

static SEL S(const char *n) { return sel_registerName(n); }
static id msg_id(id o, const char *s) { return ((id (*)(id, SEL))objc_msgSend)(o, S(s)); }
static uint64_t msg_u64(id o, const char *s) { return ((uint64_t (*)(id, SEL))objc_msgSend)(o, S(s)); }
static id msg_id_id(id o, const char *s, id a) { return ((id (*)(id, SEL, id))objc_msgSend)(o, S(s), a); }
static id msg_id_u64(id o, const char *s, uint64_t a) { return ((id (*)(id, SEL, uint64_t))objc_msgSend)(o, S(s), a); }
static void msg_v(id o, const char *s) { ((void (*)(id, SEL))objc_msgSend)(o, S(s)); }
static void msg_v_id(id o, const char *s, id a) { ((void (*)(id, SEL, id))objc_msgSend)(o, S(s), a); }
static void msg_v_u64(id o, const char *s, uint64_t a) { ((void (*)(id, SEL, uint64_t))objc_msgSend)(o, S(s), a); }

#define MTL_PF_BGRA8UNORM 80
#define MTL_USAGE_RT_READ 0x5
#define MTL_LOAD_CLEAR 2
#define MTL_STORE_STORE 1
#define MTL_CB_COMPLETED 4
#define MTL_CB_ERROR 5
#define SW 256u
#define NLAYER 12u
#define INFLIGHT 3u

struct clear_color {
	double r, g, b, a;
};

static void
sayn(const char *label, uint64_t v)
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
dset(id d, const char *key, uint32_t v)
{
	id n = ((id (*)(id, SEL, uint32_t))objc_msgSend)((id)objc_getClass("NSNumber"), S("numberWithUnsignedInt:"), v);
	id k = ((id (*)(id, SEL, const char *))objc_msgSend)((id)objc_getClass("NSString"), S("stringWithUTF8String:"), key);
	((void (*)(id, SEL, id, id))objc_msgSend)(d, S("setObject:forKey:"), n, k);
}

static IOSurfaceRef
new_surface(uint32_t w, uint32_t h)
{
	id props = msg_id((id)objc_getClass("NSMutableDictionary"), "dictionary");
	if (props == NULL) {
		return NULL;
	}
	dset(props, "IOSurfaceWidth", w);
	dset(props, "IOSurfaceHeight", h);
	dset(props, "IOSurfaceBytesPerElement", 4);
	dset(props, "IOSurfacePixelFormat", 0x42475241u);       /* 'BGRA' */
	return IOSurfaceCreate((CFTypeRef)props);
}

/* +1 texture on S (or NULL) */
static id
wrap(id dev, IOSurfaceRef s)
{
	id td = ((id (*)(id, SEL, uint64_t, uint64_t, uint64_t, BOOL))objc_msgSend)((id)objc_getClass("MTLTextureDescriptor"),
	    S("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"), MTL_PF_BGRA8UNORM, IOSurfaceGetWidth(s),
	    IOSurfaceGetHeight(s), NO);
	msg_v_u64(td, "setUsage:", MTL_USAGE_RT_READ);
	return ((id (*)(id, SEL, id, IOSurfaceRef, uint64_t))objc_msgSend)(dev, S("newTextureWithDescriptor:iosurface:plane:"),
	    td, s, 0);
}

static void
clear_pass(id cb, id tex, struct clear_color cc)
{
	id rpd = msg_id((id)objc_getClass("MTLRenderPassDescriptor"), "renderPassDescriptor");
	id ca = msg_id_u64(msg_id(rpd, "colorAttachments"), "objectAtIndexedSubscript:", 0);
	msg_v_id(ca, "setTexture:", tex);
	msg_v_u64(ca, "setLoadAction:", MTL_LOAD_CLEAR);
	msg_v_u64(ca, "setStoreAction:", MTL_STORE_STORE);
	((void (*)(id, SEL, struct clear_color))objc_msgSend)(ca, S("setClearColor:"), cc);
	id enc = msg_id_id(cb, "renderCommandEncoderWithDescriptor:", rpd);
	msg_v(enc, "endEncoding");
}

static uint64_t g_rng = 0x9e3779b97f4a7c15ull;
static uint32_t
rnd(uint32_t n)
{
	g_rng ^= g_rng << 13;
	g_rng ^= g_rng >> 7;
	g_rng ^= g_rng << 17;
	return (uint32_t)(g_rng % n);
}

enum { U_HANDLES, U_ALLOCS, U_ALLOC_B, U_IMPORTS, U_IMPORT_B, U_IDLE, U_IDLE_B, U_CREATED, U_REUSED, U_FAILED, U_FREED,
       U_WARN, U_PEAK, U_QPEAK, U_N };

static int
counters(id dev, uint64_t *u)
{
	for (int i = 0; i < U_N; i++) {
		u[i] = 0;
	}
	return ((uint32_t (*)(id, SEL, uint64_t *, uint32_t))objc_msgSend)(dev, S("oceanUsageCounters:count:"), u, U_N) == U_N;
}

static void
say_usage(const char *label, const uint64_t *u)
{
	say(label);
	sayn(": handles ", u[U_HANDLES]);
	sayn(" (peak ", u[U_PEAK]);
	sayn("; allocs ", u[U_ALLOCS]);
	sayn(" ", u[U_ALLOC_B] >> 10);
	sayn(" KB, imports ", u[U_IMPORTS]);
	sayn(" ", u[U_IMPORT_B] >> 10);
	sayn(" KB, idle ", u[U_IDLE]);
	sayn("), imports created ", u[U_CREATED]);
	sayn(" reused ", u[U_REUSED]);
	sayn(" failed ", u[U_FAILED]);
	sayn(" freed ", u[U_FREED]);
	sayn(", memory warnings ", u[U_WARN]);
	sayn(", queue peak ", u[U_QPEAK]);
}

struct slot {
	id cb;                  /* retained */
	IOSurfaceRef swap;      /* retained */
	uint32_t want;          /* the swap surface's pixel */
	uint8_t hang, may_fail, check_pix;
	uint64_t frame;
};

static int g_bad_frames, g_pix_bad, g_hang_bad;
static uint64_t g_ok, g_victims, g_hangs_ok;

static int
near(uint32_t a, uint32_t b)
{
	for (int s = 0; s < 32; s += 8) {
		int d = (int)((a >> s) & 0xff) - (int)((b >> s) & 0xff);
		if (d < -1 || d > 1) {
			return 0;
		}
	}
	return 1;
}

static uint64_t g_hang_open;    /* a hang command buffer is in flight: frames committed now may be its victims */

static void
retire(struct slot *sl)
{
	if (sl->cb == NULL) {
		return;
	}
	msg_v(sl->cb, "waitUntilCompleted");
	uint64_t st = msg_u64(sl->cb, "status");
	id err = msg_id(sl->cb, "error");
	uint64_t code = err ? msg_u64(err, "code") : 0;
	if (sl->hang) {
		g_hang_open--;
		if (st == MTL_CB_ERROR && code == 2) {
			g_hangs_ok++;
		} else if (g_hang_bad++ < 4) {
			sayn("mtl-probe: soak: hang frame ", sl->frame);
			sayn(": status ", st);
			sayn(" code ", code);
			say(": FAIL (want status 5, code 2; boot-arg oceanrecover=1?)\n");
		}
	} else if (st == MTL_CB_COMPLETED) {
		g_ok++;
		if (sl->check_pix) {
			uint32_t bad = 0;
			const uint8_t *base = IOSurfaceGetBaseAddress(sl->swap);
			size_t bpr = IOSurfaceGetBytesPerRow(sl->swap);
			(void)IOSurfaceLock(sl->swap, kIOSurfaceLockReadOnly, NULL);
			for (uint32_t y = 0; y < SW; y += 15) {
				for (uint32_t x = 0; x < SW; x += 15) {
					bad += !near(*(const uint32_t *)(const void *)(base + y * bpr + x * 4u), sl->want);
				}
			}
			(void)IOSurfaceUnlock(sl->swap, kIOSurfaceLockReadOnly, NULL);
			if (bad && g_pix_bad++ < 4) {
				sayn("mtl-probe: soak: frame ", sl->frame);
				sayn(": ", bad);
				say(" sampled pixels wrong: FAIL\n");
			}
		}
	} else if (sl->may_fail && st == MTL_CB_ERROR && (code == 1 || code == 2)) {
		g_victims++;
	} else if (g_bad_frames++ < 8) {
		sayn("mtl-probe: soak: frame ", sl->frame);
		sayn(": status ", st);
		sayn(" code ", code);
		say(": FAIL\n");
	}
	objc_release(sl->cb);
	CFRelease(sl->swap);
	sl->cb = NULL;
	sl->swap = NULL;
}

int
mtl_probe_soak(id dev, uint64_t frames, uint32_t hang_every, void (*say_fn)(const char *))
{
	say = say_fn;
	if (!((BOOL (*)(id, SEL, SEL))objc_msgSend)(dev, S("respondsToSelector:"), S("oceanUsageCounters:count:"))) {
		say("mtl-probe: soak: no -oceanUsageCounters:count: (not an OceanMTLDevice): FAIL\n");
		return 0;
	}
	((void (*)(id, SEL, BOOL))objc_msgSend)(dev, S("oceanSetLegacyCommits:"), NO);
	id q = msg_id(dev, "newCommandQueue");
	if (q == NULL) {
		say("mtl-probe: soak: no queue: FAIL\n");
		return 0;
	}
	sayn("mtl-probe: soak: frames ", frames);
	sayn(", hang every ", hang_every);
	say(hang_every ? " frames (boot-arg oceanrecover=1)\n" : " (no hangs)\n");
	IOSurfaceRef layer[NLAYER], recent[3] = { NULL, NULL, NULL };
	for (uint32_t i = 0; i < NLAYER; i++) {
		uint32_t d = 64u << rnd(4);
		layer[i] = new_surface(d, d);
	}
	struct slot sl[INFLIGHT];
	for (uint32_t i = 0; i < INFLIGHT; i++) {
		sl[i].cb = NULL;
		sl[i].swap = NULL;
	}
	struct clear_color c1 = { 0.2, 0.4, 0.8, 1.0 }, c2 = { 0.8, 0.4, 0.2, 1.0 };
	uint64_t u0[U_N], u[U_N];
	int ok = 1, have0 = 0;
	struct mach_timebase_info tb = { 1, 1 };
	(void)mach_timebase_info(&tb);
	uint64_t t0 = mach_absolute_time();
	for (uint64_t f = 0; f < frames; f++) {
		void *pool = objc_autoreleasePoolPush();
		struct slot *s = &sl[f % INFLIGHT];
		retire(s);
		IOSurfaceRef sw;
		if (recent[0] && rnd(4) == 0) {
			sw = recent[rnd(3)];
			if (sw == NULL) {
				sw = recent[0];
			}
			(void)CFRetain(sw);
		} else {
			sw = new_surface(SW, SW);
			if (sw == NULL) {
				say("mtl-probe: soak: IOSurfaceCreate failed: FAIL\n");
				objc_autoreleasePoolPop(pool);
				ok = 0;
				break;
			}
			if (recent[2]) {
				CFRelease(recent[2]);
			}
			recent[2] = recent[1];
			recent[1] = recent[0];
			recent[0] = (IOSurfaceRef)CFRetain(sw);
		}
		id cb = objc_retain(msg_id(q, "commandBuffer"));
		id tex = wrap(dev, sw);
		int odd = (int)(f & 1);
		if (tex) {
			clear_pass(cb, tex, odd ? c2 : c1);
			objc_release(tex);      /* the command buffer keeps it until it completes */
		}
		for (uint32_t n = 1 + rnd(4); n--;) {
			id lt = wrap(dev, layer[rnd(NLAYER)]);
			if (lt) {
				clear_pass(cb, lt, odd ? c1 : c2);
				objc_release(lt);
			}
		}
		s->hang = hang_every && f % hang_every == hang_every - 1;
		if (s->hang) {
			s->hang = ((BOOL (*)(id, SEL, id))objc_msgSend)(dev, S("oceanEncodeGPUHang:"), cb) ? 1 : 0;
		}
		s->may_fail = g_hang_open > 0;
		g_hang_open += s->hang;
		s->cb = cb;
		s->swap = sw;
		s->want = odd ? 0xffcc6633u : 0xff3366ccu;
		s->check_pix = tex && f % 97 == 0;
		s->frame = f;
		msg_v(cb, "commit");
		if (tex == NULL && g_bad_frames++ < 8) {
			sayn("mtl-probe: soak: frame ", f);
			say(": newTextureWithDescriptor:iosurface:plane: nil: FAIL\n");
		}
		if (f % 500 == 499) {
			uint32_t k = rnd(NLAYER);
			CFRelease(layer[k]);
			uint32_t d = 64u << rnd(4);
			layer[k] = new_surface(d, d);
		}
		if (f == 0 || f % 1000 == 999) {
			retire(s);      /* this frame done: a clean point for the counters */
			if (f) {
				((void (*)(id, SEL))objc_msgSend)(dev, S("oceanSimulateMemoryWarning"));
			}
			if (counters(dev, u)) {
				if (!have0) {
					for (int i = 0; i < U_N; i++) {
						u0[i] = u[i];
					}
					have0 = 1;
				}
				say_usage("mtl-probe: soak: usage", u);
				sayn(", frame ", f + 1);
				sayn(", ms ", (mach_absolute_time() - t0) * tb.numer / tb.denom / 1000000u);
				say("\n");
			}
		}
		objc_autoreleasePoolPop(pool);
	}
	for (uint32_t i = 0; i < INFLIGHT; i++) {
		void *pool = objc_autoreleasePoolPush();
		retire(&sl[i]);
		objc_autoreleasePoolPop(pool);
	}
	for (uint32_t i = 0; i < NLAYER; i++) {
		if (layer[i]) {
			CFRelease(layer[i]);
		}
	}
	for (int i = 0; i < 3; i++) {
		if (recent[i]) {
			CFRelease(recent[i]);
		}
	}
	/* one more commit (the import cache's clock: orphans go), then the pools */
	const char *rule = "orphans freed at the next commit";
	for (int pass = 0; pass < 2; pass++) {
		void *pool = objc_autoreleasePoolPush();
		id cb = msg_id(q, "commandBuffer");
		msg_v(cb, "commit");
		msg_v(cb, "waitUntilCompleted");
		objc_autoreleasePoolPop(pool);
		((void (*)(id, SEL))objc_msgSend)(dev, S("oceanSimulateMemoryWarning"));
		if (!counters(dev, u) || u[U_IMPORTS] == 0 || pass) {
			break;
		}
		rule = "imports freed by the age rule (3 s), not as orphans: IOSurface holds more references than expected";
		(void)sleep(4);
	}
	say_usage("mtl-probe: soak: end", u);
	say("\n");
	sayn("mtl-probe: soak: frames completed ", g_ok);
	sayn(", hangs as Timeout ", g_hangs_ok);
	sayn(", victims ", g_victims);
	int pass = g_bad_frames == 0 && g_pix_bad == 0 && g_hang_bad == 0;
	say(pass ? ": PASS\n" : ": FAIL\n");
	ok &= pass;
	if (have0) {
		pass = u[U_IMPORTS] == 0 && u[U_FAILED] == 0 && u[U_HANDLES] <= u0[U_HANDLES] && u[U_ALLOCS] <= u0[U_ALLOCS];
		sayn("mtl-probe: soak: at the end imports ", u[U_IMPORTS]);
		sayn(", failed ", u[U_FAILED]);
		sayn(", handles ", u[U_HANDLES]);
		sayn(" (after warm-up ", u0[U_HANDLES]);
		say("): ");
		say(u[U_IMPORTS] == 0 ? rule : "imports LEFT");
		say(pass ? ": PASS\n" : ": FAIL\n");
		ok &= pass;
	}
	msg_v(q, "release");
	say(ok ? "mtl-probe: soak PASS\n" : "mtl-probe: soak FAIL\n");
	return ok;
}
