/*
 * mtl-probe TILED (docs/60fps-plan.md section 9, tiled.c / om_tl.h): large static textures
 * sampled from a TILE5_3 copy, correctness and GPU time, through CoreAnimation's own
 * specialised image-layer pipeline (QuartzCore's default.metallib, TimgA2Xhf_Isrc/A1, the
 * one mtl-probe-ca.c's timing uses) with a linear / clamp sampler, as the wallpaper's layers:
 *
 *   - a 1271x1823 BGRA8 texture (the poster's largest image): R a ramp in x, G a ramp in y,
 *     B a hash of (x, y) (a block in the wrong place changes B), uploaded by replaceRegion:;
 *     an R8 texture of the same size (the poster's L008 masks) with a hash;
 *   - frames of 4 full-screen draws of it into a 720x1520 BGRA8 target: "fill" (aspect fill,
 *     the middle 0.16..0.84 of its width: x 1.18 / y 1.2 minification, the wallpaper's) and
 *     "fit" (the whole image: x 1.77), opaque and source-over, a 256x256 texture for scale;
 *   - each with -oceanSetTiled:NO (linear, as every boot so far) and YES (after 4 warm-up
 *     frames: the copy is made on the 4th): GPU time per frame (GPUEndTime - GPUStartTime,
 *     8 frames), the pictures read back and compared: tiled against linear (every pixel,
 *     must be equal: the same texels through the same filter) and both against a CPU
 *     bilinear reference of the R and G ramps (within 4);
 *   - then replaceRegion: of a 200x200 block of the BGRA8 texture while its copy is current:
 *     the next frame must show the new block (a stale copy would not), and the copy is made
 *     again later (-oceanTiledCounters:count:).
 * Prints "mtl-probe: TILED ...: PASS" per case and "mtl-probe: TILED PASS" or "TILED FAIL"; the
 * timing line: "mtl-probe: TILED timing: ...". Skipped (PASS) on a driver without
 * -oceanSetTiled:, or without QuartzCore's pipeline.
 *
 * SPDX-License-Identifier: MIT
 */
#include "runtime.h"

int mtl_probe_tiled(id dev, void (*say)(const char *));
id mtl_probe_image_layer_pipeline(id dev, uint8_t noise_width, int blend);

static void (*say)(const char *);

static SEL S(const char *n) { return sel_registerName(n); }
static id cls(const char *n) { return (id)objc_getClass(n); }
static id msg_id(id o, const char *s) { return ((id (*)(id, SEL))objc_msgSend)(o, S(s)); }
static uint64_t msg_u64(id o, const char *s) { return ((uint64_t (*)(id, SEL))objc_msgSend)(o, S(s)); }
static id msg_id_id(id o, const char *s, id a) { return ((id (*)(id, SEL, id))objc_msgSend)(o, S(s), a); }
static id msg_id_u64(id o, const char *s, uint64_t a) { return ((id (*)(id, SEL, uint64_t))objc_msgSend)(o, S(s), a); }
static void msg_v(id o, const char *s) { ((void (*)(id, SEL))objc_msgSend)(o, S(s)); }
static void msg_v_id(id o, const char *s, id a) { ((void (*)(id, SEL, id))objc_msgSend)(o, S(s), a); }
static void msg_v_u64(id o, const char *s, uint64_t a) { ((void (*)(id, SEL, uint64_t))objc_msgSend)(o, S(s), a); }
static BOOL responds(id o, const char *s) { return ((BOOL (*)(id, SEL, SEL))objc_msgSend)(o, S("respondsToSelector:"), S(s)); }

#define CB_COMPLETED 4
#define PF_R8 10
#define PF_BGRA8 80
#define USAGE_READ 1
#define USAGE_RT_READ 5
#define LOAD_CLEAR 2
#define STORE_STORE 1
#define PRIM_TRIANGLE 3
#define IDX_UINT16 0
#define FILTER_LINEAR 1

#define TW 1271u
#define TH 1823u
#define RW 720u
#define RH 1520u
#define DRAWS 4u
#define FRAMES 8

struct cc4 {
	double r, g, b, a;
};
struct vp6 {
	double x, y, w, h, zn, zf;
};
struct mtl_region {
	uint64_t x, y, z, w, h, d;
};
struct vtx {                    /* mtl-probe-ca.c's ct_vtx: VfxU100Xh */
	float pos[4];
	float uv[2];
	uint16_t color[4];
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

/* V with 3 decimals */
static void
say3(const char *label, double v)
{
	uint64_t us = v > 0 ? (uint64_t)(v * 1000.0 + 0.5) : 0;
	char b[5] = { '.', (char)('0' + us % 1000 / 100), (char)('0' + us % 100 / 10), (char)('0' + us % 10), 0 };
	sayn(label, us / 1000);
	say(b);
}

static uint32_t
hash(uint32_t x, uint32_t y)
{
	uint32_t v = x * 0x9e3779b1u ^ y * 0x85ebca77u;
	v ^= v >> 15;
	v *= 0x2c1b3c6du;
	v ^= v >> 12;
	return v;
}

/* the BGRA8 pattern's channels (memory order B G R A) */
static uint32_t ramp_r(uint32_t x) { return (x * 255u * 2u + (TW - 1u)) / (2u * (TW - 1u)); }
static uint32_t ramp_g(uint32_t y) { return (y * 255u * 2u + (TH - 1u)) / (2u * (TH - 1u)); }

static id
new_tex(id dev, uint32_t fmt, uint32_t w, uint32_t h, uint64_t usage)
{
	id td = ((id (*)(id, SEL, uint64_t, uint64_t, uint64_t, BOOL))objc_msgSend)(cls("MTLTextureDescriptor"),
	    S("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"), fmt, w, h, NO);
	if (td == NULL) {
		return NULL;
	}
	msg_v_u64(td, "setUsage:", usage);
	return msg_id_id(dev, "newTextureWithDescriptor:", td);
}

static void
put(id t, uint32_t x, uint32_t y, uint32_t w, uint32_t h, const void *p, uint64_t bpr)
{
	struct mtl_region rg = { x, y, 0, w, h, 1 };
	((void (*)(id, SEL, struct mtl_region, uint64_t, const void *, uint64_t))objc_msgSend)(t,
	    S("replaceRegion:mipmapLevel:withBytes:bytesPerRow:"), rg, 0, p, bpr);
}

/* a W x H texture of format FMT (BGRA8: KIND 0 the ramps + hash, 1 a hash only; R8: a hash) */
static id
pattern_tex(id dev, uint32_t fmt, uint32_t w, uint32_t h, int kind)
{
	id t = new_tex(dev, fmt, w, h, USAGE_READ);
	uint32_t bpp = fmt == PF_R8 ? 1u : 4u;
	uint8_t *row = t ? malloc((size_t)w * bpp) : NULL;
	if (row == NULL) {
		return t;
	}
	for (uint32_t y = 0; y < h; y++) {
		for (uint32_t x = 0; x < w; x++) {
			uint32_t hv = hash(x, y);
			if (bpp == 1) {
				row[x] = (uint8_t)hv;
			} else {
				uint8_t *p = row + 4 * x;
				p[0] = (uint8_t)hv;
				p[1] = (uint8_t)(kind ? hv >> 8 : ramp_g(y));
				p[2] = (uint8_t)(kind ? hv >> 16 : ramp_r(x));
				p[3] = 255;
			}
		}
		put(t, 0, y, w, 1, row, (uint64_t)w * bpp);
	}
	free(row);
	return t;
}

struct scene {
	id q, rt, vb, ib, samp, ps[2];
	float mvp[16], texmat[16], lod;
};

/* one frame: a Clear pass with DRAWS draws of TEX (quad QUAD of the vertex buffer) through PS;
 * returns the command buffer's GPU time in ms, -1 if it did not complete */
static double
frame(struct scene *sc, id ps, id tex, uint32_t quad)
{
	void *pool = objc_autoreleasePoolPush();
	id cb = msg_id(sc->q, "commandBuffer");
	id rpd = msg_id(cls("MTLRenderPassDescriptor"), "renderPassDescriptor");
	id ca = msg_id_u64(msg_id(rpd, "colorAttachments"), "objectAtIndexedSubscript:", 0);
	msg_v_id(ca, "setTexture:", sc->rt);
	msg_v_u64(ca, "setLoadAction:", LOAD_CLEAR);
	msg_v_u64(ca, "setStoreAction:", STORE_STORE);
	struct cc4 black = { 0, 0, 0, 1 };
	((void (*)(id, SEL, struct cc4))objc_msgSend)(ca, S("setClearColor:"), black);
	id enc = msg_id_id(cb, "renderCommandEncoderWithDescriptor:", rpd);
	struct vp6 vp = { 0, 0, RW, RH, 0, 1 };
	((void (*)(id, SEL, struct vp6))objc_msgSend)(enc, S("setViewport:"), vp);
	msg_v_id(enc, "setRenderPipelineState:", ps);
	void (*set_buf)(id, SEL, id, uint64_t, uint64_t) = (void (*)(id, SEL, id, uint64_t, uint64_t))objc_msgSend;
	void (*set_bytes)(id, SEL, const void *, uint64_t, uint64_t) =
	    (void (*)(id, SEL, const void *, uint64_t, uint64_t))objc_msgSend;
	void (*set_obj)(id, SEL, id, uint64_t) = (void (*)(id, SEL, id, uint64_t))objc_msgSend;
	void (*draw)(id, SEL, uint64_t, uint64_t, uint64_t, id, uint64_t) =
	    (void (*)(id, SEL, uint64_t, uint64_t, uint64_t, id, uint64_t))objc_msgSend;
	set_buf(enc, S("setVertexBuffer:offset:atIndex:"), sc->vb, 0, 0);
	set_bytes(enc, S("setVertexBytes:length:atIndex:"), sc->mvp, sizeof(sc->mvp), 2);
	set_bytes(enc, S("setVertexBytes:length:atIndex:"), sc->texmat, sizeof(sc->texmat), 3);
	set_bytes(enc, S("setFragmentBytes:length:atIndex:"), &sc->lod, sizeof(sc->lod), 2);
	set_obj(enc, S("setFragmentSamplerState:atIndex:"), sc->samp, 0);
	for (uint32_t d = 0; d < DRAWS; d++) {
		set_obj(enc, S("setFragmentTexture:atIndex:"), tex, 3);
		draw(enc, S("drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:"), PRIM_TRIANGLE, 6,
		    IDX_UINT16, sc->ib, quad * 12u);
	}
	msg_v(enc, "endEncoding");
	msg_v(cb, "commit");
	msg_v(cb, "waitUntilCompleted");
	double (*md)(id, SEL) = (double (*)(id, SEL))objc_msgSend;
	double ms = msg_u64(cb, "status") == CB_COMPLETED ? (md(cb, S("GPUEndTime")) - md(cb, S("GPUStartTime"))) * 1000.0 : -1;
	objc_autoreleasePoolPop(pool);
	return ms;
}

/* FRAMES frames: GPU ms per frame (-1: one failed) */
static double
timed(struct scene *sc, id ps, id tex, uint32_t quad)
{
	double sum = 0;
	for (int f = 0; f < FRAMES; f++) {
		double ms = frame(sc, ps, tex, quad);
		if (ms < 0) {
			return -1;
		}
		sum += ms;
	}
	return sum / FRAMES;
}

static int
readback(struct scene *sc, uint32_t *px)
{
	struct mtl_region rg = { 0, 0, 0, RW, RH, 1 };
	((void (*)(id, SEL, void *, uint64_t, struct mtl_region, uint64_t))objc_msgSend)(sc->rt,
	    S("getBytes:bytesPerRow:fromRegion:mipmapLevel:"), px, (uint64_t)RW * 4u, rg, 0);
	return 1;
}

static uint32_t
differ(const uint32_t *a, const uint32_t *b, uint32_t *first)
{
	uint32_t n = 0;
	*first = ~0u;
	for (uint32_t i = 0; i < RW * RH; i++) {
		if (a[i] != b[i]) {
			if (n++ == 0) {
				*first = i;
			}
		}
	}
	return n;
}

/* the quads' texture coordinates: 0 fill (the middle of the width), 1 fit (all of it) */
static const float g_u0[2] = { 0.16f, 0.0f }, g_u1[2] = { 0.84f, 1.0f };

/* a CPU bilinear sample of a ramp of N texels (value(i) = RAMP(i)) at texture coordinate U */
static double
ramp_at(double u, uint32_t n, uint32_t (*ramp)(uint32_t))
{
	double t = u * n - 0.5;
	int64_t i0 = (int64_t)(t + 4096.0) - 4096;      /* floor */
	double f = t - (double)i0;
	int64_t i1 = i0 + 1;
	i0 = i0 < 0 ? 0 : i0 > (int64_t)n - 1 ? (int64_t)n - 1 : i0;
	i1 = i1 < 0 ? 0 : i1 > (int64_t)n - 1 ? (int64_t)n - 1 : i1;
	return (1.0 - f) * ramp((uint32_t)i0) + f * ramp((uint32_t)i1);
}

/* pixels (every 3rd of every 3rd row) whose R / G differ from the CPU reference of quad QUAD by
 * more than 4 */
static uint32_t
cpu_check(const uint32_t *px, uint32_t quad, uint32_t *first)
{
	uint32_t bad = 0;
	*first = ~0u;
	for (uint32_t y = 1; y < RH; y += 3) {
		double gv = ramp_at((y + 0.5) / RH, TH, ramp_g);
		for (uint32_t x = 1; x < RW; x += 3) {
			double u = g_u0[quad] + (x + 0.5) / RW * (g_u1[quad] - g_u0[quad]);
			double rv = ramp_at(u, TW, ramp_r);
			uint32_t p = px[y * RW + x];
			double dr = (double)(p >> 16 & 255u) - rv, dg = (double)(p >> 8 & 255u) - gv;
			if (dr > 4 || dr < -4 || dg > 4 || dg < -4) {
				if (bad++ == 0) {
					*first = y * RW + x;
				}
			}
		}
	}
	return bad;
}

static void
counters(id dev, uint64_t c[12])
{
	for (int i = 0; i < 12; i++) {
		c[i] = 0;
	}
	((uint32_t (*)(id, SEL, uint64_t *, uint32_t))objc_msgSend)(dev, S("oceanTiledCounters:count:"), c, 12);
}

static void
set_tiled(id dev, int on)
{
	((void (*)(id, SEL, int))objc_msgSend)(dev, S("oceanSetTiled:"), on);
}

static int
result(const char *what, int ok)
{
	say("mtl-probe: TILED ");
	say(what);
	say(ok ? ": PASS\n" : ": FAIL\n");
	return ok;
}

static void
say_px(const char *label, const uint32_t *a, const uint32_t *b, uint32_t i)
{
	if (i == ~0u) {
		return;
	}
	sayn(label, i % RW);
	sayn(",", i / RW);
	say(" ");
	char h[12] = "0x";
	for (int k = 0; k < 8; k++) {
		unsigned d = a[i] >> (28 - 4 * k) & 15u;
		h[2 + k] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
	}
	h[10] = 0;
	say(h);
	if (b) {
		for (int k = 0; k < 8; k++) {
			unsigned d = b[i] >> (28 - 4 * k) & 15u;
			h[2 + k] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
		}
		say(" vs ");
		say(h);
	}
}

int
mtl_probe_tiled(id dev, void (*say_fn)(const char *))
{
	say = say_fn;
	if (!responds(dev, "oceanSetTiled:") || !responds(dev, "oceanTiledCounters:count:")) {
		say("mtl-probe: TILED: no -oceanSetTiled: (an older driver): skipped\n");
		return 1;
	}
	static struct scene sc;
	sc.q = msg_id(dev, "newCommandQueue");
	sc.rt = new_tex(dev, PF_BGRA8, RW, RH, USAGE_RT_READ);
	sc.ps[0] = mtl_probe_image_layer_pipeline(dev, 0, 0);
	sc.ps[1] = mtl_probe_image_layer_pipeline(dev, 0, 1);
	if (sc.ps[0] == NULL || sc.ps[1] == NULL || sc.q == NULL || sc.rt == NULL) {
		say("mtl-probe: TILED: no image-layer pipeline (QuartzCore's default.metallib) or target: skipped\n");
		return 1;
	}
	/* quad 0: fill, quad 1: fit; NDC with the identity mvp (mtl-probe-ca.c ca_timing) */
	static struct vtx v[8];
	static uint16_t ix[12];
	for (uint32_t qd = 0; qd < 2; qd++) {
		for (uint32_t k = 0; k < 4; k++) {
			struct vtx *p = &v[qd * 4 + k];
			p->pos[0] = (k & 1) ? 1.0f : -1.0f;
			p->pos[1] = (k & 2) ? -1.0f : 1.0f;
			p->pos[2] = 0;
			p->pos[3] = 1;
			p->uv[0] = (k & 1) ? g_u1[qd] : g_u0[qd];
			p->uv[1] = (k & 2) ? 1.0f : 0.0f;
			p->color[0] = p->color[1] = p->color[2] = p->color[3] = 0x3c00;
		}
		static const uint16_t q6[6] = { 0, 1, 2, 2, 1, 3 };
		for (uint32_t k = 0; k < 6; k++) {
			ix[qd * 6 + k] = (uint16_t)(qd * 4 + q6[k]);
		}
	}
	id (*newbuf)(id, SEL, const void *, uint64_t, uint64_t) = (id (*)(id, SEL, const void *, uint64_t, uint64_t))objc_msgSend;
	sc.vb = newbuf(dev, S("newBufferWithBytes:length:options:"), v, sizeof(v), 0);
	sc.ib = newbuf(dev, S("newBufferWithBytes:length:options:"), ix, sizeof(ix), 0);
	id sd = msg_id(msg_id(cls("MTLSamplerDescriptor"), "alloc"), "init");
	msg_v_u64(sd, "setMinFilter:", FILTER_LINEAR);
	msg_v_u64(sd, "setMagFilter:", FILTER_LINEAR);
	sc.samp = msg_id_id(dev, "newSamplerStateWithDescriptor:", sd);
	msg_v(sd, "release");
	for (int i = 0; i < 16; i++) {
		sc.mvp[i] = sc.texmat[i] = (i % 5 == 0) ? 1.0f : 0.0f;
	}
	sc.texmat[1] = 1.0f; /* fixed_vert_lph_spc: tc = uv * texture_matrix.xy + texture_matrix.zw (buffer 3, docs/metal-m7-validation.md): (1, 1, 0, 0) */
	id big = pattern_tex(dev, PF_BGRA8, TW, TH, 0);
	id r8 = pattern_tex(dev, PF_R8, TW, TH, 0);
	id small = pattern_tex(dev, PF_BGRA8, 256, 256, 1);
	uint32_t *pa = malloc((size_t)RW * RH * 4u), *pb = malloc((size_t)RW * RH * 4u);
	if (!sc.vb || !sc.ib || !sc.samp || !big || !r8 || !small || !pa || !pb) {
		free(pa);
		free(pb);
		return result("setup (buffers, textures)", 0);
	}
	int ok = 1;
	uint64_t c0[12], c1[12], c2[12];
	/* linear */
	set_tiled(dev, 0);
	double lin[2], linb, lins, til[2], tilb;
	lin[0] = timed(&sc, sc.ps[0], big, 0);
	lin[1] = timed(&sc, sc.ps[0], big, 1);
	linb = timed(&sc, sc.ps[1], big, 0);
	lins = timed(&sc, sc.ps[0], small, 0);
	/* tiled: warm-up frames make the copy (OCEANMETAL_TILED_AFTER, 3 by default) */
	counters(dev, c0);
	set_tiled(dev, 1);
	for (int f = 0; f < 5; f++) {
		(void)frame(&sc, sc.ps[0], big, 0);
	}
	counters(dev, c1);
	til[0] = timed(&sc, sc.ps[0], big, 0);
	til[1] = timed(&sc, sc.ps[0], big, 1);
	tilb = timed(&sc, sc.ps[1], big, 0);
	counters(dev, c2);
	int built = c1[0] > c0[0], used = c2[2] > c1[2];
	say("mtl-probe: TILED timing: 1271x1823 BGRA8 -> 720x1520, 4 draws a frame, GPU ms per frame:");
	say3(" fill opaque linear ", lin[0]);
	say3(" tiled ", til[0]);
	say3("; fit (x 1.77) linear ", lin[1]);
	say3(" tiled ", til[1]);
	say3("; fill source-over linear ", linb);
	say3(" tiled ", tilb);
	say3("; a 256x256 texture instead ", lins);
	sayn("; copies made ", c2[0] - c0[0]);
	sayn(" (", c2[1] - c0[1]);
	sayn(" KB), draws on a copy ", c2[2] - c1[2]);
	say("\n");
	ok &= result("copy made and sampled (oceanTiledCounters)", built && used && lin[0] > 0 && til[0] > 0 && linb > 0 && tilb > 0);
	/* pictures: tiled against linear, both against the CPU */
	for (uint32_t qd = 0; qd < 2; qd++) {
		uint32_t f1, f2, f3, n, ea, eb;
		set_tiled(dev, 0);
		int st = frame(&sc, sc.ps[0], big, qd) >= 0;
		readback(&sc, pa);
		set_tiled(dev, 1);
		st &= frame(&sc, sc.ps[0], big, qd) >= 0;
		readback(&sc, pb);
		n = differ(pa, pb, &f1);
		ea = cpu_check(pa, qd, &f2);
		eb = cpu_check(pb, qd, &f3);
		say(qd ? "mtl-probe: TILED picture (fit): " : "mtl-probe: TILED picture (fill): ");
		sayn("tiled against linear ", n);
		sayn(" of ", RW * RH);
		say(" pixels differ");
		say_px(", first at ", pb, pa, f1);
		sayn("; CPU reference (R, G ramps within 4, every 9th pixel): linear ", ea);
		sayn(" wrong, tiled ", eb);
		say(" wrong");
		say_px(", first at ", pb, NULL, f3);
		say("\n");
		ok &= result(qd ? "BGRA8 fit" : "BGRA8 fill", st && n == 0 && ea == 0 && eb == 0);
	}
	{
		uint32_t f1, n;
		set_tiled(dev, 0);
		int st = frame(&sc, sc.ps[0], r8, 0) >= 0;
		readback(&sc, pa);
		set_tiled(dev, 1);
		for (int f = 0; f < 5 && st; f++) {
			st &= frame(&sc, sc.ps[0], r8, 0) >= 0;
		}
		readback(&sc, pb);
		n = differ(pa, pb, &f1);
		uint64_t c3[12];
		counters(dev, c3);
		sayn("mtl-probe: TILED R8 (the poster's masks, PITCHALIGN 1): tiled against linear ", n);
		say(" pixels differ");
		say_px(", first at ", pb, pa, f1);
		sayn("; copies made ", c3[0] - c2[0]);
		say("\n");
		ok &= result("R8", st && n == 0 && c3[0] > c2[0]);
	}
	{
		/* a CPU write while the copy is current: the next frame shows it */
		static uint32_t blk[200 * 200];
		for (uint32_t i = 0; i < 200 * 200; i++) {
			blk[i] = 0xffff00ffu;   /* magenta (BGRA memory: B ff, G 00, R ff, A ff) */
		}
		uint64_t c3[12], c4[12];
		set_tiled(dev, 1);
		int st = frame(&sc, sc.ps[0], big, 0) >= 0;
		counters(dev, c3);
		put(big, 400, 800, 200, 200, blk, 200u * 4u);
		st &= frame(&sc, sc.ps[0], big, 0) >= 0;
		readback(&sc, pb);
		/* the target pixels whose 2x2 footprint lies inside the block (x 400..599, y 800..999) */
		uint32_t in = 0, wrong = 0, fw = ~0u;
		for (uint32_t y = 0; y < RH; y++) {
			double ty = (y + 0.5) / RH * TH - 0.5;
			if (ty < 801 || ty > 998) {
				continue;
			}
			for (uint32_t x = 0; x < RW; x++) {
				double tx = (g_u0[0] + (x + 0.5) / RW * (g_u1[0] - g_u0[0])) * TW - 0.5;
				if (tx < 401 || tx > 598) {
					continue;
				}
				in++;
				uint32_t p = pb[y * RW + x];
				if ((p >> 16 & 255u) < 250 || (p >> 8 & 255u) > 5 || (p & 255u) < 250) {
					if (wrong++ == 0) {
						fw = y * RW + x;
					}
				}
			}
		}
		for (int f = 0; f < 5 && st; f++) {
			st &= frame(&sc, sc.ps[0], big, 0) >= 0;
		}
		counters(dev, c4);
		sayn("mtl-probe: TILED update: replaceRegion: of 200x200 texels while the copy is current: ", wrong);
		sayn(" of ", in);
		say(" covered pixels not the new colour");
		say_px(", first at ", pb, NULL, fw);
		sayn("; copies made again ", c4[0] - c3[0]);
		sayn(", late CPU writes ", c4[9]);
		say("\n");
		ok &= result("update", st && in > 1000 && wrong == 0 && c4[0] > c3[0]);
	}
	set_tiled(dev, -1);     /* back to OCEANMETAL_TILED */
	free(pa);
	free(pb);
	id objs[] = { sc.q, sc.rt, sc.ps[0], sc.ps[1], sc.vb, sc.ib, sc.samp, big, r8, small };
	for (unsigned i = 0; i < sizeof(objs) / sizeof(objs[0]); i++) {
		msg_v(objs[i], "release");
	}
	say(ok ? "mtl-probe: TILED PASS\n" : "mtl-probe: TILED FAIL\n");
	return ok;
}
