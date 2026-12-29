/* SPDX-License-Identifier: MIT */
/*
 * ocean_a5xx_emit.c - A5xx state emitter for cached Metal shaders, see
 * ocean_a5xx_emit.h. Ported from Mesa's freedreno a5xx driver (MIT; Copyright
 * Rob Clark and the Mesa contributors): fd5_emit.c (fd5_emit_restore,
 * fd5_emit_state, emit_textures[_indirect], emit_ubos, emit_ssbos,
 * fd5_emit_vertex_bufs), fd5_program.c (setup_stages, link_vs,
 * fd5_program_emit, fd5_emit_shader[_obj]), ir3_shader.h (ir3_link_shaders),
 * ir3_const.h (ir3_emit_user_consts, immediates), fd5_blend.c, fd5_texture.c,
 * fd5_format.c, fd5_draw.[ch] and fd5_gmem.c (sysmem prep/fini). The exact
 * order and the constant register values of the M5/M7 streams
 * (tools/oceangpu/gen-tri.py, gen-pipe.py) are kept, so those streams come
 * out bit for bit (with OA5_COMPAT_*).
 *
 * Every register/field/enum name below is checked against a5xx.xml when
 * ocean_a5xx_regs.h is generated (gen-a5xx-regs.py scans this file).
 */
#include "ocean_a5xx_emit.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "ocean_a5xx_regs.h"

#define NOREG          0xfcu /* regid(63, 0) */
#define HALF_REG_ID    0x100u
#define VALIDREG(r)    (((r) & 0xff) != NOREG)

/* Mesa shader_enums.h numbering, as stored in the cache */
#define VARYING_SLOT_POS        0
#define VARYING_SLOT_PSIZ       12
#define VARYING_SLOT_CLIP_DIST0 17
#define VARYING_SLOT_CLIP_DIST1 18
#define VARYING_SLOT_LAYER      22
#define VARYING_SLOT_VIEWPORT   23
#define VARYING_SLOT_VAR0       32
#define FRAG_RESULT_DEPTH       0
#define FRAG_RESULT_SAMPLE_MASK 3
#define FRAG_RESULT_DATA0       4
#define VERT_ATTRIB_GENERIC0    15
#define SV_INSTANCE_ID          10
#define SV_VERTEX_ID            9
#define SV_VERTEX_ID_ZERO_BASE  12
#define SV_FRAG_COORD           19
#define SV_FRONT_FACE           27
#define SV_SAMPLE_ID            29
#define SV_SAMPLE_MASK_IN       32
#define SV_BARY_PERSP_PIXEL     59 /* .. +6: IJ_* in ir3 order */
enum { IJ_PERSP_PIXEL, IJ_PERSP_SAMPLE, IJ_PERSP_CENTROID, IJ_PERSP_CENTER_RHW, IJ_LINEAR_PIXEL,
       IJ_LINEAR_CENTROID, IJ_LINEAR_SAMPLE, IJ_COUNT };

/* FD5 UBO state layout (fd5_emit.c) */
#define FD5_VS_UBO_ADDR_DST_OFF 0
#define FD5_VS_UBO_SIZE_DST_OFF 0
#define FD5_FS_UBO_ADDR_DST_OFF 80
#define FD5_FS_UBO_SIZE_DST_OFF 16

/* ------------------------------------------------------------------ ring */

void
oa5_ring_init(struct oa5_ring *r, uint32_t *dw, uint32_t cap, struct oa5_reloc *relocs, uint32_t reloc_cap)
{
   memset(r, 0, sizeof(*r));
   r->dw = dw;
   r->cap = cap;
   r->relocs = relocs;
   r->reloc_cap = reloc_cap;
}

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

static inline __attribute__((always_inline)) void
out(struct oa5_ring *r, uint32_t v)
{
   if (r->n >= r->cap) {
      fail(r, "command buffer full (%u dwords)", r->cap);
      return;
   }
   r->dw[r->n++] = v;
}

static inline __attribute__((always_inline)) uint32_t
parity(uint32_t v)
{
   v ^= v >> 16;
   v ^= v >> 8;
   v ^= v >> 4;
   return (0x9669 >> (v & 0xf)) & 1;
}

static inline __attribute__((always_inline)) void
pkt4(struct oa5_ring *r, uint32_t reg, uint32_t n)
{
   out(r, 0x40000000u | n | parity(n) << 7 | (reg & 0x3ffff) << 8 | parity(reg) << 27);
}

static inline __attribute__((always_inline)) void
pkt7(struct oa5_ring *r, uint32_t op, uint32_t n)
{
   out(r, 0x70000000u | n | parity(n) << 15 | (op & 0x7f) << 16 | parity(op) << 23);
}

static void
reloc(struct oa5_ring *r, struct oa5_addr a, bool hi, uint32_t orv)
{
   if (a.bo == OA5_NO_BO) {
      out(r, orv);
      return;
   }
   uint64_t v = (r->iova ? r->iova(r->priv, a.bo) : 0) + a.offset;
   if (!r->relocs)
      ; /* the caller does not want the table (addresses are final) */
   else if (r->nrelocs < r->reloc_cap)
      r->relocs[r->nrelocs++] = (struct oa5_reloc){r->n, a.bo, hi, orv, a.offset};
   else
      fail(r, "relocation table full");
   out(r, (uint32_t)(hi ? v >> 32 : v) | orv);
}

static void
addr64(struct oa5_ring *r, struct oa5_addr a)
{
   reloc(r, a, false, 0);
   reloc(r, a, true, 0);
}

static struct oa5_addr
addr_add(struct oa5_addr a, uint64_t off)
{
   if (a.bo != OA5_NO_BO)
      a.offset += off;
   return a;
}

/* OUT_PKT4 with n values */
static void
reg(struct oa5_ring *r, uint32_t regoff, unsigned n, ...)
{
   va_list ap;
   pkt4(r, regoff, n);
   va_start(ap, n);
   for (unsigned i = 0; i < n; i++)
      out(r, va_arg(ap, uint32_t));
   va_end(ap);
}

static inline __attribute__((always_inline)) void
reg1(struct oa5_ring *r, uint32_t regoff, uint32_t v)
{
   pkt4(r, regoff, 1);
   out(r, v);
}

static void
wfi(struct oa5_ring *r)
{
   pkt7(r, A5E_CP_WAIT_FOR_IDLE, 0);
}

static void
mark(struct oa5_ring *r, uint32_t n)
{
   if (r->markers)
      reg1(r, REG5_CP_SCRATCH_REG(6), n);
}

static void
lrz_flush(struct oa5_ring *r)
{
   reg1(r, REG5_GRAS_LRZ_CNTL, F5_GRAS_LRZ_CNTL_ENABLE(1));
   pkt7(r, A5E_CP_EVENT_WRITE, 1);
   out(r, A5E_LRZ_FLUSH_INVALIDATE);
   reg1(r, REG5_GRAS_LRZ_CNTL, 0);
}

static uint32_t
ls4_0(uint32_t dst_off, uint32_t src, uint32_t block, uint32_t num_unit)
{
   return F5_CP_LOAD_STATE4_0_DST_OFF(dst_off) | F5_CP_LOAD_STATE4_0_STATE_SRC(src) |
          F5_CP_LOAD_STATE4_0_STATE_BLOCK(block) | F5_CP_LOAD_STATE4_0_NUM_UNIT(num_unit);
}

/* CP_LOAD_STATE4, direct: header + payload follows (caller emits n dwords) */
static void
load_state4_direct(struct oa5_ring *r, uint32_t block, uint32_t type, uint32_t num_unit, uint32_t dst_off,
                   uint32_t payload_dwords)
{
   pkt7(r, A5E_CP_LOAD_STATE4, 3 + payload_dwords);
   out(r, ls4_0(dst_off, A5E_SS4_DIRECT, block, num_unit));
   out(r, F5_CP_LOAD_STATE4_1_STATE_TYPE(type));
   out(r, 0);
}

static void
load_state4_indirect(struct oa5_ring *r, uint32_t block, uint32_t type, uint32_t num_unit, uint32_t dst_off,
                     struct oa5_addr src)
{
   pkt7(r, A5E_CP_LOAD_STATE4, 3);
   out(r, ls4_0(dst_off, A5E_SS4_INDIRECT, block, num_unit));
   reloc(r, src, false, F5_CP_LOAD_STATE4_1_STATE_TYPE(type));
   reloc(r, src, true, 0);
}

static inline uint32_t
fui(float f)
{
   uint32_t u;
   memcpy(&u, &f, 4);
   return u;
}

/* ------------------------------------------------------------------ formats */

struct fmt {
   uint32_t mtl;
   uint32_t rb;             /* a5xx_color_fmt */
   uint32_t tex;            /* a5xx_tex_fmt */
   uint32_t swap;           /* a3xx_color_swap for the RB */
   uint8_t swiz[4];         /* a5xx_tex_swiz for sampling */
   uint8_t cpp_shift;
   bool srgb, has_alpha, is_int;
};

#define SX A5E_A5XX_TEX_X
#define SY A5E_A5XX_TEX_Y
#define SZ A5E_A5XX_TEX_Z
#define SW A5E_A5XX_TEX_W
#define S0 A5E_A5XX_TEX_ZERO
#define S1 A5E_A5XX_TEX_ONE
static const struct fmt formats[] = {
   /* MTLPixelFormat     RB format                       texture format              swap */
   {70, A5E_RB5_R8G8B8A8_UNORM, A5E_TFMT5_8_8_8_8_UNORM, A5E_WZYX, {SX, SY, SZ, SW}, 2, false, true, false},  /* RGBA8Unorm */
   {71, A5E_RB5_R8G8B8A8_UNORM, A5E_TFMT5_8_8_8_8_UNORM, A5E_WZYX, {SX, SY, SZ, SW}, 2, true, true, false},   /* RGBA8Unorm_sRGB */
   {80, A5E_RB5_R8G8B8A8_UNORM, A5E_TFMT5_8_8_8_8_UNORM, A5E_WXYZ, {SZ, SY, SX, SW}, 2, false, true, false},  /* BGRA8Unorm */
   {81, A5E_RB5_R8G8B8A8_UNORM, A5E_TFMT5_8_8_8_8_UNORM, A5E_WXYZ, {SZ, SY, SX, SW}, 2, true, true, false},   /* BGRA8Unorm_sRGB */
   {115, A5E_RB5_R16G16B16A16_FLOAT, A5E_TFMT5_16_16_16_16_FLOAT, A5E_WZYX, {SX, SY, SZ, SW}, 3, false, true, false}, /* RGBA16Float */
   {125, A5E_RB5_R32G32B32A32_FLOAT, A5E_TFMT5_32_32_32_32_FLOAT, A5E_WZYX, {SX, SY, SZ, SW}, 4, false, true, false}, /* RGBA32Float */
   {10, A5E_RB5_R8_UNORM, A5E_TFMT5_8_UNORM, A5E_WZYX, {SX, S0, S0, S1}, 0, false, false, false},         /* R8Unorm */
   {1, A5E_RB5_A8_UNORM, A5E_TFMT5_8_UNORM, A5E_WZYX, {S0, S0, S0, SX}, 0, false, true, false},           /* A8Unorm */
   {30, A5E_RB5_R8G8_UNORM, A5E_TFMT5_8_8_UNORM, A5E_WZYX, {SX, SY, S0, S1}, 1, false, false, false},     /* RG8Unorm */
   /* CoreAnimation's 'L016' surfaces and the planes of 10-bit bi-planar YCbCr ('x420': R16 luma,
    * RG16 chroma; docs/metal-ca-compositing.md "IOSurface planes"); fd5_format.c R16_UNORM / R16G16_UNORM */
   {20, A5E_RB5_R16_UNORM, A5E_TFMT5_16_UNORM, A5E_WZYX, {SX, S0, S0, S1}, 1, false, false, false},       /* R16Unorm */
   {60, A5E_RB5_R16G16_UNORM, A5E_TFMT5_16_16_UNORM, A5E_WZYX, {SX, SY, S0, S1}, 2, false, false, false}, /* RG16Unorm */
   {25,A5E_RB5_R16_FLOAT, A5E_TFMT5_16_FLOAT, A5E_WZYX, {SX, S0, S0, S1}, 1, false, false, false},       /* R16Float */
   {65, A5E_RB5_R16G16_FLOAT, A5E_TFMT5_16_16_FLOAT, A5E_WZYX, {SX, SY, S0, S1}, 2, false, false, false}, /* RG16Float */
   {55, A5E_RB5_R32_FLOAT, A5E_TFMT5_32_FLOAT, A5E_WZYX, {SX, S0, S0, S1}, 2, false, false, false},       /* R32Float */
   /* packed formats as fd5_format.c maps the gallium formats of the same bit layout (Metal's
    * names list the channels from the least significant bit, as gallium's packed names do) */
   {40, A5E_RB5_R5G6B5_UNORM, A5E_TFMT5_5_6_5_UNORM, A5E_WXYZ, {SZ, SY, SX, S1}, 1, false, false, false},    /* B5G6R5Unorm */
   {43, A5E_RB5_R5G5B5A1_UNORM, A5E_TFMT5_5_5_5_1_UNORM, A5E_WXYZ, {SZ, SY, SX, SW}, 1, false, true, false}, /* BGR5A1Unorm */
   {90, A5E_RB5_R10G10B10A2_UNORM, A5E_TFMT5_10_10_10_2_UNORM, A5E_WZYX, {SX, SY, SZ, SW}, 2, false, true, false}, /* RGB10A2Unorm */
   {94, A5E_RB5_R10G10B10A2_UNORM, A5E_TFMT5_10_10_10_2_UNORM, A5E_WXYZ, {SZ, SY, SX, SW}, 2, false, true, false}, /* BGR10A2Unorm */
};

static const struct fmt *
find_fmt(uint32_t mtl)
{
   for (unsigned i = 0; i < sizeof(formats) / sizeof(formats[0]); i++)
      if (formats[i].mtl == mtl)
         return &formats[i];
   return NULL;
}

int
oa5_color_format(uint32_t mtl, struct oa5_color_fmt *out)
{
   const struct fmt *f = find_fmt(mtl);
   if (!f)
      return -1;
   out->rb = f->rb;
   out->swap = f->swap;
   out->cpp = 1u << f->cpp_shift;
   out->srgb = f->srgb;
   out->is_float = f->rb == A5E_RB5_R16_FLOAT || f->rb == A5E_RB5_R16G16_FLOAT ||
                   f->rb == A5E_RB5_R16G16B16A16_FLOAT || f->rb == A5E_RB5_R32_FLOAT ||
                   f->rb == A5E_RB5_R32G32B32A32_FLOAT;
   out->is_int = f->is_int;
   return 0;
}

struct vfmt {
   uint32_t mtl, vfmt, swap, size;
   bool is_int;
};

static const struct vfmt vformats[] = {
   {28, A5E_VFMT5_32_FLOAT, A5E_WZYX, 4, false},             /* Float */
   {29, A5E_VFMT5_32_32_FLOAT, A5E_WZYX, 8, false},          /* Float2 */
   {30, A5E_VFMT5_32_32_32_FLOAT, A5E_WZYX, 12, false},      /* Float3 */
   {31, A5E_VFMT5_32_32_32_32_FLOAT, A5E_WZYX, 16, false},   /* Float4 */
   {25, A5E_VFMT5_16_16_FLOAT, A5E_WZYX, 4, false},          /* Half2 */
   {27, A5E_VFMT5_16_16_16_16_FLOAT, A5E_WZYX, 8, false},    /* Half4 */
   {53, A5E_VFMT5_16_FLOAT, A5E_WZYX, 2, false},             /* Half */
   {9, A5E_VFMT5_8_8_8_8_UNORM, A5E_WZYX, 4, false},         /* UChar4Normalized */
   {42, A5E_VFMT5_8_8_8_8_UNORM, A5E_WXYZ, 4, false},        /* UChar4Normalized_BGRA */
   {7, A5E_VFMT5_8_8_UNORM, A5E_WZYX, 2, false},             /* UChar2Normalized */
   {3, A5E_VFMT5_8_8_8_8_UINT, A5E_WZYX, 4, true},           /* UChar4 */
   {19, A5E_VFMT5_16_16_UNORM, A5E_WZYX, 4, false},          /* UShort2Normalized */
   {22, A5E_VFMT5_16_16_SNORM, A5E_WZYX, 4, false},          /* Short2Normalized */
   {32, A5E_VFMT5_32_SINT, A5E_WZYX, 4, true},               /* Int */
   {36, A5E_VFMT5_32_UINT, A5E_WZYX, 4, true},               /* UInt */
};

static const struct vfmt *
find_vfmt(uint32_t mtl)
{
   for (unsigned i = 0; i < sizeof(vformats) / sizeof(vformats[0]); i++)
      if (vformats[i].mtl == mtl)
         return &vformats[i];
   return NULL;
}

/* ------------------------------------------------------------------ shader queries */

struct sh {
   const char *const *unlinked_ok;
   const struct osc_file *f;
   const struct osc_entry *e;
   const struct osc_hw_input *in;
   const struct osc_hw_output *outp;
   const struct osc_binding *b;
   const struct osc_ubo_push *ubo;
   unsigned nin, nout, nb, nubo;
};

static void
sh_init(struct sh *s, const struct oa5_shader *src)
{
   memset(s, 0, sizeof(*s));
   s->f = src->f;
   s->e = src->e;
   s->unlinked_ok = src->unlinked_ok;
   if (!s->e)
      return;
   s->in = osc_hw_inputs(s->f, s->e, &s->nin);
   s->outp = osc_hw_outputs(s->f, s->e, &s->nout);
   s->b = osc_bindings(s->f, s->e, &s->nb);
   s->ubo = osc_ubo_pushes(s->f, s->e, &s->nubo);
}

static uint32_t
sysval_regid(const struct sh *s, unsigned sv)
{
   for (unsigned i = 0; i < s->nin; i++)
      if ((s->in[i].flags & OSC_IN_SYSVAL) && s->in[i].slot == sv && s->in[i].compmask)
         return s->in[i].regid;
   return NOREG;
}

static int
find_output(const struct sh *s, unsigned slot)
{
   for (unsigned i = 0; i < s->nout; i++)
      if (s->outp[i].slot == slot)
         return (int)i;
   return -1;
}

static uint32_t
output_regid(const struct sh *s, unsigned slot)
{
   int i = find_output(s, slot);
   if (i < 0)
      return NOREG;
   return s->outp[i].regid | (s->outp[i].half ? HALF_REG_ID : 0);
}

/* ------------------------------------------------------------------ linkage */

struct link {
   uint8_t max_loc, cnt;
   uint32_t varmask[4];
   struct {
      uint8_t slot, regid, compmask, loc;
   } var[32 + 8];
   uint8_t pos_loc, psize_loc, clip0_loc, clip1_loc;
   uint32_t vs_varmask[4]; /* before position: what VPC_VAR_DISABLE uses */
};

static unsigned
last_bit(uint32_t m)
{
   return m ? 32 - __builtin_clz(m) : 0;
}

static void
link_add(struct link *l, uint8_t slot, uint32_t regid, uint8_t compmask, uint8_t loc)
{
   unsigned last = last_bit(compmask);
   for (unsigned j = 0; j < last; j++) {
      unsigned c = loc + j;
      l->varmask[c / 32] |= 1u << (c % 32);
   }
   if (loc + last > l->max_loc)
      l->max_loc = loc + last;
   if ((regid & 0xff) != NOREG && l->cnt < 40) {
      unsigned i = l->cnt++;
      l->var[i].slot = slot;
      l->var[i].regid = (uint8_t)regid;
      l->var[i].compmask = compmask;
      l->var[i].loc = loc;
   }
}

/* VS output index for the FS input at slot: matched by Metal varying name
 * (air2ir3 numbers VARn per function) */
static int
vs_output_for(const struct sh *vs, const struct sh *fs, unsigned fs_slot, char *msg, unsigned msglen)
{
   if (fs_slot < VARYING_SLOT_VAR0)
      return find_output(vs, fs_slot); /* builtin slots match directly */
   const char *name = NULL;
   for (unsigned i = 0; i < fs->nb; i++)
      if (fs->b[i].kind == OSC_B_FRAGMENT_INPUT && fs->b[i].varying_slot == fs_slot - VARYING_SLOT_VAR0)
         name = osc_str(fs->f, fs->b[i].varying);
   if (!name) {
      snprintf(msg, msglen, "%s: FS input slot %u has no Metal varying name", osc_str(fs->f, fs->e->name), fs_slot);
      return -2;
   }
   for (unsigned i = 0; i < vs->nb; i++)
      if (vs->b[i].kind == OSC_B_OUT_VARYING && !(vs->b[i].flags & OSC_BF_PREDICATED_OFF) &&
          !strcmp(osc_str(vs->f, vs->b[i].varying), name))
         return find_output(vs, VARYING_SLOT_VAR0 + vs->b[i].varying_slot);
   for (const char *const *ok = fs->unlinked_ok; ok && *ok; ok++)
      if (!strcmp(*ok, name))
         return -1; /* allowed unwritten: no register */
   snprintf(msg, msglen, "varying %s is read by %s but not written by %s", name, osc_str(fs->f, fs->e->name),
            osc_str(vs->f, vs->e->name));
   return -2;
}

/* fd5_program.c link_vs() + ir3_link_shaders(pack_vs_out = true) */
static int
link_vs(struct link *l, const struct sh *vs, const struct sh *fs, char *msg, unsigned msglen)
{
   memset(l, 0, sizeof(*l));
   l->clip0_loc = l->clip1_loc = 0xff;
   for (unsigned j = 0; j < fs->nin; j++) {
      const struct osc_hw_input *in = &fs->in[j];
      if (!in->compmask || !(in->flags & OSC_IN_BARY)) /* ir3_next_varying */
         continue;
      if (in->inloc >= fs->e->total_in)
         continue;
      int k = vs_output_for(vs, fs, in->slot, msg, msglen);
      if (k == -2)
         return -1;
      if (in->slot == VARYING_SLOT_CLIP_DIST0)
         l->clip0_loc = in->inloc;
      if (in->slot == VARYING_SLOT_CLIP_DIST1)
         l->clip1_loc = in->inloc;
      link_add(l, in->slot, k >= 0 ? vs->outp[k].regid : NOREG, in->compmask, in->inloc);
   }
   memcpy(l->vs_varmask, l->varmask, sizeof(l->varmask));
   l->psize_loc = 0xff;
   uint32_t pos = output_regid(vs, VARYING_SLOT_POS), psize = output_regid(vs, VARYING_SLOT_PSIZ);
   l->pos_loc = l->max_loc;
   if (VALIDREG(pos))
      link_add(l, VARYING_SLOT_POS, pos, 0xf, l->max_loc);
   if (VALIDREG(psize)) {
      l->psize_loc = l->max_loc;
      link_add(l, VARYING_SLOT_PSIZ, psize, 0x1, l->max_loc);
   }
   if (!VALIDREG(pos)) {
      snprintf(msg, msglen, "%s: no position output", osc_str(vs->f, vs->e->name));
      return -1;
   }
   return 0;
}

/* const-file vec4 of ir3's driver params (IR3_CONST_ALLOC_DRIVER_PARAMS), -1 if none */
static int
driver_params_vec4(const struct osc_entry *e, const struct osc_file *f)
{
   unsigned n;
   const struct osc_const_alloc *a = osc_const_allocs(f, e, &n);
   for (unsigned i = 0; i < n; i++)
      if (a[i].type == OSC_CALLOC_DRIVER_PARAMS)
         return a[i].offset_vec4;
   return -1;
}

/* ------------------------------------------------------------------ checks */

static bool
uses_indirect_tex(const struct osc_entry *e)
{
   return (e->flags & (OSC_F_USES_INDIRECT_TEX | OSC_F_FB_FETCH)) || (e->tex_mask >> 16) || (e->samp_mask >> 16);
}

/* textures / samplers the stage's state must cover (hw indices) */
static void
tex_counts(const struct oa5_shader *s, unsigned *ntex, unsigned *nsamp)
{
   const struct osc_entry *e = s->e;
   unsigned nt = last_bit(e->tex_mask), ns = last_bit(e->samp_mask);
   unsigned nb;
   const struct osc_binding *b = osc_bindings(s->f, e, &nb);
   for (unsigned i = 0; i < nb; i++) {
      if (b[i].flags & (OSC_BF_UNUSED | OSC_BF_OUTPUT))
         continue;
      if (b[i].kind == OSC_B_TEXTURE && b[i].index >= 0 && (unsigned)b[i].index + 1 > nt)
         nt = b[i].index + 1;
      if (b[i].kind == OSC_B_SAMPLER && b[i].index >= 0 && (unsigned)b[i].index + 1 > ns)
         ns = b[i].index + 1;
   }
   if (e->fb_fetch_tex != 0xff && e->fb_fetch_tex + 1u > nt)
      nt = e->fb_fetch_tex + 1;
   /* every [[color(n)]] input reads slot 30 - n (caches from before air2ir3 kept the
    * slot of the last input only in fb_fetch_tex) */
   for (unsigned i = 0; i < nb; i++)
      if (b[i].kind == OSC_B_RENDER_TARGET_IN && !(b[i].flags & OSC_BF_UNUSED) && b[i].index >= 0 &&
          b[i].index <= 7 && 31u - b[i].index > nt)
         nt = 31 - b[i].index;
   unsigned ncs;
   const struct osc_const_sampler *cs = osc_const_samplers(s->f, e, &ncs);
   for (unsigned i = 0; i < ncs; i++)
      if (cs[i].hw_index + 1u > ns)
         ns = cs[i].hw_index + 1;
   if (!uses_indirect_tex(e)) {
      /* ir3 num_samp is 1:1 with what the code can reach directly */
      if (nt > 16)
         nt = 16;
      if (ns > 16)
         ns = 16;
   }
   *ntex = nt;
   *nsamp = ns;
}

uint32_t
oa5_tex_table_size(const struct oa5_shader *s)
{
   if (!s->e || !uses_indirect_tex(s->e))
      return 0;
   unsigned nt, ns;
   tex_counts(s, &nt, &ns);
   uint32_t con = (nt * 16 * 4 + 63) & ~63u;
   uint32_t samp = ((ns ? ns : 1) * 4 * 4 + 63) & ~63u;
   return con + samp;
}

int
oa5_check_pipeline(const struct oa5_pipeline *p, char *msg, unsigned msglen)
{
   struct sh vs, fs;
   struct link l;
   msg[0] = 0;
   if (!p->vs.e || p->vs.e->stage != OSC_STAGE_VERTEX || !p->fs.e || p->fs.e->stage != OSC_STAGE_FRAGMENT) {
      snprintf(msg, msglen, "need a vertex and a fragment shader");
      return -1;
   }
   sh_init(&vs, &p->vs);
   sh_init(&fs, &p->fs);
   for (int st = 0; st < 2; st++) {
      const struct osc_entry *e = st ? fs.e : vs.e;
      const char *n = osc_str(p->vs.f, e->name);
      if (e->flags & (OSC_F_USES_PRIVATE_MEM | OSC_F_USES_GLOBAL_MEM | OSC_F_USES_IMAGE | OSC_F_USES_SHARED)) {
         snprintf(msg, msglen, "%s: private/global/image/shared memory is not supported (flags %#x)", n, e->flags);
         return -1;
      }
      if ((e->flags & OSC_F_NEED_DRIVER_PARAMS) && (st || driver_params_vec4(e, p->vs.f) < 0)) {
         snprintf(msg, msglen, "%s: needs %s driver params (only the vertex stage's are implemented)", n,
                  st ? "fragment" : "unallocated");
         return -1;
      }
      if (e->constant_data_size) {
         snprintf(msg, msglen, "%s: NIR constant data UBO not implemented", n);
         return -1;
      }
      unsigned ncs;
      const struct osc_const_sampler *cs = osc_const_samplers(p->vs.f, e, &ncs);
      for (unsigned i = 0; i < ncs; i++) {
         struct oa5_sampler smp;
         char m[160];
         if (oa5_const_sampler(&cs[i], &smp, m, sizeof(m))) {
            snprintf(msg, msglen, "%s: %s", n, m);
            return -1;
         }
      }
   }
   if (vs.e->flags & OSC_F_USES_INDIRECT_TEX) {
      snprintf(msg, msglen, "VS indirect textures not implemented");
      return -1;
   }
   if (link_vs(&l, &vs, &fs, msg, msglen))
      return -1;
   for (unsigned i = 0; i < vs.nin; i++) {
      const struct osc_hw_input *in = &vs.in[i];
      if ((in->flags & OSC_IN_SYSVAL) || !in->compmask)
         continue;
      unsigned loc = in->slot - VERT_ATTRIB_GENERIC0;
      if (in->slot < VERT_ATTRIB_GENERIC0 || loc >= 31 || !p->attr[loc].format) {
         snprintf(msg, msglen, "%s reads vertex attribute %u, the vertex descriptor has none",
                  osc_str(vs.f, vs.e->name), loc);
         return -1;
      }
      if (!find_vfmt(p->attr[loc].format)) {
         snprintf(msg, msglen, "vertex format %u not supported", p->attr[loc].format);
         return -1;
      }
   }
   for (unsigned i = 0; i < p->nr_cbufs; i++)
      if (p->color_format[i] && !find_fmt(p->color_format[i])) {
         snprintf(msg, msglen, "colour attachment %u: pixel format %u not supported", i, p->color_format[i]);
         return -1;
      }
   return 0;
}

/* ------------------------------------------------------------------ A. restore */

void
oa5_emit_restore(struct oa5_ring *r)
{
   mark(r, 1);
   pkt7(r, A5E_CP_SET_RENDER_MODE, 5);
   out(r, A5E_BYPASS);
   out(r, 0), out(r, 0), out(r, 0), out(r, 0);
   reg(r, REG5_UCHE_CACHE_INVALIDATE_MIN, 5, 0, 0, 0, 0, 0x12);
   wfi(r);
   /* fd5_emit_restore: magic values as Mesa (and the blob) */
   reg1(r, REG5_HLSQ_UPDATE_CNTL, 0x000fffff);
   reg1(r, REG5_PC_RESTART_INDEX, 0xffffffff);
   reg1(r, REG5_PC_RASTER_CNTL, 0x12);
   reg(r, REG5_GRAS_SU_POINT_MINMAX, 2, 0xffc00010, 0x8);
   reg1(r, REG5_GRAS_SU_CONSERVATIVE_RAS_CNTL, 0);
   reg1(r, REG5_GRAS_SC_SCREEN_SCISSOR_CNTL, 0);
   reg1(r, REG5_SP_VS_CONFIG_MAX_CONST, 0);
   reg1(r, REG5_SP_FS_CONFIG_MAX_CONST, 0);
   reg(r, REG5_UNKNOWN_E292, 2, 0, 0);
   reg1(r, REG5_RB_MODE_CNTL, 0x42);
   reg1(r, REG5_RB_DBG_ECO_CNTL, 0x00100200);
   reg1(r, REG5_VFD_MODE_CNTL, 0);
   reg1(r, REG5_PC_MODE_CNTL, 0x1f);
   reg1(r, REG5_SP_MODE_CNTL, 0x1c);
   reg1(r, REG5_SP_DBG_ECO_CNTL, 0x800);
   reg1(r, REG5_TPL1_MODE_CNTL, 0x4c4);
   reg(r, REG5_HLSQ_TIMEOUT_THRESHOLD_0, 2, 0x80, 0);
   reg1(r, REG5_VPC_DBG_ECO_CNTL, 0x00800400);
   reg1(r, REG5_HLSQ_MODE_CNTL, 1);
   reg1(r, REG5_VPC_MODE_CNTL, 0);
   pkt7(r, A5E_CP_SET_DRAW_STATE, 3);
   out(r, 0x00040000); /* CP_SET_DRAW_STATE__0_DISABLE_ALL_GROUPS */
   out(r, 0), out(r, 0);
   reg1(r, REG5_GRAS_SU_CONSERVATIVE_RAS_CNTL, 0);
   reg1(r, REG5_GRAS_SC_BIN_CNTL, 0);
   reg1(r, REG5_VPC_FS_PRIMITIVEID_CNTL, 0xff);
   reg1(r, REG5_VPC_SO_OVERRIDE, 1);
   reg(r, REG5_VPC_SO_BUFFER_BASE(0), 3, 0, 0, 0);
   reg(r, REG5_VPC_SO_FLUSH_BASE(0), 2, 0, 0);
   reg1(r, REG5_PC_GS_PARAM, 0);
   reg1(r, REG5_PC_HS_PARAM, 0);
   reg1(r, REG5_TPL1_TP_FS_ROTATION_CNTL, 0);
   reg1(r, REG5_GRAS_CL_ARRAY_SIZE, 0);
   reg1(r, REG5_GRAS_SU_LAYERED, 0);
   reg1(r, REG5_VPC_SO_BUF_CNTL, 0);
   reg1(r, REG5_VPC_SO_BUFFER_OFFSET(0), 0);
   reg1(r, REG5_PC_GS_LAYERED, 0);
   reg1(r, REG5_UNKNOWN_E5AB, 0);
   reg1(r, REG5_UNKNOWN_E5C2, 0);
   for (unsigned i = 1; i < 4; i++)
      reg(r, REG5_VPC_SO_BUFFER_BASE(i), 3, 0, 0, 0);
   reg1(r, REG5_UNKNOWN_E5DB, 0);
   reg1(r, REG5_SP_HS_CTRL_REG0, 0);
   reg1(r, REG5_SP_GS_CTRL_REG0, 0);
   reg(r, REG5_TPL1_VS_TEX_COUNT, 4, 0, 0, 0, 0);
   reg(r, REG5_TPL1_FS_TEX_COUNT, 2, 0, 0);
   reg(r, REG5_UNKNOWN_E7C0, 3, 0, 0, 0);
   reg(r, REG5_UNKNOWN_E7C5, 3, 0, 0, 0);
   reg(r, REG5_UNKNOWN_E7CA, 3, 0, 0, 0);
   reg(r, REG5_UNKNOWN_E7CF, 3, 0, 0, 0);
   reg(r, REG5_UNKNOWN_E7D4, 3, 0, 0, 0);
   reg(r, REG5_UNKNOWN_E7D9, 3, 0, 0, 0);
   reg1(r, REG5_RB_CLEAR_CNTL, 0);
   mark(r, 2);
}

/* ------------------------------------------------------------------ B. sysmem prep */

static uint32_t
br_of(uint32_t w, uint32_t h)
{
   return F5_GRAS_SC_WINDOW_SCISSOR_BR_X(w - 1) | F5_GRAS_SC_WINDOW_SCISSOR_BR_Y(h - 1);
}

void
oa5_emit_sysmem_prep(struct oa5_ring *r, const struct oa5_framebuffer *fb)
{
   lrz_flush(r);
   pkt7(r, A5E_CP_SKIP_IB2_ENABLE_GLOBAL, 1);
   out(r, 0);
   pkt7(r, A5E_CP_EVENT_WRITE, 1);
   out(r, A5E_PC_CCU_INVALIDATE_COLOR);
   reg1(r, REG5_PC_POWER_CNTL, 0);
   reg1(r, REG5_VFD_POWER_CNTL, 0);
   wfi(r);
   reg1(r, REG5_RB_CCU_CNTL, 0x04000000); /* sysmem: fd5_gmem.c */
   reg1(r, REG5_RB_CNTL, F5_RB_CNTL_BYPASS(1));
   reg(r, REG5_GRAS_SC_WINDOW_SCISSOR_TL, 2, 0, br_of(fb->width, fb->height));
   reg(r, REG5_RB_RESOLVE_CNTL_1, 2, 0, br_of(fb->width, fb->height));
   reg1(r, REG5_RB_WINDOW_OFFSET, 0);
   reg1(r, REG5_VPC_SO_OVERRIDE, 0);
   pkt7(r, A5E_CP_SET_VISIBILITY_OVERRIDE, 1);
   out(r, 1);
   reg(r, REG5_RB_DEPTH_BUFFER_INFO, 5, 0, 0, 0, 0, 0);
   reg1(r, REG5_GRAS_SU_DEPTH_BUFFER_INFO, 0);
   reg(r, REG5_RB_DEPTH_FLAG_BUFFER_BASE, 3, 0, 0, 0);
   reg1(r, REG5_RB_STENCIL_INFO, 0);
   for (unsigned i = 0; i < 8; i++) {
      const struct oa5_surface *s = i < fb->nr_cbufs ? &fb->cbuf[i] : NULL;
      const struct fmt *f = s && s->pixel_format ? find_fmt(s->pixel_format) : NULL;
      if (s && s->pixel_format && !f)
         fail(r, "render target %u: pixel format %u not supported", i, s->pixel_format);
      if (f) {
         pkt4(r, REG5_RB_MRT_BUF_INFO(i), 5);
         if (s->tile_mode != A5E_TILE5_LINEAR && s->tile_mode != 3)
            fail(r, "render target %u: tile mode %u not supported", i, s->tile_mode);
         unsigned rt_tile = s->tile_mode && oa5_tiled_rt_tile_mode ? (oa5_tiled_rt_tile_mode & 3u) : s->tile_mode;
         out(r, F5_RB_MRT_BUF_INFO_COLOR_FORMAT(f->rb) | F5_RB_MRT_BUF_INFO_COLOR_TILE_MODE(rt_tile) |
                   F5_RB_MRT_BUF_INFO_COLOR_SWAP(f->swap) | F5_RB_MRT_BUF_INFO_COLOR_SRGB(f->srgb));
         out(r, F5_RB_MRT_PITCH(s->pitch));
         out(r, F5_RB_MRT_ARRAY_PITCH(s->layer_size ? s->layer_size : s->pitch * s->height));
         addr64(r, s->base);
         reg1(r, REG5_SP_FS_MRT_REG(i),
              F5_SP_FS_MRT_REG_COLOR_FORMAT(f->rb) | F5_SP_FS_MRT_REG_COLOR_SRGB(f->srgb));
      } else {
         reg(r, REG5_RB_MRT_BUF_INFO(i), 5, 0, 0, 0, 0, 0);
         reg1(r, REG5_SP_FS_MRT_REG(i), 0);
      }
      reg(r, REG5_RB_MRT_FLAG_BUFFER_ADDR(i), 4, 0, 0, 0, 0);
   }
   if (oa5_tiled_rt_rb_mode_cntl) {
      int tiled = 0;
      for (unsigned i = 0; i < fb->nr_cbufs && i < 8; i++)
         tiled |= fb->cbuf[i].tile_mode != A5E_TILE5_LINEAR;
      if (tiled)
         reg1(r, REG5_RB_MODE_CNTL, oa5_tiled_rt_rb_mode_cntl);
   }
   reg(r, REG5_TPL1_TP_RAS_MSAA_CNTL, 2, 0, F5_TPL1_TP_DEST_MSAA_CNTL_SAMPLES(A5E_MSAA_ONE) |
                                               F5_TPL1_TP_DEST_MSAA_CNTL_MSAA_DISABLE(1));
   reg(r, REG5_RB_RAS_MSAA_CNTL, 2, 0, F5_RB_DEST_MSAA_CNTL_SAMPLES(A5E_MSAA_ONE) |
                                         F5_RB_DEST_MSAA_CNTL_MSAA_DISABLE(1));
   reg(r, REG5_GRAS_SC_RAS_MSAA_CNTL, 2, 0, F5_GRAS_SC_DEST_MSAA_CNTL_SAMPLES(A5E_MSAA_ONE) |
                                               F5_GRAS_SC_DEST_MSAA_CNTL_MSAA_DISABLE(1));
   mark(r, 3);
}

/* ------------------------------------------------------------------ C. draw state */

struct stage {
   const struct sh *s;
   unsigned constlen, instrlen, constoff, instroff; /* constlen in 4 x vec4 */
};

static uint32_t
blend_factor(uint8_t mtl)
{
   static const uint32_t map[] = {
      A5E_FACTOR_ZERO, A5E_FACTOR_ONE, A5E_FACTOR_SRC_COLOR, A5E_FACTOR_ONE_MINUS_SRC_COLOR, A5E_FACTOR_SRC_ALPHA,
      A5E_FACTOR_ONE_MINUS_SRC_ALPHA, A5E_FACTOR_DST_COLOR, A5E_FACTOR_ONE_MINUS_DST_COLOR, A5E_FACTOR_DST_ALPHA,
      A5E_FACTOR_ONE_MINUS_DST_ALPHA, A5E_FACTOR_SRC_ALPHA_SATURATE, A5E_FACTOR_CONSTANT_COLOR,
      A5E_FACTOR_ONE_MINUS_CONSTANT_COLOR, A5E_FACTOR_CONSTANT_ALPHA, A5E_FACTOR_ONE_MINUS_CONSTANT_ALPHA,
      A5E_FACTOR_SRC1_COLOR, A5E_FACTOR_ONE_MINUS_SRC1_COLOR, A5E_FACTOR_SRC1_ALPHA,
      A5E_FACTOR_ONE_MINUS_SRC1_ALPHA,
   };
   return mtl < sizeof(map) / sizeof(map[0]) ? map[mtl] : A5E_FACTOR_ZERO;
}

static uint32_t
blend_op(uint8_t mtl)
{
   switch (mtl) {
   case 1: return A5E_BLEND_SRC_MINUS_DST;
   case 2: return A5E_BLEND_DST_MINUS_SRC;
   case 3: return A5E_BLEND_MIN_DST_SRC;
   case 4: return A5E_BLEND_MAX_DST_SRC;
   default: return A5E_BLEND_DST_PLUS_SRC;
   }
}

static uint32_t
mtl_write_mask(uint8_t m)
{
   /* MTLColorWriteMask R=8 G=4 B=2 A=1 -> RGBA bits 0..3 */
   return ((m >> 3) & 1) | ((m >> 1) & 2) | ((m << 1) & 4) | ((m << 3) & 8);
}

static uint32_t
tex_wrap(struct oa5_ring *r, uint8_t mode, bool *border)
{
   switch (mode) {
   case 0: return A5E_A5XX_TEX_CLAMP_TO_EDGE;
   case 1: return A5E_A5XX_TEX_MIRROR_CLAMP;
   case 2: return A5E_A5XX_TEX_REPEAT;
   case 3: return A5E_A5XX_TEX_MIRROR_REPEAT;
   case 4: /* ClampToZero */
   case 5: /* ClampToBorderColor */
      *border = true;
      return A5E_A5XX_TEX_CLAMP_TO_BORDER;
   default:
      fail(r, "sampler address mode %u", mode);
      return 0;
   }
}

static uint32_t
tex_filter(uint8_t f, unsigned aniso)
{
   return f ? (aniso ? A5E_A5XX_TEX_ANISO : A5E_A5XX_TEX_LINEAR) : A5E_A5XX_TEX_NEAREST;
}

#define OA5_LOD_MAX (4095.0f / 256.0f)

/* fd5_sampler_state_create */
void
oa5_sampler_words(struct oa5_ring *r, const struct oa5_sampler *s, uint32_t bcolor, uint32_t d[4], bool *border)
{
   if (!s) { /* fd5 dummy_sampler */
      d[0] = 0, d[1] = 0, d[2] = F5_A5XX_TEX_SAMP_2_BCOLOR_OFFSET(bcolor), d[3] = 0;
      return;
   }
   unsigned a = s->max_anisotropy > 1 ? s->max_anisotropy >> 1 : 0;
   if (a > 8)
      a = 8;
   unsigned aniso = last_bit(a);
   bool b = false;
   d[0] = F5_A5XX_TEX_SAMP_0_MIPFILTER_LINEAR_NEAR(s->mip_filter == 2) |
          F5_A5XX_TEX_SAMP_0_XY_MAG(tex_filter(s->mag_filter, aniso)) |
          F5_A5XX_TEX_SAMP_0_XY_MIN(tex_filter(s->min_filter, aniso)) | F5_A5XX_TEX_SAMP_0_ANISO(aniso) |
          F5_A5XX_TEX_SAMP_0_WRAP_S(tex_wrap(r, s->s, &b)) | F5_A5XX_TEX_SAMP_0_WRAP_T(tex_wrap(r, s->t, &b)) |
          F5_A5XX_TEX_SAMP_0_WRAP_R(tex_wrap(r, s->r, &b)) | F5_A5XX_TEX_SAMP_0_LOD_BIAS(0.0f);
   d[1] = F5_A5XX_TEX_SAMP_1_CUBEMAPSEAMLESSFILTOFF(!s->seamless_cube) |
          F5_A5XX_TEX_SAMP_1_UNNORM_COORDS(s->unnormalized);
   /* MIN_LOD / MAX_LOD are 12-bit ufixed (radix 8): 0 .. 4095/256. Gallium never passes more
    * (max_lod is clamped to the view's levels); Metal's lodMaxClamp defaults to FLT_MAX */
   float lmin = s->lod_min > 0 ? s->lod_min : 0, lmax = s->lod_max > 0 ? s->lod_max : 0;
   if (lmin > OA5_LOD_MAX)
      lmin = OA5_LOD_MAX;
   if (lmax > OA5_LOD_MAX)
      lmax = OA5_LOD_MAX;
   if (s->mip_filter)
      d[1] |= F5_A5XX_TEX_SAMP_1_MIN_LOD(lmin) | F5_A5XX_TEX_SAMP_1_MAX_LOD(lmax);
   else /* a slightly > 0 LOD clamp so the HW can pick min vs mag filter */
      d[1] |= F5_A5XX_TEX_SAMP_1_MIN_LOD(lmin < 0.125f ? lmin : 0.125f) |
              F5_A5XX_TEX_SAMP_1_MAX_LOD(lmax < 0.125f ? lmax : 0.125f);
   if (s->compare)
      d[1] |= F5_A5XX_TEX_SAMP_1_COMPARE_FUNC(s->compare); /* MTLCompareFunction = adreno_compare_func */
   d[2] = F5_A5XX_TEX_SAMP_2_BCOLOR_OFFSET(bcolor);
   d[3] = 0;
   if (b && s->border_color > 2)
      fail(r, "sampler border colour %u", s->border_color);
   *border |= b;
}

bool
oa5_sampler_uses_border(const struct oa5_sampler *s)
{
   /* MTLSamplerAddressMode: 4 ClampToZero, 5 ClampToBorderColor */
   return s && (s->s == 4 || s->s == 5 || s->t == 4 || s->t == 5 || s->r == 4 || s->r == 5);
}

/* fd5_emit.c setup_border_colors for an RGBA border colour (MTLSamplerBorderColor), identity
 * format swizzle: the hardware picks the member that matches the texture format */
void
oa5_border_entry(const struct oa5_sampler *s, void *entry)
{
   uint8_t *e = (uint8_t *)entry;
   memset(e, 0, OA5_BORDER_COLOR_SIZE);
   if (!s || !oa5_sampler_uses_border(s))
      return;
   /* ClampToZero reads transparent black whatever border_color says */
   bool zero = !(s->s == 5 || s->t == 5 || s->r == 5);
   unsigned bc = zero ? 0 : s->border_color;
   if (bc == 0)
      return;
   for (unsigned c = 0; c < 4; c++) {
      unsigned one = c == 3 || bc == 2; /* opaque black: (0, 0, 0, 1), opaque white: (1, 1, 1, 1) */
      uint32_t fp32 = one ? 0x3f800000u : 0, rgb565 = 0, rgb5a1 = 0, rgba4 = 0, rgb10a2 = 0;
      uint16_t fp16 = one ? 0x3c00 : 0;
      memcpy(e + 4 * c, &fp32, 4);                           /* fp32[4] */
      uint16_t ui16 = one ? 0xffff : 0, si16 = one ? 0x7fff : 0;
      memcpy(e + 16 + 2 * c, &ui16, 2);                      /* ui16[4] */
      memcpy(e + 24 + 2 * c, &si16, 2);                      /* si16[4] */
      memcpy(e + 32 + 2 * c, &fp16, 2);                      /* fp16[4] */
      memcpy(e + 64 + 2 * c, &fp16, 2);                      /* srgb[4] (clamped fp16) */
      e[48 + c] = one ? 0xff : 0;                            /* ui8[4] */
      e[52 + c] = one ? 0x7f : 0;                            /* si8[4] */
      if (c == 1)
         rgb565 = one ? 0x3fu << 5 : 0;
      else if (c < 3)
         rgb565 = one ? 0x1fu << (c ? 11 : 0) : 0;
      rgb5a1 = c == 3 ? (one ? 0x8000u : 0) : (one ? 0x1fu << (c * 5) : 0);
      rgb10a2 = c == 3 ? (one ? 3u << 30 : 0) : (one ? 0x3ffu << (c * 10) : 0);
      rgba4 = one ? 0xfu << (c * 4) : 0;
      uint16_t v16;
      memcpy(&v16, e + 40, 2), v16 |= (uint16_t)rgb565, memcpy(e + 40, &v16, 2);
      memcpy(&v16, e + 42, 2), v16 |= (uint16_t)rgb5a1, memcpy(e + 42, &v16, 2);
      memcpy(&v16, e + 44, 2), v16 |= (uint16_t)rgba4, memcpy(e + 44, &v16, 2);
      uint32_t v32;
      memcpy(&v32, e + 56, 4), v32 |= rgb10a2, memcpy(e + 56, &v32, 4);
      if (c == 0) {
         v32 = one ? 0xffffffu : 0;
         memcpy(e + 60, &v32, 4);                            /* z24 */
      }
   }
}

int
oa5_const_sampler(const struct osc_const_sampler *cs, struct oa5_sampler *o, char *msg, unsigned msglen)
{
   memset(o, 0, sizeof(*o));
   if (!(cs->flags & OSC_CS_DECODED)) {
      snprintf(msg, msglen, "constexpr sampler s#%u: AIR state %#llx not decoded", cs->hw_index,
               (unsigned long long)cs->packed_state);
      return -1;
   }
   if (cs->min_filter > 1 || cs->mag_filter > 1 || cs->mip_filter > 2) {
      snprintf(msg, msglen, "constexpr sampler s#%u: filter %u/%u/%u (bicubic is not supported)", cs->hw_index,
               cs->min_filter, cs->mag_filter, cs->mip_filter);
      return -1;
   }
   if (cs->reduction) {
      snprintf(msg, msglen, "constexpr sampler s#%u: min/max reduction is not supported", cs->hw_index);
      return -1;
   }
   if (cs->s > 5 || cs->t > 5 || cs->r > 5 || cs->border_color > 2 || !cs->max_anisotropy || cs->max_anisotropy > 16) {
      snprintf(msg, msglen, "constexpr sampler s#%u: bad record", cs->hw_index);
      return -1;
   }
   o->min_filter = cs->min_filter, o->mag_filter = cs->mag_filter, o->mip_filter = cs->mip_filter;
   o->s = cs->s, o->t = cs->t, o->r = cs->r;
   o->max_anisotropy = cs->max_anisotropy;
   /* compare_func::none and ::never both leave COMPARE_FUNC 0 (fd5 sets it only with a compare mode) */
   o->compare = cs->compare == OSC_CS_NO_COMPARE ? 0 : cs->compare;
   o->unnormalized = !cs->normalized;
   o->seamless_cube = true; /* Metal cube sampling is seamless */
   o->border_color = cs->border_color;
   o->lod_min = cs->lod_min;
   o->lod_max = cs->lod_max;
   return 0;
}

/* constexpr samplers left out of a slot one of the function's [[sampler(n)]] arguments has (stale caches,
 * oa5_stage_samplers); statistics only, not synchronised */
unsigned oa5_csamp_collisions;
unsigned oa5_tiled_rt_rb_mode_cntl;
unsigned oa5_tiled_rt_tile_mode;

int
oa5_stage_samplers(const struct osc_file *f, const struct osc_entry *e, const struct oa5_sampler *const bound[16],
                   const struct oa5_sampler *const over[16], struct oa5_sampler store[16],
                   const struct oa5_sampler *out[32], char *msg, unsigned msglen)
{
   for (unsigned i = 0; i < 32; i++)
      out[i] = i < 16 ? bound[i] : NULL;
   unsigned ncs;
   const struct osc_const_sampler *cs = osc_const_samplers(f, e, &ncs);
   if (ncs > 16) {
      snprintf(msg, msglen, "%s: %u constexpr samplers", osc_str(f, e->name), ncs);
      return -1;
   }
   /* the slots of the function's own [[sampler(n)]] arguments. A cache from before air2ir3 read
    * function-constant arguments (!"air.function_constant" before !"air.sampler") gave constexpr
    * samplers those slots too: fixed_frag_lph_c{ph,pf}'s three took 0..2, over img_samp_0/1, so
    * every image layer sampled through CA's nearest "unused_sampler" (boot 150's blocky blurs).
    * There the sampler the app bound wins (image sampling is what those shaders do; the
    * constexpr ones serve LUTs and an unused placeholder), counted in oa5_csamp_collisions. */
   uint16_t arg_slots = 0;
   if (ncs) {
      unsigned nb;
      const struct osc_binding *bb = osc_bindings(f, e, &nb);
      for (unsigned i = 0; i < nb; i++)
         if (bb[i].kind == OSC_B_SAMPLER && !(bb[i].flags & (OSC_BF_UNUSED | OSC_BF_OUTPUT)) && bb[i].index >= 0 &&
             bb[i].index < 16)
            arg_slots |= (uint16_t)(1u << bb[i].index);
   }
   for (unsigned i = 0; i < ncs; i++) {
      unsigned k = i;
      /* air2ir3 puts constexpr samplers in sampler slots no [[sampler(n)]] argument uses. The
       * A5xx has 16 slots: a cache from before that (s#16 + k) read slot k on hardware (shader
       * sweep, boot 92), so it is refused */
      if (cs[i].hw_index >= 16) {
         snprintf(msg, msglen, "%s: constexpr sampler at s#%u (cache from before 16-slot samplers: rebuild it)",
                  osc_str(f, e->name), cs[i].hw_index);
         return -1;
      }
      if (over && over[k]) {
         out[cs[i].hw_index] = over[k];
         continue;
      }
      if ((arg_slots >> cs[i].hw_index) & 1u) {
         oa5_csamp_collisions++;
         if (bound[cs[i].hw_index])
            continue; /* the app's sampler stays in its slot */
      }
      char m[160];
      if (oa5_const_sampler(&cs[i], &store[k], m, sizeof(m))) {
         snprintf(msg, msglen, "%s: %s", osc_str(f, e->name), m);
         return -1;
      }
      out[cs[i].hw_index] = &store[k];
   }
   return 0;
}

static uint32_t
tex_swiz(const struct fmt *f, uint32_t sw, unsigned i)
{
   /* MTLTextureSwizzle: 0 zero, 1 one, 2 red, 3 green, 4 blue, 5 alpha */
   uint8_t c = sw ? (sw >> (8 * i)) & 0xff : 2 + i;
   switch (c) {
   case 0: return A5E_A5XX_TEX_ZERO;
   case 1: return A5E_A5XX_TEX_ONE;
   default: return f->swiz[(c - 2) & 3];
   }
}

/* fd5_sampler_view_create + fill_tex_const (2D / 2D array, linear) */
static void
tex_words(struct oa5_ring *r, const struct oa5_texture *t, uint32_t d[12])
{
   memset(d, 0, 12 * 4);
   if (!t)
      return; /* fd5 dummy_view */
   const struct fmt *f = find_fmt(t->pixel_format);
   if (!f) {
      fail(r, "texture pixel format %u not supported", t->pixel_format);
      return;
   }
   if (t->texture_type != 2 && t->texture_type != 3) {
      fail(r, "texture type %u not supported", t->texture_type);
      return;
   }
   unsigned levels = t->mip_levels ? t->mip_levels : 1;
   if (t->tile_mode != A5E_TILE5_LINEAR && t->tile_mode != 3) {
      fail(r, "texture tile mode %u not supported", t->tile_mode);
      return;
   }
   d[0] = F5_A5XX_TEX_CONST_0_TILE_MODE(t->tile_mode) | F5_A5XX_TEX_CONST_0_SWIZ_X(tex_swiz(f, t->swizzle, 0)) |
          F5_A5XX_TEX_CONST_0_SWIZ_Y(tex_swiz(f, t->swizzle, 1)) |
          F5_A5XX_TEX_CONST_0_SWIZ_Z(tex_swiz(f, t->swizzle, 2)) |
          F5_A5XX_TEX_CONST_0_SWIZ_W(tex_swiz(f, t->swizzle, 3)) | F5_A5XX_TEX_CONST_0_MIPLVLS(levels - 1) |
          F5_A5XX_TEX_CONST_0_SAMPLES(A5E_MSAA_ONE) | F5_A5XX_TEX_CONST_0_FMT(f->tex) |
          F5_A5XX_TEX_CONST_0_SWAP(A5E_WZYX) | F5_A5XX_TEX_CONST_0_SRGB(f->srgb);
   d[1] = F5_A5XX_TEX_CONST_1_WIDTH(t->width) | F5_A5XX_TEX_CONST_1_HEIGHT(t->height);
   /* fd5_layout: pitchalign = cpp_shift + 6 (64 texels), field = pitchalign - 6. The field
    * promises that alignment: with PITCHALIGN 2 and a 128-byte pitch the TP walked rows
    * 256 bytes apart (shader sweep, boot 88). A pitch Mesa's layout would not produce
    * gets field 0 (64 bytes), as the fb-read descriptor below, which works with 128. */
   if (t->pitch & 63) {
      fail(r, "texture pitch %u: not a multiple of 64 bytes", t->pitch);
      return;
   }
   /* TEX_CONST_4.BASE_LO is bits [31:5] (shr 5): the low five bits of the base do not exist.
    * The BO's own address is page aligned; IOSurface planes start at the plane offset inside
    * an import, which surface.c only uses when it is 64-byte aligned (else the copy path). */
   if (t->base.bo != OA5_NO_BO && (t->base.offset & 31)) {
      fail(r, "texture base offset 0x%llx: not 32-byte aligned (TEX_CONST_4 BASE_LO [31:5])",
           (unsigned long long)t->base.offset);
      return;
   }
   unsigned pitchalign = t->pitch % (64u << f->cpp_shift) ? 0 : f->cpp_shift;
   if (t->tile_mode) {
      /* fdl5_layout_image: a tiled level's pitch is aligned to 1 << (cpp_shift + 6), + 7 below
       * 4-byte texels; the field is that log2 - 6 (fd5_texture.c) */
      pitchalign = f->cpp_shift + (f->cpp_shift < 2 ? 1u : 0u);
      if (t->pitch % (64u << pitchalign) || (t->base.offset & 4095)) {
         fail(r, "tiled texture: pitch %u not a multiple of %u bytes, or base not 4 KB aligned", t->pitch,
              64u << pitchalign);
         return;
      }
   }
   d[2] = F5_A5XX_TEX_CONST_2_PITCHALIGN(pitchalign) | F5_A5XX_TEX_CONST_2_PITCH(t->pitch) |
          F5_A5XX_TEX_CONST_2_TYPE(A5E_A5XX_TEX_2D);
   d[3] = F5_A5XX_TEX_CONST_3_ARRAY_PITCH(t->layer_size);
   d[5] = F5_A5XX_TEX_CONST_5_DEPTH(t->texture_type == 3 ? t->array_length : 1);
   d[6] = F5_A5XX_TEX_CONST_6_MIN_LOD_CLAMP(0.0f);
}

int
oa5_texture_words(const struct oa5_texture *t, uint64_t iova, uint32_t d[12], char *msg, unsigned msglen)
{
   struct oa5_ring r;
   memset(&r, 0, sizeof(r));
   tex_words(&r, t, d);
   if (r.error) {
      if (msg && msglen)
         snprintf(msg, msglen, "%s", r.msg);
      return -1;
   }
   if (t) {
      d[4] = (uint32_t)iova;
      d[5] |= (uint32_t)(iova >> 32);
   }
   return 0;
}

/* render target read as a texture (fd5_gmem.c patch_fb_read, sysmem) */
static void
fb_read_words(struct oa5_ring *r, const struct oa5_framebuffer *fb, unsigned rt, uint32_t d[12])
{
   memset(d, 0, 12 * 4);
   if (rt >= fb->nr_cbufs || !fb->cbuf[rt].pixel_format)
      return;
   const struct oa5_surface *s = &fb->cbuf[rt];
   const struct fmt *f = find_fmt(s->pixel_format);
   if (!f) {
      fail(r, "fb read: pixel format %u", s->pixel_format);
      return;
   }
   d[0] = F5_A5XX_TEX_CONST_0_FMT(f->tex) | F5_A5XX_TEX_CONST_0_SAMPLES(A5E_MSAA_ONE) |
          F5_A5XX_TEX_CONST_0_SRGB(f->srgb) | F5_A5XX_TEX_CONST_0_TILE_MODE(s->tile_mode) |
          F5_A5XX_TEX_CONST_0_SWIZ_X(f->swiz[0]) | F5_A5XX_TEX_CONST_0_SWIZ_Y(f->swiz[1]) |
          F5_A5XX_TEX_CONST_0_SWIZ_Z(f->swiz[2]) | F5_A5XX_TEX_CONST_0_SWIZ_W(f->swiz[3]);
   d[1] = F5_A5XX_TEX_CONST_1_WIDTH(fb->width) | F5_A5XX_TEX_CONST_1_HEIGHT(fb->height);
   /* a tiled target: PITCHALIGN as tex_words gives a tiled texture (fdl5_layout_image) */
   unsigned pa = s->tile_mode ? f->cpp_shift + (f->cpp_shift < 2 ? 1u : 0u) : 0u;
   d[2] = F5_A5XX_TEX_CONST_2_TYPE(A5E_A5XX_TEX_2D) | F5_A5XX_TEX_CONST_2_PITCH(s->pitch) |
          F5_A5XX_TEX_CONST_2_PITCHALIGN(pa);
   d[3] = F5_A5XX_TEX_CONST_3_ARRAY_PITCH(s->layer_size ? s->layer_size : s->pitch * s->height);
   d[5] = F5_A5XX_TEX_CONST_5_DEPTH(1);
}

/* emit_textures (direct) / emit_textures_indirect */
/* textures / samplers as CP_LOAD_STATE4 ST4_CONSTANTS / ST4_SHADER (fd5 emit_textures) */
static void
emit_direct_tex(struct oa5_ring *r, uint32_t block, const struct oa5_stage_bindings *b,
                const struct oa5_sampler *const samp[32], unsigned bcolor_base, unsigned nt, unsigned ns, bool *border)
{
   if (ns) {
      load_state4_direct(r, block, A5E_ST4_SHADER, ns, 0, 4 * ns);
      for (unsigned i = 0; i < ns; i++) {
         uint32_t d[4];
         oa5_sampler_words(r, samp[i], bcolor_base + i, d, border);
         for (unsigned k = 0; k < 4; k++)
            out(r, d[k]);
      }
   }
   if (nt) {
      load_state4_direct(r, block, A5E_ST4_CONSTANTS, nt, 0, 12 * nt);
      for (unsigned i = 0; i < nt; i++) {
         const struct oa5_texture *t = b->textures[i];
         uint32_t d[12];
         tex_words(r, t, d);
         for (unsigned k = 0; k < 4; k++)
            out(r, d[k]);
         if (t) {
            reloc(r, t->base, false, 0);
            reloc(r, t->base, true, d[5]);
         } else {
            out(r, d[4]);
            out(r, d[5]);
         }
         for (unsigned k = 6; k < 12; k++)
            out(r, d[k]);
      }
   }
}

static bool
emit_textures(struct oa5_ring *r, const struct oa5_framebuffer *fb, const struct oa5_shader *s,
              const struct oa5_stage_bindings *b, bool fs, unsigned bcolor_base, const struct oa5_mem *bmem,
              unsigned *count_out)
{
   bool border = false;
   uint32_t block = fs ? A5E_SB4_FS_TEX : A5E_SB4_VS_TEX;
   unsigned nt, ns;
   tex_counts(s, &nt, &ns);
   *count_out = nt;
   const struct osc_entry *e = s->e;
   struct oa5_sampler cstore[16];
   const struct oa5_sampler *samp[32];
   char m[192];
   if (oa5_stage_samplers(s->f, e, b->samplers, b->const_samplers, cstore, samp, m, sizeof(m))) {
      fail(r, "%s", m);
      return false;
   }
   /* fd5 setup_border_colors: one entry per sampler slot, from bcolor_base */
   for (unsigned i = 0; i < ns; i++) {
      if (!oa5_sampler_uses_border(samp[i]))
         continue;
      if (bmem->cpu && bmem->size >= OA5_BORDER_COLOR_SIZE * (bcolor_base + i + 1))
         oa5_border_entry(samp[i], (uint8_t *)bmem->cpu + OA5_BORDER_COLOR_SIZE * (bcolor_base + i));
      else if (samp[i]->border_color && (samp[i]->s == 5 || samp[i]->t == 5 || samp[i]->r == 5))
         fail(r, "%s: border colour %u needs CPU-visible ds->border memory", osc_str(s->f, e->name),
              samp[i]->border_color);
   }
   bool indirect = uses_indirect_tex(e);
   if (indirect) {
      /* the direct state too, for the plain t#/s# forms the code may use next to (or instead
       * of) sam.s2en: boot 111's specialised image layer (fixed_frag_lph_cph TimgA2Xhf_Isrc,
       * flagged FB_FETCH by its [[color(0)]] argument, reading t#3/s#0) drew nothing with the
       * descriptors in the table only. Slots 0..15, as many as the code can reach directly. */
      unsigned dt = nt < 16 ? nt : 16, dsn = ns < 16 ? ns : 16;
      emit_direct_tex(r, block, b, samp, bcolor_base, dt, dsn, &border);
   } else {
      emit_direct_tex(r, block, b, samp, bcolor_base, nt, ns, &border);
      return border;
   }
   /* indirect: twelve-dword descriptors at a sixteen-dword stride in memory,
    * read by sam.s2en through TPL1_xS_TEX_CONST/SAMP (the plain forms: the direct state above) */
   uint32_t con_bytes = (nt * 64 + 63) & ~63u;
   uint32_t samp_bytes = ((ns ? ns : 1) * 16 + 63) & ~63u;
   if (!b->tex_table.cpu || b->tex_table.size < con_bytes + samp_bytes) {
      fail(r, "%s: indirect textures need a %u-byte tex_table", osc_str(s->f, e->name), con_bytes + samp_bytes);
      return false;
   }
   uint32_t *con = (uint32_t *)b->tex_table.cpu, *sp = con + con_bytes / 4;
   memset(con, 0, con_bytes + samp_bytes);
   for (unsigned i = 0; i < ns; i++)
      oa5_sampler_words(r, samp[i], bcolor_base + i, sp + 4 * i, &border);
   for (unsigned i = 0; i < nt; i++) {
      uint32_t *d = con + 16 * i;
      const struct oa5_texture *t = b->textures[i];
      if (e->fb_fetch_tex != 0xff && !t && i >= 23 && i <= 30 && 30 - i < fb->nr_cbufs) { /* [[color(30 - i)]] */
         fb_read_words(r, fb, 30 - i, d);
         uint64_t iova = (r->iova && fb->cbuf[30 - i].base.bo != OA5_NO_BO ? r->iova(r->priv, fb->cbuf[30 - i].base.bo)
                                                                           : 0) + fb->cbuf[30 - i].base.offset;
         d[4] = (uint32_t)iova;
         d[5] |= (uint32_t)(iova >> 32);
         continue;
      }
      tex_words(r, t, d);
      if (t) {
         uint64_t iova = (r->iova && t->base.bo != OA5_NO_BO ? r->iova(r->priv, t->base.bo) : 0) + t->base.offset;
         d[4] = (uint32_t)iova;
         d[5] |= (uint32_t)(iova >> 32);
      }
   }
   pkt4(r, fs ? REG5_TPL1_FS_TEX_CONST : REG5_TPL1_VS_TEX_CONST, 2);
   addr64(r, b->tex_table.gpu);
   pkt4(r, fs ? REG5_TPL1_FS_TEX_SAMP : REG5_TPL1_VS_TEX_SAMP, 2);
   addr64(r, addr_add(b->tex_table.gpu, con_bytes));
   return border;
}

/* SIZE bytes of zeros at const byte offset OFF (both vec4 aligned) */
static void
emit_zero_consts(struct oa5_ring *r, uint32_t block, uint32_t off, uint32_t size)
{
   load_state4_direct(r, block, A5E_ST4_CONSTANTS, size / 16, off / 16, size / 4);
   for (uint32_t k = 0; k < size; k += 4)
      out(r, 0);
}

/* ir3_emit_user_consts + immediates (ir3_const.h), as CP_LOAD_STATE4 ST4_CONSTANTS */
static void
emit_consts(struct oa5_ring *r, const struct oa5_shader *src, const struct oa5_stage_bindings *b, bool fs)
{
   struct sh s;
   sh_init(&s, src);
   uint32_t block = fs ? A5E_SB4_FS_SHADER : A5E_SB4_VS_SHADER;
   uint32_t limit = 16 * s.e->constlen;
   for (unsigned i = 0; i < s.nubo; i++) {
      const struct osc_ubo_push *u = &s.ubo[i];
      uint32_t off = u->const_offset, size = u->end - u->start;
      if (limit <= off)
         continue;
      if (size > limit - off)
         size = limit - off;
      if ((off | size | u->start) & 15) {
         fail(r, "unaligned push range");
         return;
      }
      const struct oa5_buffer *buf = u->buffer < 31 ? &b->buffers[u->buffer] : NULL;
      if (!buf || (!buf->cpu && buf->gpu.bo == OA5_NO_BO)) {
         /* unbound: zeros, what an ldc through emit_ubos' zero-size descriptor reads. The shader
          * reads it only behind a branch the draw does not take (air2ir3 -ubo-speculate-all
          * pushes such loads, docs/metal-shader-perf.md 3.1); a top-level read of an unbound
          * buffer is undefined in Metal */
         emit_zero_consts(r, block, off, size);
         continue;
      }
      if (buf->cpu) {
         load_state4_direct(r, block, A5E_ST4_CONSTANTS, size / 16, off / 16, size / 4);
         for (uint32_t k = 0; k < size; k += 4) {
            uint32_t v = 0, at = u->start + k;
            if (at + 4 <= buf->size)
               memcpy(&v, (const uint8_t *)buf->cpu + at, 4);
            else if (at < buf->size)
               memcpy(&v, (const uint8_t *)buf->cpu + at, buf->size - at);
            out(r, v);
         }
      } else {
         /* ir3_emit_const_bo style: the CP reads the range itself, clamped to the bound length
          * (whole vec4s) as the CPU path is; the rest is zeros */
         uint32_t avail = buf->size > u->start ? (buf->size - u->start) & ~15u : 0;
         uint32_t n = avail < size ? avail : size;
         if (n)
            load_state4_indirect(r, block, A5E_ST4_CONSTANTS, n / 16, off / 16, addr_add(buf->gpu, u->start));
         if (n < size)
            emit_zero_consts(r, block, off + n, size - n);
      }
   }
   if (s.e->imm_count) {
      const uint32_t *v = osc_immediates(s.f, s.e);
      unsigned base = s.e->imm_base_vec4, nvec = (s.e->imm_count + 3) / 4;
      if (base + nvec > s.e->constlen)
         nvec = s.e->constlen > base ? s.e->constlen - base : 0;
      if (nvec) {
         load_state4_direct(r, block, A5E_ST4_CONSTANTS, nvec, base, 4 * nvec);
         for (unsigned k = 0; k < 4 * nvec; k++)
            out(r, k < s.e->imm_count ? v[k] : 0);
      }
   }
}

/* emit_ubos: SB4_UBO addresses + sizes for ldc */
static void
emit_ubos(struct oa5_ring *r, const struct oa5_shader *s, const struct oa5_stage_bindings *b, bool fs)
{
   unsigned count = s->e->num_ubos;
   if (last_bit(s->e->ldc_ubo_mask) > count)
      count = last_bit(s->e->ldc_ubo_mask);
   if (!count)
      return;
   if (count > 31) {
      fail(r, "too many UBOs");
      return;
   }
   load_state4_direct(r, A5E_SB4_UBO, A5E_ST4_UBO, count, fs ? FD5_FS_UBO_ADDR_DST_OFF : FD5_VS_UBO_ADDR_DST_OFF,
                      2 * count);
   for (unsigned i = 0; i < count; i++)
      addr64(r, b->buffers[i].gpu);
   unsigned units = (count + 3) / 4;
   load_state4_direct(r, A5E_SB4_UBO, A5E_ST4_CONSTANTS, units, fs ? FD5_FS_UBO_SIZE_DST_OFF : FD5_VS_UBO_SIZE_DST_OFF,
                      2 * units);
   for (unsigned i = 0; i < units * 2; i++) {
      uint32_t dw = 0;
      for (unsigned j = 0; j < 2; j++) {
         unsigned u = i * 2 + j;
         if (u < count && b->buffers[u].gpu.bo != OA5_NO_BO) {
            uint32_t v = (b->buffers[u].size + 15) / 16;
            dw |= (v > 0xffff ? 0xffff : v) << (16 * j);
         }
      }
      out(r, dw);
   }
}

/* emit_ssbos: SB4_SSBO is shared by the graphics stages */
static void
emit_ssbos(struct oa5_ring *r, const struct oa5_pipeline *p, const struct oa5_draw_state *ds)
{
   uint32_t vm = p->vs.e->ssbo_mask, fm = p->fs.e->ssbo_mask;
   unsigned count = last_bit(vm | fm);
   if (!count)
      return;
   const struct oa5_buffer *buf[32];
   for (unsigned i = 0; i < count; i++) {
      const struct oa5_buffer *a = &ds->vs.buffers[i], *f = &ds->fs.buffers[i];
      buf[i] = (fm >> i & 1) ? f : a;
      if ((vm >> i & 1) && (fm >> i & 1) && memcmp(&a->gpu, &f->gpu, sizeof(a->gpu)))
         fail(r, "device buffer %u bound differently in VS and FS (shared SSBO state)", i);
   }
   load_state4_direct(r, A5E_SB4_SSBO, A5E_ST4_CONSTANTS, count, 0, 2 * count);
   for (unsigned i = 0; i < count; i++) {
      unsigned sz = (buf[i]->size + 3) / 4; /* dwords, overflowing from WIDTH into HEIGHT */
      out(r, F5_A5XX_SSBO_1_0_WIDTH(sz & 0xffff));
      out(r, F5_A5XX_SSBO_1_1_HEIGHT(sz >> 16));
   }
   load_state4_direct(r, A5E_SB4_SSBO, A5E_ST4_UBO, count, 0, 2 * count);
   for (unsigned i = 0; i < count; i++)
      addr64(r, buf[i]->gpu);
}

static void
emit_program(struct oa5_ring *r, const struct oa5_pipeline *p, const struct sh *vs, const struct sh *fs,
             struct link *l)
{
   struct stage st[5]; /* VS FS HS DS GS */
   memset(st, 0, sizeof(st));
   st[0].s = vs;
   st[1].s = fs;
   for (unsigned i = 0; i < 2; i++) {
      st[i].constlen = st[i].s->e->constlen / 4;
      st[i].instrlen = st[i].s->e->instrlen;
   }
   /* setup_stages: VS + FS > 64 units -> run one or both from memory */
   if (st[0].instrlen + st[1].instrlen > 64) {
      if (st[1].instrlen < 64)
         st[0].instrlen = 0;
      else if (st[0].instrlen < 64)
         st[1].instrlen = 0;
      else
         st[0].instrlen = st[1].instrlen = 0;
   }
   unsigned constoff = 0;
   for (unsigned i = 0; i < 5; i++) {
      st[i].constoff = constoff;
      constoff += st[i].constlen;
   }
   st[0].instroff = 0;
   st[1].instroff = 64 - st[1].instrlen;
   st[2].instroff = st[3].instroff = st[4].instroff = st[1].instroff;

   bool two_quads = (p->compat & OA5_COMPAT_FS_TWO_QUADS) || !(fs->e->flags & OSC_F_DOUBLE_THREADSIZE);
   uint32_t fssz = two_quads ? A5E_TWO_QUADS : A5E_FOUR_QUADS;
   /* the hardware vertex id is zero-based (VFD_INDEX_OFFSET not added): ir3 calls it
    * VERTEX_ID_ZERO_BASE; air2ir3 adds the base itself (driver param vtxid_base,
    * oa5_emit_draw). A raw VERTEX_ID input is the same register. */
   uint32_t vertex_regid = sysval_regid(vs, SV_VERTEX_ID_ZERO_BASE);
   if (vertex_regid == NOREG)
      vertex_regid = sysval_regid(vs, SV_VERTEX_ID);
   uint32_t instance_regid = sysval_regid(vs, SV_INSTANCE_ID);
   uint32_t color_regid[8];
   for (unsigned i = 0; i < 8; i++)
      color_regid[i] = output_regid(fs, FRAG_RESULT_DATA0 + i);
   uint32_t samp_id_regid = sysval_regid(fs, SV_SAMPLE_ID), samp_mask_regid = sysval_regid(fs, SV_SAMPLE_MASK_IN);
   uint32_t face_regid = sysval_regid(fs, SV_FRONT_FACE), coord_regid = sysval_regid(fs, SV_FRAG_COORD);
   uint32_t zwcoord_regid = VALIDREG(coord_regid) ? coord_regid + 2 : NOREG;
   uint32_t ij[IJ_COUNT];
   for (unsigned i = 0; i < IJ_COUNT; i++)
      ij[i] = sysval_regid(fs, SV_BARY_PERSP_PIXEL + i);

   pkt4(r, REG5_HLSQ_VS_CONFIG, 5);
   out(r, F5_HLSQ_VS_CONFIG_CONSTOBJECTOFFSET(st[0].constoff) | F5_HLSQ_VS_CONFIG_SHADEROBJOFFSET(st[0].instroff) |
             F5_HLSQ_VS_CONFIG_ENABLED(1));
   out(r, F5_HLSQ_FS_CONFIG_CONSTOBJECTOFFSET(st[1].constoff) | F5_HLSQ_FS_CONFIG_SHADEROBJOFFSET(st[1].instroff) |
             F5_HLSQ_FS_CONFIG_ENABLED(1));
   out(r, F5_HLSQ_HS_CONFIG_CONSTOBJECTOFFSET(st[2].constoff) | F5_HLSQ_HS_CONFIG_SHADEROBJOFFSET(st[2].instroff));
   out(r, F5_HLSQ_DS_CONFIG_CONSTOBJECTOFFSET(st[3].constoff) | F5_HLSQ_DS_CONFIG_SHADEROBJOFFSET(st[3].instroff));
   out(r, F5_HLSQ_GS_CONFIG_CONSTOBJECTOFFSET(st[4].constoff) | F5_HLSQ_GS_CONFIG_SHADEROBJOFFSET(st[4].instroff));
   reg1(r, REG5_HLSQ_CS_CONFIG, 0);
   pkt4(r, REG5_HLSQ_VS_CNTL, 5);
   out(r, F5_HLSQ_VS_CNTL_INSTRLEN(st[0].instrlen) | F5_HLSQ_VS_CNTL_SSBO_ENABLE(!!(vs->e->flags & OSC_F_HAS_SSBO)));
   out(r, F5_HLSQ_FS_CNTL_INSTRLEN(st[1].instrlen) | F5_HLSQ_FS_CNTL_SSBO_ENABLE(!!(fs->e->flags & OSC_F_HAS_SSBO)));
   out(r, F5_HLSQ_HS_CNTL_INSTRLEN(0));
   out(r, F5_HLSQ_DS_CNTL_INSTRLEN(0));
   out(r, F5_HLSQ_GS_CNTL_INSTRLEN(0));
   pkt4(r, REG5_SP_VS_CONFIG, 5);
   out(r, F5_SP_VS_CONFIG_CONSTOBJECTOFFSET(st[0].constoff) | F5_SP_VS_CONFIG_SHADEROBJOFFSET(st[0].instroff) |
             F5_SP_VS_CONFIG_ENABLED(1));
   out(r, F5_SP_FS_CONFIG_CONSTOBJECTOFFSET(st[1].constoff) | F5_SP_FS_CONFIG_SHADEROBJOFFSET(st[1].instroff) |
             F5_SP_FS_CONFIG_ENABLED(1));
   out(r, F5_SP_HS_CONFIG_CONSTOBJECTOFFSET(st[2].constoff) | F5_SP_HS_CONFIG_SHADEROBJOFFSET(st[2].instroff));
   out(r, F5_SP_DS_CONFIG_CONSTOBJECTOFFSET(st[3].constoff) | F5_SP_DS_CONFIG_SHADEROBJOFFSET(st[3].instroff));
   out(r, F5_SP_GS_CONFIG_CONSTOBJECTOFFSET(st[4].constoff) | F5_SP_GS_CONFIG_SHADEROBJOFFSET(st[4].instroff));
   reg1(r, REG5_SP_CS_CONFIG, 0);
   reg(r, REG5_HLSQ_VS_CONSTLEN, 2, st[0].constlen, st[0].instrlen);
   reg(r, REG5_HLSQ_FS_CONSTLEN, 2, st[1].constlen, st[1].instrlen);
   reg(r, REG5_HLSQ_HS_CONSTLEN, 2, 0, 0);
   reg(r, REG5_HLSQ_DS_CONSTLEN, 2, 0, 0);
   reg(r, REG5_HLSQ_GS_CONSTLEN, 2, 0, 0);
   reg(r, REG5_HLSQ_CS_CONSTLEN, 2, 0, 0);
   reg1(r, REG5_SP_VS_CTRL_REG0,
        F5_SP_VS_CTRL_REG0_HALFREGFOOTPRINT(vs->e->max_half_reg + 1) |
           F5_SP_VS_CTRL_REG0_FULLREGFOOTPRINT(vs->e->max_reg + 1) | F5_SP_VS_CTRL_REG0_BUFFER(st[0].instrlen != 0) |
           0x2 | F5_SP_VS_CTRL_REG0_BRANCHSTACK(vs->e->branchstack_hw));

   const uint32_t *vm = (p->compat & OA5_COMPAT_VARMASK_WITH_POS) ? l->varmask : l->vs_varmask;
   reg(r, REG5_VPC_VAR_DISABLE(0), 4, ~vm[0], ~vm[1], ~vm[2], ~vm[3]);
   /* Mesa reads past cnt into zeroed entries */
   unsigned cnt = l->cnt;
   for (unsigned i = 0, j = 0; i < 16 && j < cnt; i++, j += 2)
      reg1(r, REG5_SP_VS_OUT_REG(i),
           F5_SP_VS_OUT_REG_A_REGID(l->var[j].regid) | F5_SP_VS_OUT_REG_A_COMPMASK(l->var[j].compmask) |
              F5_SP_VS_OUT_REG_B_REGID(l->var[j + 1].regid) | F5_SP_VS_OUT_REG_B_COMPMASK(l->var[j + 1].compmask));
   for (unsigned i = 0, j = 0; i < 8 && j < cnt; i++, j += 4)
      reg1(r, REG5_SP_VS_VPC_DST_REG(i),
           F5_SP_VS_VPC_DST_REG_OUTLOC0(l->var[j].loc) | F5_SP_VS_VPC_DST_REG_OUTLOC1(l->var[j + 1].loc) |
              F5_SP_VS_VPC_DST_REG_OUTLOC2(l->var[j + 2].loc) | F5_SP_VS_VPC_DST_REG_OUTLOC3(l->var[j + 3].loc));
   /* fd5_emit_shader_obj: no private memory */
   pkt4(r, REG5_SP_VS_OBJ_START, 6);
   addr64(r, p->vs.code);
   out(r, 0), out(r, 0), out(r, 0), out(r, 0);
   if (st[0].instrlen)
      load_state4_indirect(r, A5E_SB4_VS_SHADER, A5E_ST4_SHADER, st[0].instrlen, 0, p->vs.code);
   reg1(r, REG5_PC_PRIM_VTX_CNTL, F5_PC_PRIM_VTX_CNTL_PSIZE(l->psize_loc != 0xff));
   reg1(r, REG5_SP_PRIMITIVE_CNTL, F5_SP_PRIMITIVE_CNTL_VSOUT(cnt));
   reg1(r, REG5_VPC_CNTL_0,
        F5_VPC_CNTL_0_STRIDE_IN_VPC(l->max_loc) | F5_VPC_CNTL_0_VARYING(fs->e->total_in > 0) | 0x10000);
   pkt4(r, REG5_SP_FS_OBJ_START, 6);
   addr64(r, p->fs.code);
   out(r, 0), out(r, 0), out(r, 0), out(r, 0);

   pkt4(r, REG5_HLSQ_CONTROL_0_REG, 5);
   out(r, F5_HLSQ_CONTROL_0_REG_FSTHREADSIZE(fssz) | F5_HLSQ_CONTROL_0_REG_CSTHREADSIZE(A5E_TWO_QUADS) | 0x880);
   out(r, F5_HLSQ_CONTROL_1_REG_PRIMALLOCTHRESHOLD(63));
   out(r, F5_HLSQ_CONTROL_2_REG_FACEREGID(face_regid) | F5_HLSQ_CONTROL_2_REG_SAMPLEID(samp_id_regid) |
             F5_HLSQ_CONTROL_2_REG_SAMPLEMASK(samp_mask_regid) |
             F5_HLSQ_CONTROL_2_REG_CENTERRHW(ij[IJ_PERSP_CENTER_RHW]));
   out(r, F5_HLSQ_CONTROL_3_REG_IJ_PERSP_PIXEL(ij[IJ_PERSP_PIXEL]) |
             F5_HLSQ_CONTROL_3_REG_IJ_LINEAR_PIXEL(ij[IJ_LINEAR_PIXEL]) |
             F5_HLSQ_CONTROL_3_REG_IJ_PERSP_CENTROID(ij[IJ_PERSP_CENTROID]) |
             F5_HLSQ_CONTROL_3_REG_IJ_LINEAR_CENTROID(ij[IJ_LINEAR_CENTROID]));
   out(r, F5_HLSQ_CONTROL_4_REG_XYCOORDREGID(coord_regid) | F5_HLSQ_CONTROL_4_REG_ZWCOORDREGID(zwcoord_regid) |
             F5_HLSQ_CONTROL_4_REG_IJ_PERSP_SAMPLE(ij[IJ_PERSP_SAMPLE]) |
             F5_HLSQ_CONTROL_4_REG_IJ_LINEAR_SAMPLE(ij[IJ_LINEAR_SAMPLE]));
   reg1(r, REG5_SP_FS_CTRL_REG0,
        F5_SP_FS_CTRL_REG0_VARYING(fs->e->total_in > 0) | 0x40002 | F5_SP_FS_CTRL_REG0_BUFFER(st[1].instrlen != 0) |
           F5_SP_FS_CTRL_REG0_THREADSIZE(fssz) | F5_SP_FS_CTRL_REG0_HALFREGFOOTPRINT(fs->e->max_half_reg + 1) |
           F5_SP_FS_CTRL_REG0_FULLREGFOOTPRINT(fs->e->max_reg + 1) |
           F5_SP_FS_CTRL_REG0_BRANCHSTACK(fs->e->branchstack_hw) |
           F5_SP_FS_CTRL_REG0_PIXLODENABLE(!!(fs->e->flags & OSC_F_NEED_PIXLOD)) |
           /* LODPIXMASK [17:17], a5xx.xml: "Enable ALL helper invocations in a quad"; Mesa's fd5
            * never sets it; only the sweep's diagnostic variants do */
           ((p->compat & OA5_COMPAT_FS_LODPIXMASK) && (fs->e->flags & OSC_F_NEED_PIXLOD) ? 1u << 17 : 0));
   reg1(r, REG5_HLSQ_UPDATE_CNTL, 0x020fffff);
   reg1(r, REG5_VPC_GS_SIV_CNTL, 0x0000ffff);
   reg1(r, REG5_SP_SP_CNTL, 0x00000010);
   bool frag_face = fs->e->flags & OSC_F_FRAG_FACE;
   bool fcm = fs->e->fragcoord_compmask != 0;
   bool linear_pixel = VALIDREG(ij[IJ_LINEAR_PIXEL]) || fcm || frag_face || VALIDREG(ij[IJ_PERSP_CENTER_RHW]);
   reg1(r, REG5_GRAS_CNTL,
        F5_GRAS_CNTL_IJ_PERSP_PIXEL(VALIDREG(ij[IJ_PERSP_PIXEL])) |
           F5_GRAS_CNTL_IJ_PERSP_CENTROID(VALIDREG(ij[IJ_PERSP_CENTROID])) |
           F5_GRAS_CNTL_IJ_PERSP_SAMPLE(VALIDREG(ij[IJ_PERSP_SAMPLE])) | F5_GRAS_CNTL_IJ_LINEAR_PIXEL(linear_pixel) |
           F5_GRAS_CNTL_IJ_LINEAR_CENTROID(VALIDREG(ij[IJ_LINEAR_CENTROID])) |
           F5_GRAS_CNTL_IJ_LINEAR_SAMPLE(VALIDREG(ij[IJ_LINEAR_SAMPLE])) |
           F5_GRAS_CNTL_COORD_MASK(fs->e->fragcoord_compmask));
   pkt4(r, REG5_RB_RENDER_CONTROL0, 2);
   out(r, F5_RB_RENDER_CONTROL0_IJ_PERSP_PIXEL(VALIDREG(ij[IJ_PERSP_PIXEL])) |
             F5_RB_RENDER_CONTROL0_IJ_PERSP_CENTROID(VALIDREG(ij[IJ_PERSP_CENTROID])) |
             F5_RB_RENDER_CONTROL0_IJ_PERSP_SAMPLE(VALIDREG(ij[IJ_PERSP_SAMPLE])) |
             F5_RB_RENDER_CONTROL0_IJ_LINEAR_PIXEL(linear_pixel) |
             F5_RB_RENDER_CONTROL0_IJ_LINEAR_CENTROID(VALIDREG(ij[IJ_LINEAR_CENTROID])) |
             F5_RB_RENDER_CONTROL0_IJ_LINEAR_SAMPLE(VALIDREG(ij[IJ_LINEAR_SAMPLE])) |
             F5_RB_RENDER_CONTROL0_COORD_MASK(fs->e->fragcoord_compmask));
   out(r, F5_RB_RENDER_CONTROL1_SAMPLEMASK(VALIDREG(samp_mask_regid)) | F5_RB_RENDER_CONTROL1_FACENESS(frag_face) |
             F5_RB_RENDER_CONTROL1_SAMPLEID(VALIDREG(samp_id_regid)) |
             F5_RB_RENDER_CONTROL1_CENTERRHW(VALIDREG(ij[IJ_PERSP_CENTER_RHW])));
   pkt4(r, REG5_SP_FS_OUTPUT_REG(0), 8);
   for (unsigned i = 0; i < 8; i++)
      out(r, F5_SP_FS_OUTPUT_REG_REGID(color_regid[i] & 0xff) |
                F5_SP_FS_OUTPUT_REG_HALF_PRECISION(!!(color_regid[i] & HALF_REG_ID)));
   reg1(r, REG5_VPC_PACK, F5_VPC_PACK_NUMNONPOSVAR(l->pos_loc) | F5_VPC_PACK_PSIZELOC(l->psize_loc));
   /* VPC_VARYING_INTERP: flat inputs (2 bits per location); no point sprites */
   uint32_t vinterp[8] = {0}, vpsrepl[8] = {0};
   for (unsigned j = 0; j < fs->nin; j++) {
      const struct osc_hw_input *in = &fs->in[j];
      if (!in->compmask || !(in->flags & OSC_IN_BARY))
         continue;
      unsigned loc = in->inloc;
      if (in->slot == VARYING_SLOT_LAYER || in->slot == VARYING_SLOT_VIEWPORT) {
         unsigned mode = (find_output(vs, in->slot) < 0 && (in->compmask & 1)) ? A5E_INTERP_ZERO : A5E_INTERP_FLAT;
         vinterp[loc / 16] |= mode << ((loc % 16) * 2);
      } else if (in->flags & OSC_IN_FLAT) {
         for (unsigned i = 0; i < 4; i++)
            if (in->compmask & (1 << i)) {
               vinterp[loc / 16] |= (uint32_t)A5E_INTERP_FLAT << ((loc % 16) * 2);
               loc++;
            }
      }
   }
   pkt4(r, REG5_VPC_VARYING_INTERP_MODE(0), 8);
   for (unsigned i = 0; i < 8; i++)
      out(r, vinterp[i]);
   pkt4(r, REG5_VPC_VARYING_PS_REPL_MODE(0), 8);
   for (unsigned i = 0; i < 8; i++)
      out(r, vpsrepl[i]);
   reg1(r, REG5_GRAS_VS_CL_CNTL, 0);
   reg1(r, REG5_VPC_CLIP_CNTL, F5_VPC_CLIP_CNTL_CLIP_MASK(0) | F5_VPC_CLIP_CNTL_CLIP_DIST_03_LOC(l->clip0_loc) |
                                  F5_VPC_CLIP_CNTL_CLIP_DIST_47_LOC(l->clip1_loc));
   reg1(r, REG5_PC_CLIP_CNTL, 0);
   if (st[1].instrlen)
      load_state4_indirect(r, A5E_SB4_FS_SHADER, A5E_ST4_SHADER, st[1].instrlen, 0, p->fs.code);
   reg(r, REG5_VFD_CONTROL_1, 5,
       F5_VFD_CONTROL_1_REGID4VTX(vertex_regid) | F5_VFD_CONTROL_1_REGID4INST(instance_regid) | 0xfc0000,
       0x0000fcfc, 0x0000fcfc, 0x000000fc, 0);
}

void
oa5_viewport_from_metal(struct oa5_draw_state *ds, double x, double y, double w, double h, double znear, double zfar)
{
   /* Metal NDC: y up, z in [0, 1]; window y down */
   ds->vp_translate[0] = (float)(x + w / 2);
   ds->vp_scale[0] = (float)(w / 2);
   ds->vp_translate[1] = (float)(y + h / 2);
   ds->vp_scale[1] = (float)(-h / 2);
   ds->vp_translate[2] = (float)znear;
   ds->vp_scale[2] = (float)(zfar - znear);
}

static uint32_t
clampu(double v, uint32_t lo, uint32_t hi)
{
   return v < lo ? lo : v > hi ? hi : (uint32_t)v;
}

int
oa5_prebake(const struct oa5_pipeline *p, struct oa5_prebaked *pb, uint64_t (*iova)(void *priv, uint32_t bo),
            void *priv, char *msg, unsigned msglen)
{
   struct sh vs, fs;
   struct link l;
   memset(pb, 0, sizeof(*pb));
   if (oa5_check_pipeline(p, msg, msglen))
      return -1;
   sh_init(&vs, &p->vs);
   sh_init(&fs, &p->fs);
   if (link_vs(&l, &vs, &fs, msg, msglen))
      return -1;
   struct oa5_ring r;
   oa5_ring_init(&r, pb->dw, OA5_PROG_MAXDW, pb->rel, OA5_PROG_MAXRELOCS);
   r.iova = iova;
   r.priv = priv;
   emit_program(&r, p, &vs, &fs, &l);
   if (r.error) {
      snprintf(msg, msglen, "%s", r.msg);
      return -1;
   }
   pb->n = r.n;
   pb->nrel = r.nrelocs;
   pb->max_loc = l.max_loc;
   return 0;
}

/* the prebaked program packets, relocations re-based */
static void
copy_prebaked(struct oa5_ring *r, const struct oa5_prebaked *pb)
{
   if (pb->n > r->cap - r->n) {
      fail(r, "command buffer full (%u dwords)", r->cap);
      return;
   }
   if (r->relocs) {
      if (pb->nrel > r->reloc_cap - r->nrelocs) {
         fail(r, "relocation table full");
         return;
      }
      for (uint32_t i = 0; i < pb->nrel; i++) {
         r->relocs[r->nrelocs] = pb->rel[i];
         r->relocs[r->nrelocs++].idx += r->n;
      }
   }
   memcpy(r->dw + r->n, pb->dw, pb->n * 4u);
   r->n += pb->n;
}

static void emit_draw_state(struct oa5_ring *r, const struct oa5_framebuffer *fb, const struct oa5_pipeline *p,
                            const struct oa5_draw_state *ds, const struct oa5_prebaked *pb, bool skip_program);

void
oa5_emit_draw_state(struct oa5_ring *r, const struct oa5_framebuffer *fb, const struct oa5_pipeline *p,
                    const struct oa5_draw_state *ds)
{
   emit_draw_state(r, fb, p, ds, NULL, false);
}

void
oa5_emit_draw_state_prebaked(struct oa5_ring *r, const struct oa5_framebuffer *fb, const struct oa5_pipeline *p,
                             const struct oa5_draw_state *ds, const struct oa5_prebaked *pb, bool skip_program)
{
   emit_draw_state(r, fb, p, ds, pb, skip_program);
}

void
oa5_emit_tex_invalidate(struct oa5_ring *r)
{
   /* as fd5_emit_restore: the whole UCHE, so texture reads after it see memory */
   reg(r, REG5_UCHE_CACHE_INVALIDATE_MIN, 5, 0, 0, 0, 0, 0x12);
   wfi(r);
}

static void
emit_draw_state(struct oa5_ring *r, const struct oa5_framebuffer *fb, const struct oa5_pipeline *p,
                const struct oa5_draw_state *ds, const struct oa5_prebaked *pb, bool skip_program)
{
   struct sh vs, fs;
   struct link l;
   char msg[160];
   sh_init(&vs, &p->vs);
   sh_init(&fs, &p->fs);
   if (pb) {
      l.max_loc = pb->max_loc; /* the rest of l is the program's */
   } else {
      if (oa5_check_pipeline(p, msg, sizeof(msg))) {
         fail(r, "%s", msg);
         return;
      }
      link_vs(&l, &vs, &fs, msg, sizeof(msg));
   }

   uint32_t comps = 0;
   for (unsigned i = 0; i < 8; i++)
      if (i < fb->nr_cbufs && fb->cbuf[i].pixel_format)
         comps |= 0xfu << (4 * i);
   reg1(r, REG5_RB_RENDER_COMPONENTS, comps);
   reg1(r, REG5_RB_ALPHA_CONTROL, 0);
   reg1(r, REG5_RB_STENCIL_CONTROL, 0);
   reg(r, REG5_RB_STENCILREFMASK, 2, 0, 0);
   bool fragz = (fs.e->flags & (OSC_F_NO_EARLYZ | OSC_F_HAS_KILL | OSC_F_WRITES_DEPTH)) || p->alpha_to_coverage;
   uint32_t zmode = !fragz ? A5E_A5XX_EARLY_Z : fs.e->fragcoord_compmask ? A5E_A5XX_LATE_Z_FRAGCOORD : A5E_A5XX_LATE_Z;
   reg1(r, REG5_RB_DEPTH_CNTL, 0);
   reg1(r, REG5_RB_DEPTH_PLANE_CNTL, F5_RB_DEPTH_PLANE_CNTL_Z_MODE(zmode));
   reg1(r, REG5_GRAS_SU_DEPTH_PLANE_CNTL, F5_GRAS_SU_DEPTH_PLANE_CNTL_Z_MODE(zmode));
   /* scissor: MTLScissorRect, clamped to the framebuffer */
   uint32_t sx0 = ds->scissor[0], sy0 = ds->scissor[1];
   uint32_t sx1 = ds->scissor[2] ? ds->scissor[0] + ds->scissor[2] : fb->width;
   uint32_t sy1 = ds->scissor[3] ? ds->scissor[1] + ds->scissor[3] : fb->height;
   if (sx1 > fb->width)
      sx1 = fb->width;
   if (sy1 > fb->height)
      sy1 = fb->height;
   if (sx0 >= sx1 || sy0 >= sy1) /* empty: Mesa uses minx 1 > maxx 0 */
      sx0 = 1, sy0 = 1, sx1 = 1, sy1 = 1;
   reg(r, REG5_GRAS_SC_SCREEN_SCISSOR_TL_0, 2,
       F5_GRAS_SC_SCREEN_SCISSOR_TL_0_X(sx0) | F5_GRAS_SC_SCREEN_SCISSOR_TL_0_Y(sy0),
       F5_GRAS_SC_SCREEN_SCISSOR_BR_0_X(sx1 - 1) | F5_GRAS_SC_SCREEN_SCISSOR_BR_0_Y(sy1 - 1));
   if (!ds->vp_cached) {
      wfi(r);
      reg(r, REG5_GRAS_CL_VPORT_XOFFSET_0, 6, F5_GRAS_CL_VPORT_XOFFSET_0(ds->vp_translate[0]),
          F5_GRAS_CL_VPORT_XSCALE_0(ds->vp_scale[0]), F5_GRAS_CL_VPORT_YOFFSET_0(ds->vp_translate[1]),
          F5_GRAS_CL_VPORT_YSCALE_0(ds->vp_scale[1]), F5_GRAS_CL_VPORT_ZOFFSET_0(ds->vp_translate[2]),
          F5_GRAS_CL_VPORT_ZSCALE_0(ds->vp_scale[2]));
      /* viewport scissor (fd_context viewport_scissor): the viewport's bounds */
      double ax = ds->vp_scale[0] < 0 ? -ds->vp_scale[0] : ds->vp_scale[0];
      double ay = ds->vp_scale[1] < 0 ? -ds->vp_scale[1] : ds->vp_scale[1];
      uint32_t vx0 = clampu(ds->vp_translate[0] - ax, 0, fb->width), vx1 = clampu(ds->vp_translate[0] + ax, 0, fb->width);
      uint32_t vy0 = clampu(ds->vp_translate[1] - ay, 0, fb->height),
               vy1 = clampu(ds->vp_translate[1] + ay, 0, fb->height);
      if (vx1 <= vx0 || vy1 <= vy0)
         vx0 = vy0 = vx1 = vy1 = 1;
      reg(r, REG5_GRAS_SC_VIEWPORT_SCISSOR_TL_0, 2,
          F5_GRAS_SC_VIEWPORT_SCISSOR_TL_0_X(vx0) | F5_GRAS_SC_VIEWPORT_SCISSOR_TL_0_Y(vy0),
          F5_GRAS_SC_VIEWPORT_SCISSOR_BR_0_X(vx1 - 1) | F5_GRAS_SC_VIEWPORT_SCISSOR_BR_0_Y(vy1 - 1));
   }
   if (!pb)
      emit_program(r, p, &vs, &fs, &l);
   else if (!skip_program)
      copy_prebaked(r, pb);
   mark(r, 4);

   /* rasterizer (fd5_rasterizer_state_create defaults; Metal has no line width / poly offset here) */
   reg1(r, REG5_GRAS_SU_CNTL,
        F5_GRAS_SU_CNTL_LINEHALFWIDTH(0.5f) | F5_GRAS_SU_CNTL_CULL_FRONT(ds->cull_mode == 1) |
           F5_GRAS_SU_CNTL_CULL_BACK(ds->cull_mode == 2) | F5_GRAS_SU_CNTL_FRONT_CW(ds->front_cw) |
           F5_GRAS_SU_CNTL_LINE_MODE(A5E_BRESENHAM));
   reg(r, REG5_GRAS_SU_POINT_MINMAX, 2, 0xffc00010, 0x8);
   reg(r, REG5_GRAS_SU_POLY_OFFSET_SCALE, 3, 0, 0, 0);
   reg1(r, REG5_PC_RASTER_CNTL, 0x12);
   reg1(r, REG5_PC_PRIMITIVE_CNTL,
        F5_PC_PRIMITIVE_CNTL_STRIDE_IN_VPC(l.max_loc) | F5_PC_PRIMITIVE_CNTL_PROVOKING_VTX_LAST(!ds->provoking_first));
   reg1(r, REG5_GRAS_CL_CNTL, 0);
   reg1(r, REG5_GRAS_CL_GUARDBAND_CLIP_ADJ, 0);
   unsigned nr = fb->nr_cbufs;
   uint32_t posz = output_regid(&fs, FRAG_RESULT_DEPTH);
   reg1(r, REG5_RB_FS_OUTPUT_CNTL, F5_RB_FS_OUTPUT_CNTL_MRT(nr) | F5_RB_FS_OUTPUT_CNTL_FRAG_WRITES_Z(VALIDREG(posz)));
   reg1(r, REG5_SP_FS_OUTPUT_CNTL, F5_SP_FS_OUTPUT_CNTL_MRT(nr) | F5_SP_FS_OUTPUT_CNTL_DEPTH_REGID(posz & 0xff) |
                                      F5_SP_FS_OUTPUT_CNTL_SAMPLEMASK_REGID(NOREG));
   /* blend (fd5_blend_state_create + fd5_emit_state) */
   uint32_t mrt_blend = 0;
   for (unsigned i = 0; i < 8; i++) {
      const struct oa5_blend *b = &p->blend[i];
      const struct fmt *f = i < fb->nr_cbufs ? find_fmt(fb->cbuf[i].pixel_format) : NULL;
      uint32_t wm = i < p->nr_cbufs ? mtl_write_mask(b->write_mask) : 0xf;
      bool en = b->enable && i < p->nr_cbufs;
      uint32_t control = F5_RB_MRT_CONTROL_ROP_CODE(A5E_ROP_COPY) | F5_RB_MRT_CONTROL_COMPONENT_ENABLE(wm) |
                         F5_RB_MRT_CONTROL_BLEND(en) | F5_RB_MRT_CONTROL_BLEND2(en && (!f || f->has_alpha));
      uint32_t bc = F5_RB_MRT_BLEND_CONTROL_RGB_SRC_FACTOR(en ? blend_factor(b->src_rgb) : A5E_FACTOR_ONE) |
                    F5_RB_MRT_BLEND_CONTROL_RGB_BLEND_OPCODE(en ? blend_op(b->rgb_op) : A5E_BLEND_DST_PLUS_SRC) |
                    F5_RB_MRT_BLEND_CONTROL_RGB_DEST_FACTOR(en ? blend_factor(b->dst_rgb) : A5E_FACTOR_ZERO) |
                    F5_RB_MRT_BLEND_CONTROL_ALPHA_SRC_FACTOR(en ? blend_factor(b->src_alpha) : A5E_FACTOR_ONE) |
                    F5_RB_MRT_BLEND_CONTROL_ALPHA_BLEND_OPCODE(en ? blend_op(b->alpha_op) : A5E_BLEND_DST_PLUS_SRC) |
                    F5_RB_MRT_BLEND_CONTROL_ALPHA_DEST_FACTOR(en ? blend_factor(b->dst_alpha) : A5E_FACTOR_ZERO);
      if (en)
         mrt_blend |= 1u << i;
      reg(r, REG5_RB_MRT_CONTROL(i), 2, control, bc);
   }
   reg1(r, REG5_SP_BLEND_CNTL, F5_SP_BLEND_CNTL_ENABLE_BLEND(mrt_blend) | F5_SP_BLEND_CNTL_UNK8(1) |
                                  F5_SP_BLEND_CNTL_ALPHA_TO_COVERAGE(p->alpha_to_coverage));
   reg1(r, REG5_RB_BLEND_CNTL, F5_RB_BLEND_CNTL_ENABLE_BLEND(mrt_blend) |
                                  F5_RB_BLEND_CNTL_ALPHA_TO_COVERAGE(p->alpha_to_coverage) |
                                  F5_RB_BLEND_CNTL_INDEPENDENT_BLEND(mrt_blend != 0) |
                                  F5_RB_BLEND_CNTL_SAMPLE_MASK(0xffff));
   if (mrt_blend) {
      pkt4(r, REG5_RB_BLEND_RED, 8);
      for (unsigned c = 0; c < 4; c++) {
         float v = ds->blend_color[c];
         float u = v < 0 ? 0 : v > 1 ? 1 : v, s = v < -1 ? -1 : v > 1 ? 1 : v;
         uint16_t h;
         {
            /* f32 -> f16 (round to nearest, no denormal care: blend colours are 0..1) */
            uint32_t x = fui(v), sign = (x >> 16) & 0x8000;
            int e = (int)((x >> 23) & 0xff) - 127 + 15;
            uint32_t m = x & 0x7fffff;
            if (e <= 0)
               h = (uint16_t)sign;
            else if (e >= 31)
               h = (uint16_t)(sign | 0x7c00);
            else {
               uint32_t hv = sign | (uint32_t)e << 10 | m >> 13;
               if ((m >> 12) & 1)
                  hv++;
               h = (uint16_t)hv;
            }
         }
         out(r, F5_RB_BLEND_RED_FLOAT(h) | F5_RB_BLEND_RED_UINT((uint32_t)(u * 0xff)) |
                   F5_RB_BLEND_RED_SINT((uint32_t)(int32_t)(s * 0x7f) & 0xff));
         out(r, fui(v));
      }
   }

   /* consts after the program: its HLSQ_UPDATE_CNTL write drops state loaded before it */
   emit_consts(r, &p->vs, &ds->vs, false);
   emit_consts(r, &p->fs, &ds->fs, true);

   /* textures */
   unsigned nvs_samp = 0, nfs_samp = 0, ntv = 0, ntf = 0, tmp;
   tex_counts(&p->vs, &tmp, &nvs_samp);
   tex_counts(&p->fs, &tmp, &nfs_samp);
   bool border = emit_textures(r, fb, &p->vs, &ds->vs, false, 0, &ds->border, &ntv);
   reg1(r, REG5_TPL1_VS_TEX_COUNT, ntv);
   border |= emit_textures(r, fb, &p->fs, &ds->fs, true, nvs_samp, &ds->border, &ntf);
   reg1(r, REG5_TPL1_FS_TEX_COUNT, ntf);
   reg1(r, REG5_TPL1_CS_TEX_COUNT, 0);
   if (border) {
      if (ds->border.size < OA5_BORDER_COLOR_SIZE * (nvs_samp + nfs_samp) || ds->border.gpu.bo == OA5_NO_BO)
         fail(r, "border colours need %u bytes in ds->border", OA5_BORDER_COLOR_SIZE * (nvs_samp + nfs_samp));
      pkt4(r, REG5_TPL1_GFX_BORDER_COLOR_BASE, 2);
      addr64(r, ds->border.gpu);
   }
   emit_ubos(r, &p->vs, &ds->vs, false);
   emit_ubos(r, &p->fs, &ds->fs, true);
   emit_ssbos(r, p, ds);
   mark(r, 5);

   /* fd5_emit_vertex_bufs */
   unsigned j = 0;
   for (unsigned i = 0; i < vs.nin; i++) {
      const struct osc_hw_input *in = &vs.in[i];
      if ((in->flags & OSC_IN_SYSVAL) || !in->compmask)
         continue;
      unsigned loc = in->slot - VERT_ATTRIB_GENERIC0;
      const struct oa5_vertex_attr *a = &p->attr[loc];
      const struct vfmt *vf = find_vfmt(a->format);
      const struct oa5_vertex_layout *lay = &p->layout[a->buffer < 31 ? a->buffer : 0];
      const struct oa5_buffer *vb = &ds->vertex_buffers[a->buffer < 31 ? a->buffer : 0];
      uint32_t size = vb->size > a->offset ? vb->size - a->offset : 0;
      bool instanced = lay->step_function == 2;
      uint32_t stride = lay->step_function == 0 ? 0 : lay->stride;
      pkt4(r, REG5_VFD_FETCH_BASE(j), 4);
      addr64(r, addr_add(vb->gpu, a->offset));
      out(r, vb->gpu.bo == OA5_NO_BO ? 0 : size);
      out(r, stride);
      reg(r, REG5_VFD_DECODE_INSTR(j), 2,
          F5_VFD_DECODE_INSTR_IDX(j) | F5_VFD_DECODE_INSTR_FORMAT(vf->vfmt) |
             F5_VFD_DECODE_INSTR_INSTANCED(instanced) | F5_VFD_DECODE_INSTR_SWAP(vf->swap) |
             F5_VFD_DECODE_INSTR_UNK30(1) | F5_VFD_DECODE_INSTR_FLOAT(!vf->is_int),
          instanced && lay->step_rate > 1 ? lay->step_rate : 1);
      reg1(r, REG5_VFD_DEST_CNTL_INSTR(j),
           F5_VFD_DEST_CNTL_INSTR_WRITEMASK(in->compmask) | F5_VFD_DEST_CNTL_INSTR_REGID(in->regid));
      j++;
   }
   reg1(r, REG5_VFD_CONTROL_0, F5_VFD_CONTROL_0_VTXCNT(j));
}

bool
oa5_fs_reads_fb(const struct osc_entry *e)
{
   if (e == NULL || !(e->flags & OSC_F_FB_FETCH) || (e->flags & OSC_F_FB_UNREAD))
      return false;
   /* a cache from before mkcache.py's fb_reads: the [[color(n)]] slots (23..30) are reached
    * through the texture table (sam.s2en) or a plain t#23..30; neither in the code: never read */
   return (e->flags & OSC_F_USES_INDIRECT_TEX) || (e->tex_mask >> 23) != 0;
}

void
oa5_emit_fb_read_barrier(struct oa5_ring *r, struct oa5_addr scratch8)
{
   /* fd5_draw.c: in sysmem the fetch reads memory behind the colour cache.
    * The _TS event writes a timestamp (fd5_event_write's blit_mem): to the
    * scratch, never to address 0 */
   pkt7(r, A5E_CP_EVENT_WRITE, 4);
   out(r, A5E_PC_CCU_FLUSH_COLOR_TS | (1u << 30));
   addr64(r, scratch8);
   out(r, 0);
   wfi(r);
}

static uint32_t
prim_type(struct oa5_ring *r, uint32_t mtl)
{
   switch (mtl) {
   case 0: return A5E_DI_PT_POINTLIST;
   case 1: return A5E_DI_PT_LINELIST;
   case 2: return A5E_DI_PT_LINESTRIP;
   case 3: return A5E_DI_PT_TRILIST;
   case 4: return A5E_DI_PT_TRISTRIP;
   default: fail(r, "primitive type %u", mtl); return 0;
   }
}

/* ir3_build_driver_params_vs + ir3_emit_driver_params: struct ir3_driver_params_vs
 * (draw_id, vtxid_base, instid_base, vtxcnt_max, is_indexed_draw, view_index,
 * draw_id_offset, ucp[8], pad), as many dwords as the VS reads, clipped to constlen */
static void
emit_vs_driver_params(struct oa5_ring *r, const struct oa5_shader *vs, const struct oa5_draw *d)
{
   const struct osc_entry *e = vs->e;
   int off = driver_params_vec4(e, vs->f);
   if (off < 0) {
      fail(r, "%s: driver params without a const allocation", osc_str(vs->f, e->name));
      return;
   }
   bool indexed = d->index_type != 0;
   uint32_t dp[40] = {0};
   dp[1] = indexed ? (uint32_t)d->base_vertex : d->vertex_start; /* vtxid_base */
   dp[2] = d->base_instance;                                     /* instid_base */
   dp[4] = indexed ? ~0u : 0;                                    /* is_indexed_draw */
   unsigned n = (e->num_driver_params + 3) / 4;                  /* vec4 */
   if (n > 10)
      n = 10;
   if ((unsigned)off + n > e->constlen)
      n = e->constlen > (unsigned)off ? e->constlen - off : 0;
   if (!n)
      return;
   load_state4_direct(r, A5E_SB4_VS_SHADER, A5E_ST4_CONSTANTS, n, off, 4 * n);
   for (unsigned i = 0; i < 4 * n; i++)
      out(r, dp[i]);
}

void
oa5_emit_draw(struct oa5_ring *r, const struct oa5_pipeline *p, const struct oa5_draw *d)
{
   bool indexed = d->index_type != 0;
   if (p->vs.e && (p->vs.e->flags & OSC_F_NEED_DRIVER_PARAMS))
      emit_vs_driver_params(r, &p->vs, d);
   else if (p->vs.e && (indexed ? d->base_vertex : (int32_t)d->vertex_start)) {
      /* a raw VERTEX_ID input (an older air2ir3) is zero-based: Metal's vertex_id needs the base */
      unsigned n;
      const struct osc_hw_input *in = osc_hw_inputs(p->vs.f, p->vs.e, &n);
      for (unsigned i = 0; i < n; i++)
         if ((in[i].flags & OSC_IN_SYSVAL) && in[i].slot == SV_VERTEX_ID && in[i].compmask)
            fail(r, "%s reads a zero-based vertex id: draws with a vertex start / base vertex need a newer cache",
                 osc_str(p->vs.f, p->vs.e->name));
   }
   reg(r, REG5_VFD_INDEX_OFFSET, 2, indexed ? (uint32_t)d->base_vertex : d->vertex_start, d->base_instance);
   reg1(r, REG5_PC_RESTART_INDEX, 0xffffffff);
   reg1(r, REG5_RB_RENDER_CNTL, 0x8); /* fd5_emit_render_cntl, sysmem */
   reg1(r, REG5_GRAS_SC_CNTL, 0x8);
   mark(r, 6);
   uint32_t di = F5_CP_DRAW_INDX_OFFSET_0_PRIM_TYPE(prim_type(r, d->primitive)) |
                 F5_CP_DRAW_INDX_OFFSET_0_SOURCE_SELECT(indexed ? A5E_DI_SRC_SEL_DMA : A5E_DI_SRC_SEL_AUTO_INDEX) |
                 F5_CP_DRAW_INDX_OFFSET_0_VIS_CULL(A5E_IGNORE_VISIBILITY) |
                 F5_CP_DRAW_INDX_OFFSET_0_INDEX_SIZE(d->index_type == 1 ? A5E_INDEX4_SIZE_16_BIT
                                                                        : A5E_INDEX4_SIZE_32_BIT);
   pkt7(r, A5E_CP_DRAW_INDX_OFFSET, indexed ? 7 : 3);
   out(r, di);
   out(r, d->instance_count ? d->instance_count : 1);
   out(r, d->vertex_count);
   if (indexed) {
      unsigned isz = d->index_type == 1 ? 2 : 4;
      out(r, 0);
      addr64(r, addr_add(d->index_buffer, (uint64_t)d->vertex_start * isz));
      out(r, d->index_buffer_size / isz);
   }
   mark(r, 7);
}

void
oa5_emit_sysmem_fini(struct oa5_ring *r, struct oa5_addr scratch)
{
   pkt7(r, A5E_CP_SKIP_IB2_ENABLE_GLOBAL, 1);
   out(r, 0);
   lrz_flush(r);
   /* fd5_event_write(..., timestamp): bit 30 asks for the write to memory */
   pkt7(r, A5E_CP_EVENT_WRITE, 4);
   out(r, (1u << 30) | A5E_PC_CCU_FLUSH_COLOR_TS);
   addr64(r, scratch);
   out(r, 0);
   pkt7(r, A5E_CP_EVENT_WRITE, 4);
   out(r, (1u << 30) | A5E_PC_CCU_FLUSH_DEPTH_TS);
   addr64(r, addr_add(scratch, 8));
   out(r, 0);
   wfi(r);
   mark(r, 8);
}

uint32_t
oa5_border_size(const struct oa5_pipeline *p, const struct oa5_draw_state *ds)
{
   unsigned nt, ns[2];
   bool any = false;
   for (int st = 0; st < 2; st++) {
      const struct oa5_shader *s = st ? &p->fs : &p->vs;
      const struct oa5_stage_bindings *b = st ? &ds->fs : &ds->vs;
      tex_counts(s, &nt, &ns[st]);
      struct oa5_sampler store[16];
      const struct oa5_sampler *samp[32];
      char m[192];
      if (oa5_stage_samplers(s->f, s->e, b->samplers, b->const_samplers, store, samp, m, sizeof(m)))
         continue; /* oa5_emit_draw_state reports it */
      for (unsigned i = 0; i < ns[st]; i++)
         any |= oa5_sampler_uses_border(samp[i]);
   }
   return any ? OA5_BORDER_COLOR_SIZE * (ns[0] + ns[1]) : 0;
}
