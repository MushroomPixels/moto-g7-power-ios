/*
 * mtl-probe: test client for OceanMetal.bundle (milestones M6, M8, M9, M10, M11).
 *
 *   mtl-probe [--delay=SECONDS] [--no-direct] [--stdout] [--no-m6] [--no-m8] [--no-m10] [--no-m11]
 *             [--no-drawable] [--no-ca] [--no-surf] [--no-ycbcr] [--no-ca-timing] [--gpu-wait=SECONDS] [--robust]
 *             [--soak FRAMES [--soak-hang=M]]
 *
 * 1. MTLCreateSystemDefaultDevice(). With the kernel publishing
 *    MetalPluginName = OceanMetal on IOAcceleratorES this is our device.
 * 2. If that is nil (the kernel does not publish the property yet) and
 *    --no-direct is not given: dlopen the bundle from $OCEANMETAL_BUNDLE
 *    (if set) or /System/Library/Extensions/OceanMetal.bundle, do by hand what Metal's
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
 *    the M7 CPU reference; "mtl-probe: M8 PASS" or "M8 FAIL".
 * 6. M9 (with M6; docs/metal-ca-compositing.md): CoreAnimation's contract: queue SPI
 *    and command buffer handlers/status/times on a completion queue; device
 *    queries and a depth-stencil state; a 720x1520 BGRA IOSurface texture
 *    (newTextureWithDescriptor:iosurface:plane:, sRGB view) cleared by the GPU
 *    and read back through the IOSurface, then blitted into a texture; blit
 *    buffer copy/fill and generateMipmapsForTexture:. "mtl-probe: M9 PASS" or
 *    "M9 FAIL".
 * 7. M10 timing (unless --no-m10; docs/metal-m10.md): 200 command buffers of the
 *    M6 clear on a 256x256 BGRA8 target (with M6) and 200 of the M8 grad draw
 *    (with M8), each in three modes: "legacy sync" (-oceanSetLegacyCommits:YES:
 *    shadow copies, OGPU_SUBMIT inside commit), "M10 sync" (mapped memory,
 *    asynchronous submits, waitUntilCompleted after every commit) and "M10
 *    async" (commit all 200, wait for the last). One line per mode with
 *    commits/s and ms per frame; the final image must be right in every mode.
 *    "mtl-probe: M10 clear timing PASS" / "M10 grad timing PASS" or FAIL.
 * 8. M11 (unless --no-m11; mtl-probe-m11.c, docs/metal-m11.md): compute: our test
 *    kernels (m11-kernels.ll) write buffers and textures, compared on the CPU;
 *    CoreAnimation's 3 kernels make pipelines, its tile shader is refused.
 *    "mtl-probe: M11 PASS" or "M11 FAIL".
 * 9. Drawable (unless --no-drawable; mtl-probe-drawable.c, docs/metal-cametallayer.md):
 *    MTLSharedEvent / MTLEvent signals, waits and listeners on the CPU, and
 *    presentDrawable: with a fake drawable and with a CAMetalLayer created in
 *    process (no window server). "mtl-probe: drawable PASS" or "drawable FAIL".
 * 10. --robust only (it hangs the GPU on purpose; boot-arg oceanrecover=1): a
 *     command buffer with a CP_WAIT_REG_MEM that never matches (the private
 *     -oceanEncodeGPUHang:) and a clear queued behind it, then a clear after
 *     both: Error / MTLCommandBufferErrorTimeout for the first, Error for the
 *     second (the recovery's victim), both handlers run, the third Completed
 *     with every pixel right (docs/metal-m10.md "Robustness").
 *     "mtl-probe: robust PASS" or "robust FAIL".
 * 11. CA frame (unless --no-ca; mtl-probe-ca.c, docs/m9-bringup.md "Boot 94"):
 *     the global feature flag that lets CoreAnimation compile its generic
 *     pipelines, the generic pipeline itself, CoreAnimation's first-frame call
 *     sequence on a 720x1520 IOSurface (bytesPerRow 2880), a render pass into
 *     level 3 of a 10-level RGBA16Float texture, a BGR5A1Unorm target, a
 *     pass without a texture, and (unless --no-ca-timing) a timed
 *     CoreAnimation-like frame of 50 image layers into a 720x1520 IOSurface,
 *     specialised pipeline and generic fallback (encode / commit / GPU / frame
 *     ms). "mtl-probe: CA frame PASS" or "CA frame FAIL".
 * 12. SURF (with M11, unless --no-surf; mtl-probe-surf.c, docs/metal-ca-compositing.md
 *     "IOSurface planes and formats"): the IOSurfaces CoreAnimation samples for
 *     the UI and the wallpaper poster ('420f' planes as R8 + RG8, 'L008' as R8 /
 *     A8, 'LA08', 'L016', BGRA at 6144 bytes per row; strides that are not a
 *     multiple of 64 and a misaligned plane offset) filled on the CPU and
 *     sampled by m11_sample. "mtl-probe: SURF PASS" or "SURF FAIL".
 * 12b. BIGTEX (after SURF, unless --no-bigtex; mtl-probe-big.c, docs/60fps-plan.md
 *     section 7 "GPU memory", boot 131's wallpaper blocks): BGRA8 and R8 textures
 *     of 1271x1823 and 2048x2048 (IOSurfaces of our own) uploaded by
 *     replaceRegion: in tiles, copied by the GPU into new textures, new render
 *     targets cleared, every pixel read back; with the M11 library the
 *     uploaded ones sampled too (every 16 KB page); then 48 small (slab)
 *     textures replaced while their GPU copy runs. "mtl-probe: BIGTEX PASS" or
 *     "BIGTEX FAIL".
 * 13. YCBCR (after the CA frame test, unless --no-ycbcr; mtl-probe-ycbcr.c,
 *     docs/metal-ca-compositing.md 6.5): 720x1520 '420f' / '420v' IOSurfaces with
 *     the kernel's default planes, R8 + RG8 plane textures (zero-copy import),
 *     drawn through CoreAnimation's YCbCr image-layer pipeline from QuartzCore's
 *     default.metallib (TimgA2Xhfc_Iybr/A1) with BT.601 full / video and BT.709
 *     matrices into BGRA8, every pixel against a CPU reference.
 *     "mtl-probe: YCBCR PASS" or "YCBCR FAIL".
 * 13b. TILED (after YCBCR, unless --no-tiled; mtl-probe-tiled.c, docs/60fps-plan.md
 *     section 9): a 1271x1823 BGRA8 and an R8 texture drawn 4 times a frame into
 *     720x1520 through CoreAnimation's image-layer pipeline, sampled linear and from
 *     the driver's TILE5_3 copy (-oceanSetTiled:): GPU time per frame of both, every
 *     pixel tiled against linear, a CPU bilinear reference, an update while the copy
 *     is current. "mtl-probe: TILED PASS" or "TILED FAIL".
 * 14. --soak FRAMES only (mtl-probe-soak.c, docs/metal-m10.md "Long runs"): FRAMES
 *     CoreAnimation-like frames (a new IOSurface most frames, layer surfaces
 *     wrapped anew), statuses, pixels, the driver's usage counters every 1000
 *     frames (with a simulated memory warning) and at the end (imports gone,
 *     handles back); --soak-hang=M: every Mth frame hangs (oceanrecover=1).
 *     "mtl-probe: soak PASS" or "soak FAIL".
 * The exit status follows M6, M8, M9, M10, M11, the drawable, CA frame, SURF, BIGTEX, YCBCR and TILED tests (and robust, soak).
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

static size_t __attribute__((unused))
slen(const char *s)
{
	size_t n = 0;
	while (s[n]) {
		n++;
	}
	return n;
}

static int out_console;	/* 1: out_fd is /dev/console: write whole lines, reopen per line */
static char out_line[512];
static size_t out_len;

static void
out_flush(void)
{
	if (out_len == 0) {
		return;
	}
	if (out_console) {
		/*
		 * /dev/console can be revoked during boot: a descriptor opened early then
		 * loses every later write (seen in boots 85, 89, 90). Open it per line, as
		 * the bundle's om_log does.
		 */
		int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);
		if (fd >= 0) {
			(void)write(fd, out_line, out_len);
			(void)close(fd);
		}
	} else if (out_fd >= 0) {
		(void)write(out_fd, out_line, out_len);
	}
	out_len = 0;
}

static void
say(const char *s)
{
	if (!s || (out_fd < 0 && !out_console)) {
		return;
	}
	for (; *s; s++) {
		out_line[out_len++] = *s;
		if (*s == '\n' || out_len == sizeof(out_line)) {
			out_flush();
		}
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

/* The bundle executable: $OCEANMETAL_BUNDLE/OceanMetal (the dev payload sets
 * it, docs/dev-payload.md), else the fixed path under /System/Library/Extensions. */
static const char *
bundle_exe(void)
{
	static char buf[512];
	const char *dir = getenv("OCEANMETAL_BUNDLE");  /* e.g. /private/var/ocean/dev/Extensions/OceanMetal.bundle */
	size_t i = 0;
	if (dir == NULL || dir[0] != '/') {
		return BUNDLE_EXE;
	}
	for (const char *s = dir; *s && i < sizeof(buf) - 12; s++) {
		buf[i++] = *s;
	}
	for (const char *s = "/OceanMetal"; *s; s++) {
		buf[i++] = *s;
	}
	buf[i] = 0;
	return buf;
}

static id
direct_device(void)
{
	say("mtl-probe: direct: dlopen ");
	say(bundle_exe());
	say("\n");
	if (dlopen(bundle_exe(), RTLD_NOW) == NULL) {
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

/* Completion handlers run on a dispatch queue after the status changed:
 * give them up to 2 s to arrive. */
static void
wait_handlers(volatile int *counter, int want)
{
	for (int i = 0; i < 200 && *counter < want; i++) {
		(void)usleep(10000);
	}
}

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
	wait_handlers(&g_handler_calls, h0 + 1);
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

/* ------------------------------------------------------------ M9 tests (CoreAnimation's Metal contract) */

#define S_W 720
#define S_H 1520
#define MTL_PF_BGRA8UNORM_SRGB 81
#define MTL_PF_RGBA8UNORM 70

struct ns_range {
	uint64_t loc, len;
};

static volatile int g_order[8];
static volatile int g_norder;

static double msg_d(id o, const char *s) { return ((double (*)(id, SEL))objc_msgSend)(o, S(s)); }
static BOOL msg_b(id o, const char *s) { return ((BOOL (*)(id, SEL))objc_msgSend)(o, S(s)); }

/* Queue SPI, command buffer contract: handler order, status, error, times. */
static int
test_cb_contract(id dev)
{
	id q = msg_id(dev, "newCommandQueue");
	dispatch_queue_t cq = dispatch_queue_create("mtl-probe.completion", NULL);
	msg_v_u64(q, "setGPUPriority:", 1);
	msg_v_u64(q, "setBackgroundGPUPriority:", 2);
	msg_v_id(q, "setCompletionQueue:", (id)cq);
	msg_v_id(q, "setLabel:", OCEAN_CFSTR("mtl-probe.queue"));
	id cb = msg_id(q, "commandBufferWithUnretainedReferences");
	msg_v_id(cb, "setLabel:", OCEAN_CFSTR("com.apple.coreanimation.command-buffer"));
	msg_v_u64(cb, "setProtectionOptions:", 0);
	msg_v(cb, "enqueue");
	uint64_t st_enq = msg_u64(cb, "status");
	g_norder = 0;
	((void (*)(id, SEL, void (^)(id)))objc_msgSend)(cb, S("addScheduledHandler:"), ^(id b) {
		(void)b;
		g_order[g_norder++ & 7] = 1;
	});
	((void (*)(id, SEL, void (^)(id)))objc_msgSend)(cb, S("addCompletedHandler:"), ^(id b) {
		(void)b;
		g_order[g_norder++ & 7] = 2;
	});
	((void (*)(id, SEL, void (^)(id)))objc_msgSend)(cb, S("addCompletedHandler:"), ^(id b) {
		(void)b;
		g_order[g_norder++ & 7] = 3;
	});
	BOOL sub = ((BOOL (*)(id, SEL))objc_msgSend)(cb, S("commitAndWaitUntilSubmitted"));
	uint64_t st = msg_u64(cb, "status");
	msg_v(cb, "waitUntilScheduled");
	msg_v(cb, "waitUntilCompleted");
	wait_handlers(&g_norder, 3);
	double ks = msg_d(cb, "kernelStartTime"), ke = msg_d(cb, "kernelEndTime");
	double gs = msg_d(cb, "GPUStartTime"), ge = msg_d(cb, "GPUEndTime");
	id err = msg_id(cb, "error");
	int order_ok = g_norder == 3 && g_order[0] == 1 && g_order[1] == 2 && g_order[2] == 3;
	int times_ok = ks > 0 && ks <= ke && ke <= gs && gs <= ge;
	/* a handler added after completion still runs */
	((void (*)(id, SEL, void (^)(id)))objc_msgSend)(cb, S("addCompletedHandler:"), ^(id b) {
		(void)b;
		g_order[g_norder++ & 7] = 4;
	});
	wait_handlers(&g_norder, 4);
	int late_ok = g_norder == 4 && g_order[3] == 4;
	sayu("mtl-probe: M9 command buffer: enqueue status ", st_enq);
	say(", commitAndWaitUntilSubmitted ");
	say(sub ? "YES" : "NO");
	sayu(", status ", st);
	say(err ? ", error set" : ", error nil");
	say(order_ok ? ", handlers scheduled,completed,completed in order" : ", handler order WRONG");
	say(late_ok ? ", late handler ran" : ", late handler MISSING");
	say(times_ok ? ", kernel/GPU times ordered" : ", times WRONG");
	sayu(", GPU priority ", msg_u64(q, "GPUPriority"));
	int pass = st_enq == 1 && sub && (st == MTL_CB_COMPLETED || st == MTL_CB_COMPLETED - 1) && msg_u64(cb, "status") == MTL_CB_COMPLETED && err == NULL && order_ok && late_ok && times_ok &&
	    msg_u64(q, "GPUPriority") == 1;
	say(pass ? ": PASS\n" : ": FAIL\n");
	msg_v(q, "release");
	dispatch_release(cq);
	return pass;
}

/* Device answers CoreAnimation reads, depth-stencil state. */
static int
test_device_queries(id dev)
{
	id dsd = msg_id(msg_id((id)objc_getClass("MTLDepthStencilDescriptor"), "alloc"), "init");
	id dss = msg_id_id(dev, "newDepthStencilStateWithDescriptor:", dsd);
	msg_v(dsd, "release");
	uint64_t rid = msg_u64(dev, "registryID");
	uint64_t lin = msg_u64(dev, "deviceLinearReadOnlyTextureAlignmentBytes");
	uint64_t ios = msg_u64(dev, "iosurfaceReadOnlyTextureAlignmentBytes");
	BOOL ycc_r = msg_b_sel(dev, "respondsToSelector:", S("supportsYCBCRPackedFormats12"));
	BOOL ycc = msg_b(dev, "supportsYCBCRPackedFormats12");
	say_obj("mtl-probe: M9 device: newDepthStencilStateWithDescriptor: = ", dss);
	sayx(", registryID ", rid);
	sayu(", deviceLinearReadOnlyTextureAlignmentBytes ", lin);
	sayu(", iosurfaceReadOnlyTextureAlignmentBytes ", ios);
	say(", supportsYCBCRPackedFormats12 ");
	say(ycc_r ? (ycc ? "YES" : "NO") : "(not implemented)");
	/* The family answers CoreAnimation's shader set was built for: Apple1 YES (half-precision
	 * fixed_frag_lph_cph: with Apple1 NO CA asks for fixed_frag_lpf_cpf, which the shader cache does
	 * not have, and backboardd aborts: boots 140/141), Apple2..Apple9 NO. CA's native-YCbCr bit that
	 * Apple1 brings is cleared in CA's limits word instead (om_calimits.h). Plus supportsTileShaders
	 * called directly (not from CA): must answer NO and touch nothing. */
	int apple1 = msg_b_q(dev, "supportsFamily:", 1001) ? 1 : 0, apple_hi = 0;
	for (int64_t f = 1002; f <= 1009; f++) {
		apple_hi += msg_b_q(dev, "supportsFamily:", f) ? 1 : 0;
	}
	BOOL tile = msg_b(dev, "supportsTileShaders");
	say(", supportsFamily: Apple1 ");
	say(apple1 ? "YES" : "NO (expect YES)");
	sayu(", Apple2..Apple9 YES ", (uint64_t)apple_hi);
	say(", supportsTileShaders ");
	say(tile ? "YES (expect NO)" : "NO");
	int pass = dss && rid && lin == 0 && ios == 64 && ycc_r && !ycc && apple1 && apple_hi == 0 && !tile;
	say(pass ? ": PASS\n" : ": FAIL\n");
	if (dss) {
		msg_v(dss, "release");
	}
	return pass;
}

static void
dict_set_u32(id d, const char *key, uint32_t v)
{
	id n = ((id (*)(id, SEL, uint32_t))objc_msgSend)((id)objc_getClass("NSNumber"), S("numberWithUnsignedInt:"), v);
	id k = ((id (*)(id, SEL, const char *))objc_msgSend)((id)objc_getClass("NSString"), S("stringWithUTF8String:"), key);
	((void (*)(id, SEL, id, id))objc_msgSend)(d, S("setObject:forKey:"), n, k);
}

/*
 * A 720x1520 BGRA IOSurface (like backboardd's swap surfaces): texture
 * through newTextureWithDescriptor:iosurface:plane:, an sRGB view, a clear
 * to (0.2, 0.4, 0.8, 1) read back through the IOSurface's own memory, then a
 * blit of a 256x256 corner into an ordinary texture read back by getBytes:.
 */
static int
test_iosurface(id dev, id q)
{
	id props = msg_id((id)objc_getClass("NSMutableDictionary"), "dictionary");
	dict_set_u32(props, "IOSurfaceWidth", S_W);
	dict_set_u32(props, "IOSurfaceHeight", S_H);
	dict_set_u32(props, "IOSurfaceBytesPerElement", 4);
	dict_set_u32(props, "IOSurfaceBytesPerRow", 3072);
	dict_set_u32(props, "IOSurfacePixelFormat", 0x42475241u);     /* 'BGRA' */
	IOSurfaceRef s = props ? IOSurfaceCreate((CFTypeRef)props) : NULL;
	if (s == NULL) {
		say("mtl-probe: M9 IOSurface: IOSurfaceCreate 720x1520 BGRA failed: FAIL\n");
		return 0;
	}
	size_t bpr = IOSurfaceGetBytesPerRow(s);
	uint8_t *base = IOSurfaceGetBaseAddress(s);
	sayu("mtl-probe: M9 IOSurface: id ", IOSurfaceGetID(s));
	sayu(" bytesPerRow ", bpr);
	sayu(" allocSize ", IOSurfaceGetAllocSize(s));
	say("\n");
	(void)IOSurfaceLock(s, 0, NULL);
	for (size_t y = 0; y < S_H; y++) {
		uint32_t *row = (uint32_t *)(void *)(base + y * bpr);
		for (size_t x = 0; x < S_W; x++) {
			row[x] = 0x55555555u;
		}
	}
	(void)IOSurfaceUnlock(s, 0, NULL);
	id td = ((id (*)(id, SEL, uint64_t, uint64_t, uint64_t, BOOL))objc_msgSend)((id)objc_getClass("MTLTextureDescriptor"),
	    S("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"), MTL_PF_BGRA8UNORM, S_W, S_H, NO);
	msg_v_u64(td, "setUsage:", MTL_USAGE_SHADERREAD_RENDERTARGET);
	id tex = ((id (*)(id, SEL, id, IOSurfaceRef, uint64_t))objc_msgSend)(dev, S("newTextureWithDescriptor:iosurface:plane:"),
	    td, s, 0);
	id view = tex ? msg_id_u64(tex, "newTextureViewWithPixelFormat:", MTL_PF_BGRA8UNORM_SRGB) : NULL;
	say_obj("mtl-probe: M9 IOSurface: newTextureWithDescriptor:iosurface:plane: = ", tex);
	say_obj(", sRGB view ", view);
	say("\n");
	if (tex == NULL) {
		say("mtl-probe: M9 IOSurface: FAIL (no texture)\n");
		CFRelease(s);
		return 0;
	}
	int props_ok = msg_u64(tex, "width") == S_W && msg_u64(tex, "height") == S_H &&
	    (IOSurfaceRef)msg_id(tex, "iosurface") == s && msg_u64(tex, "iosurfacePlane") == 0 &&
	    view && msg_u64(view, "pixelFormat") == MTL_PF_BGRA8UNORM_SRGB;
	struct mtl_clear_color cc = { 0.2, 0.4, 0.8, 1.0 };
	uint64_t st = run_pass(q, tex, cc, NULL);
	uint32_t want = 0xff3366ccu, good = 0, untouched = 0;
	(void)IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL);
	for (size_t y = 0; y < S_H; y++) {
		const uint32_t *row = (const uint32_t *)(const void *)(base + y * bpr);
		for (size_t x = 0; x < S_W; x++) {
			good += near(row[x], want);
			untouched += row[x] == 0x55555555u;
		}
	}
	uint32_t p0 = *(const uint32_t *)(const void *)base;
	(void)IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
	sayu("mtl-probe: M9 IOSurface clear: status ", st);
	sayu(", ", good);
	sayu("/", (uint64_t)S_W * S_H);
	sayx(" surface pixels ", want);
	sayu(" (+-1), untouched ", untouched);
	sayx(", pixel[0] ", p0);
	say(props_ok ? ", width/height/iosurface/view ok" : ", texture properties WRONG");
	int pass = st == MTL_CB_COMPLETED && good == (uint32_t)S_W * S_H && props_ok;
	say(pass ? ": PASS\n" : ": FAIL\n");

	/* blit: the surface's top-left 256x256 into an ordinary texture (rendered pixels must arrive) */
	id dst = new_target(dev);
	tex_fill(dst, 0x11111111u);
	id cb = msg_id(q, "commandBuffer");
	id be = msg_id(cb, "blitCommandEncoder");
	struct mtl_origin0 {
		uint64_t x, y, z;
	} o = { 0, 0, 0 };
	struct mtl_size sz = { T_W, T_H, 1 };
	((void (*)(id, SEL, id, uint64_t, uint64_t, struct mtl_origin0, struct mtl_size, id, uint64_t, uint64_t, struct mtl_origin0))
		objc_msgSend)(be, S("copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toTexture:destinationSlice:destinationLevel:destinationOrigin:"),
	    tex, 0, 0, o, sz, dst, 0, 0, o);
	msg_v(be, "endEncoding");
	msg_v(cb, "commit");
	msg_v(cb, "waitUntilCompleted");
	uint64_t bst = msg_u64(cb, "status");
	tex_read(dst);
	uint32_t bgood = 0;
	for (int i = 0; i < T_W * T_H; i++) {
		bgood += near(pix[i], want);
	}
	sayu("mtl-probe: M9 blit texture->texture: status ", bst);
	sayu(", ", bgood);
	sayu("/", T_W * T_H);
	sayx(" pixels ", want);
	int bpass = bst == MTL_CB_COMPLETED && bgood == T_W * T_H;
	say(bpass ? ": PASS\n" : ": FAIL\n");
	msg_v(dst, "release");
	if (view) {
		msg_v(view, "release");
	}
	msg_v(tex, "release");
	CFRelease(s);
	return pass && bpass;
}

/* Blit buffer copies and fill, mipmap generation, a 2D-array slice upload. */
static int
test_blit_misc(id dev, id q)
{
	id a = msg_id_u64_u64(dev, "newBufferWithLength:options:", 4096, 0);
	id b = msg_id_u64_u64(dev, "newBufferWithLength:options:", 4096, 0);
	uint8_t *ca = a ? ((uint8_t * (*)(id, SEL))objc_msgSend)(a, S("contents")) : NULL;
	uint8_t *cbuf = b ? ((uint8_t * (*)(id, SEL))objc_msgSend)(b, S("contents")) : NULL;
	if (ca == NULL || cbuf == NULL) {
		say("mtl-probe: M9 blit buffers: FAIL (no buffers)\n");
		return 0;
	}
	for (int i = 0; i < 4096; i++) {
		ca[i] = (uint8_t)i;
	}
	/* 4x4 RGBA8 with 3 levels: level 0 left half 0x00, right half 0xff -> level 2 = 0x80 */
	id td = ((id (*)(id, SEL, uint64_t, uint64_t, uint64_t, BOOL))objc_msgSend)((id)objc_getClass("MTLTextureDescriptor"),
	    S("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"), MTL_PF_RGBA8UNORM, 4, 4, YES);
	id mt = msg_id_id(dev, "newTextureWithDescriptor:", td);
	uint64_t nlev = mt ? msg_u64(mt, "mipmapLevelCount") : 0;
	uint32_t px[16];
	for (int i = 0; i < 16; i++) {
		px[i] = (i & 3) < 2 ? 0x00000000u : 0xffffffffu;
	}
	struct mtl_region rg = { 0, 0, 0, 4, 4, 1 };
	if (mt) {
		((void (*)(id, SEL, struct mtl_region, uint64_t, const void *, uint64_t))objc_msgSend)(mt,
		    S("replaceRegion:mipmapLevel:withBytes:bytesPerRow:"), rg, 0, px, 16);
	}
	id cb = msg_id(q, "commandBuffer");
	id be = msg_id(cb, "blitCommandEncoder");
	((void (*)(id, SEL, id, uint64_t, id, uint64_t, uint64_t))objc_msgSend)(be,
	    S("copyFromBuffer:sourceOffset:toBuffer:destinationOffset:size:"), a, 16, b, 0, 1024);
	struct ns_range fr = { 2048, 16 };
	((void (*)(id, SEL, id, struct ns_range, uint8_t))objc_msgSend)(be, S("fillBuffer:range:value:"), b, fr, 0xab);
	if (mt) {
		msg_v_id(be, "generateMipmapsForTexture:", mt);
	}
	msg_v(be, "endEncoding");
	msg_v(cb, "commit");
	msg_v(cb, "waitUntilCompleted");
	uint64_t st = msg_u64(cb, "status");
	int copy_ok = cbuf[0] == 16 && cbuf[1023] == (uint8_t)(16 + 1023) && cbuf[1024] == 0 && cbuf[2048] == 0xab &&
	    cbuf[2063] == 0xab && cbuf[2064] == 0;
	uint32_t l2 = 0xdeadbeefu;
	struct mtl_region r1 = { 0, 0, 0, 1, 1, 1 };
	if (mt) {
		((void (*)(id, SEL, void *, uint64_t, struct mtl_region, uint64_t))objc_msgSend)(mt,
		    S("getBytes:bytesPerRow:fromRegion:mipmapLevel:"), &l2, 4, r1, 2);
	}
	int mip_ok = nlev == 3 && near(l2, 0x80808080u);
	sayu("mtl-probe: M9 blit buffers/mipmaps: status ", st);
	say(copy_ok ? ", copy+fill ok" : ", copy/fill WRONG");
	sayu(", mipmapLevelCount ", nlev);
	sayx(", level 2 pixel ", l2);
	int pass = st == MTL_CB_COMPLETED && copy_ok && mip_ok;
	say(pass ? ": PASS\n" : ": FAIL\n");
	msg_v(a, "release");
	msg_v(b, "release");
	if (mt) {
		msg_v(mt, "release");
	}
	return pass;
}

/* ------------------------------------------------------------ M10 timing */

extern int g_m10;               /* mtl-probe-m8.c */
void mtl_probe_m10_report(const char *what, const char *mode, uint32_t n, uint64_t ticks, int ok);

static uint64_t
ticks_ns(uint64_t t)
{
	static struct mach_timebase_info tb;
	if (tb.denom == 0) {
		(void)mach_timebase_info(&tb);
		if (tb.denom == 0) {
			tb.numer = tb.denom = 1;
		}
	}
	return t / tb.denom * tb.numer + t % tb.denom * tb.numer / tb.denom;
}

/* NS as milliseconds with 3 decimals */
static void
say_ms(uint64_t ns)
{
	uint64_t us = ns / 1000;
	char b[5] = { '.', (char)('0' + us % 1000 / 100), (char)('0' + us % 100 / 10), (char)('0' + us % 10), 0 };
	sayu("", us / 1000);
	say(b);
}

void
mtl_probe_m10_report(const char *what, const char *mode, uint32_t n, uint64_t ticks, int ok)
{
	uint64_t ns = ticks_ns(ticks);
	say("mtl-probe: M10 ");
	say(what);
	say(" ");
	say(mode);
	sayu(": ", n);
	say(" commits in ");
	say_ms(ns);
	sayu(" ms: ", ns ? (uint64_t)n * 1000000000ull / ns : 0);
	say(" commits/s, ");
	say_ms(n ? ns / n : 0);
	say(ok ? " ms per frame: ok\n" : " ms per frame: WRONG\n");
}

/* a render pass on TEX that only clears to CC (autoreleased, not committed) */
static id
clear_cb(id q, id tex, struct mtl_clear_color cc)
{
	id rpd = msg_id((id)objc_getClass("MTLRenderPassDescriptor"), "renderPassDescriptor");
	id ca = msg_id_u64(msg_id(rpd, "colorAttachments"), "objectAtIndexedSubscript:", 0);
	msg_v_id(ca, "setTexture:", tex);
	msg_v_u64(ca, "setLoadAction:", MTL_LOAD_CLEAR);
	msg_v_u64(ca, "setStoreAction:", MTL_STORE_STORE);
	((void (*)(id, SEL, struct mtl_clear_color))objc_msgSend)(ca, S("setClearColor:"), cc);
	id cb = msg_id(q, "commandBuffer");
	id enc = msg_id_id(cb, "renderCommandEncoderWithDescriptor:", rpd);
	msg_v(enc, "endEncoding");
	return cb;
}

#define M10_FRAMES 200

/* M10_FRAMES clears of a 256x256 BGRA8 texture, alternating two colours, per mode */
static int
test_m10_clear(id dev, id q)
{
	static const char *const mode[3] = { "legacy sync", "M10 sync", "M10 async" };
	BOOL can_async = msg_b_sel(dev, "respondsToSelector:", S("oceanAsyncCommits")) &&
	    ((BOOL (*)(id, SEL))objc_msgSend)(dev, S("oceanAsyncCommits"));
	struct mtl_clear_color cc[2] = { { 0.2, 0.4, 0.8, 1.0 }, { 0.8, 0.4, 0.2, 1.0 } };
	uint32_t want = 0xffcc6633u;    /* the last frame (odd): B 0x33 G 0x66 R 0xcc A 0xff */
	int ok = 1;
	for (int m = 0; m < 3; m++) {
		if (m > 0 && !can_async) {
			say("mtl-probe: M10 clear ");
			say(mode[m]);
			say(": skipped (no asynchronous commits: kernel API 1, no IB ring or no thread)\n");
			continue;
		}
		((void (*)(id, SEL, BOOL))objc_msgSend)(dev, S("oceanSetLegacyCommits:"), m == 0);
		id tex = new_target(dev);       /* made in this mode (legacy: a shadow copy) */
		if (tex == NULL) {
			say("mtl-probe: M10 clear: no texture: FAIL\n");
			ok = 0;
			break;
		}
		tex_fill(tex, 0x55555555u);
		void *pool = objc_autoreleasePoolPush();
		id warm = clear_cb(q, tex, cc[0]);
		msg_v(warm, "commit");
		msg_v(warm, "waitUntilCompleted");
		objc_autoreleasePoolPop(pool);
		id last = NULL;
		uint64_t t0 = mach_absolute_time();
		for (int f = 0; f < M10_FRAMES; f++) {
			pool = objc_autoreleasePoolPush();
			id cb = clear_cb(q, tex, cc[f & 1]);
			msg_v(cb, "commit");
			if (m < 2) {
				msg_v(cb, "waitUntilCompleted");
			}
			if (f == M10_FRAMES - 1) {
				last = objc_retain(cb);
			}
			objc_autoreleasePoolPop(pool);
		}
		msg_v(last, "waitUntilCompleted");
		uint64_t t1 = mach_absolute_time();
		uint64_t st = msg_u64(last, "status");
		objc_release(last);
		tex_read(tex);
		uint32_t good = 0;
		for (int i = 0; i < T_W * T_H; i++) {
			good += near(pix[i], want);
		}
		int pass = st == MTL_CB_COMPLETED && good == T_W * T_H;
		ok &= pass;
		mtl_probe_m10_report("clear", mode[m], M10_FRAMES, t1 - t0, pass);
		if (!pass) {
			sayu("mtl-probe: M10 clear: last status ", st);
			sayu(", ", good);
			sayu("/", T_W * T_H);
			sayx(" pixels ", want);
			sayx(", pixel[0] ", pix[0]);
			say("\n");
		}
		msg_v(tex, "release");
	}
	((void (*)(id, SEL, BOOL))objc_msgSend)(dev, S("oceanSetLegacyCommits:"), NO);
	say(ok ? "mtl-probe: M10 clear timing PASS\n" : "mtl-probe: M10 clear timing FAIL\n");
	return ok;
}

/* ---- --robust: a GPU fault in one command buffer must not wedge the next ones */

#define MTL_CB_ERROR 5
#define MTLERR_INTERNAL 1
#define MTLERR_TIMEOUT 2
#define MTLERR_ACCESSREVOKED 4

static volatile int g_robust_handlers;

/* status, -error's domain / code / description of CB; 1 if domain is MTLCommandBufferErrorDomain */
static int
say_cb_error(const char *label, id cb, uint64_t *code)
{
	uint64_t st = msg_u64(cb, "status");
	id err = msg_id(cb, "error");
	sayu(label, st);
	*code = 0;
	if (err == NULL) {
		say(", error nil");
		return 0;
	}
	char b[400];
	id dom = msg_id(err, "domain");
	int ok = dom && CFStringGetCString((CFStringRef)dom, b, sizeof(b), kCFStringEncodingUTF8) &&
	    streq(b, "MTLCommandBufferErrorDomain");
	*code = msg_u64(err, "code");
	say_str(", domain ", dom);
	sayu(" code ", *code);
	id d = msg_id(err, "localizedDescription");
	if (d && CFStringGetCString((CFStringRef)d, b, sizeof(b), kCFStringEncodingUTF8)) {
		say(" (");
		say(b);
		say(")");
	}
	return ok;
}

/* A command buffer whose only GPU work is a CP_WAIT_REG_MEM that never matches
 * (-oceanEncodeGPUHang:, private), committed with a normal clear behind it, then a
 * third clear after both finished. Needs boot-arg oceanrecover=1 (the kernel's
 * recovery aborts every unfinished submit and the GPU runs again). Expected: the hang
 * one Error with MTLCommandBufferErrorTimeout (2) within the watchdog limit, the one
 * behind it Error (aborted as the recovery's victim: Internal, 1, as Metal's
 * InnocentVictim), both completed handlers run, then the third Completed with every
 * pixel right. Without oceanrecover=1 the GPU stays hung and the third fails at once
 * with AccessRevoked (4). */
static int
test_robust(id dev, id q)
{
	if (!msg_b_sel(dev, "respondsToSelector:", S("oceanEncodeGPUHang:"))) {
		say("mtl-probe: robust: no -oceanEncodeGPUHang: (not an OceanMTLDevice): FAIL\n");
		return 0;
	}
	((void (*)(id, SEL, BOOL))objc_msgSend)(dev, S("oceanSetLegacyCommits:"), NO);
	uint32_t tmo = ((uint32_t (*)(id, SEL))objc_msgSend)(dev, S("oceanGPUTimeoutMS"));
	sayu("mtl-probe: robust: GPU timeout per command buffer (OCEANMETAL_GPU_TIMEOUT_MS) ms ", tmo);
	say("\n");
	id tex = new_target(dev);
	if (tex == NULL) {
		say("mtl-probe: robust: no texture: FAIL\n");
		return 0;
	}
	struct mtl_clear_color c1 = { 0.2, 0.4, 0.8, 1.0 }, c2 = { 0.8, 0.4, 0.2, 1.0 };
	int ok = 1;
	void *pool = objc_autoreleasePoolPush();
	id warm = clear_cb(q, tex, c1);
	msg_v(warm, "commit");
	msg_v(warm, "waitUntilCompleted");
	int warm_ok = msg_u64(warm, "status") == MTL_CB_COMPLETED;
	say(warm_ok ? "mtl-probe: robust: warm-up clear: Completed: PASS\n" : "mtl-probe: robust: warm-up clear: FAIL\n");
	ok &= warm_ok;
	objc_autoreleasePoolPop(pool);

	pool = objc_autoreleasePoolPush();
	g_robust_handlers = 0;
	id bad = objc_retain(msg_id(q, "commandBuffer"));
	BOOL enc = ((BOOL (*)(id, SEL, id))objc_msgSend)(dev, S("oceanEncodeGPUHang:"), bad);
	id victim = objc_retain(clear_cb(q, tex, c2));
	void (^h)(id) = ^(id done) {
		(void)done;
		g_robust_handlers++;
	};
	((void (*)(id, SEL, void (^)(id)))objc_msgSend)(bad, S("addCompletedHandler:"), h);
	((void (*)(id, SEL, void (^)(id)))objc_msgSend)(victim, S("addCompletedHandler:"), h);
	uint64_t t0 = mach_absolute_time();
	msg_v(bad, "commit");
	msg_v(victim, "commit");
	msg_v(bad, "waitUntilCompleted");
	uint64_t ms = ticks_ns(mach_absolute_time() - t0) / 1000000u;
	msg_v(victim, "waitUntilCompleted");
	objc_autoreleasePoolPop(pool);
	uint64_t code = 0;
	int dom = say_cb_error("mtl-probe: robust: hang command buffer: status ", bad, &code);
	sayu(", after ms ", ms);
	int pass = enc && dom && msg_u64(bad, "status") == MTL_CB_ERROR && code == MTLERR_TIMEOUT &&
	    ms <= 2ull * tmo + 3000;
	say(pass ? ": PASS\n" : ": FAIL (want status 5, MTLCommandBufferErrorDomain code 2 within 2 x timeout + 3 s)\n");
	ok &= pass;
	dom = say_cb_error("mtl-probe: robust: command buffer queued behind it: status ", victim, &code);
	pass = dom && msg_u64(victim, "status") == MTL_CB_ERROR && (code == MTLERR_INTERNAL || code == MTLERR_TIMEOUT);
	say(pass ? ": PASS\n" : ": FAIL (want status 5, aborted with it: code 1)\n");
	ok &= pass;
	wait_handlers(&g_robust_handlers, 2);
	sayu("mtl-probe: robust: completed handlers run ", (uint64_t)g_robust_handlers);
	pass = g_robust_handlers == 2;
	say(pass ? " of 2: PASS\n" : " of 2: FAIL\n");
	ok &= pass;
	objc_release(bad);
	objc_release(victim);

	/* the next command buffer must run normally (oceanrecover=1) */
	pool = objc_autoreleasePoolPush();
	tex_fill(tex, 0x55555555u);
	id next = objc_retain(clear_cb(q, tex, c1));
	msg_v(next, "commit");
	msg_v(next, "waitUntilCompleted");
	objc_autoreleasePoolPop(pool);
	tex_read(tex);
	uint32_t want = 0xff3366ccu, good = 0;
	for (int i = 0; i < T_W * T_H; i++) {
		good += near(pix[i], want);
	}
	uint64_t st = msg_u64(next, "status");
	if (st == MTL_CB_COMPLETED) {
		sayu("mtl-probe: robust: next command buffer: status ", st);
	} else {
		(void)say_cb_error("mtl-probe: robust: next command buffer: status ", next, &code);
	}
	sayu(", ", good);
	sayu("/", T_W * T_H);
	sayx(" pixels ", want);
	pass = st == MTL_CB_COMPLETED && good == T_W * T_H;
	say(pass ? ": PASS\n" : st == MTL_CB_ERROR && code == MTLERR_ACCESSREVOKED
			      ? ": FAIL (the GPU stayed hung: boot with oceanrecover=1)\n" : ": FAIL\n");
	ok &= pass;
	objc_release(next);
	msg_v(tex, "release");
	say(ok ? "mtl-probe: robust PASS\n" : "mtl-probe: robust FAIL\n");
	return ok;
}

static int
m9(id dev, id q)
{
	int ok = test_cb_contract(dev);
	ok &= test_device_queries(dev);
	ok &= test_iosurface(dev, q);
	ok &= test_blit_misc(dev, q);
	say(ok ? "mtl-probe: M9 PASS\n" : "mtl-probe: M9 FAIL\n");
	return ok;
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
	say(ok ? "mtl-probe: M6 PASS\n" : "mtl-probe: M6 FAIL\n");
	if (q) {
		ok &= m9(dev, q);
		if (g_m10) {
			ok &= test_m10_clear(dev, q);
		}
		msg_v(q, "release");
	}
	return ok;
}

int mtl_probe_m8(id dev, void (*say)(const char *));
int mtl_probe_m11(id dev, void (*say)(const char *));
int mtl_probe_tile(id dev, void (*say)(const char *));
int mtl_probe_drawable(id dev, int gpu, void (*say)(const char *));
int mtl_probe_ca(id dev, void (*say)(const char *));
int mtl_probe_surf(id dev, void (*say)(const char *));
int mtl_probe_big(id dev, void (*say)(const char *));
int mtl_probe_tiled(id dev, void (*say)(const char *));
int mtl_probe_ycbcr(id dev, void (*say)(const char *));
int mtl_probe_soak(id dev, uint64_t frames, uint32_t hang_every, void (*say)(const char *));
extern int g_ca_timing;         /* mtl-probe-ca.c */
int main(int argc, char **argv);

/* the test's own autorelease pool: drained right after it, with a line, so an object a test left
 * over-released crashes here (boots 100-103: in main's final pool pop, after the CA frame test) and
 * the last "objects released" line names the test before it */
static void
test_pool_pop(void *pool, const char *name)
{
	objc_autoreleasePoolPop(pool);
	say("mtl-probe: ");
	say(name);
	say(": test objects released\n");
}

int
main(int argc, char **argv)
{
	int direct = 1, to_stdout = 0, m6_run = 1, m8_run = 1, m11_run = 1, drawable_run = 1, ca_run = 1, surf_run = 1, big_run = 1, ycbcr_run = 1, tiled_run = 1,
	    robust_run = 0;
	unsigned delay = 0, gpu_wait = 600;
	uint64_t soak = 0;
	uint32_t soak_hang = 0;
	for (int i = 1; i < argc; i++) {
		if (streq(argv[i], "--no-direct")) {
			direct = 0;
		} else if (streq(argv[i], "--stdout")) {
			to_stdout = 1;
		} else if (streq(argv[i], "--no-m6")) {
			m6_run = 0;
		} else if (streq(argv[i], "--no-m8")) {
			m8_run = 0;
		} else if (streq(argv[i], "--no-m10")) {
			g_m10 = 0;
		} else if (streq(argv[i], "--no-m11")) {
			m11_run = 0;
		} else if (streq(argv[i], "--no-drawable")) {
			drawable_run = 0;
		} else if (streq(argv[i], "--no-ca")) {
			ca_run = 0;
		} else if (streq(argv[i], "--no-surf")) {
			surf_run = 0;
		} else if (streq(argv[i], "--no-bigtex")) {
			big_run = 0;
		} else if (streq(argv[i], "--no-ycbcr")) {
			ycbcr_run = 0;
		} else if (streq(argv[i], "--no-tiled")) {
			tiled_run = 0;
		} else if (streq(argv[i], "--no-ca-timing")) {
			g_ca_timing = 0;
		} else if (streq(argv[i], "--robust")) {
			robust_run = 1;
		} else if (streq(argv[i], "--soak") && i + 1 < argc) {
			for (const char *p = argv[++i]; *p >= '0' && *p <= '9' && soak < 100000000000ull; p++) {
				soak = soak * 10 + (uint64_t)(*p - '0');
			}
		} else if (prefix(argv[i], "--soak-hang=")) {
			for (const char *p = argv[i] + 12; *p >= '0' && *p <= '9' && soak_hang < 100000000u; p++) {
				soak_hang = soak_hang * 10 + (uint32_t)(*p - '0');
			}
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
	out_console = !to_stdout && out_fd >= 0;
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
		{ void *tp = objc_autoreleasePoolPush(); ok = m6(dev, gpu_wait); test_pool_pop(tp, "M6"); }
	}
	if (m8_run) {
		if (!msg_b_sel(dev, "respondsToSelector:", S("oceanOpenGPUWithTimeout:"))) {
			say("mtl-probe: M8: not an OceanMTLDevice: skipped\n");
			ok = 0;
		} else if (!((BOOL (*)(id, SEL, uint32_t))objc_msgSend)(dev, S("oceanOpenGPUWithTimeout:"), m6_run ? 0 : gpu_wait)) {
			say("mtl-probe: M8: no /dev/oceangpu: FAIL\n");
			ok = 0;
		} else {
			{ void *tp = objc_autoreleasePoolPush(); ok &= mtl_probe_m8(dev, say); test_pool_pop(tp, "M8"); }
		}
	}
	if (m11_run) {
		if (!msg_b_sel(dev, "respondsToSelector:", S("oceanOpenGPUWithTimeout:"))) {
			say("mtl-probe: M11: not an OceanMTLDevice: skipped\n");
			ok = 0;
		} else if (!((BOOL (*)(id, SEL, uint32_t))objc_msgSend)(dev, S("oceanOpenGPUWithTimeout:"),
		    m6_run || m8_run ? 0 : gpu_wait)) {
			say("mtl-probe: M11: no /dev/oceangpu: FAIL\n");
			ok = 0;
		} else {
			{ void *tp = objc_autoreleasePoolPush(); ok &= mtl_probe_m11(dev, say); test_pool_pop(tp, "M11"); }
			{ void *tp = objc_autoreleasePoolPush(); ok &= mtl_probe_tile(dev, say);     /* mtl-probe-tile.c */ test_pool_pop(tp, "tile"); }
			if (surf_run) {
				{ void *tp = objc_autoreleasePoolPush(); ok &= mtl_probe_surf(dev, say); /* mtl-probe-surf.c: needs the M11 library */ test_pool_pop(tp, "SURF"); }
			}
			if (big_run) {
				{ void *tp = objc_autoreleasePoolPush(); ok &= mtl_probe_big(dev, say); /* mtl-probe-big.c */ test_pool_pop(tp, "BIGTEX"); }
			}
		}
	}
	if (drawable_run) {
		int own = msg_b_sel(dev, "respondsToSelector:", S("oceanOpenGPUWithTimeout:"));
		int gpu = own && ((BOOL (*)(id, SEL, uint32_t))objc_msgSend)(dev, S("oceanOpenGPUWithTimeout:"),
		    m6_run || m8_run || m11_run ? 0 : gpu_wait);
		{ void *tp = objc_autoreleasePoolPush(); ok &= mtl_probe_drawable(dev, gpu, say); test_pool_pop(tp, "drawable"); }
	}
	if (ca_run) {
		if (!msg_b_sel(dev, "respondsToSelector:", S("oceanOpenGPUWithTimeout:"))) {
			say("mtl-probe: CA frame: not an OceanMTLDevice: skipped\n");
			ok = 0;
		} else if (!((BOOL (*)(id, SEL, uint32_t))objc_msgSend)(dev, S("oceanOpenGPUWithTimeout:"),
		    m6_run || m8_run || m11_run ? 0 : gpu_wait)) {
			say("mtl-probe: CA frame: no /dev/oceangpu: FAIL\n");
			ok = 0;
		} else {
			{ void *tp = objc_autoreleasePoolPush(); ok &= mtl_probe_ca(dev, say);   /* mtl-probe-ca.c: boot 94's first frame */ test_pool_pop(tp, "CA frame"); }
			if (ycbcr_run) {
				{ void *tp = objc_autoreleasePoolPush(); ok &= mtl_probe_ycbcr(dev, say); /* mtl-probe-ycbcr.c */ test_pool_pop(tp, "YCBCR"); }
			}
			if (tiled_run) {
				{ void *tp = objc_autoreleasePoolPush(); ok &= mtl_probe_tiled(dev, say); /* mtl-probe-tiled.c */ test_pool_pop(tp, "TILED"); }
			}
		}
	}
	if (robust_run) {
		if (!msg_b_sel(dev, "respondsToSelector:", S("oceanOpenGPUWithTimeout:"))) {
			say("mtl-probe: robust: not an OceanMTLDevice: FAIL\n");
			ok = 0;
		} else if (!((BOOL (*)(id, SEL, uint32_t))objc_msgSend)(dev, S("oceanOpenGPUWithTimeout:"),
		    m6_run || m8_run || m11_run ? 0 : gpu_wait)) {
			say("mtl-probe: robust: no /dev/oceangpu: FAIL\n");
			ok = 0;
		} else {
			id q = msg_id(dev, "newCommandQueue");
			ok &= q != NULL && test_robust(dev, q);
			if (q) {
				msg_v(q, "release");
			}
		}
	}
	if (soak) {
		if (!msg_b_sel(dev, "respondsToSelector:", S("oceanOpenGPUWithTimeout:"))) {
			say("mtl-probe: soak: not an OceanMTLDevice: FAIL\n");
			ok = 0;
		} else if (!((BOOL (*)(id, SEL, uint32_t))objc_msgSend)(dev, S("oceanOpenGPUWithTimeout:"),
		    m6_run || m8_run || m11_run ? 0 : gpu_wait)) {
			say("mtl-probe: soak: no /dev/oceangpu: FAIL\n");
			ok = 0;
		} else {
			ok &= mtl_probe_soak(dev, soak, soak_hang, say);        /* mtl-probe-soak.c */
		}
	}
	objc_autoreleasePoolPop(pool);
	return ok ? 0 : 1;
}
