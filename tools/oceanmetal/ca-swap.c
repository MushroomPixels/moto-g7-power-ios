/*
 * ca-swap: backboardd's GPU display path, end to end, as a standalone test
 * (docs/metal-ca-compositing.md "Suggested order on the phone", step 1;
 * run instructions and expected output: docs/ca-swap-test.md).
 *
 *   ca-swap [--frames=N] [--buffers=2|3] [--sync|--fence] [--m5] [--ignore-hold]
 *           [--pause-backboardd] [--gate] [--delay=S] [--gpu-wait=S] [--interval-ms=N]
 *           [--quiet] [--stdout]
 *
 * 1. Two (--buffers=3: three) 720x1520 'BGRA' IOSurfaces made like
 *    backboardd's swap surfaces (3072 bytes per row, 4,669,440 bytes,
 *    memory region PurpleGfxMem; boot logs show its ids 2 and 3 so).
 * 2. MTLCreateSystemDefaultDevice() (OceanMetal; this program sets
 *    OCEANMETAL_ALLPROCS=1 for itself, since the bundle only registers its
 *    device in mtl-probe otherwise), -[OceanMTLDevice oceanOpenGPUWithTimeout:],
 *    then one texture per surface through newTextureWithDescriptor:iosurface:plane:.
 *    Each frame renders into the next surface: a render pass that clears to
 *    an animated colour and draws CoreAnimation's gradient pipeline (QuartzCore's
 *    pipelinelib functions 3 + 4, as mtl-probe's M8 test) as a 200x200 quad
 *    moving across the screen. If that pipeline cannot be built (no shader
 *    cache in the bundle), or with --m5, the built-in M5 triangle instead.
 * 3. Presents each frame as backboardd does: IOMobileFramebufferGetMainDisplay,
 *    SwapBegin (our framebuffer user client's selector 4), SwapSetLayer (layer
 *    0, the whole surface), SwapEnd (selector 5, the 0x46c record) and SwapWait
 *    (selector 6, a no-op in our kernel).
 *      --sync (default): waitUntilCompleted before SwapEnd. Correct with every
 *        driver/kernel combination, including the driver's copy fallback for
 *        surfaces the kernel cannot import.
 *      --fence: SwapEnd right after commit, as CoreAnimation does
 *        (commitAndWaitUntilSubmitted, then SwapEnd, no completion wait): the
 *        kernel's K3 fence (patch 2084) must hold SwapEnd until the GPU wrote the
 *        surface. Whether it did is measured per frame (see "fence" below).
 *    Before rendering into a surface again, the program waits for its previous
 *    command buffer and (unless --ignore-hold) for the display to let go of it
 *    (IOSurfaceIsInUse, the hold SweetFramebuffer keeps on a shown surface),
 *    as CoreAnimation does before it reuses a buffer.
 * 4. Prints one line per frame (unless --quiet) and a summary: render ms
 *    (encode, commit, completion wait), GPU ms (driver GPUStartTime..GPUEndTime),
 *    swap ms (SwapBegin..SwapEnd) and SwapWait ms, hold wait ms, frames per
 *    second over all frames (default 300). "fence" per frame, from this
 *    program's own clocks (the kernel logs its first 8 waits itself):
 *      "-"        --sync: the GPU had finished before SwapEnd (nothing to wait for);
 *      idle       --fence, but the command buffer had completed before SwapBegin;
 *      waited     the GPU was busy at SwapBegin and finished before SwapEnd returned:
 *                 the kernel held SwapEnd for it;
 *      NOT waited the GPU finished more than 2 ms after SwapEnd returned: the
 *                 kernel showed a surface the GPU was still writing (a driver that
 *                 submits with SUBMIT_ASYNC instead of SUBMIT2 never arms the fence).
 *
 * It must not fight backboardd: it presents nothing unless started by hand
 * or, with --gate, only when kern.bootargs has oceancaswap=1 (2: also
 * --pause-backboardd). --pause-backboardd SIGSTOPs backboardd for the frame
 * loop only and SIGCONTs it afterwards; a forked guardian process also sends
 * SIGCONT when this program dies for any reason. Without it, backboardd's own
 * (rare) swaps replace a frame now and then. Needs root (/dev/oceangpu).
 *
 * Output: /dev/console (or stdout with --stdout). Freestanding (no SDK):
 * prototypes in runtime.h and below, stubs in tbd/; every import checked
 * against the 20H392 dyld cache (check.sh).
 *
 * SPDX-License-Identifier: MIT
 */
#include "runtime.h"

#define BUNDLE_EXE "/System/Library/Extensions/OceanMetal.bundle/OceanMetal"
#define QC_PIPELINELIB "/System/Library/Frameworks/QuartzCore.framework/default.pipelinelib/functions"

/* ---- more of libSystem (all in the 20H392 cache: libsystem_c / libsystem_kernel) */
int snprintf(char *buf, size_t n, const char *fmt, ...);
int setenv(const char *name, const char *value, int overwrite);
int execv(const char *path, char *const argv[]);
int fork(void);
int pipe(int fds[2]);
int kill(int pid, int sig);
void _exit(int status) __attribute__((noreturn));
ssize_t read(int fd, void *buf, size_t n);
int64_t lseek(int fd, int64_t off, int whence);
int proc_listallpids(void *buffer, int buffersize);
int proc_name(int pid, void *buffer, uint32_t buffersize);
int getuid(void);
#define SIGSTOP 17
#define SIGCONT 19
typedef id dispatch_data_t;
dispatch_data_t dispatch_data_create(const void *buffer, size_t size, id queue, void *destructor);

/* ---- IOSurface.framework */
BOOL IOSurfaceIsInUse(IOSurfaceRef s);

/* ---- IOMobileFramebuffer.framework (private). Argument registers checked against the
 * 20H392 implementations: SwapBegin -> sel 4 (1 scalar out), SwapSetLayer (layer < 4, the
 * surface's id at record +0x54 + 4 * layer, rects in d0-d7), SwapEnd -> sel 5 with the 0x46c
 * record, SwapWait -> sel 6 with (token, timeout, 0), GetDisplaySize -> sel 8 as doubles. */
typedef struct __IOMobileFramebuffer *IOMobileFramebufferRef;
struct cg_rect {
	double x, y, w, h;
};
struct cg_size {
	double w, h;
};
kern_return_t IOMobileFramebufferGetMainDisplay(IOMobileFramebufferRef *fb);
kern_return_t IOMobileFramebufferGetDisplaySize(IOMobileFramebufferRef fb, struct cg_size *size);
kern_return_t IOMobileFramebufferSwapBegin(IOMobileFramebufferRef fb, int *token);
kern_return_t IOMobileFramebufferSwapSetLayer(IOMobileFramebufferRef fb, int layer, IOSurfaceRef surface,
    struct cg_rect src, struct cg_rect dst, int flags);
kern_return_t IOMobileFramebufferSwapEnd(IOMobileFramebufferRef fb);
kern_return_t IOMobileFramebufferSwapWait(IOMobileFramebufferRef fb, int token, int timeout);

/* ------------------------------------------------------------ output */

static int out_fd = -1;
static int g_quiet;

static size_t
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

#define SAYF(...) do { char sb_[512]; (void)snprintf(sb_, sizeof(sb_), __VA_ARGS__); say(sb_); } while (0)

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

static unsigned
num(const char *p)
{
	unsigned v = 0;
	for (; *p >= '0' && *p <= '9'; p++) {
		v = v * 10 + (unsigned)(*p - '0');
	}
	return v;
}

/* ------------------------------------------------------------ time */

static struct mach_timebase_info g_tb;

static uint64_t
ticks_ns(uint64_t t)
{
	return t * g_tb.numer / g_tb.denom;
}

static double
ms(uint64_t ticks)
{
	return (double)ticks_ns(ticks) / 1e6;
}

/* the host seconds the driver reports GPUStartTime / GPUEndTime in (cmdbuf.c host_seconds) */
static double
host_s(uint64_t t)
{
	return (double)t * (double)g_tb.numer / (double)g_tb.denom * 1e-9;
}

/* ------------------------------------------------------------ objc */

static SEL S(const char *n) { return sel_registerName(n); }
static id msg_id(id o, const char *s) { return ((id (*)(id, SEL))objc_msgSend)(o, S(s)); }
static uint64_t msg_u64(id o, const char *s) { return ((uint64_t (*)(id, SEL))objc_msgSend)(o, S(s)); }
static double msg_d(id o, const char *s) { return ((double (*)(id, SEL))objc_msgSend)(o, S(s)); }
static void msg_v(id o, const char *s) { ((void (*)(id, SEL))objc_msgSend)(o, S(s)); }
static void msg_v_id(id o, const char *s, id a) { ((void (*)(id, SEL, id))objc_msgSend)(o, S(s), a); }
static void msg_v_u64(id o, const char *s, uint64_t a) { ((void (*)(id, SEL, uint64_t))objc_msgSend)(o, S(s), a); }
static id msg_id_id(id o, const char *s, id a) { return ((id (*)(id, SEL, id))objc_msgSend)(o, S(s), a); }
static id msg_id_u64(id o, const char *s, uint64_t a) { return ((id (*)(id, SEL, uint64_t))objc_msgSend)(o, S(s), a); }
static id msg_id_u32(id o, const char *s, uint32_t a) { return ((id (*)(id, SEL, uint32_t))objc_msgSend)(o, S(s), a); }
static BOOL msg_b_sel(id o, const char *s, SEL a) { return ((BOOL (*)(id, SEL, SEL))objc_msgSend)(o, S(s), a); }
static id msg_id_id_err(id o, const char *s, id a, id *e) { return ((id (*)(id, SEL, id, id *))objc_msgSend)(o, S(s), a, e); }
static void msg_v_ptr_u64_u64(id o, const char *s, const void *a, uint64_t b, uint64_t c)
{
	((void (*)(id, SEL, const void *, uint64_t, uint64_t))objc_msgSend)(o, S(s), a, b, c);
}

static const char *
cls_name(id o)
{
	return o ? class_getName(object_getClass(o)) : "nil";
}

static void
say_err(id err)
{
	char b[300];
	id d = err ? msg_id(err, "localizedDescription") : NULL;
	if (d && CFStringGetCString((CFStringRef)d, b, sizeof(b), kCFStringEncodingUTF8)) {
		say(" (error: ");
		say(b);
		say(")");
	}
}

/* ------------------------------------------------------------ Metal constants */

#define MTL_PF_BGRA8UNORM 80
#define MTL_USAGE_SHADERREAD_RENDERTARGET 0x5
#define MTL_LOAD_CLEAR 2
#define MTL_STORE_STORE 1
#define MTL_PRIM_TRIANGLE 3
#define MTL_CB_COMPLETED 4
#define MTL_CB_ERROR 5

struct mtl_clear_color {
	double r, g, b, a;
};
struct mtl_viewport {
	double x, y, w, h, znear, zfar;
};

/* ------------------------------------------------------------ the device */

static const char *
bundle_exe(void)
{
	static char buf[512];
	const char *dir = getenv("OCEANMETAL_BUNDLE");
	if (dir == NULL || dir[0] != '/') {
		return BUNDLE_EXE;
	}
	(void)snprintf(buf, sizeof(buf), "%s/OceanMetal", dir);
	return buf;
}

/* as mtl-probe: what MTLRegisterDevices does, when Metal itself finds no device */
static id
direct_device(void)
{
	SAYF("ca-swap: direct: dlopen %s\n", bundle_exe());
	if (dlopen(bundle_exe(), RTLD_NOW) == NULL) {
		SAYF("ca-swap: dlopen failed: %s\n", dlerror());
		return NULL;
	}
	Class cls = objc_getClass("OceanMTLDevice");
	if (cls == NULL) {
		say("ca-swap: no class OceanMTLDevice after dlopen (bundle loaded without OCEANMETAL_ALLPROCS=1?)\n");
		return NULL;
	}
	io_service_t svc = IOServiceGetMatchingService(0, IOServiceMatching("IOAcceleratorES"));
	id dev = msg_id_u32(msg_id((id)cls, "alloc"), "initWithAcceleratorPort:", svc);
	if (svc) {
		(void)IOObjectRelease(svc);
	}
	if (dev == NULL) {
		return NULL;
	}
	MTLAddDevice(dev);
	id again = MTLCreateSystemDefaultDevice();
	SAYF("ca-swap: direct: MTLAddDevice; MTLCreateSystemDefaultDevice() now %s\n", again == dev ? "our device" : "NOT our device");
	return dev;
}

/* ------------------------------------------------------------ surfaces */

#define SURF_W 720
#define SURF_H 1520
#define SURF_BPR 3072
#define SURF_ALLOC (SURF_BPR * SURF_H)          /* 4,669,440 */
#define FOURCC_BGRA 0x42475241u

static id
nsnum(uint32_t v)
{
	return ((id (*)(id, SEL, uint32_t))objc_msgSend)((id)objc_getClass("NSNumber"), S("numberWithUnsignedInt:"), v);
}

static id
nsstr(const char *s)
{
	return ((id (*)(id, SEL, const char *))objc_msgSend)((id)objc_getClass("NSString"), S("stringWithUTF8String:"), s);
}

static void
dict_set(id d, const char *key, id v)
{
	((void (*)(id, SEL, id, id))objc_msgSend)(d, S("setObject:forKey:"), v, nsstr(key));
}

/* A swap surface as backboardd's (CA::WindowServer::IOSurface::allocate_iosurface ->
 * CAIOSurfaceCreate): 720x1520 BGRA, 4 bytes per element, 3072 bytes per row, no
 * compression, memory region "PurpleGfxMem" (SweetSurface ignores the region). */
static IOSurfaceRef
new_surface(void)
{
	id props = msg_id((id)objc_getClass("NSMutableDictionary"), "dictionary");
	if (props == NULL) {
		return NULL;
	}
	dict_set(props, "IOSurfaceWidth", nsnum(SURF_W));
	dict_set(props, "IOSurfaceHeight", nsnum(SURF_H));
	dict_set(props, "IOSurfaceBytesPerElement", nsnum(4));
	dict_set(props, "IOSurfaceBytesPerRow", nsnum(SURF_BPR));
	dict_set(props, "IOSurfaceAllocSize", nsnum(SURF_ALLOC));
	dict_set(props, "IOSurfacePixelFormat", nsnum(FOURCC_BGRA));
	dict_set(props, "IOSurfaceMemoryRegion", nsstr("PurpleGfxMem"));
	return IOSurfaceCreate((CFTypeRef)props);
}

static id
surface_texture(id dev, IOSurfaceRef s)
{
	id td = ((id (*)(id, SEL, uint64_t, uint64_t, uint64_t, BOOL))objc_msgSend)((id)objc_getClass("MTLTextureDescriptor"),
	    S("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"), MTL_PF_BGRA8UNORM, SURF_W, SURF_H, NO);
	msg_v_u64(td, "setUsage:", MTL_USAGE_SHADERREAD_RENDERTARGET);  /* CoreAnimation's 5 */
	return ((id (*)(id, SEL, id, IOSurfaceRef, uint64_t))objc_msgSend)(dev, S("newTextureWithDescriptor:iosurface:plane:"), td, s, 0);
}

/* ------------------------------------------------------------ pipelines */

static uint8_t *
slurp(const char *path, size_t *len)
{
	int fd = open(path, 0);
	if (fd < 0) {
		return NULL;
	}
	int64_t sz = lseek(fd, 0, 2);
	uint8_t *b = sz > 0 && lseek(fd, 0, 0) == 0 ? malloc((size_t)sz) : NULL;
	size_t got = 0;
	while (b && got < (size_t)sz) {
		ssize_t r = read(fd, b + got, (size_t)sz - got);
		if (r <= 0) {
			free(b);
			b = NULL;
			break;
		}
		got += (size_t)r;
	}
	(void)close(fd);
	*len = got;
	return b;
}

static uint64_t
rd64(const uint8_t *p)
{
	uint64_t v = 0;
	for (int i = 7; i >= 0; i--) {
		v = v << 8 | p[i];
	}
	return v;
}

/* the INDEXth metallib of the LPPM container (as mtl-probe-m8.c) */
static int
lppm_lib(const uint8_t *b, size_t n, unsigned index, const uint8_t **lib, size_t *size)
{
	if (n < 0x30 || b[0] != 'L' || b[1] != 'P' || b[2] != 'P' || b[3] != 'M') {
		return 0;
	}
	uint64_t o = rd64(b + 0x20);
	for (unsigned i = 0;; i++) {
		if (o + 0x58 > n || b[o] != 'M' || b[o + 1] != 'T' || b[o + 2] != 'L' || b[o + 3] != 'B') {
			return 0;
		}
		uint64_t sz = rd64(b + o + 0x10);
		if (sz < 0x58 || sz > n - o) {
			return 0;
		}
		if (i == index) {
			*lib = b + o;
			*size = (size_t)sz;
			return 1;
		}
		o += sz;
	}
}

static id
fn_from_pl(id dev, const uint8_t *pl, size_t pln, unsigned index, const char *name)
{
	const uint8_t *lb;
	size_t ln;
	if (!lppm_lib(pl, pln, index, &lb, &ln)) {
		return NULL;
	}
	dispatch_data_t data = dispatch_data_create(lb, ln, NULL, NULL);       /* default destructor: copies */
	id err = NULL;
	id lib = msg_id_id_err(dev, "newLibraryWithData:error:", data, &err);
	if (data) {
		objc_release(data);
	}
	id fn = lib ? msg_id_id(lib, "newFunctionWithName:", nsstr(name)) : NULL;
	if (lib) {
		objc_release(lib);
	}
	return fn;
}

/* CoreAnimation's gradient pipeline (M7/M8 "grad": fixed_vert_lph_spc + fixed_frag_lph_cph from
 * pipelinelib functions 3 and 4) for a BGRA8Unorm target: attribute 0 Float4 position, 3
 * UChar4Normalized colour, stride 20. nil when the functions or the driver's shader cache are missing. */
struct vtx {
	float pos[4];
	uint8_t color[4];
};
_Static_assert(sizeof(struct vtx) == 20, "grad stride");

static id
grad_pipeline(id dev)
{
	size_t pln = 0;
	uint8_t *pl = slurp(QC_PIPELINELIB, &pln);
	if (pl == NULL) {
		say("ca-swap: cannot read " QC_PIPELINELIB "\n");
		return NULL;
	}
	id vf = fn_from_pl(dev, pl, pln, 3, "fixed_vert_lph_spc");
	id ff = fn_from_pl(dev, pl, pln, 4, "fixed_frag_lph_cph");
	free(pl);
	if (vf == NULL || ff == NULL) {
		SAYF("ca-swap: grad functions: vertex %s, fragment %s\n", vf ? "ok" : "nil", ff ? "ok" : "nil");
		if (vf) {
			objc_release(vf);
		}
		if (ff) {
			objc_release(ff);
		}
		return NULL;
	}
	id pd = msg_id(msg_id((id)objc_getClass("MTLRenderPipelineDescriptor"), "alloc"), "init");
	msg_v_id(pd, "setVertexFunction:", vf);
	msg_v_id(pd, "setFragmentFunction:", ff);
	msg_v_u64(msg_id_u64(msg_id(pd, "colorAttachments"), "objectAtIndexedSubscript:", 0), "setPixelFormat:", MTL_PF_BGRA8UNORM);
	id vd = msg_id((id)objc_getClass("MTLVertexDescriptor"), "vertexDescriptor");
	id as = msg_id(vd, "attributes");
	static const struct {
		uint64_t index, format, offset;
	} at[2] = { { 0, 31 /* Float4 */, 0 }, { 3, 9 /* UChar4Normalized */, 16 } };
	for (int i = 0; i < 2; i++) {
		id a = msg_id_u64(as, "objectAtIndexedSubscript:", at[i].index);
		msg_v_u64(a, "setFormat:", at[i].format);
		msg_v_u64(a, "setOffset:", at[i].offset);
		msg_v_u64(a, "setBufferIndex:", 0);
	}
	id l0 = msg_id_u64(msg_id(vd, "layouts"), "objectAtIndexedSubscript:", 0);
	msg_v_u64(l0, "setStride:", sizeof(struct vtx));
	msg_v_u64(l0, "setStepFunction:", 1);
	msg_v_u64(l0, "setStepRate:", 1);
	msg_v_id(pd, "setVertexDescriptor:", vd);
	id err = NULL;
	id ps = msg_id_id_err(dev, "newRenderPipelineStateWithDescriptor:error:", pd, &err);
	msg_v(pd, "release");
	objc_release(vf);
	objc_release(ff);
	say("ca-swap: CoreAnimation grad pipeline (BGRA8Unorm): ");
	say(ps ? "ok" : "nil");
	say_err(err);
	say("\n");
	return ps;
}

/* the built-in M5 triangle (newRenderPipelineStateWithDescriptor: without functions) */
static id
m5_pipeline(id dev)
{
	id pd = msg_id(msg_id((id)objc_getClass("MTLRenderPipelineDescriptor"), "alloc"), "init");
	msg_v_u64(msg_id_u64(msg_id(pd, "colorAttachments"), "objectAtIndexedSubscript:", 0), "setPixelFormat:", MTL_PF_BGRA8UNORM);
	id err = NULL;
	id ps = ((id (*)(id, SEL, id, id *))objc_msgSend)(dev, S("newRenderPipelineStateWithDescriptor:error:"), pd, &err);
	msg_v(pd, "release");
	return ps;
}

/* ------------------------------------------------------------ one frame */

#define QUAD 200

/* a hue wheel in 768 steps: the clear colour of frame I */
static struct mtl_clear_color
frame_color(unsigned i)
{
	unsigned p = (i * 6) % 768, t = p % 256;
	double a = t / 255.0, b = 1.0 - a, lo = 0.15;
	struct mtl_clear_color c = { lo, lo, lo, 1.0 };
	if (p < 256) {
		c.r = b, c.g = a;
	} else if (p < 512) {
		c.g = b, c.b = a;
	} else {
		c.b = b, c.r = a;
	}
	c.r = lo + c.r * (0.85 - lo), c.g = lo + c.g * (0.85 - lo), c.b = lo + c.b * (0.85 - lo);
	return c;
}

static unsigned
bounce(unsigned t, unsigned range)
{
	unsigned p = t % (2 * range);
	return p < range ? p : 2 * range - p;
}

/* The clear colour the first frame must leave outside the quad, in BGRA8 (as a little-endian word). */
static uint32_t
expect_bgra(struct mtl_clear_color c)
{
	uint32_t r = (uint32_t)(c.r * 255.0 + 0.5), g = (uint32_t)(c.g * 255.0 + 0.5), b = (uint32_t)(c.b * 255.0 + 0.5);
	return 0xff000000u | r << 16 | g << 8 | b;
}

/* encode frame I into TEX; returns the command buffer (autoreleased, not committed) */
static id
encode_frame(id q, id tex, id pipe, int grad, unsigned i)
{
	id rpd = msg_id((id)objc_getClass("MTLRenderPassDescriptor"), "renderPassDescriptor");
	id ca = msg_id_u64(msg_id(rpd, "colorAttachments"), "objectAtIndexedSubscript:", 0);
	msg_v_id(ca, "setTexture:", tex);
	msg_v_u64(ca, "setLoadAction:", MTL_LOAD_CLEAR);
	msg_v_u64(ca, "setStoreAction:", MTL_STORE_STORE);
	((void (*)(id, SEL, struct mtl_clear_color))objc_msgSend)(ca, S("setClearColor:"), frame_color(i));
	id cb = msg_id(q, "commandBuffer");
	if (cb == NULL) {
		return NULL;
	}
	msg_v_id(cb, "setLabel:", OCEAN_CFSTR("com.ocean.ca-swap.frame"));
	id enc = msg_id_id(cb, "renderCommandEncoderWithDescriptor:", rpd);
	if (enc == NULL) {
		return NULL;
	}
	if (pipe) {
		msg_v_id(enc, "setRenderPipelineState:", pipe);
		if (grad) {
			/* CA's fixed state, then the quad: pixel space -> NDC through the MVP at vertex buffer 2 */
			struct mtl_viewport vp = { 0, 0, SURF_W, SURF_H, 0.5, 1.0 };
			((void (*)(id, SEL, struct mtl_viewport))objc_msgSend)(enc, S("setViewport:"), vp);
			msg_v_u64(enc, "setCullMode:", 0);
			msg_v_u64(enc, "setFrontFacingWinding:", 1);
			msg_v_u64(enc, "setTriangleFillMode:", 0);
			static const float mvp[16] = { 2.0f / SURF_W, 0, 0, 0, 0, -2.0f / SURF_H, 0, 0, 0, 0, 1, 0, -1, 1, 0, 1 };
			float x0 = (float)bounce(i * 7, SURF_W - QUAD), y0 = (float)bounce(i * 11, SURF_H - QUAD);
			float x1 = x0 + QUAD, y1 = y0 + QUAD;
			struct vtx v[6] = {
				{ { x0, y0, 0.5f, 1 }, { 255, 255, 255, 255 } }, { { x1, y0, 0.5f, 1 }, { 255, 0, 0, 255 } },
				{ { x0, y1, 0.5f, 1 }, { 0, 0, 255, 255 } }, { { x1, y0, 0.5f, 1 }, { 255, 0, 0, 255 } },
				{ { x1, y1, 0.5f, 1 }, { 0, 255, 0, 255 } }, { { x0, y1, 0.5f, 1 }, { 0, 0, 255, 255 } },
			};
			msg_v_ptr_u64_u64(enc, "setVertexBytes:length:atIndex:", v, sizeof(v), 0);
			msg_v_ptr_u64_u64(enc, "setVertexBytes:length:atIndex:", mvp, sizeof(mvp), 2);
			((void (*)(id, SEL, uint64_t, uint64_t, uint64_t))objc_msgSend)(enc, S("drawPrimitives:vertexStart:vertexCount:"),
			    MTL_PRIM_TRIANGLE, 0, 6);
		} else {
			((void (*)(id, SEL, uint64_t, uint64_t, uint64_t))objc_msgSend)(enc, S("drawPrimitives:vertexStart:vertexCount:"),
			    MTL_PRIM_TRIANGLE, 0, 3);
		}
	}
	msg_v(enc, "endEncoding");
	return cb;
}

/* ------------------------------------------------------------ backboardd */

static int g_bb_pid;            /* > 0 while we hold it stopped */
static int g_guard_fd = -1;     /* write end of the guardian's pipe */

static int
find_pid(const char *want)
{
	static int pids[4096];
	int n = proc_listallpids(pids, sizeof(pids));
	for (int i = 0; i < n && i < 4096; i++) {
		char name[64];
		if (pids[i] > 0 && proc_name(pids[i], name, sizeof(name)) > 0 && streq(name, want)) {
			return pids[i];
		}
	}
	return 0;
}

/* A child that waits for us to go away (its end of the pipe reads EOF also when we crash or
 * are killed) and then SIGCONTs backboardd. Forked before Metal starts any thread. */
static int
start_guardian(int bb)
{
	int fds[2];
	if (pipe(fds) != 0) {
		return 0;
	}
	int pid = fork();
	if (pid < 0) {
		(void)close(fds[0]);
		(void)close(fds[1]);
		return 0;
	}
	if (pid == 0) {
		char c;
		(void)close(fds[1]);
		while (read(fds[0], &c, 1) > 0) {
		}
		(void)kill(bb, SIGCONT);
		_exit(0);
	}
	(void)close(fds[0]);
	g_guard_fd = fds[1];
	return 1;
}

static void
resume_backboardd(void)
{
	if (g_bb_pid > 0) {
		int r = kill(g_bb_pid, SIGCONT);
		SAYF("ca-swap: backboardd (pid %d) continued (SIGCONT %s); it repaints the panel at its next change\n",
		    g_bb_pid, r == 0 ? "ok" : "FAILED");
		g_bb_pid = 0;
	}
	if (g_guard_fd >= 0) {
		(void)close(g_guard_fd);        /* the guardian sends SIGCONT once more and exits */
		g_guard_fd = -1;
	}
}

/* ------------------------------------------------------------ boot-arg gate */

static int
bootarg(const char *key)
{
	char args[1024];
	size_t len = sizeof(args) - 1;
	if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) != 0) {
		return -1;
	}
	args[len < sizeof(args) ? len : sizeof(args) - 1] = 0;
	size_t kl = slen(key);
	for (const char *p = args; *p; p++) {
		if ((p == args || p[-1] == ' ') && prefix(p, key) && p[kl] == '=') {
			return (int)num(p + kl + 1);
		}
	}
	return -1;
}

/* ------------------------------------------------------------ statistics */

struct stat {
	double sum, min, max;
	unsigned n;
};

static void
stat_add(struct stat *s, double v)
{
	if (s->n == 0 || v < s->min) {
		s->min = v;
	}
	if (s->n == 0 || v > s->max) {
		s->max = v;
	}
	s->sum += v;
	s->n++;
}

static void
stat_say(const char *name, const struct stat *s)
{
	if (s->n) {
		SAYF("ca-swap:   %-8s avg %7.3f  min %7.3f  max %8.3f ms  (%u frames)\n", name, s->sum / s->n, s->min, s->max, s->n);
	}
}

/* ------------------------------------------------------------ the frame loop */

#define MAXBUF 3

struct frame {
	id cb;                  /* retained until finished */
	unsigned idx, surf;
	uint64_t t0, t_enc, t_commit, t_wait, t_sb0, t_sb1, t_sw, hold;
	int busy_at_swap;       /* status was not Completed/Error at SwapBegin */
	kern_return_t kr;       /* first non-zero IOMFB return */
};

static struct stat st_render, st_enc, st_commit, st_wait, st_gpu, st_swap, st_swapwait, st_hold;
static unsigned n_idle, n_waited, n_notwaited, n_sync, n_errors, n_swapfail, n_holdtimeout;
static int g_fence_mode;

/* called once the frame's command buffer is done: classify, print, account */
static void
finish_frame(struct frame *f)
{
	if (f->cb == NULL) {
		return;
	}
	msg_v(f->cb, "waitUntilCompleted");
	uint64_t status = msg_u64(f->cb, "status");
	double gs = msg_d(f->cb, "GPUStartTime"), ge = msg_d(f->cb, "GPUEndTime");
	double gpu = ge > gs && gs > 0 ? (ge - gs) * 1e3 : 0;
	double after = ge > 0 ? (ge - host_s(f->t_sb1)) * 1e3 : 0;  /* GPU end relative to SwapEnd's return */
	const char *fence;
	char fb[64];
	if (status != MTL_CB_COMPLETED) {
		n_errors++;
		fence = "(command buffer failed)";
		say("ca-swap: frame ");
		SAYF("%u: command buffer status %llu", f->idx, (unsigned long long)status);
		say_err(msg_id(f->cb, "error"));
		say("\n");
	} else if (!g_fence_mode) {
		n_sync++;
		fence = "-";
	} else if (!f->busy_at_swap) {
		n_idle++;
		fence = "idle";
	} else if (after <= 2.0) {
		n_waited++;
		(void)snprintf(fb, sizeof(fb), "waited (GPU done %+.2f ms)", after);
		fence = fb;
	} else {
		n_notwaited++;
		(void)snprintf(fb, sizeof(fb), "NOT waited (GPU done %+.2f ms after SwapEnd)", after);
		fence = fb;
	}
	double enc = ms(f->t_enc - f->t0), com = ms(f->t_commit - f->t_enc), wt = ms(f->t_wait - f->t_commit);
	double sw = ms(f->t_sb1 - f->t_sb0), sww = ms(f->t_sw - f->t_sb1), hold = ms(f->hold);
	stat_add(&st_enc, enc);
	stat_add(&st_commit, com);
	stat_add(&st_wait, wt);
	stat_add(&st_render, enc + com + wt);
	if (gpu > 0) {
		stat_add(&st_gpu, gpu);
	}
	stat_add(&st_swap, sw);
	stat_add(&st_swapwait, sww);
	stat_add(&st_hold, hold);
	if (!g_quiet) {
		SAYF("ca-swap: frame %3u surf %u hold %6.2f render %6.2f (enc %5.2f commit %5.2f wait %6.2f) gpu %6.2f "
		     "swap %6.2f swapwait %5.2f ms%s fence %s\n",
		    f->idx, f->surf, hold, enc + com + wt, enc, com, wt, gpu, sw, sww, f->kr ? " IOMFB-ERROR" : "", fence);
	}
	objc_release(f->cb);
	f->cb = NULL;
}

/* the first frame's pixels, read back through the surface (after completion) */
static void
check_pixels(IOSurfaceRef s, unsigned i, int grad)
{
	const uint8_t *base = IOSurfaceGetBaseAddress(s);
	size_t bpr = IOSurfaceGetBytesPerRow(s);
	if (base == NULL) {
		return;
	}
	(void)IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL);
	/* the top-right corner (outside the quad at frame 0 and the M5 triangle), and the quad's centre */
	unsigned qx = grad ? bounce(i * 7, SURF_W - QUAD) + QUAD / 2 : SURF_W / 2;
	unsigned qy = grad ? bounce(i * 11, SURF_H - QUAD) + QUAD / 2 : SURF_H * 3 / 4;
	uint32_t bg = *(const uint32_t *)(const void *)(base + 8 * bpr + (SURF_W - 8) * 4);
	uint32_t mid = *(const uint32_t *)(const void *)(base + qy * bpr + qx * 4);
	(void)IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
	uint32_t want = expect_bgra(frame_color(i));
	int ok = 1;
	for (int sh = 0; sh < 32; sh += 8) {
		int a = (int)(bg >> sh & 0xff), b = (int)(want >> sh & 0xff);
		ok &= a - b <= 2 && b - a <= 2;
	}
	SAYF("ca-swap: frame %u read back through the IOSurface: pixel (712,8) 0x%08x, clear colour 0x%08x: %s; "
	     "%s centre (%u,%u) 0x%08x%s\n", i, bg, want, ok ? "ok" : "WRONG", grad ? "quad" : "triangle", qx, qy, mid,
	    grad ? (mid != bg ? " (drawn)" : " (NOT drawn)") : "");
}

int main(int argc, char **argv);

int
main(int argc, char **argv)
{
	unsigned frames = 300, nbuf = 2, delay = 0, gpu_wait = 600, interval_ms = 0;
	int to_stdout = 0, gate = 0, pause_bb = 0, want_m5 = 0, ignore_hold = 0;
	for (int i = 1; i < argc; i++) {
		const char *a = argv[i];
		if (prefix(a, "--frames=")) {
			frames = num(a + 9);
		} else if (prefix(a, "--buffers=")) {
			nbuf = num(a + 10);
		} else if (streq(a, "--sync")) {
			g_fence_mode = 0;
		} else if (streq(a, "--fence")) {
			g_fence_mode = 1;
		} else if (streq(a, "--m5")) {
			want_m5 = 1;
		} else if (streq(a, "--ignore-hold")) {
			ignore_hold = 1;
		} else if (streq(a, "--pause-backboardd")) {
			pause_bb = 1;
		} else if (streq(a, "--gate")) {
			gate = 1;
		} else if (prefix(a, "--delay=")) {
			delay = num(a + 8);
		} else if (prefix(a, "--gpu-wait=")) {
			gpu_wait = num(a + 11);
		} else if (prefix(a, "--interval-ms=")) {
			interval_ms = num(a + 14);
		} else if (streq(a, "--quiet")) {
			g_quiet = 1;
		} else if (streq(a, "--stdout")) {
			to_stdout = 1;
		}
	}
	out_fd = to_stdout ? 1 : open("/dev/console", O_WRONLY | O_NOCTTY);
	out_console = !to_stdout && out_fd >= 0;
	if (out_fd < 0) {
		out_fd = 1;
	}
	if (frames == 0) {
		frames = 300;
	}
	if (nbuf < 2 || nbuf > MAXBUF) {
		nbuf = 2;
	}
	(void)mach_timebase_info(&g_tb);
	if (g_tb.denom == 0) {
		g_tb.numer = g_tb.denom = 1;
	}

	if (gate) {
		int v = bootarg("oceancaswap");
		if (v <= 0) {
			say("ca-swap: boot-arg oceancaswap not set (--gate): not presenting anything\n");
			return 0;
		}
		pause_bb |= v >= 2;
	}
	/* the bundle registers its device only in mtl-probe unless OCEANMETAL_ALLPROCS=1 is in the
	 * environment when it loads: set it and start again, before dyld has run anything of Metal's */
	const char *ap = getenv("OCEANMETAL_ALLPROCS"), *dev_dir = getenv("OCEAN_DEV");
	char self[512];
	self[0] = 0;
	if (argv[0] && argv[0][0] == '/') {
		(void)snprintf(self, sizeof(self), "%s", argv[0]);
	} else if (argv[0] && dev_dir && dev_dir[0] == '/') {
		(void)snprintf(self, sizeof(self), "%s/%s", dev_dir, argv[0]);     /* ocean-devload: "bin/ca-swap" */
	}
	if (!(ap && ap[0] == '1') && self[0]) {
		(void)setenv("OCEANMETAL_ALLPROCS", "1", 1);
		(void)execv(self, argv);
		say("ca-swap: re-exec with OCEANMETAL_ALLPROCS=1 failed: continuing (the device may be missing)\n");
	} else if (!(ap && ap[0] == '1')) {
		(void)setenv("OCEANMETAL_ALLPROCS", "1", 1);
	}
	if (delay) {
		SAYF("ca-swap: waiting %u s\n", delay);
		(void)sleep(delay);
	}
	SAYF("ca-swap: %u frames, %u surfaces, %s mode, %s, uid %d\n", frames, nbuf,
	    g_fence_mode ? "fence (SwapEnd right after commit)" : "sync (waitUntilCompleted before SwapEnd)",
	    ignore_hold ? "display holds ignored" : "waiting for the display to release a surface", getuid());

	int bb = find_pid("backboardd");
	if (pause_bb && bb > 0 && !start_guardian(bb)) {
		say("ca-swap: could not fork the SIGCONT guardian: not pausing backboardd\n");
		pause_bb = 0;
	}
	SAYF("ca-swap: backboardd %s%s\n", bb > 0 ? "runs" : "not found", bb <= 0 ? "" : pause_bb ? ": will be paused (SIGSTOP) for the frames"
	    : ": left running (its own swaps, rare when nothing on screen changes, replace a frame now and then)");

	void *pool = objc_autoreleasePoolPush();
	int rc = 1;
	IOSurfaceRef surf[MAXBUF] = { 0 };
	id tex[MAXBUF] = { 0 };
	id q = NULL, pipe = NULL;
	struct frame fr[MAXBUF];
	for (unsigned k = 0; k < MAXBUF; k++) {
		fr[k].cb = NULL;
	}

	id dev = MTLCreateSystemDefaultDevice();
	SAYF("ca-swap: MTLCreateSystemDefaultDevice() = %s\n", cls_name(dev));
	if (dev == NULL) {
		dev = direct_device();
	}
	if (dev == NULL || !msg_b_sel(dev, "respondsToSelector:", S("oceanOpenGPUWithTimeout:"))) {
		say("ca-swap: no OceanMTLDevice: FAIL\n");
		goto out;
	}
	if (!((BOOL (*)(id, SEL, uint32_t))objc_msgSend)(dev, S("oceanOpenGPUWithTimeout:"), gpu_wait)) {
		say("ca-swap: no /dev/oceangpu (root, oceangpu>=5): FAIL\n");
		goto out;
	}
	SAYF("ca-swap: device %s, asynchronous commits %s\n", cls_name(dev),
	    msg_b_sel(dev, "respondsToSelector:", S("oceanAsyncCommits")) &&
	    ((BOOL (*)(id, SEL))objc_msgSend)(dev, S("oceanAsyncCommits")) ? "yes (M10)" : "no (synchronous commits)");

	IOMobileFramebufferRef fb = NULL;
	kern_return_t kr = IOMobileFramebufferGetMainDisplay(&fb);
	struct cg_size dsz = { 0, 0 };
	if (kr == 0 && fb) {
		(void)IOMobileFramebufferGetDisplaySize(fb, &dsz);
	}
	SAYF("ca-swap: IOMobileFramebufferGetMainDisplay 0x%x, display %.0fx%.0f\n", kr, dsz.w, dsz.h);
	if (kr != 0 || fb == NULL) {
		say("ca-swap: no main display: FAIL\n");
		goto out;
	}

	for (unsigned k = 0; k < nbuf; k++) {
		surf[k] = new_surface();
		tex[k] = surf[k] ? surface_texture(dev, surf[k]) : NULL;
		if (surf[k] == NULL || tex[k] == NULL) {
			SAYF("ca-swap: surface %u: IOSurfaceCreate %s, newTextureWithDescriptor:iosurface:plane: %s: FAIL\n", k,
			    surf[k] ? "ok" : "failed", tex[k] ? "ok" : "nil");
			goto out;
		}
		size_t bpr = IOSurfaceGetBytesPerRow(surf[k]), alloc = IOSurfaceGetAllocSize(surf[k]);
		SAYF("ca-swap: surface id %u: %zux%zu fourcc 0x%08x bytesPerRow %zu allocSize %zu, planes %zu, texture %s%s\n",
		    IOSurfaceGetID(surf[k]), IOSurfaceGetWidth(surf[k]), IOSurfaceGetHeight(surf[k]), IOSurfaceGetPixelFormat(surf[k]),
		    bpr, alloc, IOSurfaceGetPlaneCount(surf[k]), cls_name(tex[k]),
		    bpr == SURF_BPR && alloc >= SURF_ALLOC ? "" : " (NOT backboardd's layout)");
	}
	q = msg_id(dev, "newCommandQueue");
	if (q == NULL) {
		say("ca-swap: newCommandQueue nil: FAIL\n");
		goto out;
	}
	msg_v_id(q, "setLabel:", OCEAN_CFSTR("com.ocean.ca-swap"));
	int grad = 0;
	if (!want_m5) {
		pipe = grad_pipeline(dev);
		grad = pipe != NULL;
	}
	if (pipe == NULL) {
		pipe = m5_pipeline(dev);
		SAYF("ca-swap: %s: the built-in M5 triangle (static) over the animated clear\n", want_m5 ? "--m5" : "fallback");
	}

	if (pause_bb && bb > 0) {
		if (kill(bb, SIGSTOP) == 0) {
			g_bb_pid = bb;
			SAYF("ca-swap: backboardd (pid %d) stopped (SIGSTOP)\n", bb);
		} else {
			SAYF("ca-swap: SIGSTOP of backboardd (pid %d) failed: running alongside it\n", bb);
		}
	}

	struct cg_rect rect = { 0, 0, SURF_W, SURF_H };
	uint64_t t_first = 0, t_last = 0;
	unsigned consecutive_bad = 0;
	for (unsigned i = 0; i < frames; i++) {
		void *fp = objc_autoreleasePoolPush();
		unsigned k = i % nbuf;
		struct frame *f = &fr[k];
		finish_frame(f);        /* the surface's previous frame (fence mode: still outstanding) */
		uint64_t h0 = mach_absolute_time(), lim = h0 + 200000000ull * g_tb.denom / g_tb.numer;
		while (!ignore_hold && IOSurfaceIsInUse(surf[k]) && mach_absolute_time() < lim) {
			(void)usleep(500);
		}
		if (!ignore_hold && IOSurfaceIsInUse(surf[k])) {
			n_holdtimeout++;
		}
		f->idx = i;
		f->surf = IOSurfaceGetID(surf[k]);
		f->kr = 0;
		f->t0 = mach_absolute_time();
		f->hold = f->t0 - h0;
		if (t_first == 0) {
			t_first = f->t0;
		}
		id cb = encode_frame(q, tex[k], pipe, grad, i);
		f->t_enc = mach_absolute_time();
		if (cb == NULL) {
			say("ca-swap: no command buffer / encoder: FAIL\n");
			objc_autoreleasePoolPop(fp);
			goto out;
		}
		f->cb = objc_retain(cb);
		msg_v(cb, "commit");
		f->t_commit = mach_absolute_time();
		if (!g_fence_mode) {
			msg_v(cb, "waitUntilCompleted");
		}
		f->t_wait = mach_absolute_time();
		uint64_t st = msg_u64(cb, "status");
		f->busy_at_swap = st != MTL_CB_COMPLETED && st != MTL_CB_ERROR;
		int token = 0;
		f->t_sb0 = mach_absolute_time();
		kern_return_t r1 = IOMobileFramebufferSwapBegin(fb, &token);
		kern_return_t r2 = r1 ? r1 : IOMobileFramebufferSwapSetLayer(fb, 0, surf[k], rect, rect, 0);
		kern_return_t r3 = r1 ? r1 : IOMobileFramebufferSwapEnd(fb);
		f->t_sb1 = mach_absolute_time();
		kern_return_t r4 = r1 ? r1 : IOMobileFramebufferSwapWait(fb, token, 100);
		f->t_sw = t_last = mach_absolute_time();
		f->kr = r1 ? r1 : r2 ? r2 : r3 ? r3 : r4;
		if (f->kr) {
			n_swapfail++;
			SAYF("ca-swap: frame %u: SwapBegin 0x%x SwapSetLayer 0x%x SwapEnd 0x%x SwapWait 0x%x\n", i, r1, r2, r3, r4);
		}
		if (!g_fence_mode || i == 0) {
			unsigned before = n_errors;
			finish_frame(f);
			if (i == 0) {
				check_pixels(surf[k], i, grad);
			}
			consecutive_bad = n_errors > before || f->kr ? consecutive_bad + 1 : 0;
		} else {
			consecutive_bad = f->kr ? consecutive_bad + 1 : 0;
		}
		objc_autoreleasePoolPop(fp);
		if (consecutive_bad >= 5) {
			say("ca-swap: 5 bad frames in a row: stopping\n");
			break;
		}
		if (interval_ms) {
			(void)usleep(interval_ms * 1000u);
		}
	}
	for (unsigned k = 0; k < nbuf; k++) {
		finish_frame(&fr[k]);
	}
	resume_backboardd();

	double total = ms(t_last - t_first);
	unsigned done = st_swap.n;
	say("ca-swap: summary\n");
	stat_say("hold", &st_hold);
	stat_say("encode", &st_enc);
	stat_say("commit", &st_commit);
	stat_say("wait", &st_wait);
	stat_say("render", &st_render);
	stat_say("gpu", &st_gpu);
	stat_say("swap", &st_swap);
	stat_say("swapwait", &st_swapwait);
	SAYF("ca-swap: %u frames in %.1f ms: %.2f fps (%s, %u surfaces%s)\n", done, total,
	    total > 0 ? done * 1000.0 / total : 0.0, g_fence_mode ? "fence" : "sync", nbuf,
	    interval_ms ? ", paced" : "");
	if (g_fence_mode) {
		SAYF("ca-swap: kernel swap fence (own clocks): waited %u, idle %u, NOT waited %u%s\n", n_waited, n_idle, n_notwaited,
		    n_notwaited ? " -> SwapEnd showed surfaces the GPU was still writing (driver not on SUBMIT2, or kernel < 2084)"
		    : n_waited ? " -> SwapEnd waits for the GPU (K3)" : "");
	} else {
		SAYF("ca-swap: kernel swap fence: not exercised (sync mode: %u frames finished on the GPU before SwapEnd; "
		     "--fence tests it)\n", n_sync);
	}
	SAYF("ca-swap: command buffer errors %u, IOMFB errors %u, display holds not released within 200 ms %u\n", n_errors,
	    n_swapfail, n_holdtimeout);
	rc = n_errors == 0 && n_swapfail == 0 && done == frames && (!g_fence_mode || n_notwaited == 0) ? 0 : 1;
	say(rc == 0 ? "ca-swap: PASS\n" : "ca-swap: FAIL\n");

out:
	resume_backboardd();
	for (unsigned k = 0; k < MAXBUF; k++) {
		if (fr[k].cb) {
			objc_release(fr[k].cb);
		}
		if (tex[k]) {
			objc_release(tex[k]);
		}
		if (surf[k]) {
			CFRelease(surf[k]);
		}
	}
	if (pipe) {
		objc_release(pipe);
	}
	if (q) {
		objc_release(q);
	}
	objc_autoreleasePoolPop(pool);
	return rc;
}
