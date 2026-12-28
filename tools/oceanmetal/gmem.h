/* SPDX-License-Identifier: MIT */
/*
 * gmem.h - GMEM (tiled, "binned") render passes on the A5xx: the bin layout and the PM4 that
 * runs a render pass's recorded draws once per bin out of the GPU's on-chip GMEM, instead of
 * blending every pixel in DRAM (sysmem / bypass). docs/metal-gmem.md.
 *
 * The draws themselves are recorded once (render.c: oa5 draw state + draw, no sysmem prep, no
 * CCU flush) into stream segments that the CP skips (CP_NOP); this emitter calls them per bin
 * as IB2s (CP_INDIRECT_BUFFER), as Mesa's freedreno runs its draw ring per tile.
 */
#ifndef OM_GMEM_H
#define OM_GMEM_H

#include <stdint.h>

#include "ocean_a5xx_emit.h"

#define OM_GM_MAXSEG    128u    /* draw segments per pass (objects.c: the recording ends early beyond it) */
#define OM_GM_NOP_MAX   0x3fffu /* a CP_NOP's payload: at most 16383 dwords */

enum { OM_GM_DONTCARE = 0, OM_GM_LOAD = 1, OM_GM_CLEAR = 2 };   /* MTLLoadAction */

/* freedreno_gmem.c calc_nbins / layout_gmem for one colour buffer, no depth: the area
 * (MINX, MINY: aligned down to 64 x 32 by om_gm_layout) cut into NBINS_X x NBINS_Y bins of
 * BIN_W x BIN_H pixels (the last column / row narrower), BIN_W * BIN_H * CPP <= GMEM bytes */
struct om_gm_layout {
	uint32_t minx, miny, width, height;
	uint32_t bin_w, bin_h, nbins_x, nbins_y;
	uint32_t cpp;
};
/* 0, or -1 when no layout fits (cpp 0 or > 16, an empty area, bins over 1024 x 1024) */
int om_gm_layout(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1, uint32_t cpp, uint32_t gmem_bytes,
                 struct om_gm_layout *l);

/* a run of recorded draws: GPU address of its first dword, its length; FETCH: it starts with a
 * draw whose fragment shader reads the render target (framebuffer fetch: the bin is resolved to
 * memory first, so the fetch reads what GMEM holds) */
struct om_gm_seg {
	uint64_t ga;
	uint32_t ndw;
	uint32_t fetch;
};

struct om_gm_pass {
	struct oa5_framebuffer fb;      /* colour attachment 0 in memory (fb.cbuf[0]) */
	int load;                       /* OM_GM_DONTCARE / LOAD / CLEAR */
	uint32_t clear[4];              /* RB_CLEAR_COLOR_DW0..3 for OM_GM_CLEAR (om_gm_clear_value) */
	const struct om_gm_seg *seg;
	uint32_t nseg;
	struct oa5_addr scratch;        /* 16 bytes: the _TS events' timestamps */
};

/* the GMEM fast-clear words of Metal clear colour C for MTLPixelFormat FMT (fd5_clear: the RB's
 * component order, util_pack_color); 0, or -1 for a format the fast clear does not cover here
 * (sRGB, packed and integer formats: the caller clears in memory and loads) */
int om_gm_clear_value(uint32_t fmt, const double c[4], uint32_t dw[4]);

/* The pass in GMEM: fd5_emit_tile_init, then per bin fd5_emit_tile_prep, _mem2gmem (the restore
 * when P->load is LOAD), _renderprep, fd5_clear (CLEAR), the segments (a FETCH one after a
 * gmem2mem of the bin), fd5_emit_tile_gmem2mem; then fd5_emit_tile_fini and the CCU flush every
 * sysmem pass ends with. 0, or -1 with R's message. */
int om_gm_emit(struct oa5_ring *r, const struct om_gm_pass *p, const struct om_gm_layout *l);
/* The same recorded pass in memory: restore, sysmem prep, the segments, the CCU flush (a CLEAR is
 * the caller's, before it). */
int om_gm_emit_sysmem(struct oa5_ring *r, const struct om_gm_pass *p);
/* the sysmem form for rows [Y0, Y1) only (the window scissor): the rows of a loading pass that
 * GMEM leaves out because the restore's 32 x 32 over-fetch would read past the target's memory
 * (fd5_layout.c pads the last level to 32 rows for this; CoreAnimation's surfaces have no spare
 * rows) */
int om_gm_emit_sysmem_rows(struct oa5_ring *r, const struct om_gm_pass *p, uint32_t y0, uint32_t y1);
/* an upper bound of either's dwords (the GMEM one plus a sysmem tail: + om_gm_emit_size(p, NULL)) */
uint32_t om_gm_emit_size(const struct om_gm_pass *p, const struct om_gm_layout *l);

/* CP_NOP header skipping N dwords (N <= OM_GM_NOP_MAX) */
uint32_t om_gm_nop(uint32_t n);

#endif
