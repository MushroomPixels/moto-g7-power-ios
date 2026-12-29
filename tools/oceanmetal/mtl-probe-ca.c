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
 *  8. "300 draws" (before 7): a busy screen's command buffer (boot 115's Control Center,
 *     Notification Center and Settings frames all failed with "command buffer full"): 300
 *     image-layer draws (32x32 cells) over 80 IOSurface textures (more imports than one
 *     OGPU_SUBMIT2 lists) into a 720x1520 BGRA IOSurface, once as one pass with
 *     OCEANMETAL_DRAW_FULL (no draw continues the pass: ~210000 dwords, several stream chunks)
 *     and once as 60 passes of 5 draws: Completed, four cells and a gap right, with the stream
 *     chunks added, the submits and the imports the driver cleaned itself (-oceanPerfCounters).
 *  7. "timing" (unless --no-ca-timing): a CoreAnimation-like frame, timed: 50
 *     image layers (a full-screen wallpaper, then 49 128x128 icons; BGRA8
 *     textures, source-over blending, drawIndexedPrimitives of one quad each,
 *     setFragmentTexture: per draw) into a 720x1520 BGRA IOSurface, with CA's
 *     specialised image-layer pipeline (fixed_vert_lph_spc VfxU100Xh +
 *     fixed_frag_lph_cph TimgA2Xhf_Isrc/A1, all 58 constants), 30 frames one at
 *     a time (encode, commit, GPU = GPUEndTime - GPUStartTime, frame, in ms)
 *     and 30 pipelined (ms per frame); then 5 frames of the same through the
 *     generic fallback (an image-layer set the cache does not have, the miss
 *     kept out of the miss file). Both pictures must be right (an icon pixel,
 *     a wallpaper pixel):
 *       mtl-probe: CA frame timing (specialised TimgA2Xhf_Isrc/A1): 50 image layers
 *       per frame ...: encode E ms, commit C ms, GPU G ms, frame F ms (one at a
 *       time); pipelined P ms/frame over 30 frames; pixels ...: ok
 *     followed (with the driver's -oceanPerfCounters, om_perf.h) by the CPU
 *     per frame by stage, for the one-at-a-time and the pipelined frames:
 *       mtl-probe: CA frame timing (...): CPU per frame: encode E ms = cb ..,
 *       encoder .., draws .. (emitter ..), om_note .. (calls, walks, dladdr),
 *       setters, draws, holds; commit C ms = in -commit .. (submit ..: pre-GPU
 *       sync .. xN, IB copy .. KB or referenced, ioctl ..), ring full, wakes;
 *       completion thread: post-GPU sync .., finish ..; waitUntilCompleted ..
 *  8. "Control Center frame" (unless --no-ca-timing, mtl-probe-cc.c): CA's
 *     blur shaders and image layers in a Control Center-like frame, timed.
 *  9. "CoreAnimation pattern" (after 7's blending-off run, ca_pattern_run):
 *     boot 115 backboardd's frame shape, 75 draws in 2 passes, a new IOSurface
 *     texture per frame, 4 set*Bytes and texture+sampler per draw, pipeline
 *     switches; encode against the 3 ms target, the breakdown (om_perf v3).
 * "mtl-probe: CA frame PASS" or "CA frame FAIL".
 *
 * SPDX-License-Identifier: MIT
 */
#include "runtime.h"
#include "om_perf.h"
#include "probe-imgset.h"

extern int g_ca_timing;

int mtl_probe_ca(id dev, void (*say)(const char *));
id mtl_probe_image_layer_pipeline(id dev, int miss, int blend);
int mtl_probe_cc(id dev, id q, void (*say)(const char *));     /* mtl-probe-cc.c */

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
static BOOL msg_b_sel(id o, const char *s, SEL a) { return ((BOOL (*)(id, SEL, SEL))objc_msgSend)(o, S(s), a); }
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

/* ------------------------------------------------------------ 7. CA frame timing */

int setenv(const char *name, const char *value, int overwrite);

#define CT_W 720
#define CT_H 1520
#define CT_DRAWS 50
#define CT_ICON 128
#define PF_UCHAR3 51            /* MTLDataTypeUChar3 */
#define VF_FLOAT4 31            /* MTLVertexFormatFloat4 */
#define VF_FLOAT2 29
#define VF_HALF4 27             /* MTLVertexFormatHalf4 (28 is Float: boot 103 drew colour x ~0) */
#define BF_ONE 1
#define BF_ONE_MINUS_SRC_ALPHA 5
#define IDX_UINT16 0
#define PRIM_TRIANGLE 3

struct ct_vtx {
	float pos[4];
	float uv[2];
	uint16_t color[4];      /* half4 */
};

static double
ct_ms(uint64_t ticks)
{
	static struct mach_timebase_info tb;
	if (tb.denom == 0) {
		(void)mach_timebase_info(&tb);
		if (tb.denom == 0) {
			tb.numer = tb.denom = 1;
		}
	}
	return (double)ticks * tb.numer / tb.denom / 1e6;
}

/* V ms with 3 decimals */
static void
say_ms3(const char *label, double v)
{
	uint64_t us = v > 0 ? (uint64_t)(v * 1000.0 + 0.5) : 0;
	char b[5] = { '.', (char)('0' + us % 1000 / 100), (char)('0' + us % 100 / 10), (char)('0' + us % 10), 0 };
	sayu(label, us / 1000);
	say(b);
}

/* Pipeline::Spec for an image layer on our device (docs/metal-ca-variants.md section 5,
 * TimgA2Xhf_Isrc/A1: all 58 constants, probe-imgset.h) and its vertex set (VfxU100Xh);
 * MISS != 0: the same set with fc_clamp_color 1 (no effect on BGRA8 texels), which the cache
 * does not have: the generic fallback (section 8; fc-host --miss checks it is a miss) */
static id
image_layer_pipeline(id dev, int miss, int blend)
{
	return mtl_probe_image_layer_pipeline(dev, miss, blend);
}

/* also mtl-probe-cc.c's (the Control Center-like frame) */
id
mtl_probe_image_layer_pipeline(id dev, int miss, int blend)
{
	id url = ((id (*)(id, SEL, id))objc_msgSend)(cls("NSURL"), S("fileURLWithPath:"),
	    str("/System/Library/Frameworks/QuartzCore.framework/default.metallib"));
	id err = NULL;
	id lib = ((id (*)(id, SEL, id, id *))objc_msgSend)(dev, S("newLibraryWithURL:error:"), url, &err);
	if (lib == NULL) {
		return NULL;
	}
	id fcv = msg_id(msg_id(cls("MTLFunctionConstantValues"), "alloc"), "init");
	for (unsigned i = 0; i < sizeof(pis_u8v); i++) {
		set_const(fcv, pis_u8[i], DT_UCHAR, pis_u8v[i]);
	}
	for (unsigned i = 0; i < sizeof(pis_b1v); i++) {
		set_const(fcv, pis_b1[i], DT_BOOL, miss && i == PIS_MISS_B1 ? 1 : pis_b1v[i]);
	}
	uint8_t op[4] = { 0, 0, 0, 0 };         /* uchar3 (CA stores 4 bytes) */
	((void (*)(id, SEL, const void *, uint64_t, id))objc_msgSend)(fcv, S("setConstantValue:type:withName:"), op,
	    PF_UCHAR3, str("fc_color_opcodes0"));
	((void (*)(id, SEL, const void *, uint64_t, id))objc_msgSend)(fcv, S("setConstantValue:type:withName:"), op,
	    PF_UCHAR3, str("fc_color_opcodes1"));
	id vcv = msg_id(msg_id(cls("MTLFunctionConstantValues"), "alloc"), "init");
	set_const(vcv, "fc_generic", DT_BOOL, 0);
	set_const(vcv, "fc_texcoord_count0", DT_UCHAR, 1);
	set_const(vcv, "fc_texcoord_count1", DT_UCHAR, 0);
	set_const(vcv, "fc_vertex_layout", DT_UCHAR, 0);
	id (*fn_cv)(id, SEL, id, id, id *) = (id (*)(id, SEL, id, id, id *))objc_msgSend;
	id ff = fn_cv(lib, S("newFunctionWithName:constantValues:error:"), str("fixed_frag_lph_cph"), fcv, &err);
	id vf = fn_cv(lib, S("newFunctionWithName:constantValues:error:"), str("fixed_vert_lph_spc"), vcv, &err);
	id ps = NULL;
	if (ff && vf) {
		id pd = msg_id(msg_id(cls("MTLRenderPipelineDescriptor"), "alloc"), "init");
		msg_v_id(pd, "setVertexFunction:", vf);
		msg_v_id(pd, "setFragmentFunction:", ff);
		id ca = msg_id_u64(msg_id(pd, "colorAttachments"), "objectAtIndexedSubscript:", 0);
		msg_v_u64(ca, "setPixelFormat:", PF_BGRA8);
		((void (*)(id, SEL, BOOL))objc_msgSend)(ca, S("setBlendingEnabled:"), blend ? YES : NO);
		msg_v_u64(ca, "setSourceRGBBlendFactor:", BF_ONE);
		msg_v_u64(ca, "setSourceAlphaBlendFactor:", BF_ONE);
		msg_v_u64(ca, "setDestinationRGBBlendFactor:", BF_ONE_MINUS_SRC_ALPHA);
		msg_v_u64(ca, "setDestinationAlphaBlendFactor:", BF_ONE_MINUS_SRC_ALPHA);
		id vd = msg_id(cls("MTLVertexDescriptor"), "vertexDescriptor");
		id as = msg_id(vd, "attributes");
		static const uint64_t fmt[4] = { VF_FLOAT4, VF_FLOAT2, 0, VF_HALF4 }, off[4] = { 0, 16, 0, 24 };
		for (uint64_t a = 0; a < 4; a++) {
			if (fmt[a]) {
				id at = msg_id_u64(as, "objectAtIndexedSubscript:", a);
				msg_v_u64(at, "setFormat:", fmt[a]);
				msg_v_u64(at, "setOffset:", off[a]);
				msg_v_u64(at, "setBufferIndex:", 0);
			}
		}
		msg_v_u64(msg_id_u64(msg_id(vd, "layouts"), "objectAtIndexedSubscript:", 0), "setStride:", sizeof(struct ct_vtx));
		msg_v_id(pd, "setVertexDescriptor:", vd);
		ps = ((id (*)(id, SEL, id, id *))objc_msgSend)(dev, S("newRenderPipelineStateWithDescriptor:error:"), pd, &err);
		msg_v(pd, "release");
	}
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
ct_texture(id dev, uint32_t w, uint32_t h, uint32_t px)
{
	id tex = new_tex(dev, PF_BGRA8, w, h, 0);
	uint32_t *b = tex ? malloc((size_t)w * h * 4u) : NULL;
	if (b == NULL) {
		return tex;
	}
	for (uint32_t i = 0; i < w * h; i++) {
		b[i] = px;
	}
	struct region rg = { 0, 0, 0, w, h, 1 };
	((void (*)(id, SEL, struct region, uint64_t, const void *, uint64_t))objc_msgSend)(tex,
	    S("replaceRegion:mipmapLevel:withBytes:bytesPerRow:"), rg, 0, b, (uint64_t)w * 4u);
	free(b);
	return tex;
}

struct ct_scene {
	id vb, ib, wall, icon[4], samp;
	float mvp[16], texmat[16], lod;
};

/* ------------------------------------------------------------ image layer filtering */

/*
 * "image layer filtering": CoreAnimation's own image-layer pipeline (fixed_frag_lph_cph
 * TimgA2Xhf_Isrc/A1, the shader every image, backdrop and blur result goes through) magnifies a 4x4
 * BGRA8 texture 16x into a 64x64 target with the sampler the test binds at index 0, as CA binds
 * img_samp_0 (setFragmentSamplerState:atIndex:). Each pixel against a CPU reference of Metal's
 * sampling (pixel centres, texel centres at (i + 0.5) / 4, clamp to edge): linear (bilinear
 * weights) within 3 per channel, then nearest exactly. Boot 150's blocky blurs: the shader cache put
 * fixed_frag's three constexpr samplers into slots 0..2, over img_samp_0/1, and the emitter replaced
 * the bound sampler with the constexpr one at slot 0 (nearest, repeat): the linear run then equals
 * the nearest reference (said in the line). Linear also checks the clamp at the edges (a repeat
 * sampler blends the opposite edge into the outer 8 pixels).
 *   mtl-probe: CA frame: image filter linear: status 4, 4096/4096 pixels within 3 of the bilinear
 *   reference (max error E at x,y), matching the nearest reference N
 */
#define IF_TW 4
#define IF_W 64

static uint32_t
if_texel(uint32_t i, uint32_t j)
{
	/* distinct, non-linear values per channel (B, G, R, A = 255) */
	static const uint8_t b[IF_TW] = { 0, 200, 40, 255 }, g[IF_TW] = { 255, 30, 180, 10 };
	uint32_t r = (i * 64u + j * 16u) & 0xffu;
	return 0xff000000u | r << 16 | (uint32_t)g[(i + j) & 3] << 8 | b[(i * 3u + j) & 3];
}

/* Metal's sampling of the IF_TW x IF_TW texture at the centre of target pixel (x, y), BGRA bytes */
static void
if_reference(uint32_t x, uint32_t y, int linear, double out[4])
{
	double u = (x + 0.5) / IF_W * IF_TW - 0.5, v = (y + 0.5) / IF_W * IF_TW - 0.5;
	if (!linear) {
		int i = (int)((x + 0.5) / IF_W * IF_TW), j = (int)((y + 0.5) / IF_W * IF_TW);
		uint32_t t = if_texel((uint32_t)i, (uint32_t)j);
		for (int c = 0; c < 4; c++) {
			out[c] = (t >> (8 * c)) & 0xffu;
		}
		return;
	}
	double fu = u - __builtin_floor(u), fv = v - __builtin_floor(v);
	int i0 = (int)__builtin_floor(u), j0 = (int)__builtin_floor(v);
	for (int c = 0; c < 4; c++) {
		out[c] = 0;
	}
	for (int k = 0; k < 4; k++) {
		int i = i0 + (k & 1), j = j0 + (k >> 1);
		i = i < 0 ? 0 : i > IF_TW - 1 ? IF_TW - 1 : i;  /* clamp to edge */
		j = j < 0 ? 0 : j > IF_TW - 1 ? IF_TW - 1 : j;
		double w = ((k & 1) ? fu : 1 - fu) * ((k >> 1) ? fv : 1 - fv);
		uint32_t t = if_texel((uint32_t)i, (uint32_t)j);
		for (int c = 0; c < 4; c++) {
			out[c] += w * ((t >> (8 * c)) & 0xffu);
		}
	}
}

/* one run: draw with a sampler of FILTER (0 nearest, 1 linear) at index 0; PASS when every pixel is within
 * TOL of the reference of the same filter */
static int
if_run(id dev, id q, id ps, id src, id vb, id ib, uint64_t filter)
{
	id sd = msg_id(msg_id(cls("MTLSamplerDescriptor"), "alloc"), "init");
	msg_v_u64(sd, "setMinFilter:", filter);
	msg_v_u64(sd, "setMagFilter:", filter);
	msg_v_u64(sd, "setSAddressMode:", 0);   /* ClampToEdge, as CA's backdrops */
	msg_v_u64(sd, "setTAddressMode:", 0);
	id samp = ((id (*)(id, SEL, id))objc_msgSend)(dev, S("newSamplerStateWithDescriptor:"), sd);
	msg_v(sd, "release");
	id dst = new_tex(dev, PF_BGRA8, IF_W, IF_W, 0);
	if (samp == NULL || dst == NULL) {
		say("mtl-probe: CA frame: image filter: no sampler or target\n");
		return 0;
	}
	float mvp[16], texmat[16], lod = 0;
	for (int i = 0; i < 16; i++) {
		mvp[i] = texmat[i] = (i % 5 == 0) ? 1.0f : 0.0f;
	}
	texmat[1] = 1.0f; /* fixed_vert_lph_spc: tc = uv * texture_matrix.xy + texture_matrix.zw (buffer 3, docs/metal-m7-validation.md): (1, 1, 0, 0) */
	id cb = msg_id(q, "commandBuffer");
	id rpd = msg_id(cls("MTLRenderPassDescriptor"), "renderPassDescriptor");
	id ca = msg_id_u64(msg_id(rpd, "colorAttachments"), "objectAtIndexedSubscript:", 0);
	msg_v_id(ca, "setTexture:", dst);
	msg_v_u64(ca, "setLoadAction:", LOAD_CLEAR);
	msg_v_u64(ca, "setStoreAction:", STORE_STORE);
	struct cc4 magenta = { 1, 0, 1, 1 };
	((void (*)(id, SEL, struct cc4))objc_msgSend)(ca, S("setClearColor:"), magenta);
	id enc = ((id (*)(id, SEL, id))objc_msgSend)(cb, S("renderCommandEncoderWithDescriptor:"), rpd);
	struct vp6 vp = { 0, 0, IF_W, IF_W, 0, 1 };
	((void (*)(id, SEL, struct vp6))objc_msgSend)(enc, S("setViewport:"), vp);
	msg_v_id(enc, "setRenderPipelineState:", ps);
	void (*set_buf)(id, SEL, id, uint64_t, uint64_t) = (void (*)(id, SEL, id, uint64_t, uint64_t))objc_msgSend;
	void (*set_bytes)(id, SEL, const void *, uint64_t, uint64_t) =
	    (void (*)(id, SEL, const void *, uint64_t, uint64_t))objc_msgSend;
	void (*set_obj)(id, SEL, id, uint64_t) = (void (*)(id, SEL, id, uint64_t))objc_msgSend;
	set_buf(enc, S("setVertexBuffer:offset:atIndex:"), vb, 0, 0);
	set_bytes(enc, S("setVertexBytes:length:atIndex:"), mvp, sizeof(mvp), 2);
	set_bytes(enc, S("setVertexBytes:length:atIndex:"), texmat, sizeof(texmat), 3);
	set_bytes(enc, S("setFragmentBytes:length:atIndex:"), &lod, sizeof(lod), 2);
	set_obj(enc, S("setFragmentSamplerState:atIndex:"), samp, 0);
	set_obj(enc, S("setFragmentTexture:atIndex:"), src, 3);
	((void (*)(id, SEL, uint64_t, uint64_t, uint64_t, id, uint64_t))objc_msgSend)(enc,
	    S("drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:"), PRIM_TRIANGLE, 6, IDX_UINT16,
	    ib, 0);
	msg_v(enc, "endEncoding");
	msg_v(cb, "commit");
	msg_v(cb, "waitUntilCompleted");
	uint64_t st = msg_u64(cb, "status");
	static uint32_t px[IF_W * IF_W];
	struct region rg = { 0, 0, 0, IF_W, IF_W, 1 };
	((void (*)(id, SEL, void *, uint64_t, struct region, uint64_t))objc_msgSend)(dst,
	    S("getBytes:bytesPerRow:fromRegion:mipmapLevel:"), px, IF_W * 4, rg, 0);
	/* within 3 of the own reference (half-precision shader, 8-bit target); and how many pixels equal the
	 * other filter's reference within 1 (a linear run that matches nearest everywhere is the boot 150 bug) */
	uint32_t good = 0, other = 0, ex = 0, ey = 0;
	double emax = 0;
	for (uint32_t y = 0; y < IF_W; y++) {
		for (uint32_t x = 0; x < IF_W; x++) {
			double want[4], alt[4], e = 0, ea = 0;
			if_reference(x, y, (int)filter, want);
			if_reference(x, y, !filter, alt);
			uint32_t p = px[y * IF_W + x];
			for (int c = 0; c < 4; c++) {
				double g = (p >> (8 * c)) & 0xffu;
				double d = g > want[c] ? g - want[c] : want[c] - g, da = g > alt[c] ? g - alt[c] : alt[c] - g;
				e = d > e ? d : e;
				ea = da > ea ? da : ea;
			}
			good += e <= 3.0;
			other += ea <= 1.0;
			if (e > emax) {
				emax = e, ex = x, ey = y;
			}
		}
	}
	sayu(filter ? "mtl-probe: CA frame: image filter linear (4x4 texture magnified 16x, clamp to edge): status "
		    : "mtl-probe: CA frame: image filter nearest (4x4 texture magnified 16x): status ", st);
	sayu(", ", good);
	sayu("/", IF_W * IF_W);
	say(filter ? " pixels within 3 of the bilinear reference (max error " : " pixels within 3 of the nearest reference (max error ");
	sayu("", (uint64_t)(emax + 0.5));
	sayu(" at ", ex);
	sayu(",", ey);
	sayu("), ", other);
	say(filter ? " match the nearest reference" : " match the bilinear reference");
	sayx("; pixel[0] ", px[0]);
	sayx(" pixel[8,8] ", px[8 * IF_W + 8]);
	say("\n");
	msg_v(samp, "release");
	msg_v(dst, "release");
	return st == CB_COMPLETED && good == IF_W * IF_W;
}

static int
image_filter(id dev, id q)
{
	static struct ct_vtx v[4];
	static const uint16_t ix[6] = { 0, 1, 2, 2, 1, 3 };
	for (uint32_t k = 0; k < 4; k++) {
		v[k].pos[0] = (k & 1) ? 1.0f : -1.0f;
		v[k].pos[1] = (k & 2) ? -1.0f : 1.0f;
		v[k].pos[2] = 0;
		v[k].pos[3] = 1;
		v[k].uv[0] = (k & 1) ? 1.0f : 0.0f;
		v[k].uv[1] = (k & 2) ? 1.0f : 0.0f;
		v[k].color[0] = v[k].color[1] = v[k].color[2] = v[k].color[3] = 0x3c00;      /* half 1.0 */
	}
	id (*newbuf)(id, SEL, const void *, uint64_t, uint64_t) = (id (*)(id, SEL, const void *, uint64_t, uint64_t))objc_msgSend;
	id vb = newbuf(dev, S("newBufferWithBytes:length:options:"), v, sizeof(v), 0);
	id ib = newbuf(dev, S("newBufferWithBytes:length:options:"), ix, sizeof(ix), 0);
	id src = new_tex(dev, PF_BGRA8, IF_TW, IF_TW, 0);
	id ps = image_layer_pipeline(dev, 0, 0);
	int ok = 0;
	if (vb && ib && src && ps) {
		static uint32_t t[IF_TW * IF_TW];
		for (uint32_t j = 0; j < IF_TW; j++) {
			for (uint32_t i = 0; i < IF_TW; i++) {
				t[j * IF_TW + i] = if_texel(i, j);
			}
		}
		struct region rg = { 0, 0, 0, IF_TW, IF_TW, 1 };
		((void (*)(id, SEL, struct region, uint64_t, const void *, uint64_t))objc_msgSend)(src,
		    S("replaceRegion:mipmapLevel:withBytes:bytesPerRow:"), rg, 0, t, IF_TW * 4);
		ok = if_run(dev, q, ps, src, vb, ib, 1);
		ok &= if_run(dev, q, ps, src, vb, ib, 0);
	} else {
		say("mtl-probe: CA frame: image filter: no image-layer pipeline (TimgA2Xhf_Isrc/A1), texture or buffers\n");
	}
	if (ps) {
		msg_v(ps, "release");
	}
	if (src) {
		msg_v(src, "release");
	}
	if (vb) {
		msg_v(vb, "release");
	}
	if (ib) {
		msg_v(ib, "release");
	}
	return result("image layer filtering (sampler at img_samp_0, CPU reference)", ok);
}

/* one frame: CT_DRAWS image layers (a full-screen wallpaper, then 128x128 icons on a
 * 5-column grid), source-over blending, into TEX; the encode time in *ENC_MS */
struct sc4 {
	uint64_t x, y, w, h;
};

/* the frame of ct_frame with loadAction LOAD and, if SCISSOR, that scissor rectangle on every draw */
static id
ct_frame_ex(id q, id tex, id ps, const struct ct_scene *sc, double *enc_ms, uint64_t load, const struct sc4 *scissor);

static id
ct_frame(id q, id tex, id ps, const struct ct_scene *sc, double *enc_ms)
{
	return ct_frame_ex(q, tex, ps, sc, enc_ms, LOAD_CLEAR, NULL);
}

static id
ct_frame_ex(id q, id tex, id ps, const struct ct_scene *sc, double *enc_ms, uint64_t load, const struct sc4 *scissor)
{
	uint64_t t0 = mach_absolute_time();
	id cb = msg_id(q, "commandBuffer");
	id rpd = msg_id(cls("MTLRenderPassDescriptor"), "renderPassDescriptor");
	id ca = msg_id_u64(msg_id(rpd, "colorAttachments"), "objectAtIndexedSubscript:", 0);
	msg_v_id(ca, "setTexture:", tex);
	msg_v_u64(ca, "setLoadAction:", load);
	msg_v_u64(ca, "setStoreAction:", STORE_STORE);
	struct cc4 black = { 0, 0, 0, 1 };
	((void (*)(id, SEL, struct cc4))objc_msgSend)(ca, S("setClearColor:"), black);
	id enc = ((id (*)(id, SEL, id))objc_msgSend)(cb, S("renderCommandEncoderWithDescriptor:"), rpd);
	struct vp6 vp = { 0, 0, CT_W, CT_H, 0, 1 };
	((void (*)(id, SEL, struct vp6))objc_msgSend)(enc, S("setViewport:"), vp);
	msg_v_id(enc, "setRenderPipelineState:", ps);
	if (scissor) {
		((void (*)(id, SEL, struct sc4))objc_msgSend)(enc, S("setScissorRect:"), *scissor);
	}
	void (*set_buf)(id, SEL, id, uint64_t, uint64_t) = (void (*)(id, SEL, id, uint64_t, uint64_t))objc_msgSend;
	void (*set_bytes)(id, SEL, const void *, uint64_t, uint64_t) =
	    (void (*)(id, SEL, const void *, uint64_t, uint64_t))objc_msgSend;
	void (*set_tex)(id, SEL, id, uint64_t) = (void (*)(id, SEL, id, uint64_t))objc_msgSend;
	void (*draw)(id, SEL, uint64_t, uint64_t, uint64_t, id, uint64_t) =
	    (void (*)(id, SEL, uint64_t, uint64_t, uint64_t, id, uint64_t))objc_msgSend;
	set_buf(enc, S("setVertexBuffer:offset:atIndex:"), sc->vb, 0, 0);
	set_bytes(enc, S("setVertexBytes:length:atIndex:"), sc->mvp, sizeof(sc->mvp), 2);
	set_bytes(enc, S("setVertexBytes:length:atIndex:"), sc->texmat, sizeof(sc->texmat), 3);
	set_bytes(enc, S("setFragmentBytes:length:atIndex:"), &sc->lod, sizeof(sc->lod), 2);
	set_tex(enc, S("setFragmentSamplerState:atIndex:"), sc->samp, 0);
	for (uint64_t d = 0; d < CT_DRAWS; d++) {
		set_tex(enc, S("setFragmentTexture:atIndex:"), d ? sc->icon[d & 3] : sc->wall, 3);
		draw(enc, S("drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:"), PRIM_TRIANGLE, 6,
		    IDX_UINT16, sc->ib, d * 12);
	}
	msg_v(enc, "endEncoding");
	*enc_ms = ct_ms(mach_absolute_time() - t0);
	return cb;
}

/*
 * "scanout dirty publish" (surface.c OCEANMETAL_SCANOUT_DIRTY): a 720x1520 'BGRA' IOSurface made the
 * display's scanout surface (-oceanSetScanoutSurfaceID:, as in mtl-probe-surf.c), frame A drawn into
 * it (clear + the 50 layers: published whole), then the surface itself scribbled over by the CPU (as
 * the kernel's present copy of another swap surface overwrites the panel), then frame B: the same
 * draws, loadAction Load, scissor 64x64 at (64, 64). Only that square may be published: inside it the
 * surface must hold frame A's pixels again, outside it the scribble must stay. With
 * OCEANMETAL_SCANOUT_DIRTY=0 in the environment the whole frame is published (outside = frame A).
 */
static int
ca_scan_dirty(id dev, id q, id ps, const struct ct_scene *sc)
{
	if (!((BOOL (*)(id, SEL, SEL))objc_msgSend)(dev, S("respondsToSelector:"), S("oceanSetScanoutSurfaceID:"))) {
		return result("scanout dirty publish (no -oceanSetScanoutSurfaceID:)", 0);
	}
	id props = msg_id(cls("NSMutableDictionary"), "dictionary");
	dict_set_u32(props, "IOSurfaceWidth", CT_W);
	dict_set_u32(props, "IOSurfaceHeight", CT_H);
	dict_set_u32(props, "IOSurfaceBytesPerElement", 4);
	dict_set_u32(props, "IOSurfaceBytesPerRow", CT_W * 4);
	dict_set_u32(props, "IOSurfacePixelFormat", 0x42475241u);     /* 'BGRA' */
	IOSurfaceRef s = IOSurfaceCreate((CFTypeRef)props);
	if (s == NULL) {
		return result("scanout dirty publish (IOSurfaceCreate)", 0);
	}
	((void (*)(id, SEL, uint32_t))objc_msgSend)(dev, S("oceanSetScanoutSurfaceID:"), IOSurfaceGetID(s));
	id td = ((id (*)(id, SEL, uint64_t, uint64_t, uint64_t, BOOL))objc_msgSend)(cls("MTLTextureDescriptor"),
	    S("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"), PF_BGRA8, CT_W, CT_H, NO);
	msg_v_u64(td, "setUsage:", USAGE_RT_READ);
	id tex = ((id (*)(id, SEL, id, IOSurfaceRef, uint64_t))objc_msgSend)(dev, S("newTextureWithDescriptor:iosurface:plane:"),
	    td, s, 0);
	((void (*)(id, SEL, uint32_t))objc_msgSend)(dev, S("oceanSetScanoutSurfaceID:"), 0);
	uint32_t *a = malloc((size_t)CT_W * CT_H * 4u);
	int ok = tex != NULL && a != NULL;
	double e1;
	uint64_t st = 0, in_bad = 0, out_kept = 0, out_a = 0, nin = 0, nout = 0;
	if (ok) {
		void *pool = objc_autoreleasePoolPush();
		id cb = ct_frame(q, tex, ps, sc, &e1);
		msg_v(cb, "commit");
		msg_v(cb, "waitUntilCompleted");
		st = msg_u64(cb, "status");
		objc_autoreleasePoolPop(pool);
		(void)IOSurfaceLock(s, 0, NULL);
		uint8_t *base = IOSurfaceGetBaseAddress(s);
		size_t bpr = IOSurfaceGetBytesPerRow(s);
		for (uint32_t y = 0; y < CT_H; y++) {
			uint32_t *row = (uint32_t *)(void *)(base + (size_t)y * bpr);
			for (uint32_t x = 0; x < CT_W; x++) {
				a[(size_t)y * CT_W + x] = row[x];
				row[x] = 0x5a5a5a5au;   /* the scribble */
			}
		}
		(void)IOSurfaceUnlock(s, 0, NULL);
		pool = objc_autoreleasePoolPush();
		struct sc4 sq = { 64, 64, 64, 64 };
		cb = ct_frame_ex(q, tex, ps, sc, &e1, 1 /* Load */, &sq);
		msg_v(cb, "commit");
		msg_v(cb, "waitUntilCompleted");
		if (msg_u64(cb, "status") != 4) {
			st = msg_u64(cb, "status");
		}
		objc_autoreleasePoolPop(pool);
		(void)IOSurfaceLock(s, 1, NULL);
		for (uint32_t y = 0; y < CT_H; y++) {
			const uint32_t *row = (const uint32_t *)(const void *)(base + (size_t)y * bpr);
			for (uint32_t x = 0; x < CT_W; x++) {
				int in = x >= 64 && x < 128 && y >= 64 && y < 128;
				uint32_t v = row[x], want = a[(size_t)y * CT_W + x];
				if (in) {
					nin++;
					in_bad += v != want;
				} else {
					nout++;
					out_kept += v == 0x5a5a5a5au;
					out_a += v == want;
				}
			}
		}
		(void)IOSurfaceUnlock(s, 1, NULL);
	}
	const char *env = getenv("OCEANMETAL_SCANOUT_DIRTY");
	int whole = env && env[0] == '0' && env[1] == 0;
	sayu("mtl-probe: CA frame: scanout dirty publish: frame A status ", st);
	sayu(", frame B (Load, scissor 64x64): inside wrong ", in_bad);
	sayu(" of ", nin);
	sayu(", outside scribble kept ", out_kept);
	sayu(" / frame A ", out_a);
	sayu(" of ", nout);
	say(whole ? " (OCEANMETAL_SCANOUT_DIRTY=0: the whole frame expected)\n" : " (only the square published)\n");
	ok &= st == 4 && in_bad == 0 && (whole ? out_a == nout : out_kept == nout);
	free(a);
	if (tex) {
		msg_v(tex, "release");
	}
	CFRelease(s);
	return result("scanout dirty publish", ok);
}

/*
 * "tiled scanout" (tscan.c, OCEANMETAL_TILED_SCANOUT, docs/60fps-plan.md section 10.4): two 720x1520
 * 'BGRA' IOSurfaces made the display's scanout surface in turn; the first texture's private copy drawn
 * linear (-oceanSetTiledScanout:NO), the second's in TILE5_3 (YES). Both get the same sequence:
 *  A  clear + the 50 layers (the clear quad into the tiled form, the first frame's retile of the panel
 *     copy), published;
 *  T  10 frames loadAction Load source-over, 10 opaque: GPU ms per frame (the publish included: a bit
 *     copy linear, an untile tiled);
 *  B  a GPU blit (copyFromTexture: 256x256 at (100, 200) into a texture: the 2D engine reads the tiled
 *     form) and a CPU step (copyFromTexture:...toBuffer: 1028 bytes a row: untiled in the range before);
 *  R  one more Load frame, then getBytes: of the texture (tiled: a command buffer of the driver's own
 *     untiles it first);
 *  W  replaceRegion: of a 64x64 block at (300, 600) (the linear form is the newer one), then a frame with
 *     loadAction Load and scissor 64x64 at (64, 64): retiled, published whole, the block on the panel.
 * Panels, readbacks and copies must be equal pixel for pixel between the two.
 */
struct o3 {
	uint64_t x, y, z;
};

static IOSurfaceRef
ts_surface(void)
{
	id props = msg_id(cls("NSMutableDictionary"), "dictionary");
	dict_set_u32(props, "IOSurfaceWidth", CT_W);
	dict_set_u32(props, "IOSurfaceHeight", CT_H);
	dict_set_u32(props, "IOSurfaceBytesPerElement", 4);
	dict_set_u32(props, "IOSurfaceBytesPerRow", CT_W * 4);
	dict_set_u32(props, "IOSurfacePixelFormat", 0x42475241u);     /* 'BGRA' */
	return IOSurfaceCreate((CFTypeRef)props);
}

/* one frame into TEX (LOAD, SCISSOR as ct_frame_ex), committed and waited for: GPU ms, *ST its status */
static double
ts_frame(id q, id tex, id ps, const struct ct_scene *sc, uint64_t load, const struct sc4 *scissor, uint64_t *st)
{
	double e1;
	void *pool = objc_autoreleasePoolPush();
	id cb = ct_frame_ex(q, tex, ps, sc, &e1, load, scissor);
	msg_v(cb, "commit");
	msg_v(cb, "waitUntilCompleted");
	double (*md)(id, SEL) = (double (*)(id, SEL))objc_msgSend;
	double g = (md(cb, S("GPUEndTime")) - md(cb, S("GPUStartTime"))) * 1000.0;
	if (msg_u64(cb, "status") != CB_COMPLETED) {
		*st = msg_u64(cb, "status");
	}
	objc_autoreleasePoolPop(pool);
	return g;
}

/* pixels of A and B (N words) that are equal */
static uint64_t
ts_eq(const uint32_t *a, const uint32_t *b, uint64_t n)
{
	uint64_t k = 0;
	for (uint64_t i = 0; i < n; i++) {
		k += a[i] == b[i];
	}
	return k;
}

/* the panel surface S into OUT (CT_W x CT_H) */
static void
ts_panel(IOSurfaceRef s, uint32_t *out)
{
	(void)IOSurfaceLock(s, 1, NULL);
	const uint8_t *base = IOSurfaceGetBaseAddress(s);
	size_t bpr = IOSurfaceGetBytesPerRow(s);
	for (uint32_t y = 0; y < CT_H; y++) {
		const uint32_t *row = (const uint32_t *)(const void *)(base + (size_t)y * bpr);
		for (uint32_t x = 0; x < CT_W; x++) {
			out[(size_t)y * CT_W + x] = row[x];
		}
	}
	(void)IOSurfaceUnlock(s, 1, NULL);
}

/*
 * "tiled layout" (boot 167: the draws' TILE5_3 frames came back wrong through the 2D untile, while the
 * 2D engine's own TILE5_3 copies sample right, mtl-probe TILED). A 768x1536 BGRA8 texture P whose texel
 * (x, y) holds x | y << 10 (alpha 255) is written TILE5_3 two ways: by a draw (one full-screen quad,
 * nearest, blending off, into a -oceanSetTiledTarget: texture: RB) and by the 2D engine
 * (-oceanTileTexture:toTexture:: 2D). Each is read back three ways: raw (getBytes: of the tiled texture
 * is its memory as it lies), untiled by the 2D engine, and sampled (a draw into a linear texture, TEX
 * TILE_MODE 3). For OCEANMETAL_TILE_2D_MODE 0..7 (-oceanSetTile2DMode:): which of RB/2D -> untile /
 * sample are exact, and whether RB's raw memory equals 2D's. Mode 0 (today's) also prints the layouts:
 * the byte offset of each coordinate bit's texel and the first texels where RB and 2D differ.
 */
#define TL_W 768u
#define TL_H 1536u
static uint32_t tl_val(uint32_t x, uint32_t y) { return 0xff000000u | y << 10 | x; }

/* one draw (quad 0, full screen) sampling SRC into DST (W x H), blending off, DontCare */
static uint64_t
tl_draw(id q, id src, id dst, id ps, const struct ct_scene *sc)
{
	void *pool = objc_autoreleasePoolPush();
	id cb = msg_id(q, "commandBuffer");
	id rpd = msg_id(cls("MTLRenderPassDescriptor"), "renderPassDescriptor");
	id ca = msg_id_u64(msg_id(rpd, "colorAttachments"), "objectAtIndexedSubscript:", 0);
	msg_v_id(ca, "setTexture:", dst);
	msg_v_u64(ca, "setLoadAction:", 0);
	msg_v_u64(ca, "setStoreAction:", STORE_STORE);
	id enc = ((id (*)(id, SEL, id))objc_msgSend)(cb, S("renderCommandEncoderWithDescriptor:"), rpd);
	struct vp6 vp = { 0, 0, TL_W, TL_H, 0, 1 };
	((void (*)(id, SEL, struct vp6))objc_msgSend)(enc, S("setViewport:"), vp);
	msg_v_id(enc, "setRenderPipelineState:", ps);
	((void (*)(id, SEL, id, uint64_t, uint64_t))objc_msgSend)(enc, S("setVertexBuffer:offset:atIndex:"), sc->vb, 0, 0);
	void (*set_bytes)(id, SEL, const void *, uint64_t, uint64_t) =
	    (void (*)(id, SEL, const void *, uint64_t, uint64_t))objc_msgSend;
	set_bytes(enc, S("setVertexBytes:length:atIndex:"), sc->mvp, sizeof(sc->mvp), 2);
	set_bytes(enc, S("setVertexBytes:length:atIndex:"), sc->texmat, sizeof(sc->texmat), 3);
	set_bytes(enc, S("setFragmentBytes:length:atIndex:"), &sc->lod, sizeof(sc->lod), 2);
	((void (*)(id, SEL, id, uint64_t))objc_msgSend)(enc, S("setFragmentSamplerState:atIndex:"), sc->samp, 0);
	((void (*)(id, SEL, id, uint64_t))objc_msgSend)(enc, S("setFragmentTexture:atIndex:"), src, 3);
	((void (*)(id, SEL, uint64_t, uint64_t, uint64_t, id, uint64_t))objc_msgSend)(enc,
	    S("drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:"), PRIM_TRIANGLE, 6, IDX_UINT16, sc->ib, 0);
	msg_v(enc, "endEncoding");
	msg_v(cb, "commit");
	msg_v(cb, "waitUntilCompleted");
	uint64_t st = msg_u64(cb, "status");
	objc_autoreleasePoolPop(pool);
	return st;
}

/* one blit-encoder call SEL(src, dst) */
static uint64_t
tl_blit(id q, const char *sel, id src, id dst)
{
	void *pool = objc_autoreleasePoolPush();
	id cb = msg_id(q, "commandBuffer");
	id be = msg_id(cb, "blitCommandEncoder");
	((void (*)(id, SEL, id, id))objc_msgSend)(be, S(sel), src, dst);
	msg_v(be, "endEncoding");
	msg_v(cb, "commit");
	msg_v(cb, "waitUntilCompleted");
	uint64_t st = msg_u64(cb, "status");
	objc_autoreleasePoolPop(pool);
	return st;
}

static void
tl_read(id tex, uint32_t *out)
{
	struct region rg = { 0, 0, 0, TL_W, TL_H, 1 };
	((void (*)(id, SEL, void *, uint64_t, struct region, uint64_t))objc_msgSend)(tex,
	    S("getBytes:bytesPerRow:fromRegion:mipmapLevel:"), out, (uint64_t)TL_W * 4u, rg, 0);
}

/* RAW (a tiled image's memory) -> OFF[y * TL_W + x] = byte offset of texel (x, y), ~0u where no dword
 * holds it; returns the dwords that hold no pattern texel */
static uint64_t
tl_map(const uint32_t *raw, uint32_t *off)
{
	uint64_t junk = 0, n = (uint64_t)TL_W * TL_H;
	for (uint64_t i = 0; i < n; i++) {
		off[i] = ~0u;
	}
	for (uint64_t i = 0; i < n; i++) {
		uint32_t v = raw[i], x = v & 1023u, y = (v >> 10) & 0x3fffu;
		if ((v >> 24) != 0xffu || x >= TL_W || y >= TL_H) {
			junk++;
		} else {
			off[(size_t)y * TL_W + x] = (uint32_t)(i * 4u);
		}
	}
	return junk;
}

/* the offsets of texels (1 << b, 0) and (0, 1 << b), and how many texels follow their xor */
static void
tl_say_layout(const char *name, const uint32_t *off)
{
	say("mtl-probe: CA frame: tiled layout: ");
	say(name);
	sayx(": (0,0) at ", off[0]);
	for (uint32_t b = 0; (1u << b) < TL_W; b++) {
		sayu(", x", 1u << b);
		sayx(" ", off[1u << b]);
	}
	for (uint32_t b = 0; (1u << b) < TL_H; b++) {
		sayu(", y", 1u << b);
		sayx(" ", off[(size_t)(1u << b) * TL_W]);
	}
	uint64_t lin = 0;
	for (uint32_t y = 0; y < TL_H; y++) {
		for (uint32_t x = 0; x < TL_W; x++) {
			uint32_t e = off[0];
			for (uint32_t b = 0; (1u << b) < TL_W; b++) {
				e ^= (x >> b & 1u) ? off[1u << b] ^ off[0] : 0;
			}
			for (uint32_t b = 0; (1u << b) < TL_H; b++) {
				e ^= (y >> b & 1u) ? off[(size_t)(1u << b) * TL_W] ^ off[0] : 0;
			}
			lin += off[(size_t)y * TL_W + x] == e;
		}
	}
	sayu("; texels at the xor of their bits' offsets ", lin);
	sayu("/", (uint64_t)TL_W * TL_H);
	say("\n");
}

/* OUT against REF (NULL: the pattern): texels equal; with SAY, a summary line: rows and columns that are
 * all right, the first wrong row / column, the first wrong texel (expected / got) */
static uint64_t
tl_cmp(const char *what, const uint32_t *out, const uint32_t *ref, int say_it)
{
	uint64_t k = 0, rows_ok = 0, cols_ok = 0;
	uint32_t fx = ~0u, fy = ~0u, frow = ~0u, fcol = ~0u;
	static uint8_t col_bad[TL_W];
	for (uint32_t x = 0; x < TL_W; x++) {
		col_bad[x] = 0;
	}
	for (uint32_t y = 0; y < TL_H; y++) {
		int row_bad = 0;
		for (uint32_t x = 0; x < TL_W; x++) {
			size_t i = (size_t)y * TL_W + x;
			uint32_t want = ref ? ref[i] : tl_val(x, y);
			if (out[i] == want) {
				k++;
				continue;
			}
			row_bad = 1;
			col_bad[x] = 1;
			if (fx == ~0u) {
				fx = x, fy = y;
			}
		}
		rows_ok += !row_bad;
		if (row_bad && frow == ~0u) {
			frow = y;
		}
	}
	for (uint32_t x = 0; x < TL_W; x++) {
		cols_ok += !col_bad[x];
		if (col_bad[x] && fcol == ~0u) {
			fcol = x;
		}
	}
	if (say_it) {
		say("mtl-probe: CA frame: tiled layout: ");
		say(what);
		sayu(": exact ", k);
		sayu("/", (uint64_t)TL_W * TL_H);
		sayu(", rows all right ", rows_ok);
		sayu("/", TL_H);
		sayu(", columns all right ", cols_ok);
		sayu("/", TL_W);
		if (fx != ~0u) {
			sayu("; first wrong row ", frow);
			sayu(", column ", fcol);
			sayu(", texel (", fx);
			sayu(",", fy);
			size_t i = (size_t)fy * TL_W + fx;
			sayx("): expected ", ref ? ref[i] : tl_val(fx, fy));
			sayx(" got ", out[i]);
			if ((out[i] >> 24) == 0xffu) {
				sayu(" (pattern texel ", out[i] & 1023u);
				sayu(",", (out[i] >> 10) & 0x3fffu);
				say(")");
			}
		}
		say("\n");
	}
	return k;
}

static int
ca_tiled_layout(id dev, id q, const struct ct_scene *sc)
{
	if (!msg_b_sel(dev, "respondsToSelector:", S("oceanSetTile2DMode:"))) {
		return result("tiled layout (no -oceanSetTile2DMode:)", 0);
	}
	uint64_t n = (uint64_t)TL_W * TL_H;
	id ps = image_layer_pipeline(dev, 0, 0);
	id pat = new_tex(dev, PF_BGRA8, TL_W, TL_H, 0), rb = new_tex(dev, PF_BGRA8, TL_W, TL_H, 0);
	id b2 = new_tex(dev, PF_BGRA8, TL_W, TL_H, 0), lin = new_tex(dev, PF_BGRA8, TL_W, TL_H, 0);
	id lin0 = new_tex(dev, PF_BGRA8, TL_W, TL_H, 0), b2r = new_tex(dev, PF_BGRA8, TL_W, TL_H, 0);
	uint32_t *buf = malloc(n * 4u), *raw_rb = malloc(n * 4u), *raw_2d = malloc(n * 4u), *raw_2dr = malloc(n * 4u);
	uint32_t *ref_d = malloc(n * 4u), *ref_dd = malloc(n * 4u), *off_rb = malloc(n * 4u), *off_2d = malloc(n * 4u);
	BOOL t1 = rb && ((BOOL (*)(id, SEL, id))objc_msgSend)(dev, S("oceanSetTiledTarget:"), rb);
	BOOL t2 = b2 && ((BOOL (*)(id, SEL, id))objc_msgSend)(dev, S("oceanSetTiledTarget:"), b2);
	BOOL t3 = b2r && ((BOOL (*)(id, SEL, id))objc_msgSend)(dev, S("oceanSetTiledTarget:"), b2r);
	int ok = ps && pat && lin && lin0 && buf && raw_rb && raw_2d && raw_2dr && ref_d && ref_dd && off_rb && off_2d && t1 &&
	    t2 && t3;
	int best = -1, base_exact = 0;
	uint64_t st = CB_COMPLETED;
	for (uint32_t y = 0; ok && y < TL_H; y++) {
		for (uint32_t x = 0; x < TL_W; x++) {
			buf[(size_t)y * TL_W + x] = tl_val(x, y);
		}
	}
	if (ok) {
		struct region all = { 0, 0, 0, TL_W, TL_H, 1 };
		((void (*)(id, SEL, struct region, uint64_t, const void *, uint64_t))objc_msgSend)(pat,
		    S("replaceRegion:mipmapLevel:withBytes:bytesPerRow:"), all, 0, buf, (uint64_t)TL_W * 4u);
		/* the references the tiled runs are compared with: what the same draw writes into a linear
		 * texture (REF_D: whatever the sampling does, the tiled target must get the same) and what a draw
		 * sampling that linear result writes (REF_DD: for the tiled target sampled) */
		st |= tl_draw(q, pat, lin0, ps, sc) ^ CB_COMPLETED;
		tl_read(lin0, ref_d);
		base_exact = tl_cmp("pattern drawn into a linear texture (the draw itself, against the pattern)", ref_d, NULL, 1) == n;
		st |= tl_draw(q, lin0, lin, ps, sc) ^ CB_COMPLETED;
		tl_read(lin, ref_dd);
		(void)tl_cmp("that linear result drawn again (against itself)", ref_dd, ref_d, 1);
		/* the 2D engine's own round trip on the linear draw's result: the reference of RB's memory */
	}
	for (int m = 0; ok && m < 8; m++) {
		((void (*)(id, SEL, int))objc_msgSend)(dev, S("oceanSetTile2DMode:"), m);
		uint64_t e[5];
		st |= tl_draw(q, pat, rb, ps, sc) ^ CB_COMPLETED;                         /* RB writes TILE5_3 */
		st |= tl_blit(q, "oceanTileTexture:toTexture:", pat, b2) ^ CB_COMPLETED;   /* 2D writes TILE5_3 */
		st |= tl_blit(q, "oceanTileTexture:toTexture:", lin0, b2r) ^ CB_COMPLETED; /* 2D tiles the draw's result */
		tl_read(rb, raw_rb);
		tl_read(b2, raw_2d);
		tl_read(b2r, raw_2dr);
		e[4] = ts_eq(raw_rb, raw_2dr, n);
		st |= tl_blit(q, "oceanUntileTexture:toTexture:", rb, lin) ^ CB_COMPLETED;
		tl_read(lin, buf);
		e[0] = tl_cmp("RB -> 2D untile (against the linear draw)", buf, ref_d, m == 0);
		st |= tl_blit(q, "oceanUntileTexture:toTexture:", b2, lin) ^ CB_COMPLETED;
		tl_read(lin, buf);
		e[1] = tl_cmp("2D -> 2D untile (against the pattern)", buf, NULL, m == 0);
		st |= tl_draw(q, rb, lin, ps, sc) ^ CB_COMPLETED;
		tl_read(lin, buf);
		e[2] = tl_cmp("RB -> sampled (against the linear draw drawn again)", buf, ref_dd, m == 0);
		st |= tl_draw(q, b2, lin, ps, sc) ^ CB_COMPLETED;
		tl_read(lin, buf);
		e[3] = tl_cmp("2D -> sampled (against the linear draw)", buf, ref_d, m == 0);
		sayu("mtl-probe: CA frame: tiled layout: OCEANMETAL_TILE_2D_MODE ", (uint64_t)m);
		sayu(": RB -> 2D untile ", e[0]);
		sayu(", 2D -> 2D untile ", e[1]);
		sayu(", RB -> sampled ", e[2]);
		sayu(", 2D -> sampled ", e[3]);
		sayu(", RB memory = 2D memory of the same image ", e[4]);
		sayu(" (of ", n);
		say(")\n");
		if (e[0] == n && e[1] == n && e[2] == n && e[3] == n && best < 0) {
			best = m;
		}
		if (m == 0) {
			uint64_t jr = tl_map(raw_rb, off_rb), j2 = tl_map(raw_2d, off_2d);
			sayu("mtl-probe: CA frame: tiled layout: mode 0 dwords holding no pattern texel: RB ", jr);
			sayu(", 2D ", j2);
			say(base_exact ? "\n" : " (the draw is not exact: RB's map holds only the texels it got right)\n");
			tl_say_layout("RB (draw)", off_rb);
			tl_say_layout("2D engine", off_2d);
			uint32_t shown = 0;
			for (uint32_t y = 0; y < TL_H && shown < 8; y += 7) {
				for (uint32_t x = 0; x < TL_W && shown < 8; x += 13) {
					uint32_t a = off_rb[(size_t)y * TL_W + x], b = off_2d[(size_t)y * TL_W + x];
					if (a != b && a != ~0u) {
						sayu(shown ? "; (" : "mtl-probe: CA frame: tiled layout: RB != 2D at (", x);
						sayu(",", y);
						sayx("): RB ", a);
						sayx(" 2D ", b);
						sayx(" xor ", a ^ b);
						shown++;
					}
				}
			}
			say(shown ? "\n" : "mtl-probe: CA frame: tiled layout: RB and 2D place every texel RB holds alike\n");
		}
	}
	/* boot 171: the draws' TILE5_3 differs from the 2D engine's in every 2D mode (RB's x bits 0..4 where
	 * 2D has y bits 6..10 and back). The draws with another RB_MRT_BUF_INFO COLOR_TILE_MODE (the
	 * surface, its pitch and every reader stay TILE5_3): does one of them write what the readers read? */
	int rt_best = -1;
	((void (*)(id, SEL, int))objc_msgSend)(dev, S("oceanSetTile2DMode:"), 0);
	for (int k = 1; ok && k <= 3 && msg_b_sel(dev, "respondsToSelector:", S("oceanSetTiledRTMode:")); k++) {
		((void (*)(id, SEL, int))objc_msgSend)(dev, S("oceanSetTiledRTMode:"), k);
		st |= tl_draw(q, pat, rb, ps, sc) ^ CB_COMPLETED;
		tl_read(rb, raw_rb);
		uint64_t er = ts_eq(raw_rb, raw_2dr, n);
		st |= tl_blit(q, "oceanUntileTexture:toTexture:", rb, lin) ^ CB_COMPLETED;
		tl_read(lin, buf);
		uint64_t eu = tl_cmp("", buf, ref_d, 0);
		st |= tl_draw(q, rb, lin, ps, sc) ^ CB_COMPLETED;
		tl_read(lin, buf);
		uint64_t es = tl_cmp("", buf, ref_dd, 0);
		uint64_t jr = tl_map(raw_rb, off_rb);
		sayu("mtl-probe: CA frame: tiled layout: draws with RB COLOR_TILE_MODE ", (uint64_t)k);
		sayu(": RB memory = 2D memory of the same image ", er);
		sayu(", RB -> 2D untile ", eu);
		sayu(", RB -> sampled ", es);
		sayu(" (of ", n);
		sayu("), dwords holding no pattern texel ", jr);
		say("\n");
		tl_say_layout(k == 1 ? "RB (draw, COLOR_TILE_MODE 1)" : k == 2 ? "RB (draw, COLOR_TILE_MODE 2)" : "RB (draw, COLOR_TILE_MODE 3)",
		    off_rb);
		if (er == n && eu == n && es == n && rt_best < 0) {
			rt_best = k;
		}
	}
	if (msg_b_sel(dev, "respondsToSelector:", S("oceanSetTiledRTMode:"))) {
		((void (*)(id, SEL, int))objc_msgSend)(dev, S("oceanSetTiledRTMode:"), 0);
	}
	if (rt_best >= 0) {
		sayu("mtl-probe: CA frame: tiled layout: the draws write the readers' TILE5_3 with RB COLOR_TILE_MODE ",
		    (uint64_t)rt_best);
		say("\n");
	} else {
		say("mtl-probe: CA frame: tiled layout: no RB COLOR_TILE_MODE makes the draws write the readers' TILE5_3\n");
	}
	((void (*)(id, SEL, int))objc_msgSend)(dev, S("oceanSetTile2DMode:"), -1);
	sayu("mtl-probe: CA frame: tiled layout: status ", st);
	if (best >= 0) {
		sayu(", every round trip exact with OCEANMETAL_TILE_2D_MODE=", (uint64_t)best);
		say("\n");
	} else {
		say(", no OCEANMETAL_TILE_2D_MODE makes every round trip exact\n");
	}
	id objs[] = { ps, pat, rb, b2, lin, lin0, b2r };
	for (unsigned i = 0; i < sizeof(objs) / sizeof(objs[0]); i++) {
		if (objs[i]) {
			msg_v(objs[i], "release");
		}
	}
	free(buf);
	free(raw_rb);
	free(raw_2d);
	free(raw_2dr);
	free(ref_d);
	free(ref_dd);
	free(off_rb);
	free(off_2d);
	return result("tiled layout", ok && st == CB_COMPLETED && best == 0);
}

#define TS_BLK 256u
#define TS_BPR (TS_BLK * 4u + 4u)
enum { TS_A, TS_LOAD, TS_GET, TS_GPUBLIT, TS_STEP, TS_WRITE, TS_N };

static int
ca_tiled_scanout(id dev, id q, id ps_blend, const struct ct_scene *sc)
{
	if (!msg_b_sel(dev, "respondsToSelector:", S("oceanSetTiledScanout:")) ||
	    !msg_b_sel(dev, "respondsToSelector:", S("oceanSetScanoutSurfaceID:"))) {
		return result("tiled scanout (no -oceanSetTiledScanout:)", 0);
	}
	id ps_opaque = image_layer_pipeline(dev, 0, 0);
	IOSurfaceRef s[2] = { ts_surface(), ts_surface() };
	id tex[2] = { NULL, NULL }, dst[2] = { NULL, NULL }, buf[2] = { NULL, NULL };
	uint32_t *pix[2][TS_N];
	uint64_t px = (uint64_t)CT_W * CT_H, st = CB_COMPLETED, ctr[16] = { 0 }, nctr = 0, block_on = 0;
	double t[2][2] = { { 0, 0 }, { 0, 0 } };
	int ok = ps_opaque && s[0] && s[1];
	for (int m = 0; m < 2; m++) {
		for (int k = 0; k < TS_N; k++) {
			pix[m][k] = calloc(px, 4);
			ok &= pix[m][k] != NULL;
		}
	}
	uint32_t *blk = malloc(64u * 64u * 4u);
	ok &= blk != NULL;
	for (uint32_t i = 0; blk && i < 64u * 64u; i++) {
		blk[i] = 0xff000000u | (i * 2654435761u >> 8);  /* opaque, a hash per pixel */
	}
	for (int m = 0; ok && m < 2; m++) {
		((void (*)(id, SEL, int))objc_msgSend)(dev, S("oceanSetTiledScanout:"), m);
		((void (*)(id, SEL, uint32_t))objc_msgSend)(dev, S("oceanSetScanoutSurfaceID:"), IOSurfaceGetID(s[m]));
		id td = ((id (*)(id, SEL, uint64_t, uint64_t, uint64_t, BOOL))objc_msgSend)(cls("MTLTextureDescriptor"),
		    S("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"), PF_BGRA8, CT_W, CT_H, NO);
		msg_v_u64(td, "setUsage:", USAGE_RT_READ);
		tex[m] = ((id (*)(id, SEL, id, IOSurfaceRef, uint64_t))objc_msgSend)(dev,
		    S("newTextureWithDescriptor:iosurface:plane:"), td, s[m], 0);
		((void (*)(id, SEL, uint32_t))objc_msgSend)(dev, S("oceanSetScanoutSurfaceID:"), 0);
		dst[m] = new_tex(dev, PF_BGRA8, TS_BLK, TS_BLK, 0);
		buf[m] = ((id (*)(id, SEL, uint64_t, uint64_t))objc_msgSend)(dev, S("newBufferWithLength:options:"),
		    (uint64_t)TS_BPR * TS_BLK, 0);
		ok &= tex[m] && dst[m] && buf[m];
		if (!ok) {
			((void (*)(id, SEL, int))objc_msgSend)(dev, S("oceanSetTiledScanout:"), -1);
			break;
		}
		/* A: the clear frame, published (the private copy, and with it its form, is made at the first
		 * GPU use: the mode is reset after it) */
		(void)ts_frame(q, tex[m], ps_blend, sc, LOAD_CLEAR, NULL, &st);
		((void (*)(id, SEL, int))objc_msgSend)(dev, S("oceanSetTiledScanout:"), -1);
		ts_panel(s[m], pix[m][TS_A]);
		/* T: timing (one warm-up frame each) */
		(void)ts_frame(q, tex[m], ps_opaque, sc, 1, NULL, &st);
		for (int f = 0; f < 10; f++) {
			t[m][1] += ts_frame(q, tex[m], ps_opaque, sc, 1, NULL, &st) / 10.0;
		}
		for (int f = 0; f < 10; f++) {
			t[m][0] += ts_frame(q, tex[m], ps_blend, sc, 1, NULL, &st) / 10.0;
		}
		ts_panel(s[m], pix[m][TS_LOAD]);
		/* B: a GPU blit and a CPU step reading it */
		void *pool = objc_autoreleasePoolPush();
		id cb = msg_id(q, "commandBuffer");
		id be = msg_id(cb, "blitCommandEncoder");
		struct o3 so = { 100, 200, 0 }, zo = { 0, 0, 0 }, sz = { TS_BLK, TS_BLK, 1 };
		((void (*)(id, SEL, id, uint64_t, uint64_t, struct o3, struct o3, id, uint64_t, uint64_t, struct o3))objc_msgSend)(be,
		    S("copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toTexture:destinationSlice:destinationLevel:destinationOrigin:"),
		    tex[m], 0, 0, so, sz, dst[m], 0, 0, zo);
		((void (*)(id, SEL, id, uint64_t, uint64_t, struct o3, struct o3, id, uint64_t, uint64_t, uint64_t))objc_msgSend)(be,
		    S("copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toBuffer:destinationOffset:destinationBytesPerRow:destinationBytesPerImage:"),
		    tex[m], 0, 0, so, sz, buf[m], 0, TS_BPR, (uint64_t)TS_BPR * TS_BLK);
		msg_v(be, "endEncoding");
		msg_v(cb, "commit");
		msg_v(cb, "waitUntilCompleted");
		if (msg_u64(cb, "status") != CB_COMPLETED) {
			st = msg_u64(cb, "status");
		}
		objc_autoreleasePoolPop(pool);
		struct region br = { 0, 0, 0, TS_BLK, TS_BLK, 1 };
		((void (*)(id, SEL, void *, uint64_t, struct region, uint64_t))objc_msgSend)(dst[m],
		    S("getBytes:bytesPerRow:fromRegion:mipmapLevel:"), pix[m][TS_GPUBLIT], (uint64_t)TS_BLK * 4u, br, 0);
		const uint8_t *bc = (const uint8_t *)msg_id(buf[m], "contents");
		for (uint32_t y = 0; bc && y < TS_BLK; y++) {
			for (uint32_t x = 0; x < TS_BLK * 4u; x++) {
				((uint8_t *)pix[m][TS_STEP])[(size_t)y * TS_BLK * 4u + x] = bc[(size_t)y * TS_BPR + x];
			}
		}
		/* R: one more frame (the tiled form the newer again), then getBytes: */
		(void)ts_frame(q, tex[m], ps_blend, sc, 1, NULL, &st);
		struct region all = { 0, 0, 0, CT_W, CT_H, 1 };
		((void (*)(id, SEL, void *, uint64_t, struct region, uint64_t))objc_msgSend)(tex[m],
		    S("getBytes:bytesPerRow:fromRegion:mipmapLevel:"), pix[m][TS_GET], (uint64_t)CT_W * 4u, all, 0);
		/* W: replaceRegion:, then a scissored Load frame */
		struct region wr = { 300, 600, 0, 64, 64, 1 };
		((void (*)(id, SEL, struct region, uint64_t, const void *, uint64_t))objc_msgSend)(tex[m],
		    S("replaceRegion:mipmapLevel:withBytes:bytesPerRow:"), wr, 0, blk, 64u * 4u);
		struct sc4 sq = { 64, 64, 64, 64 };
		(void)ts_frame(q, tex[m], ps_blend, sc, 1, &sq, &st);
		ts_panel(s[m], pix[m][TS_WRITE]);
		if (m == 1) {
			for (uint32_t y = 0; y < 64; y++) {
				for (uint32_t x = 0; x < 64; x++) {
					block_on += pix[1][TS_WRITE][(size_t)(600 + y) * CT_W + 300 + x] == blk[y * 64 + x];
				}
			}
		}
	}
	if (msg_b_sel(dev, "respondsToSelector:", S("oceanTiledScanoutCounters:count:"))) {
		nctr = ((uint32_t (*)(id, SEL, uint64_t *, uint32_t))objc_msgSend)(dev, S("oceanTiledScanoutCounters:count:"), ctr, 16);
	}
	static const char *const what[TS_N] = { "clear frame", "Load frames", "getBytes:", "GPU blit", "CPU step",
		"replaceRegion: frame" };
	static const uint64_t n_of[TS_N] = { (uint64_t)CT_W * CT_H, (uint64_t)CT_W * CT_H, (uint64_t)CT_W * CT_H,
		TS_BLK * TS_BLK, TS_BLK * TS_BLK, (uint64_t)CT_W * CT_H };
	say("mtl-probe: CA frame: tiled scanout: 50 layers into the 720x1520 scanout copy, GPU per frame with the publish: "
	    "source-over linear");
	say_ms3(" ", t[0][0]);
	say_ms3(" / tiled", t[1][0]);
	say_ms3(" ms, opaque linear", t[0][1]);
	say_ms3(" / tiled", t[1][1]);
	say(" ms; tiled against linear:");
	for (int k = 0; k < TS_N; k++) {
		uint64_t e = ok ? ts_eq(pix[0][k], pix[1][k], n_of[k]) : 0;
		say(k ? ", " : " ");
		say(what[k]);
		sayu(" ", e);
		sayu("/", n_of[k]);
		ok &= e == n_of[k];
	}
	sayu("; block on the panel ", block_on);
	say("/4096");
	if (nctr >= 8) {
		sayu("; tiled passes ", ctr[0]);
		sayu(", retiles ", ctr[1]);
		sayu(", untiles for steps ", ctr[2]);
		sayu(" / getBytes: ", ctr[3]);
		sayu(", GPU blits on it ", ctr[5]);
		sayu(", publishes untiled ", ctr[7]);
	}
	sayu("; status ", st);
	say("\n");
	ok &= st == CB_COMPLETED && block_on == 4096 && nctr >= 8 && ctr[0] > 0 && ctr[1] > 0 && ctr[2] > 0 && ctr[3] > 0 &&
	      ctr[5] > 0 && ctr[7] > 0;
	for (int m = 0; m < 2; m++) {
		for (int k = 0; k < TS_N; k++) {
			free(pix[m][k]);
		}
		id objs[] = { tex[m], dst[m], buf[m] };
		for (unsigned i = 0; i < 3; i++) {
			if (objs[i]) {
				msg_v(objs[i], "release");
			}
		}
		if (s[m]) {
			CFRelease(s[m]);
		}
	}
	free(blk);
	if (ps_opaque) {
		msg_v(ps_opaque, "release");
	}
	return result("tiled scanout", ok);
}

/*
 * "GMEM small" (objects.c OCEANMETAL_GMEM_SMALL, docs/metal-gmem.md section 9): CoreAnimation's
 * material passes draw into small offscreen targets. For each size, one command buffer of two passes
 * (Clear + the 50 layers source-over, then Load + the 50 layers again) into a texture, once with every
 * pass in memory and once with -oceanSetGMEMSmall:2 (a target of at most 2 bins in GMEM); getBytes:
 * compared pixel for pixel, GPU ms per command buffer for both (10 each), the passes the rule took.
 */
static double
gs_frame(id q, id tex, uint32_t w, uint32_t h, id ps, const struct ct_scene *sc, uint64_t *st)
{
	void *pool = objc_autoreleasePoolPush();
	id cb = msg_id(q, "commandBuffer");
	void (*set_buf)(id, SEL, id, uint64_t, uint64_t) = (void (*)(id, SEL, id, uint64_t, uint64_t))objc_msgSend;
	void (*set_bytes)(id, SEL, const void *, uint64_t, uint64_t) =
	    (void (*)(id, SEL, const void *, uint64_t, uint64_t))objc_msgSend;
	void (*set_tex)(id, SEL, id, uint64_t) = (void (*)(id, SEL, id, uint64_t))objc_msgSend;
	void (*draw)(id, SEL, uint64_t, uint64_t, uint64_t, id, uint64_t) =
	    (void (*)(id, SEL, uint64_t, uint64_t, uint64_t, id, uint64_t))objc_msgSend;
	for (int pass = 0; pass < 2; pass++) {
		id rpd = msg_id(cls("MTLRenderPassDescriptor"), "renderPassDescriptor");
		id ca = msg_id_u64(msg_id(rpd, "colorAttachments"), "objectAtIndexedSubscript:", 0);
		msg_v_id(ca, "setTexture:", tex);
		msg_v_u64(ca, "setLoadAction:", pass ? 1 /* Load */ : LOAD_CLEAR);
		msg_v_u64(ca, "setStoreAction:", STORE_STORE);
		struct cc4 cc = { 0.1, 0.2, 0.3, 1 };
		((void (*)(id, SEL, struct cc4))objc_msgSend)(ca, S("setClearColor:"), cc);
		id enc = ((id (*)(id, SEL, id))objc_msgSend)(cb, S("renderCommandEncoderWithDescriptor:"), rpd);
		struct vp6 vp = { 0, 0, w, h, 0, 1 };
		((void (*)(id, SEL, struct vp6))objc_msgSend)(enc, S("setViewport:"), vp);
		msg_v_id(enc, "setRenderPipelineState:", ps);
		set_buf(enc, S("setVertexBuffer:offset:atIndex:"), sc->vb, 0, 0);
		set_bytes(enc, S("setVertexBytes:length:atIndex:"), sc->mvp, sizeof(sc->mvp), 2);
		set_bytes(enc, S("setVertexBytes:length:atIndex:"), sc->texmat, sizeof(sc->texmat), 3);
		set_bytes(enc, S("setFragmentBytes:length:atIndex:"), &sc->lod, sizeof(sc->lod), 2);
		set_tex(enc, S("setFragmentSamplerState:atIndex:"), sc->samp, 0);
		for (uint64_t d = 0; d < CT_DRAWS; d++) {
			set_tex(enc, S("setFragmentTexture:atIndex:"), d ? sc->icon[(d + (uint64_t)pass) & 3] : sc->wall, 3);
			draw(enc, S("drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:"), PRIM_TRIANGLE, 6,
			    IDX_UINT16, sc->ib, d * 12);
		}
		msg_v(enc, "endEncoding");
	}
	msg_v(cb, "commit");
	msg_v(cb, "waitUntilCompleted");
	double (*md)(id, SEL) = (double (*)(id, SEL))objc_msgSend;
	double g = (md(cb, S("GPUEndTime")) - md(cb, S("GPUStartTime"))) * 1000.0;
	if (msg_u64(cb, "status") != CB_COMPLETED) {
		*st = msg_u64(cb, "status");
	}
	objc_autoreleasePoolPop(pool);
	return g;
}

/* GMEM small, the partial cases (boot 168): TEX (W x H at LEVEL) pre-filled with a hash pattern on every
 * level, then one pass (LOAD: 0 DontCare, 1 Load) of 3 layers scissored to (37, 45) 40x30 into LEVEL */
static void
gs_fill(id tex, uint32_t w, uint32_t h, uint32_t levels)
{
	uint32_t *b = malloc((size_t)w * h * 4u);
	for (uint32_t l = 0; b && l < levels; l++) {
		uint32_t lw = w >> l ? w >> l : 1, lh = h >> l ? h >> l : 1;
		for (uint32_t i = 0; i < lw * lh; i++) {
			b[i] = 0xff000000u | ((i + l * 7919u) * 2654435761u >> 8);
		}
		struct region rg = { 0, 0, 0, lw, lh, 1 };
		((void (*)(id, SEL, struct region, uint64_t, const void *, uint64_t))objc_msgSend)(tex,
		    S("replaceRegion:mipmapLevel:withBytes:bytesPerRow:"), rg, l, b, (uint64_t)lw * 4u);
	}
	free(b);
}

static void
gs_part_pass(id q, id tex, uint32_t level, uint32_t lw, uint32_t lh, uint64_t load, id ps, const struct ct_scene *sc,
    uint64_t *st)
{
	void *pool = objc_autoreleasePoolPush();
	id cb = msg_id(q, "commandBuffer");
	id rpd = msg_id(cls("MTLRenderPassDescriptor"), "renderPassDescriptor");
	id ca = msg_id_u64(msg_id(rpd, "colorAttachments"), "objectAtIndexedSubscript:", 0);
	msg_v_id(ca, "setTexture:", tex);
	msg_v_u64(ca, "setLevel:", level);
	msg_v_u64(ca, "setLoadAction:", load);
	msg_v_u64(ca, "setStoreAction:", STORE_STORE);
	id enc = ((id (*)(id, SEL, id))objc_msgSend)(cb, S("renderCommandEncoderWithDescriptor:"), rpd);
	struct vp6 vp = { 0, 0, lw, lh, 0, 1 };
	((void (*)(id, SEL, struct vp6))objc_msgSend)(enc, S("setViewport:"), vp);
	struct sc4 sq = { 37, 45, 40, 30 };
	((void (*)(id, SEL, struct sc4))objc_msgSend)(enc, S("setScissorRect:"), sq);
	msg_v_id(enc, "setRenderPipelineState:", ps);
	((void (*)(id, SEL, id, uint64_t, uint64_t))objc_msgSend)(enc, S("setVertexBuffer:offset:atIndex:"), sc->vb, 0, 0);
	void (*set_bytes)(id, SEL, const void *, uint64_t, uint64_t) =
	    (void (*)(id, SEL, const void *, uint64_t, uint64_t))objc_msgSend;
	set_bytes(enc, S("setVertexBytes:length:atIndex:"), sc->mvp, sizeof(sc->mvp), 2);
	set_bytes(enc, S("setVertexBytes:length:atIndex:"), sc->texmat, sizeof(sc->texmat), 3);
	set_bytes(enc, S("setFragmentBytes:length:atIndex:"), &sc->lod, sizeof(sc->lod), 2);
	((void (*)(id, SEL, id, uint64_t))objc_msgSend)(enc, S("setFragmentSamplerState:atIndex:"), sc->samp, 0);
	for (uint64_t d = 0; d < 3; d++) {
		((void (*)(id, SEL, id, uint64_t))objc_msgSend)(enc, S("setFragmentTexture:atIndex:"), d ? sc->icon[d] : sc->wall, 3);
		((void (*)(id, SEL, uint64_t, uint64_t, uint64_t, id, uint64_t))objc_msgSend)(enc,
		    S("drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:"), PRIM_TRIANGLE, 6, IDX_UINT16,
		    sc->ib, d * 12);
	}
	msg_v(enc, "endEncoding");
	msg_v(cb, "commit");
	msg_v(cb, "waitUntilCompleted");
	if (msg_u64(cb, "status") != CB_COMPLETED) {
		*st = msg_u64(cb, "status");
	}
	objc_autoreleasePoolPop(pool);
}

/* every level of A and B equal: texels that are */
static uint64_t
gs_levels_eq(id a, id b, uint32_t w, uint32_t h, uint32_t levels, uint64_t *n)
{
	uint32_t *pa = malloc((size_t)w * h * 4u), *pb = malloc((size_t)w * h * 4u);
	uint64_t e = 0;
	*n = 0;
	for (uint32_t l = 0; pa && pb && l < levels; l++) {
		uint32_t lw = w >> l ? w >> l : 1, lh = h >> l ? h >> l : 1;
		struct region rg = { 0, 0, 0, lw, lh, 1 };
		((void (*)(id, SEL, void *, uint64_t, struct region, uint64_t))objc_msgSend)(a,
		    S("getBytes:bytesPerRow:fromRegion:mipmapLevel:"), pa, (uint64_t)lw * 4u, rg, l);
		((void (*)(id, SEL, void *, uint64_t, struct region, uint64_t))objc_msgSend)(b,
		    S("getBytes:bytesPerRow:fromRegion:mipmapLevel:"), pb, (uint64_t)lw * 4u, rg, l);
		e += ts_eq(pa, pb, (uint64_t)lw * lh);
		*n += (uint64_t)lw * lh;
	}
	free(pa);
	free(pb);
	return e;
}

static int
ca_gmem_small(id dev, id q, id ps, const struct ct_scene *sc)
{
	if (!msg_b_sel(dev, "respondsToSelector:", S("oceanSetGMEMSmall:")) ||
	    !msg_b_sel(dev, "respondsToSelector:", S("oceanGMEMCounters:count:"))) {
		return result("GMEM small (no -oceanSetGMEMSmall:)", 0);
	}
	static const uint32_t sz[][2] = { { 128, 256 }, { 180, 190 }, { 256, 256 }, { 360, 380 } };
	int ok = 1;
	uint64_t st = CB_COMPLETED;
	for (unsigned i = 0; i < sizeof(sz) / sizeof(sz[0]); i++) {
		uint32_t w = sz[i][0], h = sz[i][1];
		id a = new_tex(dev, PF_BGRA8, w, h, 0), b = new_tex(dev, PF_BGRA8, w, h, 0);
		uint32_t *pa = malloc((size_t)w * h * 4u), *pb = malloc((size_t)w * h * 4u);
		uint64_t c0[10] = { 0 }, c1[10] = { 0 }, same = 0;
		double tm = 0, tg = 0;
		int here = a && b && pa && pb;
		if (here) {
			((void (*)(id, SEL, int))objc_msgSend)(dev, S("oceanSetGMEMSmall:"), 0);
			(void)gs_frame(q, a, w, h, ps, sc, &st);
			for (int f = 0; f < 10; f++) {
				tm += gs_frame(q, a, w, h, ps, sc, &st) / 10.0;
			}
			((void (*)(id, SEL, int))objc_msgSend)(dev, S("oceanSetGMEMSmall:"), 2);
			(void)((uint32_t (*)(id, SEL, uint64_t *, uint32_t))objc_msgSend)(dev, S("oceanGMEMCounters:count:"), c0, 10);
			(void)gs_frame(q, b, w, h, ps, sc, &st);
			for (int f = 0; f < 10; f++) {
				tg += gs_frame(q, b, w, h, ps, sc, &st) / 10.0;
			}
			(void)((uint32_t (*)(id, SEL, uint64_t *, uint32_t))objc_msgSend)(dev, S("oceanGMEMCounters:count:"), c1, 10);
			((void (*)(id, SEL, int))objc_msgSend)(dev, S("oceanSetGMEMSmall:"), -1);
			struct region rg = { 0, 0, 0, w, h, 1 };
			((void (*)(id, SEL, void *, uint64_t, struct region, uint64_t))objc_msgSend)(a,
			    S("getBytes:bytesPerRow:fromRegion:mipmapLevel:"), pa, (uint64_t)w * 4u, rg, 0);
			((void (*)(id, SEL, void *, uint64_t, struct region, uint64_t))objc_msgSend)(b,
			    S("getBytes:bytesPerRow:fromRegion:mipmapLevel:"), pb, (uint64_t)w * 4u, rg, 0);
			same = ts_eq(pa, pb, (uint64_t)w * h);
		}
		uint64_t np = c1[8] - c0[8], nb = c1[9] - c0[9];
		sayu("mtl-probe: CA frame: GMEM small: ", w);
		sayu("x", h);
		say(" BGRA8, Clear + Load pass of 50 layers each, GPU per command buffer: in memory");
		say_ms3(" ", tm);
		say_ms3(" / OCEANMETAL_GMEM_SMALL=2", tg);
		sayu(" ms; passes in GMEM by the rule ", np);
		sayu(" (bins ", nb);
		sayu("); pixels equal ", same);
		sayu("/", (uint64_t)w * h);
		sayu(", status ", st);
		say("\n");
		/* 360x380 needs more than 2 bins: in memory by the rule (0 passes); the others in GMEM (22) */
		ok &= here && same == (uint64_t)w * h && (w * h * 4u > 2u * 0x22000u ? np == 0 : np == 22);
		if (a) {
			msg_v(a, "release");
		}
		if (b) {
			msg_v(b, "release");
		}
		free(pa);
		free(pb);
	}
	/* the partial cases: a DontCare pass scissored inside a 128x256 target that held a pattern (the
	 * pixels outside the draws must keep it), and a Load pass into level 1 of a mipmapped 256x256
	 * (levels 0 and 2 must keep theirs) */
	static const struct { uint32_t w, h, levels, level; uint64_t load; const char *what; } pc[] = {
		{ 128, 256, 1, 0, 0, "DontCare pass scissored to 40x30 in 128x256" },
		{ 256, 256, 3, 1, 1, "Load pass scissored to 40x30 into level 1 (128x128) of a mipmapped 256x256" },
		{ 256, 256, 3, 1, 0, "DontCare pass scissored to 40x30 into level 1 of a mipmapped 256x256" },
	};
	for (unsigned i = 0; i < sizeof(pc) / sizeof(pc[0]); i++) {
		id a = new_tex(dev, PF_BGRA8, pc[i].w, pc[i].h, pc[i].levels > 1), b = new_tex(dev, PF_BGRA8, pc[i].w, pc[i].h, pc[i].levels > 1);
		uint64_t c0[11] = { 0 }, c1[11] = { 0 }, e = 0, n = 0;
		if (a && b) {
			gs_fill(a, pc[i].w, pc[i].h, pc[i].levels);
			gs_fill(b, pc[i].w, pc[i].h, pc[i].levels);
			uint32_t lw = pc[i].w >> pc[i].level, lh = pc[i].h >> pc[i].level;
			((void (*)(id, SEL, int))objc_msgSend)(dev, S("oceanSetGMEMSmall:"), 0);
			gs_part_pass(q, a, pc[i].level, lw, lh, pc[i].load, ps, sc, &st);
			((void (*)(id, SEL, int))objc_msgSend)(dev, S("oceanSetGMEMSmall:"), 2);
			(void)((uint32_t (*)(id, SEL, uint64_t *, uint32_t))objc_msgSend)(dev, S("oceanGMEMCounters:count:"), c0, 11);
			gs_part_pass(q, b, pc[i].level, lw, lh, pc[i].load, ps, sc, &st);
			(void)((uint32_t (*)(id, SEL, uint64_t *, uint32_t))objc_msgSend)(dev, S("oceanGMEMCounters:count:"), c1, 11);
			((void (*)(id, SEL, int))objc_msgSend)(dev, S("oceanSetGMEMSmall:"), -1);
			e = gs_levels_eq(a, b, pc[i].w, pc[i].h, pc[i].levels, &n);
		}
		say("mtl-probe: CA frame: GMEM small: ");
		say(pc[i].what);
		sayu(": passes in GMEM by the rule ", c1[8] - c0[8]);
		sayu(", DontCare run as Load ", c1[10] - c0[10]);
		sayu("; texels of every level equal to the in-memory run ", e);
		sayu("/", n);
		say("\n");
		ok &= a && b && n && e == n && c1[8] - c0[8] == 1;
		if (a) {
			msg_v(a, "release");
		}
		if (b) {
			msg_v(b, "release");
		}
	}
	ok &= st == CB_COMPLETED;
	return result("GMEM small", ok);
}

/*
 * "tiled target" (docs/60fps-plan.md section 10): boot 151 measured ~1 ms per full-screen draw of
 * render-target fill / blend into the linear 720x1520 sysmem target. The same 50-layer frame
 * (loadAction DontCare, the opaque wallpaper first) drawn into a 768x1536 BGRA8 texture of our own,
 * linear, and into one made a TILE5_3 render target (-oceanSetTiledTarget:), with blending on
 * (source-over) and off; GPU ms per frame for each. Then the tiled frame is untiled by the 2D
 * engine (-oceanUntileTexture:toTexture:) and compared pixel for pixel with the linear one.
 */
static double
ct_gpu_frames(id q, id tex, id ps, const struct ct_scene *sc, int frames, uint64_t *status)
{
	double (*md)(id, SEL) = (double (*)(id, SEL))objc_msgSend;
	double gpu = 0, e1;
	for (int f = 0; f < frames; f++) {
		void *pool = objc_autoreleasePoolPush();
		id cb = ct_frame_ex(q, tex, ps, sc, &e1, 0 /* DontCare */, NULL);
		msg_v(cb, "commit");
		msg_v(cb, "waitUntilCompleted");
		gpu += (md(cb, S("GPUEndTime")) - md(cb, S("GPUStartTime"))) * 1000.0;
		if (msg_u64(cb, "status") != 4) {
			*status = msg_u64(cb, "status");
		}
		objc_autoreleasePoolPop(pool);
	}
	return gpu / frames;
}

static int
ca_tiled_target(id dev, id q, id ps_blend, const struct ct_scene *sc)
{
	if (!((BOOL (*)(id, SEL, SEL))objc_msgSend)(dev, S("respondsToSelector:"), S("oceanSetTiledTarget:"))) {
		return result("tiled target (no -oceanSetTiledTarget:)", 0);
	}
	id ps_opaque = image_layer_pipeline(dev, 0, 0);
	id lin = new_tex(dev, PF_BGRA8, 768, 1536, 0), til = new_tex(dev, PF_BGRA8, 768, 1536, 0);
	id unt = new_tex(dev, PF_BGRA8, 768, 1536, 0);
	BOOL tiled = til && ((BOOL (*)(id, SEL, id))objc_msgSend)(dev, S("oceanSetTiledTarget:"), til);
	int ok = ps_opaque && lin && til && unt && tiled;
	uint64_t st = 4;
	double t[4] = { 0, 0, 0, 0 };
	uint64_t bad = 0, n = 0;
	if (ok) {
		(void)ct_gpu_frames(q, lin, ps_blend, sc, 1, &st);      /* warm up */
		(void)ct_gpu_frames(q, til, ps_blend, sc, 1, &st);
		t[0] = ct_gpu_frames(q, lin, ps_opaque, sc, 10, &st);
		t[1] = ct_gpu_frames(q, til, ps_opaque, sc, 10, &st);
		t[2] = ct_gpu_frames(q, lin, ps_blend, sc, 10, &st);
		t[3] = ct_gpu_frames(q, til, ps_blend, sc, 10, &st);
		/* the last frames of both were the blended one: untile and compare */
		void *pool = objc_autoreleasePoolPush();
		id cb = msg_id(q, "commandBuffer");
		id be = msg_id(cb, "blitCommandEncoder");
		((void (*)(id, SEL, id, id))objc_msgSend)(be, S("oceanUntileTexture:toTexture:"), til, unt);
		msg_v(be, "endEncoding");
		msg_v(cb, "commit");
		msg_v(cb, "waitUntilCompleted");
		if (msg_u64(cb, "status") != 4) {
			st = msg_u64(cb, "status");
		}
		objc_autoreleasePoolPop(pool);
		uint32_t *a = malloc((size_t)CT_W * 4u), *b = malloc((size_t)CT_W * 4u);
		for (uint32_t y = 0; a && b && y < CT_H; y++) {
			struct region rg = { 0, y, 0, CT_W, 1, 1 };
			((void (*)(id, SEL, void *, uint64_t, struct region, uint64_t))objc_msgSend)(lin,
			    S("getBytes:bytesPerRow:fromRegion:mipmapLevel:"), a, (uint64_t)CT_W * 4u, rg, 0);
			((void (*)(id, SEL, void *, uint64_t, struct region, uint64_t))objc_msgSend)(unt,
			    S("getBytes:bytesPerRow:fromRegion:mipmapLevel:"), b, (uint64_t)CT_W * 4u, rg, 0);
			for (uint32_t x = 0; x < CT_W; x++) {
				bad += a[x] != b[x];
				n++;
			}
		}
		free(a);
		free(b);
	}
	say("mtl-probe: CA frame: tiled target: 50 layers into 768x1536 BGRA8, GPU per frame: opaque linear");
	say_ms3(" ", t[0]);
	say_ms3(" / tiled", t[1]);
	say_ms3(" ms, source-over linear", t[2]);
	say_ms3(" / tiled", t[3]);
	sayu(" ms; untiled tiled frame against the linear one: ", n - bad);
	sayu("/", n);
	sayu(" pixels equal, status ", st);
	say(tiled ? "\n" : " (-oceanSetTiledTarget: refused)\n");
	ok &= st == 4 && n && bad == 0;
	id objs[] = { ps_opaque, lin, til, unt };
	for (unsigned i = 0; i < 4; i++) {
		if (objs[i]) {
			msg_v(objs[i], "release");
		}
	}
	return result("tiled target", ok);
}

/* the driver's CPU counters (om_perf.h, -oceanPerfCounters), NULL if the device has none */
static const struct om_perf *
perf_live(id dev)
{
	if (!((BOOL (*)(id, SEL, SEL))objc_msgSend)(dev, S("respondsToSelector:"), S("oceanPerfCounters"))) {
		return NULL;
	}
	const struct om_perf *p = ((const struct om_perf *(*)(id, SEL))objc_msgSend)(dev, S("oceanPerfCounters"));
	return p && p->version == OM_PERF_VERSION && p->size == sizeof(struct om_perf) && p->tb_denom ? p : NULL;
}

static void
perf_snap(const struct om_perf *live, struct om_perf *out)
{
	if (live) {
		*out = *live;   /* relaxed: the frames are done (waitUntilCompleted), nothing changes it now */
	}
}

/* ticks of the counters' time base per frame, as " NAME x.xxx ms" */
static void
say_stage(const struct om_perf *p, const char *name, uint64_t ticks, int frames)
{
	say(name);
	say_ms3(" ", (double)ticks * p->tb_numer / p->tb_denom / 1e6 / frames);
	say(" ms");
}

static void
say_per(const char *name, uint64_t v, int frames)
{
	uint64_t x10 = (v * 10 + (uint64_t)frames / 2) / (uint64_t)frames;
	sayu(name, x10 / 10);
	char b[3] = { '.', (char)('0' + x10 % 10), 0 };
	say(b);
}

/* the per-stage CPU breakdown of FRAMES frames: counters A (before) .. B (after) */
static void
perf_report(const char *what, const struct om_perf *a, const struct om_perf *b, int frames, double enc_ms,
            double com_ms)
{
	struct om_perf d;
	const uint64_t *pa = (const uint64_t *)(const void *)&a->note_calls;
	const uint64_t *pb = (const uint64_t *)(const void *)&b->note_calls;
	uint64_t *pd = (uint64_t *)(void *)&d.note_calls;
	unsigned n = (unsigned)((sizeof(struct om_perf) - __builtin_offsetof(struct om_perf, note_calls)) / 8);
	for (unsigned i = 0; i < n; i++) {
		pd[i] = pb[i] - pa[i];
	}
	d.tb_numer = b->tb_numer;
	d.tb_denom = b->tb_denom;
	say("mtl-probe: CA frame timing (");
	say(what);
	say("): CPU per frame: encode");
	say_ms3(" ", enc_ms);
	say(" ms =");
	say_stage(&d, " cb", d.cb_new_ticks, frames);
	say_stage(&d, ", encoder", d.renc_new_ticks, frames);
	say_stage(&d, ", draws", d.draw_ticks, frames);
	say_stage(&d, " (emitter", d.emit_ticks, frames);
	say_stage(&d, ", bindings", d.draw_bind_ticks, frames);
	say_stage(&d, ", tables", d.draw_table_ticks, frames);
	say(")");
	say_stage(&d, ", om_note", d.note_ticks, frames);
	say_per(" (calls ", d.note_calls, frames);
	say_per(", walks ", d.note_walks, frames);
	say_per(", dladdr ", d.note_dladdr, frames);
	say_per("), setters ", d.set_calls, frames);
	say_per(" (same ", d.set_same, frames);
	say_per("), draws ", d.draws, frames);
	say_per(", holds ", d.holds, frames);
	say("; commit");
	say_ms3(" ", com_ms);
	say(" ms =");
	say_stage(&d, " in -commit", d.commit_ticks, frames);
	say_stage(&d, " (submit", d.submit_ticks, frames);
	say_stage(&d, ": pre-GPU sync", d.flush_ticks, frames);
	say_per(" x", d.flush_ioctls, frames);
	say_stage(&d, ", IB copy", d.copy_ticks, frames);
	say_per(" KB ", d.copy_bytes / 1024, frames);
	say_per(", referenced ", d.zero_copy, frames);
	say_stage(&d, ", ioctl", d.ioctl_ticks, frames);
	say_per(" x", d.submits, frames);
	say_per("), ring full ", d.ring_full, frames);
	say_per(", wakes ", d.wake_signals, frames);
	say("; completion thread:");
	say_stage(&d, " post-GPU sync", d.post_ticks, frames);
	say_per(" x", d.post_ioctls, frames);
	say_stage(&d, ", finish", d.finish_ticks, frames);
	say_per(", loops ", d.ct_loops, frames);
	say_per(", OGPU_WAITs ", d.ct_kwaits, frames);
	say_stage(&d, "; waitUntilCompleted", d.wait_ticks, frames);
	say("\n");
	/* om_perf version 3: what the driver's frame line splits out (omperf.c "frame CPU:") */
	say("mtl-probe: CA frame timing (");
	say(what);
	say("): also per frame:");
	say_stage(&d, " setters", d.set_ticks, frames);
	say_per(" (set*Bytes x", d.bytes_calls, frames);
	say_per(", KB ", d.bytes_bytes / 1024, frames);
	say_per(", unchanged x", d.bytes_same, frames);
	say(")");
	say_stage(&d, ", textures", d.tex_new_ticks, frames);
	say_per(" x", d.tex_new, frames);
	say_stage(&d, ", IOSurface textures", d.tex_surf_ticks, frames);
	say_per(" x", d.tex_surf, frames);
	say_stage(&d, " (OGPU_IMPORT", d.import_ticks, frames);
	say_per(" x", d.imports, frames);
	say_stage(&d, "), import frees", d.import_free_ticks, frames);
	say_per(" x", d.import_frees, frames);
	say_stage(&d, ", buffers", d.buf_new_ticks, frames);
	say_per(" x", d.buf_new, frames);
	say_per(" (arenas x", d.arena_new, frames);
	say_stage(&d, "), pipelines", d.pso_ticks, frames);
	say_per(" x", d.pso_new, frames);
	say_stage(&d, ", functions", d.fn_ticks, frames);
	say_per(" x", d.fn_new, frames);
	say_stage(&d, ", uploads", d.upload_ticks, frames);
	say_per(" x", d.upload_calls, frames);
	say_stage(&d, ", pre-commit", d.precommit_ticks, frames);
	say_stage(&d, ", scheduler lock waits", d.sched_wait_ticks, frames);
	say_per(" x", d.sched_waits, frames);
	say_stage(&d, ", log", d.log_ticks, frames);
	say_per(" x", d.log_lines, frames);
	say(" lines\n");
	/* om_perf version 4 (docs/60fps-plan.md section 15): the draw body phase by phase */
	say("mtl-probe: CA frame timing (");
	say(what);
	say("): draw phases per frame:");
	say_stage(&d, " pre", d.draw_pre_ticks, frames);
	say_stage(&d, ", lock", d.draw_lock_ticks, frames);
	say_stage(&d, ", state", d.draw_state_ticks, frames);
	say_stage(&d, ", bindings", d.draw_bind_ticks, frames);
	say_stage(&d, ", tables", d.draw_table_ticks, frames);
	say_stage(&d, ", prep", d.draw_prep_ticks, frames);
	say_stage(&d, ", emitter", d.emit_ticks, frames);
	say_stage(&d, " (WC copy", d.emit_copy_ticks, frames);
	say_per(" KB ", d.emit_copy_bytes / 1024, frames);
	say_stage(&d, "), post", d.draw_post_ticks, frames);
	say_stage(&d, " of draws", d.draw_ticks, frames);
	say_per("; keeps ", d.keep_calls, frames);
	say_per(" (new ", d.keep_new, frames);
	say_per("), prebakes ", d.prebakes, frames);
	say_per(", arena switches ", d.arena_switches, frames);
	say_stage(&d, "", d.arena_switch_ticks, frames);
	say_per(", viewport kept ", d.vp_skips, frames);
	say_per(", om_note fast ", d.note_fast, frames);
	say_stage(&d, "; commit's submit", d.commit_submit_ticks, frames);
	say_stage(&d, " (pre-GPU sync", d.commit_flush_ticks, frames);
	say_stage(&d, ", ioctl", d.commit_ioctl_ticks, frames);
	say(")\n");
}

static int
ca_timing_run(id dev, id q, const char *what, id ps, const struct ct_scene *sc, int frames)
{
	const struct om_perf *perf = perf_live(dev);
	struct om_perf pf0, pf1, pf2;
	/* the target: a 720x1520 BGRA IOSurface as CA's (bytesPerRow 2880) */
	id props = msg_id(cls("NSMutableDictionary"), "dictionary");
	dict_set_u32(props, "IOSurfaceWidth", CT_W);
	dict_set_u32(props, "IOSurfaceHeight", CT_H);
	dict_set_u32(props, "IOSurfaceBytesPerElement", 4);
	dict_set_u32(props, "IOSurfaceBytesPerRow", CT_W * 4);
	dict_set_u32(props, "IOSurfacePixelFormat", 0x42475241u);     /* 'BGRA' */
	IOSurfaceRef s = IOSurfaceCreate((CFTypeRef)props);
	id td = ((id (*)(id, SEL, uint64_t, uint64_t, uint64_t, BOOL))objc_msgSend)(cls("MTLTextureDescriptor"),
	    S("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"), PF_BGRA8, CT_W, CT_H, NO);
	msg_v_u64(td, "setUsage:", USAGE_RT_READ);
	id tex = s ? ((id (*)(id, SEL, id, IOSurfaceRef, uint64_t))objc_msgSend)(dev,
	    S("newTextureWithDescriptor:iosurface:plane:"), td, s, 0) : NULL;
	if (tex == NULL) {
		if (s) {
			CFRelease(s);
		}
		return result("timing (no IOSurface texture)", 0);
	}
	double (*md)(id, SEL) = (double (*)(id, SEL))objc_msgSend;
	/* one frame at a time: encode, commit, GPU (GPUStartTime..GPUEndTime), frame */
	double enc = 0, com = 0, gpu = 0, frame = 0, e1, penc = 0;
	uint64_t st_all = CB_COMPLETED;
	void *pool = objc_autoreleasePoolPush();
	id warm = ct_frame(q, tex, ps, sc, &e1);
	msg_v(warm, "commit");
	msg_v(warm, "waitUntilCompleted");
	objc_autoreleasePoolPop(pool);
	perf_snap(perf, &pf0);
	for (int f = 0; f < frames; f++) {
		pool = objc_autoreleasePoolPush();
		uint64_t t0 = mach_absolute_time();
		id cb = ct_frame(q, tex, ps, sc, &e1);
		uint64_t t1 = mach_absolute_time();
		msg_v(cb, "commit");
		uint64_t t2 = mach_absolute_time();
		msg_v(cb, "waitUntilCompleted");
		uint64_t t3 = mach_absolute_time();
		enc += e1;
		com += ct_ms(t2 - t1);
		gpu += (md(cb, S("GPUEndTime")) - md(cb, S("GPUStartTime"))) * 1000.0;
		frame += ct_ms(t3 - t0);
		if (msg_u64(cb, "status") != CB_COMPLETED) {
			st_all = msg_u64(cb, "status");
		}
		objc_autoreleasePoolPop(pool);
	}
	perf_snap(perf, &pf1);
	/* pipelined: frames commits back to back, then wait for the last */
	pool = objc_autoreleasePoolPush();
	uint64_t p0 = mach_absolute_time();
	id last = NULL;
	for (int f = 0; f < frames; f++) {
		id cb = ct_frame(q, tex, ps, sc, &e1);
		penc += e1;
		msg_v(cb, "commit");
		last = cb;
	}
	msg_v(last, "waitUntilCompleted");
	double piped = ct_ms(mach_absolute_time() - p0) / frames;
	perf_snap(perf, &pf2);
	if (msg_u64(last, "status") != CB_COMPLETED) {
		st_all = msg_u64(last, "status");
	}
	objc_autoreleasePoolPop(pool);
	/* the picture: icons (opaque) over the wallpaper (opaque), source-over */
	uint8_t *base = IOSurfaceGetBaseAddress(s);
	size_t bpr = IOSurfaceGetBytesPerRow(s);
	(void)IOSurfaceLock(s, 1, NULL);
	uint32_t icon0 = ((const uint32_t *)(const void *)(base + (size_t)(16 + 64) * bpr))[16 + 64];     /* draw 1 */
	uint32_t wall = ((const uint32_t *)(const void *)(base + (size_t)(CT_H - 8) * bpr))[CT_W - 8];
	(void)IOSurfaceUnlock(s, 1, NULL);
	int pic = icon0 == 0xff20e080u && wall == 0xff604020u;
	say("mtl-probe: CA frame timing (");
	say(what);
	sayu("): ", CT_DRAWS);
	say(" image layers per frame (BGRA8 textures, source-over) into 720x1520 BGRA:");
	say_ms3(" encode ", enc / frames);
	say_ms3(" ms, commit ", com / frames);
	say_ms3(" ms, GPU ", gpu / frames);
	say_ms3(" ms, frame ", frame / frames);
	say_ms3(" ms (one at a time); pipelined ", piped);
	sayu(" ms/frame over ", frames);
	sayx(" frames; pixels ", icon0);
	sayx(" ", wall);
	say(pic && st_all == CB_COMPLETED ? ": ok\n" : ": WRONG\n");
	if (perf) {
		perf_report(what, &pf0, &pf1, frames, enc / frames, com / frames);
		say("mtl-probe: CA frame timing: pipelined, ");
		perf_report(what, &pf1, &pf2, frames, penc / frames, 0);
		/* did the draws really take the generic fallback (a set that later reached the cache
		 * runs specialised: boots 141-150 ran the old miss set as a cached 5-instruction FS) */
		say("mtl-probe: CA frame timing (");
		say(what);
		sayu("): generic-fallback draws ", (uint64_t)(pf1.fallback_draws - pf0.fallback_draws));
		sayu(" of ", (uint64_t)(pf1.draws - pf0.draws));
		say("\n");
	}
	if (!pic) {
		/* which part: the source texels (CPU upload / readback), the expected values, and where
		 * the output equals the clear colour (nothing drawn, or a transparent / black source) */
		uint32_t src[2] = { 0, 0 };
		struct region rg = { 0, 0, 0, 1, 1, 1 };
		((void (*)(id, SEL, void *, uint64_t, struct region, uint64_t))objc_msgSend)(sc->icon[1],
		    S("getBytes:bytesPerRow:fromRegion:mipmapLevel:"), &src[0], 4, rg, 0);
		((void (*)(id, SEL, void *, uint64_t, struct region, uint64_t))objc_msgSend)(sc->wall,
		    S("getBytes:bytesPerRow:fromRegion:mipmapLevel:"), &src[1], 4, rg, 0);
		sayx("mtl-probe: CA frame timing: icon texel (CPU readback) ", src[0]);
		sayx(" want ", 0xff20e080u);
		sayx(", wallpaper texel ", src[1]);
		sayx(" want ", 0xff604020u);
		sayx("; output icon ", icon0);
		sayx(" wallpaper ", wall);
		say(icon0 == 0xff000000u && wall == 0xff000000u ? ": output is the clear colour (no draw landed, or the "
		    "FS output was black / transparent)\n" : "\n");
	}
	msg_v(tex, "release");
	CFRelease(s);
	return result(what, pic && st_all == CB_COMPLETED);
}

/* ------------------------------------------------------------ 8. a 300-draw frame */

#define BF_DRAWS 300
#define BF_TEX 80               /* IOSurface textures: more imports than one SUBMIT2 lists (64) */
#define BF_ICON 32
#define BF_COLS 20
#define LOAD_LOAD 1

struct bf_scene {
	id vb, ib, samp, tex[BF_TEX];
	IOSurfaceRef surf[BF_TEX];
	float mvp[16], texmat[16], lod;
};

static uint32_t
bf_color(uint32_t t)
{
	return 0xff000000u | (40u + 2u * t) << 16 | (200u - 2u * t) << 8 | ((3u * t) & 0xffu);
}

/* draw D's cell: column D % BF_COLS, row D / BF_COLS, 36 pixels apart */
static void
bf_cell(uint32_t d, uint32_t *x, uint32_t *y)
{
	*x = 4 + (d % BF_COLS) * 36;
	*y = 4 + (d / BF_COLS) * 36;
}

/* one command buffer: the BF_DRAWS draws in PASSES render passes (the first clears, the others
 * load), texture D % BF_TEX for draw D; its status */
static uint64_t
bf_frame(id q, id tex, id ps, const struct bf_scene *sc, uint32_t passes)
{
	id cb = msg_id(q, "commandBuffer");
	void (*set_buf)(id, SEL, id, uint64_t, uint64_t) = (void (*)(id, SEL, id, uint64_t, uint64_t))objc_msgSend;
	void (*set_bytes)(id, SEL, const void *, uint64_t, uint64_t) =
	    (void (*)(id, SEL, const void *, uint64_t, uint64_t))objc_msgSend;
	void (*set_tex)(id, SEL, id, uint64_t) = (void (*)(id, SEL, id, uint64_t))objc_msgSend;
	void (*draw)(id, SEL, uint64_t, uint64_t, uint64_t, id, uint64_t) =
	    (void (*)(id, SEL, uint64_t, uint64_t, uint64_t, id, uint64_t))objc_msgSend;
	uint32_t per = BF_DRAWS / passes;
	for (uint32_t p = 0; p < passes; p++) {
		id rpd = msg_id(cls("MTLRenderPassDescriptor"), "renderPassDescriptor");
		id ca = msg_id_u64(msg_id(rpd, "colorAttachments"), "objectAtIndexedSubscript:", 0);
		msg_v_id(ca, "setTexture:", tex);
		msg_v_u64(ca, "setLoadAction:", p ? LOAD_LOAD : LOAD_CLEAR);
		msg_v_u64(ca, "setStoreAction:", STORE_STORE);
		struct cc4 black = { 0, 0, 0, 1 };
		((void (*)(id, SEL, struct cc4))objc_msgSend)(ca, S("setClearColor:"), black);
		id enc = ((id (*)(id, SEL, id))objc_msgSend)(cb, S("renderCommandEncoderWithDescriptor:"), rpd);
		struct vp6 vp = { 0, 0, CT_W, CT_H, 0, 1 };
		((void (*)(id, SEL, struct vp6))objc_msgSend)(enc, S("setViewport:"), vp);
		msg_v_id(enc, "setRenderPipelineState:", ps);
		set_buf(enc, S("setVertexBuffer:offset:atIndex:"), sc->vb, 0, 0);
		set_bytes(enc, S("setVertexBytes:length:atIndex:"), sc->mvp, sizeof(sc->mvp), 2);
		set_bytes(enc, S("setVertexBytes:length:atIndex:"), sc->texmat, sizeof(sc->texmat), 3);
		set_bytes(enc, S("setFragmentBytes:length:atIndex:"), &sc->lod, sizeof(sc->lod), 2);
		set_tex(enc, S("setFragmentSamplerState:atIndex:"), sc->samp, 0);
		for (uint32_t d = p * per; d < (p + 1 == passes ? BF_DRAWS : (p + 1) * per); d++) {
			set_tex(enc, S("setFragmentTexture:atIndex:"), sc->tex[d % BF_TEX], 3);
			draw(enc, S("drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:"), PRIM_TRIANGLE, 6,
			    IDX_UINT16, sc->ib, (uint64_t)d * 12u);
		}
		msg_v(enc, "endEncoding");
	}
	msg_v(cb, "commit");
	msg_v(cb, "waitUntilCompleted");
	return msg_u64(cb, "status");
}

static int
bf_run(id dev, id q, id ps, const struct bf_scene *sc, IOSurfaceRef s, id tex, uint32_t passes, int full)
{
	const struct om_perf *perf = perf_live(dev);
	struct om_perf a, b;
	BOOL can_full = msg_b_sel(dev, "respondsToSelector:", S("oceanSetDrawFull:"));
	if (full && can_full) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(dev, S("oceanSetDrawFull:"), YES);
	}
	perf_snap(perf, &a);
	void *pool = objc_autoreleasePoolPush();
	uint64_t st = bf_frame(q, tex, ps, sc, passes);
	objc_autoreleasePoolPop(pool);
	perf_snap(perf, &b);
	if (full && can_full) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(dev, S("oceanSetDrawFull:"), NO);
	}
	/* draws 0, 1, the middle one and the last: their texture's colour; between cells: the clear */
	static const uint32_t probe[4] = { 0, 1, BF_DRAWS / 2, BF_DRAWS - 1 };
	uint32_t px[5];
	uint8_t *base = IOSurfaceGetBaseAddress(s);
	size_t bpr = IOSurfaceGetBytesPerRow(s);
	(void)IOSurfaceLock(s, 1, NULL);
	int pic = 1;
	for (int i = 0; i < 4; i++) {
		uint32_t x, y;
		bf_cell(probe[i], &x, &y);
		px[i] = ((const uint32_t *)(const void *)(base + (size_t)(y + BF_ICON / 2) * bpr))[x + BF_ICON / 2];
		pic &= px[i] == bf_color(probe[i] % BF_TEX);
	}
	px[4] = ((const uint32_t *)(const void *)(base + (size_t)(4 + BF_ICON + 2) * bpr))[4 + BF_ICON + 2];
	pic &= px[4] == 0xff000000u;
	(void)IOSurfaceUnlock(s, 1, NULL);
	say("mtl-probe: CA frame: ");
	sayu("", BF_DRAWS);
	sayu(" draws, ", BF_TEX);
	sayu(" IOSurface textures, ", passes);
	say(passes == 1 ? " render pass" : " render passes");
	say(full ? " (OCEANMETAL_DRAW_FULL: no draw continues the pass)" : "");
	sayu(": status ", st);
	if (perf) {
		sayu(", stream chunks added ", b.stream_chains - a.stream_chains);
		sayu(", submits ", b.submits - a.submits);
		sayu(", imports cleaned by the driver (beyond OGPU_MAXRES) ", b.res_unlisted - a.res_unlisted);
	}
	for (int i = 0; i < 5; i++) {
		sayx(i ? " " : "; pixels ", px[i]);
	}
	say(pic && st == CB_COMPLETED ? ": ok\n" : ": WRONG\n");
	return pic && st == CB_COMPLETED;
}

/* a busy screen's command buffer (boot 115: Control Center, Notification Center, Settings failed
 * every frame with "command buffer full"): 300 image-layer draws over 80 IOSurface textures, as one
 * pass whose draws do not continue it (the largest stream: several chunks) and as 60 passes of 5
 * draws (continued passes, a new pass every 5 draws) */
static int
big_frame(id dev, id q)
{
	static struct bf_scene sc;
	static struct ct_vtx v[BF_DRAWS * 4];
	static uint16_t ix[BF_DRAWS * 6];
	for (uint32_t d = 0; d < BF_DRAWS; d++) {
		uint32_t cx, cy;
		bf_cell(d, &cx, &cy);
		float x0 = (float)cx, y0 = (float)cy, x1 = x0 + BF_ICON, y1 = y0 + BF_ICON;
		for (uint32_t k = 0; k < 4; k++) {
			struct ct_vtx *p = &v[d * 4 + k];
			float x = (k & 1) ? x1 : x0, y = (k & 2) ? y1 : y0;
			p->pos[0] = x / CT_W * 2 - 1;
			p->pos[1] = 1 - y / CT_H * 2;
			p->pos[2] = 0;
			p->pos[3] = 1;
			p->uv[0] = (k & 1) ? 1.0f : 0.0f;
			p->uv[1] = (k & 2) ? 1.0f : 0.0f;
			p->color[0] = p->color[1] = p->color[2] = p->color[3] = 0x3c00;
		}
		static const uint16_t q6[6] = { 0, 1, 2, 2, 1, 3 };
		for (uint32_t k = 0; k < 6; k++) {
			ix[d * 6 + k] = (uint16_t)(d * 4 + q6[k]);
		}
	}
	id (*newbuf)(id, SEL, const void *, uint64_t, uint64_t) = (id (*)(id, SEL, const void *, uint64_t, uint64_t))objc_msgSend;
	sc.vb = newbuf(dev, S("newBufferWithBytes:length:options:"), v, sizeof(v), 0);
	sc.ib = newbuf(dev, S("newBufferWithBytes:length:options:"), ix, sizeof(ix), 0);
	id sd = msg_id(msg_id(cls("MTLSamplerDescriptor"), "alloc"), "init");
	sc.samp = ((id (*)(id, SEL, id))objc_msgSend)(dev, S("newSamplerStateWithDescriptor:"), sd);
	msg_v(sd, "release");
	for (int i = 0; i < 16; i++) {
		sc.mvp[i] = sc.texmat[i] = (i % 5 == 0) ? 1.0f : 0.0f;
	}
	sc.texmat[1] = 1.0f; /* fixed_vert_lph_spc: tc = uv * texture_matrix.xy + texture_matrix.zw (buffer 3, docs/metal-m7-validation.md): (1, 1, 0, 0) */
	int ok = sc.vb && sc.ib && sc.samp;
	id td = ((id (*)(id, SEL, uint64_t, uint64_t, uint64_t, BOOL))objc_msgSend)(cls("MTLTextureDescriptor"),
	    S("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"), PF_BGRA8, BF_ICON, BF_ICON, NO);
	msg_v_u64(td, "setUsage:", USAGE_RT_READ);
	for (uint32_t t = 0; ok && t < BF_TEX; t++) {
		id props = msg_id(cls("NSMutableDictionary"), "dictionary");
		dict_set_u32(props, "IOSurfaceWidth", BF_ICON);
		dict_set_u32(props, "IOSurfaceHeight", BF_ICON);
		dict_set_u32(props, "IOSurfaceBytesPerElement", 4);
		dict_set_u32(props, "IOSurfaceBytesPerRow", BF_ICON * 4);
		dict_set_u32(props, "IOSurfacePixelFormat", 0x42475241u);     /* 'BGRA' */
		sc.surf[t] = IOSurfaceCreate((CFTypeRef)props);
		if (sc.surf[t] == NULL) {
			ok = 0;
			break;
		}
		(void)IOSurfaceLock(sc.surf[t], 0, NULL);
		uint8_t *b = IOSurfaceGetBaseAddress(sc.surf[t]);
		size_t bpr = IOSurfaceGetBytesPerRow(sc.surf[t]);
		for (uint32_t y = 0; y < BF_ICON; y++) {
			for (uint32_t x = 0; x < BF_ICON; x++) {
				((uint32_t *)(void *)(b + y * bpr))[x] = bf_color(t);
			}
		}
		(void)IOSurfaceUnlock(sc.surf[t], 0, NULL);
		sc.tex[t] = ((id (*)(id, SEL, id, IOSurfaceRef, uint64_t))objc_msgSend)(dev,
		    S("newTextureWithDescriptor:iosurface:plane:"), td, sc.surf[t], 0);
		ok &= sc.tex[t] != NULL;
	}
	/* the target: 720x1520 BGRA IOSurface as CA's */
	id props = msg_id(cls("NSMutableDictionary"), "dictionary");
	dict_set_u32(props, "IOSurfaceWidth", CT_W);
	dict_set_u32(props, "IOSurfaceHeight", CT_H);
	dict_set_u32(props, "IOSurfaceBytesPerElement", 4);
	dict_set_u32(props, "IOSurfaceBytesPerRow", CT_W * 4);
	dict_set_u32(props, "IOSurfacePixelFormat", 0x42475241u);
	IOSurfaceRef s = IOSurfaceCreate((CFTypeRef)props);
	id ttd = ((id (*)(id, SEL, uint64_t, uint64_t, uint64_t, BOOL))objc_msgSend)(cls("MTLTextureDescriptor"),
	    S("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"), PF_BGRA8, CT_W, CT_H, NO);
	msg_v_u64(ttd, "setUsage:", USAGE_RT_READ);
	id tex = s ? ((id (*)(id, SEL, id, IOSurfaceRef, uint64_t))objc_msgSend)(dev,
	    S("newTextureWithDescriptor:iosurface:plane:"), ttd, s, 0) : NULL;
	id ps = ok && tex ? image_layer_pipeline(dev, 0, 1) : NULL;
	if (ps == NULL) {
		ok = result("300 draws (no image-layer pipeline, IOSurface or buffers)", 0);
	} else {
		ok &= bf_run(dev, q, ps, &sc, s, tex, 1, 1);
		ok &= bf_run(dev, q, ps, &sc, s, tex, 60, 0);
		ok = result("300 draws", ok);
		msg_v(ps, "release");
	}
	if (tex) {
		msg_v(tex, "release");
	}
	if (s) {
		CFRelease(s);
	}
	for (uint32_t t = 0; t < BF_TEX; t++) {
		if (sc.tex[t]) {
			msg_v(sc.tex[t], "release");
		}
		if (sc.surf[t]) {
			CFRelease(sc.surf[t]);
		}
	}
	id objs[] = { sc.vb, sc.ib, sc.samp };
	for (unsigned i = 0; i < 3; i++) {
		if (objs[i]) {
			msg_v(objs[i], "release");
		}
	}
	return ok;
}

/*
 * CoreAnimation's real pattern (boot 115's backboardd frames: 45-79 draws, a new swap IOSurface
 * nearly every frame): per frame a NEW 720x1520 BGRA IOSurface (made before the timed part, as
 * CA's swap pool does), wrapped by newTextureWithDescriptor:iosurface:plane: (timed: CA does it
 * in its frame), two render passes into it (clear + 40 draws, load + 35 draws), the blending and
 * the opaque image-layer pipelines switched every 15 draws, and per draw what CA sets: vertex
 * bytes (the mvp and texture matrix, unchanged, and 64 per-layer bytes that change), fragment
 * bytes, the texture and sampler through setFragmentTexture:atTextureIndex:samplerState:
 * atSamplerIndex:, drawIndexedPrimitives. Encode: texture creation to the last endEncoding.
 * Target (docs/metal-m10.md "CPU per frame"): encode <= 3 ms.
 */
#define CP_DRAWS 75
#define CP_TARGET_MS 3.0

static id
cp_frame(id dev, id q, IOSurfaceRef s, id ps_blend, id ps_opaque, const struct ct_scene *sc, double *enc_ms, id *tex_out)
{
	uint64_t t0 = mach_absolute_time();
	id td = ((id (*)(id, SEL, uint64_t, uint64_t, uint64_t, BOOL))objc_msgSend)(cls("MTLTextureDescriptor"),
	    S("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"), PF_BGRA8, CT_W, CT_H, NO);
	msg_v_u64(td, "setUsage:", USAGE_RT_READ);
	id tex = ((id (*)(id, SEL, id, IOSurfaceRef, uint64_t))objc_msgSend)(dev,
	    S("newTextureWithDescriptor:iosurface:plane:"), td, s, 0);
	*tex_out = tex;
	if (tex == NULL) {
		return NULL;
	}
	id cb = msg_id(q, "commandBuffer");
	void (*set_bytes)(id, SEL, const void *, uint64_t, uint64_t) =
	    (void (*)(id, SEL, const void *, uint64_t, uint64_t))objc_msgSend;
	void (*set_buf)(id, SEL, id, uint64_t, uint64_t) = (void (*)(id, SEL, id, uint64_t, uint64_t))objc_msgSend;
	void (*set_ts)(id, SEL, id, uint64_t, id, uint64_t) = (void (*)(id, SEL, id, uint64_t, id, uint64_t))objc_msgSend;
	void (*draw)(id, SEL, uint64_t, uint64_t, uint64_t, id, uint64_t) =
	    (void (*)(id, SEL, uint64_t, uint64_t, uint64_t, id, uint64_t))objc_msgSend;
	SEL s_vb = S("setVertexBytes:length:atIndex:"), s_fb = S("setFragmentBytes:length:atIndex:");
	SEL s_ts = S("setFragmentTexture:atTextureIndex:samplerState:atSamplerIndex:");
	SEL s_draw = S("drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:");
	float layer[16];
	for (int pass = 0, d = 0; pass < 2; pass++) {
		id rpd = msg_id(cls("MTLRenderPassDescriptor"), "renderPassDescriptor");
		id ca = msg_id_u64(msg_id(rpd, "colorAttachments"), "objectAtIndexedSubscript:", 0);
		msg_v_id(ca, "setTexture:", tex);
		msg_v_u64(ca, "setLoadAction:", pass ? 1 /* Load */ : LOAD_CLEAR);
		msg_v_u64(ca, "setStoreAction:", STORE_STORE);
		struct cc4 black = { 0, 0, 0, 1 };
		((void (*)(id, SEL, struct cc4))objc_msgSend)(ca, S("setClearColor:"), black);
		id enc = ((id (*)(id, SEL, id))objc_msgSend)(cb, S("renderCommandEncoderWithDescriptor:"), rpd);
		struct vp6 vp = { 0, 0, CT_W, CT_H, 0, 1 };
		((void (*)(id, SEL, struct vp6))objc_msgSend)(enc, S("setViewport:"), vp);
		set_buf(enc, S("setVertexBuffer:offset:atIndex:"), sc->vb, 0, 0);
		id cur = NULL;
		for (int end = pass ? CP_DRAWS : 40; d < end; d++) {
			id want = (d / 15) & 1 ? ps_opaque : ps_blend;  /* opaque layers: the same picture */
			if (want != cur) {
				msg_v_id(enc, "setRenderPipelineState:", want);
				cur = want;
			}
			/* quads 0..49 of ct_scene (0 the wallpaper), then the icons 1..25 again */
			uint32_t quad = d < CT_DRAWS ? (uint32_t)d : 1u + (uint32_t)(d - CT_DRAWS) % (CT_DRAWS - 1);
			for (int i = 0; i < 16; i++) {
				layer[i] = (float)(d * 16 + i);         /* per-layer data the shader does not read */
			}
			set_bytes(enc, s_vb, sc->mvp, sizeof(sc->mvp), 2);
			set_bytes(enc, s_vb, sc->texmat, sizeof(sc->texmat), 3);
			set_bytes(enc, s_vb, layer, sizeof(layer), 4);
			set_bytes(enc, s_fb, &sc->lod, sizeof(sc->lod), 2);
			set_ts(enc, s_ts, quad ? sc->icon[quad & 3] : sc->wall, 3, sc->samp, 0);
			draw(enc, s_draw, PRIM_TRIANGLE, 6, IDX_UINT16, sc->ib, quad * 12);
		}
		msg_v(enc, "endEncoding");
	}
	*enc_ms = ct_ms(mach_absolute_time() - t0);
	return cb;
}

static IOSurfaceRef
cp_surface(void)
{
	id props = msg_id(cls("NSMutableDictionary"), "dictionary");
	dict_set_u32(props, "IOSurfaceWidth", CT_W);
	dict_set_u32(props, "IOSurfaceHeight", CT_H);
	dict_set_u32(props, "IOSurfaceBytesPerElement", 4);
	dict_set_u32(props, "IOSurfaceBytesPerRow", CT_W * 4);
	dict_set_u32(props, "IOSurfacePixelFormat", 0x42475241u);     /* 'BGRA' */
	return IOSurfaceCreate((CFTypeRef)props);
}

static int
ca_pattern_run(id dev, id q, id ps_blend, id ps_opaque, const struct ct_scene *sc, int frames)
{
	const struct om_perf *perf = perf_live(dev);
	struct om_perf pf0, pf1;
	double enc = 0, com = 0, gpu = 0, enc_max = 0, e1 = 0;
	double (*md)(id, SEL) = (double (*)(id, SEL))objc_msgSend;
	uint64_t st_all = CB_COMPLETED;
	int pic = 1;
	uint32_t icon0 = 0, wall = 0;
	for (int f = -1; f < frames; f++) {     /* -1: warm-up, not counted */
		IOSurfaceRef s = cp_surface();
		if (s == NULL) {
			return result("CoreAnimation pattern (no IOSurface)", 0);
		}
		if (f == 0) {
			perf_snap(perf, &pf0);
		}
		void *pool = objc_autoreleasePoolPush();
		id tex = NULL;
		id cb = cp_frame(dev, q, s, ps_blend, ps_opaque, sc, &e1, &tex);
		if (cb == NULL) {
			objc_autoreleasePoolPop(pool);
			CFRelease(s);
			return result("CoreAnimation pattern (no IOSurface texture)", 0);
		}
		uint64_t t1 = mach_absolute_time();
		msg_v(cb, "commit");
		uint64_t t2 = mach_absolute_time();
		msg_v(cb, "waitUntilCompleted");
		if (f >= 0) {
			enc += e1;
			enc_max = e1 > enc_max ? e1 : enc_max;
			com += ct_ms(t2 - t1);
			gpu += (md(cb, S("GPUEndTime")) - md(cb, S("GPUStartTime"))) * 1000.0;
		}
		if (msg_u64(cb, "status") != CB_COMPLETED) {
			st_all = msg_u64(cb, "status");
		}
		objc_autoreleasePoolPop(pool);
		if (f == frames - 1) {
			perf_snap(perf, &pf1);
			uint8_t *base = IOSurfaceGetBaseAddress(s);
			size_t bpr = IOSurfaceGetBytesPerRow(s);
			(void)IOSurfaceLock(s, 1, NULL);
			icon0 = ((const uint32_t *)(const void *)(base + (size_t)(16 + 64) * bpr))[16 + 64];
			wall = ((const uint32_t *)(const void *)(base + (size_t)(CT_H - 8) * bpr))[CT_W - 8];
			(void)IOSurfaceUnlock(s, 1, NULL);
			pic = icon0 == 0xff20e080u && wall == 0xff604020u;
		}
		msg_v(tex, "release");  /* CA drops the texture, and later the surface */
		CFRelease(s);
	}
	int met = enc / frames <= CP_TARGET_MS;
	say("mtl-probe: CA frame timing (CoreAnimation pattern): ");
	sayu("", CP_DRAWS);
	say(" draws in 2 passes per frame, a new IOSurface texture per frame, set*Bytes x4 and texture+sampler per "
	    "draw, a pipeline switch every 15 draws:");
	say_ms3(" encode ", enc / frames);
	say_ms3(" ms (max ", enc_max);
	say_ms3("), commit ", com / frames);
	say_ms3(" ms, GPU ", gpu / frames);
	sayu(" ms over ", frames);
	say(met ? " frames (target <= 3 ms: met)" : " frames (target <= 3 ms: NOT met)");
	sayx("; pixels ", icon0);
	sayx(" ", wall);
	say(pic && st_all == CB_COMPLETED ? ": ok\n" : ": WRONG\n");
	if (perf) {
		perf_report("CoreAnimation pattern", &pf0, &pf1, frames, enc / frames, com / frames);
	}
	return result("CoreAnimation pattern", pic && st_all == CB_COMPLETED);
}

/*
 * "fb fetch overlap" (docs/60fps-plan.md section 13, render.c OCEANMETAL_FB_OVERLAP): a continued
 * draw whose FS reads the render target gets the framebuffer-fetch barrier (a GPU drain) only when
 * its rectangle (viewport x scissor) overlaps one drawn since the last colour flush. The frame: a
 * full-screen wallpaper (the image-layer pipeline), then 40 cells of CoreAnimation's plus-darker
 * colour fill (BpldA2Xhf/A1: fc_blend_function 26, fc_dest_count 1, blending off: the shader reads
 * the destination itself; shstats.py --fb: "reads") in a 5x8 grid, each scissored to itself, then
 * the same grid shifted by (64, 64): each shifted cell reads what four first-layer cells wrote.
 * With the overlap test 2 barriers (the first cell of each layer), 78 left out; without (the old
 * path, -oceanSetFbOverlap: NO) 80. Both frames must be identical pixel for pixel; the cells must
 * depend on what is under them (a cell over the wallpaper, a cell over a cell and the wallpaper
 * alone are three different colours: the reads happened and saw the earlier draws). GPU ms per
 * frame for both: what the 78 drains cost.
 *   mtl-probe: CA frame: fb fetch overlap: barriers 2 / left out 78 (old path 80 / 0), GPU per frame
 *   X ms (old path Y ms); 1094400/1094400 pixels equal; wallpaper P, one cell Q, two cells R
 *   (plus-darker estimate ...): PASS
 */
#define FO_CELLS 40
static int
fo_streq(const char *a, const char *b)
{
	while (*a && *a == *b) {
		a++, b++;
	}
	return *a == *b;
}

static id
pld_pipeline(id dev)
{
	id url = ((id (*)(id, SEL, id))objc_msgSend)(cls("NSURL"), S("fileURLWithPath:"),
	    str("/System/Library/Frameworks/QuartzCore.framework/default.metallib"));
	id err = NULL;
	id lib = ((id (*)(id, SEL, id, id *))objc_msgSend)(dev, S("newLibraryWithURL:error:"), url, &err);
	if (lib == NULL) {
		return NULL;
	}
	/* BpldA2Xhf/A1: the image-layer set without the image, plus-darker in the shader */
	static const struct { const char *name; uint8_t v; } u8m[] = {
		{ "fc_blend_function", 26 }, { "fc_dest_count", 1 }, { "fc_image_count", 0 }, { "fc_plane_count0", 0 },
		{ "fc_texcoord_count0", 0 }, { "fc_texture_function", 0 },
	};
	static const char *const b0[] = { "fc_has_image_0A", "fc_has_lod_bias" };
	id fcv = msg_id(msg_id(cls("MTLFunctionConstantValues"), "alloc"), "init");
	for (unsigned i = 0; i < sizeof(pis_u8v); i++) {
		uint8_t v = pis_u8v[i];
		for (unsigned k = 0; k < sizeof(u8m) / sizeof(u8m[0]); k++) {
			if (fo_streq(pis_u8[i], u8m[k].name)) {
				v = u8m[k].v;
			}
		}
		set_const(fcv, pis_u8[i], DT_UCHAR, v);
	}
	for (unsigned i = 0; i < sizeof(pis_b1v); i++) {
		uint8_t v = pis_b1v[i];
		for (unsigned k = 0; k < 2; k++) {
			if (fo_streq(pis_b1[i], b0[k])) {
				v = 0;
			}
		}
		set_const(fcv, pis_b1[i], DT_BOOL, v);
	}
	uint8_t op[4] = { 0, 0, 0, 0 };
	((void (*)(id, SEL, const void *, uint64_t, id))objc_msgSend)(fcv, S("setConstantValue:type:withName:"), op,
	    PF_UCHAR3, str("fc_color_opcodes0"));
	((void (*)(id, SEL, const void *, uint64_t, id))objc_msgSend)(fcv, S("setConstantValue:type:withName:"), op,
	    PF_UCHAR3, str("fc_color_opcodes1"));
	id vcv = msg_id(msg_id(cls("MTLFunctionConstantValues"), "alloc"), "init");
	set_const(vcv, "fc_generic", DT_BOOL, 0);
	set_const(vcv, "fc_texcoord_count0", DT_UCHAR, 0);
	set_const(vcv, "fc_texcoord_count1", DT_UCHAR, 0);
	set_const(vcv, "fc_vertex_layout", DT_UCHAR, 0);
	id (*fn_cv)(id, SEL, id, id, id *) = (id (*)(id, SEL, id, id, id *))objc_msgSend;
	id ff = fn_cv(lib, S("newFunctionWithName:constantValues:error:"), str("fixed_frag_lph_cph"), fcv, &err);
	id vf = fn_cv(lib, S("newFunctionWithName:constantValues:error:"), str("fixed_vert_lph_spc"), vcv, &err);
	id ps = NULL;
	if (ff && vf) {
		id pd = msg_id(msg_id(cls("MTLRenderPipelineDescriptor"), "alloc"), "init");
		msg_v_id(pd, "setVertexFunction:", vf);
		msg_v_id(pd, "setFragmentFunction:", ff);
		id ca = msg_id_u64(msg_id(pd, "colorAttachments"), "objectAtIndexedSubscript:", 0);
		msg_v_u64(ca, "setPixelFormat:", PF_BGRA8);
		((void (*)(id, SEL, BOOL))objc_msgSend)(ca, S("setBlendingEnabled:"), NO);
		id vd = msg_id(cls("MTLVertexDescriptor"), "vertexDescriptor");
		id as = msg_id(vd, "attributes");
		static const uint64_t fmt[4] = { VF_FLOAT4, 0, 0, VF_HALF4 }, off[4] = { 0, 0, 0, 24 };
		for (uint64_t a = 0; a < 4; a++) {
			if (fmt[a]) {
				id at = msg_id_u64(as, "objectAtIndexedSubscript:", a);
				msg_v_u64(at, "setFormat:", fmt[a]);
				msg_v_u64(at, "setOffset:", off[a]);
				msg_v_u64(at, "setBufferIndex:", 0);
			}
		}
		msg_v_u64(msg_id_u64(msg_id(vd, "layouts"), "objectAtIndexedSubscript:", 0), "setStride:", sizeof(struct ct_vtx));
		msg_v_id(pd, "setVertexDescriptor:", vd);
		ps = ((id (*)(id, SEL, id, id *))objc_msgSend)(dev, S("newRenderPipelineStateWithDescriptor:error:"), pd, &err);
		msg_v(pd, "release");
	}
	id objs[] = { ff, vf, fcv, vcv, lib };
	for (unsigned i = 0; i < 5; i++) {
		if (objs[i]) {
			msg_v(objs[i], "release");
		}
	}
	return ps;
}

/* cell K of LAYER (0: the grid, 1: shifted by (64, 64)) */
static struct sc4
fo_cell(uint32_t layer, uint32_t k)
{
	struct sc4 r = { 16 + (k % 5) * 136 + layer * 64, 16 + (k / 5) * 148 + layer * 64, CT_ICON, CT_ICON };
	return r;
}

static id
fo_frame(id q, id tex, id ps_wall, id ps_pld, const struct ct_scene *sc, id vb, id ib)
{
	id cb = msg_id(q, "commandBuffer");
	id rpd = msg_id(cls("MTLRenderPassDescriptor"), "renderPassDescriptor");
	id ca = msg_id_u64(msg_id(rpd, "colorAttachments"), "objectAtIndexedSubscript:", 0);
	msg_v_id(ca, "setTexture:", tex);
	msg_v_u64(ca, "setLoadAction:", LOAD_CLEAR);
	msg_v_u64(ca, "setStoreAction:", STORE_STORE);
	struct cc4 black = { 0, 0, 0, 1 };
	((void (*)(id, SEL, struct cc4))objc_msgSend)(ca, S("setClearColor:"), black);
	id enc = ((id (*)(id, SEL, id))objc_msgSend)(cb, S("renderCommandEncoderWithDescriptor:"), rpd);
	struct vp6 vp = { 0, 0, CT_W, CT_H, 0, 1 };
	((void (*)(id, SEL, struct vp6))objc_msgSend)(enc, S("setViewport:"), vp);
	void (*set_buf)(id, SEL, id, uint64_t, uint64_t) = (void (*)(id, SEL, id, uint64_t, uint64_t))objc_msgSend;
	void (*set_bytes)(id, SEL, const void *, uint64_t, uint64_t) =
	    (void (*)(id, SEL, const void *, uint64_t, uint64_t))objc_msgSend;
	void (*set_tex)(id, SEL, id, uint64_t) = (void (*)(id, SEL, id, uint64_t))objc_msgSend;
	void (*draw)(id, SEL, uint64_t, uint64_t, uint64_t, id, uint64_t) =
	    (void (*)(id, SEL, uint64_t, uint64_t, uint64_t, id, uint64_t))objc_msgSend;
	void (*set_sc)(id, SEL, struct sc4) = (void (*)(id, SEL, struct sc4))objc_msgSend;
	/* the wallpaper: quad 0 of the CA frame's geometry, the image-layer pipeline */
	msg_v_id(enc, "setRenderPipelineState:", ps_wall);
	set_buf(enc, S("setVertexBuffer:offset:atIndex:"), sc->vb, 0, 0);
	set_bytes(enc, S("setVertexBytes:length:atIndex:"), sc->mvp, sizeof(sc->mvp), 2);
	set_bytes(enc, S("setVertexBytes:length:atIndex:"), sc->texmat, sizeof(sc->texmat), 3);
	set_bytes(enc, S("setFragmentBytes:length:atIndex:"), &sc->lod, sizeof(sc->lod), 2);
	set_tex(enc, S("setFragmentSamplerState:atIndex:"), sc->samp, 0);
	set_tex(enc, S("setFragmentTexture:atIndex:"), sc->wall, 3);
	draw(enc, S("drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:"), PRIM_TRIANGLE, 6,
	    IDX_UINT16, sc->ib, 0);
	/* the plus-darker cells, each scissored to itself */
	msg_v_id(enc, "setRenderPipelineState:", ps_pld);
	set_buf(enc, S("setVertexBuffer:offset:atIndex:"), vb, 0, 0);
	for (uint32_t layer = 0; layer < 2; layer++) {
		for (uint32_t k = 0; k < FO_CELLS; k++) {
			set_sc(enc, S("setScissorRect:"), fo_cell(layer, k));
			draw(enc, S("drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:"), PRIM_TRIANGLE,
			    6, IDX_UINT16, ib, (layer * FO_CELLS + k) * 12u);
		}
	}
	msg_v(enc, "endEncoding");
	return cb;
}

/* NFRAMES frames into TEX, GPU ms per frame; *BARS / *LEFT the driver's fb barrier counters over them */
static double
fo_run(id dev, id q, id tex, id ps_wall, id ps_pld, const struct ct_scene *sc, id vb, id ib, int nframes,
    uint64_t *status, uint64_t *bars, uint64_t *left)
{
	double (*md)(id, SEL) = (double (*)(id, SEL))objc_msgSend;
	const struct om_perf *live = perf_live(dev);
	struct om_perf a, b;
	__builtin_memset(&a, 0, sizeof(a));
	__builtin_memset(&b, 0, sizeof(b));
	perf_snap(live, &a);
	double gpu = 0;
	for (int f = 0; f < nframes; f++) {
		void *pool = objc_autoreleasePoolPush();
		id cb = fo_frame(q, tex, ps_wall, ps_pld, sc, vb, ib);
		msg_v(cb, "commit");
		msg_v(cb, "waitUntilCompleted");
		gpu += (md(cb, S("GPUEndTime")) - md(cb, S("GPUStartTime"))) * 1000.0;
		if (msg_u64(cb, "status") != CB_COMPLETED) {
			*status = msg_u64(cb, "status");
		}
		objc_autoreleasePoolPop(pool);
	}
	perf_snap(live, &b);
	*bars = (b.fb_barriers - a.fb_barriers) / (uint64_t)nframes;
	*left = (b.fb_skipped - a.fb_skipped) / (uint64_t)nframes;
	return gpu / nframes;
}

static uint32_t *
fo_read(id tex)
{
	uint32_t *px = malloc((size_t)CT_W * CT_H * 4u);
	if (px) {
		struct region rg = { 0, 0, 0, CT_W, CT_H, 1 };
		((void (*)(id, SEL, void *, uint64_t, struct region, uint64_t))objc_msgSend)(tex,
		    S("getBytes:bytesPerRow:fromRegion:mipmapLevel:"), px, (uint64_t)CT_W * 4u, rg, 0);
	}
	return px;
}

/* the cells' vertex and index buffers (+1 each) */
static void
fo_geometry(id dev, id *vbo, id *ibo)
{
	/* the cells' quads in NDC, colour (0.8, 0.8, 0.8, 1) premultiplied */
	static struct ct_vtx v[2 * FO_CELLS * 4];
	static uint16_t ix[2 * FO_CELLS * 6];
	for (uint32_t c = 0; c < 2 * FO_CELLS; c++) {
		struct sc4 r = fo_cell(c / FO_CELLS, c % FO_CELLS);
		for (uint32_t k = 0; k < 4; k++) {
			struct ct_vtx *p = &v[c * 4 + k];
			float x = (float)(r.x + ((k & 1) ? r.w : 0)), y = (float)(r.y + ((k & 2) ? r.h : 0));
			p->pos[0] = x / CT_W * 2 - 1;
			p->pos[1] = 1 - y / CT_H * 2;
			p->pos[2] = 0;
			p->pos[3] = 1;
			p->uv[0] = p->uv[1] = 0;
			p->color[0] = p->color[1] = p->color[2] = 0x3a66;      /* half 0.8 */
			p->color[3] = 0x3c00;
		}
		static const uint16_t q6[6] = { 0, 1, 2, 2, 1, 3 };
		for (uint32_t k = 0; k < 6; k++) {
			ix[c * 6 + k] = (uint16_t)(c * 4 + q6[k]);
		}
	}
	id (*newbuf)(id, SEL, const void *, uint64_t, uint64_t) = (id (*)(id, SEL, const void *, uint64_t, uint64_t))objc_msgSend;
	*vbo = newbuf(dev, S("newBufferWithBytes:length:options:"), v, sizeof(v), 0);
	*ibo = newbuf(dev, S("newBufferWithBytes:length:options:"), ix, sizeof(ix), 0);
}

static int
ca_fb_overlap(id dev, id q, id ps_wall, const struct ct_scene *sc0)
{
	if (!msg_b_sel(dev, "respondsToSelector:", S("oceanSetFbOverlap:")) || perf_live(dev) == NULL) {
		return result("fb fetch overlap (no -oceanSetFbOverlap: or -oceanPerfCounters)", 0);
	}
	id vb = NULL, ib = NULL;
	fo_geometry(dev, &vb, &ib);
	struct ct_scene sc = *sc0;
	sc.wall = ct_texture(dev, 256, 512, 0xffc0a080u);     /* R 0xc0, G 0xa0, B 0x80 */
	id pld = pld_pipeline(dev);
	id tex = new_tex(dev, PF_BGRA8, CT_W, CT_H, 0);
	int ok = vb && ib && sc.wall && pld && tex;
	uint64_t st = CB_COMPLETED, bars = 0, left = 0, obars = 0, oleft = 0, same = 0, n = 0;
	double t_new = 0, t_old = 0;
	uint32_t pw = 0, p1 = 0, p2 = 0;
	if (ok) {
		void (*set_ov)(id, SEL, BOOL) = (void (*)(id, SEL, BOOL))objc_msgSend;
		uint64_t b_, l_;
		(void)fo_run(dev, q, tex, ps_wall, pld, &sc, vb, ib, 1, &st, &b_, &l_);      /* warm up */
		set_ov(dev, S("oceanSetFbOverlap:"), NO);
		t_old = fo_run(dev, q, tex, ps_wall, pld, &sc, vb, ib, 10, &st, &obars, &oleft);
		uint32_t *old = fo_read(tex);
		set_ov(dev, S("oceanSetFbOverlap:"), YES);
		t_new = fo_run(dev, q, tex, ps_wall, pld, &sc, vb, ib, 10, &st, &bars, &left);
		uint32_t *cur = fo_read(tex);
		for (size_t i = 0; old && cur && i < (size_t)CT_W * CT_H; i++) {
			same += old[i] == cur[i];
			n++;
		}
		if (cur) {
			pw = cur[5 * CT_W + 5];                 /* outside every cell */
			p1 = cur[30 * CT_W + 30];               /* first-layer cell 0 only */
			p2 = cur[100 * CT_W + 100];             /* cell 0 of both layers */
		}
		free(old);
		free(cur);
	}
	/* informative: plus-darker of opaque colours is max(0, d + s - 1) per channel (s = 0.8) */
	uint32_t est1 = 0xff000000u, est2 = 0xff000000u;
	for (int ch = 0; ch < 3; ch++) {
		int d = (int)((0xffc0a080u >> (8 * ch)) & 0xffu), e1 = d - 51, e2 = d - 102;
		est1 |= (uint32_t)(e1 < 0 ? 0 : e1) << (8 * ch);
		est2 |= (uint32_t)(e2 < 0 ? 0 : e2) << (8 * ch);
	}
	sayu("mtl-probe: CA frame: fb fetch overlap: barriers ", bars);
	sayu(" / left out ", left);
	sayu(" (old path ", obars);
	sayu(" / ", oleft);
	say_ms3("), GPU per frame", t_new);
	say_ms3(" ms (old path", t_old);
	sayu(" ms); ", same);
	sayu("/", n);
	sayx(" pixels equal; wallpaper ", pw);
	sayx(", one cell ", p1);
	sayx(", two cells ", p2);
	sayx(" (plus-darker estimate ", est1);
	sayx(" / ", est2);
	sayu("), status ", st);
	say("\n");
	ok &= st == CB_COMPLETED && n == (uint64_t)CT_W * CT_H && same == n && obars >= 2 * FO_CELLS && oleft == 0 &&
	      bars + left == obars && left > 0 && pw == 0xffc0a080u && p1 != pw && p2 != pw && p2 != p1;
	id objs[] = { vb, ib, sc.wall, pld, tex };
	for (unsigned i = 0; i < 5; i++) {
		if (objs[i]) {
			msg_v(objs[i], "release");
		}
	}
	return result("fb fetch overlap", ok);
}

/*
 * "viewport cache" (docs/60fps-plan.md section 15, render.c OCEANMETAL_VP_CACHE): a draw continuing
 * the pass in memory with the previous draw's viewport leaves out the WFI and the viewport
 * registers. fb fetch overlap's frame (a wallpaper, then 80 scissored plus-darker cells: one
 * viewport for all 81 draws), 10 frames with the cache off and 10 with it on: both pictures equal
 * pixel for pixel, 80 of 81 draws per frame keep the viewport with it on, none off; GPU ms per frame
 * for both (what 80 WFIs cost).
 *   mtl-probe: CA frame: viewport cache: kept 80 of 81 draws (off 0), GPU per frame X ms (off Y ms);
 *   1094400/1094400 pixels equal, status 4: PASS
 */
static int
ca_vp_cache(id dev, id q, id ps_wall, const struct ct_scene *sc0)
{
	if (!msg_b_sel(dev, "respondsToSelector:", S("oceanSetVpCache:")) || perf_live(dev) == NULL) {
		return result("viewport cache (no -oceanSetVpCache: or -oceanPerfCounters)", 0);
	}
	id vb = NULL, ib = NULL;
	fo_geometry(dev, &vb, &ib);
	struct ct_scene sc = *sc0;
	sc.wall = ct_texture(dev, 256, 512, 0xffc0a080u);
	id pld = pld_pipeline(dev);
	id tex = new_tex(dev, PF_BGRA8, CT_W, CT_H, 0);
	int ok = vb && ib && sc.wall && pld && tex;
	uint64_t st = CB_COMPLETED, same = 0, n = 0, kept_on = 0, kept_off = 0, draws = 0;
	double t_on = 0, t_off = 0;
	if (ok) {
		void (*set_vc)(id, SEL, BOOL) = (void (*)(id, SEL, BOOL))objc_msgSend;
		const struct om_perf *live = perf_live(dev);
		struct om_perf a, b;
		uint64_t b_, l_;
		(void)fo_run(dev, q, tex, ps_wall, pld, &sc, vb, ib, 1, &st, &b_, &l_);      /* warm up */
		set_vc(dev, S("oceanSetVpCache:"), NO);
		perf_snap(live, &a);
		t_off = fo_run(dev, q, tex, ps_wall, pld, &sc, vb, ib, 10, &st, &b_, &l_);
		perf_snap(live, &b);
		kept_off = (b.vp_skips - a.vp_skips) / 10u;
		uint32_t *old = fo_read(tex);
		set_vc(dev, S("oceanSetVpCache:"), YES);
		perf_snap(live, &a);
		t_on = fo_run(dev, q, tex, ps_wall, pld, &sc, vb, ib, 10, &st, &b_, &l_);
		perf_snap(live, &b);
		set_vc(dev, S("oceanSetVpCache:"), NO);         /* the probe's default (no OCEANMETAL_VP_CACHE) */
		kept_on = (b.vp_skips - a.vp_skips) / 10u;
		draws = (b.draws - a.draws) / 10u;
		uint32_t *cur = fo_read(tex);
		for (size_t i = 0; old && cur && i < (size_t)CT_W * CT_H; i++) {
			same += old[i] == cur[i];
			n++;
		}
		free(old);
		free(cur);
	}
	sayu("mtl-probe: CA frame: viewport cache: kept ", kept_on);
	sayu(" of ", draws);
	sayu(" draws (off ", kept_off);
	say_ms3("), GPU per frame", t_on);
	say_ms3(" ms (off", t_off);
	sayu(" ms); ", same);
	sayu("/", n);
	sayu(" pixels equal, status ", st);
	say("\n");
	ok &= st == CB_COMPLETED && n == (uint64_t)CT_W * CT_H && same == n && kept_off == 0 && draws == 2 * FO_CELLS + 1 &&
	      kept_on == 2 * FO_CELLS;
	id objs[] = { vb, ib, sc.wall, pld, tex };
	for (unsigned i = 0; i < 5; i++) {
		if (objs[i]) {
			msg_v(objs[i], "release");
		}
	}
	return result("viewport cache", ok);
}

int g_ca_timing = 1;    /* mtl-probe.c --no-ca-timing */

static int
ca_timing(id dev, id q)
{
	static struct ct_scene sc;
	/* geometry: quad 0 the whole target, quad d the icon at column (d-1)%5, row (d-1)/5 */
	static struct ct_vtx v[CT_DRAWS * 4];
	static uint16_t ix[CT_DRAWS * 6];
	for (uint32_t d = 0; d < CT_DRAWS; d++) {
		float x0 = 0, y0 = 0, x1 = CT_W, y1 = CT_H;
		if (d) {
			x0 = 16 + (float)((d - 1) % 5) * 136, y0 = 16 + (float)((d - 1) / 5) * 148;
			x1 = x0 + CT_ICON, y1 = y0 + CT_ICON;
		}
		for (uint32_t k = 0; k < 4; k++) {
			struct ct_vtx *p = &v[d * 4 + k];
			float x = (k & 1) ? x1 : x0, y = (k & 2) ? y1 : y0;
			p->pos[0] = x / CT_W * 2 - 1;           /* the mvp is the identity: NDC */
			p->pos[1] = 1 - y / CT_H * 2;
			p->pos[2] = 0;
			p->pos[3] = 1;
			p->uv[0] = (k & 1) ? 1.0f : 0.0f;
			p->uv[1] = (k & 2) ? 1.0f : 0.0f;
			p->color[0] = p->color[1] = p->color[2] = p->color[3] = 0x3c00;    /* half 1.0 */
		}
		static const uint16_t q6[6] = { 0, 1, 2, 2, 1, 3 };
		for (uint32_t k = 0; k < 6; k++) {
			ix[d * 6 + k] = (uint16_t)(d * 4 + q6[k]);
		}
	}
	id (*newbuf)(id, SEL, const void *, uint64_t, uint64_t) = (id (*)(id, SEL, const void *, uint64_t, uint64_t))objc_msgSend;
	sc.vb = newbuf(dev, S("newBufferWithBytes:length:options:"), v, sizeof(v), 0);
	sc.ib = newbuf(dev, S("newBufferWithBytes:length:options:"), ix, sizeof(ix), 0);
	sc.wall = ct_texture(dev, 256, 512, 0xff604020u);
	static const uint32_t icol[4] = { 0xff2080e0u, 0xff20e080u, 0xffe02080u, 0xff808080u };
	for (int i = 0; i < 4; i++) {
		sc.icon[i] = ct_texture(dev, CT_ICON, CT_ICON, icol[i]);
	}
	id sd = msg_id(msg_id(cls("MTLSamplerDescriptor"), "alloc"), "init");
	sc.samp = ((id (*)(id, SEL, id))objc_msgSend)(dev, S("newSamplerStateWithDescriptor:"), sd);
	msg_v(sd, "release");
	for (int i = 0; i < 16; i++) {
		sc.mvp[i] = sc.texmat[i] = (i % 5 == 0) ? 1.0f : 0.0f;
	}
	sc.texmat[1] = 1.0f; /* fixed_vert_lph_spc: tc = uv * texture_matrix.xy + texture_matrix.zw (buffer 3, docs/metal-m7-validation.md): (1, 1, 0, 0) */
	int ok = sc.vb && sc.ib && sc.wall && sc.icon[3] && sc.samp;
	int have = ok;
	id ps = ok ? image_layer_pipeline(dev, 0, 1) : NULL;
	if (ps == NULL) {
		ok = result("timing (no image-layer pipeline: TimgA2Xhf_Isrc/A1 + VfxU100Xh)", 0);
	} else {
		ok &= ca_timing_run(dev, q, "specialised TimgA2Xhf_Isrc/A1", ps, &sc, 30);
		ok &= ca_scan_dirty(dev, q, ps, &sc);
		ok &= ca_tiled_target(dev, q, ps, &sc);
		ok &= ca_fb_overlap(dev, q, ps, &sc);
		ok &= ca_vp_cache(dev, q, ps, &sc);
		ok &= ca_tiled_layout(dev, q, &sc);
		ok &= ca_tiled_scanout(dev, q, ps, &sc);
		ok &= ca_gmem_small(dev, q, ps, &sc);
		/* the same draws with the old draw path (restore, prep and program per draw): isolates
		 * the continued-pass / prebaked-program stream (render.c, OCEANMETAL_DRAW_FULL) */
		BOOL full = msg_b_sel(dev, "respondsToSelector:", S("oceanSetDrawFull:"));
		if (full) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(dev, S("oceanSetDrawFull:"), YES);
			ok &= ca_timing_run(dev, q, "specialised, OCEANMETAL_DRAW_FULL", ps, &sc, 3);
			((void (*)(id, SEL, BOOL))objc_msgSend)(dev, S("oceanSetDrawFull:"), NO);
		}
		/* the emitter writing the write-combined stream / arena directly (the old way) against
		 * into scratch + memcpy (the default): the emitter time per frame is the A/B */
		if (msg_b_sel(dev, "respondsToSelector:", S("oceanSetEmitScratch:"))) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(dev, S("oceanSetEmitScratch:"), NO);
			ok &= ca_timing_run(dev, q, "specialised, OCEANMETAL_EMIT_SCRATCH=0", ps, &sc, 10);
			((void (*)(id, SEL, BOOL))objc_msgSend)(dev, S("oceanSetEmitScratch:"), YES);
		}
		msg_v(ps, "release");
		/* blending off: the FS output itself lands (texel colours), or 0x00000000 (the FS wrote
		 * transparent black: the texture read 0), or the clear colour stays (nothing rasterised) */
		id nb = image_layer_pipeline(dev, 0, 0);
		if (nb) {
			ok &= ca_timing_run(dev, q, "specialised, blending off", nb, &sc, 3);
			id pb = image_layer_pipeline(dev, 0, 1);
			if (pb) {
				ok &= ca_pattern_run(dev, q, pb, nb, &sc, 30);
				msg_v(pb, "release");
			}
			msg_v(nb, "release");
		}
	}
	/* the same frame through the generic fallback (an image-layer set the cache does not have:
	 * fc_clamp_color 1, probe-imgset.h); the miss stays out of the miss file (and fc-misses.py
	 * drops mtl-probe's console lines) */
	const char *old = getenv("OCEANMETAL_FC_MISS_LOG");
	char keep[256] = { 0 };
	for (unsigned i = 0; old && old[i] && i + 1 < sizeof(keep); i++) {
		keep[i] = old[i];
	}
	(void)setenv("OCEANMETAL_FC_MISS_LOG", "", 1);
	id gps = have ? image_layer_pipeline(dev, 7, 1) : NULL;     /* also after a failure: compares */
	(void)setenv("OCEANMETAL_FC_MISS_LOG", old ? keep : "/private/var/tmp/oceanmetal-fc-misses.txt", 1);
	if (gps) {
		ok &= ca_timing_run(dev, q, "generic fallback", gps, &sc, 5);
		msg_v(gps, "release");
	} else if (have) {
		ok = result("timing (no generic fallback pipeline)", 0);
	}
	id objs[] = { sc.vb, sc.ib, sc.wall, sc.icon[0], sc.icon[1], sc.icon[2], sc.icon[3], sc.samp };
	for (unsigned i = 0; i < sizeof(objs) / sizeof(objs[0]); i++) {
		if (objs[i]) {
			msg_v(objs[i], "release");
		}
	}
	return ok;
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
		ok &= big_frame(dev, q);
		ok &= image_filter(dev, q);
		if (g_ca_timing) {
			ok &= ca_timing(dev, q);
			ok &= mtl_probe_cc(dev, q, say_fn);
		}
		msg_v(q, "release");
	}
	if (ps) {
		msg_v(ps, "release");
	}
	say(ok ? "mtl-probe: CA frame PASS\n" : "mtl-probe: CA frame FAIL\n");
	return ok;
}
