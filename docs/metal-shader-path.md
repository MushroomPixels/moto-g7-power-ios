# Metal shaders on the Adreno 506: from AIR to ir3 machine code

Status 2026-12-27: investigation plus a working offline proof of concept. Everything was done on the PC.
Nothing has run on the phone. No Apple code is copied here. The shader libraries come from
`build/iosroot-phone.img` (iOS 16.7.16 / 20H392); only names, formats and counts from them are recorded.

Short answer: a Metal shader on iOS is target-independent **AIR**, which is LLVM bitcode, inside a
`.metallib` container. Upstream LLVM 23 reads all of it. A direct **AIR → NIR** front end (LLVM C++ API
plus `nir_builder`) feeding Mesa's freedreno **ir3** back end at gpu id 506 compiles **137 of 141
QuartzCore functions** and **all 451 pre-specialized CoreAnimation pipeline functions** to Adreno
machine code. Run on the phone, the generated code is untested.

Related: `docs/metal-ca-usage.md` covers which Metal features CA uses, `default.pipelinelib`, and
MTLCompilerService.

---

## 1. Sample libraries (`build/metalre-sh/`, git-ignored)

`7z l build/iosroot-phone.img` lists **143 `.metallib` files**. All were extracted to
`build/metalre-sh/all/` (189 MB). Copies used for the work:

| file | size | content |
|---|---|---|
| `QuartzCore-default.metallib` | 1,014,944 | 141 functions: 39 vertex, 95 fragment, 7 kernel |
| `NeutrinoCore-default.metallib` | 4,228 | 1 kernel (`nu::fill`), the smallest real library |
| `Metal-MTLECBE.metallib` | 7,052 | `progressTrackKernel`, `progressTrackVertex` |
| `CoreUI-default.metallib` | 25,394 | 17 Core Image kernels (library type `coreimage`) |
| `Vision-ImageFilters.metallib` | 4,377 | 3 Core Image kernels |
| `Metal-default.metallib` | 118 | empty library: header, UUID, no functions |
| `pl/libs/NNN.metallib` | | the 451 AIR metallibs cut out of `QuartzCore.framework/default.pipelinelib/functions` (`LPPM` container) |

Extracted per-function bitcode: `build/metalre-sh/bc/<lib>/<fn>.bc` + `.ll`, `build/metalre-sh/pl/flat/*.bc`.

Totals over all 143 files: **16,903 functions**. By TYPE: 7,621 kernel, 5,283 visible, 1,769 fragment,
1,080 vertex, 1,064 extern, 83 unqualified, 3 intersection. Every function body is wrapped AIR
bitcode. **No library contains a GPU-specific binary slice.** (GPU binaries exist only in the separate
`*.pipelinelib/pipelines.gNN` files, which are AGX Mach-O.) The five `AGXMetalA11.bundle/*_rt.metallib`
files are not MTLB containers. They are name-indexed tables of AIR bitcode modules: AGX's own runtime
implementations of `air.*` functions, for example `air.sin.f16` in `metal_rt_precise`.

## 2. The metallib container (MTLB, file version 2.7)

Parser: `tools/metalsh/metallib.py` (`info`, `json`, `extract`). Field meanings agree with YuAo's
reverse-engineered MetalLibraryArchive documentation (MIT). RFLT/RLST/AIRR, which that documentation
does not cover, were observed here. All values are little endian.

**Header (0x58 bytes)**

| off | size | field | observed |
|---|---|---|---|
| 0x00 | 4 | magic `MTLB` | |
| 0x04 | 2 | target platform | 1 |
| 0x06 | 2+2 | file version major.minor | 2.7 (one 2.6 file, one 2.5 file) |
| 0x0a | 1 | library type | 0 executable, 1 coreimage, 2 dynamic (3 symbol companion) |
| 0x0b | 1 | target OS | 0x82 = iOS |
| 0x0c | 2+2 | OS version | 16.7 |
| 0x10 | 8 | file size | |
| 0x18 | 8+8 | function list offset, size | |
| 0x28 | 8+8 | public metadata offset, size | |
| 0x38 | 8+8 | private metadata offset, size | |
| 0x48 | 8+8 | bitcode section offset, size | |

**Function list.** It starts with a u32 count. Each function is a group made of a u32 group size
(which includes itself) followed by tags. A tag is a 4-character name, a u16 length and the payload.
The list ends with `ENDT`.

| tag | payload |
|---|---|
| `NAME` | C string |
| `TYPE` | u8: 0 vertex, 1 fragment, 2 kernel, 3 unqualified, 4 visible, 5 extern, 6 intersection, (7 mesh, 8 object) |
| `HASH` | 32 bytes: **SHA-256 of the function's wrapped bitcode**. Verified. Use it as the compile-cache key. |
| `OFFT` | 3×u64: offsets of this function's entry in the public md, private md and bitcode sections |
| `VERS` | 4×u16: AIR major.minor, language major.minor. Seen: AIR 2.5 / MSL 3.0 (14,446 functions), plus MSL 1.1–2.4 and AIR 2.3/2.4 |
| `MDSZ` | u64: bitcode size |
| `RFLT` | u64: offset of this function's reflection record in the RLST section (15,661 functions) |
| `TESS`, `LAYR` | post-tessellation patch info, layered-rendering type (rare) |

**Header extension tags** come after the function list: `RLST` (u64 offset, u64 size of the
reflection section), `UUID` (16 bytes), `HDYN` (dynamic libraries), then `ENDT`. Each RLST record has
the form `[u32 size] RBUF ... "AIRR"`, a FlatBuffers-encoded reflection blob with argument names such
as `texmat`. It is not needed for compiling, because the same information is in the bitcode metadata.

**Public metadata** has one tag group per function: `VATT` (vertex attribute names with u16
index|flags), `VATY` (attribute types), `CNST`/`RETR`/`ARGR` in some libraries, then `ENDT`.
**Private metadata** is empty here (`ENDT` only; `DEBI`/`DEPF` source paths elsewhere).

**Bitcode section.** It holds one blob per function in `executable` libraries. In `coreimage`
libraries, all functions point at one shared module. Each blob uses the Apple/LLVM bitcode wrapper:
`0x0B17C0DE`, version 0, offset 0x14, size, cputype 0xFFFFFFFF, then raw `BC C0 DE` bitcode.

## 3. The AIR bitcode

- Upstream tools read it: `llvm-bcanalyzer` and `llvm-dis` (LLVM 23.1.7, Arch package) disassembled
  **all 164 test functions with no error**, and `parseIRFile` loads them. The installed clang is 23.1.7.
  No `llvm-spirv` is installed. `spirv-as/val/dis` and `glslangValidator` are. `llc` has the SPIR-V targets.
- Producer: `!llvm.ident = "Apple metal version 31001.722 (metalfe-31001.722.3.1)"`. The
  IDENTIFICATION block string is empty and the epoch is 0. The bitcode uses typed pointers (LLVM ≤14-era
  writer); LLVM 23 upgrades them to opaque pointers on read.
- `target triple = "air64-apple-ios16.7.0"`. The data layout is 64-bit pointers with vector alignment
  rules (`v96:128` and so on).
- Module flags give limits: `air.max_device_buffers` 31, `max_constant_buffers` 31, `max_textures` 128,
  `max_read_write_textures` 8, `max_samplers` 16. `!air.compile_options`: `denorms_disable`,
  `fast_math_enable`, `framebuffer_fetch_enable`. `!air.version` = 2.5.0, `!air.language_version` = Metal 3.0.0.
- Address spaces: 0 private, **1 device** (buffers, and all texture handles are `ptr addrspace(1)`),
  **2 constant** (constant buffers, samplers, function constants, static-init globals), **3 threadgroup**,
  4 imageblock (`struct metal::_imageblock_base`).
- Calls are plain function calls to `declare`d `air.<op>[.<sign>].<type>` functions. Overloads are
  encoded in the name (`air.fast_fmax.f32`, `air.convert.f.v4f16.f.v4f32`, `air.min.s.i32`).
  Optimized libraries contain few `llvm.*` intrinsics. QuartzCore also contains calls to internal
  helper functions (`_Z16bicubic_upsample...`), which must be inlined.

**Entry points and interface metadata**

```
!air.vertex   = !{!{ptr @fn, !{<outputs>}, !{<args>}}}      ; also !air.fragment, !air.kernel (outputs = !{})
output: !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
        !{!"air.vertex_output", !"generated(5colorDv4_f)", ...}        ; user(…) name = link key VS↔FS
        !{!"air.render_target", i32 0, i32 0, ...}   !{!"air.depth", ...}   !{!"air.point_size", ...}
        !{!"air.function_constant", !{ptr @__metal_implicit_fc_pred_N, !"bool", !"name"}, <normal output>}
arg:    !{i32 argno, !"air.vertex_input", !"air.location_index", i32 L, i32 1, ...}
        !{i32 n, !"air.fragment_input", !"generated(...)", !"air.center"|"air.centroid"|"air.sample",
              !"air.perspective"|"air.no_perspective"|"air.flat", ...}
        !{i32 n, !"air.buffer", [!"air.buffer_size", i32 S,] !"air.location_index", i32 I, i32 1,
              !"air.read"|"air.read_write", !"air.address_space", i32 1|2, [!"air.struct_type_info", !{...}],
              !"air.arg_type_size", i32, !"air.arg_type_align_size", i32, !"air.arg_type_name", !"float4x4", ...}
        !{i32 n, !"air.texture", !"air.location_index", i32 I, i32 1, !"air.sample"|"air.read"|"air.write"|"air.read_write",
              [!"air.raster_order_group", i32 0,] !"air.arg_type_name", !"texture2d<half, sample>", ...}
        !{i32 n, !"air.sampler", !"air.location_index", i32 I, i32 1, ...}
        !{i32 n, !"air.position", ...}  (fragment: [[position]])   !{i32 n, !"air.render_target", i32 0, ...}  (framebuffer fetch input)
        builtins: air.vertex_id, instance_id, front_facing, point_coord, thread_position_in_grid, thread_position_in_threadgroup,
              threadgroup_position_in_grid, threads_per_threadgroup, threadgroups_per_grid, thread_index_in_threadgroup,
              thread_index_in_simdgroup, thread_index_in_quadgroup, simdgroup_index_in_threadgroup, simdgroups_per_threadgroup,
              air.imageblock (tile memory)
```

- Stage functions return their outputs as one value or as a packed struct (`<{ <4 x float>, ... }>`).
  Inputs are scalar or vector arguments. A vertex's varyings reach the fragment shader by matching
  `generated(...)` names, not by location numbers.
- **Function constants:** `!air.function_constants = !{!{ptr addrspace(2) @_Z..name.MTL_FC_INIT_<id>_<t>,
  !"type", !"name", i32 id, i1 required}}`. Code loads the global, or calls
  `air.is_function_constant_defined(@g)`. Derived predicates are computed in a **static initialiser**
  (`@llvm.global_ctors` → `_GLOBAL__sub_I_…`, section `air.static_init`). It stores into internal
  addrspace(2) globals, and `air.normalize_function_constant_predicate.i8` makes them 0/1. Outputs
  and arguments can depend on those predicates. The 451 pipelinelib modules are already specialized
  (no `MTL_FC_INIT` left).
- **Constexpr samplers:** `!air.sampler_states = !{!{!"air.sampler_state", ptr @__air_sampler_state[.N]}}`.
  The global is an `i64` constant with a packed sampler descriptor, for example
  `-9188470239253725111`. **Its bit layout is not decoded yet** (TODO: compare against the known
  `constexpr sampler` declarations of known shaders).
- **Texture calls** (operand meaning inferred from the 600+ call sites):
  `air.sample_texture_2d.v4f32(tex, smp, float2 coord, i1 ?, int2 offset, i1 lod_is_level, float lod_or_bias, float min_lod_clamp, i32 ?)`
  returns `{ <4 x T>, i8 }`. In every call site the first `i1` is `true` and the final `i32` is 0.
  `lod_is_level=1` with a value means `level()`. `0` with a nonzero value means `bias()`.
  `read_texture_2d(tex, uint2, i32 lod, i32 ?)`, `write_texture_2d.i16.v4f16(tex, ushort2, value, i16 lod, i32 ?)`,
  `get_width/height_texture_2d(tex, lod)`, and `get_null_texture_2d()` for an absent optional texture.

**What QuartzCore needs** (all 141 functions use 49 distinct `air.*` metadata keys and the `air.*` calls below):
`sample_texture_2d/3d` (mostly half results), `read_texture_2d`, `write_texture_2d`, `get_width/height`,
float math (`dot`, `mix`, `fma`, `clamp`, `saturate`, `fmin/fmax`, `fabs`, `floor/ceil/fract`, `sqrt/rsqrt`,
`sin/cos/atan2`, `exp/log/log2`, `pow/powr`, `sign`), derivatives (`dfdx/dfdy/fwidth`), conversions,
`any/all`, `unpack.unorm4x8` (the fixed vertex shader pulls vertices from a buffer by `vertex_id`),
`wg.barrier`, `simd_sum`, `quad_shuffle_xor`, imageblocks (`tile_downsample_*`, which use
`load.implicit_imageblock`), raster order groups (`inplace_copy`), and **framebuffer fetch**: 20 of
the 141 functions, and **166 of the 451 specialized pipelines**, take `[[color(0)]]` as an input
(programmable blending). The core is the uber-shader pair `fixed_vert_*`/`fixed_frag_*` from
`ogl_metal_uber.metal`, with 58 function constants (`fc_blend_function`, `fc_image_count`,
`fc_texcoord_count0`, ...).

## 4. Existing work (survey)

| project | what | licence | use for us |
|---|---|---|---|
| Mesa `spirv_to_nir` (`src/compiler/spirv`) | SPIR-V → NIR, mature | MIT | the alternative entry point into NIR |
| Mesa: **no `llvm_to_nir`** | Mesa has NIR→LLVM (radv/llvmpipe) only. `src/compiler/clc` goes OpenCL C → LLVM → SPIR-V (Khronos translator) → NIR | MIT | none for AIR. `nir_lower_goto_ifs` (unstructured CFG → structured) is the key building block, and we use it |
| [metal2vulkan](https://docs.rs/metal2vulkan) (Rust, crate 0.1.0, 2026-07, steelbrain/metal2vulkan) | AIR/LLVM IR → Vulkan SPIR-V (native emitter, `Shader` capability, uses `llvm-dis` + `spirv-val`); supersedes `metal2vulkanspirv` (OpenCL SPIR-V + regex rewriting) | **LGPL-3.0-or-later** | a reference for AIR semantics. Read only; do not copy (licence) |
| Khronos SPIRV-LLVM-Translator | LLVM IR (OpenCL/SPIR flavour) ↔ SPIR-V | Apache-2.0 w/ LLVM exc. (formerly NCSA) | Kernel-capability SPIR-V only; AIR would need full rewriting. Not installed |
| LLVM SPIR-V backend (`llc -mtriple=spirv64` / `spirv-unknown-vulkan`) | in the installed LLVM 23 | Apache-2.0 w/ LLVM exc. | graphics (Vulkan) support is HLSL-driven (`llvm.spv.*` intrinsics, target types). AIR would have to be rewritten into that dialect. Possible but indirect |
| [YuAo/MetalLibraryArchive](https://github.com/YuAo/MetalLibraryArchive) + MetalLibraryExplorer | metallib format RE, extractor | MIT | format reference (agrees with §2) |
| [zhuowei/MetalShaderTools](https://github.com/zhuowei/MetalShaderTools) | `unmetallib.py`, metallib → .air | see repo | format reference |
| [gzorin/LLAIR](https://github.com/gzorin/LLAIR) | LLVM classes modelling AIR (uses Xcode tools to build) | see LICENSE.TXT | AIR modelling ideas |
| mpsops/MetalASM | LLVM IR → AIR bitcode → metallib (the opposite direction) | see repo | |
| [dxil-spirv](https://github.com/HansKristian-Work/dxil-spirv) (vkd3d-proton) | DXIL (LLVM 3.7 bitcode) → SPIR-V, with its own small LLVM-API subset and bitcode reader (`bc/`), no LLVM needed | MIT | **the best precedent**: a vendor LLVM-bitcode shader IR translated without LLVM. A model for an on-device AIR reader |
| SPIRV-Cross / MoltenVK, naga | SPIR-V/WGSL → MSL (opposite direction) | Apache-2.0 / MIT+Apache | not applicable |
| Apple Metal shader converter | DXIL → AIR (opposite direction), macOS/Windows only | proprietary | not applicable |
| Asahi Linux (Mesa `asahi`, dougallj `applegpu`) | NIR → AGX and AGX ISA docs. Does not consume AIR | MIT / BSD | not applicable |
| Darling `indium` | Metal API on Linux | see repo | no shader path found |

Apple does not publish an AIR specification (developer-forum answer: request one via an enhancement
request). The semantics come from observation and from the AGX `*_rt.metallib` runtime bitcode (read
only).

## 5. Pipeline options and recommendation

**A. AIR → NIR directly (recommended; prototyped).**
`metallib` → AIR bitcode → LLVM module → LLVM pre-pass (function-constant specialisation, static-init
evaluation, inlining, cleanup) → NIR via `nir_builder`, one LLVM instruction at a time. Unstructured
CFG uses `nir_goto`/`nir_goto_if` and is structured with `nir_lower_goto_ifs`. Phis go through local
variables. Then `nir_lower_vars_to_ssa` → `ir3_finalize_nir` → ir3 (gpu id 506) → binary + reflection.
- Mesa does all the hard GPU work: register allocation, scheduling, a5xx encodings, half-register
  folding, UBO-to-const pushing, texture lowering, and the structurizer.
- The mapping layer is small and fully under our control. Each AIR intrinsic is a few lines of NIR.
- Debuggable at three levels (`-ll`, `-nir`, ir3 disassembly). Builds today against system LLVM and
  the Mesa tree we already have.

**B. AIR → SPIR-V → `spirv_to_nir` → ir3.** Write an AIR→SPIR-V translator (as metal2vulkan does),
or rewrite AIR into the LLVM SPIR-V backend's Vulkan dialect. A Vulkan SPIR-V entry point needs a
structured CFG (another structurizer) and explicit IO variables, decorations and resource types. This
is more code than A, and the result passes through the same NIR passes anyway. Its one advantage is
that the SPIR-V could also be checked on desktop Vulkan (lavapipe/RADV). That is not worth the extra
layer for this device. A also leaves room for a NIR→SPIR-V test path later if needed.

**C. AIR → SPIR-V Kernel via SPIRV-LLVM-Translator.** Not suitable. It handles OpenCL-style compute
only and supports no graphics stages or IO.

**Difficulty estimate for A.**
- Done in the PoC (about 1,800 lines of C++, roughly a week of work to bring to robust): everything QuartzCore needs except the items below.
- Remaining compiler work, about 2–4 weeks:
  - decode constexpr sampler bits;
  - correct operand semantics for the remaining `sample_*` variants (arrays, depth/compare, gather, cube, `min_lod_clamp`);
  - `read_write` textures;
  - argument buffers and arbitrary device pointers (global memory; check a5xx ldg/stg support in ir3);
  - 64-bit loads; `atomic_*`; struct-typed private memory (`alloca`) through `nir_lower_vars_to_ssa`/scratch;
  - Metal rounding and `fmod` details; `discard_fragment` (implemented, untested).
- Hard or open problems:
  - (a) **Framebuffer fetch**, needed by 166 of 451 CA pipelines. The PoC lowers it to a `txf` of the
    render target bound as texture 30. That needs either sysmem (bypass) rendering with a copy or
    barrier per overlapping draw, or a way to sample GMEM on a5xx (Turnip does GMEM-sourced input
    attachments on a6xx, which is unexplored for a5xx). Alternative: blend modes in CA that fall
    back to fixed-function blending. See `metal-ca-usage.md`.
  - (b) **Imageblocks/tile shaders** (4 QuartzCore kernels). These are A11-specific and there is no
    Adreno equivalent. Our device should report the feature as unsupported (CA has
    `CA_DISABLE_TILE_SHADERS`, see `metal-ca-usage.md`), or emulate it with a texture.
  - (c) **Raster order groups** (`inplace_copy`). Ignore them, or use sysmem with serialisation.
  - (d) **Core Image**: `coreimage`/`extern`/`visible` functions are linked at run time (stitching,
    `MTLLinkedFunctions`). That needs AIR module linking (`llvm::Linker`) in the driver, which LLVM
    gives us for free.
  - (e) Runtime **MSL source** compilation (`newLibraryWithSource:`) goes through Apple's MSL front
    end in `MTLCompilerService`. Whether that front end can stay Apple's, with our code only as the
    AIR→Adreno back end ("compiler plugin"), is open (see `metal-ca-usage.md` §MTLCompiler).
- Where the compiler runs:
  - Phase 1: **offline/AOT on the PC.** Compile CA's shaders and pipelinelib specialisations ahead
    of time, keyed by the `HASH` tag + function-constant values + pipeline-dependent state, and ship
    the cache in the root image.
  - Phase 2: the same code cross-compiled for iOS arm64 (Mesa NIR/ir3 is portable C; static
    `libLLVM` core+bitreader+passes+linker is about 20–40 MB), or replace LLVM with a
    dxil-spirv-style bitcode reader. The front end only touches about 30 LLVM classes.

## 6. Proof of concept: `tools/metalsh/` (MIT, our code)

| file | purpose |
|---|---|
| `metallib.py` | MTLB parser/extractor (`info`, `json`, `extract LIB OUTDIR` → `OUTDIR/<fn>.bc` + `index.json`) |
| `air2ir3.cpp` | AIR → LLVM pre-pass → NIR → ir3 (a506) → `.bin` + disassembly + JSON reflection |
| `build.sh` | builds `build/metalsh/air2ir3` against `llvm-config` and `build/mesa/_b` (reuses the ir3 libraries from `tools/oceangpu/build-ir3asm.sh`) |
| `run-corpus.sh` | compiles every `.bc` in the given directories → `build/metalsh/out/<lib>/` and summarises failures |
| `shstats.py` | per-shader instruction, nop, sync, register, thread-size and ldc/texture counts of a mkcache build, ranked by what CA draws for normal UI (`docs/metal-shader-perf.md`) |

Reproduce:
```
python3 tools/metalsh/metallib.py extract build/metalre-sh/QuartzCore-default.metallib build/metalre-sh/bc/QuartzCore-default
tools/metalsh/build.sh
build/metalsh/air2ir3 -o up.bin -r up.json build/metalre-sh/bc/QuartzCore-default/upsample_frag_lpf.bc
build/metalsh/air2ir3 -fc 0=1 -fc 6=1 -fc 13=1 build/metalre-sh/bc/QuartzCore-default/fixed_frag_lph_cph.bc   # uber shader, generic path
tools/metalsh/run-corpus.sh build/metalre-sh/bc/QuartzCore-default build/metalre-sh/pl/flat
```

**How the PoC maps Metal onto ir3** (binding model, recorded per function in the `-r` JSON):
- `air.buffer` addrspace 2 index I → **UBO I** (`load_ubo`). ir3 pushes the used ranges into the const
  file. The JSON lists `ubo_push {block,start,end,const_offset}` and the `immediates` the driver must
  upload.
- `air.buffer` addrspace 1 → **SSBO I**. Threadgroup globals → shared memory.
- `air.texture` I → texture I. `air.sampler` I → sampler I. Constexpr samplers → the lowest sampler
  slots below 16 that no `air.sampler` argument uses (the A5xx has 16: s#16+k read slot k on hardware,
  docs/metal-shader-sweep.md §11), with `packed_state` in the JSON. Writable textures → **image I**.
- Vertex `air.vertex_input` L → `VERT_ATTRIB_GENERIC0+L`, which suits the Adreno VFD fetch from
  `MTLVertexDescriptor`. Varyings → `VARYING_SLOT_VAR0+n` in order of first `generated(...)` name.
  A real driver assigns n at pipeline-link time by name.
- Fragment `[[position]]` → `load_frag_coord`. `[[color(n)]]` input → `txf` of texture 30−n (see §5a).
- Outputs → `FRAG_RESULT_DATA0+n`, `VARYING_SLOT_POS/PSIZ`. Predicated outputs are dropped when their
  predicate folds to false.
- The JSON also gives the hardware input/output register ids (`hw_input`/`hw_output`: slot, regid,
  compmask, inloc), which the SP/VPC/VFD register setup needs.
- Function constants: `-fc ID=VAL`, VAL being the bit pattern (vector element i at bit i × width, float
  bits); undefined ones are 0 and "not defined". The LLVM pre-pass folds
  them, runs the static initialiser at the entry, resolves derived globals stored once with a
  constant, inlines helpers, and cleans up (`always-inline,function(sroa,early-cse,gvn,sccp,simplifycfg,adce)`).

**Results (offline, gpu id 506):**

| corpus | compiled | failed |
|---|---|---|
| QuartzCore `default.metallib` (141) | **137** | 4 `tile_downsample_*` (imageblock) |
| CA `default.pipelinelib` specialised functions (451) | **451** | 0 |
| NeutrinoCore (1), MTLECBE (2) | 3 | 0 |
| CoreUI / Vision Core Image kernels (20) | 0 | no stage entry point (need run-time stitching, §5d) |

- Pipelinelib set: 444 fragment shaders with 5 / 45 / 22,391 instructions (min / median / max), up
  to 15 full and 47 half vec4 registers, constlen ≤ 36. 7 vertex shaders with 17–208 instructions.
  The 22k-instruction case is the fully generic uber shader.
- Compile time on the PC: about 10 ms per typical function, including process start (141 in 1.6 s).
  The generic uber fragment shader takes 0.43 s. The whole 451 set takes 6 s.
- Spot checks look right:
  - `std_vert0_lpf` becomes 4 `mad`s of the position against the MVP matrix pushed to `c0–c3`.
  - `upsample_frag_lpf` becomes 8 `bary.f`, the bicubic weights with AIR's exact float constants as
    immediates, and 4 `sam` from `t#3 s#0`.
  - `path_stroke_curve_frag` becomes `add.f (sat) c0.y, -|in|`.
  - The disassembler prints `isam.1d` for 2D texel fetches. That is cosmetic: the blob syntax for an
    unset bit, see `ir3-cat5.xml`.
- **Not verified:**
  - Nothing has run on the GPU.
  - The semantics of the inferred operands (the first `i1` of `sample_*`, the trailing `i32`) are guesses.
  - Metal precise vs fast math, `round`, and `fmod` are approximated.
  - Half-precision outputs are widened to f32 at the interface.

## 7. Blockers and next steps

1. **On-device validation.**
   - Feed one PoC binary (for example `read_surf_frag` / `std_vert0_lpf`) into the existing
     `tools/oceangpu` test path. It already runs hand-written ir3. Use the JSON reflection for the
     register and const setup.
   - Build a CPU reference: JIT the same AIR with LLVM on x86, with a small C implementation of the
     `air.*` calls, to get reference images.
2. **Framebuffer fetch on a5xx** (§5a) decides how much of CA's blending works. It is the biggest
   open GPU question.
3. Decode the constexpr sampler bits. Finish the texture-operand semantics against more call sites.
4. **Integration point.**
   - Option 1: our Metal driver bundle compiles in-process.
   - Option 2: it plugs into `MTLCompilerService` as the "compiler plugin".
   - Either way, cache by `HASH` + FC values.
5. **On-device build** of `air2ir3` (arm64 iOS: LLVM static libraries + Mesa). Until then, use AOT for
   CA's known pipelines: `pipelines.desc` lists the specialisations CA asks for (decoded and cached,
   `docs/metal-ca-variants.md`).

No large toolchains were downloaded. Everything used the system LLVM 23, the existing Mesa checkout
(`build/mesa`, main at 0dd1b30) and the existing `build/pyenv`.
