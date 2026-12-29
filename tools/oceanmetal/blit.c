/*
 * OceanMetal blit command encoder (docs/metal-ca-compositing.md checklist
 * item 6): texture <-> texture, buffer <-> buffer, buffer <-> texture
 * copies, generateMipmapsForTexture: and fillBuffer:range:value:.
 * Copies go on the GPU's 2D engine (CP_BLIT, om_blit2d.h, Mesa's
 * fd5_blitter.c) inside the command buffer's GPU stream, in order with its
 * draws, when the engine can address them (see "the GPU path" below). The
 * rest, fills and mipmaps work on the CPU view of the resources (their
 * mapped GPU memory, or the shadow) as a command buffer step (cmdbuf.c,
 * docs/metal-m10.md): it runs after all GPU work committed or encoded before
 * it has finished and been invalidated / read back, and before the GPU work
 * encoded after it (which sees its result: the destination is marked dirty,
 * cleaned or uploaded); the GPU drains for it (boot 115: one reason the GPU
 * window was 14-24 ms). synchronize*, optimizeContents*, fences: nothing to
 * do (that ordering, and the stream's order, covers them).
 *
 * SPDX-License-Identifier: MIT
 */
#include "om_obj.h"
#include "om_blit2d.h"
#include "om_tl.h"         /* om_tl_layout: the tiled-target probe */
#include "ocean_a5xx_emit.h"

uint64_t om_gpu_scratch(void);  /* objects.c (m8.h) */
static int blit_cpu_only(void);
static uint32_t g_nlog_gpu, g_nlog_cpu;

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

enum { REC_COPY, REC_MIPS, REC_FILL };

static void
record_kind(id self, struct om_step *st, const char *what, int kind)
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
	if (cb_add_step(c, st)) {
		OM_PERF_ADD(blit_cpu, 1);
		if (kind == REC_MIPS) {
			OM_PERF_ADD(blit_cpu_mips, 1);
		} else if (kind == REC_FILL) {
			OM_PERF_ADD(blit_cpu_fills, 1);
		}
		if (!blit_cpu_only() && __atomic_fetch_add(&g_nlog_cpu, 1, __ATOMIC_RELAXED) < 4) {
			om_log("blit: on the CPU (a step between GPU ranges: the GPU drains first; the first 4 logged): ", what);
		}
	}
}

static void
record(id self, struct om_step *st, const char *what)
{
	record_kind(self, st, what, REC_COPY);
}

static void
bad(const char *what)
{
	om_log("blit: bad arguments, nothing copied: ", what);
}

/* ------------------------------------------------------------ the GPU path (om_blit2d.h) */

/*
 * A copy the 2D engine can do goes into the command buffer's stream: restore
 * (also the texture cache invalidate the 2D source read goes through), the 2D
 * setup, the CP_BLITs, the CCU flushes; the source is listed as read and the
 * destination as written (cb_use), so the GPU ranges' sync covers both as for
 * a draw (CPU changes cleaned / uploaded before, the destination invalidated /
 * read back after). It stays in the GPU range: nothing drains, no CPU copy.
 * The CPU path (a step) stays for what the engine cannot address: odd texel
 * sizes (3, 6, 12 bytes), a pitch or base not a multiple of 64, a repacked
 * IOSurface plane, coordinates past 16383, overlapping copies in one buffer,
 * no room left in the stream, no GPU; and for fillBuffer: and mipmaps.
 * OCEANMETAL_BLIT_CPU=1 sends every copy to the CPU path (as before).
 */
static int g_blit_cpu = -1;
static uint32_t g_restore_dw;

/* OCEANMETAL_TILE_2D_MODE (om_blit2d.h om_b2d_tile_regs; default 0, as before) and its bit 2 (the
 * draws into a TILE5_3 target with the 2D engine's RB_MODE_CNTL: ocean_a5xx_emit.c
 * oa5_tiled_rt_rb_mode_cntl); -[MTLDevice oceanSetTile2DMode:] (mtl-probe "tiled layout") at run time */
static int g_t2d = -1;

static void
t2d_apply(int m)
{
	oa5_tiled_rt_rb_mode_cntl = (m & 4) ? 0x2u : 0u;      /* fd5_blitter.c emit_setup's: HBB only */
}

static uint32_t
t2d_mode(void)
{
	int m = __atomic_load_n(&g_t2d, __ATOMIC_RELAXED);
	if (m < 0) {
		const char *e = getenv("OCEANMETAL_TILE_2D_MODE");
		m = e && e[0] >= '0' && e[0] <= '7' && e[1] == 0 ? e[0] - '0' : 0;
		__atomic_store_n(&g_t2d, m, __ATOMIC_RELAXED);
		t2d_apply(m);
		if (m) {
			logf2("OCEANMETAL_TILE_2D_MODE: tiled 2D copies / tiled render targets with other mode registers "
			      "(docs/60fps-plan.md section 10.7)", ", mode ", (uint64_t)m, NULL, 0);
		}
	}
	return (uint32_t)m;
}

/* -[MTLDevice oceanSetTiledRTMode:] (mtl-probe "tiled layout"): the RB tile mode of TILE5_3 render targets'
 * draws (ocean_a5xx_emit.c oa5_tiled_rt_tile_mode; 0: theirs, 3) */
static void
dev_oceanSetTiledRTMode(id self, SEL _cmd, int m)
{
	NOTE(self, _cmd);
	oa5_tiled_rt_tile_mode = m > 0 && m < 4 ? (unsigned)m : 0u;
}

static void
dev_oceanSetTile2DMode(id self, SEL _cmd, int m)
{
	NOTE(self, _cmd);
	(void)t2d_mode();
	m = m < 0 ? 0 : m & 7;
	__atomic_store_n(&g_t2d, m, __ATOMIC_RELAXED);
	t2d_apply(m);
}

static int
blit_cpu_only(void)
{
	int v = __atomic_load_n(&g_blit_cpu, __ATOMIC_RELAXED);
	if (v < 0) {
		const char *e = getenv("OCEANMETAL_BLIT_CPU");
		v = e && e[0] == '1' && e[1] == 0;
		__atomic_store_n(&g_blit_cpu, v, __ATOMIC_RELAXED);
		if (v) {
			om_log("OCEANMETAL_BLIT_CPU=1: every blit copy on the CPU (a step between GPU ranges)", NULL);
		}
	}
	return v;
}

/* the 2D surface of (LEVEL, IMAGE) of texture R, *K 2D texels a texel; 0 if the engine cannot use it */
static int
tex_surf(struct om_res *r, uint32_t level, uint32_t image, uint32_t *fmt, uint32_t *k, struct om_b2d_surf *s)
{
	if (r == NULL || !r->is_tex || r->gpitch || level >= r->levels || image >= om_images(r, level) ||
	    !om_b2d_fmt(om_bpp(r), fmt, k) || !res_gpu(r) || !r->ga || res_stale(r)) {
		return 0;
	}
	uint64_t pitch = r->level_pitch[level], rows = r->level_rows[level];
	s->ga = r->ga + r->level_off[level] + (uint64_t)image * rows * pitch;
	s->pitch = (uint32_t)pitch;
	s->w = om_lvl(r->w, level) * *k;
	s->h = om_lvl(r->ht, level);
	s->array_pitch = (uint32_t)(rows * pitch);
	return 1;
}

/* the stream of C ready for a GPU copy of BODY dwords (restore and 2D setup emitted), *SCRATCH the
 * flush timestamps' memory; 0: take the CPU path */
static int gpu_begin_ts(struct om_cb *c, uint64_t body, uint64_t *scratch, uint64_t ts);

static int
gpu_begin(struct om_cb *c, uint64_t body, uint64_t *scratch)
{
	return !blit_cpu_only() && gpu_begin_ts(c, body, scratch, 0);
}

/* gpu_begin for any copy (not switched by OCEANMETAL_BLIT_CPU); TS: a GPU timestamp there first (0: none) */
static int
gpu_begin_ts(struct om_cb *c, uint64_t body, uint64_t *scratch, uint64_t ts)
{
	if (c->bad || g_fd < 0 || !om_gpu_open(0)) {
		return 0;
	}
	*scratch = om_gpu_scratch();
	if (*scratch == 0) {
		return 0;
	}
	if (g_restore_dw == 0) {
		uint32_t tmp[512];
		struct oa5_ring r;
		oa5_ring_init(&r, tmp, 512, NULL, 0);
		oa5_emit_restore(&r);
		if (r.error) {
			return 0;
		}
		g_restore_dw = r.n;
	}
	/* the gputime.c pass timestamps around it (two CP_EVENT_WRITEs) */
	uint64_t need = g_restore_dw + OM_B2D_BEGIN_DW + OM_B2D_TILEREG_DW + body + OM_B2D_END_DW + 10u + (ts ? 2u * OM_B2D_TS_DW : 0u);
	if (need > 0x40000000ull || !cb_stream_room(c, (uint32_t)need) || c->s.overflow) {
		return 0;       /* more than a stream chunk holds: the CPU path */
	}
	om_gt_pass_begin(c, 0, 0);      /* GPU time of the copy (no render target pixels) */
	if (ts) {
		om_b2d_timestamp(&c->s, ts);
	}
	struct oa5_ring r;
	oa5_ring_init(&r, c->s.dw + c->s.n, c->s.cap - c->s.n, NULL, 0);
	oa5_emit_restore(&r);
	if (r.error) {
		return 0;
	}
	c->s.n += r.n;
	om_b2d_begin(&c->s);
	return 1;
}

static void
gpu_end(struct om_cb *c, uint64_t scratch, const char *what)
{
	om_b2d_end(&c->s, scratch);
	om_gt_pass_end(c);
	OM_PERF_ADD(blit_gpu, 1);
	if (__atomic_fetch_add(&g_nlog_gpu, 1, __ATOMIC_RELAXED) == 0) {
		om_log("blit: copies run on the GPU's 2D engine (CP_BLIT) inside the command buffer's stream; first: ", what);
	}
}

/*
 * The display publish (surface.c om_surf_publish_emit, OM_SURF_SCANOUT in GPU mode): the frame's
 * private copy into the panel's memory, after everything else the command buffer's GPU work does
 * (cmdbuf.c appends it at -commit). The surface is only the blit's destination (RB_2D_DST), never a
 * render target, so the panel only ever gets finished frames, in one ~1 ms burst. Timestamps
 * before (once the RB is done with the frame's passes) and after (the CCU flushes done) give its
 * GPU time. The private copy is already in the command buffer's list (the render target the
 * frame wrote); the destination is no om_res: cmdbuf.c lists its import with SUBMIT2.
 */
int
om_blit_publish(struct om_cb *c, uint32_t bpp, uint64_t src, uint64_t dst, uint32_t pitch, uint32_t w, uint32_t h,
    const uint32_t *rect, uint64_t ts)
{
	uint32_t tmp[64];
	struct om_pm4 probe = { tmp, 0, 64, 0 };
	uint64_t scratch;
	uint32_t x = rect ? rect[0] : 0, y = rect ? rect[1] : 0;
	uint32_t rw = rect ? rect[2] - rect[0] : w, rh = rect ? rect[3] - rect[1] : h;
	/* a dry run (addressable at all?) before anything goes into the real stream */
	if (ts == 0 || om_b2d_image_rect(&probe, bpp, src, dst, pitch, w, h, x, y, rw, rh) != 0 ||
	    !gpu_begin_ts(c, OM_B2D_RECT_DW, &scratch, ts)) {
		return 0;
	}
	(void)om_b2d_image_rect(&c->s, bpp, src, dst, pitch, w, h, x, y, rw, rh);
	om_b2d_end(&c->s, scratch);
	om_b2d_timestamp(&c->s, ts + 8u);
	om_gt_pass_end(c);      /* timed as a pass too (GPU exec); not counted as a blit (frames2's "blits GPU") */
	return 1;
}

/*
 * tiled.c's copies (om_tl.h): level 0 of linear texture S (W x H, BPP 1, 2 or 4, pitch SPITCH at
 * SGA) into the TILE5_3 image at DGA (DPITCH, DROWS), in C's stream before a render pass (a
 * "blit" in the pass log); the caller lists both resources. 1 emitted, 0 not (nothing written).
 */
int
om_blit_tile(struct om_cb *c, uint32_t bpp, uint64_t sga, uint32_t spitch, uint64_t dga, uint32_t dpitch, uint32_t drows,
    uint32_t w, uint32_t h)
{
	uint32_t tmp[64];
	struct om_pm4 probe = { tmp, 0, 64, 0 };
	uint64_t scratch;
	if (om_b2d_tile_image(&probe, bpp, sga, spitch, dga, dpitch, drows, w, h) != 0 ||
	    !gpu_begin_ts(c, OM_B2D_RECT_DW, &scratch, 0)) {
		return 0;
	}
	om_b2d_tile_regs(&c->s, t2d_mode());
	(void)om_b2d_tile_image(&c->s, bpp, sga, spitch, dga, dpitch, drows, w, h);
	om_b2d_end(&c->s, scratch);
	om_gt_pass_end(c);
	return 1;
}

/*
 * tscan.c (OCEANMETAL_TILED_SCANOUT): the scanout private copy's TILE5_3 form at SGA (SPITCH bytes a
 * row, SROWS rows) untiled into linear DGA (DPITCH): RECT ([x0, x1) x [y0, y1)) or, NULL, the whole
 * W x H image of BPP-byte texels. TS (0: none): GPU timestamps before and after as om_blit_publish
 * (the publish into the panel's memory). The caller lists both sides. 1 emitted, 0 not.
 */
int
om_blit_untile(struct om_cb *c, uint32_t bpp, uint64_t sga, uint32_t spitch, uint32_t srows, uint64_t dga, uint32_t dpitch,
    uint32_t w, uint32_t h, const uint32_t *rect, uint64_t ts)
{
	uint32_t tmp[64];
	struct om_pm4 probe = { tmp, 0, 64, 0 };
	uint64_t scratch;
	uint32_t x = rect ? rect[0] : 0, y = rect ? rect[1] : 0;
	uint32_t rw = rect ? rect[2] - rect[0] : w, rh = rect ? rect[3] - rect[1] : h;
	if (om_b2d_untile_rect(&probe, bpp, sga, spitch, srows, dga, dpitch, w, h, x, y, rw, rh) != 0 ||
	    !gpu_begin_ts(c, OM_B2D_RECT_DW + (ts ? OM_B2D_TS_DW : 0u), &scratch, ts)) {
		return 0;
	}
	om_b2d_tile_regs(&c->s, t2d_mode());
	(void)om_b2d_untile_rect(&c->s, bpp, sga, spitch, srows, dga, dpitch, w, h, x, y, rw, rh);
	om_b2d_end(&c->s, scratch);
	if (ts) {
		om_b2d_timestamp(&c->s, ts + 8u);
	}
	om_gt_pass_end(c);
	return 1;
}

/* src / dst listed with the command buffer (read / written); 0 when the list is full */
static int
gpu_use(struct om_cb *c, id src, struct om_res *s, id dst, struct om_res *d)
{
	return cb_use(c, src, s, 0) && cb_use(c, dst, d, 1);
}

/* texture -> texture region (copy_tex_region's arguments): EMIT 0 only checks; 1 when the 2D engine
 * does (or did) all of it */
static int
gpu_tex_region(struct om_cb *c, int emit, struct om_res *s, uint32_t ssl, uint32_t slv, struct mtl_origin so,
    struct mtl_size sz, struct om_res *d, uint32_t dsl, uint32_t dlv, struct mtl_origin dor)
{
	if (s == NULL || d == NULL || om_bpp(s) != om_bpp(d) || sz.w == 0 || sz.h == 0) {
		return 0;
	}
	uint64_t nz = sz.d ? sz.d : 1;
	for (uint64_t z = 0; z < nz; z++) {
		uint32_t si = (uint32_t)(s->type == MTL_TEX_3D ? so.z + z : ssl), di = (uint32_t)(d->type == MTL_TEX_3D ? dor.z + z : dsl);
		struct om_b2d_surf ss, ds;
		uint32_t fmt, k, fmt2, k2, st = 0, dt = 0;
		if (!tex_surf(s, slv, si, &fmt, &k, &ss) || !tex_surf(d, dlv, di, &fmt2, &k2, &ds) || fmt != fmt2 || k != k2) {
			return 0;
		}
		/* tscan.c: the tiled scanout copy's current form (its TILE5_3 one: a tiled side) */
		if (om_tsc_blit_surf(c, s, slv, 0, emit, &ss, &st) < 0 || om_tsc_blit_surf(c, d, dlv, 1, emit, &ds, &dt) < 0) {
			return 0;
		}
		if (!om_b2d_surf_ok(&ss, so.x * k, so.y, sz.w * k, sz.h) || !om_b2d_surf_ok(&ds, dor.x * k, dor.y, sz.w * k, sz.h)) {
			return 0;
		}
		if (emit && (st || dt)) {
			om_b2d_tile_regs(&c->s, t2d_mode());
		}
		if (emit && om_b2d_rect_t(&c->s, fmt, &ss, st, (uint32_t)(so.x * k), (uint32_t)so.y, &ds, dt, (uint32_t)(dor.x * k),
		        (uint32_t)dor.y, (uint32_t)(sz.w * k), (uint32_t)sz.h) != 0) {
			return 0;
		}
	}
	return 1;
}

static int
gpu_copy_tex(id self, id src, id dst, const uint64_t *a)
{
	struct om_cb *c = blit_cb(self);
	struct om_res *s = ST(src, K_TEX), *d = ST(dst, K_TEX);
	struct mtl_origin so = { a[2], a[3], a[4] }, dor = { a[10], a[11], a[12] };
	struct mtl_size sz = { a[5], a[6], a[7] };
	uint64_t nz = sz.d ? sz.d : 1;
	if (c == NULL || nz > 64 || !gpu_tex_region(c, 0, s, (uint32_t)a[0], (uint32_t)a[1], so, sz, d, (uint32_t)a[8],
	        (uint32_t)a[9], dor)) {
		return 0;
	}
	uint64_t scratch;
	if (!gpu_use(c, src, s, dst, d) || !gpu_begin(c, nz * (OM_B2D_RECT_DW + OM_B2D_TILEREG_DW), &scratch)) {
		return 0;
	}
	(void)gpu_tex_region(c, 1, s, (uint32_t)a[0], (uint32_t)a[1], so, sz, d, (uint32_t)a[8], (uint32_t)a[9], dor);
	gpu_end(c, scratch, "copyFromTexture:...toTexture:");
	return 1;
}

/* copyFromTexture:toTexture: / ...sliceCount:levelCount: (run_copy_tex_all's arguments): EMIT 0
 * checks and counts *NRECT */
static int
gpu_tex_all(struct om_cb *c, int emit, struct om_res *s, struct om_res *d, const uint64_t *a, uint64_t *nrect)
{
	uint64_t nl = a[5];
	if (nl == ~0ull) {
		nl = s->levels < d->levels ? s->levels : d->levels;
	}
	*nrect = 0;
	for (uint64_t l = 0; l < nl; l++) {
		uint32_t sl = (uint32_t)(a[1] + l), dl = (uint32_t)(a[3] + l);
		if (sl >= s->levels || dl >= d->levels) {
			return 0;
		}
		uint64_t ns = a[4];
		if (ns == ~0ull) {
			ns = om_images(s, sl) < om_images(d, dl) ? om_images(s, sl) : om_images(d, dl);
		}
		struct mtl_origin o = { 0, 0, 0 };
		struct mtl_size sz = { om_lvl(s->w, sl), om_lvl(s->ht, sl), 1 };
		if (s->type == MTL_TEX_3D) {
			sz.d = om_lvl(s->depth, sl);
			ns = 1;
		}
		for (uint64_t i = 0; i < ns; i++) {
			if (!gpu_tex_region(c, emit, s, (uint32_t)(a[0] + i), sl, o, sz, d, (uint32_t)(a[2] + i), dl, o)) {
				return 0;
			}
			*nrect += sz.d ? sz.d : 1;
		}
	}
	return *nrect != 0;
}

static int
gpu_copy_tex_all(id self, id src, id dst, const uint64_t *a)
{
	struct om_cb *c = blit_cb(self);
	struct om_res *s = ST(src, K_TEX), *d = ST(dst, K_TEX);
	uint64_t nrect = 0, scratch;
	if (c == NULL || s == NULL || d == NULL || !gpu_tex_all(c, 0, s, d, a, &nrect) || nrect > 256 ||
	    !gpu_use(c, src, s, dst, d) || !gpu_begin(c, nrect * (OM_B2D_RECT_DW + OM_B2D_TILEREG_DW), &scratch)) {
		return 0;
	}
	(void)gpu_tex_all(c, 1, s, d, a, &nrect);
	gpu_end(c, scratch, "copyFromTexture:toTexture:");
	return 1;
}

/* buffer -> buffer: rows of a 4096-byte pitch when both ends are 64-byte aligned (one rectangle for
 * up to 64 MB) and one-row copies for the rest (emit_blit_buffer); *DW the stream it needs */
#define BUF_PITCH 4096u
static int
gpu_buf_plan(uint64_t src, uint64_t dst, uint64_t n, uint64_t *rows, uint64_t *rest, uint64_t *dw)
{
	*rows = (src & 63u) == 0 && (dst & 63u) == 0 ? n / BUF_PITCH : 0;
	if (*rows >= OM_B2D_MAX_COORD) {
		*rows = OM_B2D_MAX_COORD - 1u;
	}
	*rest = n - *rows * BUF_PITCH;
	uint64_t nrow1 = om_b2d_buffer_rows(*rest);
	*dw = (*rows ? OM_B2D_RECT_DW : 0) + nrow1 * OM_B2D_BUFROW_DW;
	return nrow1 <= 64;     /* an unaligned copy of more than 1 MB: the CPU */
}

static int
gpu_copy_buf(id self, id src, id dst, uint64_t so, uint64_t dof, uint64_t n)
{
	struct om_cb *c = blit_cb(self);
	struct om_res *s = ST(src, K_BUF), *d = ST(dst, K_BUF);
	if (c == NULL || s == NULL || d == NULL || n == 0 || so > s->len || n > s->len - so || dof > d->len ||
	    n > d->len - dof || (om_root(s) == om_root(d) && so < dof + n && dof < so + n) || !res_gpu(s) || !res_gpu(d) ||
	    !s->ga || !d->ga || res_stale(s) || res_stale(d)) {
		return 0;
	}
	uint64_t sa = s->ga + so, da = d->ga + dof, rows, rest, dw, scratch;
	if (!gpu_buf_plan(sa, da, n, &rows, &rest, &dw) || !gpu_use(c, src, s, dst, d) || !gpu_begin(c, dw, &scratch)) {
		return 0;
	}
	if (rows) {
		struct om_b2d_surf ss = { sa, BUF_PITCH, BUF_PITCH / 4u, (uint32_t)rows, BUF_PITCH * (uint32_t)rows };
		struct om_b2d_surf ds = { da, BUF_PITCH, BUF_PITCH / 4u, (uint32_t)rows, BUF_PITCH * (uint32_t)rows };
		(void)om_b2d_rect(&c->s, OM_B2D_RB5_R8G8B8A8_UNORM, &ss, 0, 0, &ds, 0, 0, BUF_PITCH / 4u, (uint32_t)rows);
	}
	if (rest) {
		(void)om_b2d_buffer(&c->s, sa + rows * BUF_PITCH, da + rows * BUF_PITCH, rest);
	}
	gpu_end(c, scratch, "copyFromBuffer:...toBuffer:");
	return 1;
}

/* buffer <-> texture (run_buf_tex's arguments a[0..11]) */
static int
gpu_buf_tex(id self, id bobj, id tobj, const uint64_t *a)
{
	struct om_cb *c = blit_cb(self);
	int to_tex = a[11] != 0;
	struct om_res *b = ST(bobj, K_BUF), *t = ST(tobj, K_TEX);
	uint64_t boff = a[0], bpr = a[1], bpi = a[2], w = a[3], h = a[4], nz = a[5] ? a[5] : 1;
	uint32_t slice = (uint32_t)a[6], level = (uint32_t)a[7];
	uint64_t ox = a[8], oy = a[9], oz = a[10];
	if (c == NULL || b == NULL || t == NULL || w == 0 || h == 0 || nz > 64 || !res_gpu(b) || !b->ga || res_stale(b) ||
	    om_tsc(t)) {
		return 0;       /* the tiled scanout copy (tscan.c): a CPU step, which untiles it first */
	}
	uint64_t row = w * om_bpp(t);
	bpr = bpr ? bpr : row;
	bpi = bpi ? bpi : bpr * h;
	if (bpr < row || boff > b->len || (nz - 1) * bpi + (h - 1) * bpr + row > b->len - boff || bpr > 0xffffffffull ||
	    bpi > 0xffffffffull) {
		return 0;
	}
	for (int pass = 0; pass < 2; pass++) {
		uint64_t scratch = 0;
		if (pass == 1 && (!gpu_use(c, to_tex ? bobj : tobj, to_tex ? b : t, to_tex ? tobj : bobj, to_tex ? t : b) ||
		        !gpu_begin(c, nz * OM_B2D_RECT_DW, &scratch))) {
			return 0;
		}
		for (uint64_t z = 0; z < nz; z++) {
			uint32_t img = (uint32_t)(t->type == MTL_TEX_3D ? oz + z : slice), fmt, k;
			struct om_b2d_surf ts, bs;
			if (!tex_surf(t, level, img, &fmt, &k, &ts)) {
				return 0;
			}
			bs.ga = b->ga + boff + z * bpi;
			bs.pitch = (uint32_t)bpr;
			bs.w = (uint32_t)(w * k);
			bs.h = (uint32_t)h;
			bs.array_pitch = (uint32_t)bpi;
			if (!om_b2d_surf_ok(&ts, ox * k, oy, w * k, h) || !om_b2d_surf_ok(&bs, 0, 0, w * k, h)) {
				return 0;
			}
			if (pass == 1) {
				(void)(to_tex ? om_b2d_rect(&c->s, fmt, &bs, 0, 0, &ts, (uint32_t)(ox * k), (uint32_t)oy, (uint32_t)(w * k),
						    (uint32_t)h)
					      : om_b2d_rect(&c->s, fmt, &ts, (uint32_t)(ox * k), (uint32_t)oy, &bs, 0, 0, (uint32_t)(w * k),
						    (uint32_t)h));
			}
		}
		if (pass == 1) {
			gpu_end(c, scratch, to_tex ? "copyFromBuffer:...toTexture:" : "copyFromTexture:...toBuffer:");
		}
	}
	return 1;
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
	uint64_t v[13] = { ssl, slv, so.x, so.y, so.z, sz.w, sz.h, sz.d, dsl, dlv, dor.x, dor.y, dor.z };
	if (gpu_copy_tex(self, src, dst, v)) {
		return;
	}
	struct om_step *st = new_step(run_copy_tex, src, dst);
	if (st) {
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
	uint64_t v[6] = { 0, 0, 0, 0, ~0ull, ~0ull };
	if (gpu_copy_tex_all(self, src, dst, v)) {
		return;
	}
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
	uint64_t v[6] = { ssl, slv, dsl, dlv, nslices, nlevels };
	if (gpu_copy_tex_all(self, src, dst, v)) {
		return;
	}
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
	if (gpu_copy_buf(self, src, dst, so, dof, n)) {
		return;
	}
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
	record_kind(self, st, "fillBuffer:range:value:", REC_FILL);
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
	uint64_t v[12] = { boff, bpr, bpi, sz.w, sz.h, sz.d, slice, level, o.x, o.y, o.z, 1 };
	if (gpu_buf_tex(self, buf, tex, v)) {
		return;
	}
	struct om_step *st = new_step(run_buf_tex, buf, tex);
	if (st) {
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
	uint64_t v[12] = { boff, bpr, bpi, sz.w, sz.h, sz.d, slice, level, o.x, o.y, o.z, 0 };
	if (gpu_buf_tex(self, buf, tex, v)) {
		return;
	}
	struct om_step *st = new_step(run_buf_tex, tex, buf);
	if (st) {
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
	/* the only CPU step left in backboardd's frames (boots 147-162): which textures, to size a GPU
	 * path (docs/60fps-plan.md section 13) */
	static uint32_t g_nmip;
	if (__atomic_fetch_add(&g_nmip, 1, __ATOMIC_RELAXED) < 8) {
		struct line l;
		line_begin(&l);
		put_s(&l, "blit: generateMipmapsForTexture: on the CPU (the first 8 logged): ");
		put_u(&l, t->w);
		put_s(&l, "x");
		put_u(&l, t->ht);
		put_s(&l, " format ");
		put_u(&l, t->fmt);
		put_s(&l, ", ");
		put_u(&l, t->levels);
		put_s(&l, t->surf ? " levels, IOSurface" : " levels");
		line_emit(&l);
	}
	record_kind(self, new_step(run_mipmaps, NULL, tex), "generateMipmapsForTexture:", REC_MIPS);
}

/* ------------------------------------------------------------ registration */

#define ORG "{?=QQQ}"

/*
 * mtl-probe's tiled-render-target timing (docs/60fps-plan.md section 10): -[device
 * oceanSetTiledTarget:] makes a 2D BGRA8 / RGBA8 texture of the driver's own memory (not an IOSurface,
 * one level, its linear pitch and rows already what om_tl_layout gives a tiled image: e.g. 768x1536)
 * a TILE5_3 render target: the draws write it tiled (RB_MRT_BUF_INFO COLOR_TILE_MODE 3, Mesa's
 * fd5_gmem.c emit_mrt for a tiled resource in sysmem), framebuffer fetch reads it tiled. Nothing
 * else understands it: only for the probe, which reads it back through
 * -[blit encoder oceanUntileTexture:toTexture:] (the 2D engine, tiled -> linear bit copy).
 */
static BOOL
dev_oceanSetTiledTarget(id self, SEL _cmd, id tex)
{
	NOTE(self, _cmd);
	struct om_res *r = ST(tex, K_TEX);
	uint32_t pitch = 0, rows = 0, pa = 0;
	if (r == NULL || r != om_root(r) || r->surf || r->levels != 1 || (om_bpp(r) != 4) || !res_gpu(r) || !r->ga ||
	    (r->ga & 4095u) || !om_tl_layout(r->w, r->ht, 4, &pitch, &rows, &pa) || r->level_pitch[0] != pitch ||
	    r->ht != rows) {
		om_log("oceanSetTiledTarget: ", "needs a 2D 4-byte texture of our own, width a multiple of 64, height of 32");
		return NO;
	}
	r->rt_tile = 3;
	return YES;
}

static void
blit_untile(id self, SEL _cmd, id src, id dst)
{
	NOTE(self, _cmd);
	struct om_cb *c = blit_cb(self);
	struct om_res *s = ST(src, K_TEX), *d = ST(dst, K_TEX);
	uint32_t fs, ks, fd, kd;
	struct om_b2d_surf ss, ds;
	uint64_t scratch;
	if (c == NULL || s == NULL || d == NULL || !s->rt_tile || om_bpp(s) != 4 || om_bpp(d) != 4 ||
	    !tex_surf(s, 0, 0, &fs, &ks, &ss) || !tex_surf(d, 0, 0, &fd, &kd, &ds) || d->w < s->w || d->ht < s->ht) {
		om_log("oceanUntileTexture:toTexture: ", "needs a TILE5_3 target and a linear 4-byte texture as large: ignored");
		return;
	}
	uint32_t tmp[64];
	struct om_pm4 probe = { tmp, 0, 64, 0 };
	if (om_b2d_untile_image(&probe, 4, ss.ga, ss.pitch, s->ht, ds.ga, ds.pitch, s->w, s->ht) != 0 ||
	    !gpu_use(c, src, s, dst, d) || !gpu_begin_ts(c, OM_B2D_RECT_DW, &scratch, 0)) {
		cb_fail(c, "oceanUntileTexture:toTexture: the 2D engine cannot do it");
		return;
	}
	om_b2d_tile_regs(&c->s, t2d_mode());
	(void)om_b2d_untile_image(&c->s, 4, ss.ga, ss.pitch, s->ht, ds.ga, ds.pitch, s->w, s->ht);
	gpu_end(c, scratch, "oceanUntileTexture:toTexture:");
}

/* mtl-probe "tiled layout": -[blit encoder oceanTileTexture:toTexture:] linear 4-byte SRC -> the
 * TILE5_3 target DST (-oceanSetTiledTarget:), the 2D engine (as tiled.c's copies) */
static void
blit_tile(id self, SEL _cmd, id src, id dst)
{
	NOTE(self, _cmd);
	struct om_cb *c = blit_cb(self);
	struct om_res *s = ST(src, K_TEX), *d = ST(dst, K_TEX);
	uint32_t fs, ks, fd, kd;
	struct om_b2d_surf ss, ds;
	uint64_t scratch;
	if (c == NULL || s == NULL || d == NULL || !d->rt_tile || s->rt_tile || om_bpp(s) != 4 || om_bpp(d) != 4 ||
	    !tex_surf(s, 0, 0, &fs, &ks, &ss) || !tex_surf(d, 0, 0, &fd, &kd, &ds) || s->w < d->w || s->ht < d->ht) {
		om_log("oceanTileTexture:toTexture: ", "needs a linear 4-byte texture and a TILE5_3 target no larger: ignored");
		return;
	}
	uint32_t tmp[64];
	struct om_pm4 probe = { tmp, 0, 64, 0 };
	if (om_b2d_tile_image(&probe, 4, ss.ga, ss.pitch, ds.ga, ds.pitch, d->ht, d->w, d->ht) != 0 ||
	    !gpu_use(c, src, s, dst, d) || !gpu_begin_ts(c, OM_B2D_RECT_DW, &scratch, 0)) {
		cb_fail(c, "oceanTileTexture:toTexture: the 2D engine cannot do it");
		return;
	}
	om_b2d_tile_regs(&c->s, t2d_mode());
	(void)om_b2d_tile_image(&c->s, 4, ss.ga, ss.pitch, ds.ga, ds.pitch, d->ht, d->w, d->ht);
	gpu_end(c, scratch, "oceanTileTexture:toTexture:");
}

int
om_blit_init(Class dev)
{
	int ok = 1;
	ok &= om_add(dev, "oceanSetTiledTarget:", (void *)dev_oceanSetTiledTarget, "B24@0:8@16");
	ok &= om_add(dev, "oceanSetTile2DMode:", (void *)dev_oceanSetTile2DMode, "v20@0:8i16");
	ok &= om_add(dev, "oceanSetTiledRTMode:", (void *)dev_oceanSetTiledRTMode, "v20@0:8i16");
	(void)t2d_mode();       /* OCEANMETAL_TILE_2D_MODE read (and the draws' register set) at start */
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
	ok &= om_add(c, "oceanUntileTexture:toTexture:", (void *)blit_untile, "v32@0:8@16@24");
	ok &= om_add(c, "oceanTileTexture:toTexture:", (void *)blit_tile, "v32@0:8@16@24");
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
