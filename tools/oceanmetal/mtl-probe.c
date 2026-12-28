/*
 * mtl-probe: test client for OceanMetal.bundle (milestones M6 and M8).
 *
 *   mtl-probe [--delay=SECONDS] [--no-direct] [--stdout] [--no-m6] [--no-m8] [--gpu-wait=SECONDS]
 *
 * 1. MTLCreateSystemDefaultDevice(). With the kernel publishing
 *    MetalPluginName = OceanMetal on IOAcceleratorES this is our device.
 * 2. If that is nil (the kernel does not publish the property yet) and
 *    --no-direct is not given: dlopen the bundle from
 *    /System/Library/Extensions/OceanMetal.bundle, do by hand what Metal's
 *    MTLRegisterDevices() does ([[OceanMTLDevice alloc]
 *    initWithAcceleratorPort:<IOAcceleratorES service or 0>], then
 *    MTLAddDevice(), which runs initLimits/initFeatureQueries), and call
 *    MTLCreateSystemDefaultDevice() again to see that Metal now returns it.
 * 3. Sends a few messages and prints the results: name, registryID,
 *    featureProfile, conformance, maxBufferLength, supportsFamily:,
 *    maxThreadsPerThreadgroup, a struct-in-memory stub
 *    (sparseTileSizeWithTextureType:pixelFormat:sampleCount:), newCommandQueue,
 *    newBufferWithLength:options:, respondsToSelector: of an optional method,
 *    and a selector no protocol has (forwarded to the bundle's null sink).
 * 4. M6 (unless --no-m6): waits up to --gpu-wait (default 600 s) for
 *    /dev/oceangpu through the device's private oceanOpenGPUWithTimeout:,
 *    then: buffers (newBufferWithLength:/Bytes:, contents, gpuAddress);
 *    "M6 clear": a 256x256 BGRA8Unorm texture filled with 0x55555555 by
 *    replaceRegion:, a render pass with loadAction Clear to (0.2, 0.4, 0.8, 1),
 *    commit, waitUntilCompleted, getBytes:, every pixel must be 0xff3366cc
 *    (+-1 per channel) and the completed handler must have run once;
 *    "M6 triangle": clear to black and draw the M5 triangle with the built-in
 *    pipeline: exactly the 32768 pixels whose centres are inside must be
 *    0xffff8000 (+-1), the rest 0xff000000. Each test prints a PASS/FAIL line,
 *    then "mtl-probe: M6 PASS" or "M6 FAIL".
 * 5. M8 (unless --no-m8; mtl-probe-m8.c): QuartzCore's default.metallib through
 *    newLibraryWithURL:, then the two M7 CoreAnimation pipelines (gradient and
 *    textured) from default.pipelinelib through newLibraryWithData:,
 *    newFunctionWithName:, newRenderPipelineStateWithDescriptor:error: and the
 *    render encoder's buffer/bytes/texture/sampler/viewport calls, compared with
 *    the M7 CPU reference; "mtl-probe: M8 PASS" or "M8 FAIL". The exit status
 *    follows M6 and M8.
 *
 * Output goes to /dev/console (or stdout with --stdout); the bundle's own log
 * lines (prefix "oceanmetal[pid mtl-probe]") go to /dev/console. Freestanding:
 * no SDK, prototypes in runtime.h, linked against the stubs in tbd/.
 *
 * SPDX-License-Identifier: MIT
 */
#include "runtime.h"

#define BUNDLE_EXE "/System/Library/Extensions/OceanMetal.bundle/OceanMetal"

static int out_fd = -1;

static size_t
slen(const char *s)
{
	size_t n = 0;
	while (s[n]) {
		n++;
	}
	return n;
}

static void
say(const char *s)
{
	if (out_fd >= 0 && s) {
		(void)write(out_fd, s, slen(s));
	}
}

static void
sayx(const char *label, uint64_t v)
{
	char b[20];
	int i = 0;
	b[i++] = '0';
	b[i++] = 'x';
	int started = 0;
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
streq(const char *a, const char *b)
{
	while (*a && *a == *b) {
		a++;
		b++;
	}
	return *a == *b;
}

static int
prefix(const char *s, const char *p)
{
	while (*p && *s == *p) {
		s++;
		p++;
	}
	return *p == 0;
}

/* Typed objc_msgSend casts: arm64 needs the exact (non-variadic) prototype. */
static SEL S(const char *n) { return sel_registerName(n); }
static id msg_id(id o, const char *s) { return ((id (*)(id, SEL))objc_msgSend)(o, S(s)); }
static uint64_t msg_u64(id o, const char *s) { return ((uint64_t (*)(id, SEL))objc_msgSend)(o, S(s)); }
static BOOL msg_b_q(id o, const char *s, int64_t a) { return ((BOOL (*)(id, SEL, int64_t))objc_msgSend)(o, S(s), a); }
static BOOL msg_b_sel(id o, const char *s, SEL a) { return ((BOOL (*)(id, SEL, SEL))objc_msgSend)(o, S(s), a); }
static BOOL msg_b_proto(id o, const char *s, Protocol *a) { return ((BOOL (*)(id, SEL, Protocol *))objc_msgSend)(o, S(s), a); }
static id msg_id_u32(id o, const char *s, uint32_t a) { return ((id (*)(id, SEL, uint32_t))objc_msgSend)(o, S(s), a); }
static id msg_id_u64_u64(id o, const char *s, uint64_t a, uint64_t b) { return ((id (*)(id, SEL, uint64_t, uint64_t))objc_msgSend)(o, S(s), a, b); }

struct mtl_size {
	uint64_t w, h, d;
};

static struct mtl_size msg_size(id o, const char *s) { return ((struct mtl_size (*)(id, SEL))objc_msgSend)(o, S(s)); }
static struct mtl_size msg_size_3(id o, const char *s, uint64_t a, uint64_t b, uint64_t c)
{
	return ((struct mtl_size (*)(id, SEL, uint64_t, uint64_t, uint64_t))objc_msgSend)(o, S(s), a, b, c);
}

static void
say_str(const char *label, id str)
{
	char b[256];
	say(label);
	if (str == NULL) {
		say("nil");
	} else if (CFStringGetCString((CFStringRef)str, b, sizeof(b), kCFStringEncodingUTF8)) {
		say("\"");
		say(b);
		say("\"");
	} else {
		sayx("(not a string) ", (uintptr_t)str);
	}
}

static void
say_obj(const char *label, id o)
{
	say(label);
	if (o == NULL) {
		say("nil");
		return;
	}
	sayx("", (uintptr_t)o);
	say(" (");
	say(class_getName(object_getClass(o)));
	say(")");
}

static id
direct_device(void)
{
	say("mtl-probe: direct: dlopen " BUNDLE_EXE "\n");
	if (dlopen(BUNDLE_EXE, RTLD_NOW) == NULL) {
		say("mtl-probe: dlopen failed: ");
		say(dlerror());
		say("\n");
		return NULL;
	}
	Class cls = objc_getClass("OceanMTLDevice");
	if (cls == NULL) {
		say("mtl-probe: no class OceanMTLDevice after dlopen\n");
		return NULL;
	}
	io_service_t svc = IOServiceGetMatchingService(0, IOServiceMatching("IOAcceleratorES"));
	sayx("mtl-probe: IOAcceleratorES service ", svc);
	say(svc ? "\n" : " (none: initialising with port 0)\n");
	id dev = msg_id_u32(msg_id((id)cls, "alloc"), "initWithAcceleratorPort:", svc);
	if (svc) {
		(void)IOObjectRelease(svc);     /* as MTLRegisterDevices does; the device retains it */
	}
	say_obj("mtl-probe: [[OceanMTLDevice alloc] initWithAcceleratorPort:] = ", dev);
	say("\n");
	if (dev == NULL) {
		return NULL;
	}
	say("mtl-probe: MTLAddDevice (asserts MTLDevice/MTLDeviceSPI, runs initLimits/initFeatureQueries)\n");
	MTLAddDevice(dev);
	id again = MTLCreateSystemDefaultDevice();
	say_obj("mtl-probe: MTLCreateSystemDefaultDevice() now = ", again);
	say(again == dev ? " (our device)\n" : " (NOT our device)\n");
	return dev;
}

static void
exercise(id dev)
{
	Protocol *p1 = objc_getProtocol("MTLDevice"), *p2 = objc_getProtocol("MTLDeviceSPI");
	say("mtl-probe: conformsToProtocol: MTLDevice ");
	say(p1 && msg_b_proto(dev, "conformsToProtocol:", p1) ? "yes" : "NO");
	say(", MTLDeviceSPI ");
	say(p2 && msg_b_proto(dev, "conformsToProtocol:", p2) ? "yes" : "NO");
	say("\n");

	say_str("mtl-probe: name = ", msg_id(dev, "name"));
	say("\n");
	sayx("mtl-probe: registryID = ", msg_u64(dev, "registryID"));
	sayx(", featureProfile = ", msg_u64(dev, "featureProfile"));
	sayx(", maxBufferLength = ", msg_u64(dev, "maxBufferLength"));
	say("\n");
	say("mtl-probe: supportsFamily: Apple1 ");
	say(msg_b_q(dev, "supportsFamily:", 1001) ? "yes" : "no");
	say(", Apple2 ");
	say(msg_b_q(dev, "supportsFamily:", 1002) ? "yes" : "no");
	say(", Common1 ");
	say(msg_b_q(dev, "supportsFamily:", 3001) ? "yes" : "no");
	say("\n");

	struct mtl_size t = msg_size(dev, "maxThreadsPerThreadgroup");
	sayx("mtl-probe: maxThreadsPerThreadgroup = ", t.w);
	sayx(" ", t.h);
	sayx(" ", t.d);
	say("\n");
	/* a required method we do not implement that returns 24 bytes in memory:
	 * the bundle's zero stub must clear the caller's x8 buffer */
	struct mtl_size sp = { 0x1111, 0x2222, 0x3333 };
	sp = msg_size_3(dev, "sparseTileSizeWithTextureType:pixelFormat:sampleCount:", 2, 80, 1);
	sayx("mtl-probe: sparseTileSize (stub, expect 0 0 0) = ", sp.w);
	sayx(" ", sp.h);
	sayx(" ", sp.d);
	say("\n");

	id q = msg_id(dev, "newCommandQueue");
	say_obj("mtl-probe: newCommandQueue = ", q);
	say("\n");
	id b = msg_id_u64_u64(dev, "newBufferWithLength:options:", 4096, 0);
	say_obj("mtl-probe: newBufferWithLength:4096 options:0 = ", b);
	say("\n");

	say("mtl-probe: respondsToSelector: supportsYCBCRPackedFormats12 ");
	say(msg_b_sel(dev, "respondsToSelector:", S("supportsYCBCRPackedFormats12")) ? "yes" : "no");
	say(", newBufferWithLength:options: ");
	say(msg_b_sel(dev, "respondsToSelector:", S("newBufferWithLength:options:")) ? "yes" : "no");
	say("\n");
	id u = msg_id(dev, "oceanProbeSelectorNobodyImplements");
	say_obj("mtl-probe: oceanProbeSelectorNobodyImplements (forwarded, expect nil) = ", u);
	say("\n");
	say("mtl-probe: done (bundle log lines above list every stubbed selector)\n");
}

/* ------------------------------------------------------------ M6 tests */

#define T_W 256
#define T_H 256
#define MTL_PF_BGRA8UNORM 80
#define MTL_USAGE_SHADERREAD_RENDERTARGET 0x5
#define MTL_LOAD_CLEAR 2
#define MTL_STORE_STORE 1
#define MTL_PRIM_TRIANGLE 3
#define MTL_CB_COMPLETED 4

struct mtl_region {
	uint64_t x, y, z, w, h, d;
};
struct mtl_clear_color {
	double r, g, b, a;
};

static uint32_t pix[T_W * T_H];
static volatile int g_handler_calls;

static void sayu(const char *label, uint64_t v)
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

static void msg_v(id o, const char *s) { ((void (*)(id, SEL))objc_msgSend)(o, S(s)); }
static void msg_v_id(id o, const char *s, id a) { ((void (*)(id, SEL, id))objc_msgSend)(o, S(s), a); }
static void msg_v_u64(id o, const char *s, uint64_t a) { ((void (*)(id, SEL, uint64_t))objc_msgSend)(o, S(s), a); }
static id msg_id_id(id o, const char *s, id a) { return ((id (*)(id, SEL, id))objc_msgSend)(o, S(s), a); }
static id msg_id_u64(id o, const char *s, uint64_t a) { return ((id (*)(id, SEL, uint64_t))objc_msgSend)(o, S(s), a); }

static id
new_target(id dev)
{
	id cls = (id)objc_getClass("MTLTextureDescriptor");
	id td = ((id (*)(id, SEL, uint64_t, uint64_t, uint64_t, BOOL))objc_msgSend)(cls,
	    S("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"), MTL_PF_BGRA8UNORM, T_W, T_H, NO);
	msg_v_u64(td, "setUsage:", MTL_USAGE_SHADERREAD_RENDERTARGET);
	return msg_id_id(dev, "newTextureWithDescriptor:", td);
}

static void
tex_fill(id tex, uint32_t v)
{
	for (int i = 0; i < T_W * T_H; i++) {
		pix[i] = v;
	}
	struct mtl_region rg = { 0, 0, 0, T_W, T_H, 1 };
	((void (*)(id, SEL, struct mtl_region, uint64_t, const void *, uint64_t))objc_msgSend)(tex,
	    S("replaceRegion:mipmapLevel:withBytes:bytesPerRow:"), rg, 0, pix, T_W * 4);
}

static void
tex_read(id tex)
{
	for (int i = 0; i < T_W * T_H; i++) {
		pix[i] = 0xdeadbeef;
	}
	struct mtl_region rg = { 0, 0, 0, T_W, T_H, 1 };
	((void (*)(id, SEL, void *, uint64_t, struct mtl_region, uint64_t))objc_msgSend)(tex,
	    S("getBytes:bytesPerRow:fromRegion:mipmapLevel:"), pix, T_W * 4, rg, 0);
}

/* Each channel within 1 of the expected value (UNORM rounding). */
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

/* One command buffer: a render pass on TEX clearing to CC, plus the M5
 * triangle if PIPE. Returns the command buffer status. */
static uint64_t
run_pass(id q, id tex, struct mtl_clear_color cc, id pipe)
{
	id rpd = msg_id((id)objc_getClass("MTLRenderPassDescriptor"), "renderPassDescriptor");
	id ca = msg_id_u64(msg_id(rpd, "colorAttachments"), "objectAtIndexedSubscript:", 0);
	msg_v_id(ca, "setTexture:", tex);
	msg_v_u64(ca, "setLoadAction:", MTL_LOAD_CLEAR);
	msg_v_u64(ca, "setStoreAction:", MTL_STORE_STORE);
	((void (*)(id, SEL, struct mtl_clear_color))objc_msgSend)(ca, S("setClearColor:"), cc);
	id cb = msg_id(q, "commandBuffer");
	((void (*)(id, SEL, void (^)(id)))objc_msgSend)(cb, S("addCompletedHandler:"), ^(id done) {
		(void)done;
		g_handler_calls++;
	});
	id enc = msg_id_id(cb, "renderCommandEncoderWithDescriptor:", rpd);
	if (pipe) {
		msg_v_id(enc, "setRenderPipelineState:", pipe);
		((void (*)(id, SEL, uint64_t, uint64_t, uint64_t))objc_msgSend)(enc,
		    S("drawPrimitives:vertexStart:vertexCount:"), MTL_PRIM_TRIANGLE, 0, 3);
	}
	msg_v(enc, "endEncoding");
	msg_v(cb, "commit");
	msg_v(cb, "waitUntilCompleted");
	return msg_u64(cb, "status");
}

/* Clear a 256x256 BGRA8 texture to (0.2, 0.4, 0.8, 1.0) = B 0xcc G 0x66 R 0x33 A 0xff. */
static int
test_clear(id dev, id q)
{
	id tex = new_target(dev);
	say_obj("mtl-probe: M6 clear: newTextureWithDescriptor: BGRA8Unorm 256x256 = ", tex);
	say("\n");
	if (tex == NULL) {
		say("mtl-probe: M6 clear: FAIL (no texture)\n");
		return 0;
	}
	tex_fill(tex, 0x55555555u);
	tex_read(tex);
	int fill_ok = pix[0] == 0x55555555u && pix[T_W * T_H - 1] == 0x55555555u;
	say(fill_ok ? "mtl-probe: M6 clear: replaceRegion/getBytes round trip ok\n"
		    : "mtl-probe: M6 clear: replaceRegion/getBytes round trip WRONG\n");
	struct mtl_clear_color cc = { 0.2, 0.4, 0.8, 1.0 };
	int h0 = g_handler_calls;
	uint64_t st = run_pass(q, tex, cc, NULL);
	tex_read(tex);
	uint32_t want = 0xff3366ccu, good = 0, untouched = 0;
	for (int i = 0; i < T_W * T_H; i++) {
		good += near(pix[i], want);
		untouched += pix[i] == 0x55555555u;
	}
	sayu("mtl-probe: M6 clear: status ", st);
	sayu(", completed handler calls ", (uint64_t)(g_handler_calls - h0));
	sayu(", ", good);
	sayu("/", T_W * T_H);
	sayx(" pixels ", want);
	sayu(" (+-1), untouched ", untouched);
	sayx(", pixel[0] ", pix[0]);
	int pass = fill_ok && st == MTL_CB_COMPLETED && g_handler_calls - h0 == 1 && good == T_W * T_H;
	say(pass ? ": PASS\n" : ": FAIL\n");
	msg_v(tex, "release");
	return pass;
}

/* Clear to black, then the M5 triangle (-1,-1) (0,1) (1,-1) in orange
 * (1, 0.5, 0, 1) = BGRA 0xffff8000 (boot 77: exactly 32768 pixels). */
static int
test_triangle(id dev, id q)
{
	id pd = msg_id(msg_id((id)objc_getClass("MTLRenderPipelineDescriptor"), "alloc"), "init");
	id pca = msg_id_u64(msg_id(pd, "colorAttachments"), "objectAtIndexedSubscript:", 0);
	msg_v_u64(pca, "setPixelFormat:", MTL_PF_BGRA8UNORM);
	id err = NULL;
	id pipe = ((id (*)(id, SEL, id, id *))objc_msgSend)(dev, S("newRenderPipelineStateWithDescriptor:error:"), pd, &err);
	msg_v(pd, "release");
	say_obj("mtl-probe: M6 triangle: newRenderPipelineStateWithDescriptor: (no functions: built-in M5 triangle) = ", pipe);
	say("\n");
	id tex = new_target(dev);
	if (pipe == NULL || tex == NULL) {
		say("mtl-probe: M6 triangle: FAIL (no pipeline or texture)\n");
		return 0;
	}
	tex_fill(tex, 0x55555555u);
	struct mtl_clear_color cc = { 0.0, 0.0, 0.0, 1.0 };
	uint64_t st = run_pass(q, tex, cc, pipe);
	tex_read(tex);
	uint32_t in = 0, out = 0, wrong = 0, expect_in = 0;
	for (int y = 0; y < T_H; y++) {
		for (int x = 0; x < T_W; x++) {
			/* pixel centre inside: |x + 0.5 - 128| < (y + 0.5) / 2, i.e. |2x + 1 - 256| < y + 0.5 */
			int dx = 2 * x + 1 - T_W;
			int inside = (dx < 0 ? -dx : dx) * 2 < 2 * y + 1;
			uint32_t p = pix[y * T_W + x];
			expect_in += inside;
			if (inside && near(p, 0xffff8000u)) {
				in++;
			} else if (!inside && p == 0xff000000u) {
				out++;
			} else {
				wrong++;
			}
		}
	}
	sayu("mtl-probe: M6 triangle: status ", st);
	sayu(", ", in);
	sayu("/", expect_in);
	sayx(" triangle pixels ", 0xffff8000u);
	sayu(" (+-1), ", out);
	sayu("/", (uint64_t)(T_W * T_H) - expect_in);
	sayx(" background ", 0xff000000u);
	sayu(", wrong ", wrong);
	sayx(", apex row 0 pixel[128] ", pix[128]);
	int pass = st == MTL_CB_COMPLETED && wrong == 0;
	say(pass ? ": PASS\n" : ": FAIL\n");
	msg_v(tex, "release");
	msg_v(pipe, "release");
	return pass;
}

static void
test_buffers(id dev)
{
	id b = msg_id_u64_u64(dev, "newBufferWithLength:options:", 65536, 0);
	static const uint32_t words[4] = { 0x11111111, 0x22222222, 0x33333333, 0x44444444 };
	id b2 = ((id (*)(id, SEL, const void *, uint64_t, uint64_t))objc_msgSend)(dev,
	    S("newBufferWithBytes:length:options:"), words, sizeof(words), 0);
	uint32_t *c = b ? ((uint32_t * (*)(id, SEL))objc_msgSend)(b, S("contents")) : NULL;
	uint32_t *c2 = b2 ? ((uint32_t * (*)(id, SEL))objc_msgSend)(b2, S("contents")) : NULL;
	if (c) {
		c[0] = 0xc0ffee;
	}
	sayx("mtl-probe: M6 buffers: newBufferWithLength:65536 length ", b ? msg_u64(b, "length") : 0);
	sayx(" gpuAddress ", b ? msg_u64(b, "gpuAddress") : 0);
	sayx(" contents[0] ", c ? c[0] : 0);
	sayx("; newBufferWithBytes: length ", b2 ? msg_u64(b2, "length") : 0);
	sayx(" contents[3] ", c2 ? c2[3] : 0);
	say(b && b2 && c && c2 && c2[3] == 0x44444444 && msg_u64(b, "gpuAddress") ? ": ok\n" : ": WRONG\n");
	if (b) {
		msg_v(b, "release");
	}
	if (b2) {
		msg_v(b2, "release");
	}
}

/* M6: queue, command buffer, buffers, texture, render pass clear, triangle. */
static int
m6(id dev, unsigned gpu_wait)
{
	if (!msg_b_sel(dev, "respondsToSelector:", S("oceanOpenGPUWithTimeout:"))) {
		say("mtl-probe: M6: not an OceanMTLDevice: skipped\n");
		return 0;
	}
	sayu("mtl-probe: M6: waiting for /dev/oceangpu (s) ", gpu_wait);
	say("\n");
	BOOL gpu = ((BOOL (*)(id, SEL, uint32_t))objc_msgSend)(dev, S("oceanOpenGPUWithTimeout:"), gpu_wait);
	if (!gpu) {
		say("mtl-probe: M6: no /dev/oceangpu (root, boot-arg oceangpu=5, nobody else holding it): FAIL\n");
		return 0;
	}
	test_buffers(dev);
	id q = msg_id(dev, "newCommandQueue");
	int ok = q != NULL;
	ok &= test_clear(dev, q);
	ok &= test_triangle(dev, q);
	if (q) {
		msg_v(q, "release");
	}
	say(ok ? "mtl-probe: M6 PASS\n" : "mtl-probe: M6 FAIL\n");
	return ok;
}

int mtl_probe_m8(id dev, void (*say)(const char *));
int main(int argc, char **argv);

int
main(int argc, char **argv)
{
	int direct = 1, to_stdout = 0, m6_run = 1, m8_run = 1;
	unsigned delay = 0, gpu_wait = 600;
	for (int i = 1; i < argc; i++) {
		if (streq(argv[i], "--no-direct")) {
			direct = 0;
		} else if (streq(argv[i], "--stdout")) {
			to_stdout = 1;
		} else if (streq(argv[i], "--no-m6")) {
			m6_run = 0;
		} else if (streq(argv[i], "--no-m8")) {
			m8_run = 0;
		} else if (prefix(argv[i], "--gpu-wait=")) {
			gpu_wait = 0;
			for (const char *p = argv[i] + 11; *p >= '0' && *p <= '9'; p++) {
				gpu_wait = gpu_wait * 10 + (unsigned)(*p - '0');
			}
		} else if (prefix(argv[i], "--delay=")) {
			for (const char *p = argv[i] + 8; *p >= '0' && *p <= '9'; p++) {
				delay = delay * 10 + (unsigned)(*p - '0');
			}
		}
	}
	out_fd = to_stdout ? 1 : open("/dev/console", O_WRONLY | O_NOCTTY);
	if (out_fd < 0) {
		out_fd = 1;
	}
	if (delay) {
		sayx("mtl-probe: waiting (s) ", delay);
		say("\n");
		(void)sleep(delay);
	}
	void *pool = objc_autoreleasePoolPush();
	say("mtl-probe: MTLCreateSystemDefaultDevice()\n");
	id dev = MTLCreateSystemDefaultDevice();
	say_obj("mtl-probe: system default device = ", dev);
	say("\n");
	if (dev == NULL && direct) {
		dev = direct_device();
	}
	if (dev == NULL) {
		say("mtl-probe: no device: FAILED\n");
		objc_autoreleasePoolPop(pool);
		return 1;
	}
	exercise(dev);
	int ok = 1;
	if (m6_run) {
		ok = m6(dev, gpu_wait);
	}
	if (m8_run) {
		if (!msg_b_sel(dev, "respondsToSelector:", S("oceanOpenGPUWithTimeout:"))) {
			say("mtl-probe: M8: not an OceanMTLDevice: skipped\n");
			ok = 0;
		} else if (!((BOOL (*)(id, SEL, uint32_t))objc_msgSend)(dev, S("oceanOpenGPUWithTimeout:"), m6_run ? 0 : gpu_wait)) {
			say("mtl-probe: M8: no /dev/oceangpu: FAIL\n");
			ok = 0;
		} else {
			ok &= mtl_probe_m8(dev, say);
		}
	}
	objc_autoreleasePoolPop(pool);
	return ok ? 0 : 1;
}
