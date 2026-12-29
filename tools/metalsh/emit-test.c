/* SPDX-License-Identifier: MIT */
/*
 * emit-test: host-side checks of ocean_a5xx_emit.c against the AOT cache.
 *
 *   emit-test CACHE m7 grad|tex      M7 scenes of tools/oceangpu/gen-pipe.py through the emitter
 *                                    (OA5_COMPAT_* on): prints "dw <hex>" lines and
 *                                    "reloc idx bo hi offset orv" lines
 *   emit-test CACHE m7mesa grad|tex  the same scene with Mesa's choices (no compat)
 *   emit-test CACHE pairs            every fragment entry with a vertex entry that writes all
 *                                    its varyings: emits a full stream with synthetic
 *                                    bindings, prints one "pair" header + the stream per pair
 *   emit-test CACHE vtxid            the vertex entries reading [[vertex_id]] (vtxid_base driver
 *                                    param): the base vertex reaches their constants
 *
 * Buffer ids follow gen-pipe's regions: 0 RT, 1 VS, 2 FS, 3 SCRATCH, 4 VBUF, 5 TEX, 6 TEXTABLE.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ocean_a5xx_emit.h"
#include "ocean_a5xx_regs.h"

enum { B_RT, B_VS, B_FS, B_SCRATCH, B_VBUF, B_TEX, B_TEXTABLE, B_BUFS, B_BORDER };

static struct oa5_addr
A(uint32_t bo, uint64_t off)
{
   return (struct oa5_addr){bo, 0, off};
}

static void *
slurp(const char *path, size_t *len)
{
   FILE *f = fopen(path, "rb");
   if (!f)
      return NULL;
   fseek(f, 0, SEEK_END);
   *len = ftell(f);
   fseek(f, 0, SEEK_SET);
   void *p = aligned_alloc(64, (*len + 63) & ~(size_t)63);
   if (fread(p, 1, *len, f) != *len)
      return NULL;
   fclose(f);
   return p;
}

static void
dump(const struct oa5_ring *r)
{
   for (uint32_t i = 0; i < r->n; i++)
      printf("dw %08x\n", r->dw[i]);
   for (uint32_t i = 0; i < r->nrelocs; i++)
      printf("reloc %u %u %u %llx %08x\n", r->relocs[i].idx, r->relocs[i].bo, r->relocs[i].hi,
             (unsigned long long)r->relocs[i].offset, r->relocs[i].orv);
}

static const float MVP[16] = {1.0f / 32, 0, 0, 0, 0, -1.0f / 32, 0, 0, 0, 0, 1, 0, -1, 1, 0, 1};
static const float TEXMAT[4] = {0.25f, 0.25f, 1.0f / 32, 0.0f};
static const float LODBIAS[1] = {0.0f};

static int
m7(const struct osc_file *f, const char *scene, bool compat)
{
   bool tex = !strcmp(scene, "tex");
   const char *vsl = tex ? "pipelinelib/005" : "pipelinelib/003";
   const char *fsl = tex ? "pipelinelib/070" : "pipelinelib/004";
   struct oa5_pipeline p;
   memset(&p, 0, sizeof(p));
   p.vs.f = p.fs.f = f;
   p.vs.e = osc_find_by_name(f, vsl, "fixed_vert_lph_spc", 0);
   p.fs.e = osc_find_by_name(f, fsl, "fixed_frag_lph_cph", 0);
   if (!p.vs.e || !p.fs.e) {
      fprintf(stderr, "M7 shaders not in the cache\n");
      return 1;
   }
   p.vs.code = A(B_VS, 0);
   p.fs.code = A(B_FS, 0);
   p.nr_cbufs = 1;
   p.color_format[0] = 70; /* RGBA8Unorm: the M7 target */
   p.blend[0].write_mask = 0xf;
   p.compat = compat ? OA5_COMPAT_FS_TWO_QUADS | OA5_COMPAT_VARMASK_WITH_POS : 0;
   uint32_t stride = tex ? 28 : 20;
   p.attr[0] = (struct oa5_vertex_attr){31, 0, 0};          /* Float4 position */
   if (tex)
      p.attr[1] = (struct oa5_vertex_attr){29, 16, 0};      /* Float2 texcoord0 */
   p.attr[3] = (struct oa5_vertex_attr){9, tex ? 24 : 16, 0}; /* UChar4Normalized colour */
   p.layout[0] = (struct oa5_vertex_layout){stride, 1, 1};

   struct oa5_framebuffer fb = {64, 64, 1, {{70, 64, 64, 256, 256 * 64, A(B_RT, 0), 0}}};
   struct oa5_draw_state ds;
   memset(&ds, 0, sizeof(ds));
   ds.vp_translate[0] = 32, ds.vp_scale[0] = 32, ds.vp_translate[1] = 32, ds.vp_scale[1] = -32;
   ds.vp_translate[2] = 0.5f, ds.vp_scale[2] = 0.5f; /* the M7 (GL-style) depth range */
   for (int i = 0; i < 31; i++)
      ds.vs.buffers[i].gpu = ds.fs.buffers[i].gpu = ds.vertex_buffers[i].gpu = A(OA5_NO_BO, 0);
   ds.vs.buffers[2] = (struct oa5_buffer){A(OA5_NO_BO, 0), MVP, sizeof(MVP)};
   ds.vertex_buffers[0] = (struct oa5_buffer){A(B_VBUF, 0), NULL, stride * 3};
   static struct oa5_texture t16 = {70, 2, 16, 16, 1, 1, 256, 8192, 0, {B_TEX, 0, 0}, 0};
   static struct oa5_sampler nearest = {0, 0, 0, 0, 0, 0, 1, 0, false, false, 0, 0.0f, 1e30f};
   if (tex) {
      ds.vs.buffers[3] = (struct oa5_buffer){A(OA5_NO_BO, 0), TEXMAT, sizeof(TEXMAT)};
      ds.fs.buffers[2] = (struct oa5_buffer){A(OA5_NO_BO, 0), LODBIAS, sizeof(LODBIAS)};
      ds.fs.textures[3] = &t16;
      ds.fs.samplers[0] = &nearest;
   }
   static uint32_t dw[8192];
   static struct oa5_reloc rel[256];
   struct oa5_ring r;
   oa5_ring_init(&r, dw, 8192, rel, 256);
   r.markers = true;
   oa5_emit_restore(&r);
   oa5_emit_sysmem_prep(&r, &fb);
   oa5_emit_draw_state(&r, &fb, &p, &ds);
   struct oa5_draw d = {3, 0, 3, 1, 0, 0, {OA5_NO_BO, 0, 0}, 0, 0};
   oa5_emit_draw(&r, &p, &d);
   oa5_emit_sysmem_fini(&r, A(B_SCRATCH, 0));
   if (r.error) {
      fprintf(stderr, "emit: %s\n", r.msg);
      return 1;
   }
   dump(&r);
   return 0;
}

/* does vs write every varying fs reads? */
static bool
links(const struct osc_file *f, const struct osc_entry *vs, const struct osc_entry *fs)
{
   unsigned nv, nf;
   const struct osc_binding *bv = osc_bindings(f, vs, &nv), *bf = osc_bindings(f, fs, &nf);
   for (unsigned i = 0; i < nf; i++) {
      if (bf[i].kind != OSC_B_FRAGMENT_INPUT)
         continue;
      bool found = false;
      for (unsigned j = 0; j < nv; j++)
         if (bv[j].kind == OSC_B_OUT_VARYING && !(bv[j].flags & OSC_BF_PREDICATED_OFF) &&
             !strcmp(osc_str(f, bv[j].varying), osc_str(f, bf[i].varying)))
            found = true;
      if (!found)
         return false;
   }
   return true;
}

/* vtx: every vertex entry that reads [[vertex_id]] through the vtxid_base driver
 * param, with a fragment entry it feeds, drawn with vertexStart 6 and indexed with
 * baseVertex 9: the VS const load before the draw must carry the base */
static int
pairs(const struct osc_file *f, bool vtx)
{
   static uint32_t dw[1 << 16];
   static struct oa5_reloc rel[1024];
   static uint8_t table[2][4096];
   static uint8_t border[64 * OA5_BORDER_COLOR_SIZE];
   static uint8_t cpubuf[4096];
   static const struct oa5_texture tex = {80, 2, 64, 64, 1, 1, 256, 256 * 64, 0, {B_TEX, 0, 0}, 0};
   static const struct oa5_sampler smp = {1, 1, 0, 0, 0, 0, 1, 0, false, false, 0, 0.0f, 1e30f};
   unsigned n = 0, skipped = 0, failed = 0, vtx_ok = 0;
   char msg[192];
   for (uint32_t fi = 0; fi < f->h->entry_count; fi++) {
      const struct osc_entry *fs = &f->entries[fi], *vs = NULL;
      if (vtx) {
         vs = fs;
         fs = NULL;
         if (vs->stage != OSC_STAGE_VERTEX || !(vs->flags & OSC_F_NEED_DRIVER_PARAMS))
            continue;
         for (uint32_t k = 0; k < f->h->entry_count && !fs; k++)
            if (f->entries[k].stage == OSC_STAGE_FRAGMENT && links(f, vs, &f->entries[k]))
               fs = &f->entries[k];
         if (!fs) {
            printf("skip %s: no fragment function in the cache reads only its varyings\n", osc_str(f, vs->name));
            skipped++;
            continue;
         }
      }
      if (fs->stage != OSC_STAGE_FRAGMENT)
         continue;
      for (uint32_t vi = 0; vi < f->h->entry_count && !vs; vi++)
         if (f->entries[vi].stage == OSC_STAGE_VERTEX && links(f, &f->entries[vi], fs))
            vs = &f->entries[vi];
      if (!vs) {
         printf("skip %s: no vertex function in the cache writes its varyings\n", osc_str(f, fs->name));
         skipped++;
         continue;
      }
      struct oa5_pipeline p;
      memset(&p, 0, sizeof(p));
      p.vs = (struct oa5_shader){f, vs, A(B_VS, 0), NULL};
      p.fs = (struct oa5_shader){f, fs, A(B_FS, 0), NULL};
      p.nr_cbufs = 1;
      p.color_format[0] = (fi & 1) ? 115 : 80; /* RGBA16Float / BGRA8Unorm */
      p.blend[0] = (struct oa5_blend){true, 0, 0, 1, 5, 1, 5, 0xf}; /* premultiplied source-over */
      for (unsigned a = 0; a < 31; a++)
         p.attr[a] = (struct oa5_vertex_attr){31, 0, 0};
      p.layout[0] = (struct oa5_vertex_layout){16, 1, 1};
      struct oa5_framebuffer fb = {64, 64, 1, {{p.color_format[0], 64, 64, 512, 512 * 64, A(B_RT, 0), 0}}};
      struct oa5_draw_state ds;
      memset(&ds, 0, sizeof(ds));
      oa5_viewport_from_metal(&ds, 0, 0, 64, 64, 0, 1);
      for (int i = 0; i < 31; i++) {
         ds.vs.buffers[i] = (struct oa5_buffer){A(B_VBUF, 0x100 * i), cpubuf, 4096};
         ds.fs.buffers[i] = (struct oa5_buffer){A(B_VBUF, 0x100 * i), cpubuf, 4096};
         ds.vertex_buffers[i] = (struct oa5_buffer){A(B_VBUF, 0), NULL, 4096};
         ds.vs.textures[i] = ds.fs.textures[i] = &tex;
      }
      for (int i = 0; i < 16; i++) /* constexpr samplers: decoded from the cache (const_samplers NULL) */
         ds.vs.samplers[i] = ds.fs.samplers[i] = &smp;
      ds.border = (struct oa5_mem){border, A(B_BORDER, 0), sizeof(border)};
      ds.fs.tex_table = (struct oa5_mem){table[0], A(B_TEXTABLE, 0), sizeof(table[0])};
      ds.vs.tex_table = (struct oa5_mem){table[1], A(B_TEXTABLE, 4096), sizeof(table[1])};
      if (oa5_check_pipeline(&p, msg, sizeof(msg))) {
         printf("reject %s + %s: %s\n", osc_str(f, vs->name), osc_str(f, fs->name), msg);
         failed++;
         continue;
      }
      struct oa5_ring r;
      oa5_ring_init(&r, dw, 1 << 16, rel, 1024);
      oa5_emit_restore(&r);
      oa5_emit_sysmem_prep(&r, &fb);
      if (oa5_fs_reads_fb(fs))
         oa5_emit_fb_read_barrier(&r, A(B_SCRATCH, 0));
      oa5_emit_draw_state(&r, &fb, &p, &ds);
      uint32_t at = r.n;
      struct oa5_draw d = {3, 6, 3, 1, 0, 0, {OA5_NO_BO, 0, 0}, 0, 0}; /* vertexStart 6: vtxid_base */
      oa5_emit_draw(&r, &p, &d);
      if (vtx) {
         /* the first packet of the draw: CP_LOAD_STATE4 SB4_VS_SHADER constants, dword 1 = vtxid_base */
         uint32_t at2 = r.n;
         struct oa5_draw di = {3, 0, 3, 1, 0, 2, A(B_BUFS, 0), 64, 9};   /* UInt32 indices, baseVertex 9 */
         oa5_emit_draw(&r, &p, &di);
         uint32_t want0 = F5_CP_LOAD_STATE4_0_STATE_BLOCK(A5E_SB4_VS_SHADER);
         bool ok = !r.error && (dw[at] >> 28) == 7 && (dw[at + 1] & 0x003c0000u) == want0 &&
                   (dw[at + 2] & 3) == A5E_ST4_CONSTANTS && dw[at + 5] == 6 &&
                   (dw[at2 + 1] & 0x003c0000u) == want0 && dw[at2 + 5] == 9;
         if (ok && (dw[at] & 0x3fff) > 3 + 4)                  /* is_indexed_draw, when loaded */
            ok = dw[at + 8] == 0 && dw[at2 + 8] == ~0u;
         for (uint32_t k = 0; k + 1 < at && ok; k++)          /* VFD_CONTROL_1.REGID4VTX set */
            if ((dw[k] >> 28) == 4 && ((dw[k] >> 8) & 0x3ffff) == REG5_VFD_CONTROL_1 && (dw[k + 1] & 0xff) == 0xfc)
               ok = false;
         printf("vtxid %s + %s: %s\n", osc_str(f, vs->name), osc_str(f, fs->name), ok ? "ok" : "WRONG");
         vtx_ok += ok;
      }
      oa5_emit_sysmem_fini(&r, A(B_SCRATCH, 0));
      if (r.error) {
         printf("error %s + %s: %s\n", osc_str(f, vs->name), osc_str(f, fs->name), r.msg);
         failed++;
         continue;
      }
      printf("pair %u %s %s %u\n", fi, osc_str(f, vs->name), osc_str(f, fs->name), r.n);
      dump(&r);
      n++;
   }
   fprintf(stderr, "pairs: %u emitted, %u without a vertex function, %u rejected/failed\n", n, skipped, failed);
   if (vtx)
      printf("vtxid: %u of %u vertex-id pipelines carry the base\n", vtx_ok, n);
   return 0;
}

int
main(int argc, char **argv)
{
   size_t len;
   if (argc < 3) {
      fprintf(stderr, "usage: emit-test CACHE m7|m7mesa grad|tex | pairs\n");
      return 2;
   }
   void *buf = slurp(argv[1], &len);
   struct osc_file f;
   if (!buf || osc_open(&f, buf, len)) {
      fprintf(stderr, "%s: not a valid shader cache\n", argv[1]);
      return 1;
   }
   if (!strcmp(argv[2], "m7") && argc > 3)
      return m7(&f, argv[3], true);
   if (!strcmp(argv[2], "m7mesa") && argc > 3)
      return m7(&f, argv[3], false);
   if (!strcmp(argv[2], "pairs"))
      return pairs(&f, false);
   if (!strcmp(argv[2], "vtxid"))
      return pairs(&f, true);
   if (!strcmp(argv[2], "info")) {
      unsigned nfc = 0, bad = 0, stages[3] = {0};
      uint64_t code = 0;
      for (uint32_t i = 0; i < f.h->entry_count; i++) {
         const struct osc_entry *e = &f.entries[i];
         unsigned n;
         const struct osc_fc *fc = osc_fcs(&f, e, &n);
         if (osc_fc_digest(fc, n) != e->fc_digest)
            bad++;
         nfc += n != 0;
         if (e->stage < 3)
            stages[e->stage]++;
         code += 4ull * e->code_dwords;
         if (i && memcmp(f.entries[i - 1].func_hash, e->func_hash, 32) > 0)
            bad++;
         if (osc_find(&f, e->func_hash, e->fc_digest) != e)
            bad++;
      }
      printf("%u entries (%u vertex, %u fragment, %u kernel; %u specialised), %u libraries, %u aliases, "
             "%zu bytes, code %llu bytes; %u key/digest/order errors\n",
             f.h->entry_count, stages[0], stages[1], stages[2], nfc, f.h->lib_count, f.h->alias_count, len,
             (unsigned long long)code, bad);
      return bad != 0;
   }
   return 2;
}
