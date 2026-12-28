# CoreAnimation shader performance on the A506 (air2ir3 + shader cache)

Status 2026-12-28: measured and changed offline on the PC. **Nothing has run on the phone.** Update: the
driver-side changes of §4 and §5 are applied (FOUR_QUADS, zero-filled / clamped pushes) and mkcache
compiles with `-ubo-speculate-all` by default (§7). Numbers
come from air2ir3's disassembly of Apple's shaders, so per-shader dumps stay in `build/`. This file has
counts only.

Related: `docs/metal-shader-path.md` (air2ir3), `docs/metal-shader-cache.md` (cache format and flags),
`docs/metal-ca-variants.md` (which sets CA draws with), `docs/metal-m7-validation.md`,
`docs/metal-shader-sweep.md`, `docs/metal-ca-gpu-cost.md` (whole-frame cost: bandwidth, GPU timestamps, GMEM).

## 1. Tool

`python3 -I tools/metalsh/shstats.py [--work DIR] [--variants FILE] [--base DIR] [--top N] [--all] [--csv OUT]`
reads mkcache.py's work directory (`build/metalsh/cache-work/<lib>/<fn>[.fc<digest>].{asm,json}`) and reports
per shader:

- **issue slots**: instructions up to `end`, `(rptN)` expanded, `(nopN)` added. Labels and the padding
  after `end` are not counted. This is the per-wave cost; ir3's `instrs` field counts differently.
- **nops**, **(sy)/(ss)** syncs, **br** (branches and jumps), **ldc**, **tex** (`sam*`, `isam*`, ...),
  **bary**;
- **full / half vec4**: `max_reg + 1`, `max_half_reg + 1`;
- **threads**: the thread size the cache records (§4). **fibres**: fibres in flight on the A506 SP with
  that thread size.

The ranked rows come first: the normal-UI sets of `metal-ca-variants.md` §5, two colour-matched image sets,
the generic fallback, their vertex sets, and a few non-uber helpers (clear, path rect, blur). `--base DIR`
prints `before→after` against another work directory, and its thread size is ir3's raw choice, which is
what mkcache wrote before §4. A summary over all work files follows.

## 2. Where the hot shaders stand

The normal-UI fragment shaders are already close to minimal. For example:

| shader | code |
|---|---|
| image layer | 2 bary, 1 mov (LOD bias to a register), `(rpt5)nop`, `samb`, `end` |
| colour fill | 4 bary, `end` |
| rounded corner | x² + y², fwidth, rcp and a saturating mad |

These shaders have:
- no branches;
- no ldc;
- at most two texture fetches;
- 2 full vec4 and at most 3 half vec4 of registers.

The nops are ir3's fixed delay slots on a5xx:
- 3 cycles from an ALU result to its next use;
- 6 cycles before a cat5 source.

They come from short dependency chains, and each one costs the wave an issue slot.

**Compared with Mesa's GL path.** No GLSL compile was run, because build/mesa has no standalone GLSL
frontend. Our NIR goes through the same `ir3_finalize_nir`, `ir3_nir_post_finalize` and
`ir3_nir_lower_variant` that freedreno GL uses:
- every pass on the list was already in the pipeline: `nir_opt_algebraic(_late)`, copy propagation, DCE,
  CSE, `nir_opt_if`, loop unrolling, peephole select, constant folding, `nir_opt_16bit_tex_image`,
  `nir_lower_io_to_scalar`;
- function constants are baked as immediates before all of them, so the static initialisers fold away.

An equivalent GLSL image-layer shader would give the same `mov` + `samb` from the default UBO. Our result is
the same or better in one respect. Metal `half` varyings arrive as 16-bit inputs, so they become
`bary.f hrN`. GL on a5xx never makes those, because `nir_lower_mediump_io` is gen ≥ 6 only.

That instruction is also a hardware risk. Mesa never emits a half-register `bary.f` on a5xx. Of the cached
work files, 669 use it, and the M7 `tex` fragment shader is one of them. M7 is therefore the first
hardware check of this instruction.

**Not applied:**
- `nir_lower_mediump` and other fp16 demotion for the `_lph` shaders. Metal's half precision is already
  explicit 16-bit in the AIR. Demoting the remaining 32-bit operations would change results.
- Half-precision FS outputs. The `cov.f16f32` before the colour output would go away, but this is not
  Mesa's a5xx behaviour, and the result on the RB is unverified.
- Scheduler changes, for example hoisting the LOD-bias `mov` above the barys to save 2 slots in the image
  layer. That needs Mesa changes.

## 3. Changes in air2ir3

### 3.1 Constant-buffer reads behind branches go to the const file

**The problem.** ir3 pushes a constant-offset `load_ubo` into the const file in two cases:
- the load is in the top-level block;
- the load is marked `ACCESS_CAN_SPECULATE` (`ir3_nir_is_prefetchable`).

air2ir3 marked nothing. So every Metal `constant` read inside an `if` stayed an `ldc`, a memory load with
an `(sy)` wait, even at a constant offset in a buffer that was already pushed. This hit the colour-managed
uber-shader sets hardest: about 30 `ldc` in each piecewise transfer function (`Oc3mtc4`, ...).

**The change.** After `ir3_finalize_nir`, with the function constants folded, `mark_ubo_speculatable()`
flags the loads inside control flow (`NON_WRITEABLE | CAN_REORDER | CAN_SPECULATE`). It does so only for a
buffer that the shader also reads unconditionally in the top-level block.

Why it is safe:
- The draw needs such a buffer bound anyway. The emitter refuses a draw whose pushed buffer is unbound,
  whereas an `ldc` behind an untaken branch never touches the buffer.
- A Metal constant buffer is read-only for the whole draw. The pushed bytes are the bytes the `ldc` would
  have read, so results do not change.
- The flag also lets NIR flatten such ifs into selects.

**Options.**

| option | effect |
|---|---|
| (none) | flag loads behind branches, only for buffers also read unconditionally |
| `-no-ubo-speculate` | the old code. Checked: all 451 pipelinelib functions are bit-identical to the previous air2ir3 |
| `-ubo-speculate-all` | flag every constant buffer |

With `-ubo-speculate-all`:
- the generic fragment fallback drops 300 → 0 `ldc` and 22.4k → 21.6k instructions;
- `fixed_vert_lph_gen` drops 4 → 0 `ldc` and 208 → 173 instructions.

It is not the default, because those shaders would then push buffers that CA may leave unbound (`lod_bias`,
`ycbcr_matrix`, `colorP`, `noise_scale`, `chroma_matrix`, `texture_matrix`). The emitter change it needs is
in §5.

**Result over the cache work files** (default mode, 1409 files):

| | before | after |
|---|---|---|
| issue slots | 204,210 | 195,105 (−4.5%) |
| nops | 65,428 | 58,776 |
| (sy) | 3,862 | 3,040 |
| branches | 6,302 | 5,522 |
| ldc | 3,598 | 1,541 (the rest: the generic sets, `fixed_vert_lph_gen`, dynamic indices) |
| full vec4 | 3,452 | 3,509 |

- 73 files change, all with fewer slots. Nothing gets slower.
- The colour-managed image sets halve: `TimgA2Xhf_IsrcN3Oc3mtc4/A1` goes 307 → 211 slots, and
  `TmuaA2S1Xhfcx_IsrcN3Oc3mtc4_Isqr` 341 → 169.
- Some gain one full vec4 because the pushed constants replace loads.
- Cache: 3,261,056 → 3,232,384 bytes, code 1,212,432 → 1,184,840 bytes.

**Checks:**
- `run-corpus.sh`: QuartzCore 137/141, pipelinelib 451/451 (unchanged).
- The four M7 `.bin` files (pipelinelib 003/004/005/070) are bit-identical.
- `check-emit.py`:
  - M7 grad 618/618 and tex 730/730 dwords identical;
  - 1230 pair streams parse.
- `gen-sweep`: 459 tests, 459 streams decode, reference self-check 8/8.
  - Per test, the reference's covered, don't-care and distinct counts are identical to the sweep built
    from the old cache.
  - The sweep's `branch` feature count drops 34 → 16 and `ldc` 28 → 5.
- `tools/oceanmetal/check.sh`: M8 grad/tex identical, fc-host 821/821, fallback 322/322.

**Fixed in `gen-sweep.py`.** `parse_record` assumed the IB lies in one data chunk. sweepref drops zero runs
of 256 bytes or more, and inline zero constants now split some IBs (13 tests). It now rebuilds the IB the
way the client does: zero fill, then chunks.

### 3.2 What a CPU reference can and cannot show

`airref` and `sweepref` run the AIR on x86, so their images do not depend on air2ir3's code. There is no ir3
emulator here. The equivalence argument for §3.1 is therefore the transformation itself:
- the same bytes are read;
- ir3's push path is the one it already used for every top-level constant read;
- no other output changes, which the `-no-ubo-speculate` bit-identity above shows.

On the GPU, the sweep compares each test against the reference within its tolerance. That run is the real
check.

## 4. Thread size (TWO_QUADS vs FOUR_QUADS)

A506, from Mesa `freedreno_devices.py` / `ir3.c`:
- a wave is 32 fibres (TWO_QUADS) or 64 fibres (FOUR_QUADS);
- the register file holds 64 vec4 per fibre slot unit;
- at most 16 waves;
- a branch stack of 256 shared by the waves.

A shader's register count is `regs = (max_reg + 1) + (max_half_reg + 2) / 2`. Waves in flight:
`min(16, 256 / branchstack, 64 / (regs × (FOUR ? 2 : 1)))`. Fibres in flight: waves × 32 or × 64.
The machine code is the same for both sizes. The choice only sets `HLSQ_CONTROL_0.FSTHREADSIZE` and
`SP_FS_CTRL_REG0.THREADSIZE`. A FOUR_QUADS wave holds twice the registers.

| regs (vec4) | ≤ 3 | 4–6, 8, 10, 13, 16, 22–32 | 7, 9, 11–12, 14–15, 17–21 |
|---|---|---|---|
| fibres TWO / FOUR | 512 / 1024 (r=3: 512 / 640) | equal | TWO has more (e.g. 7: 288 / 256; 11: 160 / 128) |

ir3's own heuristic (`ir3_should_double_threadsize`) is tuned for a6xx. It doubles every FS that fits
twice in the register file when it is mostly fp16, and otherwise up to 8 vec4. It ignores the rounding
loss.

**The policy, in mkcache.py (`a506_double_threadsize`):**
- An FS keeps ir3's FOUR_QUADS unless FOUR_QUADS leaves strictly fewer fibres in flight than TWO_QUADS.
  Then it goes back to TWO_QUADS.
- It never goes from TWO to FOUR. That direction is never better by this model, and a double-size wave
  must fit (regs × 2 ≤ 64).
- Vertex shaders keep ir3's value, which is never double.
- Compute shaders keep it too. There it is the SIMD-group width that `compute_emit.c` reports.

**Effect** (FS work files):
- 1149 stay FOUR and 18 stay TWO;
- **139 go FOUR → TWO**: 116 at 7 vec4, the rest at 9–19. Among them are the colour-matched image sets and
  `downsample_blur_*`, which go from 128 to 160 fibres;
- the cache report (`.txt`) now prints `threads=` per fragment entry: 1078 FOUR, 154 TWO in the default
  cache.

**What matters most on the device is not in the cache.**
- Every hot normal-UI shader has ≤ 3 vec4 and is FOUR_QUADS in the cache. That is 1024 fibres instead of
  512 for the image layer, colour fill, corners and clear.
- But `tools/oceanmetal/render.c` emits with `OA5_COMPAT_FS_TWO_QUADS` (`g_compat`), which forces
  TWO_QUADS for every FS, as gen-pipe/M7 do.
- **Applied** (render.c): `OA5_COMPAT_FS_TWO_QUADS` is no longer in `g_compat`
  (`OCEANMETAL_FS_TWO_QUADS=1` puts it back). The emitter then programs FOUR_QUADS exactly for the entries
  with `OSC_F_DOUBLE_THREADSIZE`. The M7 streams differ from gen-pipe only in the two THREADSIZE fields
  (`check-emit.py` "Mesa-faithful variant").
- Running FOUR_QUADS-flagged code at TWO_QUADS is always correct, only slower. The reverse is never
  emitted.

## 5. Changes suggested outside this work

- **`ocean_a5xx_emit.c` `emit_consts`** (owned by another agent):
  - for a pushed range whose buffer is unbound, upload zeros instead of failing the draw. That is what an
    `ldc` with a zero-size UBO descriptor would give;
  - clamp GPU-buffer pushes to the bound length, as the CPU path already does.

  With both, `-ubo-speculate-all` becomes safe to make the default. mkcache would then need to pass the
  flag through (it has no air2ir3 option passthrough yet).
- **`render.c`**: drop `OA5_COMPAT_FS_TWO_QUADS` once M7 is green (§4).

## 6. Before / after: the top shaders

Default mode, from `shstats.py --base` (before = the cache built with the previous air2ir3 and ir3's raw
thread size):

| shader | role | stage | issue slots | nops | (sy)/(ss) | full vec4 | half vec4 | threads | fibres | br | ldc | tex | bary |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| TimgA2Xhf_Isrc/A1 | image layer | frag | 11 | 6 | 0/0 | 2 | 0 | FOUR | 1024 | 0 | 0 | 1 | 2 |
| A2Xhf/A1 | colour fill / gradient mesh | frag | 5 | 0 | 0/0 | 2 | 0 | FOUR | 1024 | 0 | 0 | 0 | 4 |
| TcimA2Xhf_Isrc/A1 | image x opacity | frag | 19 | 6 | 1/0 | 2 | 2 | FOUR | 640 | 0 | 0 | 1 | 6 |
| TimgA2Xhf_Icir/A1 | rounded corner (circle) | frag | 36 | 21 | 1/2 | 2 | 0 | FOUR | 1024 | 0 | 0 | 0 | 2 |
| TimgA2Xhf_Isup/A1 | continuous corner | frag | 79 | 37 | 1/2 | 2 | 1 | FOUR | 640 | 0 | 0 | 0 | 2 |
| TmuaA2Xhf_Isrc_Icir/A1 | image x corner mask | frag | 41 | 13 | 1/1 | 2 | 3 | FOUR | 512 | 0 | 0 | 1 | 8 |
| TcimA2Xhf_Ialp/A1 | A8 mask x colour | frag | 19 | 6 | 1/0 | 2 | 2 | FOUR | 640 | 0 | 0 | 1 | 6 |
| TlrpA2Xhf_Isrc_Isrc/A1 | cross-fade | frag | 24 | 6 | 1/0 | 2 | 3 | FOUR | 512 | 0 | 0 | 2 | 5 |
| TcmaA2LlnXhf/A1 | lines | frag | 12 | 3 | 0/0 | 2 | 1 | FOUR | 640 | 0 | 0 | 0 | 4 |
| TimgA2Xhf_IsrcN3Oc3mtc4/A1 | colour-matched image | frag | 307→211 | 128→67 | 13→1/13→9 | 2 | 18→17 | FOUR→TWO | 128→160 | 12→2 | 30→0 | 1 | 2 |
| TcimA2Xhf_IsrcN3Oc3mtc4/A1 | colour-matched image x opacity | frag | 311→219 | 128→71 | 13→1/13→9 | 2 | 19→18 | FOUR→TWO | 128→160 | 12→2 | 30→0 | 1 | 6 |
| generic-A1 | generic fallback | frag | 22355 | 7524 | 332/449 | 16 | 48 | TWO | 32 | 1062 | 300 | 329 | 14 |
| vert_spc(0,1,0) | VS 1 texcoord | vert | 19 | 0 | 0/0 | 4 | 0 | TWO | 512 | 0 | 0 | 0 | 0 |
| vert_spc(0,0,0) | VS colour only | vert | 17 | 0 | 0/0 | 4 | 0 | TWO | 512 | 0 | 0 | 0 | 0 |
| vert_spc(0,1,1) | VS 2 texcoords | vert | 21 | 0 | 0/0 | 4 | 0 | TWO | 512 | 0 | 0 | 0 | 0 |
| vert_spc(1,0,0) | VS lines | vert | 17 | 0 | 0/0 | 4 | 0 | TWO | 512 | 0 | 0 | 0 | 0 |
| vert_gen(0,0) | VS generic | vert | 207 | 65 | 7/2 | 5 | 3 | TWO | 288 | 14 | 4 | 0 | 0 |
| attachment_clear_frag_lph | clear | frag | 5 | 0 | 0/0 | 1 | 0 | FOUR | 1024 | 0 | 0 | 0 | 0 |
| path_rect_frag_lph | path rect | frag | 27 | 15 | 0/2 | 2 | 0 | FOUR | 1024 | 0 | 0 | 0 | 1 |
| downsample_blur_4_frag_lph | blur downsample | frag | 104 | 1 | 1/7 | 3 | 15 | FOUR→TWO | 128→160 | 0 | 0 | 13 | 2 |
| upsample_frag_lph | blur upsample | frag | 85 | 13 | 1/2 | 3 | 6 | FOUR | 320 | 0 | 0 | 4 | 8 |

How to read the table:
- The hot rows are unchanged. They were already minimal, and they are FOUR_QUADS in the cache. Their gain
  on the device is the render.c switch in §4: 512 → 1024 fibres.
- The rows that do change are colour-matched images and blur.
- The generic fallback stays the outlier:
  - 1 wave of 32 fibres (41 vec4), about 22k instructions;
  - `-ubo-speculate-all` would cut its 300 `ldc`;
  - it only runs on a cache miss (`metal-ca-variants.md` §8).

## 7. Applied (2026-12-28)

- `render.c`: FOUR_QUADS for `DOUBLE_THREADSIZE` entries (§4); `OCEANMETAL_FS_TWO_QUADS=1` restores TWO_QUADS.
  m8-check: the driver's default M8 streams differ from M7's in exactly `FSTHREADSIZE` and `THREADSIZE`.
- `ocean_a5xx_emit.c` `emit_consts` (and `compute_emit.c`): an unbound pushed buffer is uploaded as zeros
  (an `ldc` through `emit_ubos`' zero-size descriptor reads zeros too); a GPU-only buffer's push is clamped
  to whole vec4s of the bound length, the rest zeros.
- `mkcache.py --ubo-speculate all|used|none` (default `all` = `air2ir3 -ubo-speculate-all`; `used` is
  air2ir3's own default, `none` its `-no-ubo-speculate`), `--air2ir3-flag FLAG` for anything else,
  `--air2ir3 PATH` and `--work DIR` (a worktree can use the main checkout's compiler). The flags are part of
  the cache header's tool id and the report's first line. `mkcache-m11.sh CACHE [OPTION]...` passes options
  on. With `--ubo-speculate used` the cache is byte-identical to the one before.

Default cache (`mkcache-m11.sh`), `used` → `all`:

| | used | all |
|---|---|---|
| bytes | 3,294,720 | 3,270,848 |
| code | 1,187,368 | 1,163,064 |
| issue slots (1409 work files) | 195,037 | 190,736 (−2.2%) |
| ldc | 1,541 | 10 |
| (sy) | 3,040 | 2,245 |
| branches | 5,522 | 5,311 |
| generic-A1 FS | 22,341 slots, 300 ldc, 332 (sy) | 21,534, 0, 180 |
| `fixed_vert_lph_gen` | 207 slots, 4 ldc | 173, 0 |

No work file gets more slots; the hot normal-UI rows of §6 are unchanged (they read no buffer behind a
branch). Checks with the `all` cache: m8-check grad/tex identical (FS_TWO_QUADS mode), check-emit 1230
pairs and M7 identical, fc-host 821/821 and the fallback 322/322, the M11 kernels identical to the Mesa
transcription (`compute_apl_fast` now pushes its constants: constlen 8 → 12, 317 → 325 dwords).
