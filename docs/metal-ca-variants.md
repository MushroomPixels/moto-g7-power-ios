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
| `tools/oceanmetal/fc-host.c` | host check, run by `check.sh`: library.c's digest of each CA set finds the entry mkcache wrote; `--miss`: the miss log and the generic fallback (§8) |
| `tools/metalsh/fc-misses.py` | the driver's logged misses → a variants file for the next mkcache run (§8.1) |
| `tools/ocean-variants-update.py` | after each boot: every log's misses → the accumulated `build/metalsh/ca-misses.variants` → a rebuilt cache, with a report of the new sets (§9.4) |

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
7. **On OceanMetal backboardd asks for `fixed_frag_lph_cpf` only** [obs, boots 105-106]. Every specialised
   pipeline it built used the float-colour fragment shader, so the 139 recorded `cph` sets never hit.
   12 of the 17 misses were a recorded `cph` set as `cpf`. With the predicted sets (§9) the default cache
   has 2120 CA sets, 2642 entries and 6,780,416 bytes, and covers all 17 logged misses.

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
| `recorded` | 821 | pipelinelib + adreno. 7 vertex sets overlap (the old `all`) |
| `predicted` | 1352 | §9: the sets CA asks for on OceanMetal beyond the recorded ones (1299 not in `recorded`) |
| `all` (mkcache default) | 2120 | recorded + predicted |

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
| `--ca-set recorded` (the old default) | 1335 | 3,261,056 | 1,212,432 | 821/821 |
| `--ca-set all` (default, §9) | **2634** | **6,771,712** | 1,789,520 | **2120/2120** |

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
  - Since §8, a miss is logged as a ready variants line (console and
    `/private/var/tmp/oceanmetal-fc-misses.txt`). A specialised A1 fragment set falls back to the generic
    entry when that is correct. Other misses still fail.
  - `CA_FORCE_GENERIC_SHADERS=1` stays the safest bring-up setting [inf]. Only the generic sets (1 FS + 1 VS)
    and the no-constant functions are needed.
  - `CA_DISABLE_GENERIC_SHADERS=1` (`ocean-devpayload.sh --m9-specialised`, docs/m9-bringup.md §11) is the
    fast one: the whole `fixed_vert_lph_spc` space (48 sets) is cached, every cached A1 fragment set links
    and prebakes with its vertex set (fc-host "specialised pipelines"), and a fragment set outside the cache
    falls back (§8).
- The full specialised space is far larger than 377: 2^58 in principle, and the label grammar alone
  allows thousands. The XR formats (`fc_extended_range`) are excluded only because OceanMetal reports
  no XR10 support.
- `lpf` forms (no FP16) are not compiled. `fixed_frag_lpf_cpf` does not exist anyway.
- The 49 non-identical equivalence cases are assumed equivalent from the instruction mix and two manual
  reads, not proven.
- library.c still refuses a named constant the function does not declare. CA never sets one, but
  Metal's own behaviour for that case was not checked.
- Nothing here has run on the GPU.

## 8. Cache misses: the log and the generic fallback

A set CA asks for that the cache does not hold is a **miss**. Before this, the function had no entry,
`newRenderPipelineStateWithDescriptor:` failed and CA aborted. Now library.c (`fn_new` → `fc_miss`) does two
things for every miss that has constants (code: `om_fc_miss_log`, `om_fc_fallback`; host check:
`fc-host --miss` in `check.sh`).

### 8.1 The miss line

One line per distinct (function, constant set) and process. It is a `mkcache.py --variants` line plus a
comment:

```
fixed_frag_lph_cph fc_attachment_count:uchar=1 fc_blend_function:uchar=54 ... fc_vertex_layout:uchar=0  # fc-miss digest=3f9f12cf375d9a8b fallback=generic-entry-797 proc=backboardd
```

- All constants, sorted by name, with CA's type names (`cavariants.py` `format_line`), vectors in hex
  (`fc_color_opcodes0:uchar3=0x20103`). The digest is the one library.c looked up.
- The outcome is `fallback=generic-entry-N` or `no fallback: <reason>` (including
  `OCEANMETAL_FC_STRICT is set`).
- Where it goes:
  - `/dev/console`, as `oceanmetal[pid name]: fc-miss: <line>` (written directly: the line is longer than the
    640-byte log buffer). A process that cannot open the console gets a short `om_log` line instead.
  - Appended to the **miss file**: `$OCEANMETAL_FC_MISS_LOG`, default
    **`/private/var/tmp/oceanmetal-fc-misses.txt`** (`/tmp` on iOS). That directory is mode 1777, so root daemons
    and mobile processes (backboardd, SpringBoard, apps' render servers) can all create and append to it. The
    creator makes it 0666 (`fchmod`), so a file root created stays appendable by mobile. Each line is one
    `O_APPEND` write. An empty `OCEANMETAL_FC_MISS_LOG` turns the file off. Sandboxed app processes cannot
    write there; their misses are in the console only.
- Deduplicated per process (up to 512 sets, then every further miss is logged). Across processes the file
  has repeats; `fc-misses.py` removes them.

**Next cache.** Copy the miss file (or a console log) to the PC, then:

```
python3 -I tools/metalsh/fc-misses.py -o build/metalsh/ca-misses.variants \
    --exclude build/metalsh/ocean-shaders.cache.ca-variants \
    --check build/metalre-sh/QuartzCore-default.metallib  oceanmetal-fc-misses.txt
python3 -I tools/metalsh/mkcache.py --variants build/metalsh/ca-misses.variants
```

`fc-misses.py` reads either form (it cuts each line after `fc-miss: `), deduplicates by function and values,
drops sets already in the `--exclude` files, and writes the rest sorted, with a `seen Nx procs=...` comment.
`--check` resolves each set with mkcache.py's own parser (`parse_variant_line`, `resolve_variant`,
`fc_digest`) and fails unless it gives the logged digest. Checked on the PC: two logged misses gave a
cache with exactly those two digests.

### 8.2 The fallback

**Why it can work** [obs, `ogl_metal_uber` AIR of `fixed_frag_lph_c{ph,pf}`]:
- The fragment uber shader takes its per-draw specification as a `FragmentShaderConfig` (52 bytes).
  - With `fc_generic` 0, the static initialiser builds it from the 32 specialised-only constants plus
    `fc_vertex_layout` and `fc_has_lut_tex`.
  - With `fc_generic` 1, it is FS buffer 0 (`config_buffer`, `has_config` = `fc_generic`).
  - The function body only does `config = has_config ? buffer0 : constant_config` and never reads
    `fc_generic` again.
- So a cached generic set runs a specialised set S exactly when:
  - the driver binds buffer 0 = the config that S's initialiser would have built;
  - every argument the generic set declares but S does not looks to the shader as it does in S's
    compile.
- The layout, from the AIR struct info:
  - two 16-byte `Image` records at 0 and 16: `image_function` +0, `coord_function` +1, `filter` +2,
    `color_opcodes` (uchar3) +4, `color_inputs` +8, `color_opaque` +9, `plane_count` +10,
    `texcoord_count` +11, `memoryless_index` +12 (the constant − 1, so 0 → −1);
  - then `layout` 32, `texture_function` 33, `blend_function` 34, `destination_function` 35,
    `image_count` 36, `dest_index` 37, `dest_count` 38, `noise_width` 39;
  - `has_vertex_color` 40, always 0 in a specialised config;
  - `clamp_color` 41, `extended_range` 42, `unbounded_range` 43, `debug_xr` 44, `has_premultiply` 45,
    `has_hdr_scale` 46, `has_edr_factor` 47, `has_lut_texture` 48.
- An argument S does not declare is a constant in S's compile:
  - a constant buffer is a qNaN `unused_*` array (`unused_lod_bias`, `unused_ycbcr_matrix_lph`,
    `unused_color_params_cpf`, and `fc_has_noise_scale ? *noise_scale : NaN`);
  - a texture is `air.get_null_texture_2d()`;
  - a device buffer is a null pointer.

**What the driver does** (`om_fc_fallback`, then render.c `fc_fallback_bind` at every draw):
- The function gets the cached generic entry: `F->entry` is that entry and `F->fb` holds the plan. The log
  line says `NO cache entry, generic fallback: cache entry N`.
- At every draw with that pipeline:
  - FS buffer 0 = the config, 256 bytes of arena memory, zero-padded;
  - every constant-buffer argument of the generic set that S lacks (`lod_bias` 2, `ycbcr_matrix` 3, `colorP` 4,
    `noise_scale` 5, each by its `fc_has_*`) is set to qNaN: 0x7e00 halves for half types and 0x7fc00000
    floats otherwise. These slots are overridden even when CA left a stale buffer bound there.
  - every texture argument S lacks (`attachment_N`, `img_tex_XY`, `noise_tex`, `color_trcN`, `color_cubeN`,
    `lut_tex`) is unbound, so it gets the null descriptor;
  - the device buffers `gamma_luts` and `asg_77_weights` are left as CA bound them. S has a null pointer
    there and touches it only where the config says the table is used, as the generic code does.
- Varyings:
  - The generic FS reads all four texcoord varyings. CA's `fixed_vert_lph_spc` writes only those with
    `vry_has_texcoord0A/1A/0B/1B` (count0 ≠ 0, count1 ≠ 0, count0 > 1, count1 > 1).
  - The ones S would not read go into `oa5_shader.unlinked_ok`. The emitter links them to no register, as
    Mesa's `ir3_link_shaders` does for unwritten varyings, so their value is undefined and unused.
  - Any other unwritten varying still fails the pipeline.
- The vertex shader is not changed. `fixed_vert_lph_gen` pulls vertices from a raw buffer with a
  `VertexShaderConfig`, which is a different contract from `_spc`'s vertex attributes.

**When it is used.** Every condition must hold. Otherwise the miss fails as before, and the reason is in the
line.

| condition | why |
|---|---|
| the function is `fixed_frag_lph_cph` or `fixed_frag_lph_cpf`, and the library has `fixed_frag_lph_cpf` | only the fragment uber shader has a runtime-config form. CA's own `get_generic` also uses `_cpf` for both |
| every constant of the function's CNST table is set (CA always sets all 58), each by a known name | an unset constant takes the initialiser's default, which the config would not reproduce |
| `fc_generic` 0 | a generic set that misses differs in its fixed constants: nothing to fall back to |
| `fc_attachment_count` 1, `fc_dest_index` 0, `fc_memoryless_index0/1` 0 | the generic set writes `dest_0..count-1`. Only with one attachment is that S's output set. A memoryless input needs attachments the device does not have |
| a cached `fixed_frag_lph_cpf` set with `fc_generic` 1, `fc_has_*` ≥ S's, and every other constant equal to S's except `fc_vertex_layout` | `fc_vertex_layout` has no effect with `fc_generic` 1: it feeds only the specialised config and `has_point_coord`, which generic forces on. The set with the fewest extra `fc_has_*` wins |
| every argument of that entry is one of the known ones above | an unknown argument has unknown "absent" semantics |

- With today's cache, the generic set is `generic-A1`:
  - `fc_framebuffer_fetch` 1, `fc_framebuffer_sample` 0;
  - every `fc_has_*` 1 except `fc_has_attachment_*`.
- So the fallback covers any A1 specialised set with `fc_has_attachment_*` 0, on any vertex layout.
- `fc-host --miss` treats all 322 cached A1 specialised sets as misses:
  - **all 322** fall back to entry 797;
  - all 322 link with their `fixed_vert_lph_spc`;
  - all 322 link only with the unwritten-varying list.

**Never** (fails as today):
- vertex-shader misses (`fixed_vert_*`);
- any other function with constants;
- attachment count ≠ 1, `fc_dest_index` ≠ 0, memoryless inputs;
- framebuffer fetch 0, `fc_has_attachment_N` 1;
- generic sets;
- incomplete sets;
- `OCEANMETAL_FC_STRICT=1` (any value but empty or `0`).

**Costs and limits:**
- The generic FS is about 32.5k instructions, run from memory, against 32 to a few hundred for a
  specialised one. A fallback is correct, not fast. Use the miss log to put the set into the next cache.
- [inf] CA's own generic draws (`get_generic`, while a pipeline compiles asynchronously) presumably bind
  buffer 0 and all resources themselves. Our fallback reproduces S's view of the absent arguments instead.
  Nothing of this has run on the GPU.
- The 49 non-identical equivalence cases of §5 do not matter here: the fallback runs the same uber shader
  source, with the specification read at run time instead of folded.

**mtl-probe's fallback test (`CA frame timing (generic fallback)`), fixed after boot 150.** It FAILed on every
boot that ran it (07:41 onward, "output is the clear colour"), and no driver change caused it:
- Its miss set was the image layer with `fc_noise_width` 7 and no noise texture or noise scale. That set adds
  `noise_tex` (null: 0) × `noise_scale` (absent: qNaN) to the colour, i.e. NaN; with the uber shader's
  fast-math flags the compile folds it to a constant-0 output (`fixed_frag_lph_cph.fc86f094d9d19f3e10`: four
  `mov r0.*, 0`, `end`). The specialised set itself draws nothing, so its fallback could not match either.
- The set also reached the cache: the probe turns the miss file off, but its `fc-miss:` console line was
  still read by `fc-misses.py` into `build/metalsh/ca-misses.variants` (line `fc_noise_width:uchar=7 ...
  procs=mtl-probe`), so from about 14:00 the "fallback" test ran that cached 5-instruction shader (boot 147:
  `digest 0x86f094d9d19f3e10: cache entry 195 (5 instructions)`).
- Now the miss set is the image layer with `fc_clamp_color` 1 (no effect on BGRA8 texels: the expected
  pixels stay the cached set's), in `tools/oceanmetal/probe-imgset.h`, shared with `fc-host --miss`, which
  checks it is not cached and falls back with clamp_color in the config. `fc-misses.py` leaves `proc=mtl-probe`
  lines out (`--keep-probe` keeps them). The probe prints `generic-fallback draws N of M`; N must equal M,
  otherwise the set reached the cache again. The noise-7 line can be deleted from `ca-misses.variants`.
- So the generic uber shader has still never been seen drawing on this GPU; the next boot's line is the
  first real test.

## 9. Predicted sets and the miss loop

### 9.1 What the misses of boots 105-106 say [obs]

The logs are `device-info/logs/live-20261228-044155.txt` and `-044906.txt` (backboardd with
`CA_DISABLE_GENERIC_SHADERS`). They have 18 miss lines and 17 sets. All are `fixed_frag_lph_cpf`, all A1,
and all fell back to the generic entry. Each was compared with the nearest recorded set (by the number
of differing constants, ignoring `fc_attachment_count`):

| what differs from a recorded set | misses | example (label as `cavariants.short_label`) |
|---|---|---|
| nothing but `cph` → `cpf` | 12 | `TimgA1Xc_Isrg` = `TimgA2Xhf_Isrg` |
| `fc_extended_range` 1 → 0 (Apple's XR10 target, ours BGRA8) | 3 | `TcimA1Xc_Isqr` = `TcimA3Xhfcx_Isqr` |
| a memoryless input as a sampled texture | 1 | `Tc4pA1Xc_Isrc` from `Tc4pA2Xhf_IsrcM1` |
| one more substitution (shape, source kind, texture function) | 4 | `TimgA1Xc_Isqr` (recorded `_Icir`), `TmuaA1Xc_Iclr_Iclr` (recorded `Tlrp`), `TvcmA1Xc_Iclr` (recorded `_Isrc`), `TcimBdsoA1Xc_Icir` (recorded `_Isup`, XR) |

Three rules hold for all 411 recorded specialised fragment sets without memoryless inputs. (27 of the
other 31 break the first rule: a memoryless input is not an `fc_has_image_*`.) The predictor computes
these constants instead of copying them:
- `fc_has_lod_bias` = any `fc_has_image_*` (a plane is sampled);
- `fc_dest_count` = 1 exactly when the shader reads the destination. That is when `fc_blend_function` ≠ 54,
  when the texture function reads it itself (`bds` 14, `vcm` 45, `map` 48, `aup` 67), or when an image is
  `dst` (36);
- unused image slots (index ≥ `fc_image_count`) are all zero.

The 13 RGBA16Float pipelines of pipelines.desc use the `u` form: `fc_unbounded_range` 1 and
`fc_extended_range` 0, for example `TimgA2Xhfcu_Isrc`. The BGRA8 pipelines set neither bit (`Xhf`/`Xhfc`).

### 9.2 The predicted set (`cavariants.py --set predicted`, `predicted_set`)

The predictor starts from each of the 377 recorded specialised fragment sets (of 442) with `fc_dest_index` 0:
1. It sets `fc_attachment_count` 1 and the function `fixed_frag_lph_cpf`.
2. A memoryless input (`fc_memoryless_index`) becomes a sampled texture: `fc_memoryless_index` 0 and
   `fc_has_image_NA` 1. Without memoryless targets, CA presumably hands the backdrop over as a texture
   [inf, from one miss].
3. It keeps that set and adds every set one substitution away. The slot templates are those of the
   recorded sets: a sampled kind has one plane and one texcoord, a shape has one texcoord, and `clr` has
   none. The coordinate function and filter stay. Colour operations are kept only between sampled kinds.
   The substitutions:
   - an analytic shape for another: `sqr` 9, `cir` 10, `sup` 11 (corner and mask styles);
   - a source kind for another: `src` 0, `srg` 29, `xrg` 1, `alp` 17, `clr` 15. These are what a layer's
     contents are: a BGRA8 or sRGB-tagged image, an XR image, an A8 mask or glyphs, a solid colour;
   - a texture function for another of its family: `img`/`cim`; `mua`/`m1a`/`lrp`; the colour matrices
     `c33 c3b c4b c4p c3a c4x vcm mpc`.
4. Each set comes in two forms:
   - BGRA8Unorm: `fc_extended_range` 0, `fc_unbounded_range` 0;
   - RGBA16Float: `fc_unbounded_range` 1.

   The XR10 form is not generated, because OceanMetal reports no XR formats.
5. `fc_has_lod_bias`, `fc_dest_count` and the unused slots are derived (9.1).

The result is **1352 sets**, 1299 of them not in `recorded`. Each count below is the same in the two forms:

| source | sets per form |
|---|---|
| the recorded sets themselves | 183 |
| from memoryless inputs | 8 |
| slot substitutions | 371 |
| texture-function substitutions | 114 |

By texture function, over both forms:
- `cim` 308, `img` 296, `mua` 266, `lrp` 126, `m1a` 92, `bds` 36;
- each colour matrix 12;
- the rest 2 to 20 each: fills, `ida`, `bim`, `spl`, `s1a`, `3dl`, `hue`, `opa`, `cma`, `aup`.

**What it is for, by screen** [inf]. The table maps the layer features each screen has to the label codes:

| screen | layers | label families |
|---|---|---|
| lock screen | wallpaper, clock and date text, notification platters, flashlight/camera buttons | `Timg/Tcim_Isrc/Isrg` (the wallpaper, scaled and with opacity), `Tcim_Ialp` (glyphs × colour), `Tmua_Isrc_Isup` and `Tbds_Isup_Isrc` (rounded platters over the backdrop), `Tvcm`/`Bvcm` (vibrant text and glyphs), `Xcn` (dithered materials) |
| unlock animation | the lock screen sliding and fading, the wallpaper's zoom and blur | `Tlrp_Isrc_Isrc` and `Tmua/Tm1a` cross-fades, `Tcim` with opacity, the blur shaders (no constants) |
| home screen | icons (squircle masks), folder backgrounds, badges, dock material, page dots | `Tmua_Isrc_Isup/Icir/Isqr` (masked icons), `Timg/Tcim_Isup/Icir` (badges and dots: shape × colour), `Tbds` (shaped backdrop), `Tc33`..`Tc4x`/`Tvcm` with `_Isrc`/`_Idst`/`_Iclr` (folder and dock materials), `Tcim_Ialp` (labels) |
| app switcher | scaled app snapshots with rounded corners, shadows | `Tmua_Isrc_Isup`, `Tcim_Isrc` (opacity), `Tlrp` (snapshot cross-fade), fills (`A1Xc`) |
| Control Center | blur and colour-matrix materials, module platters, toggles (circles), sliders, glyphs | the colour matrices on `Isrc`/`Idst`/`Iclr`, `Bvcm`/`Bvds` blends, `Tcim_Icir/Isup`, `Tbds_Icir/Isup_Isrc`, `Tcim_Ialp` |
| notifications, alerts | platters, dimming, text, buttons | `Tbds_Isup_Isrc`, fills with `Bclr`/`Bpld`, `Tcim_Ialp`, `TcimBdso/Blso` (plus-darker/lighter text) |
| keyboard | key caps (rounded rectangles), glyphs, the keyboard material | `Tcim_Isup/Isqr`, `Tcim_Ialp`, `Bvcm`, colour matrices |
| app launch zoom | the icon growing into the app's snapshot, its corner radius animating | `Tlrp_Isrc_Isrc`, `Tmua_Isrc_Isup/Icir`, `Tm1a_Isup_Isup` |
| scrolling lists with text | cells, separators, glyphs, images | fills, `Tcim_Ialp`, `Timg/Tcim_Isrc/Isrg`, `Tcma` lines (`Lln`) |

All of these families are already in the recorded sets. The predictor adds their OceanMetal forms (`cpf`,
non-XR, no memoryless) and their one-step neighbours. It does not predict:
- sets with two substitutions;
- other blend functions on a family;
- other colour opcodes or coordinate functions.

Those come through the miss loop (9.4).

### 9.3 In the cache

`mkcache.py --ca-set all` (the default) compiles `recorded` + `predicted`. `--ca-set recorded` is the old
default. Every predicted name is checked against the CNST tables (`check_names`), and every set against
library.c's digest (fc-host).

| | entries | bytes | code | CA sets |
|---|---|---|---|---|
| `mkcache.py` (default, the 4 `tile_downsample` fail) | 2634 | 6,771,712 | 1,789,520 | 2120/2120 |
| `tools/oceanmetal/mkcache-m11.sh` (+ M11 kernels, `--tile-fallback`, 0 failures) | 2642 | 6,780,416 | 1,794,264 | 2120/2120 |

- All 2120 CA sets compile. Specialised fragment code is 32 to 31,270 dwords, median 96 (2066 entries).
- The build takes 13 s on 16 threads.
- fc-host: all 2120 sets are found by (HASH, digest). There are 1621 A1 fragment sets, and **3242 of 3242
  pipelines** link with their `fixed_vert_lph_spc` set and prebake (each set with BGRA8Unorm and
  RGBA16Float, source-over).
- fc-host `--miss`: all 1621 A1 sets, treated as misses, fall back to the generic entry and link (§8.2).
  fc-host now reads any number of variants lines. Before, it stopped at 2048.
- The driver reads the whole cache into memory in each process (`slurp`): 6.8 MB instead of 3.3 MB.
- All 17 logged misses are in it.

### 9.4 After each boot: `tools/ocean-variants-update.py`

```
python3 -I tools/ocean-variants-update.py            # in a worktree: OM_RE_ROOT=<main checkout> for the logs
```

What it does:
1. Reads every `device-info/logs/live-*.txt` (`--logs DIR`) and any further LOG given (for example a copy
   of `/private/var/tmp/oceanmetal-fc-misses.txt`). It keeps the `fc-miss:` lines.
2. `fc-misses.py --check` deduplicates them and checks each logged digest against QuartzCore's metallib.
3. Merges them into **`build/metalsh/ca-misses.variants`** (`--variants FILE`). Sets are only added, so the
   sets of deleted logs stay. The file holds Apple-derived values: it stays in build/ and is never
   committed.
4. Rebuilds the cache when a set is not in its `.ca-variants`:
   `mkcache-m11.sh build/metalsh/ocean-shaders.cache --variants` that file. Options after `--` go to
   mkcache.py. `--rebuild` always rebuilds, `--no-build` never does.
5. Reports each new set with a label, its digest, the log it first appears in, and whether the cache
   already had it. Then it checks that every accumulated set is in the cache. The exit status is 1 if one
   is not, or if a digest does not match.

After it, run `tools/oceanmetal/build.sh` and `check.sh`.

mkcache.py now also writes the `--variants` lines of the uber shaders into `<cache>.ca-variants` once they
compile. These are lines with every constant typed, as fc-misses.py writes them. So fc-host checks their
digests and their fallback like those of the CA sets.

Today (boots 105-106): 18 lines in 2 of 93 logs, 17 sets. All 17 are already in the cache through the
predicted sets, so the tool does not rebuild. A made-up 18th set (`fc_clamp_color` 1) went through the
whole loop: the cache got one more entry (`1 more from --variants files`), and fc-host found it.

### 9.5 Gaps

- The predictor is fitted to 17 misses from two boots, mostly of the lock screen and the home screen.
  The screen table is an inference from what the label codes mean, not a trace of those screens.
- 2-step neighbours (for example a substituted shape on a substituted texture function) are left to the
  miss loop. Including them would roughly triple the set.
- The `cph` sets (recorded and adreno) stay in the cache though backboardd did not use them. Other
  processes or other settings (`CADeviceUseCIF10`, formats) may use them.
- A miss still costs the generic fallback's ~31k-instruction shader for that boot (§8.2). A vertex or
  non-A1 miss still fails.
