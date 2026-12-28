# The AOT shader cache and the A5xx state emitter (M8 groundwork)

Status 2026-12-27: built and checked offline on the PC. **Nothing has run on the phone.**
The cache holds code compiled from Apple's shaders, so it stays in `build/` and is never committed.
This document, the tools and the C headers are ours (MIT). The emitter is a port of Mesa's freedreno
a5xx driver (MIT).

Related: `docs/metal-shader-path.md` (air2ir3), `docs/metal-m7-validation.md` (M7 streams),
`docs/metal-driver-plan.md`.

## 1. What is where

| file | what |
|---|---|
| `tools/metalsh/mkcache.py` | compiles every vertex/fragment/kernel function of the given metallibs with `air2ir3` and writes the cache |
| `tools/metalsh/ocean_shader_cache.h` | C view of the format: structs, `osc_open()` (bounds checks), `osc_find()`, `osc_find_by_name()`, `osc_fc_digest()`, array accessors. Header only |
| `tools/metalsh/ocean_a5xx_emit.[ch]` | state emitter: cache entries + Metal pipeline/draw state → A5xx PM4 stream with a relocation list |
| `tools/metalsh/gen-a5xx-regs.py` → `ocean_a5xx_regs.h` | register/field/enum definitions generated from Mesa's `a5xx.xml`, `adreno_common.xml` and `adreno_pm4.xml`, limited to the names the emitter uses |
| `tools/metalsh/emit-test.c`, `check-emit.py` | host-side checks (§5) |
| `tools/metalsh/air2ir3.cpp` | now also writes a `"hw"` object, interpolation, buffer sizes, half flags and const allocations into the `-r` JSON. It also has `-tile-fallback` (§6) |
| `build/metalsh/ocean-shaders.cache` (+ `.txt` report) | the cache. Not committed |

Build and check:

```
tools/metalsh/build.sh                               # air2ir3
python3 -I tools/metalsh/mkcache.py                  # -> build/metalsh/ocean-shaders.cache (+ .txt)
python3 -I tools/metalsh/check-emit.py               # regenerates ocean_a5xx_regs.h, builds emit-test, runs §5
build/metalsh/emit-test build/metalsh/ocean-shaders.cache info
```

`mkcache.py [-o OUT] [-j N] [--variants FILE]... [--tile-fallback]
[--ca-set all|recorded|predicted|adreno|pipelinelib|none]
[--desc PIPELINES.DESC] [--ubo-speculate all|used|none] [--air2ir3-flag FLAG]... [--air2ir3 PATH] [--work DIR]
[LIB.metallib | DIR]...`.
- Every function is compiled with `air2ir3 -ubo-speculate-all` unless `--ubo-speculate` says otherwise
  (docs/metal-shader-perf.md §3.1, §7); the flags go into the header's tool id.
- By default it reads `build/metalre-sh/QuartzCore-default.metallib` and
  `build/metalre-sh/pl/libs/*.metallib` (the 451 pipelinelib functions).
- It adds CoreAnimation's function-constant sets, decoded from `default.pipelinelib/pipelines.desc` by
  `cavariants.py` (`docs/metal-ca-variants.md`). The default is `--ca-set all`: the recorded sets plus the
  predicted ones (`docs/metal-ca-variants.md` §9). `--ca-set recorded` is the old default.
- A variants file adds more specialisations, one per line: `<function name> KEY=VALUE ...`. KEY is an
  index or a CNST name, optionally `name:type`. VALUE is the bit pattern.
- `<cache>.ca-variants` lists the CA sets that made it into the cache, and the variants-file sets of the
  uber shaders, for `tools/oceanmetal/fc-host.c`.
- `tools/ocean-variants-update.py` accumulates the boots' cache misses and rebuilds the cache with them
  (`docs/metal-ca-variants.md` §9.4).

## 2. Cache contents (current build)

- With the CA sets (default, recorded + predicted): **2634 entries**, 100 vertex, 2531 fragment, 3 kernel,
  of which 2120 are specialised. **6,771,712 bytes**, of which 1,789,520 bytes are code. All 2120 CA sets
  compile (`docs/metal-ca-variants.md` §9.3).
- With `--ca-set recorded` (the previous default): 1335 entries, 821 specialised, 3,232,384 bytes, of which
  1,184,840 bytes are code (`docs/metal-ca-variants.md` §5).
- With `--ca-set none` (the counts below): **514 entries**: 46 vertex, 465 fragment, 3 kernel.
  **848,896 bytes**, of which 490,928 bytes are code.
  - 588 (library, function) aliases: 137 QuartzCore + 451 pipelinelib functions.
  - 74 pipelinelib functions have the same bitcode (same HASH) as another one and share its entry.
- 4 failures: `tile_downsample_{1,2,4,8}` (imageblock). With `--tile-fallback` the cache has 518 entries and no failures (§6).
- Each HASH tag is checked during the build: it must equal the SHA-256 of the function's wrapped bitcode.
- The pipelinelib functions are already specialised and get no variants. QuartzCore's four lph uber
  shaders get CA's sets: `fixed_vert_lph_{gen,spc}` and `fixed_frag_lph_{cph,cpf}`.

Feature counts over the entries, from the flags (§3.5):

| | VS | FS | CS |
|---|---|---|---|
| double thread size (FOUR_QUADS, the A506 policy of `docs/metal-shader-perf.md` §4; ir3 alone chose 450) | | 400 | 1 |
| framebuffer fetch (RT as texture 30) | | 169 | |
| indirect texture access (`sam*.s2en`: fb fetch; constexpr samplers before 2026-12-28, see below) | | 221 | 1 |
| flow control | 5 | 18 | 3 |
| `ldc` UBO reads (before `docs/metal-shader-perf.md` §3.1: 3, 27, 2) | 3 | 4 | 1 |
| SSBO (device buffers) | 23 | 18 | 3 |
| writable textures (images) | | 2 (`inplace_copy_*`) | |
| instrlen > 64 units (runs from memory) | | 2 (generic uber shader) | |
| driver params, shared memory | | | 3 |

## 3. File format, version 2

Version 2 (from version 1) widens the CSAMP record to 40 bytes with the decoded constexpr sampler
fields (docs/metal-constexpr-samplers.md). Readers accept version 2 only.

Everything is little endian. Offsets are byte offsets. Every structure is naturally aligned in the
file, so the file can be used in place from an 8-byte-aligned buffer. Struct definitions with
`_Static_assert`ed sizes are in `ocean_shader_cache.h`. The layout:

```
0x00   header (96 bytes)
       libraries[lib_count]       (32 bytes each)
       aliases[alias_count]       (16 bytes each)
       (pad to 8)
       entries[entry_count]       (192 bytes each, sorted by func_hash, then fc_digest)
       strings                    (strings_size bytes, NUL-terminated, offset 0 = "", padded to 8)
       (pad to 64)
data:  per-entry arrays, immediates and code    (data_size bytes)
```

### 3.1 Header (`struct osc_header`, 96 bytes)

| off | type | field | value / meaning |
|---|---|---|---|
| 0 | u32 | magic | `0x4348534f` ("OSHC") |
| 4 | u16 | version | 2 |
| 6 | u16 | header_size | 96 |
| 8 | u32 | gpu_id | 506 |
| 12 | u32 | chip_id | 0x05000600 |
| 16 | u32 ×3 | entry_count, entry_size (192), entries_off | |
| 28 | u32 ×3 | lib_count, lib_size (32), libs_off | |
| 40 | u32 ×3 | alias_count, alias_size (16), aliases_off | |
| 52 | u32 ×2 | strings_off, strings_size | the last byte is NUL |
| 60 | u32 ×2 | data_off (64-aligned), data_size | |
| 68 | u32 | file_size | must equal the file length |
| 72 | u32 | flags | 0 |
| 76 | u8[16] | tool_id | first 16 bytes of the SHA-256 of the `air2ir3` binary that compiled the cache |
| 92 | u32 | pad | 0 |

A reader rejects the file if magic, version, any size field, or `file_size` differs, or if any
offset or array lies outside the file. `osc_open()` does all of this.

### 3.2 Library (`struct osc_library`, 32 bytes)

`u32 name` (string, e.g. `QuartzCore-default` or `pipelinelib/070`), `u32 path` (string, the source
path relative to the repository), `u32 function_count` (all functions in the metallib),
`u8 uuid[16]` (the metallib `UUID` header tag, or zeros), `u32 flags` (0).

### 3.3 Alias (`struct osc_alias`, 16 bytes)

`u32 library, u32 function` (index in that metallib's function list), `u32 fc_digest_lo`,
`u32 entry` (index into entries). There is one alias per compiled (library, function, variant).
Aliases are sorted by (library, function). They give name-based lookup without a HASH
(`osc_find_by_name(f, "pipelinelib/070", "fixed_frag_lph_cph", 0)`).

### 3.4 Lookup key

- **func_hash**: the function's metallib `HASH` tag, 32 bytes. It is the SHA-256 of the wrapped
  bitcode (`0x0B17C0DE` wrapper included), as stored in the MTLB function list. The driver gets it by
  parsing the function list of the metallib it is asked to load (`docs/metal-shader-path.md` §2).
- **fc_digest**: a u64.
  - 0 means the function was compiled with no function-constant values
    (`newFunctionWithName:` without `constantValues:`).
  - Otherwise it is FNV-1a 64 over the function-constant records sorted by ascending id. Each
    record is 8 bytes: `u16 id, u16 0, u32 value`. The value is the bit pattern: bool 0/1, an integer
    zero-extended to 32 bits, or the float bits. The hash starts at offset basis
    `0xcbf29ce484222325`, and each byte does `h ^= byte; h *= 0x100000001b3`. A result of 0 is
    replaced by 1.
  - `osc_fc_digest()` implements it. Only ids with a value count. The driver resolves names to ids
    with the metallib's function-constant table (or the AIR `!air.function_constants`).
- Entries are sorted by (func_hash bytes, memcmp order, then fc_digest), so the lookup is a binary
  search (`osc_find()`).

### 3.5 Entry (`struct osc_entry`, 192 bytes)

| off | type | field | meaning |
|---|---|---|---|
| 0 | u8[32] | func_hash | key part 1 |
| 32 | u64 | fc_digest | key part 2 |
| 40 | u32 | name | string: Metal function name |
| 44 | u32 | library | first library this bitcode was found in |
| 48 | u32 | function | its index in that library |
| 52 | u32 | flags | `OSC_F_*` (below) |
| 56 | u8 | stage | 0 vertex, 1 fragment, 2 compute |
| 57 | u8 | metal_type | metallib TYPE: 0 vertex, 1 fragment, 2 kernel |
| 58 | u8 | fb_fetch_tex | hardware texture slot that `[[color(rt)]]` reads (30 − rt); with several render-target inputs the highest slot (lowest rt; before 2026-12-27: the last argument's). 0xff if none |
| 59 | u8 | branchstack_hw | `SP_xS_CTRL_REG0.BRANCHSTACK` = align(min(branchstack, 64), 2) |
| 60 | i8 | max_reg | `FULLREGFOOTPRINT` = max_reg + 1 |
| 61 | i8 | max_half_reg | `HALFREGFOOTPRINT` = max_half_reg + 1 |
| 62 | u16 | constlen | const file size in vec4 (a multiple of 4). The constlen register fields take constlen / 4 |
| 64 | u16 | instrlen | units of 16 instructions (`HLSQ_xS_CNTL.INSTRLEN`, `CP_LOAD_STATE4` NUM_UNIT) |
| 66 | u16 | total_in | FS: scalar varying components (`VPC_CNTL_0.VARYING`, linkage cut-off) |
| 68 | u32 | code_off | relative to data_off, 64-byte aligned |
| 72 | u32 | code_dwords | ≥ instrlen × 32. ir3 pads with at least 4 nops, so upload all of it |
| 76 | u32 | instrs_count | |
| 80 | u32 | constant_data_size | NIR constant data. 0 in all entries (unsupported if not 0) |
| 84 | u32 | pvtmem_size | bytes per fiber. 0 in all entries |
| 88 | u32 | shared_size | threadgroup memory in bytes |
| 92 | u8 | num_samp | ir3 `num_samp` |
| 93 | u8 | fragcoord_compmask | |
| 94 | u8 | num_ubos | ir3 `const_state->num_ubos` |
| 95 | u8 | num_driver_params | scalar |
| 96 | u32 | tex_mask | `t#N` used directly in the code (from the disassembly) |
| 100 | u32 | samp_mask | `s#N` used directly |
| 104 | u32 | image_mask | Metal indices of writable textures |
| 108 | u32 | ssbo_mask | Metal indices of used device-address-space buffers |
| 112 | u32 | ldc_ubo_mask | UBO (= Metal constant buffer) indices that `ldc` reads, from the disassembly |
| 116 | u32 | reserved | 0 |
| 120 | u16 | imm_base_vec4 | immediates go to the const file starting at this vec4 |
| 122 | u16 | imm_count | number of u32 immediates |
| 124 | u32 | imm_off | relative to data_off |
| 128 | 8 × {u32 off, u16 count, u16 size} | arr[8] | per-entry arrays. off is relative to data_off and 8-aligned. size is the record size |

Flags: `DOUBLE_THREADSIZE` 1<<0 (run the FS at FOUR_QUADS; mkcache's A506 occupancy policy on top of ir3's
choice, `docs/metal-shader-perf.md` §4; the code is the same either way and is always correct at TWO_QUADS), `NEED_PIXLOD` 1<<1, `NEED_FULL_QUAD` 1<<2, `HAS_KILL` 1<<3,
`NO_EARLYZ` 1<<4, `HAS_SSBO` 1<<5, `FRAG_FACE` 1<<6, `MERGEDREGS` 1<<7, `NEED_DRIVER_PARAMS` 1<<8,
`HAS_BRANCH` 1<<9, `USES_LDC` 1<<10, `USES_GLOBAL_MEM` 1<<11 (ldg/stg), `USES_PRIVATE_MEM` 1<<12,
`USES_INDIRECT_TEX` 1<<13 (`.s2en`), `WRITES_PSIZE` 1<<14, `WRITES_DEPTH` 1<<15, `USES_IMAGE` 1<<16,
`USES_SHARED` 1<<17, `FB_FETCH` 1<<18, `USES_RASTER_ORDER` 1<<19, `TILE_FALLBACK` 1<<20.

Arrays (`enum osc_array`):

| # | record | size | fields |
|---|---|---|---|
| 0 FC | `osc_fc` | 8 | u16 id, u8 type (MTLDataType: 53 bool, 29 int, 33 uint, 3 float, 16 half, …), u8 flags (1 = defined), u32 value |
| 1 HWIN | `osc_hw_input` | 8 | u8 slot, regid, compmask, inloc, flags (1 sysval, 2 bary, 4 flat, 8 rasterflat, 16 half), pad[3]. This is ir3's `inputs[]` in order |
| 2 HWOUT | `osc_hw_output` | 4 | u8 slot, regid, half, pad. This is ir3's `outputs[]` |
| 3 BIND | `osc_binding` | 32 | see below |
| 4 UBO | `osc_ubo_push` | 16 | u16 buffer (Metal index), pad, u32 start, end (bytes of the buffer), u32 const_offset (bytes in the const file) |
| 5 CALLOC | `osc_const_alloc` | 8 | u8 type (`ir3_const_alloc_type`: 3 driver params, 4 UBO ranges, 7 UBO ptrs, 9 primitive param, …), pad, u16 offset_vec4, u16 size_vec4, pad |
| 6 CSAMP | `osc_const_sampler` | 40 | u16 hw_index (the lowest sampler slot < 16 no `[[sampler(n)]]` argument uses; s#16+k in caches before 2026-12-28, which the emitter refuses), u8 flags (1 decoded), pad, u64 the AIR word, then the decoded fields in Metal numbering: address s/t/r, min/mag/mip filter, compare (0xff none), max anisotropy, border colour, normalized, reduction, f32 lod_min/lod_max (docs/metal-constexpr-samplers.md §4) |
| 7 | (reserved) | | |

Slot numbers use Mesa's `shader_enums.h` numbering.
- VS inputs: `VERT_ATTRIB_GENERIC0` (15) + Metal attribute, or a system value when the sysval flag is set.
  - 12 `VERTEX_ID_ZERO_BASE`. `[[vertex_id]]` is compiled as this plus the `vtxid_base` driver
    param (`nir_load_first_vertex`), as Mesa lowers gl_VertexID on a3xx–a5xx: the A5xx register is
    zero-based. `oa5_emit_draw` loads `struct ir3_driver_params_vs` (vtxid_base = vertexStart, or
    baseVertex for indexed draws) into the VS constants before each draw. The emitter also accepts a
    raw 9 `VERTEX_ID` input (older air2ir3) as the same register, and refuses a non-zero base for it.
  - 10 `INSTANCE_ID`
- FS inputs: `VARYING_SLOT_VAR0` (32) + n, or system values:
  - 19 `FRAG_COORD`
  - 27 `FRONT_FACE`
  - 59–65 `BARYCENTRIC_*` in ir3 IJ order
- VS outputs: 0 POS, 12 PSIZ, 32 + n VARn.
- FS outputs: 0 DEPTH, 4 + n DATAn.

Bindings (`osc_binding`) list the function's Metal arguments and return-value members:

| off | field | meaning |
|---|---|---|
| 0 | u8 kind | 1 constant buffer (UBO), 2 device buffer (SSBO), 3 texture, 4 writable texture (image), 5 sampler, 6 vertex input, 7 fragment input, 8 `[[position]]` in, 9 front_facing, 10 point_coord, 11 `[[color(n)]]` input, 12 vertex_id, 13 instance_id, 14 compute builtin, 15 out position, 16 out point size, 17 out varying, 18 out render target, 19 out depth, 20 imageblock, 21 threadgroup buffer, 0 other |
| 1 | u8 flags | 1 unused (`air.arg_unused`), 2 output (argno = return-member index), 4 output whose FC predicate folded to false, 8 read_write |
| 2 | u16 argno | |
| 4 | i16 index | Metal `[[buffer/texture/sampler(n)]]`, `[[attribute(n)]]`, `[[color(n)]]`. −1 if none |
| 6 | u8 varying_slot | n of this function's VARn. **Per function**: link by `varying` name |
| 7 | u8 interp | 0 perspective, 1 no_perspective, 2 flat |
| 8 | u8 sampling | 0 center, 1 centroid, 2 sample |
| 9 | u8 raster_order_group | 0xff if none |
| 12 | u32 name, type, varying | strings: argument name, MSL type, `generated(...)`/`user(...)` name |
| 24 | u32 size | buffers: `air.buffer_size` or `arg_type_size` in bytes. 0 if unknown |
| 28 | u32 reserved | |

### 3.6 What the driver does with an entry

1. Copy `code_dwords` dwords from `osc_code()` to GPU memory, 64-byte aligned.
2. Pipeline creation:
   - look up both functions;
   - link the FS inputs to VS outputs by varying name (`oa5_check_pipeline()`);
   - check the vertex descriptor against the VS's `HWIN` attributes;
   - reject what the flags say the back end cannot do.
3. Each draw: `oa5_emit_draw_state()` with the bound buffers, textures and samplers. It uploads the
   `UBO` push ranges (truncated to constlen) and the immediates, and it emits the `ldc` UBO, SSBO,
   texture and vertex-fetch state.

## 4. The state emitter (`ocean_a5xx_emit.[ch]`)

C99, no allocation, and no dependency besides `ocean_shader_cache.h` and the generated
`ocean_a5xx_regs.h`. The caller owns the dword buffer and the relocation array. Every address is
given as `{bo, offset}`. The emitter writes `iova(bo) + offset`, using the callback, or `0 + offset`
when there is none, and records `(dword index, bo, hi, offset, orv)`, so the stream can be patched
later. Metal enum numbering is used throughout: `MTLPixelFormat`, `MTLVertexFormat`, `MTLBlendFactor`,
`MTLBlendOperation`, `MTLColorWriteMask`, `MTLSamplerMinMagFilter`/`MipFilter`/`AddressMode`,
`MTLCompareFunction`, `MTLPrimitiveType`, `MTLCullMode`.

| call | Mesa source (MIT) | what |
|---|---|---|
| `oa5_emit_restore` | `fd5_emit_restore` | bypass render mode, cache invalidate, the fixed restore registers |
| `oa5_emit_sysmem_prep(fb)` | `fd5_gmem.c` sysmem prep | LRZ flush, CCU, window scissor, MRT 0–7 `BUF_INFO`/pitch/base/`SP_FS_MRT`, MSAA off |
| `oa5_emit_draw_state(fb, pipe, ds)` | `fd5_emit_state`, `fd5_program_emit`, `link_vs` + `ir3_link_shaders`, `ir3_emit_user_consts`, `emit_textures[_indirect]`, `emit_ubos`, `emit_ssbos`, `fd5_emit_vertex_bufs`, `fd5_blend.c`, `fd5_texture.c` | Z mode, scissor, viewport + viewport scissor, the program, rasterizer, MRT outputs, blend (+ blend colour), consts, textures/samplers, border colour base, ldc UBOs, SSBOs, vertex fetch |
| `oa5_emit_draw(pipe, draw)` | `fd5_draw.c`, `fd5_draw_emit`, `ir3_emit_driver_params` | VS driver params (vtxid_base, instid_base, is_indexed_draw) when the VS needs them, `VFD_INDEX_OFFSET`, `CP_DRAW_INDX_OFFSET` (auto-index or 16/32-bit index buffer) |
| `oa5_emit_fb_read_barrier` | `fd5_draw.c` sysmem fb-read path | `PC_CCU_FLUSH_COLOR_TS` + WFI before a draw that reads its own render target |
| `oa5_emit_sysmem_fini(scratch)` | `fd5_emit_sysmem_fini` | LRZ flush, CCU colour/depth flush timestamps, WFI |

Covered:
- Colour formats (RB, texture, swap, swizzle as in `fd5_format.c`):
  - BGRA8Unorm (80) and its sRGB form (81);
  - RGBA8Unorm (70) and its sRGB form (71);
  - RGBA16Float (115), RGBA32Float (125);
  - R8Unorm, A8Unorm, RG8Unorm, R16Float, RG16Float, R32Float.
- Vertex formats: Float–Float4, Half, Half2, Half4, UChar2/4Normalized, UChar4Normalized_BGRA, UChar4,
  (U)Short2Normalized, Int, UInt. Per-instance step functions.
- Fixed-function blend, all MTLBlendFactors and ops, write masks, blend colour.
- Viewport (`oa5_viewport_from_metal`: Metal NDC, z in [0,1]) and scissor.
- Linear 2D and 2D-array textures, MTLTextureSwizzle, and samplers with the Mesa LOD clamp rules.
- Constexpr samplers: decoded from the cache records (`oa5_stage_samplers`). `const_samplers[k]`, when
  set, replaces sampler k.
- Border colours transparent black, opaque black and opaque white (`oa5_border_entry`, fd5
  `setup_border_colors`). `ds->border` holds `oa5_border_size()` bytes.
- VS driver params (`[[vertex_id]]` base).
- Indirect texture tables for `.s2en` shaders, filled into a caller-provided `tex_table`.
- Framebuffer fetch, using colour attachment n as the descriptor at slot 30 − n (`fd5_gmem.c`
  `patch_fb_read`, sysmem branch).
- External instruction memory when VS + FS > 64 units.
- Flat varyings (`VPC_VARYING_INTERP`), no-perspective/centroid/sample IJ registers, fragcoord, face.
- Late Z for kill.

Not covered yet (the call fails with a message, or `oa5_check_pipeline` rejects):
- writable textures (images), private/global/shared memory, FS driver params;
- compute dispatch in general;
- bicubic filtering, min/max reduction, LOD bias (extended AIR sampler format);
- tiled/UBWC textures, mip-level offsets other than fd5's layout, 3D/cube textures;
- depth/stencil, MSAA, GMEM (tiled) rendering;
- point sprites, streamout, clip distances.

### Register validation

`gen-a5xx-regs.py` scans `ocean_a5xx_emit.c` for every `REG5_*`, `F5_*` and `A5E_*` identifier and
resolves each against Mesa's XML:
- the register by name, or `ARRAY_MEMBER(i)` with the array stride;
- the bitfield of that register, or of the dword of a packet/descriptor domain (`CP_LOAD_STATE4`,
  `A5XX_TEX_SAMP`, `A5XX_TEX_CONST`, `A5XX_SSBO_1`, `CP_DRAW_INDX_OFFSET`);
- the enum value, filtered by `variants` to A5XX.

Only the referenced names are written to `ocean_a5xx_regs.h`, 466 definitions. Each one carries the
XML name, bit range, type, radix and `shr` in a comment. An unknown or ambiguous name stops the build.
Fixed-point fields take floats, and `shr` is applied. Of the first draft, one name was wrong
(`LRZ_FLUSH` → `LRZ_FLUSH_INVALIDATE`), and the generator caught it.

## 5. Validation (offline, `check-emit.py`)

1. **M7 reproduced bit for bit.**
   - `gen-pipe.py` is run unchanged into `build/metalsh/emit-check/`.
   - `emit-test m7 grad|tex` builds the same scenes from the cache entries (found by library and name)
     with `OA5_COMPAT_FS_TWO_QUADS | OA5_COMPAT_VARMASK_WITH_POS`.
   - The relocated dwords are checked against the relocation offsets, then normalised to gen-pipe's
     in-band placeholder (orv).
   - Result: **grad 618/618 dwords and 18/18 relocations identical, tex 730/730 and 22/22 identical.**
   - The emitter's streams also pass gen-pipe's decoder (`build/metalsh/emit-check/<pipe>.emitter.dump`).
2. **Mesa-faithful variant (no compat flags) against gen-pipe**: 3 register writes differ in each
   pipe. These are deviations in gen-pipe:
   - `VPC_VAR[0].DISABLE`. Mesa computes the mask from the FS-consumed locations before it appends
     the position (`link_vs` copies `varmask` before `ir3_link_add(POS)`). gen-pipe also enables the
     4 position locations (grad 0xffffff00 → 0xfffffff0, tex 0xfffffc00 → 0xffffffc0).
   - `HLSQ_CONTROL_0_REG.FSTHREADSIZE` and `SP_FS_CTRL_REG0.THREADSIZE`. ir3 compiled 450 of the 465
     FS, including both M7 FS, for double thread size (the cache now flags 400 of them, §2). Mesa then programs FOUR_QUADS. gen-pipe always
     uses TWO_QUADS (0x880 → 0x881, 0x...806 → 0x...80e).
   - Both deviations are probably harmless. Running double-threadsize code at TWO_QUADS only lowers
     occupancy, and gen-pipe's mask only enables more locations. But they are what to flip first if M7
     misbehaves on hardware.
   - gen-pipe also uses `PSIZ_SLOT = 1`. `VARYING_SLOT_PSIZ` is 12, so it would never link a point
     size (M7 has none). The emitter and `mkcache.py` use 12.
3. **Every fragment entry.** `emit-test pairs` pairs each of the 465 FS entries with the first cached
   VS that writes all its varyings (by name). It emits a whole stream:
   - BGRA8 or RGBA16F target, source-over blend;
   - every buffer, texture and sampler slot bound;
   - fb-read barrier where needed.
   Each stream is re-parsed with gen-pipe's XML-checked decoder (pkt4/pkt7 parity, every written
   register named in a5xx.xml). **463 streams pass. 2 are rejected by design** (`inplace_copy_lp{f,h}`:
   writable texture + raster order group). None lacks a vertex function.
4. `emit-test info` checks the C reader against the Python writer:
   - sort order;
   - every entry found again by `osc_find`;
   - every stored fc_digest recomputed by `osc_fc_digest`, on the default cache (821 specialised
     entries).
   Result: 0 errors.
5. `air2ir3`'s machine code is unchanged by the JSON additions. The cache's M7 entries produce the
   streams above, and `cmp` of the `.bin` files is identical.

## 6. Imageblock / tile shaders (`tile_downsample_{1,2,4,8}`)

What they are:
- Kernels dispatched inside a render pass (`dispatchThreadsPerTile`).
- `ushort2 group_pos [[thread_position_in_threadgroup]]` indexes the tile.
- They read `imageblock<ColorData, layout_implicit>`, whose only member is `half4 color
  [[color(0)]]`, at `group_pos * N + {0..N-1}²` with `air.load.implicit_imageblock`.
- They average the N×N texels (`fma` by 1/N²) and `write` the result to `texture2d<half, write>`
  at `*offset_ptr + grid_pos`.
- That is a box-filter downsample of the tile's colour attachment.

Fallback (render target as texture) — **feasible**:
- `air2ir3 -tile-fallback` lowers the implicit imageblock member `[[color(n)]]` to `txf` of texture
  30 − n. This is the framebuffer-fetch path, and Mesa's a5xx driver does the same thing for GL
  framebuffer fetch: in sysmem it flushes the CCU and binds the target through the indirect texture
  table.
- With this flag all 4 compile, e.g. `tile_downsample_8` gives 233 instructions with
  `isam.s2en` from t30 and an image store.
- `mkcache.py --tile-fallback` adds them to the cache with `OSC_F_TILE_FALLBACK` (518 entries).
- The semantics hold when the "tile" is the whole render target: one threadgroup grid over the target,
  so `thread_position_in_threadgroup` equals the position in the grid. Our sysmem rendering has no
  tiles anyway.

Still missing for the fallback to run:
- a compute dispatch path in the emitter (`fd5_compute.c`: CS program, `HLSQ_CS_NDRANGE`,
  `CP_EXEC_CS`);
- image (IBO) state for the store;
- driver params for the grid/group ids;
- a CCU flush between the render pass and the dispatch.

(Update: compute dispatches, images and the CS driver params now exist, docs/metal-m11.md; what is missing is
the tile dispatch inside a render pass, so these entries are still refused there.)

Until then the device should keep reporting no tile-shader support (Apple GPU family < 4, or
`CA_DISABLE_TILE_SHADERS`), so CA takes its non-tile downsample path (`downsample_blur_*`, which is
cached).

## 7. Gaps / open points

- **Nothing has run on the GPU.** The emitter's new state (blend, sRGB/16F targets, ldc UBOs, SSBOs,
  indirect tables, fb fetch, external shaders) is checked only for well-formedness against the XML.
- **ldc vs num_ubos:** `fixed_vert_lph_gen` (pipelinelib 000) reads UBO 3 with `ldc`, but ir3
  reports `num_ubos` 0. Mesa's `emit_ubos` would then load no UBO state, and the `ldc` would read 0.
  The cache records `ldc_ubo_mask` from the disassembly, and the emitter programs
  max(num_ubos, highest ldc index + 1) UBOs. Why ir3's count is lower is not investigated.
- **VS SSBOs** (23 VS, among them the generic vertex-pulling shader): a5xx's `SB4_SSBO` state is
  shared by the graphics stages. Mesa never emits VS SSBOs on a5xx. The emitter merges the VS and FS
  tables and fails on a conflict. This is untested.
- **Function constants:** CA's sets are decoded and cached (`docs/metal-ca-variants.md`). The set
  for our device is a projection of Apple's precompiled list, not a trace, so a spec outside it has no
  entry (§7 there). FC types come from the CNST table, or from `llvm-dis` for a function without one.
- Constexpr samplers are decoded (docs/metal-constexpr-samplers.md). `sample_compare` is not
  compiled by air2ir3, so compare samplers are emitted but unused.
- Provoking vertex (Metal flat shading) and front-face winding with the flipped viewport are options
  (`provoking_first`, `front_cw`), not verified against Metal's rules.
- Texture layout: the emitter assumes fd5's linear layout (pitch alignment = cpp shift + 6). IOSurface
  pitches from CA must satisfy that, or be copied.
