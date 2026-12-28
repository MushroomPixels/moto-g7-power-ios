/*
 * mtl-probe SURF test: the IOSurfaces CoreAnimation samples for the UI and
 * the wallpaper poster (docs/metal-ca-compositing.md "IOSurface planes and
 * formats", docs/wallpaper-statusbar.md 2.2), through
 * newTextureWithDescriptor:iosurface:plane: with the pixel format CA asks for
 * per plane (no native YCbCr formats: R8Unorm luma + RG8Unorm CbCr):
 *   - 'BGRA' 1326 wide at 6144 bytes per row (the poster's), and at 5320
 *     (not a multiple of 64: the driver repacks the rows into a GPU copy);
 *   - 'L008' masks as R8Unorm (bytesPerRow 704 and a tight 650), 'L008' as
 *     A8Unorm, 'LA08' as RG8Unorm, 'L016' as R16Unorm;
 *   - bi-planar '420f': plane 0 (Y, R8Unorm) and plane 1 (CbCr, RG8Unorm,
 *     half size) at the kernel's plane offset; plane 1 at a client offset
 *     that is not 64-byte aligned (copy path) and with a 112-byte
 *     bytesPerRow (repack).
 * Each surface is filled on the CPU, every texel is sampled by m11_sample
 * (mtl-probe-m11.c: default sampler, nearest, at the texel centres, into a
 * float4 buffer) and compared (+-0.003). The driver's choice ('i' zero-copy
 * import, 'c' copy, 'r' repack; private oceanIOSurfaceMode) is printed; for
 * the repack and misaligned cases it must be 'r' / 'c', for the others 'i'
 * or 'c' depends on the kernel (API 3 + oceansmmu=1 imports any surface).
 * One "mtl-probe: SURF <name>: ... PASS|FAIL" line per texture, then
 * "mtl-probe: SURF PASS" or "SURF FAIL". Needs the M11 library
 * (-DOM_M11_LIB, shader cache from mkcache-m11.sh).
 *
 * First, without the M11 library, "SURF scanout" (boot 119: backboardd draws
 * every other frame into the display's own memory, IOSurface 1): a 'BGRA'
 * surface made the scanout surface through the private
 * -oceanSetScanoutSurfaceID: gets a render target texture in mode 's' (a
 * private copy); a render pass clears it, and after waitUntilCompleted every
 * pixel of the surface holds the clear colour, and a second command buffer
 * that only loads and stores leaves it so. Twice: with the GPU publish (a 2D
 * blit at the end of the command buffer's stream, the default) and the CPU
 * publish (a copy at retirement), switched with the private
 * -oceanSetScanoutPublishGPU:; -oceanScanoutPublishes must show that the
 * mode asked for did both publishes (no silent fallback to the CPU copy).
 *
 * SPDX-License-Identifier: MIT
 */
#include "runtime.h"

int mtl_probe_surf(id dev, void (*say)(const char *));
id mtl_probe_m11_sample_pipeline(id dev);

static void (*say)(const char *);

struct mtl_size {
	uint64_t w, h, d;
};

static SEL S(const char *n) { return sel_registerName(n); }
static id msg_id(id o, const char *s) { return ((id (*)(id, SEL))objc_msgSend)(o, S(s)); }
static uint64_t msg_u64(id o, const char *s) { return ((uint64_t (*)(id, SEL))objc_msgSend)(o, S(s)); }
static id msg_id_id(id o, const char *s, id a) { return ((id (*)(id, SEL, id))objc_msgSend)(o, S(s), a); }
static void msg_v(id o, const char *s) { ((void (*)(id, SEL))objc_msgSend)(o, S(s)); }
static void msg_v_id(id o, const char *s, id a) { ((void (*)(id, SEL, id))objc_msgSend)(o, S(s), a); }
static void msg_v_u64(id o, const char *s, uint64_t a) { ((void (*)(id, SEL, uint64_t))objc_msgSend)(o, S(s), a); }
static void msg_v_id_u64(id o, const char *s, id a, uint64_t b) { ((void (*)(id, SEL, id, uint64_t))objc_msgSend)(o, S(s), a, b); }
static void msg_v_id_u64_u64(id o, const char *s, id a, uint64_t b, uint64_t c)
{
	((void (*)(id, SEL, id, uint64_t, uint64_t))objc_msgSend)(o, S(s), a, b, c);
}
static void msg_v_ptr_u64_u64(id o, const char *s, const void *a, uint64_t b, uint64_t c)
{
	((void (*)(id, SEL, const void *, uint64_t, uint64_t))objc_msgSend)(o, S(s), a, b, c);
}
static void msg_v_size_size(id o, const char *s, struct mtl_size a, struct mtl_size b)
{
	((void (*)(id, SEL, struct mtl_size, struct mtl_size))objc_msgSend)(o, S(s), a, b);
}

static void
sayn(const char *label, uint64_t v, int hex)
{
	char b[24];
	int i = 23;
	b[i] = 0;
	do {
		unsigned d = (unsigned)(v % (hex ? 16 : 10));
		b[--i] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
		v /= hex ? 16 : 10;
	} while (v);
	if (hex) {
		b[--i] = 'x';
		b[--i] = '0';
	}
	say(label);
	say(&b[i]);
}
static void sayu(const char *l, uint64_t v) { sayn(l, v, 0); }

/* ------------------------------------------------------------ surfaces */

#define FCC(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))

struct plane_spec {
	uint32_t w, h, bpe, bpr;        /* bpr 0: the kernel's default (64-byte aligned) */
	uint32_t off;                   /* 0: the kernel's default (page aligned after the previous plane) */
};

struct scase {
	const char *name;
	uint32_t fourcc, bpe, bpr;      /* one-plane surfaces: bytes per element, bytesPerRow (0: default) */
	uint32_t w, h;
	uint32_t nplanes;               /* 0: not planar */
	struct plane_spec pl[2];
	uint32_t plane;                 /* the plane sampled */
	uint32_t fmt;                   /* MTLPixelFormat CoreAnimation uses for it */
	int must;                       /* 0, or the mode the driver must pick ('r', 'c') */
};

static const struct scase cases[] = {
	{ "BGRA 1326x8 bpr 6144 (poster)", FCC('B', 'G', 'R', 'A'), 4, 6144, 1326, 8, 0, { { 0 } }, 0, 80, 0 },
	{ "BGRA 1326x8 bpr 5320 (repack)", FCC('B', 'G', 'R', 'A'), 4, 5320, 1326, 8, 0, { { 0 } }, 0, 80, 'r' },
	{ "L008 650x40 as R8", FCC('L', '0', '0', '8'), 1, 0, 650, 40, 0, { { 0 } }, 0, 10, 0 },
	{ "L008 650x40 bpr 650 as R8 (repack)", FCC('L', '0', '0', '8'), 1, 650, 650, 40, 0, { { 0 } }, 0, 10, 'r' },
	{ "L008 256x16 as A8", FCC('L', '0', '0', '8'), 1, 0, 256, 16, 0, { { 0 } }, 0, 1, 0 },
	{ "LA08 100x20 as RG8", FCC('L', 'A', '0', '8'), 2, 0, 100, 20, 0, { { 0 } }, 0, 30, 0 },
	{ "L016 64x16 as R16", FCC('L', '0', '1', '6'), 2, 0, 64, 16, 0, { { 0 } }, 0, 20, 0 },
	{ "420f 112x64 plane 0 (Y, R8)", FCC('4', '2', '0', 'f'), 0, 0, 112, 64, 2,
	  { { 112, 64, 1, 0, 0 }, { 56, 32, 2, 0, 0 } }, 0, 10, 0 },
	{ "420f 112x64 plane 1 (CbCr, RG8)", FCC('4', '2', '0', 'f'), 0, 0, 112, 64, 2,
	  { { 112, 64, 1, 0, 0 }, { 56, 32, 2, 0, 0 } }, 1, 30, 0 },
	{ "420f plane 1 at offset 8208 (copy)", FCC('4', '2', '0', 'f'), 0, 0, 112, 64, 2,
	  { { 112, 64, 1, 128, 0 }, { 56, 32, 2, 128, 8208 } }, 1, 30, 'c' },
	{ "420f plane 1 bpr 112 (repack)", FCC('4', '2', '0', 'f'), 0, 0, 112, 64, 2,
	  { { 112, 64, 1, 128, 0 }, { 56, 32, 2, 112, 16384 } }, 1, 30, 'r' },
};

static id
num(uint32_t v)
{
	return ((id (*)(id, SEL, uint32_t))objc_msgSend)((id)objc_getClass("NSNumber"), S("numberWithUnsignedInt:"), v);
}

static void
dset(id d, const char *key, uint32_t v)
{
	id k = ((id (*)(id, SEL, const char *))objc_msgSend)((id)objc_getClass("NSString"), S("stringWithUTF8String:"), key);
	((void (*)(id, SEL, id, id))objc_msgSend)(d, S("setObject:forKey:"), num(v), k);
}

static void
dset_obj(id d, const char *key, id v)
{
	id k = ((id (*)(id, SEL, const char *))objc_msgSend)((id)objc_getClass("NSString"), S("stringWithUTF8String:"), key);
	((void (*)(id, SEL, id, id))objc_msgSend)(d, S("setObject:forKey:"), v, k);
}

static IOSurfaceRef
make_surface(const struct scase *c)
{
	id props = msg_id((id)objc_getClass("NSMutableDictionary"), "dictionary");
	if (props == NULL) {
		return NULL;
	}
	dset(props, "IOSurfaceWidth", c->w);
	dset(props, "IOSurfaceHeight", c->h);
	dset(props, "IOSurfacePixelFormat", c->fourcc);
	if (c->nplanes == 0) {
		dset(props, "IOSurfaceBytesPerElement", c->bpe);
		if (c->bpr) {
			dset(props, "IOSurfaceBytesPerRow", c->bpr);
		}
	} else {
		dset(props, "IOSurfaceBytesPerElement", 1);
		id arr = msg_id((id)objc_getClass("NSMutableArray"), "array");
		for (uint32_t i = 0; i < c->nplanes; i++) {
			const struct plane_spec *p = &c->pl[i];
			id pd = msg_id((id)objc_getClass("NSMutableDictionary"), "dictionary");
			dset(pd, "IOSurfacePlaneWidth", p->w);
			dset(pd, "IOSurfacePlaneHeight", p->h);
			dset(pd, "IOSurfacePlaneBytesPerElement", p->bpe);
			if (p->bpr) {
				dset(pd, "IOSurfacePlaneBytesPerRow", p->bpr);
			}
			if (p->off) {
				dset(pd, "IOSurfacePlaneOffset", p->off);
			}
			msg_v_id(arr, "addObject:", pd);
		}
		dset_obj(props, "IOSurfacePlaneInfo", arr);
	}
	return IOSurfaceCreate((CFTypeRef)props);
}

/* the byte (or 16-bit value) a texel channel holds */
static uint32_t
pattern(uint32_t k, uint32_t x, uint32_t y, uint32_t ch)
{
	return (x * 7u + y * 13u + ch * 61u + k * 17u + (x >> 3) * (y + 1u)) & 0xffu;
}

static uint32_t
pattern16(uint32_t k, uint32_t x, uint32_t y)
{
	return (x * 1031u + y * 4099u + k * 257u) & 0xffffu;
}

/* the float4 m11_sample writes for texel (x, y) of FMT */
static void
expect(uint32_t fmt, uint32_t k, uint32_t x, uint32_t y, float out[4])
{
	float v0 = (float)pattern(k, x, y, 0) / 255.0f, v1 = (float)pattern(k, x, y, 1) / 255.0f;
	float v2 = (float)pattern(k, x, y, 2) / 255.0f, v3 = (float)pattern(k, x, y, 3) / 255.0f;
	out[0] = out[1] = out[2] = 0.0f;
	out[3] = 1.0f;
	switch (fmt) {
	case 10: out[0] = v0; break;                                    /* R8Unorm */
	case 1: out[3] = v0; break;                                     /* A8Unorm */
	case 30: out[0] = v0; out[1] = v1; break;                       /* RG8Unorm */
	case 20: out[0] = (float)pattern16(k, x, y) / 65535.0f; break;  /* R16Unorm */
	case 80: out[0] = v2; out[1] = v1; out[2] = v0; out[3] = v3; break;    /* BGRA8: bytes B G R A */
	default: break;
	}
}

static void
fill(IOSurfaceRef s, const struct scase *c, uint32_t k, uint32_t w, uint32_t h, uint32_t bpp)
{
	(void)IOSurfaceLock(s, 0, NULL);
	uint8_t *base = c->nplanes ? IOSurfaceGetBaseAddressOfPlane(s, c->plane) : IOSurfaceGetBaseAddress(s);
	size_t bpr = c->nplanes ? IOSurfaceGetBytesPerRowOfPlane(s, c->plane) : IOSurfaceGetBytesPerRow(s);
	for (uint32_t y = 0; y < h; y++) {
		uint8_t *row = base + (size_t)y * bpr;
		for (uint32_t x = 0; x < w; x++) {
			if (c->fmt == 20) {
				uint32_t v = pattern16(k, x, y);
				row[2 * x] = (uint8_t)v;
				row[2 * x + 1] = (uint8_t)(v >> 8);
				continue;
			}
			for (uint32_t ch = 0; ch < bpp; ch++) {
				row[x * bpp + ch] = (uint8_t)pattern(k, x, y, ch);
			}
		}
		for (size_t x = (size_t)w * bpp; x < bpr; x++) {
			row[x] = 0xa5;  /* row padding: must never be sampled */
		}
	}
	(void)IOSurfaceUnlock(s, 0, NULL);
}

static uint32_t
local_w(uint32_t w)
{
	for (uint32_t d = 64; d > 1; d--) {
		if (w % d == 0) {
			return d;
		}
	}
	return 1;
}

/* the driver's choice for an IOSurface texture (OceanMetal's private oceanIOSurfaceMode), 0 if unknown */
static uint64_t
surf_mode(id tex)
{
	BOOL r = ((BOOL (*)(id, SEL, SEL))objc_msgSend)(tex, S("respondsToSelector:"), S("oceanIOSurfaceMode"));
	return r ? msg_u64(tex, "oceanIOSurfaceMode") : 0;
}

static int
run_case(id dev, id q, id ps, id samp, const struct scase *c, uint32_t k)
{
	say("mtl-probe: SURF ");
	say(c->name);
	say(": ");
	IOSurfaceRef s = make_surface(c);
	if (s == NULL) {
		say("IOSurfaceCreate failed: FAIL\n");
		return 0;
	}
	uint32_t w = c->nplanes ? (uint32_t)IOSurfaceGetWidthOfPlane(s, c->plane) : (uint32_t)IOSurfaceGetWidth(s);
	uint32_t h = c->nplanes ? (uint32_t)IOSurfaceGetHeightOfPlane(s, c->plane) : (uint32_t)IOSurfaceGetHeight(s);
	size_t bpr = c->nplanes ? IOSurfaceGetBytesPerRowOfPlane(s, c->plane) : IOSurfaceGetBytesPerRow(s);
	uint8_t *pb = c->nplanes ? IOSurfaceGetBaseAddressOfPlane(s, c->plane) : IOSurfaceGetBaseAddress(s);
	uint64_t off = pb ? (uint64_t)(pb - (uint8_t *)IOSurfaceGetBaseAddress(s)) : 0;
	uint32_t bpp = c->fmt == 30 || c->fmt == 20 ? 2 : c->fmt == 80 ? 4 : 1;
	sayu("surface ", IOSurfaceGetID(s));
	sayu(" planes ", IOSurfaceGetPlaneCount(s));
	sayu(" plane ", c->plane);
	sayu(" ", w);
	sayu("x", h);
	sayu(" bpr ", bpr);
	sayu(" offset ", off);
	int pass = pb != NULL && w == (c->nplanes ? c->pl[c->plane].w : c->w) && h == (c->nplanes ? c->pl[c->plane].h : c->h);
	if (!pass) {
		say(": surface geometry WRONG: FAIL\n");
		CFRelease(s);
		return 0;
	}
	fill(s, c, k, w, h, bpp);
	id td = ((id (*)(id, SEL, uint64_t, uint64_t, uint64_t, BOOL))objc_msgSend)((id)objc_getClass("MTLTextureDescriptor"),
	    S("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"), c->fmt, w, h, NO);
	msg_v_u64(td, "setUsage:", 1 /* ShaderRead, as update_surface */);
	id tex = ((id (*)(id, SEL, id, IOSurfaceRef, uint64_t))objc_msgSend)(dev, S("newTextureWithDescriptor:iosurface:plane:"),
	    td, s, c->plane);
	if (tex == NULL) {
		say(": newTextureWithDescriptor:iosurface:plane: nil: FAIL\n");
		CFRelease(s);
		return 0;
	}
	int props = msg_u64(tex, "width") == w && msg_u64(tex, "height") == h && msg_u64(tex, "pixelFormat") == c->fmt &&
	    msg_u64(tex, "iosurfacePlane") == c->plane && (IOSurfaceRef)msg_id(tex, "iosurface") == s;
	uint64_t n = (uint64_t)w * h;
	id out = ((id (*)(id, SEL, uint64_t, uint64_t))objc_msgSend)(dev, S("newBufferWithLength:options:"), n * 16, 0);
	float *o = out ? ((float *(*)(id, SEL))objc_msgSend)(out, S("contents")) : NULL;
	id cb = msg_id(q, "commandBuffer");
	id enc = cb ? msg_id(cb, "computeCommandEncoder") : NULL;
	uint64_t st = 0;
	if (o && enc) {
		for (uint64_t i = 0; i < n * 4; i++) {
			o[i] = -1.0f;
		}
		float dim[4] = { 1.0f / (float)w, 1.0f / (float)h, (float)w, 0.0f };
		msg_v_id(enc, "setComputePipelineState:", ps);
		msg_v_id_u64(enc, "setTexture:atIndex:", tex, 0);
		msg_v_id_u64(enc, "setSamplerState:atIndex:", samp, 0);
		msg_v_id_u64_u64(enc, "setBuffer:offset:atIndex:", out, 0, 0);
		msg_v_ptr_u64_u64(enc, "setBytes:length:atIndex:", dim, 16, 1);
		uint32_t lw = local_w(w);
		struct mtl_size groups = { w / lw, h, 1 }, local = { lw, 1, 1 };
		msg_v_size_size(enc, "dispatchThreadgroups:threadsPerThreadgroup:", groups, local);
		msg_v(enc, "endEncoding");
		msg_v(cb, "commit");
		msg_v(cb, "waitUntilCompleted");
		st = msg_u64(cb, "status");
	}
	uint64_t good = 0, first = ~0ull;
	for (uint32_t y = 0; o && st == 4 && y < h; y++) {
		for (uint32_t x = 0; x < w; x++) {
			float e[4];
			expect(c->fmt, k, x, y, e);
			const float *g = o + 4 * ((uint64_t)y * w + x);
			int ok = 1;
			for (int ch = 0; ch < 4; ch++) {
				float d = g[ch] - e[ch];
				ok &= d < 0.003f && d > -0.003f;
			}
			good += ok;
			if (!ok && first == ~0ull) {
				first = (uint64_t)y * w + x;
			}
		}
	}
	uint64_t mode = surf_mode(tex);
	sayu(": status ", st);
	sayu(", ", good);
	sayu("/", n);
	say(" texels right");
	if (first != ~0ull) {
		sayu(", first wrong ", first);
		sayu(" r*1000 = ", (uint64_t)(o[4 * first] < 0 ? 0 : o[4 * first] * 1000.0f));
	}
	char m[2] = { (char)(mode ? mode : '-'), 0 };
	say(", mode ");
	say(m);
	say(props ? "" : ", texture properties WRONG");
	pass = st == 4 && good == n && props && (!c->must || (int)mode == c->must) && (mode == 'i' || mode == 'c' || mode == 'r');
	if (c->must && (int)mode != c->must) {
		char want[2] = { (char)c->must, 0 };
		say(" (must be ");
		say(want);
		say(")");
	}
	say(pass ? ": PASS\n" : ": FAIL\n");
	if (out) {
		msg_v(out, "release");
	}
	msg_v(tex, "release");
	CFRelease(s);
	return pass;
}

struct mtl_clear_color {
	double r, g, b, a;
};

/* one command buffer: a render pass on RT with LOAD (1 Load, 2 Clear) and no draws; its status */
static uint64_t
scan_pass(id q, id rt, uint64_t load, struct mtl_clear_color cc)
{
	id rpd = msg_id((id)objc_getClass("MTLRenderPassDescriptor"), "renderPassDescriptor");
	id ca = ((id (*)(id, SEL, uint64_t))objc_msgSend)(msg_id(rpd, "colorAttachments"), S("objectAtIndexedSubscript:"), 0);
	msg_v_id(ca, "setTexture:", rt);
	msg_v_u64(ca, "setLoadAction:", load);
	msg_v_u64(ca, "setStoreAction:", 1);    /* Store */
	((void (*)(id, SEL, struct mtl_clear_color))objc_msgSend)(ca, S("setClearColor:"), cc);
	id cb = msg_id(q, "commandBuffer");
	id enc = cb ? msg_id_id(cb, "renderCommandEncoderWithDescriptor:", rpd) : NULL;
	if (enc == NULL) {
		return 0;
	}
	msg_v(enc, "endEncoding");
	msg_v(cb, "commit");
	msg_v(cb, "waitUntilCompleted");
	return msg_u64(cb, "status");
}

/* pixels of S (W x H BGRA) other than WANT */
static uint64_t
scan_wrong(IOSurfaceRef s, uint32_t w, uint32_t h, uint32_t want)
{
	uint64_t bad = 0;
	(void)IOSurfaceLock(s, 1 /* read only */, NULL);
	const uint8_t *base = IOSurfaceGetBaseAddress(s);
	size_t bpr = IOSurfaceGetBytesPerRow(s);
	for (uint32_t y = 0; base && y < h; y++) {
		const uint8_t *row = base + (size_t)y * bpr;
		for (uint32_t x = 0; x < w; x++) {
			uint32_t v = (uint32_t)row[4 * x] | (uint32_t)row[4 * x + 1] << 8 | (uint32_t)row[4 * x + 2] << 16 |
			    (uint32_t)row[4 * x + 3] << 24;
			bad += v != want;
		}
	}
	(void)IOSurfaceUnlock(s, 1, NULL);
	return base ? bad : (uint64_t)w * h;
}

/* GPU blits << 32 | CPU copies published so far (-oceanScanoutPublishes) */
static uint64_t
scan_counts(id dev)
{
	return ((uint64_t (*)(id, SEL))objc_msgSend)(dev, S("oceanScanoutPublishes"));
}

static int
scanout_case(id dev, id q, int gpu)
{
	static const struct scase c = { "scanout BGRA 256x64 bpr 1024", FCC('B', 'G', 'R', 'A'), 4, 1024, 256, 64, 0,
		{ { 0 } }, 0, 80, 's' };
	say(gpu ? "mtl-probe: SURF scanout, GPU publish (the display's own memory: drawn into a private copy, a 2D blit "
		  "at the end of the stream): "
		: "mtl-probe: SURF scanout, CPU publish (drawn into a private copy, copied at retirement): ");
	BOOL has = ((BOOL (*)(id, SEL, SEL))objc_msgSend)(dev, S("respondsToSelector:"), S("oceanSetScanoutSurfaceID:")) &&
		   ((BOOL (*)(id, SEL, SEL))objc_msgSend)(dev, S("respondsToSelector:"), S("oceanSetScanoutPublishGPU:"));
	IOSurfaceRef s = has ? make_surface(&c) : NULL;
	if (s == NULL) {
		say(has ? "IOSurfaceCreate failed: FAIL\n"
			: "no -oceanSetScanoutSurfaceID: / -oceanSetScanoutPublishGPU: (not OceanMetal?): FAIL\n");
		return 0;
	}
	((void (*)(id, SEL, BOOL))objc_msgSend)(dev, S("oceanSetScanoutPublishGPU:"), gpu ? YES : NO);
	uint64_t n0 = scan_counts(dev);
	fill(s, &c, 0, c.w, c.h, 4);
	sayu("surface ", IOSurfaceGetID(s));
	((void (*)(id, SEL, uint32_t))objc_msgSend)(dev, S("oceanSetScanoutSurfaceID:"), IOSurfaceGetID(s));
	id td = ((id (*)(id, SEL, uint64_t, uint64_t, uint64_t, BOOL))objc_msgSend)((id)objc_getClass("MTLTextureDescriptor"),
	    S("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"), c.fmt, c.w, c.h, NO);
	msg_v_u64(td, "setUsage:", 5 /* ShaderRead | RenderTarget, as CoreAnimation's swap surfaces */);
	id tex = ((id (*)(id, SEL, id, IOSurfaceRef, uint64_t))objc_msgSend)(dev, S("newTextureWithDescriptor:iosurface:plane:"),
	    td, s, 0);
	((void (*)(id, SEL, uint32_t))objc_msgSend)(dev, S("oceanSetScanoutSurfaceID:"), 0);
	uint64_t mode = tex ? surf_mode(tex) : 0;
	sayu(", mode ", mode);
	int pass = tex != NULL && mode == 's';
	/* BGRA8 clear (R 0.2, G 0.6, B 1, A 1): bytes B G R A = ff 99 33 ff (exact in unorm8) */
	struct mtl_clear_color cc = { 0.2, 0.6, 1.0, 1.0 };
	uint32_t want = 0xff3399ffu;
	if (pass) {
		uint64_t st = scan_pass(q, tex, 2, cc);
		uint64_t bad = scan_wrong(s, c.w, c.h, want);
		sayu(", clear: status ", st);
		sayu(", wrong pixels ", bad);
		pass = st == 4 && bad == 0;
		st = scan_pass(q, tex, 1, cc);
		bad = scan_wrong(s, c.w, c.h, want);
		sayu("; load + store: status ", st);
		sayu(", wrong pixels ", bad);
		pass &= st == 4 && bad == 0;
		uint64_t n1 = scan_counts(dev);
		uint64_t ng = (n1 >> 32) - (n0 >> 32), nc = (n1 & 0xffffffffu) - (n0 & 0xffffffffu);
		sayu("; published by GPU blit ", ng);
		sayu(", by CPU copy ", nc);
		pass &= gpu ? ng == 2 && nc == 0 : ng == 0 && nc == 2;
	}
	((void (*)(id, SEL, BOOL))objc_msgSend)(dev, S("oceanSetScanoutPublishGPU:"), YES);  /* the default again */
	say(pass ? ": PASS\n" : ": FAIL\n");
	if (tex) {
		msg_v(tex, "release");
	}
	CFRelease(s);
	return pass;
}

int
mtl_probe_surf(id dev, void (*sayfn)(const char *))
{
	say = sayfn;
	say("mtl-probe: SURF: IOSurface planes and formats CoreAnimation samples (420f planes, L008, LA08, L016, wide BGRA)\n");
	id sq = msg_id(dev, "newCommandQueue");
	int scan_ok = sq && scanout_case(dev, sq, 1);
	scan_ok &= sq && scanout_case(dev, sq, 0);
	if (sq) {
		msg_v(sq, "release");
	}
	id ps = mtl_probe_m11_sample_pipeline(dev);
	if (ps == NULL) {
		say("mtl-probe: SURF: no m11_sample pipeline (built without the M11 library, or not in the shader cache: "
		    "tools/oceanmetal/mkcache-m11.sh): FAIL\n");
		return 0;
	}
	id q = msg_id(dev, "newCommandQueue");
	id sd = msg_id(msg_id((id)objc_getClass("MTLSamplerDescriptor"), "alloc"), "init");
	id samp = sd ? msg_id_id(dev, "newSamplerStateWithDescriptor:", sd) : NULL;
	int ok = q && samp;
	for (uint32_t i = 0; q && samp && i < sizeof(cases) / sizeof(cases[0]); i++) {
		ok &= run_case(dev, q, ps, samp, &cases[i], i);
	}
	ok &= scan_ok;
	say(ok ? "mtl-probe: SURF PASS\n" : "mtl-probe: SURF FAIL\n");
	if (samp) {
		msg_v(samp, "release");
	}
	if (sd) {
		msg_v(sd, "release");
	}
	if (q) {
		msg_v(q, "release");
	}
	msg_v(ps, "release");
	return ok;
}
