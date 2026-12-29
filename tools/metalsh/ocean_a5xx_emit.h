/* SPDX-License-Identifier: MIT */
/*
 * ocean_a5xx_emit.h - Adreno 506 (A5xx) command-stream state emitter for
 * Metal pipelines built from the AOT shader cache (ocean_shader_cache.h).
 *
 * The packet sequences follow Mesa's freedreno a5xx gallium driver (MIT,
 * src/gallium/drivers/freedreno/a5xx/fd5_emit.c, fd5_program.c, fd5_blend.c,
 * fd5_texture.c, fd5_format.c, fd5_draw.[ch], fd5_gmem.c sysmem paths, and
 * ir3_shader.h ir3_link_shaders), as first hand-ported in
 * tools/oceangpu/gen-pipe.py (M7). Register offsets and bitfields come from
 * ocean_a5xx_regs.h, generated from Mesa's a5xx.xml by gen-a5xx-regs.py.
 *
 * Rendering is sysmem ("bypass"): no GMEM tiling, no binning pass, no depth
 * or stencil buffer, single sample. Values in the state structs use Metal's
 * enum numbering (MTLPixelFormat, MTLVertexFormat, MTLBlendFactor, ...), so a
 * Metal driver can pass its descriptor fields straight through.
 *
 * Usage (one render pass, one draw):
 *   struct oa5_ring r; oa5_ring_init(&r, buf, ndw, relocs, nrel);
 *   oa5_emit_restore(&r);
 *   oa5_emit_sysmem_prep(&r, &fb);
 *   oa5_emit_draw_state(&r, &fb, &pipe, &ds);      // per draw, after any state change
 *   oa5_emit_draw(&r, &pipe, &draw);
 *   oa5_emit_sysmem_fini(&r, scratch);
 *   if (r.error) puts(r.msg);
 * Every GPU address is written as (iova(bo) + offset) and also recorded in
 * r.relocs (unless r.relocs is NULL), so the caller may patch the stream later
 * instead.
 */
#ifndef OCEAN_A5XX_EMIT_H
#define OCEAN_A5XX_EMIT_H

#include <stdbool.h>
#include <stdint.h>

#include "ocean_shader_cache.h"

#define OA5_NO_BO 0xffffffffu

struct oa5_addr {
   uint32_t bo;             /* caller's buffer id, OA5_NO_BO = null address */
   uint32_t pad;
   uint64_t offset;
};

struct oa5_reloc {
   uint32_t idx;            /* dword index in the stream */
   uint32_t bo;
   uint32_t hi;             /* 1: the dword holds bits 63..32 */
   uint32_t orv;            /* value ORed in (fields sharing the high dword) */
   uint64_t offset;
};

struct oa5_ring {
   uint32_t *dw;
   uint32_t n, cap;
   struct oa5_reloc *relocs;
   uint32_t nrelocs, reloc_cap;
   uint64_t (*iova)(void *priv, uint32_t bo); /* NULL: addresses are written as 0 + offset */
   void *priv;
   bool markers;            /* CP_SCRATCH[6] progress markers 1..8 as in M5/M7 */
   int error;               /* first error; the stream is incomplete */
   char msg[192];
};

/* CPU-visible GPU memory the emitter fills (descriptor tables) */
struct oa5_mem {
   void *cpu;
   struct oa5_addr gpu;
   uint32_t size;
};

struct oa5_surface {
   uint32_t pixel_format;   /* MTLPixelFormat */
   uint32_t width, height;
   uint32_t pitch;          /* bytes, multiple of 64 */
   uint32_t layer_size;     /* bytes (array pitch) */
   struct oa5_addr base;
   /* 0: TILE5_LINEAR; 3: TILE5_3, rendered in sysmem as Mesa's fd5_gmem.c emit_mrt does for a
    * tiled resource (RB_MRT_BUF_INFO COLOR_TILE_MODE), pitch and rows as om_tl.h om_tl_layout */
   uint32_t tile_mode;
};

struct oa5_framebuffer {
   uint32_t width, height;
   unsigned nr_cbufs;
   struct oa5_surface cbuf[8];
};

/* MTLRenderPipelineColorAttachmentDescriptor */
struct oa5_blend {
   bool enable;
   uint8_t rgb_op, alpha_op;            /* MTLBlendOperation */
   uint8_t src_rgb, dst_rgb, src_alpha, dst_alpha; /* MTLBlendFactor */
   uint8_t write_mask;                  /* MTLColorWriteMask: R 8, G 4, B 2, A 1 */
};

struct oa5_vertex_attr {
   uint32_t format;         /* MTLVertexFormat, 0 = attribute not described */
   uint32_t offset;
   uint32_t buffer;         /* Metal buffer index of the layout */
};

struct oa5_vertex_layout {
   uint32_t stride;
   uint32_t step_function;  /* MTLVertexStepFunction: 0 constant, 1 per vertex, 2 per instance */
   uint32_t step_rate;
};

struct oa5_shader {
   const struct osc_file *f;
   const struct osc_entry *e;
   struct oa5_addr code;    /* where the caller uploaded osc_code() (64-byte aligned) */
   /* FS only, may be NULL: NULL-terminated Metal varying names this FS may read
    * although the VS does not write them (linked to no register, as Mesa's
    * ir3_link_shaders does for unwritten varyings: the value is undefined).
    * OceanMetal's function-constant fallback sets it for the inputs the
    * requested specialisation would not have read (docs/metal-ca-variants.md section 8);
    * any other unwritten varying fails the pipeline check. */
   const char *const *unlinked_ok;
};

/* deviations from Mesa that tools/oceangpu/gen-pipe.py (M7) makes; only for
 * reproducing those streams bit for bit */
enum oa5_compat {
   OA5_COMPAT_FS_TWO_QUADS = 1,      /* FS thread size TWO_QUADS even for double-threadsize code */
   OA5_COMPAT_VARMASK_WITH_POS = 2,  /* VPC_VAR_DISABLE also enables the position locations */
   /* diagnostic only (the shader sweep's helper-lane variants, docs/metal-shader-sweep.md section 13):
    * SP_FS_CTRL_REG0.LODPIXMASK, all helper invocations of a quad, for an FS that needs PIXLOD */
   OA5_COMPAT_FS_LODPIXMASK = 4,
};

struct oa5_pipeline {
   struct oa5_shader vs, fs;
   unsigned nr_cbufs;
   uint32_t color_format[8];          /* MTLPixelFormat per attachment, 0 = none */
   struct oa5_blend blend[8];
   struct oa5_vertex_attr attr[31];   /* MTLVertexDescriptor.attributes */
   struct oa5_vertex_layout layout[31];
   bool alpha_to_coverage;
   uint32_t compat;                   /* enum oa5_compat */
};

struct oa5_buffer {
   struct oa5_addr gpu;
   const void *cpu;         /* if set, pushed constant ranges are copied in-band (SS4_DIRECT) */
   uint32_t size;           /* bytes (for ldc/SSBO bounds and vertex fetch) */
};

struct oa5_texture {
   uint32_t pixel_format;   /* MTLPixelFormat */
   uint32_t texture_type;   /* MTLTextureType: 2 = 2D, 3 = 2DArray */
   uint32_t width, height, array_length, mip_levels;
   uint32_t pitch;          /* bytes of level 0 */
   uint32_t layer_size;     /* bytes */
   uint32_t swizzle;        /* MTLTextureSwizzleChannels packed r|g<<8|b<<16|a<<24, 0 = identity */
   struct oa5_addr base;
   /* 0: TILE5_LINEAR; 3: TILE5_3 (fd5_texture.c: a tiled slice, pitch aligned as fd5_layout's
    * fdl5_layout_image: 64 texels for 4-byte texels, 128 below; tools/oceanmetal/om_tl.h) */
   uint32_t tile_mode;
};

struct oa5_sampler {
   uint8_t min_filter, mag_filter;  /* MTLSamplerMinMagFilter: 0 nearest, 1 linear */
   uint8_t mip_filter;              /* MTLSamplerMipFilter: 0 not mipmapped, 1 nearest, 2 linear */
   uint8_t s, t, r;                 /* MTLSamplerAddressMode */
   uint8_t max_anisotropy;          /* 1..16 */
   uint8_t compare;                 /* MTLCompareFunction, 0 = never (= no compare) */
   bool unnormalized;               /* !normalizedCoordinates */
   bool seamless_cube;
   uint8_t border_color;            /* MTLSamplerBorderColor: 0 transparent black, 1 opaque black, 2 opaque white */
   float lod_min, lod_max;          /* lodMinClamp, lodMaxClamp */
};

struct oa5_stage_bindings {
   struct oa5_buffer buffers[31];               /* setVertexBuffer / setFragmentBuffer / *Bytes */
   const struct oa5_texture *textures[31];
   const struct oa5_sampler *samplers[16];
   const struct oa5_sampler *const_samplers[16]; /* if set, replaces constexpr sampler k (the cache's k-th record) */
   struct oa5_mem tex_table;    /* for shaders using indirect (s2en) texture access, see doc */
};

struct oa5_draw_state {
   float vp_translate[3], vp_scale[3];         /* see oa5_viewport_from_metal() */
   uint32_t scissor[4];                        /* x, y, w, h (MTLScissorRect) */
   struct oa5_stage_bindings vs, fs;
   struct oa5_buffer vertex_buffers[31];       /* by Metal buffer index */
   struct oa5_mem border;                      /* oa5_border_size() bytes when a sampler clamps to the border: the
                                                  emitter writes the colours (cpu NULL: must be zeroed, transparent
                                                  black only) */
   float blend_color[4];
   uint8_t cull_mode;                          /* MTLCullMode: 0 none, 1 front, 2 back */
   bool front_cw;                              /* GRAS_SU_CNTL.FRONT_CW (window-space winding) */
   bool provoking_first;                       /* false: last vertex provokes (as M7) */
   bool vp_cached;                             /* the stream's previous draw had this viewport: no WFI and no
                                                  viewport / viewport-scissor writes (Mesa emits them only
                                                  when the viewport is dirty); tools/oceanmetal's GMEM
                                                  recordings, where every draw runs once per bin */
};

struct oa5_draw {
   uint32_t primitive;      /* MTLPrimitiveType: 0 point, 1 line, 2 line strip, 3 triangle, 4 triangle strip */
   uint32_t vertex_start, vertex_count, instance_count, base_instance;
   /* indexed draws */
   uint32_t index_type;     /* 0 none, 1 = MTLIndexTypeUInt16 + 1, 2 = UInt32 + 1 */
   struct oa5_addr index_buffer;
   uint32_t index_buffer_size; /* bytes */
   int32_t base_vertex;
};

void oa5_ring_init(struct oa5_ring *r, uint32_t *dw, uint32_t cap, struct oa5_reloc *relocs, uint32_t reloc_cap);
void oa5_viewport_from_metal(struct oa5_draw_state *ds, double x, double y, double w, double h, double znear,
                             double zfar);

void oa5_emit_restore(struct oa5_ring *r);
void oa5_emit_sysmem_prep(struct oa5_ring *r, const struct oa5_framebuffer *fb);
void oa5_emit_draw_state(struct oa5_ring *r, const struct oa5_framebuffer *fb, const struct oa5_pipeline *p,
                         const struct oa5_draw_state *ds);
void oa5_emit_draw(struct oa5_ring *r, const struct oa5_pipeline *p, const struct oa5_draw *d);
/* before a draw whose FS reads the render target (framebuffer fetch): make
 * earlier draws' colour writes visible to the texture unit (fd5_draw.c).
 * SCRATCH8: 8 bytes the CCU_FLUSH_COLOR_TS event writes its timestamp to
 * (address 0 is an SMMU write fault per draw: boot 100) */
void oa5_emit_fb_read_barrier(struct oa5_ring *r, struct oa5_addr scratch8);
/* does the FS's code really read a render target? OSC_F_FB_FETCH is set by any [[color(n)]]
 * argument, also one the specialised CoreAnimation shaders declare and never sample (boot 115:
 * every draw drained the GPU for it). True only when the code samples a [[color(n)]] slot
 * (30 - n): through the texture table (sam.s2en, the only way the compiled CA shaders reach
 * it) or a plain t#23..30, and mkcache.py did not prove otherwise (OSC_F_FB_UNREAD). */
bool oa5_fs_reads_fb(const struct osc_entry *e);

/* Pipeline-constant state, made once per pipeline: oa5_emit_draw_state's
 * program packets (shader configs and code addresses, varying linkage, VPC /
 * HLSQ / SP setup; fd5_program_emit) and the linkage fact the rest of the
 * draw state needs. oa5_emit_draw_state_prebaked then emits exactly what
 * oa5_emit_draw_state would (relocations re-based), or leaves the program
 * packets out (SKIP_PROGRAM: the previous draw of the same render pass,
 * emitted without a restore in between, used the same pipeline; Mesa's
 * FD_DIRTY_PROG). IOVA / PRIV as the ring's. 0, or -1 with a message (the
 * pipeline check or the linkage failed). */
#define OA5_PROG_MAXDW     384
#define OA5_PROG_MAXRELOCS 8
struct oa5_prebaked {
   uint32_t dw[OA5_PROG_MAXDW];
   uint32_t n;
   struct oa5_reloc rel[OA5_PROG_MAXRELOCS];
   uint32_t nrel;
   uint8_t max_loc;
};
int oa5_prebake(const struct oa5_pipeline *p, struct oa5_prebaked *pb, uint64_t (*iova)(void *priv, uint32_t bo),
                void *priv, char *msg, unsigned msglen);
void oa5_emit_draw_state_prebaked(struct oa5_ring *r, const struct oa5_framebuffer *fb, const struct oa5_pipeline *p,
                                  const struct oa5_draw_state *ds, const struct oa5_prebaked *pb, bool skip_program);
/* a draw that continues a render pass whose earlier draws were emitted without
 * oa5_emit_restore / oa5_emit_sysmem_prep in between, and whose FS reads the
 * render target: after oa5_emit_fb_read_barrier, the texture cache invalidate
 * the restore would have done (fd5_emit_restore's UCHE_CACHE_INVALIDATE) */
void oa5_emit_tex_invalidate(struct oa5_ring *r);
void oa5_emit_sysmem_fini(struct oa5_ring *r, struct oa5_addr scratch16);

/* a MTLPixelFormat as a colour attachment: its RB_MRT / SP_FS_MRT encoding,
 * from the table the draws use; 0, or -1 when it cannot be one */
struct oa5_color_fmt {
   uint32_t rb;             /* a5xx_color_fmt */
   uint32_t swap;           /* a3xx_color_swap */
   uint32_t cpp;            /* bytes per pixel */
   bool srgb, is_float, is_int;
};
int oa5_color_format(uint32_t mtl, struct oa5_color_fmt *out);

/* the twelve A5XX_TEX_CONST words the draws emit for T (fd5 fill_tex_const),
 * with IOVA as the base (TEX_CONST_4/5); 0, or -1 with the emitter's message
 * (format, type, a pitch that is not a multiple of 64, a base offset that is
 * not 32-byte aligned). For offline checks (tools/oceanmetal/surf-host.c). */
int oa5_texture_words(const struct oa5_texture *t, uint64_t iova, uint32_t d[12], char *msg, unsigned msglen);

/* pipeline-creation checks (linkage by varying name, supported features);
 * 0 or -1 with a message */
int oa5_check_pipeline(const struct oa5_pipeline *p, char *msg, unsigned msglen);

/* bytes a stage's indirect texture table needs (0: the stage uses direct state) */
uint32_t oa5_tex_table_size(const struct oa5_shader *s);

/* ---- samplers (shared with tools/oceanmetal/compute_emit.c) */

/* a constexpr sampler record of the cache (decoded AIR state) -> emitter sampler;
 * 0, or -1 with a message (undecoded bits, bicubic filtering, min/max reduction) */
int oa5_const_sampler(const struct osc_const_sampler *cs, struct oa5_sampler *out, char *msg, unsigned msglen);
/* boot 167 (docs/60fps-plan.md section 10.7): when non-zero, RB_MODE_CNTL is written with this value in
 * oa5_emit_sysmem_prep of a framebuffer with a TILE5_3 colour buffer (a diagnostic of where the draws'
 * tiled writes differ from the 2D engine's; 0, the default: nothing extra, the streams as before) */
extern unsigned oa5_tiled_rt_rb_mode_cntl;
/* boot 171: when non-zero, a TILE5_3 colour buffer's RB_MRT_BUF_INFO COLOR_TILE_MODE is this value instead
 * (1..3; mtl-probe "tiled layout" tries them: the draws wrote another layout than the 2D engine and the
 * texture unit read); 0, the default: the surface's tile mode, the streams as before */
extern unsigned oa5_tiled_rt_tile_mode;
extern unsigned oa5_csamp_collisions; /* constexpr samplers that met an argument sampler's slot (stale cache) */
/* the samplers one stage's state holds, by hw slot: the bound ones, and constexpr sampler k
 * (the cache's k-th record, over[k] when set, else store[k] decoded from it) at its hw_index,
 * a slot below 16 that no sampler argument uses (in a stale cache that has one there, the bound
 * sampler wins); 0, or -1 with a message */
int oa5_stage_samplers(const struct osc_file *f, const struct osc_entry *e, const struct oa5_sampler *const bound[16],
                       const struct oa5_sampler *const over[16], struct oa5_sampler store[16],
                       const struct oa5_sampler *out[32], char *msg, unsigned msglen);
/* fd5_sampler_state_create: A5XX_TEX_SAMP_0..3 (NULL: fd5's dummy sampler);
 * *border |= the sampler reads the border colour */
void oa5_sampler_words(struct oa5_ring *r, const struct oa5_sampler *s, uint32_t bcolor, uint32_t d[4], bool *border);
bool oa5_sampler_uses_border(const struct oa5_sampler *s);
#define OA5_BORDER_COLOR_SIZE 0x80
/* fd5 setup_border_colors for one sampler (NULL: zeroes): OA5_BORDER_COLOR_SIZE bytes */
void oa5_border_entry(const struct oa5_sampler *s, void *entry);
/* bytes of ds->border a draw with these bindings needs (0: no sampler clamps to the border) */
uint32_t oa5_border_size(const struct oa5_pipeline *p, const struct oa5_draw_state *ds);

#endif
