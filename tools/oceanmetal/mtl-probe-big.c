/*
 * mtl-probe BIGTEX test: large textures through the driver's own memory paths
 * (docs/60fps-plan.md section 7 "GPU memory", boot 131's lock-screen wallpaper
 * in blocks: black, shifted, or other content). Textures of 1 MB and more
 * live in an IOSurface of our own (objects.c back_surf: scattered pages
 * through the SMMU), small ones in 4 KB units of shared 1 MB slabs
 * (om_slab.h); -oceanResourceBacking says which ('o' IOSurface, 's' slab,
 * 'a' an OGPU_ALLOC of its own; OCEANMETAL_SURF_BACKING=0 /
 * OCEANMETAL_SUBALLOC=0 switch the paths off).
 *
 * Per case (BGRA8 and R8, the wallpaper's BGRA images and its L008 masks, at
 * 1271x1823 (the poster's largest) and 2048x2048):
 *   - junk: a texture of the same size cleared on the GPU to a colour and
 *     dropped, so that the pages the next ones get were just holding other
 *     pixels (as CoreAnimation's per-frame wallpaper textures);
 *   - upload: a new ShaderRead texture filled with a pattern by
 *     replaceRegion: in 256x256 tiles (as CoreAnimation uploads);
 *   - blit: a new texture (ShaderRead | RenderTarget) written by the GPU with
 *     copyFromTexture: (the 2D engine), every pixel read back by getBytes:
 *     and compared with the pattern;
 *   - clear: a new render target cleared by a render pass (no draws), every
 *     pixel compared with the clear colour (+-1);
 *   - sample (with the M11 library): m11_sample (mtl-probe-m11.c) reads the
 *     uploaded texture at every third texel of every third row (each 16 KB
 *     page of the surface has three rows or more: every page is sampled),
 *     compared within 0.003.
 * A wrong pixel is counted, and whether it was zero (a CPU cache line of
 * zeroes written back over what the GPU wrote: boot 131's black blocks) or
 * something else (stale memory, a wrong page or pitch); the first one's
 * position and value are printed.
 * Then "slab churn": 48 64x64 BGRA8 textures (16 KB: slab ranges) uploaded,
 * copied by the GPU into 48 others, the sources released and 48 new ones made
 * and filled with another pattern while that command buffer may still run
 * (a range reused too early shows up in the copies), then every copy checked.
 * One "mtl-probe: BIGTEX <case>: ... PASS|FAIL" line per case, then
 * "mtl-probe: BIGTEX PASS" or "BIGTEX FAIL".
 *
 * SPDX-License-Identifier: MIT
 */
#include "runtime.h"

int mtl_probe_big(id dev, void (*say)(const char *));
id mtl_probe_m11_sample_pipeline(id dev);

static void (*say)(const char *);

struct mtl_origin {
	uint64_t x, y, z;
};
struct mtl_size {
	uint64_t w, h, d;
};
struct mtl_region {
	struct mtl_origin o;
	struct mtl_size s;
};
struct mtl_clear_color {
	double r, g, b, a;
};

static SEL S(const char *n) { return sel_registerName(n); }
static id cls(const char *n) { return (id)objc_getClass(n); }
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
static BOOL responds(id o, const char *s) { return ((BOOL (*)(id, SEL, SEL))objc_msgSend)(o, S("respondsToSelector:"), S(s)); }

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
static void sayx(const char *l, uint64_t v) { sayn(l, v, 1); }

/* ------------------------------------------------------------ textures */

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

/* 'o' IOSurface of our own, 's' slab, 'a' OGPU_ALLOC, '-' unknown */
static char
backing(id t)
{
	uint64_t b = t && responds(t, "oceanResourceBacking") ? msg_u64(t, "oceanResourceBacking") : 0;
	return b ? (char)b : '-';
}

/* byte CH of texel (X, Y) of pattern K */
static uint8_t
pat(uint32_t k, uint32_t x, uint32_t y, uint32_t ch)
{
	uint32_t v = x * 7u + y * 13u + ch * 61u + k * 17u + (x >> 4) * 3u + (y >> 3) * (x + 1u);
	v ^= v >> 7;
	return (uint8_t)(v | (ch == 3 ? 0x80u : 0u));      /* alpha never 0: a zero texel is never right */
}

static void
put_region(id t, uint32_t x, uint32_t y, uint32_t w, uint32_t h, const void *p, uint64_t bpr)
{
	struct mtl_region rg = { { x, y, 0 }, { w, h, 1 } };
	((void (*)(id, SEL, struct mtl_region, uint64_t, const void *, uint64_t))objc_msgSend)(t,
	    S("replaceRegion:mipmapLevel:withBytes:bytesPerRow:"), rg, 0, p, bpr);
}

static void
get_region(id t, uint32_t x, uint32_t y, uint32_t w, uint32_t h, void *p, uint64_t bpr)
{
	struct mtl_region rg = { { x, y, 0 }, { w, h, 1 } };
	((void (*)(id, SEL, void *, uint64_t, struct mtl_region, uint64_t))objc_msgSend)(t,
	    S("getBytes:bytesPerRow:fromRegion:mipmapLevel:"), p, bpr, rg, 0);
}

#define TILE 256u

/* T (W x H, BPP bytes a texel) filled with pattern K by replaceRegion: in TILE x TILE pieces; 0 if no memory */
static int
upload(id t, uint32_t w, uint32_t h, uint32_t bpp, uint32_t k)
{
	uint8_t *buf = malloc((size_t)TILE * TILE * bpp);
	if (buf == NULL) {
		return 0;
	}
	for (uint32_t ty = 0; ty < h; ty += TILE) {
		for (uint32_t tx = 0; tx < w; tx += TILE) {
			uint32_t tw = w - tx < TILE ? w - tx : TILE, th = h - ty < TILE ? h - ty : TILE;
			for (uint32_t y = 0; y < th; y++) {
				for (uint32_t x = 0; x < tw; x++) {
					for (uint32_t ch = 0; ch < bpp; ch++) {
						buf[((size_t)y * tw + x) * bpp + ch] = pat(k, tx + x, ty + y, ch);
					}
				}
			}
			put_region(t, tx, ty, tw, th, buf, (uint64_t)tw * bpp);
		}
	}
	free(buf);
	return 1;
}

struct tally {
	uint64_t bad, zero, first_x, first_y, first_v, any;
};

static void
tally_bad(struct tally *t, uint32_t x, uint32_t y, uint64_t v, int zero)
{
	if (!t->any) {
		t->any = 1;
		t->first_x = x;
		t->first_y = y;
		t->first_v = v;
	}
	t->bad++;
	t->zero += (uint64_t)(zero != 0);
}

/* every texel of T against pattern K (WANT == NULL) or the texel WANT (+-TOL a byte), read back in bands */
static int
check_tex(id t, uint32_t w, uint32_t h, uint32_t bpp, uint32_t k, const uint8_t *want, uint32_t tol, struct tally *ty)
{
	const uint32_t band = 32;
	uint8_t *buf = malloc((size_t)w * band * bpp);
	if (buf == NULL) {
		return 0;
	}
	for (uint32_t y0 = 0; y0 < h; y0 += band) {
		uint32_t bh = h - y0 < band ? h - y0 : band;
		get_region(t, 0, y0, w, bh, buf, (uint64_t)w * bpp);
		for (uint32_t y = 0; y < bh; y++) {
			for (uint32_t x = 0; x < w; x++) {
				const uint8_t *g = buf + ((size_t)y * w + x) * bpp;
				int ok = 1, zero = 1;
				uint64_t v = 0;
				for (uint32_t ch = 0; ch < bpp; ch++) {
					uint32_t e = want ? want[ch] : pat(k, x, y0 + y, ch);
					uint32_t d = g[ch] > e ? g[ch] - e : e - g[ch];
					ok &= d <= tol;
					zero &= g[ch] == 0;
					v |= (uint64_t)g[ch] << (8 * ch);
				}
				if (!ok) {
					tally_bad(ty, x, y0 + y, v, zero);
				}
			}
		}
	}
	free(buf);
	return 1;
}

static void
say_tally(const char *what, const struct tally *t, uint64_t n)
{
	say(what);
	sayu(" ", t->bad);
	sayu(" wrong of ", n);
	if (t->bad) {
		sayu(" (zero ", t->zero);
		sayu(", first at ", t->first_x);
		sayu(",", t->first_y);
		sayx(" = ", t->first_v);
		say(")");
	}
}

static uint64_t
run_cb(id cb)
{
	msg_v(cb, "commit");
	msg_v(cb, "waitUntilCompleted");
	return msg_u64(cb, "status");
}

/* a render pass on RT that only clears it to CC; the command buffer's status */
static uint64_t
clear_pass(id q, id rt, struct mtl_clear_color cc)
{
	id rpd = msg_id(cls("MTLRenderPassDescriptor"), "renderPassDescriptor");
	id ca = ((id (*)(id, SEL, uint64_t))objc_msgSend)(msg_id(rpd, "colorAttachments"), S("objectAtIndexedSubscript:"), 0);
	msg_v_id(ca, "setTexture:", rt);
	msg_v_u64(ca, "setLoadAction:", 2);     /* Clear */
	msg_v_u64(ca, "setStoreAction:", 1);    /* Store */
	((void (*)(id, SEL, struct mtl_clear_color))objc_msgSend)(ca, S("setClearColor:"), cc);
	id cb = msg_id(q, "commandBuffer");
	id enc = cb ? msg_id_id(cb, "renderCommandEncoderWithDescriptor:", rpd) : NULL;
	if (enc == NULL) {
		return 0;
	}
	msg_v(enc, "endEncoding");
	return run_cb(cb);
}

/* the GPU copy of all of SRC (W x H) into DST, encoded into CB (not committed) */
static int
encode_copy(id cb, id src, id dst, uint32_t w, uint32_t h)
{
	id bl = cb ? msg_id(cb, "blitCommandEncoder") : NULL;
	if (bl == NULL) {
		return 0;
	}
	struct mtl_origin o = { 0, 0, 0 };
	struct mtl_size sz = { w, h, 1 };
	((void (*)(id, SEL, id, uint64_t, uint64_t, struct mtl_origin, struct mtl_size, id, uint64_t, uint64_t,
	    struct mtl_origin))objc_msgSend)(bl,
	    S("copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toTexture:destinationSlice:destinationLevel:"
	      "destinationOrigin:"),
	    src, 0, 0, o, sz, dst, 0, 0, o);
	msg_v(bl, "endEncoding");
	return 1;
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

#define SAMPLE_STEP 3u

/* m11_sample over texel (3i + 1, 3j + 1) of T; 1 if it ran (*T tallied), 0 if it could not */
static int
sample_check(id dev, id q, id ps, id samp, id t, uint32_t fmt, uint32_t w, uint32_t h, uint32_t k, struct tally *ty,
    uint64_t *n)
{
	uint32_t gw = w / SAMPLE_STEP, gh = h / SAMPLE_STEP;
	*n = (uint64_t)gw * gh;
	id out = ((id (*)(id, SEL, uint64_t, uint64_t))objc_msgSend)(dev, S("newBufferWithLength:options:"), *n * 16, 0);
	float *o = out ? ((float *(*)(id, SEL))objc_msgSend)(out, S("contents")) : NULL;
	id cb = o ? msg_id(q, "commandBuffer") : NULL;
	id enc = cb ? msg_id(cb, "computeCommandEncoder") : NULL;
	if (enc == NULL) {
		if (out) {
			msg_v(out, "release");
		}
		return 0;
	}
	for (uint64_t i = 0; i < *n * 4; i++) {
		o[i] = -1.0f;
	}
	/* uv = (gid + 0.5) * dim.xy = (3 gid + 1.5) / size: the centre of texel 3 gid + 1 */
	float dim[4] = { (float)SAMPLE_STEP / (float)w, (float)SAMPLE_STEP / (float)h, (float)gw, 0.0f };
	msg_v_id(enc, "setComputePipelineState:", ps);
	msg_v_id_u64(enc, "setTexture:atIndex:", t, 0);
	msg_v_id_u64(enc, "setSamplerState:atIndex:", samp, 0);
	msg_v_id_u64_u64(enc, "setBuffer:offset:atIndex:", out, 0, 0);
	msg_v_ptr_u64_u64(enc, "setBytes:length:atIndex:", dim, 16, 1);
	uint32_t lw = local_w(gw);
	struct mtl_size groups = { gw / lw, gh, 1 }, local = { lw, 1, 1 };
	((void (*)(id, SEL, struct mtl_size, struct mtl_size))objc_msgSend)(enc,
	    S("dispatchThreadgroups:threadsPerThreadgroup:"), groups, local);
	msg_v(enc, "endEncoding");
	uint64_t st = run_cb(cb);
	for (uint32_t j = 0; j < gh; j++) {
		for (uint32_t i = 0; i < gw; i++) {
			uint32_t x = i * SAMPLE_STEP + 1, y = j * SAMPLE_STEP + 1;
			const float *g = o + 4 * ((uint64_t)j * gw + i);
			float e[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
			if (fmt == 80) {        /* BGRA8: bytes B G R A */
				e[0] = (float)pat(k, x, y, 2) / 255.0f;
				e[1] = (float)pat(k, x, y, 1) / 255.0f;
				e[2] = (float)pat(k, x, y, 0) / 255.0f;
				e[3] = (float)pat(k, x, y, 3) / 255.0f;
			} else {                /* R8 */
				e[0] = (float)pat(k, x, y, 0) / 255.0f;
			}
			int ok = st == 4, zero = 1;
			for (int ch = 0; ch < 4; ch++) {
				float d = g[ch] - e[ch];
				ok &= d < 0.003f && d > -0.003f;
				zero &= g[ch] == 0.0f || (fmt != 80 && ch == 3);
			}
			if (!ok) {
				float r = g[0] < 0.0f ? 0.0f : g[0] > 1.0f ? 1.0f : g[0];
				tally_bad(ty, x, y, (uint64_t)(r * 255.0f + 0.5f), zero);
			}
		}
	}
	msg_v(out, "release");
	return 1;
}

struct bcase {
	const char *name;
	uint32_t fmt, bpp, w, h;
};

static const struct bcase cases[] = {
	{ "BGRA8 1271x1823 (the poster's largest image)", 80, 4, 1271, 1823 },
	{ "BGRA8 2048x2048", 80, 4, 2048, 2048 },
	{ "R8 1271x1823 (an L008 mask)", 10, 1, 1271, 1823 },
	{ "R8 2048x2048", 10, 1, 2048, 2048 },
};

static int
run_case(id dev, id q, id ps, id samp, const struct bcase *c, uint32_t k)
{
	uint64_t n = (uint64_t)c->w * c->h;
	say("mtl-probe: BIGTEX ");
	say(c->name);
	say(":");
	/* junk first: its pages, freed, are what the next textures are likely to get */
	id junk = new_tex(dev, c->fmt, c->w, c->h, 5);
	if (junk) {
		struct mtl_clear_color jc = { 0.8, 0.1, 0.6, 0.3 };
		(void)clear_pass(q, junk, jc);
		msg_v(junk, "release");
	}
	id src = new_tex(dev, c->fmt, c->w, c->h, 1);
	id dst = new_tex(dev, c->fmt, c->w, c->h, 5);
	if (src == NULL || dst == NULL || !upload(src, c->w, c->h, c->bpp, k)) {
		say(" newTextureWithDescriptor: nil or no memory: FAIL\n");
		if (src) {
			msg_v(src, "release");
		}
		if (dst) {
			msg_v(dst, "release");
		}
		return 0;
	}
	char bk[4] = { backing(src), backing(dst), 0, 0 };
	say(" backing ");
	say(bk);
	/* blit: the GPU writes a new texture */
	id cb = msg_id(q, "commandBuffer");
	uint64_t st_blit = encode_copy(cb, src, dst, c->w, c->h) ? run_cb(cb) : 0;
	struct tally tb = { 0 };
	int ok = check_tex(dst, c->w, c->h, c->bpp, k, NULL, 0, &tb);
	sayu("; blit: status ", st_blit);
	say_tally(",", &tb, n);
	msg_v(dst, "release");
	/* clear: a new render target, only cleared (R 0.25, G 0.5, B 0.75, A 1) */
	id rt = new_tex(dev, c->fmt, c->w, c->h, 5);
	struct tally tc = { 0 };
	uint64_t st_clear = 0;
	if (rt) {
		struct mtl_clear_color cc = { 0.25, 0.5, 0.75, 1.0 };
		static const uint8_t want_bgra[4] = { 0xbf, 0x80, 0x40, 0xff }, want_r8[1] = { 0x40 };
		st_clear = clear_pass(q, rt, cc);
		ok &= check_tex(rt, c->w, c->h, c->bpp, 0, c->bpp == 4 ? want_bgra : want_r8, 1, &tc);
		char b2[2] = { backing(rt), 0 };
		say("; clear (backing ");
		say(b2);
		sayu("): status ", st_clear);
		say_tally(",", &tc, n);
		msg_v(rt, "release");
	} else {
		say("; clear: newTextureWithDescriptor: nil");
		ok = 0;
	}
	/* sample: the uploaded texture through the texture unit */
	struct tally ts = { 0 };
	uint64_t ns = 0;
	if (ps && samp) {
		if (sample_check(dev, q, ps, samp, src, c->fmt, c->w, c->h, k, &ts, &ns)) {
			say_tally("; sample: every 3rd texel of every 3rd row,", &ts, ns);
		} else {
			say("; sample: could not run");
			ok = 0;
		}
	} else {
		say("; sample: skipped (no M11 library)");
	}
	msg_v(src, "release");
	ok &= st_blit == 4 && st_clear == 4 && tb.bad == 0 && tc.bad == 0 && ts.bad == 0;
	say(ok ? ": PASS\n" : ": FAIL\n");
	return ok;
}

#define CHURN 48u
#define CW 64u

/* small textures (slab ranges): sources released and replaced while their copy may still run */
static int
churn_case(id dev, id q)
{
	say("mtl-probe: BIGTEX slab churn (48 64x64 BGRA8 copies, sources replaced while the copy runs):");
	static id src[CHURN], dst[CHURN], nsrc[CHURN];
	int ok = 1;
	char b[3] = { '-', '-', 0 };
	for (uint32_t i = 0; i < CHURN; i++) {
		src[i] = new_tex(dev, 80, CW, CW, 1);
		dst[i] = new_tex(dev, 80, CW, CW, 5);
		ok &= src[i] != NULL && dst[i] != NULL && upload(src[i], CW, CW, 4, 100 + i);
	}
	if (ok) {
		b[0] = backing(src[0]);
		b[1] = backing(dst[0]);
	}
	say(" backing ");
	say(b);
	id cb = ok ? msg_id(q, "commandBuffer") : NULL;
	id bl = cb ? msg_id(cb, "blitCommandEncoder") : NULL;
	for (uint32_t i = 0; bl && i < CHURN; i++) {
		struct mtl_origin o = { 0, 0, 0 };
		struct mtl_size sz = { CW, CW, 1 };
		((void (*)(id, SEL, id, uint64_t, uint64_t, struct mtl_origin, struct mtl_size, id, uint64_t, uint64_t,
		    struct mtl_origin))objc_msgSend)(bl,
		    S("copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toTexture:destinationSlice:"
		      "destinationLevel:destinationOrigin:"),
		    src[i], 0, 0, o, sz, dst[i], 0, 0, o);
	}
	uint64_t st = 0;
	if (bl) {
		msg_v(bl, "endEncoding");
		msg_v(cb, "commit");
		/* the sources go now (the command buffer holds them until it retired), new ones take ranges */
		for (uint32_t i = 0; i < CHURN; i++) {
			msg_v(src[i], "release");
			src[i] = NULL;
			nsrc[i] = new_tex(dev, 80, CW, CW, 1);
			if (nsrc[i]) {
				(void)upload(nsrc[i], CW, CW, 4, 200 + i);
			}
		}
		msg_v(cb, "waitUntilCompleted");
		st = msg_u64(cb, "status");
	}
	struct tally t = { 0 };
	for (uint32_t i = 0; i < CHURN; i++) {
		struct tally ti = { 0 };
		if (dst[i]) {
			ok &= check_tex(dst[i], CW, CW, 4, 100 + i, NULL, 0, &ti);
		}
		if (ti.bad && !t.any) {
			t.first_x = ti.first_x;
			t.first_y = ti.first_y + i * CW;        /* copy i's rows */
			t.first_v = ti.first_v;
			t.any = 1;
		}
		t.bad += ti.bad;
		t.zero += ti.zero;
		if (src[i]) {           /* only when the command buffer was not made */
			msg_v(src[i], "release");
			src[i] = NULL;
		}
		if (dst[i]) {
			msg_v(dst[i], "release");
			dst[i] = NULL;
		}
		if (nsrc[i]) {
			msg_v(nsrc[i], "release");
			nsrc[i] = NULL;
		}
	}
	sayu("; status ", st);
	say_tally(", copies", &t, (uint64_t)CHURN * CW * CW);
	ok &= st == 4 && t.bad == 0;
	say(ok ? ": PASS\n" : ": FAIL\n");
	return ok;
}

int
mtl_probe_big(id dev, void (*sayfn)(const char *))
{
	say = sayfn;
	say("mtl-probe: BIGTEX: large textures in IOSurfaces of our own, small ones in slabs (upload, GPU blit, clear, "
	    "sample, every pixel)\n");
	id q = msg_id(dev, "newCommandQueue");
	if (q == NULL) {
		say("mtl-probe: BIGTEX: no command queue: FAIL\n");
		return 0;
	}
	id ps = mtl_probe_m11_sample_pipeline(dev);
	id sd = ps ? msg_id(msg_id(cls("MTLSamplerDescriptor"), "alloc"), "init") : NULL;
	id samp = sd ? msg_id_id(dev, "newSamplerStateWithDescriptor:", sd) : NULL;
	int ok = 1;
	for (uint32_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		void *pool = objc_autoreleasePoolPush();
		ok &= run_case(dev, q, ps, samp, &cases[i], i + 1);
		objc_autoreleasePoolPop(pool);
	}
	{
		void *pool = objc_autoreleasePoolPush();
		ok &= churn_case(dev, q);
		objc_autoreleasePoolPop(pool);
	}
	say(ok ? "mtl-probe: BIGTEX PASS\n" : "mtl-probe: BIGTEX FAIL\n");
	if (samp) {
		msg_v(samp, "release");
	}
	if (sd) {
		msg_v(sd, "release");
	}
	if (ps) {
		msg_v(ps, "release");
	}
	msg_v(q, "release");
	return ok;
}
