/*
 * M8 (real shaders and render state) inside OceanMetal: the interface
 * between objects.c (M6 queue / command buffer / encoder / resources) and
 * library.c (MTLLibrary / MTLFunction, the shader cache) and render.c
 * (pipelines from the cache, samplers, render encoder state and draws).
 * Include after runtime.h. All hidden (-fvisibility=hidden).
 * SPDX-License-Identifier: MIT
 */
#ifndef OM_M8_H
#define OM_M8_H

struct osc_file;
struct osc_entry;
struct om_fc_fallback;

/* ---- provided by objects.c */

/* what render.c needs to know about an OceanMTLBuffer / OceanMTLTexture;
 * the GPU allocation is made if it is missing (ga 0 if that fails) */
struct om_res_view {
	uint64_t ga;
	uint8_t *cpu;           /* the CPU view (-contents): mapped GPU memory, or a shadow synced around GPU work */
	uint64_t len;
	uint32_t w, h, pitch;   /* textures */
	uint64_t fmt;           /* MTLPixelFormat (textures) */
	int is_tex;
	uint32_t tile;          /* render target tile mode (0 linear, 3 TILE5_3: om_res rt_tile) */
};
int om_res_view(id obj, struct om_res_view *v);
/* begin the encoder's pass if needed (its loadAction clear goes first);
 * the command buffer and colour attachment 0; 0 if the pass cannot draw */
int om_enc_pass(id enc, id *cb, struct om_res_view *rt);
/* append a finished draw's dwords to the command buffer's IB */
int om_cb_append(id cb, const uint32_t *dw, uint32_t n);
/* render.c writes its draws straight into the command buffer's IB: the chunk of
 * the stream being written (allocated if needed), its dword count *N, capacity
 * *CAP and an epoch (*NSTEPS) that changes with every CPU step and every new
 * chunk (either ends a GPU range: a draw after it cannot continue the pass);
 * NULL if CB is not a command buffer or there is no memory */
uint32_t *om_cb_stream(id cb, uint32_t *n, uint32_t *cap, uint32_t *nsteps);
/* the chunk being written is full: start another (its last draw is complete);
 * 0 if out of memory or the chunk is empty (docs/metal-m10.md "Growable
 * command streams") */
int om_cb_stream_next(id cb);
/* the stream now holds N dwords (the last ones a new draw) */
void om_cb_stream_done(id cb, uint32_t n);
void om_cb_fail(id cb, const char *why);
/* GMEM (objects.c, gmem.c, docs/metal-gmem.md): 1 when the encoder's pass records its M8 draws
 * (begins the pass like om_enc_pass); then each draw goes where om_enc_gm_space says (FETCH: its
 * FS reads the render target; *ROOM dwords at most), and om_enc_gm_put says how many it took and
 * the pixels it can touch ([x0, x1) x [y0, y1)); om_enc_gm_next when it did not fit (0, like
 * NULL from om_enc_gm_space: the recording ended, draw the usual way, no pass to continue) */
int om_enc_gm(id enc);
/* a draw wrote RECT ([x0, x1) x [y0, y1)) of the pass's target (the scanout publish's dirty rectangle) */
void om_enc_scan_rect(id enc, const uint32_t rect[4]);
uint32_t *om_enc_gm_space(id enc, int fetch, uint32_t *room);
void om_enc_gm_put(id enc, uint32_t n, const uint32_t rect[4], int fetch);
int om_enc_gm_next(id enc);
/* gputime.c (OCEANMETAL_GPU_TIME): an M8 draw went into CB's open pass, its fragment shader FS
 * (cache name) of FS_INSTRS instructions, through the generic fallback or not */
void om_gt_draw(id cb, const char *fs, uint32_t fs_instrs, int fallback);
/* gputime.c: the open pass's last draw sampled TEX_KB of fragment textures, BLEND: blending on,
 * TILED of them from a TILE5_3 copy (tiled.c), ANISO fragment samplers with maxAnisotropy > 1 */
void om_gt_draw_mem(id cb, uint32_t tex_kb, int blend, uint32_t tiled, uint32_t aniso);
/* tiled.c: a draw of CB samples TEX (descriptor *T, as texture_view made it): 1 = *T now describes
 * its TILE5_3 copy, object *SOBJ, which the caller keeps with the command buffer */
struct oa5_texture;
int om_tl_sample(id cb, id tex, struct oa5_texture *t, id *sobj);
/* tscan.c: the same for the scanout copy's TILE5_3 form (OCEANMETAL_TILED_SCANOUT) */
int om_tsc_sample(id cb, id tex, struct oa5_texture *t, id *sobj);
/* a texture the GPU reads in this command buffer (uploaded if the CPU changed it) */
int om_cb_use_texture(id cb, id tex);
/* a buffer the GPU reads in this command buffer (M10: synced or copied before
 * its GPU work when it needs it; write-combined mapped buffers need nothing);
 * 0 (and the command buffer fails) when its resource list is full */
int om_cb_use_buffer(id cb, id buf);
/* a buffer or texture the GPU reads in this command buffer, kept alive until it retired (listed
 * and synced as om_cb_use_* do; write-combined buffers only retained); 0 (the command buffer
 * fails) when its resource list is full */
int om_cb_hold(id cb, id obj);
/* render.c's per-encoder state slot (freed with om_m8_enc_free) */
void **om_enc_m8(id enc);
/* the M8 pipeline bound to the encoder, NULL if none or the built-in one */
void *om_enc_pipeline_m8(id enc);
/* GPU address of the 16-byte CCU flush scratch (0 if the GPU is not open) */
uint64_t om_gpu_scratch(void);
/* OCEANMETAL_DUMP: append what texture TEX is (size, format, pitch, GPU address, IOSurface id and
 * mode) to L; the dump's draw limit (0: off) */
struct line;
void om_dump_tex(struct line *l, id tex);
uint32_t om_dump_limit(void);

/* ---- library.c */

/* shader cache (loaded on first use), NULL if there is none */
const struct osc_file *om_shader_cache(void);
/* the cache entry behind an OceanMTLFunction (NULL: no entry; *why says why) */
const struct osc_entry *om_function_entry(id fn, const char **why);
int om_is_function(id fn);
/* non-NULL when that entry is the generic stand-in for a missed constant set */
const struct om_fc_fallback *om_function_fallback(id fn);
int om_library_init(Class dev);

/* ---- render.c */

int om_m8_init(Class dev, Class renc);
/* newRenderPipelineStateWithDescriptor:error: with vertex/fragment functions */
void *om_m8_pipeline_new(id dev, id desc, id *error);
void om_m8_pipeline_free(void *pipe);
void om_m8_enc_free(void *st);
/* drawPrimitives:... with an M8 pipeline */
void om_m8_draw_primitives(id enc, void *pipe, uint64_t prim, uint64_t start, uint64_t count, uint64_t inst,
                           uint64_t base_inst);

/* render.c, for compute.c (M11): the shared shader code heap (the chunk buffer
 * holding cache entry E's code and the offset; -1 if full), the set*Bytes
 * arena pool (64 KB write-combined buffers, +1 from get, put takes it back),
 * and the emitter state of an OceanMTLSamplerState (NULL: not one) */
struct oa5_sampler;
#define OM_ARENA_SIZE (64u << 10)
int om_code_heap(id dev, const struct osc_file *f, const struct osc_entry *e, id *buf, uint32_t *off);
id om_arena_get(id dev);
void om_arena_put(id b);
const struct oa5_sampler *om_sampler_state(id s);

/* ---- shared helpers (render.c, library.c) */
id om_nserror(const char *what, const char *detail);
id om_nsstring(const char *s);
const char *om_cstring(id nsstring);

#endif
