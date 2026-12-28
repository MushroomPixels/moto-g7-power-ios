/* SPDX-License-Identifier: MIT */
/*
 * gmem.c - GMEM (tiled) render passes on the A5xx, see gmem.h and docs/metal-gmem.md.
 *
 * Ported from Mesa's freedreno gallium driver (MIT; Copyright Rob Clark and the Mesa
 * contributors):
 *   freedreno_gmem.c   calc_nbins, layout_gmem, div_align, the tile order of gmem_stateobj_init
 *                      and get_gmem_key's alignment of the area (gmem_align_w/h 64 x 32 on a5xx)
 *   a5xx/fd5_gmem.c    emit_mrt, emit_zs (no depth buffer), emit_msaa, fd5_emit_tile_init,
 *                      fd5_emit_tile_prep, fd5_emit_tile_mem2gmem / emit_mem2gmem_surf,
 *                      fd5_emit_tile_renderprep, fd5_emit_tile_gmem2mem / emit_gmem2mem_surf,
 *                      fd5_emit_tile_fini
 *   a5xx/fd5_emit.h    fd5_ccu_cntl_gmem (A506: full colour/depth cache, one SP core),
 *                      fd5_set_render_mode, fd5_emit_blit, fd5_cache_flush, fd5_emit_lrz_flush
 *   a5xx/fd5_draw.c    fd5_clear (the colour fast clear, fd5_emit_render_cntl for a blit)
 *   freedreno_dev_info.py  A5xxGPUInfo: tile_align 64 x 32, tile_max 1024 x 1024
 * What differs: no hardware binning pass (every bin runs every draw; Mesa's use_hw_binning is
 * an optimisation for many-primitive draws, CoreAnimation's are quads), one colour buffer, and
 * framebuffer fetch: a segment starting with a draw that reads the render target is preceded by
 * a resolve of the bin (the draw reads memory, which then holds what GMEM holds for every pixel
 * of the bin; its fragments are clipped to the bin).
 *
 * Every REG5_* / F5_* / A5E_* name below is checked against a5xx.xml when gmem_regs.h is
 * generated (tools/metalsh/gen-a5xx-regs.py scans this file).
 */
#include "gmem.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "gmem_regs.h"

/* ------------------------------------------------------------------ ring (as ocean_a5xx_emit.c) */

static void
fail(struct oa5_ring *r, const char *fmt, ...)
{
   if (r->error)
      return;
   r->error = 1;
   va_list ap;
   va_start(ap, fmt);
   vsnprintf(r->msg, sizeof(r->msg), fmt, ap);
   va_end(ap);
}

static void
out(struct oa5_ring *r, uint32_t v)
{
   if (r->n >= r->cap) {
      fail(r, "command buffer full (%u dwords)", r->cap);
      return;
   }
   r->dw[r->n++] = v;
}

static uint32_t
parity(uint32_t v)
{
   v ^= v >> 16;
   v ^= v >> 8;
   v ^= v >> 4;
   return (0x9669 >> (v & 0xf)) & 1;
}

static void
pkt4(struct oa5_ring *r, uint32_t reg, uint32_t n)
{
   out(r, 0x40000000u | n | parity(n) << 7 | (reg & 0x3ffff) << 8 | parity(reg) << 27);
}

static uint32_t
pkt7_hdr(uint32_t op, uint32_t n)
{
   return 0x70000000u | n | parity(n) << 15 | (op & 0x7f) << 16 | parity(op) << 23;
}

static void
pkt7(struct oa5_ring *r, uint32_t op, uint32_t n)
{
   out(r, pkt7_hdr(op, n));
}

static void
reg1(struct oa5_ring *r, uint32_t regoff, uint32_t v)
{
   pkt4(r, regoff, 1);
   out(r, v);
}

static void
reg(struct oa5_ring *r, uint32_t regoff, unsigned n, ...)
{
   pkt4(r, regoff, n);
   va_list ap;
   va_start(ap, n);
   for (unsigned i = 0; i < n; i++)
      out(r, va_arg(ap, uint32_t));
   va_end(ap);
}

static void
addr64(struct oa5_ring *r, uint64_t a)
{
   out(r, (uint32_t)a);
   out(r, (uint32_t)(a >> 32));
}

static void
wfi(struct oa5_ring *r)
{
   pkt7(r, A5E_CP_WAIT_FOR_IDLE, 0);
}

static uint64_t
ga_of(struct oa5_addr a)
{
   return a.bo == OA5_NO_BO ? 0 : a.offset;    /* render.c's addresses: bo 0, the GPU address as offset */
}

uint32_t
om_gm_nop(uint32_t n)
{
   return pkt7_hdr(A5E_CP_NOP, n & OM_GM_NOP_MAX);
}

/* ------------------------------------------------------------------ layout (freedreno_gmem.c) */

#define GM_ALIGN_W 64u  /* A5xxGPUInfo gmem_align_w / tile_align_w */
#define GM_ALIGN_H 32u
#define GM_MAX_W 1024u
#define GM_MAX_H 1024u

static uint32_t
div_align(uint32_t num, uint32_t denom, uint32_t al)
{
   uint32_t v = (num + denom - 1) / denom;
   return (v + al - 1) / al * al;
}

/* layout_gmem: one colour buffer at GMEM offset 0 (cbuf_base[0] = align(0, page) = 0) */
static int
layout_gmem(const struct om_gm_layout *key, uint32_t nbins_x, uint32_t nbins_y, uint32_t gmem_bytes,
            struct om_gm_layout *l)
{
   if (nbins_x == 0 || nbins_y == 0)
      return 0;
   uint32_t bin_w = div_align(key->width, nbins_x, GM_ALIGN_W);
   uint32_t bin_h = div_align(key->height, nbins_y, GM_ALIGN_H);
   if (bin_w > GM_MAX_W || bin_h > GM_MAX_H)
      return 0;
   l->bin_w = bin_w;
   l->bin_h = bin_h;
   l->nbins_x = (key->width + bin_w - 1) / bin_w;
   l->nbins_y = (key->height + bin_h - 1) / bin_h;
   return (uint64_t)key->cpp * bin_w * bin_h <= gmem_bytes;
}

int
om_gm_layout(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1, uint32_t cpp, uint32_t gmem_bytes,
             struct om_gm_layout *l)
{
   memset(l, 0, sizeof(*l));
   if (cpp == 0 || cpp > 16 || x1 <= x0 || y1 <= y0 || gmem_bytes < GM_ALIGN_W * GM_ALIGN_H * cpp)
      return -1;
   /* get_gmem_key: the area rounded down to the alignment */
   struct om_gm_layout key = { x0 & ~(GM_ALIGN_W - 1), y0 & ~(GM_ALIGN_H - 1), 0, 0, 0, 0, 0, 0, cpp };
   key.width = x1 - key.minx;
   key.height = y1 - key.miny;
   *l = key;
   /* calc_nbins */
   uint32_t nbins_x = 1, nbins_y = 1;
   while (div_align(key.width, nbins_x, GM_ALIGN_W) > GM_MAX_W)
      nbins_x++;
   while (div_align(key.height, nbins_y, GM_ALIGN_H) > GM_MAX_H)
      nbins_y++;
   while (!layout_gmem(&key, nbins_x, nbins_y, gmem_bytes, l)) {
      if (nbins_y > nbins_x)
         nbins_x++;
      else
         nbins_y++;
      if (nbins_x > 4096 || nbins_y > 4096)
         return -1;
   }
   struct om_gm_layout t = *l;
   if ((nbins_x - 1) * (nbins_y + 1) < nbins_x * nbins_y && layout_gmem(&key, nbins_x - 1, nbins_y + 1, gmem_bytes, &t)) {
      nbins_x--;
      nbins_y++;
   } else if ((nbins_x + 1) * (nbins_y - 1) < nbins_x * nbins_y &&
              layout_gmem(&key, nbins_x + 1, nbins_y - 1, gmem_bytes, &t)) {
      nbins_x++;
      nbins_y--;
   }
   return layout_gmem(&key, nbins_x, nbins_y, gmem_bytes, l) ? 0 : -1;
}

/* ------------------------------------------------------------------ clear value (fd5_clear) */

static uint32_t
unorm8(double v)
{
   if (!(v > 0.0))      /* also NaN */
      return 0;
   if (v >= 1.0)
      return 255;
   return (uint32_t)(v * 255.0 + 0.5);
}

/* f32 -> f16, round to nearest even (util_float_to_half), no denormals below 2^-14 kept */
static uint32_t
half(double d)
{
   float f = (float)d;
   uint32_t x;
   memcpy(&x, &f, 4);
   uint32_t sign = (x >> 16) & 0x8000u;
   uint32_t ex = (x >> 23) & 0xffu, m = x & 0x7fffffu;
   if (ex == 0xff)
      return sign | 0x7c00u | (m ? 0x200u : 0);
   int e = (int)ex - 127 + 15;
   if (e >= 31)
      return sign | 0x7c00u;
   if (e <= 0) {
      if (e < -10)
         return sign;
      m |= 0x800000u;
      uint32_t shift = (uint32_t)(14 - e);
      uint32_t h = m >> shift, rem = m & ((1u << shift) - 1u), mid = 1u << (shift - 1);
      if (rem > mid || (rem == mid && (h & 1u)))
         h++;
      return sign | h;
   }
   uint32_t h = (uint32_t)e << 10 | m >> 13, rem = m & 0x1fffu;
   if (rem > 0x1000u || (rem == 0x1000u && (h & 1u)))
      h++;
   return sign | h;
}

int
om_gm_clear_value(uint32_t fmt, const double c[4], uint32_t dw[4])
{
   memset(dw, 0, 16);
   switch (fmt) {
   case 70: /* RGBA8Unorm: RB5_R8G8B8A8_UNORM, swap WZYX */
   case 80: /* BGRA8Unorm: RB5_R8G8B8A8_UNORM, swap WXYZ; fd5_clear swaps the colour for the
             * swap, util_pack_color packs B8G8R8A8: R lands in the low byte either way */
      dw[0] = unorm8(c[0]) | unorm8(c[1]) << 8 | unorm8(c[2]) << 16 | unorm8(c[3]) << 24;
      return 0;
   case 115: /* RGBA16Float: RB5_R16G16B16A16_FLOAT */
      dw[0] = half(c[0]) | half(c[1]) << 16;
      dw[1] = half(c[2]) | half(c[3]) << 16;
      return 0;
   default:
      return -1;
   }
}

/* ------------------------------------------------------------------ pieces of fd5_gmem.c */

static void
lrz_flush(struct oa5_ring *r)
{
   reg1(r, REG5_GRAS_LRZ_CNTL, F5_GRAS_LRZ_CNTL_ENABLE(1));
   pkt7(r, A5E_CP_EVENT_WRITE, 1);
   out(r, A5E_LRZ_FLUSH_INVALIDATE);
   reg1(r, REG5_GRAS_LRZ_CNTL, 0);
}

/* fd5_event_write(..., timestamp) into the scratch */
static void
event_ts(struct oa5_ring *r, uint32_t evt, uint64_t scratch)
{
   pkt7(r, A5E_CP_EVENT_WRITE, 4);
   out(r, evt | (1u << 30));      /* CP_EVENT_WRITE_0: EVENT, TIMESTAMP */
   addr64(r, scratch);
   out(r, 0);
}

/* fd5_set_render_mode (no markers) */
static void
render_mode(struct oa5_ring *r, uint32_t mode)
{
   pkt7(r, A5E_CP_SET_RENDER_MODE, 5);
   out(r, F5_CP_SET_RENDER_MODE_0_MODE(mode));
   out(r, 0);
   out(r, 0);
   out(r, mode == A5E_GMEM ? F5_CP_SET_RENDER_MODE_3_GMEM_ENABLE(1) : 0);
   out(r, 0);
}

static void
emit_zs_none(struct oa5_ring *r)
{
   pkt4(r, REG5_RB_DEPTH_BUFFER_INFO, 5);
   out(r, F5_RB_DEPTH_BUFFER_INFO_DEPTH_FORMAT(A5E_DEPTH5_NONE));
   out(r, 0), out(r, 0), out(r, 0), out(r, 0);
   reg1(r, REG5_GRAS_SU_DEPTH_BUFFER_INFO, F5_GRAS_SU_DEPTH_BUFFER_INFO_DEPTH_FORMAT(A5E_DEPTH5_NONE));
   pkt4(r, REG5_RB_DEPTH_FLAG_BUFFER_BASE, 3);
   out(r, 0), out(r, 0), out(r, 0);
   reg1(r, REG5_RB_STENCIL_INFO, 0);
}

/* emit_mrt: GMEM (bin pitch, offset 0, TILE5_2) or memory (the target's pitch and address) */
static void
emit_mrt(struct oa5_ring *r, const struct om_gm_pass *p, const struct om_gm_layout *l, const struct oa5_color_fmt *cf)
{
   const struct oa5_surface *s = &p->fb.cbuf[0];
   for (unsigned i = 0; i < 8; i++) {
      uint32_t tile = l ? A5E_TILE5_2 : A5E_TILE5_LINEAR;
      uint32_t format = 0, swap = A5E_WZYX, srgb = 0, stride = 0, size = 0;
      uint64_t base = 0;
      if (i == 0) {
         format = cf->rb;
         swap = cf->swap;
         srgb = cf->srgb;
         if (l) {
            stride = l->bin_w * l->cpp;
            size = stride * l->bin_h;
            base = 0;   /* gmem->cbuf_base[0] */
         } else {
            stride = s->pitch;
            size = s->layer_size ? s->layer_size : s->pitch * s->height;
            base = ga_of(s->base);
         }
      }
      pkt4(r, REG5_RB_MRT_BUF_INFO(i), 5);
      out(r, F5_RB_MRT_BUF_INFO_COLOR_FORMAT(format) | F5_RB_MRT_BUF_INFO_COLOR_TILE_MODE(tile) |
                F5_RB_MRT_BUF_INFO_COLOR_SWAP(swap) | (l ? 0x800u : 0) | /* Mesa: "XXX 0x1000 for RECTLIST clear" */
                F5_RB_MRT_BUF_INFO_COLOR_SRGB(srgb));
      out(r, F5_RB_MRT_PITCH(stride));
      out(r, F5_RB_MRT_ARRAY_PITCH(size));
      addr64(r, base);
      reg1(r, REG5_SP_FS_MRT_REG(i), F5_SP_FS_MRT_REG_COLOR_FORMAT(format) | F5_SP_FS_MRT_REG_COLOR_SRGB(srgb));
      pkt4(r, REG5_RB_MRT_FLAG_BUFFER_ADDR(i), 4);
      out(r, 0), out(r, 0), out(r, 0), out(r, 0);
   }
}

static void
emit_msaa(struct oa5_ring *r)
{
   pkt4(r, REG5_TPL1_TP_RAS_MSAA_CNTL, 2);
   out(r, F5_TPL1_TP_RAS_MSAA_CNTL_SAMPLES(A5E_MSAA_ONE));
   out(r, F5_TPL1_TP_DEST_MSAA_CNTL_SAMPLES(A5E_MSAA_ONE) | F5_TPL1_TP_DEST_MSAA_CNTL_MSAA_DISABLE(1));
   pkt4(r, REG5_RB_RAS_MSAA_CNTL, 2);
   out(r, F5_RB_RAS_MSAA_CNTL_SAMPLES(A5E_MSAA_ONE));
   out(r, F5_RB_DEST_MSAA_CNTL_SAMPLES(A5E_MSAA_ONE) | F5_RB_DEST_MSAA_CNTL_MSAA_DISABLE(1));
   pkt4(r, REG5_GRAS_SC_RAS_MSAA_CNTL, 2);
   out(r, F5_GRAS_SC_RAS_MSAA_CNTL_SAMPLES(A5E_MSAA_ONE));
   out(r, F5_GRAS_SC_DEST_MSAA_CNTL_SAMPLES(A5E_MSAA_ONE) | F5_GRAS_SC_DEST_MSAA_CNTL_MSAA_DISABLE(1));
}

/* fd5_emit_blit */
static void
blit(struct oa5_ring *r, uint64_t scratch)
{
   event_ts(r, A5E_CCU_RESOLVE, scratch);
}

/* emit_gmem2mem_surf: the bin (RB_RESOLVE_CNTL_1/2) from GMEM into the target */
static void
gmem2mem(struct oa5_ring *r, const struct om_gm_pass *p, uint64_t scratch)
{
   const struct oa5_surface *s = &p->fb.cbuf[0];
   pkt4(r, REG5_RB_BLIT_FLAG_DST, 4);
   out(r, 0), out(r, 0), out(r, 0), out(r, 0);
   pkt4(r, REG5_RB_RESOLVE_CNTL_3, 5);
   out(r, 0x00000004);  /* gmem->mem without flag buffer, linear (not TILED) */
   addr64(r, ga_of(s->base));
   out(r, F5_RB_BLIT_DST_PITCH(s->pitch));
   out(r, F5_RB_BLIT_DST_ARRAY_PITCH(s->layer_size ? s->layer_size : s->pitch * s->height));
   reg1(r, REG5_RB_BLIT_CNTL, F5_RB_BLIT_CNTL_BUF(A5E_BLIT_MRT0));
   reg1(r, REG5_RB_CLEAR_CNTL, 0);
   blit(r, scratch);
}

static void
tile_prep(struct oa5_ring *r, uint32_t x1, uint32_t y1, uint32_t x2, uint32_t y2)
{
   pkt4(r, REG5_GRAS_SC_WINDOW_SCISSOR_TL, 2);
   out(r, F5_GRAS_SC_WINDOW_SCISSOR_TL_X(x1) | F5_GRAS_SC_WINDOW_SCISSOR_TL_Y(y1));
   out(r, F5_GRAS_SC_WINDOW_SCISSOR_BR_X(x2) | F5_GRAS_SC_WINDOW_SCISSOR_BR_Y(y2));
   pkt4(r, REG5_RB_RESOLVE_CNTL_1, 2);
   out(r, F5_RB_RESOLVE_CNTL_1_X(x1) | F5_RB_RESOLVE_CNTL_1_Y(y1));
   out(r, F5_RB_RESOLVE_CNTL_2_X(x2) | F5_RB_RESOLVE_CNTL_2_Y(y2));
   pkt7(r, A5E_CP_SET_VISIBILITY_OVERRIDE, 1);
   out(r, 1);
   reg1(r, REG5_RB_WINDOW_OFFSET, F5_RB_WINDOW_OFFSET_X(x1) | F5_RB_WINDOW_OFFSET_Y(y1));
}

static void
ib2(struct oa5_ring *r, const struct om_gm_seg *s)
{
   pkt7(r, A5E_CP_INDIRECT_BUFFER, 3);
   addr64(r, s->ga);
   out(r, F5_CP_INDIRECT_BUFFER_2_IB_SIZE(s->ndw));
}

static int
check_pass(struct oa5_ring *r, const struct om_gm_pass *p, struct oa5_color_fmt *cf)
{
   if (p->fb.nr_cbufs != 1 || oa5_color_format(p->fb.cbuf[0].pixel_format, cf) != 0) {
      fail(r, "gmem: one colour attachment of a supported format");
      return -1;
   }
   if (p->nseg > OM_GM_MAXSEG) {
      fail(r, "gmem: %u segments", p->nseg);
      return -1;
   }
   for (uint32_t i = 0; i < p->nseg; i++) {
      if (p->seg[i].ndw == 0 || p->seg[i].ndw > 0xfffffu || !p->seg[i].ga || (p->seg[i].ga & 3)) {
         fail(r, "gmem: segment %u (%u dwords)", i, p->seg[i].ndw);
         return -1;
      }
   }
   return 0;
}

/* ------------------------------------------------------------------ the pass */

int
om_gm_emit(struct oa5_ring *r, const struct om_gm_pass *p, const struct om_gm_layout *l)
{
   struct oa5_color_fmt cf;
   if (check_pass(r, p, &cf) != 0)
      return -1;
   if (l->cpp != cf.cpp || !l->nbins_x || !l->nbins_y || l->minx + l->width > p->fb.width ||
       l->miny + l->height > p->fb.height) {
      fail(r, "gmem: layout does not match the target");
      return -1;
   }
   uint64_t scratch = ga_of(p->scratch);
   /* fd5_emit_tile_init (no prologue, no hardware binning) */
   oa5_emit_restore(r);
   lrz_flush(r);
   reg1(r, REG5_GRAS_CL_CNTL, 0x00000080);
   pkt7(r, A5E_CP_SKIP_IB2_ENABLE_GLOBAL, 1);
   out(r, 0);
   reg1(r, REG5_PC_POWER_CNTL, 0);     /* num_sp_cores - 1 */
   reg1(r, REG5_VFD_POWER_CNTL, 0);
   wfi(r);
   /* fd5_ccu_cntl_gmem: A506 full size caches, offsets for one SP core */
   reg1(r, REG5_RB_CCU_CNTL, F5_RB_CCU_CNTL_DEPTH_CACHE_SIZE(A5E_CCU_CACHE_SIZE_FULL) |
                                F5_RB_CCU_CNTL_DEPTH_OFFSET(1024 - 16) |
                                F5_RB_CCU_CNTL_COLOR_CACHE_SIZE(A5E_CCU_CACHE_SIZE_FULL) |
                                F5_RB_CCU_CNTL_COLOR_OFFSET(1024 - 8));
   emit_zs_none(r);
   emit_mrt(r, p, l, &cf);
   reg1(r, REG5_VPC_SO_OVERRIDE, 0);
   render_mode(r, A5E_GMEM);

   for (uint32_t by = 0; by < l->nbins_y; by++) {
      uint32_t y1 = l->miny + by * l->bin_h;
      uint32_t bh = l->miny + l->height - y1 < l->bin_h ? l->miny + l->height - y1 : l->bin_h;
      for (uint32_t bx = 0; bx < l->nbins_x; bx++) {
         uint32_t x1 = l->minx + bx * l->bin_w;
         uint32_t bw = l->minx + l->width - x1 < l->bin_w ? l->minx + l->width - x1 : l->bin_w;
         uint32_t x2 = x1 + bw - 1, y2 = y1 + bh - 1;
         tile_prep(r, x1, y1, x2, y2);
         /* fd5_emit_tile_mem2gmem: the memory MRT state, then the restore when loading */
         emit_mrt(r, p, NULL, &cf);
         reg1(r, REG5_RB_CNTL, F5_RB_CNTL_WIDTH(l->bin_w) | F5_RB_CNTL_HEIGHT(l->bin_h) | F5_RB_CNTL_BYPASS(1));
         emit_msaa(r);
         if (p->load == OM_GM_LOAD) {
            uint32_t stride = l->bin_w * l->cpp;
            pkt4(r, REG5_RB_BLIT_FLAG_DST, 4);
            out(r, 0), out(r, 0), out(r, 0), out(r, 0);
            pkt4(r, REG5_RB_RESOLVE_CNTL_3, 5);
            out(r, 0);          /* mem->gmem */
            out(r, 0);          /* RB_BLIT_DST: gmem->cbuf_base[0] */
            out(r, 0);
            out(r, F5_RB_BLIT_DST_PITCH(stride));
            out(r, F5_RB_BLIT_DST_ARRAY_PITCH(stride * l->bin_h));
            reg1(r, REG5_RB_BLIT_CNTL, F5_RB_BLIT_CNTL_BUF(A5E_BLIT_MRT0));
            blit(r, scratch);
         }
         /* fd5_emit_tile_renderprep */
         reg1(r, REG5_RB_CNTL, F5_RB_CNTL_WIDTH(l->bin_w) | F5_RB_CNTL_HEIGHT(l->bin_h));
         emit_zs_none(r);
         emit_mrt(r, p, l, &cf);
         emit_msaa(r);
         if (p->load == OM_GM_CLEAR) {
            /* fd5_clear: fd5_emit_render_cntl(blit), the fast clear of MRT0, fast clear off */
            reg1(r, REG5_RB_RENDER_CNTL, 0);
            reg1(r, REG5_GRAS_SC_CNTL, 0x00000008);
            reg1(r, REG5_RB_BLIT_CNTL, F5_RB_BLIT_CNTL_BUF(A5E_BLIT_MRT0));
            reg1(r, REG5_RB_CLEAR_CNTL, F5_RB_CLEAR_CNTL_FAST_CLEAR(1) | F5_RB_CLEAR_CNTL_MASK(0xf));
            pkt4(r, REG5_RB_CLEAR_COLOR_DW0, 4);
            for (int k = 0; k < 4; k++)
               out(r, p->clear[k]);
            blit(r, scratch);
            reg1(r, REG5_RB_CLEAR_CNTL, 0);
         }
         /* the draws (Mesa: the IB to the draw ring) */
         for (uint32_t i = 0; i < p->nseg; i++) {
            if (p->seg[i].fetch) {
               /* framebuffer fetch reads memory: the bin's pixels there first */
               gmem2mem(r, p, scratch);
               event_ts(r, A5E_PC_CCU_FLUSH_COLOR_TS, scratch);
               wfi(r);
            }
            ib2(r, &p->seg[i]);
         }
         /* fd5_emit_tile_gmem2mem */
         gmem2mem(r, p, scratch);
      }
   }
   /* fd5_emit_tile_fini */
   pkt7(r, A5E_CP_SKIP_IB2_ENABLE_GLOBAL, 1);
   out(r, 0);
   lrz_flush(r);
   reg(r, REG5_UCHE_CACHE_INVALIDATE_MIN, 5, 0, 0, 0, 0, 0x12);  /* fd5_cache_flush */
   wfi(r);
   render_mode(r, A5E_BYPASS);
   /* as every sysmem pass ends (oa5_emit_sysmem_fini): the colour / depth caches flushed */
   oa5_emit_sysmem_fini(r, p->scratch);
   return r->error ? -1 : 0;
}

int
om_gm_emit_sysmem(struct oa5_ring *r, const struct om_gm_pass *p)
{
   return om_gm_emit_sysmem_rows(r, p, 0, p->fb.height);
}

int
om_gm_emit_sysmem_rows(struct oa5_ring *r, const struct om_gm_pass *p, uint32_t y0, uint32_t y1)
{
   struct oa5_color_fmt cf;
   if (check_pass(r, p, &cf) != 0)
      return -1;
   if (y0 >= y1 || y1 > p->fb.height) {
      fail(r, "gmem: sysmem rows [%u, %u)", y0, y1);
      return -1;
   }
   oa5_emit_restore(r);
   oa5_emit_sysmem_prep(r, &p->fb);
   if (y0 != 0 || y1 != p->fb.height) {
      /* only these rows: the window scissor (bypass mode generates no pixel outside it) */
      pkt4(r, REG5_GRAS_SC_WINDOW_SCISSOR_TL, 2);
      out(r, F5_GRAS_SC_WINDOW_SCISSOR_TL_X(0) | F5_GRAS_SC_WINDOW_SCISSOR_TL_Y(y0));
      out(r, F5_GRAS_SC_WINDOW_SCISSOR_BR_X(p->fb.width - 1) | F5_GRAS_SC_WINDOW_SCISSOR_BR_Y(y1 - 1));
   }
   for (uint32_t i = 0; i < p->nseg; i++)
      ib2(r, &p->seg[i]);
   oa5_emit_sysmem_fini(r, p->scratch);
   return r->error ? -1 : 0;
}

uint32_t
om_gm_emit_size(const struct om_gm_pass *p, const struct om_gm_layout *l)
{
   /* restore + prep + fini of the sysmem form: < 400; per bin: prep 12, two MRT states 208, two
    * MSAA 18, RB_CNTL 4, zs 13, restore 21, clear 24, resolve 22, per segment 4 + a fetch
    * segment's resolve 30 */
   uint32_t fetch = 0;
   for (uint32_t i = 0; i < p->nseg; i++)
      fetch += p->seg[i].fetch != 0;
   uint32_t bins = l ? l->nbins_x * l->nbins_y : 0;
   return 600u + 4u * p->nseg + bins * (340u + 4u * p->nseg + 32u * fetch);
}
