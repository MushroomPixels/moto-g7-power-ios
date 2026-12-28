/*
 * mtl-probe YCBCR test: a bi-planar 4:2:0 IOSurface drawn the way
 * CoreAnimation draws a '420f' / '420v' image layer on OceanMetal
 * (docs/metal-ca-compositing.md 6.5), compared with a CPU YCbCr -> RGB
 * reference.
 *   - The surface: IOSurfaceCreate with IOSurfaceWidth 720, IOSurfaceHeight
 *     1520 and IOSurfacePixelFormat only, so the kernel lays out its default
 *     planes (xnu 2091: Y 720x1520 1 byte, CbCr 360x760 2 bytes on the next
 *     16 KB page, rows 64-byte aligned). Checked: 2 planes, those sizes,
 *     bytesPerRow a multiple of 64, plane 1 page aligned after plane 0.
 *   - Its planes as CA's update_surface makes them with no native YCbCr
 *     formats: plane 0 R8Unorm, plane 1 RG8Unorm, newTextureWithDescriptor:
 *     iosurface:plane:, usage ShaderRead. Both must take the zero-copy import
 *     (oceanIOSurfaceMode 'i': base = import GPU address + plane offset).
 *   - The pipeline: QuartzCore's default.metallib, fixed_vert_lph_spc
 *     (fc_generic 0, layout 0, texcoord counts 2 / 0: VfxU200Xh) +
 *     fixed_frag_lph_cpf with the 58 constants of TimgA2Xhfc_Iybr/A1 (the
 *     pipelinelib's frag.TimgA2Xhfc_Iybr with one attachment: image function
 *     20, 2 planes, 2 texture coordinates, has_image_0A/0B, has_lod_bias,
 *     has_ycbcr_matrix), no blending (PBGRAXm_TimgA2Xhfc_Iybr), into a
 *     720x1520 BGRA8 IOSurface.
 *   - The bindings CA's MetalContext::draw makes: VS buffer 0 vertices
 *     (float4 position, float2 texcoord0, half4 colour), 2 the MVP matrix,
 *     3 the texture matrices (float4 scale.xy offset.zw per image), 4 the
 *     chroma matrices (luma -> chroma coordinates, identity here); FS buffer
 *     1 the uniforms, 2 lod_bias, 3 ycbcr_matrix (per image three half4: Y,
 *     Cb, Cr coefficients and the bias, CA's layout), texture 3 = Y
 *     (img_tex_0A), texture 5 = CbCr (img_tex_0B), sampler 0.
 *   - The matrix CA picks (CA::Render::iosurface_ycbcr_matrix): with no
 *     kIOSurfaceYCbCrMatrix on the surface BT.601, full range for '420f',
 *     video range for '420v' (a BT.709-tagged '420v' gets the 709 one: third
 *     case). Written here from the ITU-R coefficients (Kr, Kb) with 8-bit
 *     range offsets (16/255, 128/255; scales 255/219, 255/224), not copied
 *     from QuartzCore (CA's own table differs by under 0.4 %).
 * Every pixel is compared with the CPU reference (the same BT.601 / 709
 * equations in double, clamped): within 3 / 255 per channel, alpha 255.
 * A fourth case has the app switcher's snapshot surface (SpringBoard, boots 120-137): 503x1064
 * '420f', chroma 252x532, drawn 1:1 into the top-left 503x1064 of the target with the chroma
 * matrix scaled by 503 / 504 (CA's luma -> chroma coordinates for an odd width).
 *   mtl-probe: YCBCR 420f 720x1520 BT.601 full range: Y 720x1520 bpr 768 offset 0 mode i,
 *     CbCr 360x760 bpr 768 offset 1179648 mode i; status 4, 1094400/1094400 pixels right
 *     (max error E): PASS
 * then "mtl-probe: YCBCR PASS" or "YCBCR FAIL". Needs the cache entries of
 * TimgA2Xhfc_Iybr/A1 and its vertex set (cavariants.py's adreno set).
 *
 * SPDX-License-Identifier: MIT
 */
#include "runtime.h"

int mtl_probe_ycbcr(id dev, void (*say)(const char *));

static void (*say)(const char *);

static SEL S(const char *n) { return sel_registerName(n); }
static id cls(const char *n) { return (id)objc_getClass(n); }
static id msg_id(id o, const char *s) { return ((id (*)(id, SEL))objc_msgSend)(o, S(s)); }
static uint64_t msg_u64(id o, const char *s) { return ((uint64_t (*)(id, SEL))objc_msgSend)(o, S(s)); }
static void msg_v(id o, const char *s) { ((void (*)(id, SEL))objc_msgSend)(o, S(s)); }
static void msg_v_id(id o, const char *s, id a) { ((void (*)(id, SEL, id))objc_msgSend)(o, S(s), a); }
static void msg_v_u64(id o, const char *s, uint64_t a) { ((void (*)(id, SEL, uint64_t))objc_msgSend)(o, S(s), a); }
static id msg_id_u64(id o, const char *s, uint64_t a) { return ((id (*)(id, SEL, uint64_t))objc_msgSend)(o, S(s), a); }
static void msg_v_id_u64(id o, const char *s, id a, uint64_t b) { ((void (*)(id, SEL, id, uint64_t))objc_msgSend)(o, S(s), a, b); }
static void msg_v_ptr_u64_u64(id o, const char *s, const void *a, uint64_t b, uint64_t c)
{
	((void (*)(id, SEL, const void *, uint64_t, uint64_t))objc_msgSend)(o, S(s), a, b, c);
}
static id str(const char *s) { return ((id (*)(id, SEL, const char *))objc_msgSend)(cls("NSString"), S("stringWithUTF8String:"), s); }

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
sayx(const char *label, uint32_t v)
{
	char b[11] = "0x";
	for (int i = 0; i < 8; i++) {
		unsigned d = (v >> (28 - 4 * i)) & 0xfu;
		b[2 + i] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
	}
	b[10] = 0;
	say(label);
	say(b);
}

#define FCC(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))
#define YW 720
#define YH 1520
#define PF_R8 10
#define PF_RG8 30
#define PF_BGRA8 80
#define USAGE_READ 1
#define USAGE_RT_READ 5
#define DT_UCHAR 49
#define DT_UCHAR3 51
#define DT_BOOL 53
#define VF_FLOAT4 31
#define VF_FLOAT2 29
#define VF_HALF4 27
#define LOAD_CLEAR 2
#define STORE_STORE 1
#define PRIM_TRIANGLE 3
#define CB_COMPLETED 4
#define TOL 3

struct cc4 {
	double r, g, b, a;
};
struct vp6 {
	double x, y, w, h, zn, zf;
};
struct vtx {
	float pos[4];
	float uv[2];
	uint16_t color[4];      /* half4 */
};

static void
dset(id d, const char *key, uint32_t v)
{
	id n = ((id (*)(id, SEL, uint32_t))objc_msgSend)(cls("NSNumber"), S("numberWithUnsignedInt:"), v);
	((void (*)(id, SEL, id, id))objc_msgSend)(d, S("setObject:forKey:"), n, str(key));
}

static void
set_const(id cv, const char *name, uint32_t type, uint8_t v)
{
	((void (*)(id, SEL, const void *, uint64_t, id))objc_msgSend)(cv, S("setConstantValue:type:withName:"), &v, type,
	    str(name));
}

/* PBGRAXm_TimgA2Xhfc_Iybr with one attachment: VfxU200Xh + TimgA2Xhfc_Iybr/A1, no blending */
static id
ycbcr_pipeline(id dev)
{
	id url = ((id (*)(id, SEL, id))objc_msgSend)(cls("NSURL"), S("fileURLWithPath:"),
	    str("/System/Library/Frameworks/QuartzCore.framework/default.metallib"));
	id err = NULL;
	id lib = ((id (*)(id, SEL, id, id *))objc_msgSend)(dev, S("newLibraryWithURL:error:"), url, &err);
	if (lib == NULL) {
		return NULL;
	}
	static const char *const u8[] = {
		"fc_attachment_count", "fc_blend_function", "fc_color_inputs0", "fc_color_inputs1", "fc_coord_function0",
		"fc_coord_function1", "fc_dest_count", "fc_dest_index", "fc_destination_function", "fc_filter0", "fc_filter1",
		"fc_image_count", "fc_image_function0", "fc_image_function1", "fc_memoryless_index0", "fc_memoryless_index1",
		"fc_noise_width", "fc_plane_count0", "fc_plane_count1", "fc_texcoord_count0", "fc_texcoord_count1",
		"fc_texture_function", "fc_vertex_layout",
	};
	static const uint8_t u8v[] = { 1, 54, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 20, 0, 0, 0, 0, 2, 0, 2, 0, 1, 0 };
	static const char *const b1[] = {
		"fc_clamp_color", "fc_color_opaque0", "fc_color_opaque1", "fc_debug_xr", "fc_extended_range",
		"fc_framebuffer_fetch", "fc_framebuffer_sample", "fc_generic", "fc_has_asg_77_weights", "fc_has_attachment_0",
		"fc_has_attachment_1", "fc_has_attachment_2", "fc_has_color_cube0", "fc_has_color_cube1", "fc_has_color_params",
		"fc_has_color_trc0", "fc_has_color_trc1", "fc_has_edr_factor", "fc_has_gamma_luts", "fc_has_hdr_scale",
		"fc_has_image_0A", "fc_has_image_0B", "fc_has_image_0C", "fc_has_image_1A", "fc_has_image_1B", "fc_has_image_1C",
		"fc_has_lod_bias", "fc_has_lut_tex", "fc_has_noise_scale", "fc_has_noise_tex", "fc_has_premultiply",
		"fc_has_ycbcr_matrix", "fc_unbounded_range",
	};
	static const uint8_t b1v[] = { 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 0, 0, 0, 0, 1, 0,
		0, 0, 0, 1, 0 };
	_Static_assert(sizeof(u8) / sizeof(u8[0]) == sizeof(u8v) && sizeof(b1) / sizeof(b1[0]) == sizeof(b1v) &&
	    sizeof(u8v) + sizeof(b1v) + 2 == 58, "58 constants");
	id fcv = msg_id(msg_id(cls("MTLFunctionConstantValues"), "alloc"), "init");
	for (unsigned i = 0; i < sizeof(u8v); i++) {
		set_const(fcv, u8[i], DT_UCHAR, u8v[i]);
	}
	for (unsigned i = 0; i < sizeof(b1v); i++) {
		set_const(fcv, b1[i], DT_BOOL, b1v[i]);
	}
	uint8_t op[4] = { 0, 0, 0, 0 };         /* uchar3 (CA stores 4 bytes) */
	((void (*)(id, SEL, const void *, uint64_t, id))objc_msgSend)(fcv, S("setConstantValue:type:withName:"), op,
	    DT_UCHAR3, str("fc_color_opcodes0"));
	((void (*)(id, SEL, const void *, uint64_t, id))objc_msgSend)(fcv, S("setConstantValue:type:withName:"), op,
	    DT_UCHAR3, str("fc_color_opcodes1"));
	id vcv = msg_id(msg_id(cls("MTLFunctionConstantValues"), "alloc"), "init");
	set_const(vcv, "fc_generic", DT_BOOL, 0);
	set_const(vcv, "fc_texcoord_count0", DT_UCHAR, 2);
	set_const(vcv, "fc_texcoord_count1", DT_UCHAR, 0);
	set_const(vcv, "fc_vertex_layout", DT_UCHAR, 0);
	id (*fn_cv)(id, SEL, id, id, id *) = (id (*)(id, SEL, id, id, id *))objc_msgSend;
	id ff = fn_cv(lib, S("newFunctionWithName:constantValues:error:"), str("fixed_frag_lph_cpf"), fcv, &err);
	id vf = fn_cv(lib, S("newFunctionWithName:constantValues:error:"), str("fixed_vert_lph_spc"), vcv, &err);
	id ps = NULL;
	if (ff && vf) {
		id pd = msg_id(msg_id(cls("MTLRenderPipelineDescriptor"), "alloc"), "init");
		msg_v_id(pd, "setVertexFunction:", vf);
		msg_v_id(pd, "setFragmentFunction:", ff);
		id ca = msg_id_u64(msg_id(pd, "colorAttachments"), "objectAtIndexedSubscript:", 0);
		msg_v_u64(ca, "setPixelFormat:", PF_BGRA8);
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
		msg_v_u64(msg_id_u64(msg_id(vd, "layouts"), "objectAtIndexedSubscript:", 0), "setStride:", sizeof(struct vtx));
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

/* ------------------------------------------------------------ YCbCr -> RGB */

struct ycase {
	const char *name;
	uint32_t fourcc;
	double kr, kb;          /* ITU-R luma coefficients: BT.601 0.299 / 0.114, BT.709 0.2126 / 0.0722 */
	int full;               /* full range ('420f') or video range ('420v') */
	uint32_t w, h;          /* the surface (luma) size; chroma (w + 1) / 2 x (h + 1) / 2 */
};

static const struct ycase cases[] = {
	{ "420f 720x1520 BT.601 full range", FCC('4', '2', '0', 'f'), 0.299, 0.114, 1, YW, YH },
	{ "420v 720x1520 BT.601 video range", FCC('4', '2', '0', 'v'), 0.299, 0.114, 0, YW, YH },
	{ "420v 720x1520 BT.709 video range", FCC('4', '2', '0', 'v'), 0.2126, 0.0722, 0, YW, YH },
	/* SpringBoard's app-switcher snapshot (boots 120-137: 503x1064 '420f', an odd width: chroma 252
	 * wide, so the chroma matrix scales x by 503 / 504 as CA's does for such a surface) */
	{ "420f 503x1064 BT.601 full range (app-switcher snapshot)", FCC('4', '2', '0', 'f'), 0.299, 0.114, 1, 503, 1064 },
};

/* the range of the 8-bit code values: Y' = (Y - oy) * sy, C' = (C - 128/255) * sc */
static void
ranges(const struct ycase *c, double *sy, double *oy, double *sc)
{
	*sy = c->full ? 1.0 : 255.0 / 219.0;
	*oy = c->full ? 0.0 : 16.0 / 255.0;
	*sc = c->full ? 1.0 : 255.0 / 224.0;
}

/* CA's ycbcr_matrix layout (fixed_frag_lph_cpf, image function 20): rgb = clamp(m[0].xyz * Y +
 * (m[0].w, m[1].xy) * Cb + (m[1].zw, m[2].x) * Cr + m[2].yzw, 0, 1), alpha 1 */
static void
ca_matrix(const struct ycase *c, float m[12])
{
	double sy, oy, sc, oc = 128.0 / 255.0, kg = 1.0 - c->kr - c->kb;
	ranges(c, &sy, &oy, &sc);
	double cy[3] = { sy, sy, sy };
	double cb[3] = { 0.0, -sc * 2.0 * c->kb * (1.0 - c->kb) / kg, sc * 2.0 * (1.0 - c->kb) };
	double cr[3] = { sc * 2.0 * (1.0 - c->kr), -sc * 2.0 * c->kr * (1.0 - c->kr) / kg, 0.0 };
	for (int i = 0; i < 3; i++) {
		m[i] = (float)cy[i];
		m[3 + i] = (float)cb[i];
		m[6 + i] = (float)cr[i];
		m[9 + i] = (float)-(cy[i] * oy + cb[i] * oc + cr[i] * oc);
	}
}

/* the CPU reference: Y'CbCr -> R'G'B' as the ITU-R recommendation writes it, 0..255 */
static void
reference(const struct ycase *c, uint32_t y8, uint32_t cb8, uint32_t cr8, int out[3])
{
	double sy, oy, sc, kg = 1.0 - c->kr - c->kb;
	ranges(c, &sy, &oy, &sc);
	double y = ((double)y8 / 255.0 - oy) * sy, pb = ((double)cb8 / 255.0 - 128.0 / 255.0) * sc;
	double pr = ((double)cr8 / 255.0 - 128.0 / 255.0) * sc;
	double rgb[3] = { y + 2.0 * (1.0 - c->kr) * pr, 0.0, y + 2.0 * (1.0 - c->kb) * pb };
	rgb[1] = (y - c->kr * rgb[0] - c->kb * rgb[2]) / kg;
	for (int i = 0; i < 3; i++) {
		double v = rgb[i] < 0.0 ? 0.0 : rgb[i] > 1.0 ? 1.0 : rgb[i];
		out[i] = (int)(v * 255.0 + 0.5);
	}
}

/* the pattern: every Y code value, chroma constant over each 2x2 block (so where CA's chroma
 * siting puts the sample inside the block does not matter at 1:1) and covering 0..255 */
static uint32_t pat_y(uint32_t x, uint32_t y) { return (x * 5u + y * 3u + ((x ^ y) & 15u) * 7u) & 0xffu; }
static uint32_t pat_cb(uint32_t bx, uint32_t by) { return (bx * 7u + by * 2u) & 0xffu; }
static uint32_t pat_cr(uint32_t bx, uint32_t by) { return (bx * 3u + by * 5u + 97u) & 0xffu; }

static uint64_t
surf_mode(id tex)
{
	BOOL r = ((BOOL (*)(id, SEL, SEL))objc_msgSend)(tex, S("respondsToSelector:"), S("oceanIOSurfaceMode"));
	return r ? msg_u64(tex, "oceanIOSurfaceMode") : 0;
}

static id
plane_tex(id dev, IOSurfaceRef s, uint32_t plane, uint64_t fmt, uint64_t w, uint64_t h, uint64_t usage)
{
	id td = ((id (*)(id, SEL, uint64_t, uint64_t, uint64_t, BOOL))objc_msgSend)(cls("MTLTextureDescriptor"),
	    S("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"), fmt, w, h, NO);
	msg_v_u64(td, "setUsage:", usage);
	return ((id (*)(id, SEL, id, IOSurfaceRef, uint64_t))objc_msgSend)(dev, S("newTextureWithDescriptor:iosurface:plane:"),
	    td, s, plane);
}

static void
say_plane(const char *label, IOSurfaceRef s, uint32_t p, id tex)
{
	uint8_t *b = IOSurfaceGetBaseAddressOfPlane(s, p);
	sayu(label, IOSurfaceGetWidthOfPlane(s, p));
	sayu("x", IOSurfaceGetHeightOfPlane(s, p));
	sayu(" bpr ", IOSurfaceGetBytesPerRowOfPlane(s, p));
	sayu(" offset ", b ? (uint64_t)(b - (uint8_t *)IOSurfaceGetBaseAddress(s)) : 0);
	uint64_t m = tex ? surf_mode(tex) : 0;
	char mc[2] = { (char)(m ? m : '-'), 0 };
	say(" mode ");
	say(mc);
}

static int
run_case(id dev, id q, id ps, id samp, IOSurfaceRef dst, id dtex, const struct ycase *c)
{
	say("mtl-probe: YCBCR ");
	say(c->name);
	say(": ");
	const uint32_t W = c->w, H = c->h, CW = (W + 1) / 2, CH = (H + 1) / 2;
	id props = msg_id(cls("NSMutableDictionary"), "dictionary");
	dset(props, "IOSurfaceWidth", W);
	dset(props, "IOSurfaceHeight", H);
	dset(props, "IOSurfacePixelFormat", c->fourcc);
	IOSurfaceRef s = IOSurfaceCreate((CFTypeRef)props);
	if (s == NULL) {
		say("IOSurfaceCreate failed: FAIL\n");
		return 0;
	}
	/* xnu 2091's default planes */
	uint8_t *base = IOSurfaceGetBaseAddress(s), *p0 = IOSurfaceGetBaseAddressOfPlane(s, 0);
	uint8_t *p1 = IOSurfaceGetBaseAddressOfPlane(s, 1);
	size_t bpr0 = IOSurfaceGetBytesPerRowOfPlane(s, 0), bpr1 = IOSurfaceGetBytesPerRowOfPlane(s, 1);
	uint64_t off1 = p1 && base ? (uint64_t)(p1 - base) : 0;
	int geo = IOSurfaceGetPlaneCount(s) == 2 && base && p0 == base && p1 && IOSurfaceGetWidthOfPlane(s, 0) == W &&
	    IOSurfaceGetHeightOfPlane(s, 0) == H && IOSurfaceGetWidthOfPlane(s, 1) == CW &&
	    IOSurfaceGetHeightOfPlane(s, 1) == CH && bpr0 >= W && bpr0 % 64 == 0 && bpr1 >= 2 * CW && bpr1 % 64 == 0 &&
	    off1 % 16384 == 0 && off1 >= (uint64_t)bpr0 * H;
	id ty = geo ? plane_tex(dev, s, 0, PF_R8, W, H, USAGE_READ) : NULL;
	id tc = geo ? plane_tex(dev, s, 1, PF_RG8, CW, CH, USAGE_READ) : NULL;
	say_plane("Y ", s, 0, ty);
	say_plane(", CbCr ", s, 1, tc);
	if (!geo || !ty || !tc) {
		say(!geo ? ": plane geometry WRONG (not xnu 2091's default planes): FAIL\n"
			 : ": newTextureWithDescriptor:iosurface:plane: nil: FAIL\n");
		if (ty) {
			msg_v(ty, "release");
		}
		if (tc) {
			msg_v(tc, "release");
		}
		CFRelease(s);
		return 0;
	}
	int zero_copy = surf_mode(ty) == 'i' && surf_mode(tc) == 'i';
	/* fill: Y and CbCr, row padding 0xa5 (never sampled) */
	(void)IOSurfaceLock(s, 0, NULL);
	for (uint32_t y = 0; y < H; y++) {
		uint8_t *r = p0 + (size_t)y * bpr0;
		for (uint32_t x = 0; x < W; x++) {
			r[x] = (uint8_t)pat_y(x, y);
		}
		for (size_t x = W; x < bpr0; x++) {
			r[x] = 0xa5;
		}
	}
	for (uint32_t y = 0; y < CH; y++) {
		uint8_t *r = p1 + (size_t)y * bpr1;
		for (uint32_t x = 0; x < CW; x++) {
			r[2 * x] = (uint8_t)pat_cb(x, y);
			r[2 * x + 1] = (uint8_t)pat_cr(x, y);
		}
		for (size_t x = 2 * CW; x < bpr1; x++) {
			r[x] = 0xa5;
		}
	}
	(void)IOSurfaceUnlock(s, 0, NULL);

	/* the draw, as MetalContext::draw binds it */
	static const struct vtx quad[6] = {
		{ { -1, -1, 0, 1 }, { 0, 1 }, { 0x3c00, 0x3c00, 0x3c00, 0x3c00 } },
		{ { 1, -1, 0, 1 }, { 1, 1 }, { 0x3c00, 0x3c00, 0x3c00, 0x3c00 } },
		{ { -1, 1, 0, 1 }, { 0, 0 }, { 0x3c00, 0x3c00, 0x3c00, 0x3c00 } },
		{ { -1, 1, 0, 1 }, { 0, 0 }, { 0x3c00, 0x3c00, 0x3c00, 0x3c00 } },
		{ { 1, -1, 0, 1 }, { 1, 1 }, { 0x3c00, 0x3c00, 0x3c00, 0x3c00 } },
		{ { 1, 1, 0, 1 }, { 1, 0 }, { 0x3c00, 0x3c00, 0x3c00, 0x3c00 } },
	};
	static const float mvp[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
	static const float texmat[8] = { 1, 1, 0, 0, 1, 1, 0, 0 };     /* per image: scale.xy, offset.zw */
	/* luma -> chroma coordinates: chroma texel x / 2 at luma texel x also for an odd size */
	const float chroma[8] = { (float)W / (float)(2 * CW), (float)H / (float)(2 * CH), 0, 0, 1, 1, 0, 0 };
	static const uint8_t uniforms[176];
	float lod = 0.0f, mf[12];
	__fp16 mh[24];                  /* two images' three half4 (CA allocates both) */
	ca_matrix(c, mf);
	for (int i = 0; i < 24; i++) {
		mh[i] = (__fp16)(i < 12 ? mf[i] : 0.0f);
	}
	id cb = msg_id(q, "commandBuffer");
	id rpd = msg_id(cls("MTLRenderPassDescriptor"), "renderPassDescriptor");
	id ca = msg_id_u64(msg_id(rpd, "colorAttachments"), "objectAtIndexedSubscript:", 0);
	msg_v_id(ca, "setTexture:", dtex);
	msg_v_u64(ca, "setLoadAction:", LOAD_CLEAR);
	msg_v_u64(ca, "setStoreAction:", STORE_STORE);
	struct cc4 magenta = { 1, 0, 1, 1 };
	((void (*)(id, SEL, struct cc4))objc_msgSend)(ca, S("setClearColor:"), magenta);
	id enc = ((id (*)(id, SEL, id))objc_msgSend)(cb, S("renderCommandEncoderWithDescriptor:"), rpd);
	struct vp6 vp = { 0, 0, W, H, 0, 1 };
	((void (*)(id, SEL, struct vp6))objc_msgSend)(enc, S("setViewport:"), vp);
	msg_v_id(enc, "setRenderPipelineState:", ps);
	msg_v_ptr_u64_u64(enc, "setVertexBytes:length:atIndex:", quad, sizeof(quad), 0);
	msg_v_ptr_u64_u64(enc, "setVertexBytes:length:atIndex:", mvp, sizeof(mvp), 2);
	msg_v_ptr_u64_u64(enc, "setVertexBytes:length:atIndex:", texmat, sizeof(texmat), 3);
	msg_v_ptr_u64_u64(enc, "setVertexBytes:length:atIndex:", chroma, sizeof(chroma), 4);
	msg_v_ptr_u64_u64(enc, "setFragmentBytes:length:atIndex:", uniforms, sizeof(uniforms), 1);
	msg_v_ptr_u64_u64(enc, "setFragmentBytes:length:atIndex:", &lod, sizeof(lod), 2);
	msg_v_ptr_u64_u64(enc, "setFragmentBytes:length:atIndex:", mh, sizeof(mh), 3);
	msg_v_id_u64(enc, "setFragmentTexture:atIndex:", ty, 3);       /* img_tex_0A */
	msg_v_id_u64(enc, "setFragmentTexture:atIndex:", tc, 5);       /* img_tex_0B */
	msg_v_id_u64(enc, "setFragmentSamplerState:atIndex:", samp, 0);
	((void (*)(id, SEL, uint64_t, uint64_t, uint64_t))objc_msgSend)(enc, S("drawPrimitives:vertexStart:vertexCount:"),
	    PRIM_TRIANGLE, 0, 6);
	msg_v(enc, "endEncoding");
	msg_v(cb, "commit");
	msg_v(cb, "waitUntilCompleted");
	uint64_t st = msg_u64(cb, "status");

	/* compare every pixel with the CPU reference */
	uint64_t good = 0, n = (uint64_t)W * H, first = ~0ull, zeros = 0;
	int z[3];
	reference(c, 0, 0, 0, z);       /* what every pixel is if both planes sample as 0 (boot 111) */
	int maxerr = 0;
	uint32_t got_first = 0, want_first = 0;
	uint8_t *d = IOSurfaceGetBaseAddress(dst);
	size_t dbpr = IOSurfaceGetBytesPerRow(dst);
	(void)IOSurfaceLock(dst, kIOSurfaceLockReadOnly, NULL);
	for (uint32_t y = 0; st == CB_COMPLETED && y < H; y++) {
		const uint8_t *r = d + (size_t)y * dbpr;
		for (uint32_t x = 0; x < W; x++) {
			int e[3], ok = r[4 * x + 3] == 255;
			reference(c, pat_y(x, y), pat_cb(x / 2, y / 2), pat_cr(x / 2, y / 2), e);
			for (int ch = 0; ch < 3; ch++) {
				int dv = (int)r[4 * x + 2 - ch] - e[ch];   /* BGRA bytes */
				dv = dv < 0 ? -dv : dv;
				maxerr = dv > maxerr ? dv : maxerr;
				ok &= dv <= TOL;
			}
			good += (uint64_t)ok;
			int zd = 0;
			for (int ch = 0; ch < 3; ch++) {
				int dv = (int)r[4 * x + 2 - ch] - z[ch];
				zd |= dv > TOL || dv < -TOL;
			}
			zeros += (uint64_t)!zd;
			if (!ok && first == ~0ull) {
				first = (uint64_t)y * W + x;
				got_first = (uint32_t)r[4 * x] | (uint32_t)r[4 * x + 1] << 8 | (uint32_t)r[4 * x + 2] << 16 |
				    (uint32_t)r[4 * x + 3] << 24;
				want_first = (uint32_t)e[2] | (uint32_t)e[1] << 8 | (uint32_t)e[0] << 16 | 0xff000000u;
			}
		}
	}
	(void)IOSurfaceUnlock(dst, kIOSurfaceLockReadOnly, NULL);
	sayu("; status ", st);
	sayu(", ", good);
	sayu("/", n);
	sayu(" pixels right (max error ", (uint64_t)maxerr);
	say(")");
	if (first != ~0ull) {
		sayu(", first wrong x ", first % W);
		sayu(" y ", first / W);
		sayx(" pixel ", got_first);
		sayx(" want ", want_first);
	}
	if (good != n) {
		sayu(" [", zeros);
		say(" pixels equal the matrix applied to Y = Cb = Cr = 0");
		say(zeros == n ? ": both plane textures sample as 0 (texture state / descriptors, not the conversion)]"
			       : "]");
		if (first != ~0ull) {
			uint32_t fx = (uint32_t)(first % W), fy = (uint32_t)(first / W);
			sayu(" [first wrong pixel's input Y ", pat_y(fx, fy));
			sayu(" Cb ", pat_cb(fx / 2, fy / 2));
			sayu(" Cr ", pat_cr(fx / 2, fy / 2));
			say("]");
		}
	}
	if (!zero_copy) {
		say(" (not the zero-copy import)");
	}
	int pass = st == CB_COMPLETED && good == n && zero_copy;
	say(pass ? ": PASS\n" : ": FAIL\n");
	msg_v(ty, "release");
	msg_v(tc, "release");
	CFRelease(s);
	return pass;
}

int
mtl_probe_ycbcr(id dev, void (*sayfn)(const char *))
{
	say = sayfn;
	say("mtl-probe: YCBCR: '420f' / '420v' IOSurfaces drawn through CoreAnimation's YCbCr image-layer pipeline "
	    "(TimgA2Xhfc_Iybr/A1 + VfxU200Xh) into BGRA8, against a CPU BT.601 / 709 reference\n");
	id ps = ycbcr_pipeline(dev);
	if (ps == NULL) {
		say("mtl-probe: YCBCR: no pipeline (QuartzCore default.metallib, or TimgA2Xhfc_Iybr/A1 / VfxU200Xh not in "
		    "the shader cache): FAIL\n");
		return 0;
	}
	/* the target: a 720x1520 BGRA IOSurface (CA's swap surface size) */
	id props = msg_id(cls("NSMutableDictionary"), "dictionary");
	dset(props, "IOSurfaceWidth", YW);
	dset(props, "IOSurfaceHeight", YH);
	dset(props, "IOSurfaceBytesPerElement", 4);
	dset(props, "IOSurfaceBytesPerRow", YW * 4);
	dset(props, "IOSurfacePixelFormat", FCC('B', 'G', 'R', 'A'));
	IOSurfaceRef dst = IOSurfaceCreate((CFTypeRef)props);
	id dtex = dst ? plane_tex(dev, dst, 0, PF_BGRA8, YW, YH, USAGE_RT_READ) : NULL;
	id q = msg_id(dev, "newCommandQueue");
	id sd = msg_id(msg_id(cls("MTLSamplerDescriptor"), "alloc"), "init");    /* nearest, clamp to edge */
	id samp = sd ? ((id (*)(id, SEL, id))objc_msgSend)(dev, S("newSamplerStateWithDescriptor:"), sd) : NULL;
	int setup = dtex && q && samp, ok = setup;
	if (!setup) {
		say("mtl-probe: YCBCR: no BGRA target, queue or sampler: FAIL\n");
	}
	for (unsigned i = 0; setup && i < sizeof(cases) / sizeof(cases[0]); i++) {
		void *pool = objc_autoreleasePoolPush();
		ok &= run_case(dev, q, ps, samp, dst, dtex, &cases[i]);
		objc_autoreleasePoolPop(pool);
	}
	say(ok ? "mtl-probe: YCBCR PASS\n" : "mtl-probe: YCBCR FAIL\n");
	if (samp) {
		msg_v(samp, "release");
	}
	if (sd) {
		msg_v(sd, "release");
	}
	if (q) {
		msg_v(q, "release");
	}
	if (dtex) {
		msg_v(dtex, "release");
	}
	if (dst) {
		CFRelease(dst);
	}
	msg_v(ps, "release");
	return ok;
}
