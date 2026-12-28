/* SPDX-License-Identifier: MIT */
/*
 * compute_emit.h - A5xx (Adreno 506) compute dispatch emitter for Metal
 * kernels from the AOT shader cache (docs/metal-m11.md). No Objective-C, no
 * allocation: builds into the bundle (freestanding, sysinc/) and into the host
 * check compute-host.c.
 *
 * The packet sequence follows Mesa's freedreno a5xx driver (MIT): fd5_compute.c
 * (cs_program_emit, fd5_launch_grid), fd5_emit.c (fd5_emit_cs_state,
 * emit_textures[_indirect], emit_ubos, emit_ssbos, emit_border_color),
 * fd5_image.c (fd5_emit_images), fd5_program.c (fd5_emit_shader[_obj]),
 * ir3_const.h (ir3_emit_cs_consts: user consts, immediates, CS driver params).
 * Register names come from compute_regs.h, generated from a5xx.xml by
 * tools/metalsh/gen-a5xx-regs.py (check.sh regenerates and compares it).
 *
 * It writes into the same struct oa5_ring as tools/metalsh/ocean_a5xx_emit.c
 * (so a dispatch can start with oa5_emit_restore) and uses its texture,
 * sampler and buffer structs, with Metal enum numbering.
 *
 * Usage (one dispatch):
 *   oa5_ring_init(&r, buf, ndw, relocs, nrel);
 *   if (ocs_emit_dispatch(&r, &kernel, &bindings, &grid, scratch) != 0) puts(r.msg);
 */
#ifndef OCEAN_COMPUTE_EMIT_H
#define OCEAN_COMPUTE_EMIT_H

#include <stdbool.h>
#include <stdint.h>

#include "ocean_a5xx_emit.h"

/* a5xx compute limits (freedreno_devices.py A5xxGPUInfo for 506, fd5_get_compute_state_info) */
#define OCS_THREADSIZE_BASE     32u     /* threads per wave at TWO_QUADS; FOUR_QUADS doubles it */
#define OCS_MAX_WG_WAVES        16u
#define OCS_REG_SIZE_VEC4       64u
#define OCS_WAVE_GRANULARITY    1u
#define OCS_SHARED_MEM_SIZE     (32u * 1024u)   /* cs_shared_mem_size */
#define OCS_MAX_LOCAL_SIZE      1024u           /* HLSQ_CS_NDRANGE_0.LOCALSIZE* are 10 bits (size - 1) */

struct ocs_kernel {
   const struct osc_file *f;
   const struct osc_entry *e;
   struct oa5_addr code;    /* where the caller uploaded osc_code() (64-byte aligned) */
};

/* what the compute encoder has bound, by Metal index */
struct ocs_bindings {
   struct oa5_buffer buffers[31];               /* setBuffer:offset:atIndex: / setBytes:length:atIndex: */
   const struct oa5_texture *textures[31];      /* setTexture:atIndex: (read, sampled and written textures) */
   const struct oa5_sampler *samplers[16];      /* setSamplerState:atIndex: */
   const struct oa5_sampler *const_samplers[16]; /* if set, replaces constexpr sampler k (hw s#16+k) from the cache */
   uint32_t threadgroup_len[31];                /* setThreadgroupMemoryLength:atIndex: */
   struct oa5_mem tex_table;    /* ocs_tex_table_size() bytes when the kernel uses indirect (s2en) textures */
   struct oa5_mem border;       /* ocs_border_size() bytes (CPU-visible) when a sampler clamps to the border */
};

struct ocs_grid {
   uint32_t groups[3];      /* threadgroups per grid */
   uint32_t local[3];       /* threads per threadgroup */
   uint32_t threads[3];     /* dispatchThreads: the grid size in threads (HLSQ_CS_NDRANGE GLOBALSIZE);
                               0 = groups * local (dispatchThreadgroups) */
};

/* pipeline creation: can this cache entry run as a kernel (supported features);
 * 0, or -1 with a message */
int ocs_check_kernel(const struct osc_file *f, const struct osc_entry *e, char *msg, unsigned msglen);

/* MTLComputePipelineState maxTotalThreadsPerThreadgroup / threadExecutionWidth
 * (fd5_get_compute_state_info: waves limited by the register footprint) */
void ocs_kernel_limits(const struct osc_entry *e, uint32_t *max_threads, uint32_t *exec_width);

/* bytes of the indirect texture table the kernel needs (0: direct state) */
uint32_t ocs_tex_table_size(const struct ocs_kernel *k);

/* does any sampler of the kernel (bound or constexpr) read the border colour */
bool ocs_needs_border(const struct ocs_kernel *k, const struct ocs_bindings *b);
/* bytes of b->border the dispatch needs (0x80 per sampler slot; 0: none clamps to the border) */
uint32_t ocs_border_size(const struct ocs_kernel *k, const struct ocs_bindings *b);

/* the device buffer / writable texture / threadgroup slots the kernel uses (Metal indices) */
uint32_t ocs_device_buffer_mask(const struct ocs_kernel *k);   /* SSBOs (the GPU may write them) */
uint32_t ocs_constant_buffer_mask(const struct ocs_kernel *k); /* UBOs: pushed or read with ldc */
uint32_t ocs_texture_mask(const struct ocs_kernel *k);         /* read / sampled textures */
uint32_t ocs_image_mask(const struct ocs_kernel *k);           /* writable textures */
uint32_t ocs_threadgroup_mask(const struct ocs_kernel *k);     /* [[threadgroup(n)]] arguments */

/* One dispatch: the restore, the CS program, textures/samplers, UBOs,
 * SSBOs, images, constants (pushed ranges, immediates, driver params), the
 * NDRANGE, CP_EXEC_CS, then a cache flush timestamp to SCRATCH16 and a WFI
 * so that the writes are in memory for what follows. 0, or -1 (r->msg). */
int ocs_emit_dispatch(struct oa5_ring *r, const struct ocs_kernel *k, const struct ocs_bindings *b,
                      const struct ocs_grid *g, struct oa5_addr scratch16);

/* format support for compute textures: 1 if MTLPixelFormat FMT can be read / written */
int ocs_format_ok(uint32_t fmt, int write);

#endif
