/* SPDX-License-Identifier: MIT */
/*
 * sweep-emit.c: lay out, emit and relocate one shader-sweep test with the A5xx
 * state emitter (tools/metalsh/ocean_a5xx_emit.c). See sweep-emit.h.
 *
 * Everything lives in one GPU buffer (buffer id 0 for the emitter). The stream
 * is emitted twice, with the buffer at GPU address 0 and at SE_PROBE_BASE:
 * dwords of the IB and of the descriptor tables that change are addresses
 * (low dword changes by the low half of the base, high dword by the high half),
 * which gives the relocation list for the table contents the emitter writes
 * with absolute addresses; the IB relocations come from the emitter's own list
 * and are checked against the same difference.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ocean_a5xx_emit.h"
#include "sweep-emit.h"

#define SE_PROBE_BASE 0x123400000ull
#define SE_IB_BYTES   0x8000u

static uint64_t g_base;

static uint64_t
iova(void *priv, uint32_t bo)
{
   (void)priv;
   (void)bo;
   return g_base;
}

static uint32_t
align(uint32_t v, uint32_t a)
{
   return (v + a - 1) & ~(a - 1);
}

/* texture rows: Mesa's fd5 linear layout (64 texels, 256 bytes at 4 bytes per texel), as
 * M7's tex test on hardware; s->tex_pitch_align (bytes, a multiple of 64) overrides it */
static uint32_t
tex_pitch(const struct se_scene *s, const struct se_tex *t)
{
   return align(t->w * 4, s->tex_pitch_align ? s->tex_pitch_align : 256);
}

static struct oa5_addr
A(uint64_t off)
{
   return (struct oa5_addr){0, 0, off};
}

static const struct oa5_addr NOADDR = {OA5_NO_BO, 0, 0};

int
se_decode_csamp(uint64_t packed, struct se_samp *o)
{
   /* Layout inferred from the 7 values CoreAnimation uses (docs/metal-shader-sweep.md):
    * bits 0-2/3-5/6-8 s/t/r address (MSL: 0 clamp_to_zero, 1 clamp_to_edge, 2 repeat,
    * 3 mirrored_repeat, 4 clamp_to_border), 9-10 mag, 11-12 min (0 nearest, 1 linear),
    * 13-14 mip (0 none, 1 nearest, 2 linear), 15 coord::pixel, 19-22 max anisotropy (1),
    * high word 0x807bff00 (lod_min 0, lod_max = half 65504). */
   static const uint8_t addr[5] = {4, 0, 2, 3, 5}; /* -> MTLSamplerAddressMode */
   uint32_t lo = (uint32_t)packed, hi = (uint32_t)(packed >> 32);
   memset(o, 0, sizeof(*o));
   if (hi != 0x807bff00u || (lo & ~0x8ffffu) != 0 || !(lo & 0x80000u))
      return -1;
   unsigned a[3] = {lo & 7, (lo >> 3) & 7, (lo >> 6) & 7};
   for (int i = 0; i < 3; i++)
      if (a[i] > 4)
         return -1;
   unsigned mag = (lo >> 9) & 3, min = (lo >> 11) & 3, mip = (lo >> 13) & 3;
   if (mag > 1 || min > 1 || mip > 2)
      return -1;
   o->bound = 1;
   o->s = addr[a[0]], o->t = addr[a[1]], o->r = addr[a[2]];
   o->magf = (uint8_t)mag, o->minf = (uint8_t)min, o->mipf = (uint8_t)mip;
   o->unnorm = (lo >> 15) & 1;
   return 0;
}

static void
to_oa5_samp(const struct se_samp *s, struct oa5_sampler *d)
{
   memset(d, 0, sizeof(*d));
   d->min_filter = s->minf, d->mag_filter = s->magf, d->mip_filter = s->mipf;
   d->s = s->s, d->t = s->t, d->r = s->r;
   d->max_anisotropy = 1;
   d->unnormalized = s->unnorm;
   d->lod_min = 0.0f;
   d->lod_max = 1000.0f;
}

struct layout {
   uint32_t vs_code, fs_code, scratch, vbuf, buf[2][31], tex[2][31], table[2], table_size[2], border, rt[SE_MAXRT];
   uint32_t pitch, data_end, size;
};

#define FAIL(...) do { snprintf(o->msg, sizeof(o->msg), __VA_ARGS__); return -1; } while (0)

static int
emit_once(const struct osc_file *f, const struct se_scene *s, const struct layout *L, const struct oa5_pipeline *p,
          uint8_t *mem, uint64_t base, uint32_t *dw, uint32_t cap, struct oa5_reloc *rel, uint32_t relcap,
          struct oa5_ring *r, struct se_out *o)
{
   (void)f;
   static struct oa5_texture tex[2][31];
   static struct oa5_sampler smp[2][16], csmp[2][16];
   struct oa5_framebuffer fb;
   memset(&fb, 0, sizeof(fb));
   fb.width = s->W, fb.height = s->H, fb.nr_cbufs = s->nrt;
   for (unsigned i = 0; i < s->nrt; i++)
      fb.cbuf[i] = (struct oa5_surface){70, s->W, s->H, L->pitch, L->pitch * s->H, A(L->rt[i]), 0};
   struct oa5_draw_state ds;
   memset(&ds, 0, sizeof(ds));
   oa5_viewport_from_metal(&ds, s->vp[0], s->vp[1], s->vp[2], s->vp[3], s->vp[4], s->vp[5]);
   ds.provoking_first = true; /* Metal: the first vertex provokes flat varyings */
   for (int i = 0; i < 31; i++) {
      ds.vs.buffers[i].gpu = ds.fs.buffers[i].gpu = ds.vertex_buffers[i].gpu = NOADDR;
   }
   if (s->vbuf_size)
      ds.vertex_buffers[30] = (struct oa5_buffer){A(L->vbuf), NULL, s->vbuf_size};
   for (int st = 0; st < 2; st++) {
      struct oa5_stage_bindings *b = st ? &ds.fs : &ds.vs;
      const struct se_stage *ss = &s->st[st];
      for (int i = 0; i < 31; i++) {
         if (ss->buf[i].bound)
            b->buffers[i] = (struct oa5_buffer){A(L->buf[st][i]), ss->buf[i].data, ss->buf[i].size};
         if (ss->tex[i].bound) {
            const struct se_tex *t = &ss->tex[i];
            uint32_t pitch = tex_pitch(s, t);
            tex[st][i] = (struct oa5_texture){t->fmt, 2, t->w, t->h, 1, 1, pitch, pitch * t->h, 0, A(L->tex[st][i]), 0};
            b->textures[i] = &tex[st][i];
         }
      }
      for (int i = 0; i < 16; i++)
         if (ss->smp[i].bound) {
            to_oa5_samp(&ss->smp[i], &smp[st][i]);
            b->samplers[i] = &smp[st][i];
         }
      const struct oa5_shader *sh = st ? &p->fs : &p->vs;
      unsigned ncs;
      const struct osc_const_sampler *cs = osc_const_samplers(sh->f, sh->e, &ncs);
      for (unsigned k = 0; k < ncs; k++) {
         struct se_samp d;
         unsigned slot = k;
         if (cs[k].hw_index >= 16 || k >= 16)
            FAIL("constexpr sampler at s#%u", cs[k].hw_index);
         if (se_decode_csamp(cs[k].packed_state, &d))
            FAIL("constexpr sampler state %#llx not decoded", (unsigned long long)cs[k].packed_state);
         to_oa5_samp(&d, &csmp[st][slot]);
         b->const_samplers[slot] = &csmp[st][slot];
      }
      if (L->table_size[st])
         b->tex_table = (struct oa5_mem){mem + L->table[st], A(L->table[st]), L->table_size[st]};
   }
   ds.border = (struct oa5_mem){mem + L->border, A(L->border), 32 * 0x80};

   g_base = base;
   oa5_ring_init(r, dw, cap, rel, relcap);
   r->iova = iova;
   r->markers = true;
   oa5_emit_restore(r);
   oa5_emit_sysmem_prep(r, &fb);
   if (p->fs.e->flags & OSC_F_FB_FETCH)
      oa5_emit_fb_read_barrier(r, A(L->scratch));
   oa5_emit_draw_state(r, &fb, p, &ds);
   struct oa5_draw d = {3, 0, s->nvert, 1, 0, 0, {OA5_NO_BO, 0, 0}, 0, 0};
   oa5_emit_draw(r, p, &d);
   oa5_emit_sysmem_fini(r, A(L->scratch));
   if (r->error)
      FAIL("emit: %s", r->msg);
   return 0;
}

int
se_build(const void *cache, size_t cache_len, const struct se_scene *s, struct se_out *o)
{
   struct osc_file f;
   o->msg[0] = 0;
   o->nrel = 0;
   o->patched_vertex_id = 0;
   /* private, writable copy of the cache (see the vertex-id note below) */
   static uint64_t *copy;
   static size_t copy_len;
   if (copy_len < cache_len) {
      free(copy);
      copy = malloc((cache_len + 7) & ~(size_t)7);
      copy_len = copy ? cache_len : 0;
      if (!copy)
         FAIL("out of memory");
   }
   memcpy(copy, cache, cache_len);
   if (osc_open(&f, copy, cache_len))
      FAIL("not a valid shader cache");
   if (s->nrt < 1 || s->nrt > SE_MAXRT)
      FAIL("%u render targets", s->nrt);
   struct oa5_pipeline p;
   memset(&p, 0, sizeof(p));
   p.vs.f = p.fs.f = &f;
   p.vs.e = osc_find_by_name(&f, s->vs_lib, s->vs_fn, 0);
   p.fs.e = osc_find_by_name(&f, s->fs_lib, s->fs_fn, 0);
   if (!p.vs.e || !p.fs.e)
      FAIL("%s:%s or %s:%s not in the cache", s->vs_lib, s->vs_fn, s->fs_lib, s->fs_fn);
   /* air2ir3 loads [[vertex_id]] as SYSTEM_VALUE_VERTEX_ID (9); ocean_a5xx_emit.c (like fd5,
    * after Mesa's lowering) only looks for VERTEX_ID_ZERO_BASE (12), so REGID4VTX would stay
    * unset. The sweep draws from vertex 0 (base vertex 0), where both are the same value:
    * relabel the input in the private copy unless s->keep_vertex_id. */
   if (!s->keep_vertex_id) {
      unsigned nin;
      struct osc_hw_input *in = (struct osc_hw_input *)osc_hw_inputs(&f, p.vs.e, &nin);
      for (unsigned i = 0; i < nin; i++)
         if ((in[i].flags & OSC_IN_SYSVAL) && in[i].slot == 9) {
            in[i].slot = 12;
            o->patched_vertex_id = 1;
         }
   }
   o->vs_flags = p.vs.e->flags, o->fs_flags = p.fs.e->flags;
   o->vs_code_dw = p.vs.e->code_dwords, o->fs_code_dw = p.fs.e->code_dwords;
   p.nr_cbufs = s->nrt;
   for (unsigned i = 0; i < s->nrt; i++) {
      p.color_format[i] = 70; /* RGBA8Unorm, as M7 */
      p.blend[i].write_mask = 0xf;
   }
   for (int i = 0; i < 31; i++)
      if (s->attr_fmt[i])
         p.attr[i] = (struct oa5_vertex_attr){s->attr_fmt[i], s->attr_off[i], 30};
   p.layout[30] = (struct oa5_vertex_layout){s->stride, 1, 1};
   p.compat = (s->mesa ? 0 : OA5_COMPAT_FS_TWO_QUADS | OA5_COMPAT_VARMASK_WITH_POS) | s->compat_or;
   char msg[192];
   if (oa5_check_pipeline(&p, msg, sizeof(msg)))
      FAIL("pipeline: %s", msg);

   /* layout */
   struct layout L;
   memset(&L, 0, sizeof(L));
   uint32_t at = SE_IB_BYTES;
   L.vs_code = at;
   at = align(at + 4 * p.vs.e->code_dwords, 64);
   L.fs_code = at;
   at = align(at + 4 * p.fs.e->code_dwords, 64);
   L.scratch = at;
   at += 64;
   L.vbuf = at;
   at = align(at + s->vbuf_size, 256);
   for (int st = 0; st < 2; st++)
      for (int i = 0; i < 31; i++) {
         const struct se_buf *b = &s->st[st].buf[i];
         if (!b->bound)
            continue;
         /* a buffer index bound to identical bytes in both stages shares memory (SSBO state is shared) */
         if (st == 1 && s->st[0].buf[i].bound && s->st[0].buf[i].size == b->size &&
             !memcmp(s->st[0].buf[i].data, b->data, b->size)) {
            L.buf[1][i] = L.buf[0][i];
            continue;
         }
         L.buf[st][i] = at;
         at = align(at + (b->size ? b->size : 16), 256);
      }
   at = align(at, 4096);
   for (int st = 0; st < 2; st++)
      for (int i = 0; i < 31; i++) {
         const struct se_tex *t = &s->st[st].tex[i];
         if (!t->bound)
            continue;
         if (t->fmt != 70 && t->fmt != 80)
            FAIL("texture format %u", t->fmt);
         L.tex[st][i] = at;
         at = align(at + tex_pitch(s, t) * t->h, 4096);
      }
   for (int st = 0; st < 2; st++) {
      L.table_size[st] = oa5_tex_table_size(st ? &p.fs : &p.vs);
      if (L.table_size[st]) {
         L.table[st] = at;
         at = align(at + L.table_size[st], 64);
      }
   }
   L.border = align(at, 128);
   at = L.border + 32 * 0x80;
   L.data_end = at = align(at, 64);
   L.pitch = align(s->W * 4, 64);
   at = align(at, 4096);
   for (unsigned i = 0; i < s->nrt; i++) {
      L.rt[i] = at;
      at = align(at + L.pitch * s->H, 4096);
   }
   L.size = at;
   if (L.size > o->mem_cap)
      FAIL("buffer of %u bytes exceeds %u", L.size, o->mem_cap);

   /* contents */
   static uint8_t mem2[4u << 20];
   if (L.size > sizeof(mem2))
      FAIL("buffer of %u bytes too large", L.size);
   uint8_t *mem = o->mem;
   memset(mem, 0, L.size);
   memcpy(mem + L.vs_code, osc_code(&f, p.vs.e), 4 * p.vs.e->code_dwords);
   memcpy(mem + L.fs_code, osc_code(&f, p.fs.e), 4 * p.fs.e->code_dwords);
   if (s->vbuf_size)
      memcpy(mem + L.vbuf, s->vbuf, s->vbuf_size);
   for (int st = 0; st < 2; st++)
      for (int i = 0; i < 31; i++) {
         const struct se_buf *b = &s->st[st].buf[i];
         if (b->bound && b->size)
            memcpy(mem + L.buf[st][i], b->data, b->size);
         const struct se_tex *t = &s->st[st].tex[i];
         if (t->bound) {
            uint32_t pitch = tex_pitch(s, t);
            for (uint32_t y = 0; y < t->h; y++)
               memcpy(mem + L.tex[st][i] + y * pitch, t->data + y * t->w * 4, t->w * 4);
         }
      }
   memcpy(mem2, mem, L.size);
   p.vs.code = A(L.vs_code);
   p.fs.code = A(L.fs_code);

   static uint32_t dw0[SE_IB_BYTES / 4], dw1[SE_IB_BYTES / 4];
   static struct oa5_reloc rel0[1024], rel1[1024];
   struct oa5_ring r0, r1;
   int err = emit_once(&f, s, &L, &p, mem, 0, dw0, SE_IB_BYTES / 4, rel0, 1024, &r0, o) ||
             emit_once(&f, s, &L, &p, mem2, SE_PROBE_BASE, dw1, SE_IB_BYTES / 4, rel1, 1024, &r1, o);
   if (err)
      return -1;
   if (r0.n != r1.n || r0.nrelocs != r1.nrelocs)
      FAIL("the two emissions differ in size");
   memcpy(mem, dw0, 4 * r0.n);
   memcpy(mem2, dw1, 4 * r1.n);
   o->ib_off = 0;
   o->ib_ndw = r0.n;

   /* IB relocations from the emitter */
   static unsigned char isrel[SE_IB_BYTES / 4];
   memset(isrel, 0, sizeof(isrel));
   for (uint32_t i = 0; i < r0.nrelocs; i++) {
      const struct oa5_reloc *x = &rel0[i];
      if (o->nrel >= o->relcap) {
            FAIL("too many relocations");
      }
      o->rel[o->nrel++] = (struct se_reloc){4 * x->idx, (uint32_t)x->offset, x->hi, x->orv};
      isrel[x->idx] = 1;
      uint64_t a = SE_PROBE_BASE + x->offset;
      uint32_t want = (x->hi ? (uint32_t)(a >> 32) : (uint32_t)a) | x->orv;
      if (dw1[x->idx] != want || dw0[x->idx] != ((x->hi ? 0 : (uint32_t)x->offset) | x->orv)) {
            FAIL("IB relocation %u at dword %u does not match the probe emission", i, x->idx);
      }
   }
   /* every other dword (IB and tables) must be the same in both emissions, except
    * address pairs in the descriptor tables */
   const uint32_t *m0 = (const uint32_t *)mem, *m1 = (const uint32_t *)mem2;
   for (uint32_t i = 0; i < L.data_end / 4; i++) {
      if (i < r0.n && isrel[i])
         continue;
      if (m0[i] == m1[i])
         continue;
      uint32_t d = m1[i] - m0[i];
      bool in_table = false;
      for (int st = 0; st < 2; st++)
         if (L.table_size[st] && 4 * i >= L.table[st] && 4 * i < L.table[st] + L.table_size[st])
            in_table = true;
      if (!in_table || d != (uint32_t)SE_PROBE_BASE || i + 1 >= L.data_end / 4 ||
          m1[i + 1] - m0[i + 1] != (uint32_t)(SE_PROBE_BASE >> 32)) {
            FAIL("dword %#x differs between the emissions (%#x / %#x) and is no table address", 4 * i, m0[i], m1[i]);
      }
      if (o->nrel + 2 > o->relcap) {
            FAIL("too many relocations");
      }
      o->rel[o->nrel++] = (struct se_reloc){4 * i, m0[i], 0, 0};
      o->rel[o->nrel++] = (struct se_reloc){4 * (i + 1), m0[i], 1, m0[i + 1]};
      i++;
   }
   o->data_end = L.data_end;
   o->buf_size = L.size;
   o->rt_pitch = L.pitch;
   for (unsigned i = 0; i < s->nrt; i++)
      o->rt_off[i] = L.rt[i];
   return 0;
}
