# Metal constexpr samplers: the AIR encoding and the A5xx path

A sampler declared in Metal shader source (`constexpr sampler s(filter::linear, address::repeat)`)
is not an argument. The front end packs its state into one 64-bit integer, and the driver must
build the hardware sampler state itself. This document gives the bit layout (facts only, no Apple
code), how it is verified, how the shader cache records it, and how the A5xx emitter uses it.

| file | role |
|---|---|
| `tools/metalsh/air2ir3.cpp` | finds the samplers (`!air.sampler_states`), assigns each the lowest free sampler slot below 16, writes the raw word to the reflection JSON |
| `tools/metalsh/mkcache.py` | `decode_csamp()`: word → Metal-numbered fields, `csamp_record()`: the 40-byte cache record |
| `tools/metalsh/ocean_shader_cache.h` | `struct osc_const_sampler` (cache format version 2) |
| `tools/metalsh/ocean_a5xx_emit.c` | `oa5_const_sampler`, `oa5_stage_samplers`, `oa5_sampler_words`, `oa5_border_entry`, `oa5_border_size` (draws, and dispatches through `compute_emit.c`) |
| `tools/metalsh/check-csamp.py`, `csamp-host.c` | the offline check (run by `tools/oceanmetal/check.sh`) |

## 1. Where the samplers are in AIR

```
@__air_sampler_state.5 = internal addrspace(2) constant i64 -9188470239253722624, align 8
...
call { <4 x half>, i8 } @air.sample_texture_2d.v4f16(ptr addrspace(1) %tex, ptr addrspace(2) @__air_sampler_state.5, ...)
...
!air.sampler_states = !{!31}
!31 = !{!"air.sampler_state", ptr addrspace(2) @__air_sampler_state.5}
```

- Each constexpr sampler is an internal `addrspace(2)` global of type `i64`, initialised with the
  packed word.
- `!air.sampler_states` lists them. The sample intrinsics take the global where an argument sampler
  would be passed.
- air2ir3 gives the k-th listed global the lowest sampler slot below 16 that no `[[sampler(n)]]`
  argument of the function uses (refused if none is left). The A5xx has 16 sampler slots: the first
  assignment, s#16 + k through `sam*.s2en` and the indirect table, read slot k on hardware (the API
  sampler bound there, or fd5's all-zero dummy: nearest, repeat). Boot 92 showed it: 37 sweep tests and
  mtl-probe M11 `apl_fast` (docs/metal-shader-sweep.md §11). In a slot below 16 the shader uses the
  direct `t#`/`s#` forms, and no table unless it fetches the framebuffer.
- **Function-constant arguments (fixed 2026-12-28, boot 150).** An argument that exists only under a
  function constant is described as `!{i32 n, !"air.function_constant", !fc, !"air.sampler",
  !"air.location_index", i32 k, ...}`. air2ir3's slot scan looked for `air.sampler` at operand 1 only,
  so CoreAnimation's `img_samp_0` / `img_samp_1` (slots 0 and 1 of `fixed_frag_lph_c{ph,pf}`, the uber
  shader of every image layer, backdrop and blur result) did not reserve their slots: the three
  constexpr samplers (`0x807bff0000080092` repeat nearest for the noise texture, `...0a49` linear clamp
  for the colour LUTs, `...0049` CA's `unused_sampler`) took slots 0..2, and `oa5_stage_samplers` put
  the first over the sampler CA bound at 0. Every image was then sampled nearest with repeat: the
  blocky blurs of Control Center and the app switcher (2101 of the cache's entries). Now the scan
  parses the argument as `setup_args` does (slots 2..4 for those three), mkcache.py refuses an entry
  whose constexpr slot is also a `[[sampler(n)]]` argument's, check-csamp.py reports such a cache
  (warning: the driver copes), and with a stale cache the emitter keeps the bound sampler in that slot
  (`oa5_csamp_collisions`; the driver says "sampler slots: stale shader cache" once). mtl-probe's
  "image layer filtering" test magnifies a 4x4 texture 16x through that pipeline and compares with a
  CPU bilinear / nearest reference.

In the 610 system metallibs of the 20H392 root (`build/metalre-sh`, 507 distinct ones with
bitcode), there are 4917 constexpr samplers with 36 distinct words. Every one is an `i64` with
bit 63 set. QuartzCore's default.metallib uses 7 distinct words.

## 2. Bit layout

The layout comes from the Metal front end in the shared cache
(`/System/Library/PrivateFrameworks/GPUCompiler.framework/Libraries/libGPUCompilerImpl.dylib`):
- the function that packs a sampler descriptor into the word (shifts and masks per field);
- its debug printer ("Constant Sampler (", "S Address Mode = ", ..., "Border Color = ",
  "Reduction = ", "LOD Bias = "), whose jump tables and string tables give the value names.

The corpus values were then decoded with it and checked against what the shaders do (§3).

| bits | field | values |
|---|---|---|
| 0–2 | s address | 0 `clamp_to_border` (`clamp_to_zero` is this with border colour 0), 1 `clamp_to_edge`, 2 `repeat`, 3 `mirrored_repeat` |
| 3–5 | t address | as s |
| 6–8 | r address | as s |
| 9–10 | mag filter | 0 nearest, 1 linear, 2 bicubic |
| 11–12 | min filter | as mag |
| 13–14 | mip filter | 0 none, 1 nearest, 2 linear |
| 15 | coord | 0 normalized, 1 pixel |
| 16–19 | compare func | 0 none, 1 less, 2 less_equal, 3 greater, 4 greater_equal, 5 equal, 6 not_equal, 7 always, 8 never |
| 20–23 | max anisotropy − 1 | 0..15 (anisotropy 1..16) |
| 24–39 | lod_clamp min | IEEE half |
| 40–55 | lod_clamp max | IEEE half |
| 56–57 | border colour | 0 transparent_black, 1 opaque_black, 2 opaque_white |
| 58–59 | reduction | 0 weighted_average, 1 minimum, 2 maximum |
| 60–62 | 0 | |
| 63 | 1 | the plain format |

Notes:
- **Bit 63 clear** is a second, extended format: two 64-bit words, the second holding a LOD bias.
  The packer uses it when a LOD bias is set or when `AIR_FORCE_EXTENDED_SAMPLER_FORMAT` is in the
  compiler's environment. No shader in the corpus uses it; it is refused.
- The packer writes the anisotropy, LOD and border fields, and separately the reduction field,
  only for AIR versions from a given one on. Every corpus word has them; older bitcode would read as
  anisotropy 1 with a LOD range of 0..0.
- **Default compare function.** A sampler without `compare_func` stores 8, which the printer calls
  `never`. 4659 of the 4917 corpus samplers have it, and the other 258 have 2, 3 or 4. None has 0.
- `clamp_to_zero` has no value of its own. The front end stores `clamp_to_border` with border
  colour 0, which reads the same.

The 7 words QuartzCore uses (all with lod 0..65504, anisotropy 1, compare 8):

| word | decoded | used by |
|---|---|---|
| `0x807bff0000080049` | edge, nearest | `display_overdrive_*`, `fixed_frag_*` |
| `0x807bff0000080a49` | edge, linear | `alpha_threshold`, `luma_boost`, `home_affordance_base`, ... |
| `0x807bff0000088049` | edge, nearest, pixel | `asg_*` |
| `0x807bff0000080092` | repeat, nearest | the dither / noise texture of `variable_blur`, `*_shading`, `edr_scale`, `apply_apl_dimming` |
| `0x807bff0000082a49` | edge, linear, mip nearest | `variable_blur_frag` |
| `0x807bff0000082a00` | border (zero), linear, mip nearest | `variable_blur_*` |
| `0x807bff0000088a00` | border (zero), linear, pixel | `compute_apl_fast` |

## 3. Verification (`tools/metalsh/check-csamp.py`)

1. Shaders whose sampler follows from what they do decode as expected:
   - `compute_apl_fast`: taps at pixel coordinates 16x + 1 + 2i, 2y + 1, so each tap is a bilinear
     2×2 average. It decodes as linear, pixel coordinates, clamp to zero.
   - `asg_75_frag`: offsets coordinates by half texels. It decodes as nearest, pixel coordinates.
   - `variable_blur_frag`: a tiled noise texture decodes as repeat/nearest, and the explicit-LOD blur
     levels as mip nearest.
   - SceneKit's `compute_cube_from_equi`: s repeat, t and r clamp to edge (an equirectangular map
     wraps in longitude only).
   - SceneKit's `deferredShadow_frag`: compare samplers (greater_equal, less_equal).
   - CoreRE's `fsDocumentImage`: trilinear, anisotropy 4.
   - Core Image's `CIPortraitBlur_preproc`: bicubic.
2. Every word in the corpus decodes, with no unknown bits.
3. Usage, reported only:
   - 139 of the 258 samplers with a compare function are passed straight to a sample call, and 133
     of those to `sample_compare` / `gather_compare`.
   - 58 functions pass a compare-8 sampler to `sample_compare`. This is legal; with compare 8
     (`never`), the comparison always fails.
4. CoreAnimation's 7 words decode the same with `tools/oceangpu/sweep-emit.c`'s decoder. That
   decoder was inferred independently from those 7 values. It counts `clamp_to_zero` as
   MTLSamplerAddressMode 4; this decoder gives 5 with border colour 0, which reads the same.

## 4. Shader cache record (format version 2)

`OSC_A_CSAMP` entries, `struct osc_const_sampler`, 40 bytes:

| off | type | field |
|---|---|---|
| 0 | u16 | hw_index: the slot (< 16); s#16 + k in caches before 2026-12-28, which the emitter refuses |
| 2 | u8 | flags: 1 = decoded (no unknown bits) |
| 3 | u8, u32 | pad |
| 8 | u64 | packed_state: the AIR word |
| 16 | u8 ×3 | s, t, r: MTLSamplerAddressMode (AIR 0 → 5 ClampToBorderColor, 1 → 0 ClampToEdge, 2 → 2 Repeat, 3 → 3 MirrorRepeat) |
| 19 | u8 ×2 | min_filter, mag_filter: MTLSamplerMinMagFilter (2 = bicubic, no API value) |
| 21 | u8 | mip_filter: MTLSamplerMipFilter |
| 22 | u8 | compare: MTLCompareFunction (AIR less → 1, less_equal → 3, greater → 4, greater_equal → 6, equal → 2, not_equal → 5, always → 7, never → 0); 0xff for AIR none |
| 23 | u8 | max_anisotropy 1..16 |
| 24 | u8 | border_color: MTLSamplerBorderColor (same numbering as AIR) |
| 25 | u8 | normalized (1) or pixel (0) coordinates |
| 26 | u8 | reduction (AIR numbering) |
| 27 | u8 | pad |
| 28 | f32 ×2 | lod_min, lod_max |
| 36 | u32 | reserved |

Version 1 caches had a 16-byte record with only the word. `osc_open()` accepts version 2 only, and
checks that the record size is 40. mkcache.py and the driver were bumped together.

## 5. Driver

- `oa5_stage_samplers()` builds each stage's 32 hardware sampler slots:
  - slots 0..15 are the samplers the app bound (`setFragmentSamplerState:atIndex:`, ...);
  - constexpr sampler k (the k-th record) goes to its hw_index, a slot the function's sampler
    arguments do not use, converted from the record by `oa5_const_sampler()`; in a stale cache whose
    hw_index is an argument's slot, the bound sampler stays there (`oa5_csamp_collisions`);
  - `const_samplers[k]`, when the caller sets it, still replaces sampler k (sweep-emit.c uses that).
- The words come from `oa5_sampler_words()` (`fd5_sampler_state_create`). `compute_emit.c` now uses
  the same function; its own copy is gone. The words go into the direct `SB4_*_TEX` state, or
  into the indirect table for a shader that fetches the framebuffer.
- Refused at pipeline creation (`oa5_check_pipeline`, `ocs_check_kernel`):
  - undecoded bits, or the extended format;
  - bicubic filtering;
  - min/max reduction.
- **Border colours.** The emitter writes one 0x80-byte `bcolor_entry` per sampler slot, as fd5's
  `setup_border_colors` does with an RGBA border colour and identity swizzle. That covers transparent
  black, opaque black and opaque white, for constexpr and API samplers alike.
  - Draws: VS entries first, then FS, at `TPL1_GFX_BORDER_COLOR_BASE`.
  - Dispatches: at `TPL1_CS_BORDER_COLOR_BASE`.
  - The memory size is `oa5_border_size()` (render.c) or `ocs_border_size()` (compute.c): 0x80 per
    slot, up to 32 slots per stage.
  - ClampToZero always reads transparent black.
- **LOD clamp.** `TEX_SAMP_1.MIN_LOD` / `MAX_LOD` are 12-bit ufixed (radix 8), so the emitter clamps
  to 0..4095/256. The old clamp to 16 wrapped to 0 for any mipmapped sampler with `lodMaxClamp` ≥ 16,
  which is every default one. Mesa never hits this because gallium clamps max_lod to the view's levels.
- The compare function goes to `TEX_SAMP_1.COMPARE_FUNC` (MTLCompareFunction = `adreno_compare_func`).
  AIR none and never both leave it 0.

## 6. Tests

- `check-csamp.py` (in `check.sh`) compares the driver's `TEX_SAMP_0..3` words and border entries
  (`csamp-host.c` → `ocean_a5xx_emit.c`) with an independent encoding. That encoding is
  `fd5_sampler_state_create` and `setup_border_colors` written in Python, every field packed by name
  from a5xx.xml (gen-pipe.py's `Db`). It covers:
  - every cache record;
  - 1811 synthetic words covering every field value, some outside the encoding;
  - 5 MTLSamplerDescriptors.

  The 1035 words that cannot be represented must be refused.
- `m11-check.py` scene `compute_apl_fast`: the dispatch stream, the indirect texture/sampler table
  and the 17 border entries against the Mesa transcription.
- `check-emit.py`: 1230 VS + FS pairs emit with the decoded samplers.
- mtl-probe M11 `apl_fast` (on the phone):

```
mtl-probe: M11 apl_fast: compute_apl_fast, constexpr sampler s#0 (linear, pixel, clamp to zero), group 0 rgb*4 128/64/64 (want 128/64/64), group 1 rgb*4 0/0/0 (want 0/0/0), status 4: PASS
```

  It catches these failures:
  - nearest filtering doubles group 0's r and g;
  - normalized coordinates read outside the texture;
  - clamp to edge makes group 1 non-zero.

## 7. Gaps

- On hardware (boot 92) with s#16 + k only, i.e. through the dummy sampler; the slot assignment above is
  not run yet. `TEX_SAMP_1.UNNORM_COORDS` (pixel coordinates: `asg_*`, `compute_apl_fast`) has therefore
  never been exercised on the A506 either: the next sweep (`asg_*`, now with texture coordinates in
  texels) and M11 `apl_fast` test it.
- air2ir3 does not compile `sample_compare` / `gather_compare`, so the compare samplers cannot be
  used yet; their words are emitted and checked.
- Bicubic filtering (Core Image), min/max reduction and the extended format (LOD bias) are refused.
  A5xx has no bicubic filter, so it would have to be emulated in the shader.
- The border entry uses identity swizzle. fd5 swizzles it to the texture format. For A8-style
  formats with opaque black, the alpha lands in the wrong member.
