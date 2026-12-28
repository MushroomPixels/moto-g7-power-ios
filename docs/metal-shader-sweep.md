# The CoreAnimation shader sweep (M7 at scale)

Status 2026-12-28: boot 88 **108/459 PASS** (§10: three root causes, fixed); boot 92 (sweep from 5d50ebd)
401/459 (§11); boot 96 (sweep from 2efacfe, log `device-info/logs/live-20261228-023955.txt`) **435/459 PASS,
24 FAIL, 0 HANG**. 20 of the 24 were input or reference bugs, not compiler bugs (§12). Boot 102 (sweep from
21c6d7c, log `device-info/logs/live-20261228-035635.txt`): **453/458 PASS, 5 FAIL**. One of the five was a
compiler bug (float -> half rounding, §13), two were reference precision gaps, one is a 2/255 pixel, and
`pl213` (helper lanes) is open; the rebuilt sweep (461 tests, three of them diagnostic variants) has not run
yet. The ISA-level emulator of the compiled code (`tools/oceangpu/ir3emu.py`) now also runs framebuffer fetch
and SSBO loads: it agrees with the reference on 454 tests.
M7 (docs/metal-m7-validation.md) ran 2 CoreAnimation shader pairs on the Adreno 506 and matched an
LLVM-JIT CPU reference within 1/255 (boots 83-85). The sweep does the same for every vertex/fragment
pairing the AOT shader cache (docs/metal-shader-cache.md) can draw, in one boot: **459 tests**, one file
of 10 MB. The file holds code compiled from Apple's shaders and data derived from them, so it stays in
`build/` and is never committed. The tools and this document are ours (MIT); the stream comes from the
Mesa-derived emitter `tools/metalsh/ocean_a5xx_emit.c` (MIT).

## 1. Files

| file | what |
|---|---|
| `tools/oceangpu/gen-sweep.py` | pairs the cache's shaders, makes the inputs, runs `sweepref` per pair (in parallel), checks and packs the sweep file |
| `tools/oceangpu/sweepref.cpp` | one test: the CPU reference (airref.cpp generalised) + the GPU stream (through sweep-emit.c) → one record |
| `tools/oceangpu/ir3emu.py` | runs a cached fragment shader's ir3 code on the CPU with a scene's inputs (§12): compiler vs hardware |
| `tools/oceangpu/sweep-emit.[ch]` | C glue to the emitter: buffer layout, emission, the address list |
| `tools/oceangpu/build-sweep.sh` | builds `build/oceangpu/sweep/sweepref`, runs gen-sweep.py |
| `tools/oceangpu/ogpu-sweep.c` | the phone client (freestanding, like ogpu-pipe.c), built by `tools/oceangpu/build.sh` |
| `build/oceangpu/sweep/ocean-sweep.bin` (+ `.txt` report, `work/` per-test scenes and logs) | the sweep. Not committed |

## 2. Running it

PC (inputs are read only; `OCEAN_BUILD` points at a checkout whose `build/` has them):

```
tools/metalsh/build.sh && python3 -I tools/metalsh/mkcache.py      # once: air2ir3 + the shader cache
tools/oceangpu/build-sweep.sh                                       # -> build/oceangpu/sweep/ocean-sweep.bin (+ .txt)
#   (from a worktree: OCEAN_BUILD=/path/to/main/checkout/build tools/oceangpu/build-sweep.sh)
tools/oceangpu/build.sh                                             # -> build/oceangpu/ogpu-sweep (and the others)
tools/ocean-devpayload.sh build/devpayload-sweep.img \
    build/oceangpu/ogpu-sweep build/oceangpu/sweep/ocean-sweep.bin --wait "bin/ogpu-sweep"
tools/mkboot-xnu.sh --devpayload=build/devpayload-sweep.img KERNEL build/ocean-xnu-bootNN.img   # same boot-args
```

The payload puts the client at `/private/var/ocean/dev/bin/ogpu-sweep` and the data at
`/private/var/ocean/dev/ocean-sweep.bin` (the client's default path); the image is about 11 MB. Boot with
`oceangpu=5` (or 6) and `oceanrecover=1`, so that a shader that hangs the GPU is recovered and the sweep goes
on. `--oceanmetal` and other jobs can go in the same payload; use `--run` instead of `--wait` if later jobs
must not wait for the sweep.

`gen-sweep.py` options: `--only REGEX` (fragment functions), `--mesa` (Mesa's FOUR_QUADS FS thread size and
varying mask instead of M7's, see docs/metal-shader-cache.md §5.2), `--selfcheck N`, `-j N`, `--keep`.
`ogpu-sweep [FILE] [--first N] [--count N] [--budget SECONDS] [--timeout MS] [--verbose] [--console]`:
`--verbose` adds a 32-row ASCII view (GPU | expected) for each failing test; `--console` writes to
`/dev/console` instead of stdout (the payload's jobs already have stdout there).

## 3. What a test is

**Pairing.** Every fragment entry of the cache (465: 451 pipelinelib + QuartzCore's `default.metallib`) is
paired with the cached vertex entry that writes all its varyings by Metal varying name with the same type,
preferring vertex-input shaders, the same library family, and the fewest extra outputs (the rule of the
cache doc's 463/465 stream check). Vertex entries that no pairing picked get one extra test each, with the
simplest fragment function whose varyings they write. Skipped (28): 5 sample 3D textures, 4 read
`[[point_coord]]`, 2 write textures (`inplace_copy_*`), 17 pairs of vertex-pulling path/stroke shaders whose
geometry the generic inputs do not place inside the clip volume (§7).

**Scene.** A 32 × 32 RGBA8Unorm target (pitch 128), one triangle (1.75, 1.25), (30.25, 3.75),
(4.75, 30.25) in pixels, Metal viewport (0, 0, 32, 32, 0, 1), `mvp_matrix` = pixel → NDC with power-of-two
entries (as M7), position z 0.25, w 1. Every render target the fragment function writes or reads
(`[[color(n)]]` inputs: 162 tests use framebuffer fetch) is bound; targets start filled with a hash pattern
(seeded per test and target), which is also what framebuffer fetch reads.

**Inputs**, deterministic (hash of function, field and component):
- vertex buffer (Metal buffer 30): position Float4, texcoords Float2 (crossing |tc| = 1 so circle masks have
  an edge inside the triangle; × 32, in texels, for fragment functions with a coord::pixel constexpr
  sampler), colour UChar4Normalized (`half4`) or Float4 (`float4`, the `_lpf` vertex functions; until
  §12 its bytes were the UChar4 ones), point size Float;
- every buffer argument, filled field by field from the AIR `air.struct_type_info` (nested structs, arrays,
  unions overlap): `mvp_matrix` as above, other matrices near identity, `texture_matrix`/`texmat*` (1, 1, 0, 0),
  `lod_bias` 0, a constant pointer without a dereferenceable size as far as its push range reaches when
  that is past 64 bytes (CA's `colorP` colour programs, §12), `*rect*`/`*clamp*`/`*coord*` float4 = a clamp rectangle (0.25, 0.3125, 0.75, 0.8125), `*range*`
  2-vectors (1/16, 15/16), other floats in [0.2, 0.8] (multiples of 1/256, exact in half), integers 1;
  data of vertex-pulling shaders (device buffers, `CA::OGL::*` structs) in pixel coordinates [4, 28],
  retried with narrower ranges (up to 6 input sets) when the reference rejects the geometry;
- textures: 32 × 32, smooth patterns (neighbours differ by ≤ 8/255), alternately RGBA8Unorm and BGRA8Unorm;
- API samplers alternately nearest and linear, clamp to edge; constexpr samplers as the AIR encodes them (§5).

## 4. The CPU reference (`sweepref.cpp`)

airref.cpp (M7) generalised; the AIR modules are unmodified except fast-math flags and the triple.
- Intrinsics: all of airref's, plus `pow/powr`, `exp/log`, `atan2`, `sin/cos`, `sign`, `fma`, `round`, integer
  `clamp`, `unpack_unorm4x8`, `get_width/height_texture_2d`, `read_texture_2d`, `sample_texture_2d` with texel
  offsets, all address modes, nearest and bilinear filtering and pixel coordinates; `dfdx/dfdy/fwidth`.
- Vertex stage: vertex inputs (MTLVertexFormat Float…Float4, UChar4Normalized), `vertex_id`, `instance_id`,
  constant and device buffers (bound to the scene's bytes, zero-padded to 64 KB).
- Fragment stage: perspective, no-perspective and flat varyings (provoking vertex 0, as the emitter is set),
  `[[position]]`, `[[color(n)]]` inputs, up to 4 colour outputs (only written channels compared).
- Derivatives: each 2 × 2 quad touching the triangle runs in all four lanes (helper lanes extrapolate the
  varyings); the values every derivative call sees are recorded per lane, and the quad is re-run until they
  are stable. dfdx/dfdy are coarse (ir3 emits `dsx`/`dsy` for `ddx`); the quad is also run with fine
  derivatives and pixels whose result then changes by more than the tolerance are "don't care".
- Per-pixel mask: 0 untouched (must keep the pattern exactly), 1 covered (compared within the tolerance,
  1/255 per channel), 2 don't care: centre within 1/64 px of an edge, a nearest sample within 1/64 texel of a
  texel boundary (but not exactly on it), NaN output, derivative-mode dependent, or divergent derivative calls.
  Average per test: 389 covered, 19 don't care.
- A test is skipped when a vertex leaves the clip volume (no clipper), the triangle is degenerate, fewer than
  16 pixels are comparable, or an intrinsic or argument kind has no implementation.

## 5. The stream (`sweep-emit.c`)

- `oa5_emit_restore`, `sysmem_prep`, the fb-read barrier for framebuffer fetch, `oa5_emit_draw_state`,
  `oa5_emit_draw` (3 vertices), `sysmem_fini`, with the M7 compat flags (FS TWO_QUADS, varying mask with
  position: the state validated on hardware). Blending off, write mask RGBA, provoking vertex first.
- Everything is in one GPU buffer: IB (0x0, up to 32 KB), VS and FS code, scratch, vertex buffer, buffers
  (256-aligned; an index bound to identical bytes in both stages shares memory, since SSBO state is shared),
  textures (4 KB-aligned, Mesa's fd5 linear layout: pitch aligned to 64 texels = 256 bytes; `gen-sweep.py
  --tex-pitch-align B` overrides, §10), indirect descriptor tables (216 tests use `.s2en`), border
  colours, then the render targets. Average 55 KB, IB 714 dwords (max 858).
- Addresses: the emitter writes descriptor-table addresses as absolute values and lists only IB
  relocations. sweep-emit emits twice, with the buffer at GPU address 0 and at 0x123400000; every dword that
  differs must be either an emitter relocation (checked against the probe value) or a low/high address pair
  inside a descriptor table, which becomes a relocation. Anything else is an error.
- Constexpr samplers: the AIR i64 is decoded as bits 0-8 s/t/r address (MSL order clamp_to_zero, clamp_to_edge,
  repeat, mirrored_repeat, clamp_to_border), 9-10 mag, 11-12 min, 13-14 mip filter, 15 pixel coordinates,
  19-22 anisotropy 1, high word 0x807bff00 (lod 0 … 65504). Inferred from the 7 values CA uses (the dither
  texture is the only repeat one; `asg_75` offsets by half texels: pixel coordinates); unknown bits reject.
- **Finding, vertex id:** air2ir3 loads `[[vertex_id]]` as `SYSTEM_VALUE_VERTEX_ID` (slot 9) but
  `ocean_a5xx_emit.c` (like fd5 after Mesa's NIR lowering) only looks for `VERTEX_ID_ZERO_BASE` (12), so
  `VFD_CONTROL_1.REGID4VTX` stays unset for the 26 vertex-pulling VS entries. sweep-emit relabels slot 9 as 12
  in a private copy of the cache (the sweep draws from vertex 0, where both are equal; 13 tests). The emitter,
  or air2ir3, should do this for real. (Fixed since: air2ir3 compiles `[[vertex_id]]` as
  `VERTEX_ID_ZERO_BASE` + the vtxid_base driver param, which the emitter loads per draw, and the emitter
  also accepts slot 9; docs/metal-shader-cache.md §3. The relabelling is now a no-op.)

## 6. File format (version 1, little endian)

Header (64 bytes): `u32 magic 0x5057534f 'OSWP', version 1, ntests, header_size 64, index_off, file_size,
W, H; char ident[32]` (build date and git revision). Index at `index_off`: `ntests × {u32 off, u32 size}`.
Records are 64-aligned, in order of risk (plain shaders first; framebuffer fetch, branches, `ldc`, vertex
pulling last), so a hang late in the run costs little.

Record (offsets relative to the record):

| off | field |
|---|---|
| 0 | u32 magic 0x5457534f 'OSWT', u32 size, u32 flags, u32 tolerance |
| 16 | char name[96] (`fs<vs`, e.g. `pl070:fixed_frag_lph_cph<pl005:fixed_vert_lph_spc`) |
| 112 | u32 buf_size (ALLOC), ib_off, ib_ndw, timeout_ms, nchunks, chunks_off, nrelocs, relocs_off, nrt, W, H, pitch |
| 160 | 4 × {u32 rt_off (in the GPU buffer), chanmask, expect_off, pattern seed} |
| 224 | u32 mask_off, covered, dontcare, distinct colours in color(0) |

Chunks `{u32 dst, len, src, kind}` build the buffer image in order: kind 0 copies `len` bytes from the record
at `src`, 1 fills with the pattern (`pattern(i, seed)` per dword, the same xorshift-multiply hash in
sweepref.cpp and ogpu-sweep.c), 2 fills with the value `src`. Relocations `{u32 at, offset, hi, orv}`: the
dword at byte `at` becomes `(hi ? (gpu + offset) >> 32 : (u32)(gpu + offset)) | orv`. Expected images are
`W × H` u32 per target (R in the low byte), the mask `W × H` bytes. Flags: 1 fbfetch, 2 deriv, 4 vs_ssbo,
8 linear, 16 transcendental, 32 flat, 64 branch, 128 ldc, 256 indirect (`.s2en`), 512 mrt, 1024 kill,
2048 vertex_id.

## 7. Offline checks and numbers

- `gen-sweep.py`: 465 fragment + 46 vertex entries → **459 tests** (444 fragment pairings + 15 for vertex
  functions no pairing used), 29 distinct vertex entries; 28 skipped, 0 errors; 3.8–7 s with `-j 16`.
  Features: fbfetch 162, indirect textures 216, linear filtering 176, derivatives 76, transcendentals 85,
  branches 34, `ldc` 28, MRT 21, vertex pulling 13 (10 with VS SSBOs), flat 7, kill 0.
- Every stream decoded again with gen-pipe.py's a5xx.xml-checked decoder (packet parity, every register
  named): 459/459. The two emissions per test agree everywhere except the listed addresses.
- The reference against itself: 8 tests re-run, records bit-identical.
- `pl070<pl005` and `pl004<pl003` are the M7 pairs (`tex`, `grad`) in the new scene: the grad stream has
  M7's 618 dwords / 18 relocations.
- A host build of ogpu-sweep.c against a fake `/dev/oceangpu` (scratch, not in the tree) that "renders" the
  expected images: 459/459 PASS, 0 relocation mismatches; with ±1 errors injected: PASS with off-by-1
  counts; with +3, a changed untouched pixel and a failed SUBMIT: FAIL / extra / HANG lines, the summary,
  the per-feature table and the ASCII view as below.
- 28 tests have a constant colour(0) (e.g. `attachment_clear`, gradient fills whose `t` clamps, fwidth
  masks fully inside): they still check compilation, state and coverage, but not much arithmetic.

## 8. Expected output (USB console)

```
ogpu-sweep: started (CoreAnimation shader sweep via air2ir3)
ogpu-sweep: /private/var/ocean/dev/ocean-sweep.bin: 459 tests, 10114304 bytes, built 2026-12-28 <rev>
ogpu-sweep: INFO 0x0 chip 0x5000600 ready 0x1
ogpu-sweep: 0/459 PASS qc:downsample_4_frag_lpf<qc:asg_vert_lpf cov 329 exact 329 off 0 bad 0 miss 0 extra 0 max 0 flags 0x0 ms 3
...
ogpu-sweep: 17/459 FAIL <name> cov 408 exact 300 off 20 bad 88 miss 0 extra 0 max 37 flags 0x8 ms 3
ogpu-sweep:   first mismatch rt 0 x 8 y 6 expected 0xff173e4e got 0xff173e80
ogpu-sweep: 230/459 HANG <name> submit -60 rbbm 0x... flags 0x101 ms 1100
...
ogpu-sweep: summary: 459 run, P PASS, F FAIL, H HANG, 0 ERROR, S s
ogpu-sweep: max error per test: 0:a 1:b 2:c 3:d 4-7:e 8-15:f 16-63:g 64+:h
ogpu-sweep: failed/run by feature: fbfetch x/162 deriv x/76 vs_ssbo x/10 linear x/176 transc x/85 flat x/7 branch x/34 ldc x/28 indirect x/216 mrt x/21 kill 0/0 vertex_id x/13
ogpu-sweep: all shaders match the CPU reference        (or: done (not all PASS))
```

`cov` counts compared pixels over all targets, `off` those within the tolerance but not exact, `bad` value
mismatches, `miss` covered pixels the GPU left at the pattern, `extra` untouched pixels it changed. Time: per
test an ALLOC, one WRITE of ~55 KB, a SUBMIT, 32 row READs per target and a FREE, a few ms; the whole sweep
should take well under a minute without hangs. A hang costs the submit's 1 s limit plus the recovery. The
client stops after `--budget` (900 s), 8 hangs in a row, or when the GPU is not ready 10 s after a test.

How to read it: compare the per-feature table first. All `fbfetch` or `indirect` failing points at the
descriptor tables / fb-read path (first exercised here); `vertex_id`/`vs_ssbo` at the VS SSBO state and the
REGID4VTX relabel; `linear` alone at filtering precision (the reference is exact bilinear, the hardware uses
fixed-point weights); `transc` with max error 2–3 at the GPU's approximations. Failures spread over plain
shaders (`flags 0x0`) are compiler bugs, which is what the sweep is for.

## 9. Gaps and risks

- Nothing has run on hardware. The emitter state beyond M7 (MRT, fb fetch, descriptor tables, `ldc` UBOs,
  VS SSBOs, flat varyings with provoking vertex first, BGRA textures, linear samplers, constexpr samplers) is
  checked only for well-formedness and consistency.
- Tolerance is 1/255 everywhere. Linear filtering and transcendental functions may legitimately need 2–3;
  the max-error histogram will show it. Coarse vs fine derivative semantics of `dsx` are assumed.
- The constexpr sampler decoding is inferred, not documented.
- Not covered: 3D textures (LUT shaders), point sprites, writable textures, tile shaders and compute, the
  QuartzCore uber shaders with function constants (`fixed_*_lp*`, 6 modules), and 17 path/stroke
  vertex-pulling pairs (the generic inputs give no triangle inside the clip volume; they need CA's real path
  data layout). 28 tests produce one colour.
- Function-constant variants: a cache built with mkcache.py's CA sets (`--ca-set all`, the default now,
  821 specialised entries, docs/metal-ca-variants.md) still works as input, but only its unspecialised
  entries are swept (gen-sweep.py counts the others). Sweeping the variants needs the reference to
  specialise the AIR's function constants the way air2ir3 `-fc` does. The numbers above are from a
  `--ca-set none`-equivalent cache (514 entries).
- One triangle of a 32 × 32 target per shader: no blending, depth, MSAA, instancing or indexed draws.
- The emitter vertex-id mismatch (§5) is worked around here only.

## 10. Boot 88: the first hardware run and its root causes

108 PASS, 351 FAIL, 0 HANG, 0 ERROR; coverage right everywhere (miss 0, extra 0), values wrong.
Every FAIL line was joined with its scene (textures, samplers, render targets) and shader
(`cache-work/*.asm`, AIR): without textures, derivatives or framebuffer fetch 28/28 passed; with a texture
307/327 failed; with derivatives 69/76; framebuffer fetch alone 3 of 74 failed (all three read two
render targets). The reference was then re-run with each suspected hardware behaviour emulated, and the
GPU's first-mismatch pixel compared with it.

1. **Texture pitch vs `TEX_CONST_2.PITCHALIGN`** (≈ 300 tests). The emitter writes PITCHALIGN = cpp_shift
   (2 for RGBA8: rows aligned to 256 bytes, Mesa's fd5 layout); sweep-emit laid textures out with a
   128-byte pitch. The TP then walks rows 256 bytes apart: texel (x, y) comes from (x, 2y), and the
   lower half of the texture from whatever follows it. With that emulated in the reference, 251 of the
   351 first-mismatch pixels match the GPU exactly (0 or ±1), including the M7 pair `pl070<pl005`
   (M7 used pitch 256 and passed). The gradient-LUT shaders that passed sample row 0 only.
   Fix: sweep-emit uses Mesa's layout (64-texel rows); `ocean_a5xx_emit.c` `tex_words` now derives
   PITCHALIGN from the pitch (cpp_shift when the pitch is 64-texel aligned, else 0 = 64 bytes, as the
   fb-read descriptor, which works with pitch 128 on hardware) and fails on a pitch that is not a multiple of
   64 bytes. This matters to the driver: IOSurface planes keep their own bytesPerRow (surface.c).
   `--tex-pitch-align 64` builds a sweep with 128-byte texture rows to check the PITCHALIGN 0 path.
2. **No helper pixels: `need_pixlod` never set** (derivative tests, ≈ 70). air2ir3 never ran
   `nir_shader_gather_info`, so `info.fs.needs_coarse_quad_helper_invocations` stayed false, ir3 left
   `need_pixlod` 0 and the emitter `SP_FS_CTRL_REG0.PIXLODENABLE` 0 for all 1419 compiled entries. The
   failing pixels were the triangle's edge quads (exact ~300–400 of 408, results saturated where the
   reference is 0 or 1); fwidth scale, fine/coarse and dx/dy swaps in the reference do not change them.
   Fix: air2ir3 gathers info on a clone and copies the two quad-helper bits (code is bit-identical; only
   the flag changes: 1071 of the 1419 compiled functions, every fragment function that samples with
   implicit LOD or takes a derivative, now have NEED_PIXLOD). gen-pipe.py (M7, and so check.sh's M8
   stream check) takes PIXLODENABLE from the reflection's `need_pixlod` too: after rebuilding air2ir3,
   re-run `tools/oceangpu/build-m7.sh` (or `tools/oceangpu/build.sh`) so `build/oceangpu/m7/sh/*.json`
   carry it; the `.bin` files do not change. M7's `tex` stream gains PIXLODENABLE (0x50826 → 0x150826).
3. **Two `[[color(n)]]` inputs** (6 tests, exact 0–40). air2ir3 kept the slot of the *last* render-target
   argument in `fb_fetch_tex` (29 for `color(0), color(1)`), and the emitter sized the indirect texture
   table with it: slot 30 (`color(0)`) lay past the table, in the sampler words. Fix: air2ir3 keeps the
   highest slot; the emitter also counts every `RENDER_TARGET_IN` binding (old caches).

Not explained offline (check on the next run): the six `asg*` tests (constexpr sampler 0x807bff0000088049:
nearest, clamp, bit 15 read as pixel coordinates) do not match the pitch emulation; if they still fail, the
bit-15 decoding (§5) is the suspect. `--verbose` on them shows the image.
The single-texture tests whose samples reach the lower half of a texture (luma_boost, alpha_threshold,
home_affordance, edr_scale) did not match the emulation either, but there the emulated "memory after the
texture" is zeros while the GPU read the descriptor table: no conclusion.
Linear filtering and transcendental maxima of 2 (pl386, 1 test) are within what fixed-point weights and
the GPU's approximations give; the tolerance stays 1/255 until the new run shows the histogram.

The cache (`build/metalsh/ocean-shaders.cache`) must be rebuilt (tools/metalsh/build.sh, mkcache.py) for
fixes 2 and 3 to reach the driver as well; fix 1 and the emitter half of 3 need only a rebuild of the
emitter's users. `tools/oceanmetal/compute_emit.c` has its own copy of the PITCHALIGN = cpp_shift rule
(Mesa-layout textures only, so harmless today).

## 11. Boot 92: 401/459, and the remaining root causes

58 FAIL, 0 HANG. Max error histogram: 0:106 1:295 2:7 3:2 4-7:4 8-15:1 16-63:15 64+:29. The method is
the one from §10. For every FAIL the reference was re-run with a suspected hardware behaviour emulated
(`SWEEPREF_EMU`, see the head of sweepref.cpp). Its value at the logged first-mismatch pixel was then
compared with the GPU's (`SWEEPREF_PIX`; `SWEEPREF_TRACE` prints that pixel's samples).

1. **Constexpr samplers at s#16 + k read sampler slot k** (37 tests, and mtl-probe M11 `apl_fast`).
   - Every test with a constexpr sampler failed, except one group: `asg_*`, `alpha_threshold_*`,
     `luma_boost_*`, `variable_blur_downsample_*` and the dithered `fixed_frag_*` uber variants.
   - The uber-variant failures looked like linear-filtering precision: 36 of 76 "linear + indirect"
     tests failed, against 2 of 100 linear tests without constexpr samplers.
   - Emulation `s16wrap`: constexpr sampler k uses the API sampler bound at slot k. When none is bound,
     it uses fd5's all-zero dummy (nearest, repeat, normalized).
   - With it, the GPU's first-mismatch pixel matches exactly (difference 0) in all 37 tests.
   - That includes the pixel-coordinate `asg_*`, so this, not `UNNORM_COORDS`, was the asg failure.
   - It also includes the dither shaders. With a linear API sampler at slot 0, the fragcoord / 32
     dither lookups land on texel corners and average four texels.
   - `apl_fast` (s#16 → slot 0, the dummy) returned 0/0/0. The dummy repeats with normalized
     coordinates, so the taps at 16x+1+2i all read texel (0, 0).
   - The A5xx has 16 sampler slots. The s2en sampler index evidently keeps only 4 bits.

   Fix:
   - air2ir3 gives each constexpr sampler the lowest slot below 16 that no `[[sampler(n)]]` argument
     uses, and refuses the shader when none is left. ir3 then uses the direct `sam ... s#N, t#M` forms.
   - The emitter takes the slot from the cache record and refuses records at s#16 and up (old caches).
   - sweep-emit.c, m11-check.py and the docs follow.
   - 167 compiled functions change, all with constexpr samplers. The sweep's indirect-table tests drop
     from 216 to 159 (fb fetch only).
2. **hexp2 returns its operand** (5 tests: the `pl038/041/063/140/108` uber variants).
   - The GPU wrote RGB 0, or alpha in every channel.
   - These are the only cached shaders with ir3's half-precision `hlog2`/`hexp2`, from a 16-bit `powr`.
   - Emulation `hexp2m=2` (exp2(x) = x, exact log2) matches pl108's pixel exactly. For the other four it
     gives NaN, which is written as 0, as the GPU did.
   - `hexp2m=1` (returns 0) matches four but not pl108. The `hlog2m` variants match none.

   Fix:
   - air2ir3 runs a 16-bit `fexp2` at 32 bits: nir_lower_bit_size, after ir3_finalize_nir (which lowers
     fpow). `hlog2` stays, since it matched.
   - 20 compiled functions change, all with hexp2.
   - `hrsq` (cat4 opc 9) is not used by the cache and is untested.
3. **Precision, not bugs** (single pixels: `pl286/386/395/405`, `narrow_blur_19`, part of `edr_scale_lph`).
   - Two kinds:
     - half-precision blend formulas that divide by (alpha - colour);
     - interpolated texture coordinates that land exactly on a texel boundary. `narrow_blur_19` sits at
       5.0 texels: the GPU took the lower texel, and emulation `nearbias=-1e-5` matches.
   - The reference now runs every quad twice more. Every division result, transcendental result and
     interpolated varying is scaled by 1 ± one ulp (half 2^-10, float 2^-20).
   - A pixel whose result then moves by more than the tolerance is "don't care" (`precision` in the log).
   - 22 tests lose 203 of 176 914 pixels. `apply_apl_dimming_lpf` (87) and `edr_scale_lph` (57) lose the
     most.
   - A coordinate exactly on a boundary that is computed exactly (fragcoord dithers) stays compared:
     those tests passed.
4. **Inputs**: `asg_*` sample with pixel coordinates but got texcoords in [0, 1.25], so most taps clamped
   to the edge texel. gen-sweep.py now scales the vertex texcoords by 32 when the fragment function has a
   coord::pixel constexpr sampler. Each test now has 145-257 distinct colours.

**Tolerance decision: 1/255 everywhere, unchanged.**
- Every failure group that looked like precision (linear filtering, `_lph` half precision, maxima 2-6)
  turned out to be cause 1 or 2.
- None of these emulations moved the logged pixels towards the GPU's values:
  - 8-, 6- and 4-bit bilinear weights (`linq`);
  - 8-bit sub-texel coordinates (`subtex`);
  - division as rcp + mul (`rcpdiv`);
  - fixed-point fb-fetch conversion (`fbq`).
- So there is no evidence for a filtering or fp16 tolerance. Ill-conditioned pixels are excluded one by
  one instead (cause 3).

**Not explained offline** (16 tests; the next run with `--verbose` shows their images):
- `pl213` (derivatives only): at the edge pixel (2, 1) the GPU's value is exactly half the expected one.
- `radial_complex_shading_*` and `variable_blur_frag_*`: branches over uniform conditions whose targets
  carry no `(jp)`. variable_blur also has three constexpr samplers.
- `home_affordance_base_*`, `apply_apl_dimming_*`, `edr_scale_lpf`.
- `conic_shading_frag_lph`: all 816 pixels are off, by up to 8.
- `pl145`, `pl250`, `pl406`: one to three pixels, off by 2-4.

Some of these may change with fix 1, since they also ran with the wrong samplers.

Expected next run: about 443/459 (the 16 above may stay), and M11 `apl_fast` PASS. Quick check of the
fixed groups and the open ones (37 tests, indices of the rebuilt file):

```
ogpu-sweep --tests 0,4,5,6,7,8,9,10,11,12,23,24,29,45,71,91,149,162,245,246,271,277,281,282,285,319,349,377,386,424,432,435,436,437,438,443,445 --verbose
```

What the indices are:
- fixed groups: asg 7-12, alpha_threshold 0 and 4, dither uber variants 71/149/162/245, luma_boost 285,
  downsample 45, hexp2 432/435/436, precision 29/377/386;
- the open ones;
- display_overdrive 277 and the M7 pair 91.

The full run stays `bin/ogpu-sweep`.

The driver cache must be rebuilt for fixes 1 and 2 to reach OceanMetal (`tools/oceanmetal/mkcache-m11.sh`,
or tools/metalsh/build.sh + mkcache.py). M7's four `.bin` files are unchanged.

## 12. Boot 96: 435/459, and why the rest were not compiler bugs

24 FAIL, 0 HANG (sweep from 2efacfe). Max error histogram: 0:112 1:323 2:1 3:1 4-7:2 8-15:1 16-63:8 64+:11.
Failed/run: fbfetch 4/162, deriv 2/76, linear 14/176, transc 13/85, branch 10/16, ldc 3/5, indirect 4/159,
mrt 3/21. The branch column looked like a compiler lead ((jp), uniform branches); it was not.

**New tool: `tools/oceangpu/ir3emu.py`.** It runs the compiled ir3 code from `cache-work/*.asm` on the CPU
for 2×2 quads, as the instruction set is documented:
- quads run in lockstep (min-PC), with dsx/dsy and helper lanes;
- varyings at each pixel come from sweepref (`SWEEPREF_DUMPIN`);
- constants are rebuilt from the UBO pushes and immediates;
- textures and samplers come from the scene;
- half-precision const reads (`hcN`) convert the float32 constant.

Without a pixel it compares every covered pixel with the record. On the rebuilt sweep, 297 tests run
(the rest use fb fetch, SSBOs or texel offsets, which are not emulated) and all 297 agree with the
reference. So the compiled code computes what the AIR does. For a FAIL, "emu = GPU != reference" means
the reference or the inputs are wrong; "emu = reference != GPU" means the hardware differs from the
documented ISA. Old scenes were rebuilt with the 2efacfe gen-sweep.py to compare with the phone's values.

Root causes (`ir3emu` and the fixed reference both reproduce the logged GPU pixel unless noted):

1. **Undefined vertex output** (apply_apl_dimming ×2, home_affordance_base ×2, conic_shading_lph,
   radial_complex_shading ×2, edr_scale_lpf).
   - `std_vert0_lp*` declares `texcoord0_0` but never writes it: the AIR returns `undef` there.
   - ir3 writes 0. The JIT reference read whatever the stack held (0.156 at pixel (2, 1)).
   - A search over the sampled (u, v) found the GPU sampled u ≈ 0, which led to this.
   - Fix, gen-sweep.py: a vertex function only pairs for the varyings its return value really inserts
     (`vs_written`). 26 tests now pair with `std_vert1_lp*`.
   - Fix, sweepref: undef aggregate bases are zero, as in ir3.
2. **Float colour bytes** (the same `_lpf` tests).
   - For a `float4` colour attribute, gen-sweep wrote the four UChar4 bytes: a float of about -9e37.
   - The GPU's fp32 interpolation and arithmetic on that differ from the reference (overflow).
   - Fix: Float colours are written as floats (COL / 255).
3. **`colorP` arrays of 16 bytes** (pl038, pl041, pl063, pl108, pl140; "hexp2" in §11).
   - CA's colour programs index up to 21 `half4` (192 bytes pushed) of a `half4 *colorP`, but the sweep
     bound `type_size` (8) bytes. The rest was zero on both sides.
   - So the transfer function was powr(0, 0): 1 in the reference (LLVM pow), NaN on the GPU (exp2(0 × -inf)).
   - §11's `hexp2m=2` match was this coincidence. The air2ir3 change that runs 16-bit fexp2 at 32 bits
     stays: it is harmless, but it was not shown to be needed.
   - Fix, gen-sweep.py: a constant pointer without a dereferenceable size is filled as far as its
     push range reaches when that is past 64 bytes (23 records change, 18 of them passing colorP tests).
   - Fix, sweepref: `powr` follows IEEE powr (NaN for x < 0 and for powr(0, 0)).
4. **`bool(float)` in the reference** (variable_blur_frag ×3).
   - `air.convert.u.i1.f.f32` was an FPToUI to i1, so 0.316 became false (truncation).
   - MSL, like air2ir3's `cmps.f.ne`, gives true. The GPU took the unpremultiply path; the reference did not.
   - Fix: conversions to bool are `x != 0`.
   - The emulator matched the GPU's pixel exactly (0xffad1f14, 0xff92160d, 0xfff41c00) before the fix.
5. **Bilinear results next to a threshold** (alpha_threshold ×3, pl145).
   - At the logged pixel of alpha_threshold_lpf a bilinear alpha is 151.449/255 against a threshold
     of 151.406/255: 0.04 of an 8-bit step.
   - The TP's fixed-point weights flipped the compare.
   - Fix: the precision runs also move every bilinear result by ±1/512. A pixel whose output then moves by more than
     the tolerance is "don't care". The rebuilt sweep compares 191 fewer pixels, and
     `alpha_threshold_lpf<downsample_blur_vert_lpf` is skipped (14 comparable pixels): **458 tests**.
   - An emulated late read of texture sources after `(ss)` happened to reproduce alpha_threshold_lph
     too (one flipped compare either way). 277 cached functions overwrite a sam source after only `(ss)`
     and they pass, so that is not taken as evidence. No compiler change.

Open (4 tests):
- `pl213`, deriv: (2, 1) is half the expected value (each channel ×0.5), so one AA factor clamps to 0.5:
  fwidth infinite or 1 - |x| = 0 in the GPU's helper lanes. The quad holds the triangle's first vertex
  (1.75, 1.25), and two of its lanes are helpers beyond two edges. The emulator, with the reference's
  extrapolated helper varyings, gives the expected value. So it is hardware helper-lane interpolation at a
  vertex. Not modelled.
- `asg_frag_lpf`, 1 pixel off by 5: a nearest tap in pixel coordinates 0.026 texel from a boundary (the
  "ambiguous" window is 1/64).
- `pl250`, `pl406`, 1 pixel each off by 2-4 (fb fetch, not emulated).

The compiler, the emitter, the cache, the corpus and M7's .bin files are unchanged by this round. Expected
next run: 454/458 (the 4 open ones may stay). Quick run of the changed and open tests plus controls (M7 pair 90,
colorP float4 104/128, std_vert0 axial 266), indices of the rebuilt file:

```
ogpu-sweep --tests 0,1,3,4,5,10,22,23,245,270,280,318,348,423,431,432,433,434,435,436,437,442,443,444,90,104,128,266 --verbose
```

Root-causing with the emulator: `ir3emu.py SCENE X,Y` prints the emulated pixel next to the record's.
`--emu latetex[=ss|=cN|=onlyK]` reads texture sources late, `--emu nojp` parks lanes at a branch
target without `(jp)`, `--emu hlog2=0|op`, and `--trace` prints the executed instructions.

## 13. Boot 102: 453/458, a float -> half rounding bug, and helper lanes

5 FAIL, 0 HANG (sweep from 21c6d7c). `ir3emu.py` now emulates framebuffer fetch (`isam.s2en` at the
`[[color(n)]]` slot 30 - n reads the target's init pattern), `ldgb` from SSBOs and the cat1 round mode, so
all five could be run on the compiled code.

1. **`edr_scale_lpf`: float -> half conversions round toward zero** (38 pixels, up to 177/255). Compiler bug.
   - The shader indexes CA's two gamma LUTs (2 × 32768 halves, an SSBO) with
     `as_type<ushort>(half(x)) >> 1`. The index is the half's bit pattern, so one ulp picks the next entry.
   - ir3 emits a plain `f2f16` as `cov.f32f16` with round mode 0 (Mesa's `ROUND_ZERO`). `ir3_cf` folds such a
     cov into the ALU instruction that makes the float: here `mul.f hr0.z, r1.w, c0.x`, a full-precision mul
     with a half destination. It folds only round-mode-0 covs, which agrees with the hardware rounding the
     folded conversion toward zero.
   - Evidence: `ir3emu --emu f16rtz=fold` (round toward zero for a full-precision op writing a half
     register) gives the phone's first mismatch exactly: (6, 3) = 0x1fa4ffc0 for 0x1fffffff, max 177 (phone
     177), 35 bad (phone 38). Without it the emulator gives the reference's value. `SWEEPREF_EMU=f16rtz`
     (all float -> half conversions toward zero) also gives 0x1fa4ffc0 at (6, 3).
   - Metal rounds conversions to nearest even. Fix in air2ir3: a conversion to half (`air.convert`, `fptrunc`,
     `[su]itofp`) whose result reaches a bitcast to an integer or a store is `f2f16_rtne`. That is
     `cov.f32f16 (even)`, which `ir3_cf` does not fold. `half_bits_observed()` in air2ir3.cpp has the rule.
   - The other conversions keep the folded form. There one half ulp does not show in a colour. Rounding all
     of them was measured: 457 compiled functions change and the cache gains 1800 issue slots. UI shaders
     also lose occupancy: the rounded-corner mask needs one half register more, 1024 -> 640 fibres.
   - With the rule, 12 compiled functions change, +166 issue slots over the cache:
     - `edr_scale_lpf`, `harmony_lpf`, `p3_clamp_lpf`, `alpha_linear_premultiply_lpf`;
     - `display_overdrive_{linearize,srgb_sampler}_lpf`, `sum_apl_and_compute_dimming_factor`;
     - the generic `fixed_frag_lph_cpf` (pipelinelib 001/002 and three CA variants of it).
   - Corpus unchanged at QuartzCore 137/141 and pipelinelib 451/451. The four M7 `.bin` files are
     unchanged, and so are `check-emit.py` (M7 grad/tex identical) and `tools/oceanmetal/check.sh`.
   - The new code under every rounding model (`f16rtz=fold|cov|all`) gives the reference's image.
     `(even)` on A5xx is Mesa's encoding (isaspec cat1 `ROUND`) but has not run on hardware yet: test 283.
   - The reference models the rest: in its precision runs the conversions air2ir3 leaves folded move by one
     half ulp (`f16_conversion_rtz`). 194 of 176 269 compared pixels become don't care, most of them in
     AA-edge uber variants: pl185 31, pl260 42, pl359 25, pl213 12.
   - With `f16rtz=fold`, the emulator agrees with the reference on all 454 tests it runs, as it does without.
2. **`asg_frag_lpf`, 1 pixel off by 5: a floor at an exact half texel.** Reference gap.
   - The shader snaps its centre tap with `floor(tc - 0.5) + 0.5` (then `mix`). At (11, 4) the interpolated
     tc is exactly (15.5, 6.5), so both floors sit on an integer.
   - `ir3emu --emu varoff=1:-0.001` (v a little below 6.5, u at or above 15.5) gives the phone's 0xe79b5b87
     exactly. u below 15.5 gives 0xdca26188. So the GPU's interpolation put v below and u above.
   - The precision runs scaled every varying component the same way, so they never tried that mix.
   - Fix, sweepref: two more precision runs move the odd components of each varying the other way
     (`g_var_alt`). The pixel is now don't care.
3. **`pl250`, 1 pixel off by 4: a half dot product at a nearest texel boundary.** Reference gap.
   - The shader computes a half luminance `dot(rgb, (0.2125, 0.7154, 0.0721))` and samples a LUT with it
     (nearest). At (3, 7) the coordinate lands 0.0156 texel from a boundary, which is one half ulp
     × 32 texels. The ambiguity window is 1/64.
   - The compiled code sums in another order (g, b, r with `mad.f16`). The emulator reproduces the phone's
     0x99c8dacf exactly, so this is not a hardware difference.
   - `ir3emu --emu fbrtz` (fb fetch to half toward zero) does not match. So the unorm8 -> half fetch rounds
     to nearest.
   - Fix, sweepref: the precision runs also move half `dot` results by one ulp. Not `fma` or `mix`:
     `downsample_8` chains 16 of them, and an ulp on each adds up past the tolerance (that test lost every
     pixel when they were included). pl250 now compares 387 pixels instead of 401.
4. **`pl406`, 1 pixel off by 2 (G channel): open, precision.**
   - The pixel sits in an fb-fetch blend with half divisions and a squared luminance term.
   - The emulator gives 0xb76b9e3e (B +1, within the tolerance). The phone gives 0xb76a9c3e and the
     reference 0xb76a9e3e.
   - None of these models moves G: `f16rtz`, `fbrtz`, half constants rounded (`hcround=rne|rtz`),
     `SWEEPREF_EMU=varulp=±64` (divisions, transcendentals and varyings off by 64 ulp), `rcpdiv`.
   - `fbq` with 8-11 bits moves G by one. Not enough to decide. Left as is: one pixel, 2/255.
5. **`pl213`, derivatives at the quad holding vertex 0 (29 pixels, max 126): open, hardware helper lanes.**
   - At (2, 1) every channel is half the expected value. Max 126 ≈ 252 / 2 means every bad pixel has one of
     the two AA factors `sat((1 - |t|) / max(fwidth(t), eps) + 0.5)` at exactly 0.5. That needs
     `fwidth` of one texcoord component to be in the hundreds or more, not 0.04.
   - In the quad (2, 0)-(3, 1), lanes 0 and 1 are helpers. With the reference's extrapolated helper values
     the compiled code gives the expected value.
   - `ir3emu --emu helper=big,helperloc=1` (a huge value in one texcoord component of the helper lanes)
     gives 0x7e102075 at (2, 1), the phone's 0x7f102075 within one step. The bad-pixel count depends on which
     helper lanes carry it: all helpers 39, lanes 0+1 16, lane 0 11 (of 395 compared now).
   - A huge value in *both* components would quarter (2, 1), and would also break `pl263` (47 pixels), which
     passes on the phone. One component does not break pl263. So the phone fits one bad component.
   - So the hardware's helper lanes feed `dsx`/`dsy` with values that are not the extrapolated varyings, at
     least at this vertex quad. The value has been the same in boots 92, 96 and 102.
   - Why only pl213:
     - Its AA term uses TC0, which crosses |t| = 1. Its AA band is where fwidth matters.
     - The other half-precision derivative tests (pl201-210, pl372, pl420) differentiate TC1 with |t| ≤ 0.875.
       Their AA factor saturates for any fwidth below 0.25, so wrong helper values do not show there.
       `pl263` (TC0 and TC1) writes a single colour.
   - The register setup matches Mesa's fd5: `SP_FS_CTRL_REG0.PIXLODENABLE` (from `need_pixlod`, §10) and
     the IJ / `GRAS_CNTL` / `RB_RENDER_CONTROL0` bits, and dsx/dsy are coarse as in ir3.
   - a5xx.xml documents bit 17 of the same register, `LODPIXMASK`: "Enable ALL helper invocations in a
     quad. Necessary for fine derivatives and quad subgroup ops. Set by the blob for fine derivatives." Mesa
     never sets it. With PIXLODENABLE alone the hardware may run fewer helpers than ir3's coarse dsx/dsy
     read.
   - Diagnostic variants for the next run (gen-sweep.py `DIAG`, scene line `diag MESA COMPAT`, emitter flag
     `OA5_COMPAT_FS_LODPIXMASK`, used only there):
     - 246 `+lodpix`: LODPIXMASK set;
     - 247 `+mesa`: Mesa's FOUR_QUADS FS threads, as the driver runs it;
     - 248 `+mesa+lodpix`: both.
   - If 246/248 pass, the driver should set LODPIXMASK for every FS whose code has dsx/dsy. That is a small
     cost, since those quads already run helpers. `--verbose` on 245 shows where the 29 pixels are.
   - UI impact until then: anti-aliased edges computed with `fwidth` (CA's uber AA variants) can be wrong in
     quads at triangle vertices and edges whose helper lanes are affected.

The driver cache must be rebuilt for fix 1 to reach OceanMetal: tools/metalsh/build.sh, then
`mkcache.py --variants build/metalsh/misses.variants`. The sweep must be rebuilt for the reference fixes and
the variants (`tools/oceangpu/build-sweep.sh`: 461 tests, 0 errors, 461 streams decode, self-check 8/8).
Expected next run: 459-460/461. `pl406` may stay, and so may `pl213` without LODPIXMASK. Quick run, indices of
the rebuilt file:

```
ogpu-sweep --tests 10,245,246,247,248,239,283,284,285,351,426,441,443,279,281,4,90 --verbose
```

What the indices are: asg_frag_lpf 10; pl213 245 and its variants 246-248; pl201 239 (control: the same
helper lanes, insensitive data); the shaders whose code changed: edr_scale_lpf 283, harmony_lpf 285,
alpha_linear_premultiply_lpf 441, p3_clamp_lpf 443, display_overdrive 279/281; edr_scale_lph 284; pl250 351;
pl406 426; apply_apl_dimming_lpf 4; the M7 pair 90.

New tool options: `ir3emu.py --emu` gains `f16rtz=fold|cov|all` (with `+` to combine), `fbrtz`,
`hcround=rne|rtz`, `helper=big|inf|nan|zero|VALUE` with `helperlanes=MASK` and `helperloc=MASK`, and
`varoff=LOC:D`. `SWEEPREF_EMU` gains `f16rtz` and `varulp=U`.
