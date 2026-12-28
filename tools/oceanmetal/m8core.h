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

/* MTLDataType value (bytes at P, of TYPE) -> the cache's 32-bit encoding;
 * -1 for a type the cache cannot key (vectors, structs, ...) */
int om_fc_value(uint32_t type, const void *p, uint32_t *out);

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

#endif
