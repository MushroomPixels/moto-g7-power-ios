/*
 * OceanMetal blit command encoder (docs/metal-ca-compositing.md checklist
 * item 6): texture <-> texture, buffer <-> buffer, buffer <-> texture
 * copies, generateMipmapsForTexture: and fillBuffer:range:value: on the CPU
 * view of the resources (their mapped GPU memory, or the shadow). Each
 * operation is a command buffer step (cmdbuf.c, docs/metal-m10.md): it runs
 * after all GPU work committed or encoded before it has finished and been
 * invalidated / read back, and before the GPU work encoded after it (which
 * sees its result: the destination is marked dirty, cleaned or uploaded).
 * synchronize*, optimizeContents*, fences: nothing to do (that ordering
 * covers them). A GPU blit path (CP_BLIT / a 2D engine pass) can
 * replace any of these later without changing the encoder's interface.
 *
 * SPDX-License-Identifier: MIT
 */
#include "om_obj.h"

struct om_blit {
	id label;               /* first member (label_slot) */
	id cb;                  /* retained */
	int ended;
};

static struct om_cb *
blit_cb(id self)
{
	struct om_blit *b = ST(self, K_BLIT);
	return b && !b->ended ? ST(b->cb, K_CB) : NULL;
}

static id
cb_blitCommandEncoder(id self, SEL _cmd)
{
	NOTE(self, _cmd);
	struct om_cb *c = ST(self, K_CB);
	struct om_blit *b = calloc(1, sizeof(*b));
	if (c == NULL || b == NULL) {
		free(b);
		return NULL;
	}
	if (c->status >= CB_COMMITTED) {
		cb_fail(c, "blitCommandEncoder after commit");
	}
	b->cb = objc_retain(self);
	return objc_autorelease(om_create(K_BLIT, b));
}

static id cb_blitCommandEncoderWithDescriptor(id self, SEL _cmd, id d) { (void)d; return cb_blitCommandEncoder(self, _cmd); }

static void
blit_endEncoding(id self, SEL _cmd)
{
	NOTE(self, _cmd);
	struct om_blit *b = ST(self, K_BLIT);
	if (b) {
		b->ended = 1;
	}
}

static void
blit_dealloc(id self, SEL _cmd)
{
	(void)_cmd;
	struct om_blit *b = ST(self, K_BLIT);
	if (b) {
		set_obj(&b->cb, NULL);
		set_obj(&b->label, NULL);
		free(b);
	}
	super_dealloc(self);
}

static void blit_nop(id self, SEL _cmd) { NOTE(self, _cmd); }
static void blit_nop_id(id self, SEL _cmd, id a) { (void)a; NOTE(self, _cmd); }
static void blit_nop_id_q_q(id self, SEL _cmd, id a, uint64_t s, uint64_t l) { (void)a; (void)s; (void)l; NOTE(self, _cmd); }

/* a step holding SRC and DST (retained) */
static struct om_step *
new_step(void (*run)(struct om_step *), id src, id dst)
{
	struct om_step *st = calloc(1, sizeof(*st));
	if (st) {
		st->run = run;
		st->obj[0] = src ? objc_retain(src) : NULL;
		st->obj[1] = dst ? objc_retain(dst) : NULL;
	}
	return st;
}

static void
record(id self, struct om_step *st, const char *what)
{
	struct om_cb *c = blit_cb(self);
	if (c == NULL) {
		if (st) {
			st->drop = NULL;
			for (int i = 0; i < 2; i++) {
				if (st->obj[i]) {
					objc_release(st->obj[i]);
				}
			}
			free(st);
		}
		om_log("blit encoder used after endEncoding (or no command buffer): ignored: ", what);
		return;
	}
	if (st == NULL) {
		cb_fail(c, "out of memory recording a blit");
		return;
	}
	(void)cb_add_step(c, st);
}

static void
bad(const char *what)
{
	om_log("blit: bad arguments, nothing copied: ", what);
}

/* ------------------------------------------------------------ texture -> texture */

static int
copy_tex_region(struct om_res *s, uint32_t ssl, uint32_t slv, struct mtl_origin so, struct mtl_size sz,
    struct om_res *d, uint32_t dsl, uint32_t dlv, struct mtl_origin dor)
{
	if (s == NULL || d == NULL || om_bpp(s) != om_bpp(d) || sz.w == 0 || sz.h == 0) {
		return 0;
	}
	uint64_t nz = sz.d ? sz.d : 1, row = sz.w * om_bpp(s);
	for (uint64_t z = 0; z < nz; z++) {
		uint32_t si = (uint32_t)(s->type == MTL_TEX_3D ? so.z + z : ssl), di = (uint32_t)(d->type == MTL_TEX_3D ? dor.z + z : dsl);
		/* bounds: both corners of every row */
		if (om_tex_ptr(s, slv, si, so.x + sz.w - 1, so.y + sz.h - 1) == NULL ||
		    om_tex_ptr(d, dlv, di, dor.x + sz.w - 1, dor.y + sz.h - 1) == NULL) {
			return 0;
		}
		for (uint64_t y = 0; y < sz.h; y++) {
			om_memcpy(om_tex_ptr(d, dlv, di, dor.x, dor.y + y), om_tex_ptr(s, slv, si, so.x, so.y + y), row);
		}
	}
	om_root(d)->dirty = 1;
	return 1;
}

/* a[0] ssl a[1] slv a[2..4] so a[5..7] size a[8] dsl a[9] dlv a[10..12] do */
static void
run_copy_tex(struct om_step *st)
{
	struct mtl_origin so = { st->a[2], st->a[3], st->a[4] }, dor = { st->a[10], st->a[11], st->a[12] };
	struct mtl_size sz = { st->a[5], st->a[6], st->a[7] };
	if (!copy_tex_region(ST(st->obj[0], K_TEX), (uint32_t)st->a[0], (uint32_t)st->a[1], so, sz, ST(st->obj[1], K_TEX),
		(uint32_t)st->a[8], (uint32_t)st->a[9], dor)) {
		bad("copyFromTexture:...toTexture: (region, level, slice or bytes per pixel)");
	}
}

static void
blit_copy_tex(id self, SEL _cmd, id src, uint64_t ssl, uint64_t slv, struct mtl_origin so, struct mtl_size sz, id dst,
    uint64_t dsl, uint64_t dlv, struct mtl_origin dor)
{
	NOTE(self, _cmd);
	struct om_step *st = new_step(run_copy_tex, src, dst);
	if (st) {
		uint64_t v[13] = { ssl, slv, so.x, so.y, so.z, sz.w, sz.h, sz.d, dsl, dlv, dor.x, dor.y, dor.z };
		for (int i = 0; i < 13; i++) {
			st->a[i] = v[i];
		}
	}
	record(self, st, "copyFromTexture:...toTexture:");
}

/* a[0] ssl a[1] slv a[2] dsl a[3] dlv a[4] slices a[5] levels; slices/levels ~0: all that both have */
static void
run_copy_tex_all(struct om_step *st)
{
	struct om_res *s = ST(st->obj[0], K_TEX), *d = ST(st->obj[1], K_TEX);
	if (s == NULL || d == NULL) {
		bad("copyFromTexture:toTexture:");
		return;
	}
	uint64_t nl = st->a[5];
	if (nl == ~0ull) {
		nl = s->levels < d->levels ? s->levels : d->levels;
	}
	for (uint64_t l = 0; l < nl; l++) {
		uint32_t sl = (uint32_t)(st->a[1] + l), dl = (uint32_t)(st->a[3] + l);
		uint64_t ns = st->a[4];
		if (ns == ~0ull) {
			ns = om_images(s, sl) < om_images(d, dl) ? om_images(s, sl) : om_images(d, dl);
		}
		struct mtl_origin o = { 0, 0, 0 };
		struct mtl_size sz = { om_lvl(s->w, sl), om_lvl(s->ht, sl), 1 };
		if (s->type == MTL_TEX_3D) {    /* all slices of the level in one region */
			sz.d = om_lvl(s->depth, sl);
			ns = 1;
		}
		for (uint64_t i = 0; i < ns; i++) {
			if (!copy_tex_region(s, (uint32_t)(st->a[0] + i), sl, o, sz, d, (uint32_t)(st->a[2] + i), dl, o)) {
				bad("copyFromTexture:toTexture: (sizes differ?)");
				return;
			}
		}
	}
}

static void
blit_copy_tex_all(id self, SEL _cmd, id src, id dst)
{
	NOTE(self, _cmd);
	struct om_step *st = new_step(run_copy_tex_all, src, dst);
	if (st) {
		st->a[4] = st->a[5] = ~0ull;
	}
	record(self, st, "copyFromTexture:toTexture:");
}

static void
blit_copy_tex_levels(id self, SEL _cmd, id src, uint64_t ssl, uint64_t slv, id dst, uint64_t dsl, uint64_t dlv,
    uint64_t nslices, uint64_t nlevels)
{
	NOTE(self, _cmd);
	struct om_step *st = new_step(run_copy_tex_all, src, dst);
	if (st) {
		st->a[0] = ssl;
		st->a[1] = slv;
		st->a[2] = dsl;
		st->a[3] = dlv;
		st->a[4] = nslices;
		st->a[5] = nlevels;
	}
	record(self, st, "copyFromTexture:sourceSlice:sourceLevel:toTexture:...sliceCount:levelCount:");
}

/* ------------------------------------------------------------ buffers */

/* a[0] soff a[1] doff a[2] size */
static void
run_copy_buf(struct om_step *st)
{
	struct om_res *s = ST(st->obj[0], K_BUF), *d = ST(st->obj[1], K_BUF);
	uint64_t so = st->a[0], dof = st->a[1], n = st->a[2];
	if (s == NULL || d == NULL || so > s->len || n > s->len - so || dof > d->len || n > d->len - dof) {
		bad("copyFromBuffer:sourceOffset:toBuffer:destinationOffset:size:");
		return;
	}
	if (s == d && so < dof && dof < so + n) {       /* overlapping forwards: copy backwards */
		for (uint64_t i = n; i-- > 0;) {
			d->cpu[dof + i] = s->cpu[so + i];
		}
	} else {
		om_memcpy(d->cpu + dof, s->cpu + so, n);
	}
	d->dirty = 1;
}

static void
blit_copy_buf(id self, SEL _cmd, id src, uint64_t so, id dst, uint64_t dof, uint64_t n)
{
	NOTE(self, _cmd);
	struct om_step *st = new_step(run_copy_buf, src, dst);
	if (st) {
		st->a[0] = so;
		st->a[1] = dof;
		st->a[2] = n;
	}
	record(self, st, "copyFromBuffer:...toBuffer:");
}

/* a[0] off a[1] len a[2] value */
static void
run_fill(struct om_step *st)
{
	struct om_res *d = ST(st->obj[1], K_BUF);
	if (d == NULL || st->a[0] > d->len || st->a[1] > d->len - st->a[0]) {
		bad("fillBuffer:range:value:");
		return;
	}
	om_memset(d->cpu + st->a[0], (uint8_t)st->a[2], st->a[1]);
	d->dirty = 1;
}

static void
blit_fill(id self, SEL _cmd, id buf, struct ns_range rg, uint8_t v)
{
	NOTE(self, _cmd);
	struct om_step *st = new_step(run_fill, NULL, buf);
	if (st) {
		st->a[0] = rg.loc;
		st->a[1] = rg.len;
		st->a[2] = v;
	}
	record(self, st, "fillBuffer:range:value:");
}

/* buffer <-> texture. a[0] boff a[1] bpr a[2] bpi a[3..5] size a[6] slice a[7] level a[8..10] origin; a[11] to_tex */
static void
run_buf_tex(struct om_step *st)
{
	int to_tex = st->a[11] != 0;
	struct om_res *b = ST(st->obj[to_tex ? 0 : 1], K_BUF), *t = ST(st->obj[to_tex ? 1 : 0], K_TEX);
	uint64_t boff = st->a[0], bpr = st->a[1], bpi = st->a[2], w = st->a[3], h = st->a[4], nz = st->a[5] ? st->a[5] : 1;
	uint32_t slice = (uint32_t)st->a[6], level = (uint32_t)st->a[7];
	uint64_t ox = st->a[8], oy = st->a[9], oz = st->a[10];
	if (b == NULL || t == NULL || w == 0 || h == 0) {
		bad("copyFromBuffer:...toTexture: / copyFromTexture:...toBuffer:");
		return;
	}
	uint64_t row = w * om_bpp(t);
	if (bpr == 0) {
		bpr = row;
	}
	if (bpi == 0) {
		bpi = bpr * h;
	}
	if (bpr < row || boff > b->len || (nz - 1) * bpi + (h - 1) * bpr + row > b->len - boff) {
		bad("buffer too small for the region");
		return;
	}
	for (uint64_t z = 0; z < nz; z++) {
		uint32_t img = (uint32_t)(t->type == MTL_TEX_3D ? oz + z : slice);
		if (om_tex_ptr(t, level, img, ox + w - 1, oy + h - 1) == NULL) {
			bad("texture region out of range");
			return;
		}
		for (uint64_t y = 0; y < h; y++) {
			uint8_t *tp = om_tex_ptr(t, level, img, ox, oy + y), *bp = b->cpu + boff + z * bpi + y * bpr;
			if (to_tex) {
				om_memcpy(tp, bp, row);
			} else {
				om_memcpy(bp, tp, row);
			}
		}
	}
	if (to_tex) {
		om_root(t)->dirty = 1;
	} else {
		b->dirty = 1;
	}
}

static void
blit_buf_to_tex(id self, SEL _cmd, id buf, uint64_t boff, uint64_t bpr, uint64_t bpi, struct mtl_size sz, id tex,
    uint64_t slice, uint64_t level, struct mtl_origin o)
{
	NOTE(self, _cmd);
	struct om_step *st = new_step(run_buf_tex, buf, tex);
	if (st) {
		uint64_t v[12] = { boff, bpr, bpi, sz.w, sz.h, sz.d, slice, level, o.x, o.y, o.z, 1 };
		for (int i = 0; i < 12; i++) {
			st->a[i] = v[i];
		}
	}
	record(self, st, "copyFromBuffer:...toTexture:");
}

static void
blit_tex_to_buf(id self, SEL _cmd, id tex, uint64_t slice, uint64_t level, struct mtl_origin o, struct mtl_size sz,
    id buf, uint64_t boff, uint64_t bpr, uint64_t bpi)
{
	NOTE(self, _cmd);
	struct om_step *st = new_step(run_buf_tex, tex, buf);
	if (st) {
		uint64_t v[12] = { boff, bpr, bpi, sz.w, sz.h, sz.d, slice, level, o.x, o.y, o.z, 0 };
		for (int i = 0; i < 12; i++) {
			st->a[i] = v[i];
		}
	}
	record(self, st, "copyFromTexture:...toBuffer:");
}

/* ------------------------------------------------------------ mipmaps */

static float
f16_to_f32(uint16_t h)
{
	uint32_t s = (uint32_t)(h & 0x8000u) << 16, e = (h >> 10) & 0x1fu, m = h & 0x3ffu, bits;
	if (e == 0) {
		if (m == 0) {
			bits = s;
		} else {        /* subnormal: normalise */
			e = 127 - 15 + 1;
			while ((m & 0x400u) == 0) {
				m <<= 1;
				e--;
			}
			bits = s | e << 23 | (m & 0x3ffu) << 13;
		}
	} else if (e == 31) {
		bits = s | 0x7f800000u | m << 13;
	} else {
		bits = s | (e + 127 - 15) << 23 | m << 13;
	}
	union {
		uint32_t u;
		float f;
	} c = { bits };
	return c.f;
}

static uint16_t
f32_to_f16(float f)
{
	union {
		float f;
		uint32_t u;
	} c = { f };
	uint32_t u = c.u, s = (u >> 16) & 0x8000u;
	int32_t e = (int32_t)((u >> 23) & 0xffu) - 127 + 15;
	uint32_t m = u & 0x7fffffu;
	if (((u >> 23) & 0xffu) == 0xffu) {
		return (uint16_t)(s | 0x7c00u | (m ? 0x200u : 0));
	}
	if (e >= 31) {
		return (uint16_t)(s | 0x7c00u);
	}
	if (e <= 0) {
		if (e < -10) {
			return (uint16_t)s;
		}
		m |= 0x800000u;
		uint32_t sh = (uint32_t)(14 - e);
		return (uint16_t)(s | ((m + (1u << (sh - 1))) >> sh));
	}
	uint32_t r = s | (uint32_t)e << 10 | m >> 13;
	if (m & 0x1000u) {      /* round half up */
		r++;
	}
	return (uint16_t)r;
}

enum { CH_U8, CH_F16, CH_F32, CH_NEAREST };

static int
chan_kind(uint64_t f)
{
	if (f == 1 || f == 10 || f == 11 || f == 30 || f == 31 || f == 70 || f == 71 || f == 80 || f == 81) {
		return CH_U8;
	}
	if (f == 25 || f == 65 || f == 115) {
		return CH_F16;
	}
	if (f == 55 || f == 105 || f == 125) {
		return CH_F32;
	}
	return CH_NEAREST;
}

/* dst pixel = average of up to 8 source pixels P[0..n) */
static void
avg_px(uint8_t *dst, uint8_t *const *p, int n, uint32_t bpp, int kind)
{
	if (kind == CH_NEAREST) {
		om_memcpy(dst, p[0], bpp);
		return;
	}
	uint32_t esz = kind == CH_U8 ? 1 : kind == CH_F16 ? 2 : 4;
	for (uint32_t c = 0; c < bpp / esz; c++) {
		if (kind == CH_U8) {
			uint32_t sum = 0;
			for (int i = 0; i < n; i++) {
				sum += p[i][c];
			}
			dst[c] = (uint8_t)((sum + (uint32_t)n / 2) / (uint32_t)n);
		} else {
			float sum = 0.0f;
			for (int i = 0; i < n; i++) {
				sum += kind == CH_F16 ? f16_to_f32(((const uint16_t *)(const void *)p[i])[c])
						      : ((const float *)(const void *)p[i])[c];
			}
			sum /= (float)n;
			if (kind == CH_F16) {
				((uint16_t *)(void *)dst)[c] = f32_to_f16(sum);
			} else {
				((float *)(void *)dst)[c] = sum;
			}
		}
	}
}

static void
run_mipmaps(struct om_step *st)
{
	struct om_res *t = ST(st->obj[1], K_TEX);
	if (t == NULL) {
		return;
	}
	uint32_t bpp = om_bpp(t);
	int kind = chan_kind(t->fmt);
	for (uint32_t l = 1; l < t->levels; l++) {
		uint32_t sw = om_lvl(t->w, l - 1), sh = om_lvl(t->ht, l - 1), w = om_lvl(t->w, l), h = om_lvl(t->ht, l);
		int is3d = t->type == MTL_TEX_3D;
		uint32_t nimg = om_images(t, l), sd = is3d ? om_lvl(t->depth, l - 1) : 1;
		for (uint32_t img = 0; img < nimg; img++) {
			for (uint32_t y = 0; y < h; y++) {
				for (uint32_t x = 0; x < w; x++) {
					uint8_t *p[8];
					int n = 0;
					uint32_t x0 = 2 * x < sw ? 2 * x : sw - 1, x1 = 2 * x + 1 < sw ? 2 * x + 1 : x0;
					uint32_t y0 = 2 * y < sh ? 2 * y : sh - 1, y1 = 2 * y + 1 < sh ? 2 * y + 1 : y0;
					uint32_t z0 = is3d ? (2 * img < sd ? 2 * img : sd - 1) : img;
					uint32_t z1 = is3d && 2 * img + 1 < sd ? 2 * img + 1 : z0;
					uint32_t zs[2] = { z0, z1 }, ys[2] = { y0, y1 }, xs[2] = { x0, x1 };
					for (int zi = 0; zi < (z1 != z0 ? 2 : 1); zi++) {
						for (int yi = 0; yi < (y1 != y0 ? 2 : 1); yi++) {
							for (int xi = 0; xi < (x1 != x0 ? 2 : 1); xi++) {
								p[n++] = om_tex_ptr(t, l - 1, zs[zi], xs[xi], ys[yi]);
							}
						}
					}
					uint8_t *d = om_tex_ptr(t, l, img, x, y);
					if (d && p[0]) {
						avg_px(d, p, n, bpp, kind);
					}
				}
			}
		}
	}
	om_root(t)->dirty = 1;
}

static void
blit_generateMipmaps(id self, SEL _cmd, id tex)
{
	NOTE(self, _cmd);
	struct om_res *t = ST(tex, K_TEX);
	if (t == NULL || t->levels < 2) {
		return;         /* nothing to generate */
	}
	record(self, new_step(run_mipmaps, NULL, tex), "generateMipmapsForTexture:");
}

/* ------------------------------------------------------------ registration */

#define ORG "{?=QQQ}"

int
om_blit_init(Class dev)
{
	(void)dev;
	int ok = 1;
	Class c = g_cls[K_CB];
	ok &= om_add(c, "blitCommandEncoder", (void *)cb_blitCommandEncoder, "@16@0:8");
	ok &= om_add(c, "blitCommandEncoderWithDescriptor:", (void *)cb_blitCommandEncoderWithDescriptor, "@24@0:8@16");

	c = g_cls[K_BLIT];
	ok &= om_add(c, "endEncoding", (void *)blit_endEncoding, "v16@0:8");
	ok &= om_add(c, "pushDebugGroup:", (void *)blit_nop_id, "v24@0:8@16");
	ok &= om_add(c, "insertDebugSignpost:", (void *)blit_nop_id, "v24@0:8@16");
	ok &= om_add(c, "popDebugGroup", (void *)blit_nop, "v16@0:8");
	ok &= om_add(c, "copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toTexture:destinationSlice:destinationLevel:destinationOrigin:",
	    (void *)blit_copy_tex, "v136@0:8@16Q24Q32" ORG "40" ORG "64@88Q96Q104" ORG "112");
	ok &= om_add(c, "copyFromTexture:toTexture:", (void *)blit_copy_tex_all, "v32@0:8@16@24");
	ok &= om_add(c, "copyFromTexture:sourceSlice:sourceLevel:toTexture:destinationSlice:destinationLevel:sliceCount:levelCount:",
	    (void *)blit_copy_tex_levels, "v80@0:8@16Q24Q32@40Q48Q56Q64Q72");
	ok &= om_add(c, "copyFromBuffer:sourceOffset:toBuffer:destinationOffset:size:", (void *)blit_copy_buf,
	    "v56@0:8@16Q24@32Q40Q48");
	ok &= om_add(c, "copyFromBuffer:sourceOffset:sourceBytesPerRow:sourceBytesPerImage:sourceSize:toTexture:destinationSlice:destinationLevel:destinationOrigin:",
	    (void *)blit_buf_to_tex, "v120@0:8@16Q24Q32Q40" ORG "48@72Q80Q88" ORG "96");
	ok &= om_add(c, "copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toBuffer:destinationOffset:destinationBytesPerRow:destinationBytesPerImage:",
	    (void *)blit_tex_to_buf, "v120@0:8@16Q24Q32" ORG "40" ORG "64@88Q96Q104Q112");
	ok &= om_add(c, "generateMipmapsForTexture:", (void *)blit_generateMipmaps, "v24@0:8@16");
	ok &= om_add(c, "fillBuffer:range:value:", (void *)blit_fill, "v41@0:8@16{_NSRange=QQ}24C40");
	ok &= om_add(c, "synchronizeResource:", (void *)blit_nop_id, "v24@0:8@16");
	ok &= om_add(c, "synchronizeTexture:slice:level:", (void *)blit_nop_id_q_q, "v40@0:8@16Q24Q32");
	ok &= om_add(c, "optimizeContentsForGPUAccess:", (void *)blit_nop_id, "v24@0:8@16");
	ok &= om_add(c, "optimizeContentsForCPUAccess:", (void *)blit_nop_id, "v24@0:8@16");
	ok &= om_add(c, "updateFence:", (void *)blit_nop_id, "v24@0:8@16");
	ok &= om_add(c, "waitForFence:", (void *)blit_nop_id, "v24@0:8@16");
	ok &= om_add(c, "dealloc", (void *)blit_dealloc, "v16@0:8");
	om_adopt(c, "MTLBlitCommandEncoder");
	return ok;
}
