/*
 * M8 core: the parts of OceanMetal's library / pipeline / draw code that do
 * not touch the Objective-C runtime, so that they build both into the
 * bundle (freestanding, sysinc/) and into the host check m8-host.c:
 *   - metallib (MTLB) function list and per-function CNST table parsing
 *     (format: docs/metal-shader-path.md section 2, tools/metalsh/metallib.py);
 *   - the function-constant digest of a set of values (cache key part 2,
 *     docs/metal-shader-cache.md 3.4);
 *   - Metal descriptor values -> struct oa5_pipeline / oa5_sampler;
 *   - the per-draw PM4 sequence through tools/metalsh/ocean_a5xx_emit.
 * SPDX-License-Identifier: MIT
 */
#ifndef OM_M8CORE_H
#define OM_M8CORE_H

#include <stddef.h>
#include <stdint.h>

#include "ocean_a5xx_emit.h"

/* ---- metallib */

struct om_mlib_fn {
	const char *name;               /* NUL-terminated, inside the library data */
	uint32_t type;                  /* metallib TYPE: 0 vertex, 1 fragment, 2 kernel, ... */
	const uint8_t *hash;            /* 32 bytes (HASH tag), NULL if absent */
	const uint8_t *cnst;            /* CNST tag payload (function constants), NULL if none */
	uint32_t cnst_len;
};

struct om_mlib {
	const uint8_t *b;
	size_t n;
	uint32_t count;                 /* functions */
	size_t fl_cur, fl_end;          /* iterator over the function list */
	uint32_t next;
	uint64_t pub_off, pub_size;
};

/* 0 ok, -1 not an MTLB file or out of bounds */
int om_mlib_open(struct om_mlib *m, const void *buf, size_t size);
/* next function: 1, 0 at the end, -1 malformed */
int om_mlib_next(struct om_mlib *m, struct om_mlib_fn *fn);
/* function constant NAME of FN: its index and MTLDataType; 0 found, -1 not */
int om_mlib_fc_lookup(const struct om_mlib_fn *fn, const char *name, uint32_t *index, uint32_t *type);
/* for logging: number of CNST records */
uint32_t om_mlib_fc_count(const struct om_mlib_fn *fn);
/* function constant INDEX of FN: its name and MTLDataType; 0 found, -1 not */
int om_mlib_fc_name(const struct om_mlib_fn *fn, uint32_t index, const char **name, uint32_t *type);

/* MTLDataType value (bytes at P, of TYPE) -> the cache's 32-bit encoding;
 * -1 for a type the cache cannot key (vectors, structs, ...) */
int om_fc_value(uint32_t type, const void *p, uint32_t *out);

/* ---- function-constant cache misses (library.c, built on the host with
 * -DOM_FC_HOST; docs/metal-ca-variants.md section 8) */

/* one MTLFunctionConstantValues entry into REC[*NREC] (0, or -1 with *WHY) */
int om_fc_add(const struct om_mlib_fn *fn, const char *name, uint32_t index, uint32_t type, const void *data,
              struct osc_fc *rec, unsigned cap, unsigned *nrec, const char **why);
/* the set as a tools/metalsh/mkcache.py --variants line (no newline); length */
unsigned om_fc_variant_line(const struct om_mlib_fn *fn, const struct osc_fc *rec, unsigned nrec, char *buf,
                            unsigned cap);
/* log a miss once per (function, digest): 1 logged, 0 repeat. OUTCOME goes
 * into the line's comment. */
int om_fc_miss_log(const struct om_mlib_fn *fn, const struct osc_fc *rec, unsigned nrec, uint64_t digest,
                   const char *outcome);
/* the miss file: $OCEANMETAL_FC_MISS_LOG or /private/var/tmp/oceanmetal-fc-misses.txt ("" none) */
const char *om_fc_miss_path(void);
/* OCEANMETAL_FC_STRICT set (and not "0"): no fallback */
int om_fc_strict(void);

/* how a missed fixed_frag_lph_c{ph,pf} set runs on a cached generic one */
struct om_fc_fallback {
	const struct osc_entry *entry;  /* fixed_frag_lph_cpf with fc_generic 1 */
	uint8_t config[64];             /* FragmentShaderConfig of the requested set (52 bytes, 0-padded) */
	int8_t config_buffer;           /* the FS buffer it is bound to (config_buffer: 0) */
	uint32_t nan_buffers;           /* FS constant buffers the request does not declare: bound to qNaN */
	uint32_t nan_half;              /* ... of them, half-typed (0x7e00 halves, else 0x7fc00000 floats) */
	uint32_t null_textures;         /* FS textures the request does not declare: bound to none */
	const char *unlinked_ok[5];     /* NULL-terminated: varyings the request would not have read */
	unsigned extra;                 /* fc_has_* that are 1 in the substitute and 0 in the request */
};
/* 0 and *OUT, or -1 with *WHY: REQ (one of the library's NFN functions FNS)
 * with constants REC has no cache entry; can it run on a cached generic set? */
int om_fc_fallback(const struct osc_file *c, const struct om_mlib_fn *fns, unsigned nfn, const struct om_mlib_fn *req,
                   const struct osc_fc *rec, unsigned nrec, struct om_fc_fallback *out, const char **why);

/* ---- pipeline */

struct om_m8_color {
	uint32_t pixel_format;          /* MTLPixelFormat */
	struct oa5_blend blend;
};

/* Fill P from the cache entries and the descriptor values (code addresses
 * are set later by the caller). 0 or -1 with MSG. */
int om_m8_pipeline_init(struct oa5_pipeline *p, const struct osc_file *f, const struct osc_entry *vs,
                        const struct osc_entry *fs, unsigned ncolor, const struct om_m8_color *color,
                        const struct oa5_vertex_attr attr[31], const struct oa5_vertex_layout layout[31],
                        int alpha_to_coverage, uint32_t compat, char *msg, unsigned msglen);
/* the same, with the FS varyings that may stay unwritten by the VS
 * (struct oa5_shader.unlinked_ok; the list must outlive P) */
int om_m8_pipeline_init_ex(struct oa5_pipeline *p, const struct osc_file *f, const struct osc_entry *vs,
                           const struct osc_entry *fs, unsigned ncolor, const struct om_m8_color *color,
                           const struct oa5_vertex_attr attr[31], const struct oa5_vertex_layout layout[31],
                           int alpha_to_coverage, uint32_t compat, const char *const *fs_unlinked_ok, char *msg,
                           unsigned msglen);

/* MTLSamplerDescriptor values -> emitter sampler */
void om_m8_sampler_init(struct oa5_sampler *s, uint32_t min_filter, uint32_t mag_filter, uint32_t mip_filter,
                        uint32_t s_mode, uint32_t t_mode, uint32_t r_mode, uint32_t max_anisotropy, uint32_t compare,
                        int normalized, uint32_t border, float lod_min, float lod_max);
/* does the sampler read the border colour (ClampToZero / ClampToBorderColor) */
int om_m8_sampler_uses_border(const struct oa5_sampler *s);

/* fd5 linear layout of a 2D texture's layer (rows padded to 32) */
uint32_t om_m8_layer_size(uint32_t pitch, uint32_t height);

/* ---- one draw: restore, sysmem prep, (fb read barrier), state, draw, fini
 * (the M6/M7 per-draw sequence) into R; 0 or -1 (R->msg) */
int om_m8_emit(struct oa5_ring *r, const struct oa5_framebuffer *fb, const struct oa5_pipeline *p,
               const struct oa5_draw_state *ds, const struct oa5_draw *d, struct oa5_addr scratch16);

/* ---- the same with the pipeline's prebaked program (PB, oa5_prebake; NULL: built
 * here, as om_m8_emit) and, CONT, as a draw that continues the render pass of the
 * draw emitted just before it into the same stream: the caller has taken that
 * draw's fini back off the stream (its last om_m8_fini_dwords() dwords), and
 * this draw leaves out the restore and the sysmem prep (once per pass, as
 * Mesa's batch); an FS that reads the render target gets the fb read barrier
 * plus the texture cache invalidate the restore did. SAME_PROG (with CONT and
 * PB): the previous draw used the same pipeline: no program packets either.
 * Ends with the fini like every draw, so the stream is complete after any
 * draw. 0 or -1 (R->msg) */
int om_m8_emit_ex(struct oa5_ring *r, const struct oa5_framebuffer *fb, const struct oa5_pipeline *p,
                  const struct oa5_prebaked *pb, int cont, int same_prog, const struct oa5_draw_state *ds,
                  const struct oa5_draw *d, struct oa5_addr scratch16);
/* A draw recorded for a GMEM pass (objects.c, gmem.c): what om_m8_emit_ex emits for a draw that
 * continues the pass (CONT 1), without the fini: the fb read barrier + texture cache invalidate
 * when the FS reads the render target, the draw state (no program packets with PB and SAME_PROG),
 * the draw. The pass's first draw must not skip the program: the bins run the recording again
 * after its last draw. 0 or -1 (R->msg) */
int om_m8_emit_body(struct oa5_ring *r, const struct oa5_framebuffer *fb, const struct oa5_pipeline *p,
                    const struct oa5_prebaked *pb, int same_prog, const struct oa5_draw_state *ds,
                    const struct oa5_draw *d, struct oa5_addr scratch16);
/* 1 when a draw of P gets the framebuffer-fetch barrier (its FS's code reads the render target,
 * oa5_fs_reads_fb; a [[color(n)]] argument alone is not enough). With g_om_fb_all set
 * (render.c, OCEANMETAL_FB_BARRIER=all): every FS that declares a [[color(n)]] argument
 * (OSC_F_FB_FETCH), the boot-115 behaviour */
int om_m8_fb_barrier(const struct oa5_pipeline *p);
extern int g_om_fb_all;
/* om_m8_emit_ex with the barrier decided by the caller: BARRIER 1 emits the framebuffer-fetch
 * barrier (after the sysmem prep, or, with CONT, plus the texture cache invalidate), 0 leaves it
 * out. om_m8_emit_ex(...) is om_m8_emit_fb(..., om_m8_fb_barrier(p), ...). */
int om_m8_emit_fb(struct oa5_ring *r, const struct oa5_framebuffer *fb, const struct oa5_pipeline *p,
                  const struct oa5_prebaked *pb, int cont, int same_prog, int barrier,
                  const struct oa5_draw_state *ds, const struct oa5_draw *d, struct oa5_addr scratch16);

/* ---- which continued draws need the framebuffer-fetch barrier (docs/60fps-plan.md section 13)
 *
 * In sysmem a draw that reads the render target (framebuffer fetch) reads memory through the
 * texture cache, behind the colour cache (CCU): the barrier (CCU flush + WFI, UCHE invalidate +
 * WFI) makes the earlier draws' writes visible, and drains the GPU. A draw that starts a pass in
 * the stream (not continued) comes after the previous draw's fini (CCU flushed) and its own
 * restore (UCHE invalidated) and sysmem prep: nothing it reads is in a cache. A continued draw
 * reads only its own pixels, so the barrier is needed only if a draw since the last colour flush
 * (the pass's first draw in the stream, or the last barrier) wrote a pixel this draw can touch.
 * Each draw's rectangle is its viewport intersected with its scissor (render.c gm_draw_rect: the
 * emitter sets both as the screen and viewport scissors, so no pixel outside is written or
 * read). The list holds the rectangles drawn since the last flush; more than OM_FBW_MAX merge into
 * their bounding box (only ever larger: never a missed overlap). */
#define OM_FBW_MAX 64
struct om_fbw {
	uint32_t n;
	uint32_t r[OM_FBW_MAX][4];      /* x0, y0, x1, y1 (exclusive) */
};
/* does a draw whose FS reads the render target (FETCH) get the barrier? CONT: it continues the
 * pass; OVERLAP: the overlap test is on (0: every reading draw gets it, as before); RECT: the
 * draw's rectangle. Pure: om_fbw_note records the draw once it is placed */
int om_fbw_need(const struct om_fbw *w, int fetch, int cont, int overlap, const uint32_t rect[4]);
/* after a draw went into the stream: not CONT or BARRIER (a flush point): the list is RECT
 * alone; otherwise RECT is added */
void om_fbw_note(struct om_fbw *w, int cont, int barrier, const uint32_t rect[4]);
/* dwords of the fini every om_m8_emit / om_m8_emit_ex draw ends with */
uint32_t om_m8_fini_dwords(int markers);
/* that fini again at DW (render.c: a continued draw that did not fit overwrote the previous
 * draw's fini, and the chunk ends after that draw); returns its dwords */
uint32_t om_m8_write_fini(uint32_t *dw, int markers, struct oa5_addr scratch16);

#endif
