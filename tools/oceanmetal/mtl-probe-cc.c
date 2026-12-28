/*
 * mtl-probe "Control Center frame" timing (mtl-probe-ca.c step 8, unless
 * --no-ca-timing; docs/metal-ca-gpu-cost.md section 6): the shape of a frame
 * of CoreAnimation's blur / material screens, built from QuartzCore's own
 * shaders (the shader cache's entries, as backboardd's boot 115 log names
 * them) at the screen's size, in one command buffer:
 *
 *  B     the 720x1520 BGRA IOSurface (CA's swap surface): Clear, a
 *        full-screen wallpaper and 24 128x128 icons (image layers,
 *        source-over): the home screen under the material;
 *  copy  copyFromTexture:toTexture: of the screen into a 720x1520 BGRA8
 *        texture (CA's copy_surface of the backdrop; a CPU step in blit.c);
 *  D     downsample_blur_vert_lph + downsample_4_frag_lph: the backdrop into
 *        180x380 (CA's x4 step, 4 bilinear taps);
 *  H, V  narrow_blur_23_frag_lph horizontally, then vertically, at 180x380
 *        (12 taps each), twice ("several blur passes");
 *  F     the screen again (Load): the blurred 180x380 texture upscaled over
 *        the whole screen, 16 module platters (the blurred backdrop again,
 *        source-over, 48% of the screen) and 80 24x24 glyphs.
 *
 * Variants, each 10 frames one at a time and 10 pipelined: "full" (B copy D H
 * V H V F), "no blur" (B F), "final pass only" (F, with Clear), "blur only"
 * (D H V H V), "backdrop copy only". Per variant: host GPU time (GPUEndTime -
 * GPUStartTime: includes the IOSurface cache maintenance and CPU steps), the
 * GPU's own execution time from the pass timestamps (-[MTLCommandBuffer
 * oceanGPUExecTime], OCEANMETAL_GPU_TIME switched on for these frames through
 * -[MTLDevice oceanSetGPUTime:]; render passes only, so the copy is not in
 * it), the pipelined ms per frame, and the DRAM bytes a sysmem (bypass)
 * renderer moves by the model of docs/metal-ca-gpu-cost.md (clears and writes
 * 4 B/px, blending another 4 B/px read, each texel the taps reach read once at
 * 4 B, the copy 8 B/px):
 *   mtl-probe: CC frame (full: B copy D H V H V F, 49.7 MB by the model):
 *   GPU G ms, GPU exec X ms (B GB/s), pipelined P ms/frame
 * then the blur's share (full - no blur) and the pixel checks: the blurred
 * texture's texel and the screen pixel below the platters equal the
 * wallpaper colour (a uniform region blurs to itself) within 3 per channel.
 * "mtl-probe: CA frame: Control Center frame: PASS" or FAIL.
 *
 * SPDX-License-Identifier: MIT
 */
#include "runtime.h"

int mtl_probe_cc(id dev, id q, void (*say)(const char *));
id mtl_probe_image_layer_pipeline(id dev, uint8_t noise_width, int blend);

static void
mcpy(void *d, const void *s, unsigned long n)
{
	for (unsigned long i = 0; i < n; i++) {
		((uint8_t *)d)[i] = ((const uint8_t *)s)[i];
	}
}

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

/* V with 1 or 3 decimals */
static void
say_f(const char *label, double v, int dec)
{
	uint64_t m = dec == 1 ? 10 : 1000;
	uint64_t x = v > 0 ? (uint64_t)(v * (double)m + 0.5) : 0;
	sayu(label, x / m);
	char b[5] = { '.', 0, 0, 0, 0 };
	if (dec == 1) {
		b[1] = (char)('0' + x % 10);
	} else {
		b[1] = (char)('0' + x % 1000 / 100), b[2] = (char)('0' + x % 100 / 10), b[3] = (char)('0' + x % 10);
	}
	say(b);
}

static SEL S(const char *n) { return sel_registerName(n); }
static id msg_id(id o, const char *s) { return ((id (*)(id, SEL))objc_msgSend)(o, S(s)); }
static uint64_t msg_u64(id o, const char *s) { return ((uint64_t (*)(id, SEL))objc_msgSend)(o, S(s)); }
static void msg_v(id o, const char *s) { ((void (*)(id, SEL))objc_msgSend)(o, S(s)); }
static void msg_v_id(id o, const char *s, id a) { ((void (*)(id, SEL, id))objc_msgSend)(o, S(s), a); }
static void msg_v_u64(id o, const char *s, uint64_t a) { ((void (*)(id, SEL, uint64_t))objc_msgSend)(o, S(s), a); }
static id msg_id_u64(id o, const char *s, uint64_t a) { return ((id (*)(id, SEL, uint64_t))objc_msgSend)(o, S(s), a); }
static id cls(const char *n) { return (id)objc_getClass(n); }
static BOOL responds(id o, const char *s) { return ((BOOL (*)(id, SEL, SEL))objc_msgSend)(o, S("respondsToSelector:"), S(s)); }
static id str(const char *s) { return ((id (*)(id, SEL, const char *))objc_msgSend)(cls("NSString"), S("stringWithUTF8String:"), s); }

#define W 720
#define H 1520
#define QW (W / 4)
#define QH (H / 4)
#define PF_BGRA8 80
#define USAGE_RT_READ 5
#define LOAD_DONTCARE 0
#define LOAD_LOAD 1
#define LOAD_CLEAR 2
#define STORE_STORE 1
#define CB_COMPLETED 4
#define VF_FLOAT4 31
#define VF_FLOAT2 29
#define VF_HALF4 27
#define BF_ONE 1
#define BF_ONE_MINUS_SRC_ALPHA 5
#define FRAMES 10
#define WALL 0xff604020u
/* quads: 0 the whole target, 1..24 icons (backdrop), 25..40 platters, 41..120 glyphs */
#define Q_ICON 1
#define N_ICON 24
#define Q_PLAT (Q_ICON + N_ICON)
#define N_PLAT 16
#define Q_GLYPH (Q_PLAT + N_PLAT)
#define N_GLYPH 80
#define NQ (Q_GLYPH + N_GLYPH)

struct vtx {
	float pos[4];
	float uv[2];
	uint16_t color[4];
};
struct cc4 {
	double r, g, b, a;
};
struct vp6 {
	double x, y, w, h, zn, zf;
};
struct region {
	uint64_t x, y, z, w, h, d;
};
struct sc4 {
	uint64_t x, y, w, h;
};

/* the scene: buffers, textures, pipelines, the uniforms CA's blur shaders read (decoded from their
 * code in the shader cache: offsets as float2 from byte 0, weights as halves from byte 64, the
 * narrow blur's premultiply flag at byte 80; edr_scale a half at buffer 6) */
struct cc {
	id vb, ib, wall, icon, samp, bd, q4a, q4b, tex;
	id img, down, blur;
	IOSurfaceRef surf;
	float mvp[16], texmat[16], texmat0[4], lod;
	uint8_t down_u[80], blur_h[88], blur_v[88];
	uint16_t edr;
	uint32_t qx0[NQ], qy0[NQ], qx1[NQ], qy1[NQ];
	double bytes;           /* the model's DRAM bytes of the frame being encoded */
};

static uint16_t
f2h(float f)
{
	/* positive normal values only (weights, 1.0) */
	uint32_t u;
	mcpy(&u, &f, 4);
	int e = (int)((u >> 23) & 0xff) - 127 + 15;
	uint32_t m = (u >> 13) & 0x3ff;
	if ((u >> 12) & 1) {
		m++;            /* round half up */
	}
	if (m == 0x400) {
		m = 0, e++;
	}
	return e <= 0 ? 0 : (uint16_t)((uint32_t)e << 10 | m);
}

static id
new_tex(id dev, uint32_t w, uint32_t h)
{
	id td = ((id (*)(id, SEL, uint64_t, uint64_t, uint64_t, BOOL))objc_msgSend)(cls("MTLTextureDescriptor"),
	    S("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"), PF_BGRA8, w, h, NO);
	msg_v_u64(td, "setUsage:", USAGE_RT_READ);
	return ((id (*)(id, SEL, id))objc_msgSend)(dev, S("newTextureWithDescriptor:"), td);
}

static id
fill_tex(id dev, uint32_t w, uint32_t h, uint32_t px)
{
	id t = new_tex(dev, w, h);
	uint32_t *b = t ? malloc((size_t)w * h * 4u) : NULL;
	if (b == NULL) {
		return t;
	}
	for (uint32_t i = 0; i < w * h; i++) {
		b[i] = px;
	}
	struct region rg = { 0, 0, 0, w, h, 1 };
	((void (*)(id, SEL, struct region, uint64_t, const void *, uint64_t))objc_msgSend)(t,
	    S("replaceRegion:mipmapLevel:withBytes:bytesPerRow:"), rg, 0, b, (uint64_t)w * 4u);
	free(b);
	return t;
}

static id
vdesc(void)
{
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
	return vd;
}

/* QuartzCore's VS + FS (functions without constants), BGRA8, no blending */
static id
plain_pipeline(id dev, id lib, const char *vs, const char *fs)
{
	id (*fn)(id, SEL, id) = (id (*)(id, SEL, id))objc_msgSend;
	id vf = fn(lib, S("newFunctionWithName:"), str(vs));
	id ff = fn(lib, S("newFunctionWithName:"), str(fs));
	id ps = NULL, err = NULL;
	if (vf && ff) {
		id pd = msg_id(msg_id(cls("MTLRenderPipelineDescriptor"), "alloc"), "init");
		msg_v_id(pd, "setVertexFunction:", vf);
		msg_v_id(pd, "setFragmentFunction:", ff);
		msg_v_u64(msg_id_u64(msg_id(pd, "colorAttachments"), "objectAtIndexedSubscript:", 0), "setPixelFormat:",
		    PF_BGRA8);
		msg_v_id(pd, "setVertexDescriptor:", vdesc());
		ps = ((id (*)(id, SEL, id, id *))objc_msgSend)(dev, S("newRenderPipelineStateWithDescriptor:error:"), pd, &err);
		msg_v(pd, "release");
	}
	say(ps ? "" : "mtl-probe: CC frame: a blur pipeline is nil: ");
	if (ps == NULL) {
		say(fs);
		say("\n");
	}
	if (vf) {
		msg_v(vf, "release");
	}
	if (ff) {
		msg_v(ff, "release");
	}
	return ps;
}

static void
set_bytes(id enc, const char *sel, const void *p, uint64_t n, uint64_t idx)
{
	((void (*)(id, SEL, const void *, uint64_t, uint64_t))objc_msgSend)(enc, S(sel), p, n, idx);
}

static void
set_obj(id enc, const char *sel, id o, uint64_t idx)
{
	((void (*)(id, SEL, id, uint64_t))objc_msgSend)(enc, S(sel), o, idx);
}

/* a pass into T (TW x TH) with LOAD (DontCare, Load, Clear); the model counts the clear */
static id
pass(struct cc *c, id cb, id t, uint32_t tw, uint32_t th, uint64_t load)
{
	int clear = load == LOAD_CLEAR;
	id rpd = msg_id(cls("MTLRenderPassDescriptor"), "renderPassDescriptor");
	id ca = msg_id_u64(msg_id(rpd, "colorAttachments"), "objectAtIndexedSubscript:", 0);
	msg_v_id(ca, "setTexture:", t);
	msg_v_u64(ca, "setLoadAction:", load);
	msg_v_u64(ca, "setStoreAction:", STORE_STORE);
	struct cc4 black = { 0, 0, 0, 1 };
	((void (*)(id, SEL, struct cc4))objc_msgSend)(ca, S("setClearColor:"), black);
	id enc = ((id (*)(id, SEL, id))objc_msgSend)(cb, S("renderCommandEncoderWithDescriptor:"), rpd);
	struct vp6 vp = { 0, 0, tw, th, 0, 1 };
	((void (*)(id, SEL, struct vp6))objc_msgSend)(enc, S("setViewport:"), vp);
	((void (*)(id, SEL, id, uint64_t, uint64_t))objc_msgSend)(enc, S("setVertexBuffer:offset:atIndex:"), c->vb, 0, 0);
	if (clear) {
		c->bytes += 4.0 * tw * th;
	}
	return enc;
}

/* quads FIRST..FIRST+N-1 (one draw each, as CA draws layers), sampling a TW x TH texture into a
 * target of TGW x TGH (the quads' coordinates are for 720x1520); the model reads each texel the
 * pixels' TAPS bilinear footprints reach (TAPS x 4 texels per pixel) once, at most the texture */
static void
quads_t(struct cc *c, id enc, uint32_t first, uint32_t n, int blend, uint32_t tw, uint32_t th, uint32_t tgw,
        uint32_t tgh, uint32_t taps)
{
	void (*draw)(id, SEL, uint64_t, uint64_t, uint64_t, id, uint64_t) =
	    (void (*)(id, SEL, uint64_t, uint64_t, uint64_t, id, uint64_t))objc_msgSend;
	for (uint32_t k = first; k < first + n; k++) {
		draw(enc, S("drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:"), 3, 6, 0, c->ib,
		    (uint64_t)k * 12u);
		double px = (double)(c->qx1[k] - c->qx0[k]) * (c->qy1[k] - c->qy0[k]) * tgw / W * tgh / H;
		double tx = (double)tw * th, reach = px * (taps > 1 ? 4.0 * taps : 1.0);
		c->bytes += px * (blend ? 8.0 : 4.0) + 4.0 * (tx < reach ? tx : reach);
	}
}

static void
quads(struct cc *c, id enc, uint32_t first, uint32_t n, int blend, uint32_t tw, uint32_t th, uint32_t tgw, uint32_t tgh)
{
	quads_t(c, enc, first, n, blend, tw, th, tgw, tgh, 1);
}

static void
image_state(struct cc *c, id enc, id tex)
{
	msg_v_id(enc, "setRenderPipelineState:", c->img);
	set_bytes(enc, "setVertexBytes:length:atIndex:", c->mvp, sizeof(c->mvp), 2);
	set_bytes(enc, "setVertexBytes:length:atIndex:", c->texmat, sizeof(c->texmat), 3);
	set_bytes(enc, "setFragmentBytes:length:atIndex:", &c->lod, sizeof(c->lod), 2);
	set_obj(enc, "setFragmentSamplerState:atIndex:", c->samp, 0);
	set_obj(enc, "setFragmentTexture:atIndex:", tex, 3);
}

/* CA's blur pass: SRC (SW x SH) into DST (DW x DH) with the pipeline PS and its uniforms U */
static void
blur_pass(struct cc *c, id cb, id ps, const void *u, uint64_t ulen, id src, uint32_t sw, uint32_t sh, id dst,
          uint32_t dw, uint32_t dh, uint32_t taps)
{
	id enc = pass(c, cb, dst, dw, dh, LOAD_DONTCARE);       /* the quad covers it */
	msg_v_id(enc, "setRenderPipelineState:", ps);
	set_bytes(enc, "setVertexBytes:length:atIndex:", c->mvp, sizeof(c->mvp), 2);
	set_bytes(enc, "setVertexBytes:length:atIndex:", c->texmat0, sizeof(c->texmat0), 3);
	set_bytes(enc, "setFragmentBytes:length:atIndex:", u, ulen, 1);
	set_bytes(enc, "setFragmentBytes:length:atIndex:", &c->edr, sizeof(c->edr), 6);
	set_obj(enc, "setFragmentSamplerState:atIndex:", c->samp, 0);
	set_obj(enc, "setFragmentTexture:atIndex:", src, 3);
	quads_t(c, enc, 0, 1, 0, sw, sh, dw, dh, taps);
	msg_v(enc, "endEncoding");
}

enum { V_FULL, V_NOBLUR, V_FINAL, V_BLUR, V_COPY, V_N };
static const char *const g_vname[V_N] = { "full", "no blur", "final pass only", "blur only", "backdrop copy only" };
static const char *const g_vsteps[V_N] = { "B copy D H V H V F", "B F", "F", "D H V H V", "copy" };

/* the backdrop copy: CA's copy_surface of what is under the material (the screen so far) into
 * an offscreen texture (blit.c: a CPU step between GPU ranges today) */
static void
copy_backdrop(struct cc *c, id cb)
{
	id bl = msg_id(cb, "blitCommandEncoder");
	((void (*)(id, SEL, id, id))objc_msgSend)(bl, S("copyFromTexture:toTexture:"), c->tex, c->bd);
	msg_v(bl, "endEncoding");
	c->bytes += 8.0 * W * H;
}

static id
frame(struct cc *c, id q, int v)
{
	id cb = msg_id(q, "commandBuffer");
	c->bytes = 0;
	if (v == V_FULL || v == V_NOBLUR) {
		/* B: the home screen under Control Center, into the screen surface */
		id enc = pass(c, cb, c->tex, W, H, LOAD_CLEAR);
		image_state(c, enc, c->wall);
		quads(c, enc, 0, 1, 1, 256, 512, W, H);
		set_obj(enc, "setFragmentTexture:atIndex:", c->icon, 3);
		quads(c, enc, Q_ICON, N_ICON, 1, 128, 128, W, H);
		msg_v(enc, "endEncoding");
	}
	if (v == V_FULL || v == V_COPY) {
		copy_backdrop(c, cb);
	}
	if (v == V_FULL || v == V_BLUR) {
		blur_pass(c, cb, c->down, c->down_u, sizeof(c->down_u), c->bd, W, H, c->q4a, QW, QH, 4);
		for (int it = 0; it < 2; it++) {
			blur_pass(c, cb, c->blur, c->blur_h, sizeof(c->blur_h), c->q4a, QW, QH, c->q4b, QW, QH, 12);
			blur_pass(c, cb, c->blur, c->blur_v, sizeof(c->blur_v), c->q4b, QW, QH, c->q4a, QW, QH, 12);
		}
	}
	if (v == V_FULL || v == V_NOBLUR || v == V_FINAL) {
		/* F: the material over the whole screen, platters, glyphs; on top of B (Load), or alone (Clear) */
		id enc = pass(c, cb, c->tex, W, H, v == V_FINAL ? LOAD_CLEAR : LOAD_LOAD);
		image_state(c, enc, c->q4a);
		quads(c, enc, 0, 1, 1, QW, QH, W, H);
		quads(c, enc, Q_PLAT, N_PLAT, 1, QW, QH, W, H);
		set_obj(enc, "setFragmentTexture:atIndex:", c->icon, 3);
		quads(c, enc, Q_GLYPH, N_GLYPH, 1, 128, 128, W, H);
		msg_v(enc, "endEncoding");
	}
	return cb;
}

static double
ms(uint64_t t)
{
	static struct mach_timebase_info tb;
	if (tb.denom == 0) {
		(void)mach_timebase_info(&tb);
		if (tb.denom == 0) {
			tb.numer = tb.denom = 1;
		}
	}
	return (double)t * tb.numer / tb.denom / 1e6;
}

/* variant V: *GPU host ms, *EXEC ms (0 unknown), *PIPED ms/frame; 0 if a frame failed */
static int
run(struct cc *c, id dev, id q, int v, double *gpu, double *exec, double *piped, double *mb)
{
	double (*md)(id, SEL) = (double (*)(id, SEL))objc_msgSend;
	int ok = 1, have_exec = 1;
	*gpu = *exec = 0;
	void *pool = objc_autoreleasePoolPush();
	id w = frame(c, q, v);  /* warm-up */
	msg_v(w, "commit");
	msg_v(w, "waitUntilCompleted");
	objc_autoreleasePoolPop(pool);
	for (int f = 0; f < FRAMES; f++) {
		pool = objc_autoreleasePoolPush();
		id cb = frame(c, q, v);
		msg_v(cb, "commit");
		msg_v(cb, "waitUntilCompleted");
		ok &= msg_u64(cb, "status") == CB_COMPLETED;
		*gpu += (md(cb, S("GPUEndTime")) - md(cb, S("GPUStartTime"))) * 1000.0;
		double x = responds(cb, "oceanGPUExecTime") ? md(cb, S("oceanGPUExecTime")) * 1000.0 : 0;
		have_exec &= x > 0;
		*exec += x;
		objc_autoreleasePoolPop(pool);
	}
	*mb = c->bytes / 1e6;
	*gpu /= FRAMES;
	*exec = have_exec ? *exec / FRAMES : 0;
	pool = objc_autoreleasePoolPush();
	uint64_t t0 = mach_absolute_time();
	id last = NULL;
	for (int f = 0; f < FRAMES; f++) {
		last = frame(c, q, v);
		msg_v(last, "commit");
	}
	msg_v(last, "waitUntilCompleted");
	*piped = ms(mach_absolute_time() - t0) / FRAMES;
	ok &= msg_u64(last, "status") == CB_COMPLETED;
	objc_autoreleasePoolPop(pool);
	(void)dev;
	return ok;
}

static int
near(uint32_t a, uint32_t b)
{
	for (int s = 0; s < 32; s += 8) {
		int d = (int)((a >> s) & 0xff) - (int)((b >> s) & 0xff);
		if (d > 3 || d < -3) {
			return 0;
		}
	}
	return 1;
}

static void
rect(struct cc *c, uint32_t k, uint32_t x0, uint32_t y0, uint32_t w, uint32_t h)
{
	c->qx0[k] = x0, c->qy0[k] = y0, c->qx1[k] = x0 + w, c->qy1[k] = y0 + h;
}

static int
setup(struct cc *c, id dev)
{
	static struct vtx v[NQ * 4];
	static uint16_t ix[NQ * 6];
	rect(c, 0, 0, 0, W, H);
	for (uint32_t i = 0; i < N_ICON; i++) {     /* the home screen's icon grid, top half */
		rect(c, Q_ICON + i, 40 + (i % 4) * 170, 80 + (i / 4) * 150, 128, 128);
	}
	for (uint32_t i = 0; i < N_PLAT; i++) {     /* 12 small and 4 wide module platters */
		if (i < 12) {
			rect(c, Q_PLAT + i, 32 + (i % 4) * 168, 200 + (i / 4) * 176, 160, 160);
		} else {
			rect(c, Q_PLAT + i, 32 + (i % 2) * 336, 728 + ((i - 12) / 2) * 176, 320, 160);
		}
	}
	for (uint32_t i = 0; i < N_GLYPH; i++) {    /* labels below the platters */
		rect(c, Q_GLYPH + i, 40 + (i % 20) * 32, 1100 + (i / 20) * 40, 24, 24);
	}
	for (uint32_t k = 0; k < NQ; k++) {
		for (uint32_t j = 0; j < 4; j++) {
			struct vtx *p = &v[k * 4 + j];
			float x = (float)((j & 1) ? c->qx1[k] : c->qx0[k]), y = (float)((j & 2) ? c->qy1[k] : c->qy0[k]);
			p->pos[0] = x / W * 2 - 1;
			p->pos[1] = 1 - y / H * 2;
			p->pos[2] = 0;
			p->pos[3] = 1;
			/* the platters sample the blurred backdrop where they are (a material), the rest 0..1 */
			int at = k >= Q_PLAT && k < Q_GLYPH;
			p->uv[0] = at ? x / W : (float)(j & 1);
			p->uv[1] = at ? y / H : (float)((j >> 1) & 1);
			p->color[0] = p->color[1] = p->color[2] = p->color[3] = 0x3c00;
		}
		static const uint16_t q6[6] = { 0, 1, 2, 2, 1, 3 };
		for (uint32_t j = 0; j < 6; j++) {
			ix[k * 6 + j] = (uint16_t)(k * 4 + q6[j]);
		}
	}
	id (*newbuf)(id, SEL, const void *, uint64_t, uint64_t) = (id (*)(id, SEL, const void *, uint64_t, uint64_t))objc_msgSend;
	c->vb = newbuf(dev, S("newBufferWithBytes:length:options:"), v, sizeof(v), 0);
	c->ib = newbuf(dev, S("newBufferWithBytes:length:options:"), ix, sizeof(ix), 0);
	c->wall = fill_tex(dev, 256, 512, WALL);
	c->icon = fill_tex(dev, 128, 128, 0xff20e080u);
	c->bd = new_tex(dev, W, H);
	c->q4a = new_tex(dev, QW, QH);
	c->q4b = new_tex(dev, QW, QH);
	id sd = msg_id(msg_id(cls("MTLSamplerDescriptor"), "alloc"), "init");
	msg_v_u64(sd, "setMinFilter:", 1);         /* linear, clamp to edge: CA's blur sampler */
	msg_v_u64(sd, "setMagFilter:", 1);
	c->samp = ((id (*)(id, SEL, id))objc_msgSend)(dev, S("newSamplerStateWithDescriptor:"), sd);
	msg_v(sd, "release");
	for (int i = 0; i < 16; i++) {
		c->mvp[i] = c->texmat[i] = (i % 5 == 0) ? 1.0f : 0.0f;
	}
	c->texmat0[0] = c->texmat0[1] = 1.0f;      /* uv * (1, 1) + (0, 0) */
	c->edr = 0x3c00;                           /* half 1.0 */
	/* downsample_4: 4 taps at (+-1, +-1) source texels, weight 1/4 each */
	float off4[8] = { -1.0f / W, -1.0f / H, 1.0f / W, -1.0f / H, -1.0f / W, 1.0f / H, 1.0f / W, 1.0f / H };
	mcpy(c->down_u, off4, sizeof(off4));
	for (int i = 0; i < 4; i++) {
		uint16_t h = f2h(0.25f);
		mcpy(c->down_u + 64 + 2 * i, &h, 2);
	}
	/* narrow_blur_23: 6 symmetric tap pairs 1.5 texels apart (bilinear pairs), weight 1/12 each */
	for (int i = 0; i < 6; i++) {
		float oh[2] = { (1.5f * (float)(i + 1)) / QW, 0 }, ov[2] = { 0, (1.5f * (float)(i + 1)) / QH };
		mcpy(c->blur_h + 8 * i, oh, 8);
		mcpy(c->blur_v + 8 * i, ov, 8);
		uint16_t h = f2h(1.0f / 12.0f);
		mcpy(c->blur_h + 64 + 2 * i, &h, 2);
		mcpy(c->blur_v + 64 + 2 * i, &h, 2);
	}
	/* the target: a 720x1520 BGRA IOSurface (CA's swap surface) */
	id props = msg_id(cls("NSMutableDictionary"), "dictionary");
	static const char *const keys[] = { "IOSurfaceWidth", "IOSurfaceHeight", "IOSurfaceBytesPerElement",
		"IOSurfaceBytesPerRow", "IOSurfacePixelFormat" };
	const uint32_t vals[] = { W, H, 4, W * 4, 0x42475241u };
	for (int i = 0; i < 5; i++) {
		id n = ((id (*)(id, SEL, uint32_t))objc_msgSend)(cls("NSNumber"), S("numberWithUnsignedInt:"), vals[i]);
		((void (*)(id, SEL, id, id))objc_msgSend)(props, S("setObject:forKey:"), n, str(keys[i]));
	}
	c->surf = IOSurfaceCreate((CFTypeRef)props);
	id td = ((id (*)(id, SEL, uint64_t, uint64_t, uint64_t, BOOL))objc_msgSend)(cls("MTLTextureDescriptor"),
	    S("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"), PF_BGRA8, W, H, NO);
	msg_v_u64(td, "setUsage:", USAGE_RT_READ);
	c->tex = c->surf ? ((id (*)(id, SEL, id, IOSurfaceRef, uint64_t))objc_msgSend)(dev,
	    S("newTextureWithDescriptor:iosurface:plane:"), td, c->surf, 0) : NULL;
	/* pipelines */
	c->img = mtl_probe_image_layer_pipeline(dev, 0, 1);
	id url = ((id (*)(id, SEL, id))objc_msgSend)(cls("NSURL"), S("fileURLWithPath:"),
	    str("/System/Library/Frameworks/QuartzCore.framework/default.metallib"));
	id err = NULL;
	id lib = ((id (*)(id, SEL, id, id *))objc_msgSend)(dev, S("newLibraryWithURL:error:"), url, &err);
	if (lib) {
		c->down = plain_pipeline(dev, lib, "downsample_blur_vert_lph", "downsample_4_frag_lph");
		c->blur = plain_pipeline(dev, lib, "downsample_blur_vert_lph", "narrow_blur_23_frag_lph");
		msg_v(lib, "release");
	}
	return c->vb && c->ib && c->wall && c->icon && c->bd && c->q4a && c->q4b && c->samp && c->tex && c->img &&
	       c->down && c->blur;
}

/* ------------------------------------------------------------ GMEM against sysmem (docs/metal-gmem.md) */

static void
set_gmem(id dev, int mode)
{
	((void (*)(id, SEL, int))objc_msgSend)(dev, S("oceanSetGMEM:"), mode);
}

static void
set_gmem_fetch_test(id dev, uint32_t every)
{
	if (responds(dev, "oceanSetGMEMFetchTest:")) {
		((void (*)(id, SEL, uint32_t))objc_msgSend)(dev, S("oceanSetGMEMFetchTest:"), every);
	}
}

/* GMEM passes run so far (objects.c g_gm_ctr: GMEM, recorded but in memory, bins, fetch resolves, ...) */
static void
gmem_ctr(id dev, uint64_t out[8])
{
	for (int i = 0; i < 8; i++) {
		out[i] = 0;
	}
	if (responds(dev, "oceanGMEMCounters:count:")) {
		((uint32_t (*)(id, SEL, uint64_t *, uint32_t))objc_msgSend)(dev, S("oceanGMEMCounters:count:"), out, 8);
	}
}

/* a texture with a pattern no two neighbouring pixels share (premultiplied, alpha A) */
static id
pattern_tex(id dev, uint32_t w, uint32_t h, uint32_t a)
{
	id t = new_tex(dev, w, h);
	uint32_t *b = t ? malloc((size_t)w * h * 4u) : NULL;
	if (b == NULL) {
		return t;
	}
	for (uint32_t y = 0; y < h; y++) {
		for (uint32_t x = 0; x < w; x++) {
			uint32_t r = (x * 7u + y * 3u) % (a + 1), g = (x * 13u) % (a + 1), bl = (y * 5u + x) % (a + 1);
			b[y * w + x] = a << 24 | r << 16 | g << 8 | bl;
		}
	}
	struct region rg = { 0, 0, 0, w, h, 1 };
	((void (*)(id, SEL, struct region, uint64_t, const void *, uint64_t))objc_msgSend)(t,
	    S("replaceRegion:mipmapLevel:withBytes:bytesPerRow:"), rg, 0, b, (uint64_t)w * 4u);
	free(b);
	return t;
}

/* what the frame left: the screen surface (W x H) and the blurred texture (QW x QH) */
static void
grab(struct cc *c, uint32_t *screen, uint32_t *blur)
{
	(void)IOSurfaceLock(c->surf, 1, NULL);
	const uint8_t *base = IOSurfaceGetBaseAddress(c->surf);
	size_t bpr = IOSurfaceGetBytesPerRow(c->surf);
	for (uint32_t y = 0; y < H; y++) {
		mcpy(screen + (size_t)y * W, base + y * bpr, W * 4u);
	}
	(void)IOSurfaceUnlock(c->surf, 1, NULL);
	struct region rg = { 0, 0, 0, QW, QH, 1 };
	((void (*)(id, SEL, void *, uint64_t, struct region, uint64_t))objc_msgSend)(c->q4a,
	    S("getBytes:bytesPerRow:fromRegion:mipmapLevel:"), blur, QW * 4u, rg, 0);
}

static int
one_frame(struct cc *c, id q, int v)
{
	void *pool = objc_autoreleasePoolPush();
	id cb = frame(c, q, v);
	msg_v(cb, "commit");
	msg_v(cb, "waitUntilCompleted");
	int ok = msg_u64(cb, "status") == CB_COMPLETED;
	objc_autoreleasePoolPop(pool);
	return ok;
}

/* pixels that differ between A and B (N of them), the first one reported */
static uint32_t
diff(const char *what, const uint32_t *a, const uint32_t *b, uint32_t w, uint32_t h)
{
	uint32_t n = 0, first = ~0u;
	for (uint32_t i = 0; i < w * h; i++) {
		if (a[i] != b[i]) {
			first = n++ ? first : i;
		}
	}
	if (n) {
		say("mtl-probe: GMEM: ");
		say(what);
		sayu(": ", n);
		sayu(" pixels differ, the first at ", first % w);
		sayu(",", first / w);
		sayx(": sysmem ", a[first]);
		sayx(", GMEM ", b[first]);
		say("\n");
	}
	return n;
}

/* the odd-sized target (722 x 1522, as CA's backdrop with a border) with a Load pass whose draws
 * are scissored to a small rectangle (a dirty region: one GMEM bin); its pixels into OUT */
static int
odd_frame(struct cc *c, id dev, id q, id t, uint32_t *out)
{
	enum { OW = 722, OH = 1522 };
	void *pool = objc_autoreleasePoolPush();
	id cb = msg_id(q, "commandBuffer");
	id enc = pass(c, cb, t, OW, OH, LOAD_CLEAR);
	image_state(c, enc, c->wall);
	quads(c, enc, 0, 1, 1, 256, 512, OW, OH);
	set_obj(enc, "setFragmentTexture:atIndex:", c->icon, 3);
	quads(c, enc, Q_ICON, N_ICON, 1, 128, 128, OW, OH);
	msg_v(enc, "endEncoding");
	enc = pass(c, cb, t, OW, OH, LOAD_LOAD);
	image_state(c, enc, c->icon);
	struct sc4 sc = { 100, 200, 300, 60 };          /* MTLScissorRect x, y, width, height */
	((void (*)(id, SEL, struct sc4))objc_msgSend)(enc, S("setScissorRect:"), sc);
	quads(c, enc, Q_ICON, N_ICON, 1, 128, 128, OW, OH);
	msg_v(enc, "endEncoding");
	msg_v(cb, "commit");
	msg_v(cb, "waitUntilCompleted");
	int ok = msg_u64(cb, "status") == CB_COMPLETED;
	struct region rg = { 0, 0, 0, OW, OH, 1 };
	((void (*)(id, SEL, void *, uint64_t, struct region, uint64_t))objc_msgSend)(t,
	    S("getBytes:bytesPerRow:fromRegion:mipmapLevel:"), out, OW * 4u, rg, 0);
	objc_autoreleasePoolPop(pool);
	(void)dev;
	return ok;
}

/*
 * The same frames with every pass in memory (OCEANMETAL_GMEM 0) and every pass in GMEM (2),
 * pixel for pixel: the CC frame (Clear / Load / DontCare passes, 720x1520 and 180x380 targets,
 * the screen an IOSurface), the final pass alone (Clear), the full frame with a resolve before
 * every 4th draw (the framebuffer-fetch path's mid-bin resolve, -oceanSetGMEMFetchTest:), the
 * odd-sized target with a scissored Load pass; patterned textures, so a bin at the wrong place
 * shows. Then the timing of "full", "no blur" and "final pass only" with GMEM 1 (the driver's
 * own choice, as backboardd with OCEANMETAL_GMEM=1) against the sysmem numbers above.
 *   mtl-probe: GMEM: CC frame full: 1094400 + 68400 pixels identical, 7 of 7 passes in GMEM (288 bins): ok
 *   mtl-probe: GMEM: CC frame (full ...): GPU exec X ms in GMEM, Y ms in memory (-Z %)
 *   mtl-probe: CA frame: GMEM against sysmem: PASS
 */
static int
gmem_cases(struct cc *c, id dev, id q, const double *exec_sys)
{
	if (!responds(dev, "oceanSetGMEM:")) {
		say("mtl-probe: GMEM: no -oceanSetGMEM: (an older driver): skipped\n");
		return 1;
	}
	id wall0 = c->wall, icon0 = c->icon;
	id pwall = pattern_tex(dev, 256, 512, 0xff), picon = pattern_tex(dev, 128, 128, 0x80);
	c->wall = pwall;
	c->icon = picon;
	enum { OW = 722, OH = 1522 };
	id odd = new_tex(dev, OW, OH);
	uint32_t *sa = malloc((size_t)W * H * 4u), *sb = malloc((size_t)W * H * 4u);
	uint32_t *ba = malloc((size_t)QW * QH * 4u), *bb = malloc((size_t)QW * QH * 4u);
	uint32_t *oa = malloc((size_t)OW * OH * 4u), *ob = malloc((size_t)OW * OH * 4u);
	int ok = pwall && picon && odd && sa && sb && ba && bb && oa && ob;
	static const struct { const char *name; int v; uint32_t fetch; } cs[] = {
		{ "CC frame full (B copy D H V H V F)", V_FULL, 0 },
		{ "CC frame final pass only (Clear)", V_FINAL, 0 },
		{ "CC frame full, a bin resolve before every 4th draw (the fetch path)", V_FULL, 4 },
	};
	for (unsigned k = 0; ok && k < sizeof(cs) / sizeof(cs[0]); k++) {
		uint64_t c0[8], c1[8];
		set_gmem(dev, 0);
		set_gmem_fetch_test(dev, 0);
		int r = one_frame(c, q, cs[k].v);
		grab(c, sa, ba);
		set_gmem(dev, 2);
		set_gmem_fetch_test(dev, cs[k].fetch);
		gmem_ctr(dev, c0);
		r &= one_frame(c, q, cs[k].v);
		gmem_ctr(dev, c1);
		grab(c, sb, bb);
		set_gmem_fetch_test(dev, 0);
		uint32_t n = diff(cs[k].name, sa, sb, W, H) + diff("(the blurred texture)", ba, bb, QW, QH);
		uint64_t gp = c1[0] - c0[0], bins = c1[2] - c0[2], fr = c1[3] - c0[3];
		int good = r && n == 0 && gp > 0 && (!cs[k].fetch || fr > 0);
		say("mtl-probe: GMEM: ");
		say(cs[k].name);
		sayu(": ", (uint64_t)W * H - (n < W * H ? n : 0));
		sayu(" + ", (uint64_t)QW * QH);
		say(" pixels compared, ");
		sayu("", n);
		sayu(" differ; ", gp);
		sayu(" passes in GMEM (", bins);
		sayu(" bins, ", fr);
		say(" fetch resolves)");
		say(!r ? ": a command buffer FAILED\n" : good ? ": ok\n" : ": WRONG\n");
		ok &= good;
	}
	if (ok) {
		uint64_t c0[8], c1[8];
		set_gmem(dev, 0);
		int r = odd_frame(c, dev, q, odd, oa);
		set_gmem(dev, 2);
		gmem_ctr(dev, c0);
		r &= odd_frame(c, dev, q, odd, ob);
		gmem_ctr(dev, c1);
		uint32_t n = diff("722x1522, a scissored Load pass", oa, ob, OW, OH);
		int good = r && n == 0 && c1[0] - c0[0] == 2;
		sayu("mtl-probe: GMEM: 722x1522 target, Clear pass + a Load pass scissored to 300x60: ", (uint64_t)n);
		sayu(" of ", (uint64_t)OW * OH);
		sayu(" pixels differ; passes in GMEM ", c1[0] - c0[0]);
		sayu(", bins ", c1[2] - c0[2]);
		say(!r ? ": a command buffer FAILED\n" : good ? " (the Load pass: 1 bin, a restore): ok\n" : ": WRONG\n");
		ok &= good;
	}
	/* timing: the same frames back to back in memory (0), every pass in GMEM (2) and the driver's
	 * own choice (1, backboardd's OCEANMETAL_GMEM=1). Boot 142 read GPU exec 0 here: mtl_probe_cc
	 * had turned the GPU-time switch off after its own timing */
	c->wall = wall0;
	c->icon = icon0;
	BOOL gt = responds(dev, "oceanSetGPUTime:");
	if (gt) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(dev, S("oceanSetGPUTime:"), YES);
	}
	static const int tv[3] = { V_FULL, V_NOBLUR, V_FINAL };
	static const int modes[3] = { 0, 2, 1 };
	static const char *const mname[3] = { "in memory", "all GMEM", "driver's choice" };
	for (int i = 0; ok && i < 3; i++) {
		double ex[3] = { 0, 0, 0 }, gp[3] = { 0, 0, 0 }, pp[3] = { 0, 0, 0 };
		uint64_t c0[8], c1[8];
		int r = 1;
		for (int m = 0; m < 3; m++) {
			double mb = 0;
			set_gmem(dev, modes[m]);
			if (m == 2) {
				gmem_ctr(dev, c0);
			}
			r &= run(c, dev, q, tv[i], &gp[m], &ex[m], &pp[m], &mb);
			if (m == 2) {
				gmem_ctr(dev, c1);
			}
		}
		set_gmem(dev, 0);
		say("mtl-probe: GMEM: CC frame (");
		say(g_vname[tv[i]]);
		say("): GPU exec");
		for (int m = 0; m < 3; m++) {
			say_f(m ? ", " : " ", ex[m], 3);
			say(" ms ");
			say(mname[m]);
		}
		if (ex[0] > 0 && ex[1] > 0) {
			say_f(" (all GMEM ", 100.0 * (ex[1] - ex[0]) / ex[0], 1);
			say(" %)");
		}
		sayu("; driver's choice: GMEM passes ", c1[0] - c0[0]);
		sayu(", in memory ", c1[1] - c0[1]);
		say_f("; GPU ", gp[0], 3);
		say_f(" / ", gp[1], 3);
		say_f(" / ", gp[2], 3);
		say_f(" ms, pipelined ", pp[0], 3);
		say_f(" / ", pp[1], 3);
		say_f(" / ", pp[2], 3);
		say(r ? " ms/frame\n" : " ms/frame: a command buffer FAILED\n");
		ok &= r;
	}
	if (gt) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(dev, S("oceanSetGPUTime:"), NO);
	}
	(void)exec_sys;
	set_gmem(dev, 0);
	id objs[] = { pwall, picon, odd };
	for (unsigned i = 0; i < 3; i++) {
		if (objs[i]) {
			msg_v(objs[i], "release");
		}
	}
	free(sa);
	free(sb);
	free(ba);
	free(bb);
	free(oa);
	free(ob);
	say("mtl-probe: CA frame: GMEM against sysmem: ");
	say(ok ? "PASS\n" : "FAIL\n");
	return ok;
}

int
mtl_probe_cc(id dev, id q, void (*say_fn)(const char *))
{
	g_say = say_fn;
	static struct cc c;
	for (unsigned long i = 0; i < sizeof(c); i++) {
		((volatile uint8_t *)&c)[i] = 0;
	}
	int ok = setup(&c, dev);
	BOOL gt = responds(dev, "oceanSetGPUTime:");
	double gpu[V_N] = { 0 }, exec[V_N] = { 0 }, piped[V_N] = { 0 }, mb[V_N] = { 0 };
	if (ok) {
		if (gt) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(dev, S("oceanSetGPUTime:"), YES);
		}
		for (int v = 0; v < V_N; v++) {
			int r = run(&c, dev, q, v, &gpu[v], &exec[v], &piped[v], &mb[v]);
			ok &= r;
			say("mtl-probe: CC frame (");
			say(g_vname[v]);
			say(": ");
			say(g_vsteps[v]);
			say_f(", ", mb[v], 1);
			say(" MB by the model): GPU");
			say_f(" ", gpu[v], 3);
			say(" ms, GPU exec");
			if (exec[v] > 0) {
				say_f(" ", exec[v], 3);
				say_f(" ms (", mb[v] / exec[v], 1);
				say(" GB/s)");
			} else {
				say(" n/a");
			}
			say_f(", pipelined ", piped[v], 3);
			say(r ? " ms/frame\n" : " ms/frame: a command buffer FAILED\n");
		}
		if (gt) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(dev, S("oceanSetGPUTime:"), NO);
		}
		say_f("mtl-probe: CC frame: the blur's share (full - no blur): GPU ", gpu[V_FULL] - gpu[V_NOBLUR], 3);
		if (exec[V_FULL] > 0 && exec[V_NOBLUR] > 0) {
			say_f(" ms, GPU exec ", exec[V_FULL] - exec[V_NOBLUR], 3);
		}
		say_f(" ms, pipelined ", piped[V_FULL] - piped[V_NOBLUR], 3);
		say(" ms\n");
		/* pixels of the last full frame: run the full variant once more */
		void *pool = objc_autoreleasePoolPush();
		id cb = frame(&c, q, V_FULL);
		msg_v(cb, "commit");
		msg_v(cb, "waitUntilCompleted");
		objc_autoreleasePoolPop(pool);
		uint32_t blurred = 0, screen = 0;
		struct region rg = { QW / 2, QH - 20, 0, 1, 1, 1 };         /* below the icons: wallpaper only */
		((void (*)(id, SEL, void *, uint64_t, struct region, uint64_t))objc_msgSend)(c.q4a,
		    S("getBytes:bytesPerRow:fromRegion:mipmapLevel:"), &blurred, 4, rg, 0);
		(void)IOSurfaceLock(c.surf, 1, NULL);
		const uint8_t *base = IOSurfaceGetBaseAddress(c.surf);
		screen = ((const uint32_t *)(const void *)(base + (size_t)(H - 40) * W * 4))[W / 2];
		(void)IOSurfaceUnlock(c.surf, 1, NULL);
		int pic = near(blurred, WALL) && near(screen, WALL);
		sayx("mtl-probe: CC frame: blurred texel ", blurred);
		sayx(", screen pixel ", screen);
		sayx(" (want ", WALL);
		say(pic ? " within 3): ok\n" : " within 3): WRONG\n");
		ok &= pic;
		ok &= gmem_cases(&c, dev, q, exec);
	} else {
		say("mtl-probe: CC frame: setup failed (textures, IOSurface or pipelines)\n");
	}
	id objs[] = { c.vb, c.ib, c.wall, c.icon, c.samp, c.bd, c.q4a, c.q4b, c.tex, c.img, c.down, c.blur };
	for (unsigned i = 0; i < sizeof(objs) / sizeof(objs[0]); i++) {
		if (objs[i]) {
			msg_v(objs[i], "release");
		}
	}
	if (c.surf) {
		CFRelease(c.surf);
	}
	say("mtl-probe: CA frame: Control Center frame: ");
	say(ok ? "PASS\n" : "FAIL\n");
	return ok;
}
