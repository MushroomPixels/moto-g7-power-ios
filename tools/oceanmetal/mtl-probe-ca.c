/*
 * mtl-probe CA first-frame test: the calls backboardd's CoreAnimation made on
 * boot 94 up to its abort, and what comes after them (docs/m9-bringup.md,
 * "Boot 94").
 *
 *  1. "runtime pipelines": QuartzCore dlopen'ed, then newCommandQueue: the
 *     driver must have set CoreAnimation's global feature flag 0x100000
 *     (CARenderGetGlobalFeatureFlags), without which CA's generic pipelines
 *     (CA_FORCE_GENERIC_SHADERS) are nil and MetalContext::draw aborts.
 *  2. "generic pipeline": the pipeline CA's get_pipeline asks for next,
 *     compiled from QuartzCore's default.metallib: fixed_vert_lph_gen
 *     (fc_generic 1, layout 0) + fixed_frag_lph_cpf with Pipeline::Spec::
 *     get_generic's constants for one attachment, BGRA8Unorm: must not be nil; the
 *     descriptor's -description first (boot 98: it raised on our functions).
 *  3. "first frame": a 720x1520 BGRA IOSurface with CA's bytesPerRow (2880),
 *     newTextureWithDescriptor:iosurface:plane:, then commandBuffer,
 *     setProtectionOptions:, enqueue, addCompletedHandler:,
 *     renderCommandEncoderWithDescriptor: (Clear to (0, 0, 0, 1)), setViewport:,
 *     setRenderPipelineState: (the generic pipeline), endEncoding, commit,
 *     waitUntilCompleted: Completed, the handler ran once, every surface pixel
 *     0xff000000.
 *  4. "RGBA16Float level 3": CA's 776x24 10-level blur texture, a render pass
 *     into level 3 (97x3) clearing to (0.5, 0.25, 1, 2) (not clamped: a float
 *     target), read back by getBytes: (halves 0x3800 0x3400 0x3c00 0x4000);
 *     levels 2 and 4 keep what replaceRegion: wrote.
 *  5. "BGR5A1Unorm": a 64x64 MTLPixelFormatBGR5A1Unorm (43) target cleared to
 *     (1, 0, 0, 1): every pixel 0xfc00 (B bits 0-4, G 5-9, R 10-14, A 15).
 *  6. "nil attachment": a render pass whose colour attachment has no texture
 *     (CA's warmup passes for the formats we refuse) must not fail the command
 *     buffer it is in.
 * "mtl-probe: CA frame PASS" or "CA frame FAIL".
 *
 * SPDX-License-Identifier: MIT
 */
#include "runtime.h"

int mtl_probe_ca(id dev, void (*say)(const char *));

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
	say("mtl-probe: CA frame: ");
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
static id msg_id_u64(id o, const char *s, uint64_t a) { return ((id (*)(id, SEL, uint64_t))objc_msgSend)(o, S(s), a); }
static id cls(const char *n) { return (id)objc_getClass(n); }
static id str(const char *s) { return ((id (*)(id, SEL, const char *))objc_msgSend)(cls("NSString"), S("stringWithUTF8String:"), s); }

#define CB_COMPLETED 4
#define PF_BGRA8 80
#define PF_BGR5A1 43
#define PF_RGBA16F 115
#define USAGE_RT_READ 5         /* ShaderRead | RenderTarget */
#define LOAD_CLEAR 2
#define STORE_STORE 1
#define DT_UCHAR 49             /* MTLDataTypeUChar */
#define DT_BOOL 53              /* MTLDataTypeBool */
#define CA_FEATURE_RUNTIME_PIPELINES 0x100000u

struct cc4 {
	double r, g, b, a;
};
struct vp6 {
	double x, y, w, h, zn, zf;
};
struct region {
	uint64_t x, y, z, w, h, d;
};

static volatile int g_done;

static void
set_const(id cv, const char *name, uint32_t type, uint8_t v)
{
	((void (*)(id, SEL, const void *, uint64_t, id))objc_msgSend)(cv, S("setConstantValue:type:withName:"), &v, type,
	    str(name));
}

/* Pipeline::Spec::get_generic for one attachment (docs/metal-ca-variants.md section 3) */
static id
generic_pipeline(id dev)
{
	id url = ((id (*)(id, SEL, id))objc_msgSend)(cls("NSURL"), S("fileURLWithPath:"),
	    str("/System/Library/Frameworks/QuartzCore.framework/default.metallib"));
	id err = NULL;
	id lib = ((id (*)(id, SEL, id, id *))objc_msgSend)(dev, S("newLibraryWithURL:error:"), url, &err);
	if (lib == NULL) {
		say("mtl-probe: CA frame: QuartzCore default.metallib did not load\n");
		return NULL;
	}
	static const char *const has1[] = {
		"fc_has_asg_77_weights", "fc_has_color_cube0", "fc_has_color_cube1", "fc_has_color_params",
		"fc_has_color_trc0", "fc_has_color_trc1", "fc_has_gamma_luts", "fc_has_image_0A", "fc_has_image_0B",
		"fc_has_image_0C", "fc_has_image_1A", "fc_has_image_1B", "fc_has_image_1C", "fc_has_lod_bias",
		"fc_has_lut_tex", "fc_has_noise_scale", "fc_has_noise_tex", "fc_has_ycbcr_matrix",
	};
	id fcv = msg_id(msg_id(cls("MTLFunctionConstantValues"), "alloc"), "init");
	set_const(fcv, "fc_attachment_count", DT_UCHAR, 1);
	set_const(fcv, "fc_framebuffer_fetch", DT_BOOL, 1);
	set_const(fcv, "fc_framebuffer_sample", DT_BOOL, 0);
	set_const(fcv, "fc_generic", DT_BOOL, 1);
	set_const(fcv, "fc_has_attachment_0", DT_BOOL, 0);
	set_const(fcv, "fc_has_attachment_1", DT_BOOL, 0);
	set_const(fcv, "fc_has_attachment_2", DT_BOOL, 0);
	for (unsigned i = 0; i < sizeof(has1) / sizeof(has1[0]); i++) {
		set_const(fcv, has1[i], DT_BOOL, 1);
	}
	set_const(fcv, "fc_vertex_layout", DT_UCHAR, 0);
	id vcv = msg_id(msg_id(cls("MTLFunctionConstantValues"), "alloc"), "init");
	set_const(vcv, "fc_base_color", DT_BOOL, 0);
	set_const(vcv, "fc_generic", DT_BOOL, 1);
	set_const(vcv, "fc_vertex_layout", DT_UCHAR, 0);
	id (*fn_cv)(id, SEL, id, id, id *) = (id (*)(id, SEL, id, id, id *))objc_msgSend;
	id ff = fn_cv(lib, S("newFunctionWithName:constantValues:error:"), str("fixed_frag_lph_cpf"), fcv, &err);
	id vf = fn_cv(lib, S("newFunctionWithName:constantValues:error:"), str("fixed_vert_lph_gen"), vcv, &err);
	id ps = NULL;
	if (ff && vf) {
		id pd = msg_id(msg_id(cls("MTLRenderPipelineDescriptor"), "alloc"), "init");
		msg_v_id(pd, "setVertexFunction:", vf);
		msg_v_id(pd, "setFragmentFunction:", ff);
		msg_v_u64(msg_id_u64(msg_id(pd, "colorAttachments"), "objectAtIndexedSubscript:", 0), "setPixelFormat:", PF_BGRA8);
		/* what create_pipeline_state logs with flag 0x100000 (boot 98: our functions' nil
		 * formattedDescription: raised inside it) */
		id ds = msg_id(pd, "description");
		const char *dc = ds ? ((const char *(*)(id, SEL))objc_msgSend)(ds, S("UTF8String")) : NULL;
		(void)result("pipeline descriptor description", dc != NULL);
		ps = ((id (*)(id, SEL, id, id *))objc_msgSend)(dev, S("newRenderPipelineStateWithDescriptor:error:"), pd, &err);
		msg_v(pd, "release");
	}
	say(ff ? "" : "mtl-probe: CA frame: fixed_frag_lph_cpf (generic A1) is nil\n");
	say(vf ? "" : "mtl-probe: CA frame: fixed_vert_lph_gen (generic, layout 0) is nil\n");
	if (ff) {
		msg_v(ff, "release");
	}
	if (vf) {
		msg_v(vf, "release");
	}
	msg_v(fcv, "release");
	msg_v(vcv, "release");
	msg_v(lib, "release");
	return ps;
}

static id
new_tex(id dev, uint64_t fmt, uint64_t w, uint64_t h, int mipmapped)
{
	id td = ((id (*)(id, SEL, uint64_t, uint64_t, uint64_t, BOOL))objc_msgSend)(cls("MTLTextureDescriptor"),
	    S("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"), fmt, w, h, mipmapped ? YES : NO);
	msg_v_u64(td, "setUsage:", USAGE_RT_READ);
	return ((id (*)(id, SEL, id))objc_msgSend)(dev, S("newTextureWithDescriptor:"), td);
}

/* one render pass with loadAction Clear into TEX's LEVEL (nil TEX: a pass without a texture), then
 * optionally a second pass into TEX2; returns the command buffer's status */
static uint64_t
clear_pass(id q, id tex, uint64_t level, struct cc4 cc, id tex2)
{
	id cb = msg_id(q, "commandBuffer");
	for (int k = 0; k < (tex2 ? 2 : 1); k++) {
		id rpd = msg_id(cls("MTLRenderPassDescriptor"), "renderPassDescriptor");
		id ca = msg_id_u64(msg_id(rpd, "colorAttachments"), "objectAtIndexedSubscript:", 0);
		msg_v_id(ca, "setTexture:", k ? tex2 : tex);
		msg_v_u64(ca, "setLevel:", k ? 0 : level);
		msg_v_u64(ca, "setLoadAction:", LOAD_CLEAR);
		msg_v_u64(ca, "setStoreAction:", STORE_STORE);
		((void (*)(id, SEL, struct cc4))objc_msgSend)(ca, S("setClearColor:"), cc);
		id enc = ((id (*)(id, SEL, id))objc_msgSend)(cb, S("renderCommandEncoderWithDescriptor:"), rpd);
		msg_v(enc, "endEncoding");
	}
	msg_v(cb, "commit");
	msg_v(cb, "waitUntilCompleted");
	return msg_u64(cb, "status");
}

static void
dict_set_u32(id d, const char *key, uint32_t v)
{
	id n = ((id (*)(id, SEL, uint32_t))objc_msgSend)(cls("NSNumber"), S("numberWithUnsignedInt:"), v);
	((void (*)(id, SEL, id, id))objc_msgSend)(d, S("setObject:forKey:"), n, str(key));
}

static int
first_frame(id dev, id q, id ps)
{
	enum { SW = 720, SH = 1520, BPR = 2880 };
	id props = msg_id(cls("NSMutableDictionary"), "dictionary");
	dict_set_u32(props, "IOSurfaceWidth", SW);
	dict_set_u32(props, "IOSurfaceHeight", SH);
	dict_set_u32(props, "IOSurfaceBytesPerElement", 4);
	dict_set_u32(props, "IOSurfaceBytesPerRow", BPR);
	dict_set_u32(props, "IOSurfacePixelFormat", 0x42475241u);     /* 'BGRA' */
	IOSurfaceRef s = IOSurfaceCreate((CFTypeRef)props);
	if (s == NULL) {
		return result("first frame (IOSurfaceCreate failed)", 0);
	}
	size_t bpr = IOSurfaceGetBytesPerRow(s);
	uint8_t *base = IOSurfaceGetBaseAddress(s);
	(void)IOSurfaceLock(s, 0, NULL);
	for (size_t y = 0; y < SH; y++) {
		for (size_t x = 0; x < SW; x++) {
			((uint32_t *)(void *)(base + y * bpr))[x] = 0x55555555u;
		}
	}
	(void)IOSurfaceUnlock(s, 0, NULL);
	id td = ((id (*)(id, SEL, uint64_t, uint64_t, uint64_t, BOOL))objc_msgSend)(cls("MTLTextureDescriptor"),
	    S("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"), PF_BGRA8, SW, SH, NO);
	msg_v_u64(td, "setUsage:", USAGE_RT_READ);
	id tex = ((id (*)(id, SEL, id, IOSurfaceRef, uint64_t))objc_msgSend)(dev, S("newTextureWithDescriptor:iosurface:plane:"),
	    td, s, 0);
	if (tex == NULL) {
		CFRelease(s);
		return result("first frame (no IOSurface texture)", 0);
	}
	g_done = 0;
	/* QuartzCore+0x86cc8..0x86d78 (boot 94 log), then the pass of QuartzCore+0x50754 */
	id cb = msg_id(q, "commandBuffer");
	msg_v_u64(cb, "setProtectionOptions:", 0);
	msg_v(cb, "enqueue");
	((void (*)(id, SEL, void *))objc_msgSend)(cb, S("addCompletedHandler:"), (void *)^(id c) {
		(void)c;
		g_done++;
	});
	id rpd = msg_id(cls("MTLRenderPassDescriptor"), "renderPassDescriptor");
	id ca = msg_id_u64(msg_id(rpd, "colorAttachments"), "objectAtIndexedSubscript:", 0);
	msg_v_id(ca, "setTexture:", tex);
	msg_v_u64(ca, "setLoadAction:", LOAD_CLEAR);
	msg_v_u64(ca, "setStoreAction:", STORE_STORE);
	struct cc4 black = { 0, 0, 0, 1 };
	((void (*)(id, SEL, struct cc4))objc_msgSend)(ca, S("setClearColor:"), black);
	id enc = ((id (*)(id, SEL, id))objc_msgSend)(cb, S("renderCommandEncoderWithDescriptor:"), rpd);
	struct vp6 vp = { 0, 0, SW, SH, 0, 1 };
	((void (*)(id, SEL, struct vp6))objc_msgSend)(enc, S("setViewport:"), vp);
	/* next, MetalContext::draw -> get_pipeline (the abort) -> set_pipeline_state */
	msg_v_id(enc, "setRenderPipelineState:", ps);
	msg_v(enc, "endEncoding");
	msg_v(cb, "commit");
	msg_v(cb, "waitUntilCompleted");
	uint64_t st = msg_u64(cb, "status");
	for (int i = 0; i < 100 && g_done == 0; i++) {
		(void)usleep(10000);
	}
	uint32_t good = 0;
	(void)IOSurfaceLock(s, 1, NULL);
	for (size_t y = 0; y < SH; y++) {
		for (size_t x = 0; x < SW; x++) {
			good += ((const uint32_t *)(const void *)(base + y * bpr))[x] == 0xff000000u;
		}
	}
	(void)IOSurfaceUnlock(s, 1, NULL);
	sayu("mtl-probe: CA frame: first frame: bytesPerRow ", bpr);
	sayu(", status ", st);
	sayu(", completed handler ", (uint64_t)g_done);
	sayu(", ", good);
	sayu("/", (uint64_t)SW * SH);
	say(" pixels 0xff000000\n");
	msg_v(tex, "release");
	CFRelease(s);
	return result("first frame", st == CB_COMPLETED && g_done == 1 && good == (uint32_t)SW * SH);
}

static int
rgba16f_level(id dev, id q)
{
	enum { TW = 776, TH = 24 };
	id tex = new_tex(dev, PF_RGBA16F, TW, TH, 1);
	if (tex == NULL || msg_u64(tex, "mipmapLevelCount") != 10) {
		return result("RGBA16Float level 3 (no 10-level texture)", 0);
	}
	static uint16_t buf[TW * TH * 4];
	for (uint32_t i = 0; i < TW * TH * 4; i++) {
		buf[i] = 0x1111;
	}
	for (uint64_t l = 2; l <= 4; l++) {
		struct region rg = { 0, 0, 0, TW >> l, (TH >> l) ? (TH >> l) : 1, 1 };
		((void (*)(id, SEL, struct region, uint64_t, const void *, uint64_t))objc_msgSend)(tex,
		    S("replaceRegion:mipmapLevel:withBytes:bytesPerRow:"), rg, l, buf, (TW >> l) * 8);
	}
	struct cc4 cc = { 0.5, 0.25, 1.0, 2.0 };
	uint64_t st = clear_pass(q, tex, 3, cc, NULL);
	uint32_t good3 = 0, keep = 0, n3 = (TW >> 3) * (TH >> 3), nkeep = 0;
	for (uint64_t l = 2; l <= 4; l++) {
		uint64_t w = TW >> l, h = (TH >> l) ? (TH >> l) : 1;
		struct region rg = { 0, 0, 0, w, h, 1 };
		for (uint32_t i = 0; i < w * h * 4; i++) {
			buf[i] = 0;
		}
		((void (*)(id, SEL, void *, uint64_t, struct region, uint64_t))objc_msgSend)(tex,
		    S("getBytes:bytesPerRow:fromRegion:mipmapLevel:"), buf, w * 8, rg, l);
		for (uint32_t i = 0; i < w * h; i++) {
			const uint16_t *p = &buf[4 * i];
			if (l == 3) {
				good3 += p[0] == 0x3800 && p[1] == 0x3400 && p[2] == 0x3c00 && p[3] == 0x4000;
			} else {
				keep += p[0] == 0x1111 && p[1] == 0x1111 && p[2] == 0x1111 && p[3] == 0x1111;
				nkeep++;
			}
		}
	}
	sayu("mtl-probe: CA frame: RGBA16Float 776x24 level 3 (97x3): status ", st);
	sayu(", ", good3);
	sayu("/", n3);
	say(" texels (0.5, 0.25, 1, 2)");
	sayu(", levels 2 and 4 kept ", keep);
	sayu("/", nkeep);
	say("\n");
	msg_v(tex, "release");
	return result("RGBA16Float level 3", st == CB_COMPLETED && good3 == n3 && keep == nkeep);
}

static int
bgr5a1(id dev, id q)
{
	enum { TW = 64, TH = 64 };
	id tex = new_tex(dev, PF_BGR5A1, TW, TH, 0);
	if (tex == NULL) {
		return result("BGR5A1Unorm (no texture)", 0);
	}
	struct cc4 red = { 1, 0, 0, 1 };
	uint64_t st = clear_pass(q, tex, 0, red, NULL);
	static uint16_t px[TW * TH];
	struct region rg = { 0, 0, 0, TW, TH, 1 };
	((void (*)(id, SEL, void *, uint64_t, struct region, uint64_t))objc_msgSend)(tex,
	    S("getBytes:bytesPerRow:fromRegion:mipmapLevel:"), px, TW * 2, rg, 0);
	uint32_t good = 0;
	for (int i = 0; i < TW * TH; i++) {
		good += px[i] == 0xfc00;
	}
	sayu("mtl-probe: CA frame: BGR5A1Unorm 64x64 clear (1, 0, 0, 1): status ", st);
	sayu(", ", good);
	sayu("/", TW * TH);
	sayx(" pixels 0xfc00, pixel[0] ", px[0]);
	say("\n");
	msg_v(tex, "release");
	return result("BGR5A1Unorm", st == CB_COMPLETED && good == TW * TH);
}

static int
nil_attachment(id dev, id q)
{
	id tex = new_tex(dev, PF_BGRA8, 64, 64, 0);
	struct cc4 c = { 0, 1, 0, 1 };
	uint64_t st = clear_pass(q, NULL, 0, c, tex);
	static uint32_t px[64 * 64];
	struct region rg = { 0, 0, 0, 64, 64, 1 };
	((void (*)(id, SEL, void *, uint64_t, struct region, uint64_t))objc_msgSend)(tex,
	    S("getBytes:bytesPerRow:fromRegion:mipmapLevel:"), px, 64 * 4, rg, 0);
	sayu("mtl-probe: CA frame: nil-attachment pass + BGRA8 pass: status ", st);
	sayx(", pixel[0] ", px[0]);
	say("\n");
	msg_v(tex, "release");
	return result("nil attachment", st == CB_COMPLETED && px[0] == 0xff00ff00u);
}

int
mtl_probe_ca(id dev, void (*say_fn)(const char *))
{
	g_say = say_fn;
	int ok = 1;
	if (dlopen("/System/Library/Frameworks/QuartzCore.framework/QuartzCore", RTLD_NOW) == NULL) {
		ok &= result("runtime pipelines (QuartzCore did not load)", 0);
	}
	id q = msg_id(dev, "newCommandQueue");     /* sets the flag now that QuartzCore is loaded */
	uint32_t (*get)(void) = (uint32_t (*)(void))dlsym(RTLD_DEFAULT, "CARenderGetGlobalFeatureFlags");
	uint32_t flags = get ? get() : 0;
	sayx("mtl-probe: CA frame: CARenderGetGlobalFeatureFlags() = ", flags);
	say("\n");
	ok &= result("runtime pipelines", get && (flags & CA_FEATURE_RUNTIME_PIPELINES));
	id ps = generic_pipeline(dev);
	ok &= result("generic pipeline", ps != NULL);
	if (q && ps) {
		ok &= first_frame(dev, q, ps);
	}
	if (q) {
		ok &= rgba16f_level(dev, q);
		ok &= bgr5a1(dev, q);
		ok &= nil_attachment(dev, q);
		msg_v(q, "release");
	}
	if (ps) {
		msg_v(ps, "release");
	}
	say(ok ? "mtl-probe: CA frame PASS\n" : "mtl-probe: CA frame FAIL\n");
	return ok;
}
