/* SPDX-License-Identifier: MIT */
/*
 * ocean_shader_cache.h - read the AOT Adreno 506 shader cache written by
 * tools/metalsh/mkcache.py (build/metalsh/ocean-shaders.cache).
 * File format: docs/metal-shader-cache.md. Header only, C99, no libc calls
 * besides memcmp/memcpy; every offset is bounds-checked by osc_open().
 *
 *   struct osc_file f;
 *   if (osc_open(&f, buf, len) != 0) ...;              // buf stays owned by the caller
 *   const struct osc_entry *e = osc_find(&f, hash32, osc_fc_digest(fcs, n));
 *   const uint32_t *code = osc_code(&f, e);           // e->code_dwords dwords
 *   const struct osc_hw_input *in = osc_hw_inputs(&f, e);  // e->arr[OSC_A_HWIN].count
 *
 * All structures are little endian and naturally aligned in the file; the
 * accessors return pointers into the caller's buffer (which must be 8-byte
 * aligned).
 */
#ifndef OCEAN_SHADER_CACHE_H
#define OCEAN_SHADER_CACHE_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define OSC_MAGIC   0x4348534fu /* "OSHC" */
#define OSC_VERSION 2 /* 2: decoded constexpr samplers (40-byte CSAMP records) */

struct osc_header {
   uint32_t magic;          /* OSC_MAGIC */
   uint16_t version;        /* OSC_VERSION */
   uint16_t header_size;    /* 96 */
   uint32_t gpu_id;         /* 506 */
   uint32_t chip_id;        /* 0x05000600 */
   uint32_t entry_count, entry_size, entries_off;   /* sorted by (func_hash, fc_digest) */
   uint32_t lib_count, lib_size, libs_off;
   uint32_t alias_count, alias_size, aliases_off;   /* sorted by (library, function) */
   uint32_t strings_off, strings_size;              /* NUL-terminated, offset 0 = "" */
   uint32_t data_off, data_size;                    /* code + per-entry arrays */
   uint32_t file_size;
   uint32_t flags;          /* 0 */
   uint8_t tool_id[16];     /* first 16 bytes of SHA-256 of the air2ir3 binary */
   uint32_t pad;
};

struct osc_library {
   uint32_t name;           /* string: "QuartzCore-default", "pipelinelib/003", ... */
   uint32_t path;           /* string: source path relative to the repository */
   uint32_t function_count; /* functions in the metallib (all types) */
   uint8_t uuid[16];        /* metallib UUID header tag, 0 if none */
   uint32_t flags;
};

/* (library, function index) -> entry; one per compiled variant */
struct osc_alias {
   uint32_t library, function, fc_digest_lo, entry;
};

enum osc_stage { OSC_STAGE_VERTEX = 0, OSC_STAGE_FRAGMENT = 1, OSC_STAGE_COMPUTE = 2 };

enum osc_entry_flags {
   OSC_F_DOUBLE_THREADSIZE = 1u << 0,  /* FS: Mesa uses FOUR_QUADS */
   OSC_F_NEED_PIXLOD = 1u << 1,        /* SP_FS_CTRL_REG0.PIXLODENABLE */
   OSC_F_NEED_FULL_QUAD = 1u << 2,
   OSC_F_HAS_KILL = 1u << 3,           /* late Z */
   OSC_F_NO_EARLYZ = 1u << 4,
   OSC_F_HAS_SSBO = 1u << 5,           /* HLSQ_xS_CNTL.SSBO_ENABLE, SB4_SSBO state */
   OSC_F_FRAG_FACE = 1u << 6,
   OSC_F_MERGEDREGS = 1u << 7,
   OSC_F_NEED_DRIVER_PARAMS = 1u << 8, /* const alloc OSC_CALLOC_DRIVER_PARAMS must be uploaded */
   OSC_F_HAS_BRANCH = 1u << 9,         /* flow control in the code (from the disassembly) */
   OSC_F_USES_LDC = 1u << 10,          /* reads UBOs with ldc: SB4_UBO state (ldc_ubo_mask) */
   OSC_F_USES_GLOBAL_MEM = 1u << 11,   /* ldg/stg */
   OSC_F_USES_PRIVATE_MEM = 1u << 12,  /* pvtmem_size / ldp / stp */
   OSC_F_USES_INDIRECT_TEX = 1u << 13, /* sam*.s2en: texture/sampler tables in memory */
   OSC_F_WRITES_PSIZE = 1u << 14,
   OSC_F_WRITES_DEPTH = 1u << 15,
   OSC_F_USES_IMAGE = 1u << 16,        /* ldib/stib/atomics: writable textures */
   OSC_F_USES_SHARED = 1u << 17,       /* threadgroup memory */
   OSC_F_FB_FETCH = 1u << 18,          /* reads [[color(n)]]: render target n as texture 30-n */
   OSC_F_USES_RASTER_ORDER = 1u << 19, /* a texture argument has a raster order group */
   OSC_F_TILE_FALLBACK = 1u << 20,     /* tile shader compiled with air2ir3 -tile-fallback (imageblock = RT texture) */
   OSC_F_FB_UNREAD = 1u << 21,         /* FB_FETCH, but the code never samples a [[color(n)]] slot (no t#30-n,
                                        * every sam.s2en index a known other immediate; mkcache.py fb_reads):
                                        * no framebuffer-fetch barrier (oa5_fs_reads_fb) */
};

/* indices into osc_entry.arr[] */
enum osc_array {
   OSC_A_FC = 0,      /* struct osc_fc: the function-constant values of this variant */
   OSC_A_HWIN = 1,    /* struct osc_hw_input: ir3_shader_variant inputs[] */
   OSC_A_HWOUT = 2,   /* struct osc_hw_output: outputs[] */
   OSC_A_BIND = 3,    /* struct osc_binding: Metal arguments and outputs */
   OSC_A_UBO = 4,     /* struct osc_ubo_push: UBO ranges pushed into the const file */
   OSC_A_CALLOC = 5,  /* struct osc_const_alloc: ir3 const-file allocations */
   OSC_A_CSAMP = 6,   /* struct osc_const_sampler: constexpr samplers */
   OSC_A_COUNT = 8,
};

struct osc_array_ref {
   uint32_t off;            /* relative to header.data_off; 8-byte aligned */
   uint16_t count, size;    /* size = record size in bytes */
};

struct osc_entry {
   uint8_t func_hash[32];   /* metallib HASH tag = SHA-256 of the function's wrapped bitcode */
   uint64_t fc_digest;      /* osc_fc_digest() of the FC values, 0 = compiled without any */
   uint32_t name;           /* string: Metal function name */
   uint32_t library;        /* first library the function was found in */
   uint32_t function;       /* index in that library's function list */
   uint32_t flags;          /* enum osc_entry_flags */
   uint8_t stage;           /* enum osc_stage */
   uint8_t metal_type;      /* metallib TYPE: 0 vertex, 1 fragment, 2 kernel */
   uint8_t fb_fetch_tex;    /* hw texture slot read for [[color(0)]] (30), 0xff none */
   uint8_t branchstack_hw;  /* SP_xS_CTRL_REG0.BRANCHSTACK (ir3_shader_branchstack_hw) */
   int8_t max_reg;          /* FULLREGFOOTPRINT = max_reg + 1 */
   int8_t max_half_reg;     /* HALFREGFOOTPRINT = max_half_reg + 1 */
   uint16_t constlen;       /* vec4 (multiple of 4) */
   uint16_t instrlen;       /* units of 16 instructions (HLSQ_xS_CNTL.INSTRLEN, NUM_UNIT) */
   uint16_t total_in;       /* FS: scalar varying components (VPC_CNTL_0.VARYING) */
   uint32_t code_off;       /* relative to data_off, 64-byte aligned */
   uint32_t code_dwords;    /* >= instrlen * 32 (ir3 pads >= 4 nops) */
   uint32_t instrs_count;
   uint32_t constant_data_size; /* always 0 so far (NIR constant data) */
   uint32_t pvtmem_size;    /* bytes per fiber */
   uint32_t shared_size;    /* bytes */
   uint8_t num_samp;        /* ir3 num_samp (textures/samplers, 1:1) */
   uint8_t fragcoord_compmask;
   uint8_t num_ubos;        /* ir3 const_state num_ubos */
   uint8_t num_driver_params;
   uint32_t tex_mask;       /* t#N used directly (disassembly) */
   uint32_t samp_mask;      /* s#N used directly */
   uint32_t image_mask;     /* Metal indices of writable textures */
   uint32_t ssbo_mask;      /* Metal indices of used device buffers */
   uint32_t ldc_ubo_mask;   /* UBO (Metal buffer) indices read with ldc (disassembly) */
   uint32_t reserved;
   uint16_t imm_base_vec4;  /* immediates go to the const file from here */
   uint16_t imm_count;      /* u32 values */
   uint32_t imm_off;        /* relative to data_off */
   struct osc_array_ref arr[OSC_A_COUNT];
};

/* MTLDataType numbering for osc_fc.type */
struct osc_fc {
   uint16_t id;
   uint8_t type;            /* MTLDataType: 53 bool, 29 int, 33 uint, 3 float, 16 half, ... */
   uint8_t flags;           /* bit 0: defined */
   uint32_t value;          /* bit pattern (bool 0/1, int, float bits) */
};

enum osc_hw_input_flags {
   OSC_IN_SYSVAL = 1, OSC_IN_BARY = 2, OSC_IN_FLAT = 4, OSC_IN_RASTERFLAT = 8, OSC_IN_HALF = 16,
};

/* slot: VS gl_vert_attrib (VERT_ATTRIB_GENERIC0 = 15 + Metal attribute), FS
 * gl_varying_slot (VARYING_SLOT_VAR0 = 32 + binding.varying_slot), or a
 * gl_system_value when OSC_IN_SYSVAL (Mesa shader_enums.h numbering) */
struct osc_hw_input {
   uint8_t slot, regid, compmask, inloc;
   uint8_t flags;           /* enum osc_hw_input_flags */
   uint8_t pad[3];
};

/* slot: VS gl_varying_slot (0 POS, 1 PSIZ, 32+n VARn), FS gl_frag_result
 * (0 DEPTH, 4+n DATAn) */
struct osc_hw_output {
   uint8_t slot, regid, half, pad;
};

enum osc_binding_kind {
   OSC_B_OTHER = 0, OSC_B_BUFFER_CONSTANT, OSC_B_BUFFER_DEVICE, OSC_B_TEXTURE, OSC_B_IMAGE, OSC_B_SAMPLER,
   OSC_B_VERTEX_INPUT, OSC_B_FRAGMENT_INPUT, OSC_B_POSITION_IN, OSC_B_FRONT_FACING, OSC_B_POINT_COORD,
   OSC_B_RENDER_TARGET_IN, OSC_B_VERTEX_ID, OSC_B_INSTANCE_ID, OSC_B_COMPUTE_BUILTIN, OSC_B_OUT_POSITION,
   OSC_B_OUT_POINT_SIZE, OSC_B_OUT_VARYING, OSC_B_OUT_RENDER_TARGET, OSC_B_OUT_DEPTH, OSC_B_IMAGEBLOCK,
   OSC_B_THREADGROUP,
};

enum osc_binding_flags {
   OSC_BF_UNUSED = 1,         /* air.arg_unused */
   OSC_BF_OUTPUT = 2,         /* an entry of the return value, argno = output index */
   OSC_BF_PREDICATED_OFF = 4, /* output whose function-constant predicate folded to false */
   OSC_BF_READ_WRITE = 8,
};

struct osc_binding {
   uint8_t kind;            /* enum osc_binding_kind */
   uint8_t flags;           /* enum osc_binding_flags */
   uint16_t argno;          /* argument number, or output index */
   int16_t index;           /* Metal [[buffer/texture/sampler/attribute/color(n)]] index, -1 none */
   uint8_t varying_slot;    /* VARn of this function (n; 0xff none); link by `varying` name */
   uint8_t interp;          /* 0 perspective, 1 no_perspective, 2 flat */
   uint8_t sampling;        /* 0 center, 1 centroid, 2 sample */
   uint8_t raster_order_group; /* 0xff none */
   uint8_t pad[2];
   uint32_t name, type, varying; /* strings: argument name, MSL type, generated(...) / user(...) name */
   uint32_t size;           /* buffers: air.buffer_size or arg_type_size in bytes, 0 unknown */
   uint32_t reserved;
};

struct osc_ubo_push {
   uint16_t buffer;         /* Metal buffer index (= ir3 UBO block) */
   uint16_t pad;
   uint32_t start, end;     /* byte range of the buffer */
   uint32_t const_offset;   /* destination in the const file, bytes */
};

/* ir3_const_alloc_type (ir3_shader.h) */
enum osc_const_alloc_type {
   OSC_CALLOC_PUSH_CONSTS = 0, OSC_CALLOC_DYN_DESCRIPTOR_OFFSET = 1, OSC_CALLOC_INLINE_UNIFORM_ADDRS = 2,
   OSC_CALLOC_DRIVER_PARAMS = 3, OSC_CALLOC_UBO_RANGES = 4, OSC_CALLOC_PREAMBLE = 5, OSC_CALLOC_GLOBAL = 6,
   OSC_CALLOC_UBO_PTRS = 7, OSC_CALLOC_TFBO = 8, OSC_CALLOC_PRIMITIVE_PARAM = 9, OSC_CALLOC_PRIMITIVE_MAP = 10,
};

struct osc_const_alloc {
   uint8_t type, pad;
   uint16_t offset_vec4, size_vec4, pad2;
};

/* constexpr sampler (docs/metal-constexpr-samplers.md): the AIR word and its
 * fields in Metal API numbering, decoded by mkcache.py */
enum osc_const_sampler_flags {
   OSC_CS_DECODED = 1,      /* every bit of packed_state is understood; the fields are valid */
};
#define OSC_CS_NO_COMPARE 0xff /* compare_func::none */

struct osc_const_sampler {
   uint16_t hw_index;       /* s#: the lowest slot (< 16) no [[sampler(n)]] argument uses */
   uint8_t flags;           /* enum osc_const_sampler_flags */
   uint8_t pad;
   uint32_t pad2;
   uint64_t packed_state;   /* the AIR i64 (__air_sampler_state initializer) */
   uint8_t s, t, r;         /* MTLSamplerAddressMode (AIR clamp_to_border/zero -> 5 ClampToBorderColor) */
   uint8_t min_filter, mag_filter; /* MTLSamplerMinMagFilter; 2 = AIR bicubic (no Metal API value) */
   uint8_t mip_filter;      /* MTLSamplerMipFilter */
   uint8_t compare;         /* MTLCompareFunction, OSC_CS_NO_COMPARE */
   uint8_t max_anisotropy;  /* 1..16 */
   uint8_t border_color;    /* MTLSamplerBorderColor: 0 transparent black, 1 opaque black, 2 opaque white */
   uint8_t normalized;      /* 1 coord::normalized, 0 coord::pixel */
   uint8_t reduction;       /* AIR reduction: 0 weighted_average, 1 minimum, 2 maximum */
   uint8_t pad3;
   float lod_min, lod_max;  /* lod_clamp */
   uint32_t reserved;
};

_Static_assert(sizeof(struct osc_header) == 96, "osc_header");
_Static_assert(sizeof(struct osc_library) == 32, "osc_library");
_Static_assert(sizeof(struct osc_alias) == 16, "osc_alias");
_Static_assert(sizeof(struct osc_entry) == 192, "osc_entry");
_Static_assert(sizeof(struct osc_fc) == 8, "osc_fc");
_Static_assert(sizeof(struct osc_hw_input) == 8, "osc_hw_input");
_Static_assert(sizeof(struct osc_hw_output) == 4, "osc_hw_output");
_Static_assert(sizeof(struct osc_binding) == 32, "osc_binding");
_Static_assert(sizeof(struct osc_ubo_push) == 16, "osc_ubo_push");
_Static_assert(sizeof(struct osc_const_alloc) == 8, "osc_const_alloc");
_Static_assert(sizeof(struct osc_const_sampler) == 40, "osc_const_sampler");

struct osc_file {
   const uint8_t *base;
   size_t size;
   const struct osc_header *h;
   const struct osc_entry *entries;
   const struct osc_library *libs;
   const struct osc_alias *aliases;
   const char *strings;
   const uint8_t *data;
};

static inline int
osc__in(size_t off, size_t len, size_t limit)
{
   return off <= limit && len <= limit - off;
}

/* 0 on success, -1 malformed / wrong version */
static inline int
osc_open(struct osc_file *f, const void *buf, size_t size)
{
   const struct osc_header *h = (const struct osc_header *)buf;
   memset(f, 0, sizeof(*f));
   if (size < sizeof(*h) || ((uintptr_t)buf & 7) || h->magic != OSC_MAGIC || h->version != OSC_VERSION ||
       h->header_size != sizeof(*h) || h->file_size != size || h->entry_size != sizeof(struct osc_entry) ||
       h->lib_size != sizeof(struct osc_library) || h->alias_size != sizeof(struct osc_alias))
      return -1;
   if (!osc__in(h->entries_off, (size_t)h->entry_count * h->entry_size, size) ||
       !osc__in(h->libs_off, (size_t)h->lib_count * h->lib_size, size) ||
       !osc__in(h->aliases_off, (size_t)h->alias_count * h->alias_size, size) ||
       !osc__in(h->strings_off, h->strings_size, size) || !osc__in(h->data_off, h->data_size, size) ||
       (h->entries_off & 7) || (h->libs_off & 3) || (h->aliases_off & 3) || (h->data_off & 63) ||
       !h->strings_size || ((const char *)buf)[h->strings_off + h->strings_size - 1] != 0)
      return -1;
   f->base = (const uint8_t *)buf;
   f->size = size;
   f->h = h;
   f->entries = (const struct osc_entry *)(f->base + h->entries_off);
   f->libs = (const struct osc_library *)(f->base + h->libs_off);
   f->aliases = (const struct osc_alias *)(f->base + h->aliases_off);
   f->strings = (const char *)(f->base + h->strings_off);
   f->data = f->base + h->data_off;
   for (uint32_t i = 0; i < h->entry_count; i++) {
      const struct osc_entry *e = &f->entries[i];
      if (!osc__in(e->code_off, (size_t)e->code_dwords * 4, h->data_size) || (e->code_off & 63) ||
          e->code_dwords < (uint32_t)e->instrlen * 32 || e->name >= h->strings_size ||
          !osc__in(e->imm_off, (size_t)e->imm_count * 4, h->data_size))
         return -1;
      for (unsigned a = 0; a < OSC_A_COUNT; a++)
         if (e->arr[a].count && (!osc__in(e->arr[a].off, (size_t)e->arr[a].count * e->arr[a].size, h->data_size) ||
                                 (e->arr[a].off & 7)))
            return -1;
      if (e->arr[OSC_A_CSAMP].count && e->arr[OSC_A_CSAMP].size != sizeof(struct osc_const_sampler))
         return -1;
   }
   return 0;
}

static inline const char *
osc_str(const struct osc_file *f, uint32_t off)
{
   return off < f->h->strings_size ? f->strings + off : "";
}

/* FNV-1a 64 over (u16 id, u16 0, u32 value) records sorted by id, 0 for none
 * (a non-empty set never hashes to 0: 0 is mapped to 1). */
static inline uint64_t
osc_fc_digest(const struct osc_fc *fcs, unsigned n)
{
   if (!n)
      return 0;
   uint64_t h = 0xcbf29ce484222325ull;
   int last = -1;
   for (unsigned k = 0; k < n; k++) {
      /* selection of the next id in ascending order (n is small) */
      int best = -1;
      for (unsigned i = 0; i < n; i++)
         if ((int)fcs[i].id > last && (best < 0 || fcs[i].id < fcs[best].id))
            best = (int)i;
      if (best < 0)
         break;
      last = fcs[best].id;
      uint8_t rec[8] = {(uint8_t)fcs[best].id, (uint8_t)(fcs[best].id >> 8), 0, 0,
                        (uint8_t)fcs[best].value, (uint8_t)(fcs[best].value >> 8),
                        (uint8_t)(fcs[best].value >> 16), (uint8_t)(fcs[best].value >> 24)};
      for (unsigned i = 0; i < 8; i++) {
         h ^= rec[i];
         h *= 0x100000001b3ull;
      }
   }
   return h ? h : 1;
}

static inline int
osc__cmp(const struct osc_entry *e, const uint8_t hash[32], uint64_t dig)
{
   int c = memcmp(e->func_hash, hash, 32);
   if (c)
      return c;
   return e->fc_digest < dig ? -1 : e->fc_digest > dig;
}

/* binary search by (metallib HASH tag, fc digest) */
static inline const struct osc_entry *
osc_find(const struct osc_file *f, const uint8_t hash[32], uint64_t fc_digest)
{
   uint32_t lo = 0, hi = f->h->entry_count;
   while (lo < hi) {
      uint32_t mid = lo + (hi - lo) / 2;
      int c = osc__cmp(&f->entries[mid], hash, fc_digest);
      if (!c)
         return &f->entries[mid];
      if (c < 0)
         lo = mid + 1;
      else
         hi = mid;
   }
   return NULL;
}

/* by library name and function name (first variant with that fc digest) */
static inline const struct osc_entry *
osc_find_by_name(const struct osc_file *f, const char *lib, const char *fn, uint64_t fc_digest)
{
   for (uint32_t i = 0; i < f->h->alias_count; i++) {
      const struct osc_alias *a = &f->aliases[i];
      if (a->library >= f->h->lib_count || a->entry >= f->h->entry_count)
         continue;
      const struct osc_entry *e = &f->entries[a->entry];
      if (e->fc_digest == fc_digest && !strcmp(osc_str(f, f->libs[a->library].name), lib) &&
          !strcmp(osc_str(f, e->name), fn))
         return e;
   }
   return NULL;
}

static inline const uint32_t *
osc_code(const struct osc_file *f, const struct osc_entry *e)
{
   return (const uint32_t *)(f->data + e->code_off);
}

static inline const uint32_t *
osc_immediates(const struct osc_file *f, const struct osc_entry *e)
{
   return (const uint32_t *)(f->data + e->imm_off);
}

static inline const void *
osc_array(const struct osc_file *f, const struct osc_entry *e, enum osc_array a, unsigned *count)
{
   *count = e->arr[a].count;
   return f->data + e->arr[a].off;
}

#define OSC_ARRAY_ACCESSOR(fn, type, idx)                                                                   \
   static inline const struct type *fn(const struct osc_file *f, const struct osc_entry *e, unsigned *n)    \
   {                                                                                                        \
      return (const struct type *)osc_array(f, e, idx, n);                                                  \
   }
OSC_ARRAY_ACCESSOR(osc_fcs, osc_fc, OSC_A_FC)
OSC_ARRAY_ACCESSOR(osc_hw_inputs, osc_hw_input, OSC_A_HWIN)
OSC_ARRAY_ACCESSOR(osc_hw_outputs, osc_hw_output, OSC_A_HWOUT)
OSC_ARRAY_ACCESSOR(osc_bindings, osc_binding, OSC_A_BIND)
OSC_ARRAY_ACCESSOR(osc_ubo_pushes, osc_ubo_push, OSC_A_UBO)
OSC_ARRAY_ACCESSOR(osc_const_allocs, osc_const_alloc, OSC_A_CALLOC)
OSC_ARRAY_ACCESSOR(osc_const_samplers, osc_const_sampler, OSC_A_CSAMP)
#undef OSC_ARRAY_ACCESSOR

#endif /* OCEAN_SHADER_CACHE_H */
