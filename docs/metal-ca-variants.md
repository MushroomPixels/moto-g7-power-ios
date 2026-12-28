# CoreAnimation's function-constant sets, and the shader cache variants made from them

Collected 2026-12-27 by static analysis on the PC: QuartzCore from the iOS 16.7.16 (20H392) dyld
cache (`build/glre/dsc.py`, `build/metalre-ca/dis.py`), and `QuartzCore.framework/default.metallib`
and `default.pipelinelib/pipelines.desc` from the iOS root image. This file has names, numbers and
facts only. It contains no Apple code or data. **Nothing has run on the phone.**

Labels: **[obs]** seen in the binary or the files. **[inf]** inferred, not checked on the phone.

Related: `docs/metal-shader-cache.md` (cache format, digest), `docs/metal-m8.md` (library.c),
`docs/metal-ca-usage.md` (how CA picks its renderer), `docs/metal-ca-compositing.md`.

Tools (ours, MIT):

| file | what |
|---|---|
| `tools/metalsh/cavariants.py` | decodes `pipelines.desc`, builds the sets below, checks every name against the function's CNST table, writes a variants file (`--dump` prints the 451 function and 1079 pipeline descriptors) |
| `tools/metalsh/metallib.py` | now also returns each function's CNST table (`f["constants"]`: name, MTLDataType, index, flags) |
| `tools/metalsh/mkcache.py` | compiles the CA sets by default (`--ca-set all`), takes name-based `--variants` lines, writes `<cache>.ca-variants` |
| `tools/oceanmetal/fc-host.c` | host check, run by `check.sh`: library.c's digest of each CA set finds the entry mkcache wrote |

## 1. Top findings

1. **Only the four uber shaders get function constants** [obs]. All 44 `setConstantValue:type:withName:`
   call sites are in `MetalContext::create_vertex_shader` and `create_fragment_shader`.
   `load_shader_function` builds an `MTLFunctionDescriptor` (`setName:`, and `setConstantValues:` only
   when there are values) and calls `newFunctionWithDescriptor:error:`. Every other CA function
   (blur, path, blit, clear, overdrive, ...) is requested without constants, so it binds to the cache's
   digest-0 entry, which the cache already had.
2. **CA always sets a fixed list of constants by name** (table in §2): 3 or 4 per vertex shader, 26 per
   generic fragment shader and 58 per specialised one. It never leaves a constant out based on its value.
   Every name is declared by the function's CNST table, which `cavariants.py` checks.
3. **`fc_color_opcodes0/1` are `uchar3`** (MTLDataType 51) [obs]. Before this work, library.c refused
   any non-scalar constant ("a type the cache cannot key"). That made all 442 specialised pipelinelib
   fragment sets unbindable. air2ir3 baked a vector constant as a splat of its low byte. Both are
   fixed (§5).
4. **The device-dependent inputs are known** (§3):
   - framebuffer fetch is always on (`fc_framebuffer_fetch` = 1), on any device;
   - the half-precision forms (`_lph`) are picked when `supportsNativeHardwareFP16` is YES;
   - `fc_attachment_count` is 1 + the memoryless attachments. That gives 2 or 3 on Apple GPUs, and
     **1 on OceanMetal**, which reports no memoryless render targets.

   So the 451 precompiled descriptors are Apple-GPU sets (all A2/A3). The sets for our device are those
   sets with `fc_attachment_count` 1, minus the ones that need a memoryless attachment.
5. **Specialising `default.metallib` reproduces Apple's precompiled functions.** air2ir3 compiled
   default.metallib's uber shaders with the 451 recorded sets. **402 of the 451 results are
   bit-identical** to air2ir3's output for Apple's pre-specialised AIR in `default.pipelinelib`. The
   other 49 have the same texture, varying, branch and output instructions and differ only in the
   ordering of ALU operations (§5).
6. **The cache now holds all 821 CA sets, and all of them compile.** The cache has 1335 entries and is
   3,261,056 bytes, against 514 entries and 858,368 bytes before. library.c's digest finds every one of
   them (fc-host).

## 2. What CA sets [obs]

### Which function

| shader | name | chosen by |
|---|---|---|
| vertex | `fixed_vert_{lph,lpf}_{gen,spc}` | `_lph` when spec bit "half" (context flag 0x100000) is set. `_gen` when the spec is generic |
| fragment | `fixed_frag_{lph,lpf}_{cph,cpf}` | `_lph` as above. `_cpf` (float colour) when a texture format or `CADeviceUseCIF10` needs it |
| others | `<vertex/fragment_shader_type_info name> + "_lph"/"_lpf"` | a non-nil type-info name means "no uber shader": loaded without constants |

- `fixed_frag_lpf_cpf` is named by QuartzCore but is not in `default.metallib`. It would only be asked for
  when the device lacks native FP16 and is not Apple1.
- OceanMetal reports FP16, so CA only uses `_lph` [inf].

### The constants (names, MTLDataType, the CNST index)

- **Vertex.** `fc_generic` (bool, 0) and `fc_vertex_layout` (uchar, 3) are always set.
  - Generic: `fc_base_color` (bool, 1).
  - Specific: `fc_texcoord_count0/1` (uchar, 52/53).
  - `fc_vertex_layout` comes from the primitive type: 0 for triangles, 1 for lines, 2 for points.
- **Fragment, always (16):**
  - `fc_generic`, `fc_vertex_layout`, `fc_framebuffer_fetch`, `fc_framebuffer_sample`,
    `fc_attachment_count` (uchar);
  - `fc_has_lod_bias`, `fc_has_noise_scale`, `fc_has_ycbcr_matrix`, `fc_has_gamma_luts`,
    `fc_has_asg_77_weights`, `fc_has_noise_tex`, `fc_has_color_params`, `fc_has_lut_tex`;
  - `fc_has_attachment_0..2`.
- **Fragment, specific only (14):**
  - uchar: `fc_texture_function`, `fc_blend_function`, `fc_destination_function`, `fc_image_count`,
    `fc_dest_index`, `fc_dest_count`, `fc_noise_width`;
  - bool: `fc_clamp_color`, `fc_extended_range`, `fc_unbounded_range`, `fc_debug_xr`,
    `fc_has_premultiply`, `fc_has_hdr_scale`, `fc_has_edr_factor`.
- **Per image i = 0, 1, specific only (9 each):**
  - uchar: `fc_image_function%d`, `fc_coord_function%d`, `fc_plane_count%d`, `fc_texcoord_count%d`,
    `fc_memoryless_index%d` (stored index + 1, so 0 means none), `fc_filter%d`, `fc_color_inputs%d`;
  - `fc_color_opcodes%d` (**uchar3**, CA stores 4 bytes);
  - bool: `fc_color_opaque%d`.
- **Per image, always (5 each):** `fc_has_color_trc%d`, `fc_has_color_cube%d`, and `fc_has_image_%d%c`
  for c = A, B, C (one per plane).

That is 16 + 2 × 5 = 26 constants for a generic shader and 16 + 14 + 2 × (9 + 5) = 58 for a specialised
one. The 58 are exactly the CNST table of `fixed_frag_lph_c{ph,pf}`. `fixed_vert_lph_gen` declares 5
constants, and CA sets 3 of them.

## 3. Device-dependent bits [obs]

`new_metal_context` keeps feature flags in the context (offset 0xa3c). `get_pipeline_spec` and
`get_generic` copy them into the spec:

| flag | set when | becomes |
|---|---|---|
| 0x800 | **always** (`orr 0x2800`) | spec "framebuffer fetch", so `fc_framebuffer_fetch` = 1 |
| 0x2000 | **always** | `get_generic`: `fc_framebuffer_sample` = !flag = 0 |
| 0x100000 | `supportsNativeHardwareFP16` or Apple1, or Mac2 on Intel | `_lph` shaders |
| 0x1, 0xc, 0x1000, 0x2/0x400/0x10/0x200, 0x100, 0x80, 0x600000, 0x800000, 0x1000000 | Apple1, ROG, Apple2, Apple3, Apple5, tile shaders, SIMD group | other paths. No constant comes from them directly |

- Memoryless attachments: context bit 0xc48 & 8 is set when `supportsMemorylessRenderTargets` is YES
  and `CA_ENABLE_MEMORYLESS` is not set to 0.
  - Only then does `add_memoryless_textures` add one or two memoryless colour attachments to a surface.
    It raises the surface's attachment count (surface +0xd2, low 4 bits).
  - That count is `fc_attachment_count`.
  - With OceanMetal (NO), the count is the number of destination textures, 1 for a normal surface [inf].
- `fc_has_attachment_N` (`needs_attachment`) is always 0 while framebuffer fetch is on.
- `fc_memoryless_index` is 0 unless an image reads a memoryless attachment.
- All 1079 precompiled pipelines have 2 or 3 colour attachments: 901 have 2, 178 have 3. Attachment 2 is
  `R32Float` (55).

**The generic fallback** (`Pipeline::Spec::get_generic`, called from `MetalContext::draw` with the
context flags):
- It keeps only the precision bits, framebuffer fetch and `fc_attachment_count` of the real spec.
- It sets generic and float colour (`fixed_frag_lph_cpf`), blend none (54) and texture function 0.
- The vertex half becomes `fixed_vert_lph_gen` with layout 0 and `fc_base_color` 0.
- The `needs_*` predicates are all true for it. The two recorded generic descriptors have every `fc_has_*`
  = 1 except `fc_has_attachment_*`.
- So per device there is exactly **one generic fragment set per attachment count**, plus one generic
  vertex set. [inf] It is what CA draws with while a specialised pipeline compiles asynchronously
  (`dispatch_async_pipeline`). It is presumably the only thing drawn with `CA_FORCE_GENERIC_SHADERS`.

## 4. `pipelines.desc` [obs]

The layout:
- `u32 n` (11), then n u32 section offsets.
- Each section is a list: `u32 count`, then count u32 offsets relative to the list.
- A record is either a tuple (a list of offsets) or a tagged struct: `u8 field count`, then per field
  `u8 tag, u8 size, size bytes LE`. Sub-object fields are offsets relative to the struct.

The sections:

| # | count | contents |
|---|---|---|
| 0 | 1 | metallib names (`default.metallib`) |
| 1 | 451 | function labels (index, `com.apple.coreanimation.{vert,frag}.<spec>`), in `functions` (LPPM) order |
| 3 | 1079 | pipeline labels (`com.apple.coreanimation.draw.P<format>X..._<frag spec>`) |
| 5 | 451 | function descriptors: tag 0 → (function name, u32), tag 1 → list of constants `{1: name offset, 2: MTLDataType, 3: value (1 or 4 bytes)}` |
| 7 | 1079 | render pipeline descriptors: tag 0 label, 1 vertex ref, 2 fragment ref, 8 colour attachments `{0: index, 1: MTLPixelFormat}` |
| 2, 4, 6, 8–10 | 0 | empty |

Contents:
- The 451 functions:
  - 303 `fixed_frag_lph_cpf` with 58 constants, and 2 with 26 (generic, A2/A3);
  - 139 `fixed_frag_lph_cph` with 58;
  - 6 `fixed_vert_lph_spc` with 4, and 1 `fixed_vert_lph_gen` with 3.
- They are the same order and the same functions as the 451 pipelinelib metallibs (`pl/flat/NNN-*`).
- Every fragment set has `fc_framebuffer_fetch` = 1 and `fc_framebuffer_sample` = 0.
- 986 pipelines pair two uber shaders. 93 use 36 non-uber functions (blur, path, blit, clear, overdrive,
  harmony, luma_boost, `inplace_copy`).
- The first attachment's formats:
  - 550 (RGB10A8_2P_XR10) 301, 552 (BGRA10_XR) 262, **80 (BGRA8Unorm) 256**, 554 (BGR10_XR) 225;
  - 115 (RGBA16Float) 13, 43 6, 10 4, 551/553 3 each, 70/30/81 2 each.
- The spec labels encode the constant values. The codes match one to one:
  - `T<xxx>` is `fc_texture_function`: img 1, ida 2, cim 3, mua 5, m1a 6, lrp 7, spl 11, s1a 12, cma 13,
    bds 14, bim 16, c33 17, c3b 18, c4b 19, c4p 20, c3a 21, c4x 23, vcm 45, map 48, mpc 49, hue 51,
    opa 54, aup 67, 3dl 88.
  - `B<xxx>` is `fc_blend_function`: clr 0, cpy 1, pld 26, mpy 27, ovl 28, cdg 31, cbn 32, slt 33, llt 39,
    vcm 41, vds 42, dso 46, lso 47. 54 is "none": fixed-function blending from the pipeline descriptor.
  - `_I<xxx>` is `fc_image_function0/1`: src 0, xrg 1, sar 2, sxr 3, ara 6, sqr 9, cir 10, sup 11,
    uec 13, clr 15, red 16, alp 17, ybr 20, sr1 28, srg 29, grn 32, blu 33, y3p 35, dst 36.
  - `A<n>` is `fc_attachment_count`, `S1` is `fc_dest_index` 1, and `Lln` is vertex layout 1 (lines).

## 5. The variant sets and the cache

`cavariants.py --set`:

| set | count | what |
|---|---|---|
| `pipelinelib` | 451 | the recorded descriptors (an Apple GPU with memoryless attachments) |
| `adreno` | 377 | OceanMetal's view. 1 generic fragment set (A1). 322 specialised fragment sets: the 442 recorded ones with `fc_attachment_count` 1, minus 94 that write attachment 1 (`fc_dest_index` 1) or read a memoryless one (`fc_memoryless_index` ≠ 0), minus 26 that become duplicates. The whole vertex space: `fixed_vert_lph_spc` with layout 0..2 × texcoord counts 0..3 × 0..3 (48), and `fixed_vert_lph_gen` with layout 0..2 × base colour 0/1 (6) |
| `all` (mkcache default) | 821 | both. 7 vertex sets overlap |

Normal UI compositing on our device: BGRA8 premultiplied layers, opacity, gradients, rounded
corners/masks, filters off.
- The table lists each set's non-zero constants. All others are 0.
- All are `fixed_frag_lph_cph` with `fc_framebuffer_fetch=1 fc_attachment_count=1`, and with
  `fc_blend_function=54` (fixed-function source-over in the pipeline) unless stated.
- Meanings come from the label codes [inf].

| label | role [inf] | other non-zero constants |
|---|---|---|
| `A2Xhf` | colour fill: solid, or interpolated vertex colours (gradients drawn as meshes) | none |
| `TimgA2Xhf_Isrc` | an image layer (premultiplied BGRA texture) | `texture_function=1 image_count=1 has_image_0A=1 plane_count0=1 texcoord_count0=1 has_lod_bias=1` |
| `TcimA2Xhf_Isrc` | image × colour (layer opacity / tint) | as above, `texture_function=3` |
| `TcimA2Xhf_Ialp` | A8 mask × colour | as above, `image_function0=17` |
| `TimgA2Xhf_Icir` | analytic circle (rounded corner), no texture | `texture_function=1 image_count=1 image_function0=10 texcoord_count0=1` |
| `TimgA2Xhf_Isup` | analytic superellipse (continuous corner) | as above, `image_function0=11` |
| `TmuaA2Xhf_Isrc_Icir` | image × circle mask (masked layer) | `texture_function=5 image_count=2 has_image_0A=1 plane_count0=1 texcoord_count0/1=1 image_function1=10 has_lod_bias=1` |
| `TlrpA2Xhf_Isrc_Isrc` | cross-fade of two images | `texture_function=7 image_count=2 has_image_0A/1A=1 plane_count0/1=1 texcoord_count0/1=1 has_lod_bias=1` |
| `TcmaA2LlnXhf` | lines (vertex layout 1) | `texture_function=13 vertex_layout=1` |
| `generic-A1` | the generic fallback | `fixed_frag_lph_cpf`: `generic=1`, every `fc_has_*` = 1 except `has_attachment_*` |

The matching vertex sets:
- `fixed_vert_lph_spc` with `vertex_layout` 0 (1 for lines) and `texcoord_count0/1` equal to the
  fragment's counts. All of them are in the enumerated space.
- The generic one: `fixed_vert_lph_gen` with `generic=1 vertex_layout=0 base_color=0`.

**Cache** (`python3 -I tools/metalsh/mkcache.py`, default `--ca-set all`):

| | entries | bytes | code | CA variants |
|---|---|---|---|---|
| `--ca-set none` (as before) | 514 | 858,368 | 500,168 | 0 |
| `--ca-set adreno` | 891 | 1,880,768 | 781,216 | 377/377 |
| `--ca-set all` (default) | **1335** | **3,261,056** | 1,212,432 | **821/821** |

- **All 821 variants compile with air2ir3.** The only failures in the cache are still the 4
  `tile_downsample_*` (imageblock).
- Variant fragment code is 32 to 32,544 dwords, median 68. The three generic sets are about 32.5k dwords
  (130 KB) each, so the code runs from memory.
- With `--ca-set none` the cache is byte-identical to the old one, except the header's tool id.
- `emit-test info`: 1335 entries, 821 specialised, 0 key/digest/order errors.
- `emit-test pairs` emits and XML-checks 1230 VS+FS streams. The 2 `inplace_copy` FS are rejected as
  before.

**Equivalence check.** Each of the 451 recorded sets was applied to default.metallib's uber shader
(`air2ir3 -fc`). The result was compared with air2ir3's output for Apple's pre-specialised AIR of the
same pipelinelib function:
- **402 are bit-identical**;
- 49 differ;
- 0 fail.

In the 49:
- the counts of `sam`/`isam`/`samb`, `bary`, `ldc`, `br` and `end` instructions are equal;
- the instruction counts differ by −3 to +6;
- the two that were inspected (`VfxLlnXh` and `BmpyA3Xhfc`) compute the same expressions with operands
  commuted or reassociated. That is the work of Apple's offline optimiser on the pre-specialised AIR.

Before the vector-constant fix, 377 were identical.

## 6. Changes this needed

- **air2ir3** (`-fc ID=VAL`):
  - VAL is now the constant's bit pattern, the same encoding as the cache digest. It accepts decimal or
    0x hex.
  - Vector constants get element i from bits i × width, so `uchar3` 0x060105 is {5, 1, 6}. Before, a
    vector got a splat of the low byte.
  - Float and half constants take their bits instead of a numeric conversion. No CA constant is float.
  - Constants wider than 32 bits fail loudly.
  - Without `-fc` the output is unchanged:
    - default.metallib still compiles 137 of 141, and all 451 pipelinelib functions compile;
    - every `.bin` and `.json` of both corpora is identical to the previous build;
    - the four M7 `.bin`/`.json` outputs (`003/004/005/070`) are identical.
- **library.c:**
  - Constant records go through `om_fc_add`, which has no Objective-C. It is built on the host with
    `-DOM_FC_HOST`.
  - It keys 8- and 16-bit vectors up to 32 bits (`char2..4`, `uchar2..4`, `short2`, `ushort2`, `half2`)
    with the same packing. It reads the 3 bytes of a `uchar3`.
  - Scalars are unchanged.
- **mkcache.py:**
  - CA sets are compiled by default (`--ca-set`, `--desc`).
  - Variants files take names, with optional `:type`, and hex values.
  - A variant applies only to functions that declare all its constants. Before, it applied to every
    function of that name, including the already specialised pipelinelib copies.
  - FC record types come from the CNST table.
  - Work files are named by digest, so 58-constant names stay short.
  - It writes `<cache>.ca-variants` with the sets that made it into the cache.
- **check.sh** builds and runs `fc-host`:

  ```
  fc-host: 821 constant sets, 821 found by (HASH, digest) with matching records (up to 58 constants),
  0 bad; 6 functions with constants also have their no-constant entry; 3/3 refusals
  ```

  The refusals are an undeclared name, an unkeyable type, and that neither adds a record. Changing one
  value in the file makes it fail.

## 7. Gaps

- **The adreno set is a projection, not a trace.**
  - CA builds specs from the layer tree at run time. The recorded 451 are what Apple chose to
    precompile, and `fc_attachment_count` 1 is inferred from the code, not observed.
  - A spec outside the set gives a function without a cache entry.
  - OceanMetal's `newRenderPipelineStateWithDescriptor:` then fails, and CA treats that as fatal
    ("Metal failed to build render pipeline" → `abort_with_payload`) [obs, metal-ca-usage.md].
  - Next steps: log the misses on the phone (library.c already prints "NO cache entry" with the digest),
    or fall back to the generic entry in the driver.
  - Until then, `CA_FORCE_GENERIC_SHADERS=1` is the safest bring-up setting [inf]. Only the generic
    sets (1 FS + 1 VS) and the no-constant functions are needed.
- The full specialised space is far larger than 377: 2^58 in principle, and the label grammar alone
  allows thousands. The XR formats (`fc_extended_range`) are excluded only because OceanMetal reports
  no XR10 support.
- `lpf` forms (no FP16) are not compiled. `fixed_frag_lpf_cpf` does not exist anyway.
- The 49 non-identical equivalence cases are assumed equivalent from the instruction mix and two manual
  reads, not proven.
- library.c still refuses a named constant the function does not declare. CA never sets one, but
  Metal's own behaviour for that case was not checked.
- Nothing here has run on the GPU.
