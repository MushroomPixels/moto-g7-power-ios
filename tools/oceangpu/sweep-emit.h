/* SPDX-License-Identifier: MIT */
/*
 * sweep-emit: the GPU side of one shader-sweep test (tools/oceangpu/gen-sweep.py).
 * Plain C interface between sweepref.cpp (LLVM reference, C++) and the A5xx state
 * emitter (tools/metalsh/ocean_a5xx_emit.c, C): lays out one GPU buffer (IB,
 * shader code, vertex buffer, constant/device buffers, textures, descriptor
 * tables, border colours, render targets), emits the draw stream into it and
 * lists every dword that holds a GPU address (IB and descriptor tables alike),
 * so the phone only adds the buffer's GPU address.
 */
#ifndef SWEEP_EMIT_H
#define SWEEP_EMIT_H
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SE_MAXRT 4

struct se_buf {
   int bound;
   uint32_t size;
   const uint8_t *data;     /* size bytes */
};
struct se_tex {
   int bound;
   uint32_t fmt, w, h;      /* MTLPixelFormat 70 / 80, tightly packed rows of w * 4 bytes */
   const uint8_t *data;
};
struct se_samp {             /* Metal enum numbering (MTLSamplerMinMagFilter, MipFilter, AddressMode) */
   int bound;
   uint8_t minf, magf, mipf, s, t, r, unnorm;
};
struct se_stage {
   struct se_buf buf[31];
   struct se_tex tex[31];
   struct se_samp smp[16];
};
struct se_scene {
   const char *vs_lib, *vs_fn, *fs_lib, *fs_fn;
   uint32_t W, H, nrt;
   double vp[6];            /* Metal viewport x, y, w, h, znear, zfar */
   uint32_t stride, nvert, vbuf_size;
   const uint8_t *vbuf;
   uint32_t attr_fmt[31], attr_off[31]; /* MTLVertexFormat (0 = none), offset in the vertex */
   struct se_stage st[2];   /* 0 VS, 1 FS */
   int mesa;                /* 0: gen-pipe / M7 compat flags (as validated on hardware), 1: Mesa's choices */
   uint32_t compat_or;      /* more OA5_COMPAT_* bits (the sweep's diagnostic variants) */
   int keep_vertex_id;      /* 1: do not relabel SYSTEM_VALUE_VERTEX_ID as VERTEX_ID_ZERO_BASE (see se_build) */
   uint32_t tex_pitch_align; /* texture row alignment in bytes (multiple of 64); 0: 256, Mesa's fd5 layout */
};
struct se_reloc {
   uint32_t at;             /* byte offset in the buffer of the dword to patch */
   uint32_t offset;         /* buffer offset the address points at */
   uint32_t hi;             /* 1: the dword takes bits 63..32 */
   uint32_t orv;            /* ORed in */
};
struct se_out {
   uint8_t *mem;            /* buffer image, mem_cap bytes, zeroed by se_build */
   uint32_t mem_cap;
   uint32_t data_end;       /* bytes of mem to upload (everything below the render targets) */
   uint32_t buf_size;       /* ALLOC size */
   uint32_t ib_off, ib_ndw;
   uint32_t rt_off[SE_MAXRT], rt_pitch;
   struct se_reloc *rel;
   uint32_t nrel, relcap;
   uint32_t fs_flags, vs_flags; /* OSC_F_* of the two entries */
   uint32_t vs_code_dw, fs_code_dw;
   int patched_vertex_id;   /* the VS's vertex-id input was relabelled */
   char msg[256];
};

/* 0, or -1 with o->msg */
int se_build(const void *cache, size_t cache_len, const struct se_scene *s, struct se_out *o);

/* AIR constexpr sampler bits (the i64 of @__air_sampler_state*) -> Metal-numbered state;
 * -1 for bits this decoder does not know */
int se_decode_csamp(uint64_t packed, struct se_samp *out);

#ifdef __cplusplus
}
#endif
#endif
