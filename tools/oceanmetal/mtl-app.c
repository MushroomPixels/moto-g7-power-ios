/*
 * mtl-app: an app-like Metal client without UIKit (docs/metal-apps.md
 * section 4). It gets the GPU the way an app does and puts an animated
 * CAMetalLayer on the screen through the render server (backboardd), which
 * composites it with the rest of the UI:
 *
 *   1. (--as-mobile) drop to uid/gid 501, the user apps run as;
 *   2. MTLCreateSystemDefaultDevice(): Metal loads OceanMetal.bundle through
 *      the kernel's MetalPluginName, and the bundle's per-process gate must
 *      enable this process: "mtl-app" listed in the payload's
 *      oceanmetal-apps.plist or in OCEANMETAL_APPS (no OCEANMETAL_ALLPROCS:
 *      the point is to test the gate an app goes through);
 *   3. a CAMetalLayer (BGRA8Unorm, --size, default 360x360) in a remote
 *      CAContext of its own ({displayable: YES, ignoresHitTest: YES},
 *      --level, default 1e7: above SpringBoard), committed to the render
 *      server;
 *   4. a frame loop (--seconds, default 60, or --frames): nextDrawable, a
 *      render pass clearing to a colour that cycles through the hues, a blit
 *      of a 64x64 ring sprite bouncing around (--gpu-only: no blit, so the
 *      frame is GPU-only and may be presented at Scheduled), presentDrawable:,
 *      commit, wait for the completed handler, [CATransaction flush];
 *   5. every 5 s and at the end: "mtl-app: N frames in T ms (F fps); nextDrawable:
 *      nil K, slowest W ms; presented handlers P". Drawables come back only
 *      when the render server releases them, so many frames with nil 0 mean
 *      backboardd consumed (composited) them; nil after 3 frames means
 *      nothing consumes the layer (no render server, or the context is not
 *      displayed).
 * Exit 0 when every frame completed and no nextDrawable was nil, 1 on a
 * failed frame, 2 when there is no device (the gate said no, or the kernel
 * publishes no MetalPluginName), 3 when QuartzCore or the context failed.
 *
 *   mtl-app [--delay=S] [--seconds=S] [--frames=N] [--size=WxH] [--level=L]
 *           [--gpu-only] [--as-mobile] [--no-context] [--stdout]
 *
 * build.sh signs it with tools/oceanmetal/mtl-app.entitlements (sign-ents.py):
 * com.ocean.gpu (the kernel lets uid 501 open /dev/oceangpu with it) and
 * com.apple.QuartzCore.displayable-context (a displayable remote context).
 * SPDX-License-Identifier: MIT
 */
#include "runtime.h"

int setuid(uint32_t uid);
int setgid(uint32_t gid);
uint32_t getuid(void);

#define PF_BGRA8        80
#define LOAD_CLEAR      2
#define STORE_STORE     1
#define CB_COMPLETED    4
#define STORAGE_SHARED  0
#define USAGE_RT_READ   5       /* ShaderRead | RenderTarget */

#define S(n) sel_registerName(n)

struct cgsize {
	double w, h;
};
struct cgrect {
	double x, y, w, h;
};
struct clear_color {
	double r, g, b, a;
};
struct mtl_origin {
	uint64_t x, y, z;
};
struct mtl_size {
	uint64_t w, h, d;
};
struct region {
	struct mtl_origin o;
	struct mtl_size s;
};

/* ------------------------------------------------------------ output */

static int g_stdout;
static char g_line[512];
static size_t g_len;

static void
flush_line(void)
{
	if (g_len == 0) {
		return;
	}
	if (g_stdout) {
		(void)write(1, g_line, g_len);
	} else {
		int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);  /* per line: it can be revoked */
		if (fd >= 0) {
			(void)write(fd, g_line, g_len);
			(void)close(fd);
		} else {
			(void)write(1, g_line, g_len);
		}
	}
	g_len = 0;
}

static void
say(const char *s)
{
	for (; s && *s; s++) {
		g_line[g_len++] = *s;
		if (*s == '\n' || g_len == sizeof(g_line)) {
			flush_line();
		}
	}
}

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

/* ------------------------------------------------------------ messaging */

static id msg_id(id o, const char *s) { return o ? ((id (*)(id, SEL))objc_msgSend)(o, S(s)) : NULL; }
static uint64_t msg_u64(id o, const char *s) { return o ? ((uint64_t (*)(id, SEL))objc_msgSend)(o, S(s)) : 0; }
static void msg_v(id o, const char *s) { if (o) ((void (*)(id, SEL))objc_msgSend)(o, S(s)); }
static void msg_v_id(id o, const char *s, id a) { if (o) ((void (*)(id, SEL, id))objc_msgSend)(o, S(s), a); }
static void msg_v_u64(id o, const char *s, uint64_t a) { if (o) ((void (*)(id, SEL, uint64_t))objc_msgSend)(o, S(s), a); }
static void msg_v_bool(id o, const char *s, BOOL a) { if (o) ((void (*)(id, SEL, BOOL))objc_msgSend)(o, S(s), a); }
static id msg_id_u64(id o, const char *s, uint64_t a) { return o ? ((id (*)(id, SEL, uint64_t))objc_msgSend)(o, S(s), a) : NULL; }
static id cls(const char *n) { return (id)objc_getClass(n); }

static BOOL
responds(id o, const char *sel)
{
	return o && ((BOOL (*)(id, SEL, SEL))objc_msgSend)(o, S("respondsToSelector:"), S(sel));
}

static id
str(const char *s)
{
	return ((id (*)(id, SEL, const char *))objc_msgSend)(cls("NSString"), S("stringWithUTF8String:"), s);
}

/* ------------------------------------------------------------ arguments */

static int
arg_u(const char *a, const char *key, uint64_t *v)
{
	size_t k = 0;
	while (key[k] && a[k] == key[k]) {
		k++;
	}
	if (key[k] != 0) {
		return 0;
	}
	uint64_t x = 0;
	for (a += k; *a >= '0' && *a <= '9'; a++) {
		x = x * 10 + (uint64_t)(*a - '0');
	}
	*v = x;
	return 1;
}

static int
streq(const char *a, const char *b)
{
	while (*a && *a == *b) {
		a++;
		b++;
	}
	return *a == *b;
}

static uint64_t
now_ms(void)
{
	static struct mach_timebase_info tb;
	if (tb.denom == 0) {
		(void)mach_timebase_info(&tb);
	}
	return mach_absolute_time() * tb.numer / tb.denom / 1000000u;
}

/* ------------------------------------------------------------ the scene */

/* hue H in [0, 6) -> r, g, b */
static struct clear_color
hue(double h)
{
	struct clear_color c = { 0, 0, 0, 1 };
	int i = (int)h;
	double f = h - i;
	switch (i % 6) {
	case 0: c.r = 1; c.g = f; break;
	case 1: c.r = 1 - f; c.g = 1; break;
	case 2: c.g = 1; c.b = f; break;
	case 3: c.g = 1 - f; c.b = 1; break;
	case 4: c.r = f; c.b = 1; break;
	default: c.r = 1; c.b = 1 - f; break;
	}
	c.r = 0.15 + 0.6 * c.r;         /* not too bright: the sprite stays visible */
	c.g = 0.15 + 0.6 * c.g;
	c.b = 0.15 + 0.6 * c.b;
	return c;
}

enum { SPR = 64 };

static id
make_sprite(id dev)
{
	id td = ((id (*)(id, SEL, uint64_t, uint64_t, uint64_t, BOOL))objc_msgSend)(cls("MTLTextureDescriptor"),
	    S("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"), PF_BGRA8, SPR, SPR, NO);
	msg_v_u64(td, "setUsage:", USAGE_RT_READ);
	id t = ((id (*)(id, SEL, id))objc_msgSend)(dev, S("newTextureWithDescriptor:"), td);
	if (t == NULL) {
		return NULL;
	}
	static uint32_t px[SPR * SPR];
	for (int y = 0; y < SPR; y++) {
		for (int x = 0; x < SPR; x++) {
			int dx = 2 * x - SPR + 1, dy = 2 * y - SPR + 1, d2 = dx * dx + dy * dy;
			uint32_t v = 0xff202020u;                       /* dark square */
			if (d2 < (SPR - 2) * (SPR - 2) && d2 > (SPR / 2) * (SPR / 2)) {
				v = 0xffffffffu;                        /* white ring */
			} else if (d2 <= (SPR / 2) * (SPR / 2)) {
				v = 0xff000000u | (uint32_t)(x * 4) << 16 | (uint32_t)(y * 4);  /* gradient core */
			}
			px[y * SPR + x] = v;
		}
	}
	struct region r = { { 0, 0, 0 }, { SPR, SPR, 1 } };
	((void (*)(id, SEL, struct region, uint64_t, const void *, uint64_t))objc_msgSend)(t,
	    S("replaceRegion:mipmapLevel:withBytes:bytesPerRow:"), r, 0, px, SPR * 4);
	return t;
}

/* ------------------------------------------------------------ main */

static dispatch_semaphore_t g_done;
static uint32_t g_presented, g_failed;

int
main(int argc, char **argv)
{
	uint64_t delay = 0, seconds = 60, frames = 0, w = 360, h = 360, level = 10000000;
	int gpu_only = 0, as_mobile = 0, no_context = 0;
	for (int i = 1; i < argc; i++) {
		const char *a = argv[i];
		if (arg_u(a, "--delay=", &delay) || arg_u(a, "--seconds=", &seconds) || arg_u(a, "--frames=", &frames) ||
		    arg_u(a, "--level=", &level)) {
			continue;
		}
		if (arg_u(a, "--size=", &w)) {
			const char *x = a;
			while (*x && *x != 'x') {
				x++;
			}
			h = w;
			if (*x == 'x') {
				uint64_t hh = 0;
				for (x++; *x >= '0' && *x <= '9'; x++) {
					hh = hh * 10 + (uint64_t)(*x - '0');
				}
				h = hh;
			}
		} else if (streq(a, "--gpu-only")) {
			gpu_only = 1;
		} else if (streq(a, "--as-mobile")) {
			as_mobile = 1;
		} else if (streq(a, "--no-context")) {
			no_context = 1;
		} else if (streq(a, "--stdout")) {
			g_stdout = 1;
		} else {
			say("mtl-app: unknown argument (see the header of tools/oceanmetal/mtl-app.c)\n");
			return 64;
		}
	}
	if (w < SPR || h < SPR || w > 2048 || h > 2048) {
		say("mtl-app: --size out of range (64..2048)\n");
		return 64;
	}
	if (delay) {
		(void)sleep((unsigned)delay);
	}
	if (as_mobile && getuid() == 0) {
		if (setgid(501) != 0 || setuid(501) != 0) {
			say("mtl-app: could not drop to uid 501\n");
			return 3;
		}
	}
	sayu("mtl-app: start, uid ", getuid());
	say(gpu_only ? ", GPU-only frames\n" : ", clear + blit frames\n");
	void *pool = objc_autoreleasePoolPush();

	/* 2. the device, the way an app gets it */
	id dev = MTLCreateSystemDefaultDevice();
	if (dev == NULL) {
		say("mtl-app: no Metal device: the kernel must publish MetalPluginName (boot-arg oceanmetal=1) and the "
		    "bundle's gate must enable mtl-app (oceanmetal-apps.plist, tools/ocean-devpayload.sh --metal-apps, "
		    "or OCEANMETAL_APPS=mtl-app)\n");
		return 2;
	}
	id name = msg_id(dev, "name");
	say("mtl-app: device ");
	say(name ? ((const char *(*)(id, SEL))objc_msgSend)(name, S("UTF8String")) : "(no name)");
	say("\n");
	if (responds(dev, "oceanOpenGPUWithTimeout:") &&
	    !((BOOL (*)(id, SEL, uint32_t))objc_msgSend)(dev, S("oceanOpenGPUWithTimeout:"), 240)) {
		say("mtl-app: the GPU did not open within 240 s (kernel log: /dev/oceangpu or user client refused?)\n");
		return 2;
	}
	id q = msg_id(dev, "newCommandQueue");
	id sprite = gpu_only ? NULL : make_sprite(dev);

	/* 3. the layer and its context */
	if (dlopen("/System/Library/Frameworks/QuartzCore.framework/QuartzCore", RTLD_NOW) == NULL) {
		say("mtl-app: QuartzCore did not load\n");
		return 3;
	}
	id layer = msg_id(cls("CAMetalLayer"), "layer");
	if (layer == NULL || q == NULL) {
		say("mtl-app: no CAMetalLayer or no command queue\n");
		return 3;
	}
	objc_retain(layer);     /* past the pool below */
	msg_v_id(layer, "setDevice:", dev);
	msg_v_u64(layer, "setPixelFormat:", PF_BGRA8);
	msg_v_bool(layer, "setFramebufferOnly:", NO);   /* the sprite is blitted into the drawable */
	msg_v_bool(layer, "setOpaque:", YES);
	struct cgsize ds = { (double)w, (double)h };
	((void (*)(id, SEL, struct cgsize))objc_msgSend)(layer, S("setDrawableSize:"), ds);
	struct cgrect fr = { 0, 0, (double)w, (double)h };
	((void (*)(id, SEL, struct cgrect))objc_msgSend)(layer, S("setFrame:"), fr);
	id ctx = NULL;
	if (!no_context) {
		id opts = msg_id(cls("NSMutableDictionary"), "dictionary");
		id yes = ((id (*)(id, SEL, BOOL))objc_msgSend)(cls("NSNumber"), S("numberWithBool:"), YES);
		((void (*)(id, SEL, id, id))objc_msgSend)(opts, S("setObject:forKey:"), yes, str("displayable"));
		((void (*)(id, SEL, id, id))objc_msgSend)(opts, S("setObject:forKey:"), yes, str("ignoresHitTest"));
		ctx = ((id (*)(id, SEL, id))objc_msgSend)(cls("CAContext"), S("remoteContextWithOptions:"), opts);
		if (ctx == NULL) {
			say("mtl-app: +[CAContext remoteContextWithOptions:] returned nil (render server unreachable, or "
			    "the displayable-context entitlement is missing)\n");
			return 3;
		}
		objc_retain(ctx);
		msg_v(cls("CATransaction"), "begin");
		((void (*)(id, SEL, BOOL))objc_msgSend)(cls("CATransaction"), S("setDisableActions:"), YES);
		((void (*)(id, SEL, float))objc_msgSend)(ctx, S("setLevel:"), (float)level);
		msg_v_id(ctx, "setLayer:", layer);
		msg_v(cls("CATransaction"), "commit");
		msg_v(cls("CATransaction"), "flush");
		sayu("mtl-app: remote CAContext id ", msg_u64(ctx, "contextId") & 0xffffffffu);
		sayu(", level ", level);
		sayu(", layer ", w);
		sayu("x", h);
		say("\n");
	}
	objc_autoreleasePoolPop(pool);

	/* 4. frames */
	g_done = dispatch_semaphore_create(0);
	uint64_t t0 = now_ms(), last = t0, nil_count = 0, slowest = 0, n = 0, failed = 0, n_last = 0;
	double sx = 3, sy = 2, x = 0, y = 0;
	for (;;) {
		uint64_t t = now_ms();
		if (frames ? n >= frames : t - t0 >= seconds * 1000u) {
			break;
		}
		pool = objc_autoreleasePoolPush();
		uint64_t a = now_ms();
		id d = msg_id(layer, "nextDrawable");
		uint64_t waited = now_ms() - a;
		slowest = waited > slowest ? waited : slowest;
		if (d == NULL) {
			nil_count++;
			objc_autoreleasePoolPop(pool);
			if (nil_count == 1) {
				say("mtl-app: nextDrawable nil (after 1 s): nothing consumes the layer's drawables\n");
			}
			if (nil_count >= 5 && n == 0) {
				break;
			}
			continue;
		}
		if (responds(d, "addPresentedHandler:")) {
			((void (*)(id, SEL, void (^)(id)))objc_msgSend)(d, S("addPresentedHandler:"), ^(id p) {
				(void)p;
				__atomic_add_fetch(&g_presented, 1, __ATOMIC_ACQ_REL);
			});
		}
		id tex = msg_id(d, "texture");
		id cb = msg_id(q, "commandBuffer");
		id rpd = msg_id(cls("MTLRenderPassDescriptor"), "renderPassDescriptor");
		id ca = msg_id_u64(msg_id(rpd, "colorAttachments"), "objectAtIndexedSubscript:", 0);
		msg_v_id(ca, "setTexture:", tex);
		msg_v_u64(ca, "setLoadAction:", LOAD_CLEAR);
		msg_v_u64(ca, "setStoreAction:", STORE_STORE);
		struct clear_color cc = hue((double)((t - t0) % 6000u) / 1000.0);
		((void (*)(id, SEL, struct clear_color))objc_msgSend)(ca, S("setClearColor:"), cc);
		id enc = ((id (*)(id, SEL, id))objc_msgSend)(cb, S("renderCommandEncoderWithDescriptor:"), rpd);
		msg_v(enc, "endEncoding");
		if (sprite) {
			x += sx;
			y += sy;
			if (x < 0 || x > (double)(w - SPR)) {
				sx = -sx;
				x += 2 * sx;
			}
			if (y < 0 || y > (double)(h - SPR)) {
				sy = -sy;
				y += 2 * sy;
			}
			id blit = msg_id(cb, "blitCommandEncoder");
			struct mtl_origin so = { 0, 0, 0 }, dorg = { (uint64_t)x, (uint64_t)y, 0 };
			struct mtl_size sz = { SPR, SPR, 1 };
			((void (*)(id, SEL, id, uint64_t, uint64_t, struct mtl_origin, struct mtl_size, id, uint64_t, uint64_t,
			    struct mtl_origin))objc_msgSend)(blit,
			    S("copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toTexture:destinationSlice:"
			      "destinationLevel:destinationOrigin:"), sprite, 0, 0, so, sz, tex, 0, 0, dorg);
			msg_v(blit, "endEncoding");
		}
		msg_v_id(cb, "presentDrawable:", d);
		((void (*)(id, SEL, void (^)(id)))objc_msgSend)(cb, S("addCompletedHandler:"), ^(id c) {
			if (msg_u64(c, "status") != CB_COMPLETED) {
				__atomic_add_fetch(&g_failed, 1, __ATOMIC_ACQ_REL);
			}
			(void)dispatch_semaphore_signal(g_done);
		});
		msg_v(cb, "commit");
		/* the completed handler runs after the present (one serial completion queue) */
		(void)dispatch_semaphore_wait(g_done, dispatch_time(DISPATCH_TIME_NOW, 5000000000ll));
		msg_v(cls("CATransaction"), "flush");
		objc_autoreleasePoolPop(pool);
		n++;
		failed = __atomic_load_n(&g_failed, __ATOMIC_ACQUIRE);
		t = now_ms();
		if (t - last >= 5000u) {
			sayu("mtl-app: ", n);
			sayu(" frames in ", t - t0);
			sayu(" ms (", (n - n_last) * 1000u / (t - last));
			sayu(" fps); nextDrawable: nil ", nil_count);
			sayu(", slowest ", slowest);
			sayu(" ms; presented handlers ", __atomic_load_n(&g_presented, __ATOMIC_ACQUIRE));
			sayu("; failed command buffers ", failed);
			say("\n");
			last = t;
			n_last = n;
		}
	}
	uint64_t t = now_ms();
	sayu("mtl-app: done: ", n);
	sayu(" frames in ", t - t0);
	sayu(" ms; nextDrawable: nil ", nil_count);
	sayu(", slowest ", slowest);
	sayu(" ms; presented handlers ", __atomic_load_n(&g_presented, __ATOMIC_ACQUIRE));
	sayu("; failed command buffers ", failed);
	int rc = n > 0 && failed == 0 && nil_count == 0 ? 0 : 1;
	say(rc == 0 ? ": PASS\n" : ": FAIL\n");
	if (ctx) {
		msg_v_id(ctx, "setLayer:", NULL);
		msg_v(cls("CATransaction"), "flush");
		objc_release(ctx);
	}
	flush_line();
	return rc;
}
