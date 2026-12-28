/* SPDX-License-Identifier: MIT */
/*
 * compute_emit.c - A5xx compute dispatch emitter, see compute_emit.h.
 *
 * Ported from Mesa's freedreno a5xx gallium driver (MIT; Copyright Rob Clark
 * and the Mesa contributors):
 *   fd5_compute.c   cs_program_emit, fd5_launch_grid, fd5_get_compute_state_info
 *   fd5_emit.c      fd5_emit_cs_state, emit_textures[_indirect], emit_ubos,
 *                   emit_ssbos, emit_border_color, fd5_emit_cs_consts
 *   fd5_image.c     fd5_emit_images (emit_image_ssbo)
 *   fd5_program.c   fd5_emit_shader, fd5_emit_shader_obj
 *   fd5_texture.c   fd5_sampler_state_create, fd5_sampler_view_create
 *   fd5_format.c    the format / swap / swizzle tables (the formats below)
 *   ir3_const.h     ir3_emit_user_consts, ir3_emit_immediates,
 *                   ir3_emit_cs_driver_params (struct ir3_driver_params_cs)
 * The texture and sampler descriptor words are the same as those of
 * tools/metalsh/ocean_a5xx_emit.c (which keeps them static), so a texture
 * reads the same in a draw and in a dispatch.
 *
 * Every REG5_* / F5_* / A5E_* name below is checked against a5xx.xml when
 * compute_regs.h is generated (tools/metalsh/gen-a5xx-regs.py scans this file).
 */
#include "compute_emit.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "compute_regs.h"

#define NOREG          0xfcu /* regid(63, 0) */
#define SV_LOCAL_INVOCATION_ID 42 /* Mesa gl_system_value, as stored in the cache */
#define SV_WORKGROUP_ID        47
#define FD5_BORDER_COLOR_SIZE  0x80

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

static void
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
   if (r->nrelocs < r->reloc_cap)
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

static uint64_t
iova_of(const struct oa5_ring *r, struct oa5_addr a)
{
   return (r->iova && a.bo != OA5_NO_BO ? r->iova(r->priv, a.bo) : 0) + a.offset;
}

static void
reg1(struct oa5_ring *r, uint32_t regoff, uint32_t v)
{
   pkt4(r, regoff, 1);
   out(r, v);
}

/* CP_LOAD_STATE4 direct: header, the caller emits PAYLOAD dwords */
static void
ls4_direct(struct oa5_ring *r, uint32_t block, uint32_t type, uint32_t num_unit, uint32_t dst_off, uint32_t payload)
{
   pkt7(r, A5E_CP_LOAD_STATE4, 3 + payload);
   out(r, F5_CP_LOAD_STATE4_0_DST_OFF(dst_off) | F5_CP_LOAD_STATE4_0_STATE_SRC(A5E_SS4_DIRECT) |
             F5_CP_LOAD_STATE4_0_STATE_BLOCK(block) | F5_CP_LOAD_STATE4_0_NUM_UNIT(num_unit));
   out(r, F5_CP_LOAD_STATE4_1_STATE_TYPE(type) | F5_CP_LOAD_STATE4_1_EXT_SRC_ADDR(0));
   out(r, F5_CP_LOAD_STATE4_2_EXT_SRC_ADDR_HI(0));
}

/* CP_LOAD_STATE4 indirect: the CP reads NUM_UNIT units from SRC */
static void
ls4_indirect(struct oa5_ring *r, uint32_t block, uint32_t type, uint32_t num_unit, uint32_t dst_off,
             struct oa5_addr src)
{
   pkt7(r, A5E_CP_LOAD_STATE4, 3);
   out(r, F5_CP_LOAD_STATE4_0_DST_OFF(dst_off) | F5_CP_LOAD_STATE4_0_STATE_SRC(A5E_SS4_INDIRECT) |
             F5_CP_LOAD_STATE4_0_STATE_BLOCK(block) | F5_CP_LOAD_STATE4_0_NUM_UNIT(num_unit));
   reloc(r, src, false, F5_CP_LOAD_STATE4_1_STATE_TYPE(type));
   reloc(r, src, true, 0);
}

static unsigned
last_bit(uint32_t m)
{
   unsigned n = 0;
   while (m) {
      n++;
      m >>= 1;
   }
   return n;
}

/* ------------------------------------------------------------------ formats (fd5_format.c) */

struct fmt {
   uint32_t mtl;            /* MTLPixelFormat */
   uint32_t tex;            /* a5xx_tex_fmt (texture and image) */
   uint32_t swap;           /* a3xx_color_swap: RB / image store order (fd5_pipe2swap) */
   uint8_t swiz[4];         /* a5xx_tex_swiz for sampling */
   uint8_t cpp_shift;
   bool srgb;
};

#define SX A5E_A5XX_TEX_X
#define SY A5E_A5XX_TEX_Y
#define SZ A5E_A5XX_TEX_Z
#define SW A5E_A5XX_TEX_W
#define S0 A5E_A5XX_TEX_ZERO
#define S1 A5E_A5XX_TEX_ONE
static const struct fmt formats[] = {
   {70, A5E_TFMT5_8_8_8_8_UNORM, A5E_WZYX, {SX, SY, SZ, SW}, 2, false},          /* RGBA8Unorm */
   {71, A5E_TFMT5_8_8_8_8_UNORM, A5E_WZYX, {SX, SY, SZ, SW}, 2, true},           /* RGBA8Unorm_sRGB */
   {80, A5E_TFMT5_8_8_8_8_UNORM, A5E_WXYZ, {SZ, SY, SX, SW}, 2, false},          /* BGRA8Unorm */
   {81, A5E_TFMT5_8_8_8_8_UNORM, A5E_WXYZ, {SZ, SY, SX, SW}, 2, true},           /* BGRA8Unorm_sRGB */
   {115, A5E_TFMT5_16_16_16_16_FLOAT, A5E_WZYX, {SX, SY, SZ, SW}, 3, false},     /* RGBA16Float */
   {125, A5E_TFMT5_32_32_32_32_FLOAT, A5E_WZYX, {SX, SY, SZ, SW}, 4, false},     /* RGBA32Float */
   {10, A5E_TFMT5_8_UNORM, A5E_WZYX, {SX, S0, S0, S1}, 0, false},                /* R8Unorm */
   {1, A5E_TFMT5_8_UNORM, A5E_WZYX, {S0, S0, S0, SX}, 0, false},                 /* A8Unorm */
   {30, A5E_TFMT5_8_8_UNORM, A5E_WZYX, {SX, SY, S0, S1}, 1, false},              /* RG8Unorm */
   {25, A5E_TFMT5_16_FLOAT, A5E_WZYX, {SX, S0, S0, S1}, 1, false},               /* R16Float */
   {65, A5E_TFMT5_16_16_FLOAT, A5E_WZYX, {SX, SY, S0, S1}, 2, false},            /* RG16Float */
   {55, A5E_TFMT5_32_FLOAT, A5E_WZYX, {SX, S0, S0, S1}, 2, false},               /* R32Float */
   {105, A5E_TFMT5_32_32_FLOAT, A5E_WZYX, {SX, SY, S0, S1}, 3, false},           /* RG32Float */
   {53, A5E_TFMT5_32_UINT, A5E_WZYX, {SX, S0, S0, S1}, 2, false},                /* R32Uint */
   {54, A5E_TFMT5_32_SINT, A5E_WZYX, {SX, S0, S0, S1}, 2, false},                /* R32Sint */
   {123, A5E_TFMT5_32_32_32_32_UINT, A5E_WZYX, {SX, SY, SZ, SW}, 4, false},      /* RGBA32Uint */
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
ocs_format_ok(uint32_t fmt, int write)
{
   const struct fmt *f = find_fmt(fmt);
   /* image stores of sRGB formats would need the encode in the shader */
   return f && !(write && f->srgb);
}

/* ------------------------------------------------------------------ texture / sampler words */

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

static bool
sampler_border(const struct oa5_sampler *s)
{
   return s && (s->s >= 4 || s->t >= 4 || s->r >= 4);
}

/* fd5_sampler_state_create; NULL = fd5's dummy sampler */
static void
sampler_words(struct oa5_ring *r, const struct oa5_sampler *s, uint32_t bcolor, uint32_t d[4])
{
   if (!s) {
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
   if (s->mip_filter)
      d[1] |= F5_A5XX_TEX_SAMP_1_MIN_LOD(s->lod_min) | F5_A5XX_TEX_SAMP_1_MAX_LOD(s->lod_max > 16 ? 16 : s->lod_max);
   else /* a slightly > 0 LOD clamp so the HW can pick min vs mag filter */
      d[1] |= F5_A5XX_TEX_SAMP_1_MIN_LOD(s->lod_min < 0.125f ? s->lod_min : 0.125f) |
              F5_A5XX_TEX_SAMP_1_MAX_LOD(s->lod_max < 0.125f ? s->lod_max : 0.125f);
   if (s->compare)
      d[1] |= F5_A5XX_TEX_SAMP_1_COMPARE_FUNC(s->compare); /* MTLCompareFunction = adreno_compare_func */
   d[2] = F5_A5XX_TEX_SAMP_2_BCOLOR_OFFSET(bcolor);
   d[3] = 0;
   if (b && s->border_color)
      fail(r, "sampler border colour %u: only transparent black is implemented", s->border_color);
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

/* fd5_sampler_view_create + fill_tex_const (2D / 2D array, linear); NULL = dummy view */
static void
tex_words(struct oa5_ring *r, const struct oa5_texture *t, uint32_t d[12])
{
   memset(d, 0, 12 * 4);
   if (!t)
      return;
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
   d[0] = F5_A5XX_TEX_CONST_0_TILE_MODE(A5E_TILE5_LINEAR) | F5_A5XX_TEX_CONST_0_SWIZ_X(tex_swiz(f, t->swizzle, 0)) |
          F5_A5XX_TEX_CONST_0_SWIZ_Y(tex_swiz(f, t->swizzle, 1)) |
          F5_A5XX_TEX_CONST_0_SWIZ_Z(tex_swiz(f, t->swizzle, 2)) |
          F5_A5XX_TEX_CONST_0_SWIZ_W(tex_swiz(f, t->swizzle, 3)) | F5_A5XX_TEX_CONST_0_MIPLVLS(levels - 1) |
          F5_A5XX_TEX_CONST_0_SAMPLES(A5E_MSAA_ONE) | F5_A5XX_TEX_CONST_0_FMT(f->tex) |
          F5_A5XX_TEX_CONST_0_SWAP(A5E_WZYX) | F5_A5XX_TEX_CONST_0_SRGB(f->srgb);
   d[1] = F5_A5XX_TEX_CONST_1_WIDTH(t->width) | F5_A5XX_TEX_CONST_1_HEIGHT(t->height);
   /* fd5 layout: pitchalign = cpp_shift + 6, the field holds pitchalign - 6 */
   d[2] = F5_A5XX_TEX_CONST_2_PITCHALIGN(f->cpp_shift) | F5_A5XX_TEX_CONST_2_PITCH(t->pitch) |
          F5_A5XX_TEX_CONST_2_TYPE(A5E_A5XX_TEX_2D);
   d[3] = F5_A5XX_TEX_CONST_3_ARRAY_PITCH(t->layer_size);
   d[5] = F5_A5XX_TEX_CONST_5_DEPTH(t->texture_type == 3 ? t->array_length : 1);
   d[6] = F5_A5XX_TEX_CONST_6_MIN_LOD_CLAMP(0.0f);
}

/* ------------------------------------------------------------------ kernel queries */

static const struct osc_binding *
bindings(const struct ocs_kernel *k, unsigned *n)
{
   return osc_bindings(k->f, k->e, n);
}

static uint32_t
binding_mask(const struct ocs_kernel *k, unsigned kind, bool used_only)
{
   unsigned n;
   const struct osc_binding *b = bindings(k, &n);
   uint32_t m = 0;
   for (unsigned i = 0; i < n; i++)
      if (b[i].kind == kind && !(b[i].flags & OSC_BF_OUTPUT) && b[i].index >= 0 && b[i].index < 32 &&
          (!used_only || !(b[i].flags & OSC_BF_UNUSED)))
         m |= 1u << b[i].index;
   return m;
}

uint32_t ocs_device_buffer_mask(const struct ocs_kernel *k) { return binding_mask(k, OSC_B_BUFFER_DEVICE, true); }
uint32_t ocs_texture_mask(const struct ocs_kernel *k) { return binding_mask(k, OSC_B_TEXTURE, true); }
uint32_t ocs_image_mask(const struct ocs_kernel *k) { return binding_mask(k, OSC_B_IMAGE, true); }
uint32_t ocs_threadgroup_mask(const struct ocs_kernel *k) { return binding_mask(k, OSC_B_THREADGROUP, true); }

uint32_t
ocs_constant_buffer_mask(const struct ocs_kernel *k)
{
   uint32_t m = binding_mask(k, OSC_B_BUFFER_CONSTANT, true) | k->e->ldc_ubo_mask;
   unsigned n;
   const struct osc_ubo_push *u = osc_ubo_pushes(k->f, k->e, &n);
   for (unsigned i = 0; i < n; i++)
      if (u[i].buffer < 32)
         m |= 1u << u[i].buffer;
   return m;
}

/* ir3 num_ssbos: every device-buffer argument counts (air2ir3 max_ssbo); images follow them */
static unsigned
num_ssbos(const struct ocs_kernel *k)
{
   return last_bit(binding_mask(k, OSC_B_BUFFER_DEVICE, false));
}

static uint32_t
sysval_regid(const struct ocs_kernel *k, unsigned sv)
{
   unsigned n;
   const struct osc_hw_input *in = osc_hw_inputs(k->f, k->e, &n);
   for (unsigned i = 0; i < n; i++)
      if ((in[i].flags & OSC_IN_SYSVAL) && in[i].slot == sv && in[i].compmask)
         return in[i].regid;
   return NOREG;
}

static bool
uses_indirect_tex(const struct osc_entry *e)
{
   return (e->flags & OSC_F_USES_INDIRECT_TEX) || (e->tex_mask >> 16) || (e->samp_mask >> 16);
}

/* texture / sampler slots the state must cover (hw indices; ir3: Metal texture index = t#, sampler = s#) */
static void
tex_counts(const struct ocs_kernel *k, unsigned *ntex, unsigned *nsamp)
{
   const struct osc_entry *e = k->e;
   unsigned nt = last_bit(e->tex_mask | ocs_texture_mask(k));
   unsigned ns = last_bit(e->samp_mask | binding_mask(k, OSC_B_SAMPLER, true));
   unsigned ncs;
   const struct osc_const_sampler *cs = osc_const_samplers(k->f, e, &ncs);
   for (unsigned i = 0; i < ncs; i++)
      if (cs[i].hw_index + 1u > ns)
         ns = cs[i].hw_index + 1;
   if (!uses_indirect_tex(e)) {
      if (nt > 16)
         nt = 16;
      if (ns > 16)
         ns = 16;
   }
   *ntex = nt;
   *nsamp = ns;
}

uint32_t
ocs_tex_table_size(const struct ocs_kernel *k)
{
   if (!k->e || !uses_indirect_tex(k->e))
      return 0;
   unsigned nt, ns;
   tex_counts(k, &nt, &ns);
   return ((nt * 64 + 63) & ~63u) + (((ns ? ns : 1) * 16 + 63) & ~63u);
}

bool
ocs_needs_border(const struct ocs_kernel *k, const struct ocs_bindings *b)
{
   unsigned nt, ns;
   tex_counts(k, &nt, &ns);
   for (unsigned i = 0; i < ns && i < 16; i++)
      if (sampler_border(b->samplers[i]))
         return true;
   for (unsigned i = 16; i < ns && i < 32; i++)
      if (sampler_border(b->const_samplers[i - 16]))
         return true;
   return false;
}

int
ocs_check_kernel(const struct osc_file *f, const struct osc_entry *e, char *msg, unsigned msglen)
{
   const char *n = e ? osc_str(f, e->name) : "?";
   msg[0] = 0;
   if (!e || e->stage != OSC_STAGE_COMPUTE) {
      snprintf(msg, msglen, "%s: not a kernel function", n);
      return -1;
   }
   if (e->flags & (OSC_F_USES_PRIVATE_MEM | OSC_F_USES_GLOBAL_MEM) || e->pvtmem_size) {
      snprintf(msg, msglen, "%s: private / global (ldg/stg) memory is not supported (flags %#x)", n, e->flags);
      return -1;
   }
   if (e->constant_data_size) {
      snprintf(msg, msglen, "%s: NIR constant data UBO not implemented", n);
      return -1;
   }
   if (e->flags & OSC_F_TILE_FALLBACK) {
      snprintf(msg, msglen, "%s: tile shader (imageblock read as the render target): needs a render pass "
               "(dispatchThreadsPerTile), not supported", n);
      return -1;
   }
   if (e->fb_fetch_tex != 0xff) {
      snprintf(msg, msglen, "%s: reads a render target", n);
      return -1;
   }
   unsigned nc;
   const struct osc_const_alloc *ca = osc_const_allocs(f, e, &nc);
   for (unsigned i = 0; i < nc; i++)
      if (ca[i].type != OSC_CALLOC_DRIVER_PARAMS && ca[i].type != OSC_CALLOC_UBO_RANGES &&
          ca[i].offset_vec4 < e->constlen) {
         snprintf(msg, msglen, "%s: const allocation type %u not implemented", n, ca[i].type);
         return -1;
      }
   struct ocs_kernel k = {f, e, {OA5_NO_BO, 0, 0}};
   uint32_t tg = ocs_threadgroup_mask(&k);
   if ((tg & (tg - 1)) || (tg && e->shared_size)) {
      /* air2ir3 places every threadgroup argument (and its threadgroup globals) at offset 0 */
      snprintf(msg, msglen, "%s: more than one threadgroup memory block (they would overlap)", n);
      return -1;
   }
   if (e->shared_size > OCS_SHARED_MEM_SIZE) {
      snprintf(msg, msglen, "%s: %u bytes of threadgroup memory (the A506 has %u)", n, e->shared_size,
               OCS_SHARED_MEM_SIZE);
      return -1;
   }
   if (num_ssbos(&k) + last_bit(ocs_image_mask(&k)) > 32) {
      snprintf(msg, msglen, "%s: too many device buffers + writable textures", n);
      return -1;
   }
   return 0;
}

void
ocs_kernel_limits(const struct osc_entry *e, uint32_t *max_threads, uint32_t *exec_width)
{
   bool dbl = (e->flags & OSC_F_DOUBLE_THREADSIZE) != 0;
   uint32_t threadsize = OCS_THREADSIZE_BASE << dbl;
   uint32_t max = threadsize * OCS_MAX_WG_WAVES;
   int hr = e->max_half_reg;
   uint32_t regs = (uint32_t)(e->max_reg + 1) + (uint32_t)((hr + 2) / 2);
   if (regs) {
      uint32_t waves = OCS_REG_SIZE_VEC4 / (regs * (dbl ? 2u : 1u)) * OCS_WAVE_GRANULARITY;
      if (waves * OCS_THREADSIZE_BASE < max)
         max = waves * OCS_THREADSIZE_BASE;
   }
   if (max > OCS_MAX_LOCAL_SIZE)
      max = OCS_MAX_LOCAL_SIZE;
   if (max < threadsize) /* a wave always runs (registers for at least one) */
      max = threadsize;
   *max_threads = max;
   *exec_width = threadsize;
}

/* ------------------------------------------------------------------ program (cs_program_emit) */

static void
emit_program(struct oa5_ring *r, const struct ocs_kernel *k)
{
   const struct osc_entry *e = k->e;
   uint32_t thrsz = (e->flags & OSC_F_DOUBLE_THREADSIZE) ? A5E_FOUR_QUADS : A5E_TWO_QUADS;
   unsigned instrlen = e->instrlen;
   /* more than 32 * 16 instructions: not preloaded, runs from memory */
   if (instrlen > 32)
      instrlen = 0;

   reg1(r, REG5_SP_SP_CNTL, 0);
   reg1(r, REG5_HLSQ_CONTROL_0_REG, F5_HLSQ_CONTROL_0_REG_FSTHREADSIZE(A5E_TWO_QUADS) |
                                        F5_HLSQ_CONTROL_0_REG_CSTHREADSIZE(thrsz) | 0x00000880u);
   reg1(r, REG5_SP_CS_CTRL_REG0, F5_SP_CS_CTRL_REG0_THREADSIZE(thrsz) |
                                     F5_SP_CS_CTRL_REG0_HALFREGFOOTPRINT(e->max_half_reg + 1) |
                                     F5_SP_CS_CTRL_REG0_FULLREGFOOTPRINT(e->max_reg + 1) |
                                     F5_SP_CS_CTRL_REG0_BRANCHSTACK(e->branchstack_hw) |
                                     (instrlen ? F5_SP_CS_CTRL_REG0_BUFFER(1) : 0) | 0x2u);
   reg1(r, REG5_HLSQ_CS_CONFIG, F5_HLSQ_CS_CONFIG_CONSTOBJECTOFFSET(0) | F5_HLSQ_CS_CONFIG_SHADEROBJOFFSET(0) |
                                    F5_HLSQ_CS_CONFIG_ENABLED(1));
   reg1(r, REG5_HLSQ_CS_CNTL, F5_HLSQ_CS_CNTL_INSTRLEN(instrlen) |
                                  F5_HLSQ_CS_CNTL_SSBO_ENABLE((e->flags & OSC_F_HAS_SSBO) != 0));
   reg1(r, REG5_SP_CS_CONFIG, F5_SP_CS_CONFIG_CONSTOBJECTOFFSET(0) | F5_SP_CS_CONFIG_SHADEROBJOFFSET(0) |
                                  F5_SP_CS_CONFIG_ENABLED(1));
   pkt4(r, REG5_HLSQ_CS_CONSTLEN, 2);
   out(r, e->constlen / 4u);    /* HLSQ_CS_CONSTLEN */
   out(r, instrlen);            /* HLSQ_CS_INSTRLEN */

   /* fd5_emit_shader_obj: no private memory (ocs_check_kernel) */
   pkt4(r, REG5_SP_CS_OBJ_START, 6);
   addr64(r, k->code);
   out(r, F5_SP_CS_PVT_MEM_PARAM_MEMSIZEPERITEM(0) | F5_SP_CS_PVT_MEM_PARAM_HWSTACKOFFSET(0));
   out(r, 0), out(r, 0);        /* SP_CS_PVT_MEM_ADDR */
   out(r, F5_SP_CS_PVT_MEM_SIZE_TOTALPVTMEMSIZE(0));

   reg1(r, REG5_HLSQ_UPDATE_CNTL, 0x1f00000u);

   pkt4(r, REG5_HLSQ_CS_CNTL_0, 2);
   out(r, F5_HLSQ_CS_CNTL_0_WGIDCONSTID(sysval_regid(k, SV_WORKGROUP_ID)) | F5_HLSQ_CS_CNTL_0_UNK0(NOREG) |
             F5_HLSQ_CS_CNTL_0_UNK1(NOREG) | F5_HLSQ_CS_CNTL_0_LOCALIDREGID(sysval_regid(k, SV_LOCAL_INVOCATION_ID)));
   out(r, F5_HLSQ_CS_CNTL_1_WORKITEMRASTORDER(A5E_WORKITEMRASTORDER_LINEAR));

   if (instrlen) /* fd5_emit_shader, indirect */
      ls4_indirect(r, A5E_SB4_CS_SHADER, A5E_ST4_SHADER, e->instrlen, 0, k->code);
}

/* ------------------------------------------------------------------ cs state (fd5_emit_cs_state) */

static bool
emit_textures(struct oa5_ring *r, const struct ocs_kernel *k, const struct ocs_bindings *b, unsigned *count)
{
   const struct osc_entry *e = k->e;
   bool border = false;
   unsigned nt, ns;
   tex_counts(k, &nt, &ns);
   *count = nt;
   uint32_t images = ocs_image_mask(k);
   const struct oa5_sampler *samp[32] = {0};
   for (unsigned i = 0; i < 16; i++)
      samp[i] = b->samplers[i];
   unsigned ncs;
   const struct osc_const_sampler *cs = osc_const_samplers(k->f, e, &ncs);
   for (unsigned i = 0; i < ncs; i++) {
      unsigned j = cs[i].hw_index - 16u;
      if (cs[i].hw_index < 16 || j >= 16 || !b->const_samplers[j]) {
         fail(r, "%s: constexpr sampler s#%u (AIR state %#llx) needs const_samplers[%u]", osc_str(k->f, e->name),
              cs[i].hw_index, (unsigned long long)cs[i].packed_state, j);
         return false;
      }
      samp[cs[i].hw_index] = b->const_samplers[j];
   }
   for (unsigned i = 0; i < ns; i++)
      border |= sampler_border(samp[i]);
   /* writable textures are not texture state (fd5_emit_images; image_to_tex is not in the cache) */
   const struct oa5_texture *tex[32] = {0};
   for (unsigned i = 0; i < nt && i < 31; i++)
      tex[i] = (images >> i & 1) ? NULL : b->textures[i];
   if (!uses_indirect_tex(e)) {
      if (ns) {
         ls4_direct(r, A5E_SB4_CS_TEX, A5E_ST4_SHADER, ns, 0, 4 * ns);
         for (unsigned i = 0; i < ns; i++) {
            uint32_t d[4];
            sampler_words(r, samp[i], i, d);
            for (unsigned j = 0; j < 4; j++)
               out(r, d[j]);
         }
      }
      if (nt) {
         ls4_direct(r, A5E_SB4_CS_TEX, A5E_ST4_CONSTANTS, nt, 0, 12 * nt);
         for (unsigned i = 0; i < nt; i++) {
            uint32_t d[12];
            tex_words(r, tex[i], d);
            for (unsigned j = 0; j < 4; j++)
               out(r, d[j]);
            if (tex[i]) {
               reloc(r, tex[i]->base, false, 0);
               reloc(r, tex[i]->base, true, d[5]);
            } else {
               out(r, d[4]);
               out(r, d[5]);
            }
            for (unsigned j = 6; j < 12; j++)
               out(r, d[j]);
         }
      }
      return border;
   }
   /* emit_textures_indirect: twelve-dword descriptors at a sixteen-dword stride */
   uint32_t con_bytes = (nt * 64 + 63) & ~63u, samp_bytes = ((ns ? ns : 1) * 16 + 63) & ~63u;
   if (!b->tex_table.cpu || b->tex_table.size < con_bytes + samp_bytes) {
      fail(r, "%s: indirect textures need a %u-byte tex_table", osc_str(k->f, e->name), con_bytes + samp_bytes);
      return false;
   }
   uint32_t *con = (uint32_t *)b->tex_table.cpu, *sp = con + con_bytes / 4;
   memset(con, 0, con_bytes + samp_bytes);
   for (unsigned i = 0; i < ns; i++)
      sampler_words(r, samp[i], i, sp + 4 * i);
   for (unsigned i = 0; i < nt; i++) {
      uint32_t *d = con + 16 * i;
      tex_words(r, tex[i], d);
      if (tex[i]) {
         uint64_t iova = iova_of(r, tex[i]->base);
         d[4] = (uint32_t)iova;
         d[5] |= (uint32_t)(iova >> 32);
      }
   }
   pkt4(r, REG5_TPL1_CS_TEX_CONST, 2);
   addr64(r, b->tex_table.gpu);
   pkt4(r, REG5_TPL1_CS_TEX_SAMP, 2);
   addr64(r, addr_add(b->tex_table.gpu, con_bytes));
   return border;
}

/* emit_ubos(SB4_CS_UBO, 0, 0): addresses and vec4 sizes for ldc */
static void
emit_ubos(struct oa5_ring *r, const struct ocs_kernel *k, const struct ocs_bindings *b)
{
   unsigned count = k->e->num_ubos;
   if (last_bit(k->e->ldc_ubo_mask) > count)
      count = last_bit(k->e->ldc_ubo_mask);
   if (!count)
      return;
   if (count > 31) {
      fail(r, "too many UBOs");
      return;
   }
   ls4_direct(r, A5E_SB4_CS_UBO, A5E_ST4_UBO, count, 0, 2 * count);
   for (unsigned i = 0; i < count; i++)
      addr64(r, b->buffers[i].gpu);
   unsigned units = (count + 3) / 4;
   ls4_direct(r, A5E_SB4_CS_UBO, A5E_ST4_CONSTANTS, units, 0, 2 * units);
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

/* emit_ssbos(SB4_CS_SSBO): sizes in dwords (WIDTH, overflowing into HEIGHT), addresses */
static void
emit_ssbos(struct oa5_ring *r, const struct ocs_kernel *k, const struct ocs_bindings *b)
{
   unsigned count = last_bit(ocs_device_buffer_mask(k));
   if (!count)
      return;
   ls4_direct(r, A5E_SB4_CS_SSBO, A5E_ST4_CONSTANTS, count, 0, 2 * count);
   for (unsigned i = 0; i < count; i++) {
      unsigned sz = b->buffers[i].gpu.bo != OA5_NO_BO ? (b->buffers[i].size + 3) / 4 : 0;
      out(r, F5_A5XX_SSBO_1_0_WIDTH(sz & 0xffff));
      out(r, F5_A5XX_SSBO_1_1_HEIGHT(sz >> 16));
   }
   ls4_direct(r, A5E_SB4_CS_SSBO, A5E_ST4_UBO, count, 0, 2 * count);
   for (unsigned i = 0; i < count; i++)
      addr64(r, b->buffers[i].gpu);
}

/* fd5_emit_images (emit_image_ssbo): writable texture n is IBO num_ssbos + n */
static void
emit_images(struct oa5_ring *r, const struct ocs_kernel *k, const struct ocs_bindings *b)
{
   uint32_t m = ocs_image_mask(k);
   unsigned base = num_ssbos(k);
   for (unsigned n = 0; m; n++, m >>= 1) {
      if (!(m & 1))
         continue;
      const struct oa5_texture *t = n < 31 ? b->textures[n] : NULL;
      const struct fmt *f = t ? find_fmt(t->pixel_format) : NULL;
      if (t && (!f || f->srgb)) {
         fail(r, "writable texture %u: pixel format %u not supported", n, t->pixel_format);
         return;
      }
      if (t && t->texture_type != 2) {
         fail(r, "writable texture %u: texture type %u not supported (2D only)", n, t->texture_type);
         return;
      }
      unsigned slot = base + n;
      uint32_t cpp = f ? 1u << f->cpp_shift : 0;
      ls4_direct(r, A5E_SB4_CS_SSBO, A5E_ST4_SHADER, 1, slot, 4);
      out(r, F5_A5XX_SSBO_0_0_BASE_LO(0));
      out(r, F5_A5XX_SSBO_0_1_PITCH(t ? t->pitch : 0));
      out(r, F5_A5XX_SSBO_0_2_ARRAY_PITCH(t ? t->layer_size : 0));
      out(r, F5_A5XX_SSBO_0_3_CPP(cpp));
      ls4_direct(r, A5E_SB4_CS_SSBO, A5E_ST4_CONSTANTS, 1, slot, 2);
      out(r, F5_A5XX_SSBO_1_0_FMT(f ? f->tex : 0) | F5_A5XX_SSBO_1_0_SWAP(f ? f->swap : 0) |
                F5_A5XX_SSBO_1_0_WIDTH(t ? t->width : 0));
      out(r, F5_A5XX_SSBO_1_1_HEIGHT(t ? t->height : 0) | F5_A5XX_SSBO_1_1_DEPTH(t ? 1 : 0));
      ls4_direct(r, A5E_SB4_CS_SSBO, A5E_ST4_UBO, 1, slot, 2);
      if (t)
         addr64(r, t->base);
      else
         out(r, 0), out(r, 0);
   }
}

static void
emit_cs_state(struct oa5_ring *r, const struct ocs_kernel *k, const struct ocs_bindings *b)
{
   unsigned ntex = 0;
   bool border = emit_textures(r, k, b, &ntex);
   if (border) { /* emit_border_color(is_compute): zeroed entries = transparent black */
      if (!b->border.cpu || b->border.size < 16 * FD5_BORDER_COLOR_SIZE) {
         fail(r, "a sampler clamps to the border: needs the border colour memory");
         return;
      }
      memset(b->border.cpu, 0, 16 * FD5_BORDER_COLOR_SIZE);
      pkt4(r, REG5_TPL1_CS_BORDER_COLOR_BASE, 2);
      addr64(r, b->border.gpu);
   }
   reg1(r, REG5_TPL1_VS_TEX_COUNT, 0);
   reg1(r, REG5_TPL1_HS_TEX_COUNT, 0);
   reg1(r, REG5_TPL1_DS_TEX_COUNT, 0);
   reg1(r, REG5_TPL1_GS_TEX_COUNT, 0);
   reg1(r, REG5_TPL1_FS_TEX_COUNT, 0);
   reg1(r, REG5_TPL1_CS_TEX_COUNT, ocs_image_mask(k) ? ~0u : ntex);
   emit_ubos(r, k, b);
   emit_ssbos(r, k, b);
   emit_images(r, k, b);
}

/* ------------------------------------------------------------------ consts (ir3_emit_cs_consts) */

static void
emit_consts(struct oa5_ring *r, const struct ocs_kernel *k, const struct ocs_bindings *b, const struct ocs_grid *g)
{
   const struct osc_entry *e = k->e;
   uint32_t limit = 16u * e->constlen;
   pkt7(r, A5E_CP_WAIT_FOR_IDLE, 0); /* ring_wfi */
   /* ir3_emit_user_consts: the UBO ranges ir3 moved into the const file */
   unsigned nu;
   const struct osc_ubo_push *u = osc_ubo_pushes(k->f, e, &nu);
   for (unsigned i = 0; i < nu; i++) {
      uint32_t off = u[i].const_offset, size = u[i].end - u[i].start;
      if (limit <= off)
         continue;
      if (size > limit - off)
         size = limit - off;
      if ((off | size | u[i].start) & 15) {
         fail(r, "unaligned push range");
         return;
      }
      const struct oa5_buffer *buf = u[i].buffer < 31 ? &b->buffers[u[i].buffer] : NULL;
      if (!buf || (!buf->cpu && buf->gpu.bo == OA5_NO_BO)) {
         fail(r, "%s pushes buffer %u, which is not bound", osc_str(k->f, e->name), u[i].buffer);
         return;
      }
      bool whole = buf->gpu.bo != OA5_NO_BO && u[i].start + size <= buf->size;
      if (whole && !((off / 16) & 3) && !((size / 16) & 3)) {
         /* emit_const_prsc / fd5_emit_const_bo: the CP reads the range when the dispatch runs */
         ls4_indirect(r, A5E_SB4_CS_SHADER, A5E_ST4_CONSTANTS, size / 16, off / 16, addr_add(buf->gpu, u[i].start));
      } else {
         /* shorter than the range (setBytes of a scalar) or unaligned: copied now, zero padded */
         if (!buf->cpu) {
            fail(r, "%s: buffer %u is shorter than the %u bytes the kernel pushes and has no CPU view",
                 osc_str(k->f, e->name), u[i].buffer, size);
            return;
         }
         ls4_direct(r, A5E_SB4_CS_SHADER, A5E_ST4_CONSTANTS, size / 16, off / 16, size / 4);
         for (uint32_t j = 0; j < size; j += 4) {
            uint32_t v = 0, at = u[i].start + j;
            if (at + 4 <= buf->size)
               memcpy(&v, (const uint8_t *)buf->cpu + at, 4);
            else if (at < buf->size)
               memcpy(&v, (const uint8_t *)buf->cpu + at, buf->size - at);
            out(r, v);
         }
      }
   }
   /* ir3_emit_immediates */
   if (e->imm_count) {
      const uint32_t *v = osc_immediates(k->f, e);
      unsigned base = e->imm_base_vec4, nvec = (e->imm_count + 3) / 4;
      if (base + nvec > e->constlen)
         nvec = e->constlen > base ? e->constlen - base : 0;
      if (nvec) {
         ls4_direct(r, A5E_SB4_CS_SHADER, A5E_ST4_CONSTANTS, nvec, base, 4 * nvec);
         for (unsigned j = 0; j < 4 * nvec; j++)
            out(r, j < e->imm_count ? v[j] : 0);
      }
   }
   /* ir3_emit_cs_driver_params (struct ir3_driver_params_cs) */
   unsigned nc;
   const struct osc_const_alloc *ca = osc_const_allocs(k->f, e, &nc);
   for (unsigned i = 0; i < nc; i++) {
      if (ca[i].type != OSC_CALLOC_DRIVER_PARAMS || ca[i].offset_vec4 >= e->constlen)
         continue;
      uint32_t avail = (e->constlen - ca[i].offset_vec4) * 4u, size = e->num_driver_params;
      if (size > avail)
         size = avail;
      size = (size + 15) & ~15u;
      if (!size)
         continue;
      bool dbl = (e->flags & OSC_F_DOUBLE_THREADSIZE) != 0;
      uint32_t sg = OCS_THREADSIZE_BASE << dbl;
      uint32_t dp[16] = {
         g->groups[0], g->groups[1], g->groups[2], 3,  /* num_work_groups, work_dim */
         0, 0, 0, sg,                                  /* base_group, subgroup_size */
         g->local[0], g->local[1], g->local[2],        /* local_group_size */
         dbl ? 6u : 5u,                                /* subgroup_id_shift = log2(subgroup_size) */
         0, 0, 0, 0,                                   /* workgroup_id (unused on a5xx), pad */
      };
      ls4_direct(r, A5E_SB4_CS_SHADER, A5E_ST4_CONSTANTS, size / 4, ca[i].offset_vec4, size);
      for (unsigned j = 0; j < size; j++)
         out(r, j < 16 ? dp[j] : 0);
   }
}

/* ------------------------------------------------------------------ dispatch (fd5_launch_grid) */

int
ocs_emit_dispatch(struct oa5_ring *r, const struct ocs_kernel *k, const struct ocs_bindings *b,
                  const struct ocs_grid *g, struct oa5_addr scratch16)
{
   const struct osc_entry *e = k->e;
   char msg[160];
   if (ocs_check_kernel(k->f, e, msg, sizeof(msg)) != 0) {
      fail(r, "%s", msg);
      return -1;
   }
   uint64_t total = (uint64_t)g->local[0] * g->local[1] * g->local[2];
   uint32_t max, width;
   ocs_kernel_limits(e, &max, &width);
   for (int i = 0; i < 3; i++)
      if (g->local[i] == 0 || g->local[i] > OCS_MAX_LOCAL_SIZE || g->groups[i] == 0) {
         fail(r, "empty grid or threadgroup size (%u, %u, %u) x (%u, %u, %u)", g->groups[0], g->groups[1],
              g->groups[2], g->local[0], g->local[1], g->local[2]);
         return -1;
      }
   if (total > max) {
      fail(r, "%s: %llu threads per threadgroup, maxTotalThreadsPerThreadgroup is %u", osc_str(k->f, e->name),
           (unsigned long long)total, max);
      return -1;
   }
   uint32_t tg = ocs_threadgroup_mask(k);
   uint64_t shared = e->shared_size;
   for (unsigned i = 0; i < 31; i++)
      if (tg >> i & 1)
         shared += b->threadgroup_len[i];
   if (shared > OCS_SHARED_MEM_SIZE) {
      fail(r, "%s: %llu bytes of threadgroup memory (the A506 has %u)", osc_str(k->f, e->name),
           (unsigned long long)shared, OCS_SHARED_MEM_SIZE);
      return -1;
   }
   uint32_t gsize[3];
   for (int i = 0; i < 3; i++) {
      uint64_t full = (uint64_t)g->local[i] * g->groups[i];
      if (full > 0xffffffffu) {
         fail(r, "grid too large");
         return -1;
      }
      gsize[i] = g->threads[i] && g->threads[i] < full ? g->threads[i] : (uint32_t)full;
   }

   oa5_emit_restore(r);
   emit_program(r, k);
   emit_cs_state(r, k, b);
   emit_consts(r, k, b, g);

   pkt4(r, REG5_HLSQ_CS_NDRANGE_0, 7);
   out(r, F5_HLSQ_CS_NDRANGE_0_KERNELDIM(3) | F5_HLSQ_CS_NDRANGE_0_LOCALSIZEX(g->local[0] - 1) |
             F5_HLSQ_CS_NDRANGE_0_LOCALSIZEY(g->local[1] - 1) | F5_HLSQ_CS_NDRANGE_0_LOCALSIZEZ(g->local[2] - 1));
   out(r, F5_HLSQ_CS_NDRANGE_1_GLOBALSIZE_X(gsize[0]));
   out(r, 0); /* HLSQ_CS_NDRANGE_2_GLOBALOFF_X */
   out(r, F5_HLSQ_CS_NDRANGE_3_GLOBALSIZE_Y(gsize[1]));
   out(r, 0); /* HLSQ_CS_NDRANGE_4_GLOBALOFF_Y */
   out(r, F5_HLSQ_CS_NDRANGE_5_GLOBALSIZE_Z(gsize[2]));
   out(r, 0); /* HLSQ_CS_NDRANGE_6_GLOBALOFF_Z */
   pkt4(r, REG5_HLSQ_CS_KERNEL_GROUP_X, 3);
   out(r, 1), out(r, 1), out(r, 1);

   pkt7(r, A5E_CP_EXEC_CS, 4);
   out(r, 0);
   out(r, F5_CP_EXEC_CS_1_NGROUPS_X(g->groups[0]));
   out(r, F5_CP_EXEC_CS_2_NGROUPS_Y(g->groups[1]));
   out(r, F5_CP_EXEC_CS_3_NGROUPS_Z(g->groups[2]));

   /* fd5_emit_flush: wait for the dispatch, its writes out of the caches */
   pkt7(r, A5E_CP_EVENT_WRITE, 4);
   out(r, F5_CP_EVENT_WRITE_0_EVENT(A5E_CACHE_FLUSH_TS) | F5_CP_EVENT_WRITE_0_TIMESTAMP(1));
   addr64(r, scratch16);
   out(r, 0);
   pkt7(r, A5E_CP_WAIT_FOR_IDLE, 0);
   return r->error ? -1 : 0;
}
