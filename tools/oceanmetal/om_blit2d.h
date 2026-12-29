/*
 * The A5xx 2D engine (CP_BLIT) for blit.c's copies, so that they stay in the
 * command buffer's GPU stream instead of draining the GPU for a CPU copy
 * between two GPU ranges (docs/60fps-plan.md item 5). The packets follow
 * Mesa's freedreno fd5_blitter.c (MIT): emit_setup, emit_blit (textures)
 * and emit_blit_buffer (buffers: one-row R8 surfaces, at most 16 KB - 64 a
 * row, the address aligned down to 64 bytes and the difference in x), as
 * the kernel's display copy does (xnu patch 2092 od_fbc_emit: the same
 * registers, highest bank bit 14). Register offsets and fields are a5xx.xml's
 * (b2d-check.py compares the OM_B2D_* offsets below with Mesa's a5xx.xml).
 *
 * Every copy is a bit copy: the surfaces get an 8-bit UNORM format of the
 * texel size (R8, R8G8, R8G8B8A8; 8 and 16-byte texels as two or four
 * R8G8B8A8 texels, x scaled), ROP_COPY with the UNORM8 internal format, so
 * nothing is converted (BGRA stays BGRA, half floats keep their bits).
 * What the caller does around a copy (blit.c): the restore (oa5_emit_restore,
 * which also invalidates the texture cache the 2D engine reads through),
 * then om_b2d_begin, one or more om_b2d_rect / om_b2d_buffer, om_b2d_end
 * (the CCU flushes: the destination is in memory before anything after it).
 *
 * Header only, freestanding (om_pm4.h primitives); hlist-host's sibling
 * blit2d-host.c checks the streams.
 * SPDX-License-Identifier: MIT
 */
#ifndef OM_BLIT2D_H
#define OM_BLIT2D_H

/* registers (a5xx.xml) */
#define OM_B2D_REG_RB_CCU_CNTL          0x0cc7u
#define OM_B2D_REG_RB_MODE_CNTL         0x0cc6u
#define OM_B2D_REG_SP_MODE_CNTL         0x0ec2u
#define OM_B2D_REG_TPL1_MODE_CNTL       0x0f02u
#define OM_B2D_REG_HLSQ_MODE_CNTL       0x0e06u
#define OM_B2D_REG_RB_RENDER_CNTL       0xe141u
#define OM_B2D_REG_RB_CNTL              0xe140u
#define OM_B2D_REG_GRAS_CL_CNTL         0xe000u
#define OM_B2D_REG_RB_2D_BLIT_CNTL      0x2100u
#define OM_B2D_REG_GRAS_2D_BLIT_CNTL    0x2180u
#define OM_B2D_REG_UNKNOWN_2184         0x2184u
#define OM_B2D_REG_RB_2D_SRC_INFO       0x2107u
#define OM_B2D_REG_GRAS_2D_SRC_INFO     0x2181u
#define OM_B2D_REG_RB_2D_DST_INFO       0x2110u
#define OM_B2D_REG_GRAS_2D_DST_INFO     0x2182u
#define OM_B2D_REG_TPL1_A2D_SRC_TEXTURE_INFO 0x2000u
#define OM_B2D_REG_SP_A2D_OUTPUT_INFO   0x2040u

/* packets and enums (adreno_pm4.xml, a5xx.xml, adreno_common.xml) */
#define OM_B2D_CP_BLIT          0x2cu
#define OM_B2D_BLIT2D           5u      /* CP_SET_RENDER_MODE */
#define OM_B2D_END2D            8u
#define OM_B2D_BLIT_OP_SCALE    3u
#define OM_B2D_RB5_R8_UNORM     0x03u
#define OM_B2D_RB5_R8G8_UNORM   0x0fu
#define OM_B2D_RB5_R8G8B8A8_UNORM 0x30u
/* RB_2D_BLIT_CNTL / GRAS_2D_BLIT_CNTL: ROP_COPY (12) << 23, IFMT R2D_UNORM8 (0) << 28, UNK31 */
#define OM_B2D_BLIT_CNTL        (12u << 23 | 0u << 28 | 1u << 31)

/* the 2D engine's coordinate range (CP_BLIT X / Y: 14 bits) and the widest buffer row */
#define OM_B2D_MAX_COORD        16384u
#define OM_B2D_BUF_ROW          (0x4000u - 0x40u)

struct om_b2d_surf {
	uint64_t ga;            /* first byte of the image (64-byte aligned) */
	uint32_t pitch;         /* bytes, multiple of 64 */
	uint32_t w, h;          /* the image in its own texels (TPL1_A2D_SRC_TEXTURE_SIZE of a source) */
	uint32_t array_pitch;   /* bytes (RB_2D_*_SIZE ARRAY_PITCH, as Mesa: the layer stride) */
};

/* a texel of BPP bytes as the 2D engine copies it: *FMT, and *K 2D texels per texel; 0: no bit-copy
 * format (3, 6, 12 ... byte texels: the CPU copies those) */
static inline int
om_b2d_fmt(uint32_t bpp, uint32_t *fmt, uint32_t *k)
{
	switch (bpp) {
	case 1: *fmt = OM_B2D_RB5_R8_UNORM; *k = 1; return 1;
	case 2: *fmt = OM_B2D_RB5_R8G8_UNORM; *k = 1; return 1;
	case 4: *fmt = OM_B2D_RB5_R8G8B8A8_UNORM; *k = 1; return 1;
	case 8: *fmt = OM_B2D_RB5_R8G8B8A8_UNORM; *k = 2; return 1;
	case 16: *fmt = OM_B2D_RB5_R8G8B8A8_UNORM; *k = 4; return 1;
	default: return 0;
	}
}

/* a5xx_2d_surf_info: COLOR_FORMAT, TILE5_LINEAR (0) << 8, WZYX (0) << 10 */
static inline uint32_t om_b2d_info(uint32_t fmt) { return fmt & 0xffu; }
/* RB_2D_*_SIZE: PITCH >> 6 in 0..15, ARRAY_PITCH >> 6 in 16..31 (Mesa's macros truncate the same way) */
static inline uint32_t om_b2d_size(uint32_t pitch, uint32_t array_pitch)
{
	return (pitch >> 6 & 0xffffu) | ((array_pitch >> 6) << 16 & 0xffff0000u);
}

/* fd5_emit_sysmem_prep, what a 2D blit needs of it (the kernel's od_fbc_emit), then fd5_blitter.c
 * emit_setup for a UNORM8 copy, highest bank bit 14 (as the restore's RB_MODE_CNTL 0x42) */
static inline void
om_b2d_begin(struct om_pm4 *s)
{
	P7(s, OM_CP_SKIP_IB2_ENABLE_GLOBAL, 0);
	P7(s, OM_CP_EVENT_WRITE, OM_PC_CCU_INVALIDATE_COLOR);
	OM_WFI(s);
	R(s, OM_B2D_REG_RB_CCU_CNTL, 0x04000000u);      /* sysmem: fd5_gmem.c */
	R(s, OM_B2D_REG_RB_RENDER_CNTL, 0x00000008u);
	R(s, OM_B2D_REG_RB_2D_BLIT_CNTL, OM_B2D_BLIT_CNTL);
	R(s, OM_B2D_REG_GRAS_2D_BLIT_CNTL, OM_B2D_BLIT_CNTL);
	R(s, OM_B2D_REG_UNKNOWN_2184, 0x00000009u);
	R(s, OM_B2D_REG_RB_CNTL, 1u << 17);             /* BYPASS */
	R(s, OM_B2D_REG_RB_MODE_CNTL, 1u << 1);         /* HIGHESTBANKBIT 14 - 13 */
	R(s, OM_B2D_REG_SP_MODE_CNTL, 0x4u | 0x8u);     /* CONSTANT_DEMOTION_ENABLE | 0x8 */
	R(s, OM_B2D_REG_TPL1_MODE_CNTL, 0x00000244u | 1u << 7);
	R(s, OM_B2D_REG_HLSQ_MODE_CNTL, 0x00000002u);
	R(s, OM_B2D_REG_GRAS_CL_CNTL, 0x00000181u);
}

/* a5xx_2d_surf_info with a tile mode (TILE_MODE [9:8]; WZYX swap 0: fd5_blitter.c uses WZYX on both
 * sides as soon as either is tiled, which a bit copy does anyway) */
static inline uint32_t om_b2d_info_t(uint32_t fmt, uint32_t tile) { return (fmt & 0xffu) | (tile & 3u) << 8; }

/* source / destination registers of one blit (emit_blit / emit_blit_buffer): FMT both sides,
 * STILE / DTILE their a5xx_tile_mode (0 linear, 3 TILE5_3: tiled.c's copies) */
static inline void
om_b2d_surfaces_t(struct om_pm4 *s, uint32_t fmt, const struct om_b2d_surf *src, uint32_t stile,
                  const struct om_b2d_surf *dst, uint32_t dtile)
{
	P7(s, OM_CP_SET_RENDER_MODE, OM_B2D_BLIT2D);
	R(s, OM_B2D_REG_RB_2D_SRC_INFO, om_b2d_info_t(fmt, stile), OM_LO(src->ga), OM_HI(src->ga),
	    om_b2d_size(src->pitch, src->array_pitch), 0u, 0u, 0u, 0u, 0u);
	R(s, OM_B2D_REG_GRAS_2D_SRC_INFO, om_b2d_info_t(fmt, stile));
	R(s, OM_B2D_REG_RB_2D_DST_INFO, om_b2d_info_t(fmt, dtile), OM_LO(dst->ga), OM_HI(dst->ga),
	    om_b2d_size(dst->pitch, dst->array_pitch), 0u, 0u, 0u, 0u, 0u);
	R(s, OM_B2D_REG_GRAS_2D_DST_INFO, om_b2d_info_t(fmt, dtile));
	R(s, OM_B2D_REG_TPL1_A2D_SRC_TEXTURE_INFO, om_b2d_info_t(fmt, stile), (src->w & 0x7fffu) | (src->h & 0x7fffu) << 15,
	    OM_LO(src->ga), OM_HI(src->ga), (src->pitch >> 6 & 0x7fffu) << 9);
	R(s, OM_B2D_REG_SP_A2D_OUTPUT_INFO, (fmt & 0xffu) << 3);     /* OUTPUT_IFMT_2D_FLOAT, no half precision */
}

static inline void
om_b2d_surfaces(struct om_pm4 *s, uint32_t fmt, const struct om_b2d_surf *src, const struct om_b2d_surf *dst)
{
	om_b2d_surfaces_t(s, fmt, src, 0u, dst, 0u);
}

static inline void
om_b2d_cp_blit(struct om_pm4 *s, uint32_t sx, uint32_t sy, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h)
{
	P7(s, OM_B2D_CP_BLIT, OM_B2D_BLIT_OP_SCALE, sx | sy << 16, (sx + w - 1u) | (sy + h - 1u) << 16, dx | dy << 16,
	    (dx + w - 1u) | (dy + h - 1u) << 16);
	P7(s, OM_CP_SET_RENDER_MODE, OM_B2D_END2D);
}

/* is the W x H rectangle at (X, Y) of surface S (in 2D texels) something the engine can address */
static inline int
om_b2d_surf_ok(const struct om_b2d_surf *s, uint64_t x, uint64_t y, uint64_t w, uint64_t h)
{
	return s->ga && (s->ga & 63u) == 0 && s->pitch && (s->pitch & 63u) == 0 && (s->pitch >> 6) <= 0xffffu &&
	    w && h && x + w <= OM_B2D_MAX_COORD && y + h <= OM_B2D_MAX_COORD && x + w <= s->w && y + h <= s->h &&
	    s->w < 0x8000u && s->h < 0x8000u;
}

/* a texture rectangle: W x H 2D texels from (SX, SY) of SRC to (DX, DY) of DST, FMT both;
 * -1 (nothing emitted) when the engine cannot address it */
static inline int
om_b2d_rect(struct om_pm4 *s, uint32_t fmt, const struct om_b2d_surf *src, uint32_t sx, uint32_t sy,
            const struct om_b2d_surf *dst, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h)
{
	if (!om_b2d_surf_ok(src, sx, sy, w, h) || !om_b2d_surf_ok(dst, dx, dy, w, h)) {
		return -1;
	}
	om_b2d_surfaces(s, fmt, src, dst);
	om_b2d_cp_blit(s, sx, sy, dx, dy, w, h);
	return 0;
}

/* a whole W x H image of BPP-byte texels (1, 2 or 4: one 2D texel each, the tiled layout depends on
 * the texel size) from linear SRC (SPITCH bytes a row) into a TILE5_3 image at DST (DPITCH bytes a
 * row, DROWS rows: om_tl.h om_tl_layout); -1 (nothing emitted) when the engine cannot address it */
static inline int
om_b2d_tile_image(struct om_pm4 *s, uint32_t bpp, uint64_t src, uint32_t spitch, uint64_t dst, uint32_t dpitch,
                  uint32_t drows, uint32_t w, uint32_t h)
{
	uint32_t fmt, k;
	if ((bpp != 1 && bpp != 2 && bpp != 4) || !om_b2d_fmt(bpp, &fmt, &k) || k != 1 || (uint64_t)w * bpp > spitch ||
	    (uint64_t)w * bpp > dpitch || h > drows || (dst & 4095u)) {
		return -1;
	}
	struct om_b2d_surf ss = { src, spitch, w, h, spitch * h }, ds = { dst, dpitch, w, drows, dpitch * drows };
	if (!om_b2d_surf_ok(&ss, 0, 0, w, h) || !om_b2d_surf_ok(&ds, 0, 0, w, h)) {
		return -1;
	}
	om_b2d_surfaces_t(s, fmt, &ss, 0u, &ds, 3u);
	om_b2d_cp_blit(s, 0, 0, 0, 0, w, h);
	return 0;
}

/* the reverse: a TILE5_3 image at SRC (SPITCH bytes a row, SROWS rows) into linear DST (DPITCH) */
static inline int
om_b2d_untile_image(struct om_pm4 *s, uint32_t bpp, uint64_t src, uint32_t spitch, uint32_t srows, uint64_t dst,
                    uint32_t dpitch, uint32_t w, uint32_t h)
{
	uint32_t fmt, k;
	if ((bpp != 1 && bpp != 2 && bpp != 4) || !om_b2d_fmt(bpp, &fmt, &k) || k != 1 || (uint64_t)w * bpp > spitch ||
	    (uint64_t)w * bpp > dpitch || h > srows || (src & 4095u)) {
		return -1;
	}
	struct om_b2d_surf ss = { src, spitch, w, srows, spitch * srows }, ds = { dst, dpitch, w, h, dpitch * h };
	if (!om_b2d_surf_ok(&ss, 0, 0, w, h) || !om_b2d_surf_ok(&ds, 0, 0, w, h)) {
		return -1;
	}
	om_b2d_surfaces_t(s, fmt, &ss, 3u, &ds, 0u);
	om_b2d_cp_blit(s, 0, 0, 0, 0, w, h);
	return 0;
}

/* om_b2d_rect with a tile mode per side (STILE / DTILE: 0 linear, 3 TILE5_3); a tiled side's image
 * starts on a 4 KB boundary (as om_b2d_tile_image wants); -1 (nothing emitted) as om_b2d_rect */
static inline int
om_b2d_rect_t(struct om_pm4 *s, uint32_t fmt, const struct om_b2d_surf *src, uint32_t stile, uint32_t sx, uint32_t sy,
              const struct om_b2d_surf *dst, uint32_t dtile, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h)
{
	if (!om_b2d_surf_ok(src, sx, sy, w, h) || !om_b2d_surf_ok(dst, dx, dy, w, h) || (stile && (src->ga & 4095u)) ||
	    (dtile && (dst->ga & 4095u)) || (stile != 0 && stile != 3) || (dtile != 0 && dtile != 3)) {
		return -1;
	}
	om_b2d_surfaces_t(s, fmt, src, stile, dst, dtile);
	om_b2d_cp_blit(s, sx, sy, dx, dy, w, h);
	return 0;
}

/* the RW x RH rectangle at (X, Y) of a W x H image of BPP-byte texels (1, 2 or 4) from a TILE5_3 image
 * at SRC (SPITCH bytes a row, SROWS rows: om_tl_layout) to the same place of linear DST (DPITCH): the
 * tiled scanout copy's publish and its untiles for CPU readers (tscan.c); the whole image is
 * om_b2d_untile_image's stream. -1 (nothing emitted) when the engine cannot address it. */
static inline int
om_b2d_untile_rect(struct om_pm4 *s, uint32_t bpp, uint64_t src, uint32_t spitch, uint32_t srows, uint64_t dst,
                   uint32_t dpitch, uint32_t w, uint32_t h, uint32_t x, uint32_t y, uint32_t rw, uint32_t rh)
{
	uint32_t fmt, k;
	if ((bpp != 1 && bpp != 2 && bpp != 4) || !om_b2d_fmt(bpp, &fmt, &k) || k != 1 || (uint64_t)w * bpp > spitch ||
	    (uint64_t)w * bpp > dpitch || h > srows || (src & 4095u) || !rw || !rh || (uint64_t)x + rw > w ||
	    (uint64_t)y + rh > h) {
		return -1;
	}
	struct om_b2d_surf ss = { src, spitch, w, srows, spitch * srows }, ds = { dst, dpitch, w, h, dpitch * h };
	return om_b2d_rect_t(s, fmt, &ss, 3u, x, y, &ds, 0u, x, y, rw, rh);
}

/*
 * Boot 167: a frame the draws rendered into a TILE5_3 target, untiled by the 2D engine, was wrong
 * (196608 of 1094400 pixels right), while the 2D engine's linear -> TILE5_3 copy sampled by the
 * texture unit was exact (mtl-probe TILED). The two sides run with different mode registers, as Mesa
 * has them: the draws with fd5_emit_restore's RB_MODE_CNTL 0x40 | HBB and TPL1_MODE_CNTL 0x444 | HBB,
 * the 2D engine with fd5_blitter.c emit_setup's HBB only and 0x244 | HBB (the 0x40 / 0x200 / 0x400 bits
 * are not named in a5xx.xml). OCEANMETAL_TILE_2D_MODE (blit.c) bit 0: a 2D copy with a tiled side runs
 * with the draws' RB_MODE_CNTL, bit 1 with their TPL1_MODE_CNTL; emitted after om_b2d_begin, before the
 * CP_BLIT. (Bit 2, blit.c: the draws into a tiled target run with the 2D engine's RB_MODE_CNTL.)
 */
#define OM_B2D_TILEREG_DW 4u
#define OM_B2D_DRAW_RB_MODE 0x00000042u        /* fd5_emit_restore, HBB 14 */
#define OM_B2D_DRAW_TPL1_MODE 0x000004c4u
static inline void
om_b2d_tile_regs(struct om_pm4 *s, uint32_t mode)
{
	if (mode & 1u) {
		R(s, OM_B2D_REG_RB_MODE_CNTL, OM_B2D_DRAW_RB_MODE);
	}
	if (mode & 2u) {
		R(s, OM_B2D_REG_TPL1_MODE_CNTL, OM_B2D_DRAW_TPL1_MODE);
	}
}

/* dwords one om_b2d_rect emits */
#define OM_B2D_RECT_DW  (2u + 10u + 2u + 10u + 2u + 6u + 2u + 6u + 2u)
#define OM_B2D_BEGIN_DW (2u + 2u + 1u + 11u * 2u)
#define OM_B2D_END_DW   (2u + 5u + 5u + 1u)

/* N bytes from buffer address SRC to DST (emit_blit_buffer): rows of at most OM_B2D_BUF_ROW bytes,
 * each a one-row R8 surface at the address aligned down to 64 and the remainder as x; returns the
 * rows emitted */
static inline uint32_t
om_b2d_buffer(struct om_pm4 *s, uint64_t src, uint64_t dst, uint64_t n)
{
	uint32_t rows = 0;
	uint32_t sshift = (uint32_t)(src & 0x3fu), dshift = (uint32_t)(dst & 0x3fu);
	for (uint64_t off = 0; off < n; off += OM_B2D_BUF_ROW, rows++) {
		uint64_t soff = (src + off) & ~0x3full, doff = (dst + off) & ~0x3full;
		uint32_t w = (uint32_t)(n - off < OM_B2D_BUF_ROW ? n - off : OM_B2D_BUF_ROW);
		uint32_t p = (w + 63u) & ~63u;
		struct om_b2d_surf ss = { soff, p, sshift + w, 1, 128 }, ds = { doff, p, dshift + w, 1, 128 };
		om_b2d_surfaces(s, OM_B2D_RB5_R8_UNORM, &ss, &ds);
		om_b2d_cp_blit(s, sshift, 0, dshift, 0, w, 1);
		OM_WFI(s);
	}
	return rows;
}

/* rows om_b2d_buffer emits for N bytes, and its dwords */
static inline uint64_t om_b2d_buffer_rows(uint64_t n) { return (n + OM_B2D_BUF_ROW - 1u) / OM_B2D_BUF_ROW; }
#define OM_B2D_BUFROW_DW (OM_B2D_RECT_DW + 1u)

/* a whole W x H image of BPP-byte texels, PITCH bytes a row, from SRC to DST (the display publish,
 * surface.c OM_SURF_SCANOUT): one rectangle from (0, 0) to (0, 0), in 2D texels; -1 (nothing emitted)
 * when the engine cannot address it (texel size, alignment, past 16383) */
static inline int
om_b2d_image(struct om_pm4 *s, uint32_t bpp, uint64_t src, uint64_t dst, uint32_t pitch, uint32_t w, uint32_t h)
{
	uint32_t fmt, k;
	if (!om_b2d_fmt(bpp, &fmt, &k) || (uint64_t)w * bpp > pitch || w * k >= 0x8000u) {
		return -1;
	}
	struct om_b2d_surf ss = { src, pitch, w * k, h, pitch * h }, ds = { dst, pitch, w * k, h, pitch * h };
	return om_b2d_rect(s, fmt, &ss, 0, 0, &ds, 0, 0, w * k, h);
}

/* the RW x RH rectangle at (X, Y) of such an image, the same place on both sides (the display
 * publish of only what a frame drew, surface.c OCEANMETAL_SCANOUT_DIRTY); -1 as om_b2d_image, and
 * for a rectangle outside the image */
static inline int
om_b2d_image_rect(struct om_pm4 *s, uint32_t bpp, uint64_t src, uint64_t dst, uint32_t pitch, uint32_t w, uint32_t h,
                  uint32_t x, uint32_t y, uint32_t rw, uint32_t rh)
{
	uint32_t fmt, k;
	if (!om_b2d_fmt(bpp, &fmt, &k) || (uint64_t)w * bpp > pitch || w * k >= 0x8000u || !rw || !rh ||
	    (uint64_t)x + rw > w || (uint64_t)y + rh > h) {
		return -1;
	}
	struct om_b2d_surf ss = { src, pitch, w * k, h, pitch * h }, ds = { dst, pitch, w * k, h, pitch * h };
	return om_b2d_rect(s, fmt, &ss, x * k, y, &ds, x * k, y, rw * k, rh);
}

/* CP_EVENT_WRITE RB_DONE_TS | TIMESTAMP (Mesa fd5_query.c timestamp_resume): once the RB is done
 * with everything before it, the 19.2 MHz always-on counter (64 bits) to GA */
#define OM_B2D_RB_DONE_TS       0x16u
#define OM_B2D_TS_DW            5u
static inline void
om_b2d_timestamp(struct om_pm4 *s, uint64_t ga)
{
	P7(s, OM_CP_EVENT_WRITE, 1u << 30 | OM_B2D_RB_DONE_TS, OM_LO(ga), OM_HI(ga), 0u);
}

/* fd5_emit_sysmem_fini's flushes (the kernel's od_fbc_emit end): the destination reaches memory, and
 * the work after it waits for that. SCRATCH: 16 bytes for the flush timestamps (never address 0). */
static inline void
om_b2d_end(struct om_pm4 *s, uint64_t scratch)
{
	P7(s, OM_CP_SKIP_IB2_ENABLE_GLOBAL, 0);
	P7(s, OM_CP_EVENT_WRITE, 1u << 30 | OM_PC_CCU_FLUSH_COLOR_TS, OM_LO(scratch), OM_HI(scratch), 0u);
	P7(s, OM_CP_EVENT_WRITE, 1u << 30 | OM_PC_CCU_FLUSH_DEPTH_TS, OM_LO(scratch + 8u), OM_HI(scratch + 8u), 0u);
	OM_WFI(s);
}

#endif
