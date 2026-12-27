# GPU milestone M7: a real CoreAnimation shader pair on the Adreno 506

Status 2026-12-27: everything is ready and checked offline on the PC. **Nothing has run on the phone.**
No Apple code is copied: the shaders are read from the phone's own `QuartzCore.framework/default.pipelinelib`
(extracted to `build/metalre-sh/pl/flat/`, git-ignored), and only their names and behaviour are recorded here.
The rest is ours (MIT) or Mesa (MIT).

Goal (docs/metal-driver-plan.md): an air2ir3-compiled pipelinelib vertex/fragment pair renders through
our own command stream and matches a CPU reference made by JIT-running the same AIR on x86.

## 1. The shaders

All 451 pipelinelib functions are specialisations of CA's uber-shaders `fixed_vert_lph_*` / `fixed_frag_lph_*`.
They are already specialised: the modules have no `!air.function_constants` and no `MTL_FC_INIT` globals,
so **no function-constant values are needed** (`air2ir3` without `-fc`; `airref` refuses modules that still
have function constants). Which `fc_*` values each one corresponds to is in `pipelines.desc` (not decoded).

Two pairs, chosen as the smallest ones that still exercise real work:

| pipe | vertex function | fragment function | what it does |
|---|---|---|---|
| `grad` | `003-fixed_vert_lph_spc` | `004-fixed_frag_lph_cph` | position × `mvp_matrix` (buffer 2, float4x4); colour (half4 attribute 3) passed through and interpolated: a Gouraud/gradient fill |
| `tex` | `005-fixed_vert_lph_spc` | `070-fixed_frag_lph_cph` | as above plus `texcoord0 * texture_matrix.xy + texture_matrix.zw` (buffer 3); fragment: `sample(img_tex_0A [t3], img_samp_0 [s0], tc, bias(lod_bias [buffer 2]))`, then `mix(0, tex, colour.a)` in half precision |

ir3 code (a506, from `build/oceangpu/m7/sh/*.asm`; both shaders of each pair fit one 16-instruction unit):

```
003 VS: (rpt3)mul.f r2.x, (r)c0.x, r0.x / 3x (rpt3)mad.f32 ... c1..c3 -> position r3.xyzw; colour stays in r1
004 FS: 4x bary.f r0.z..r1.y, <loc 0..3>, r0.x          (ij in r0.xy)       -> color r0.z..r1.y
005 VS: mvp as above -> position r2.z..r3.y; (rpt1)mad.f32 r3.z, (r)c4.x, (r)r1.x, (r)c4.z -> texcoord r3.zw
070 FS: bary.f r0.z/r0.w (tc), bary.f hr0.x, 5 (colour.a only); mov r1.x, c0.x (lod_bias);
        samb (f16)(xyzw)hr0.y, r0.z, r1.x, s#0, t#3; (sy)(rpt3)mul.f r0.x, (r)hr0.y, hr0.x  -> color r0.xyzw
```

Reflection JSON (`air2ir3 -r`) gives, and gen-pipe.py uses:
- vertex inputs: `hw_input` slot 15+L = attribute L, regid, compmask (`texcoord1`, attribute 2, is unused: not fetched);
- varyings: VS `out` / FS `arg` entries carry the Metal `generated(...)` name and air2ir3's per-function `VARn`
  slot. gen-pipe links **by name** (the VARn numbering is per function), then by slot to `hw_input.inloc` /
  `hw_output.regid`;
- constants: `ubo_push` ranges (005 VS: buffer 2 bytes 0–64 at c0, buffer 3 bytes 0–64 at c4; 070 FS: buffer 2
  at c0); none of the four has `immediates`; constlen 8 / 0 / 12 / 4 vec4;
- textures/samplers: `t#`/`s#` indices from the disassembly (t3, s0) checked against the `air.texture` /
  `air.sampler` bindings;
- sysvals: FS slot 59 = `SYSTEM_VALUE_BARYCENTRIC_PERSP_PIXEL` in r0.xy; outputs: slot 0 (POS), 32+n (VARn),
  4 (`FRAG_RESULT_DATA0`). Not in the JSON and derived instead: `max_half_reg` (asm footer), `total_in`
  (max `bary.f` location + 1, as ir3), half-precision outputs (last writer in the asm; all four are full).
  gen-pipe rejects shaders with branches, `ldc`/`ldg`/private memory, non-default interpolation (checked in
  the `.ll`) or IJ/fragcoord sysvals other than persp-pixel.

## 2. The scenes

A 64×64 RGBA8 linear target (pitch 256), pre-filled with 0x55555555 (= "not drawn"); one triangle each.
The MVP maps pixel coordinates to NDC with power-of-two entries (`x/32 − 1`, `1 − y/32`), so the GPU's
`mul`/`mad` chain and the CPU agree exactly. Vertices sit on a ¼-pixel grid and no pixel centre lies on an edge
(airref counts and fails on any), so coverage does not depend on fill-rule tie-breaking or the rasteriser's
sub-pixel precision.

- `grad`: (4.25, 3.5) red/α255, (60.75, 10.25) green/α160, (20.5, 61.75) blue/α64; colour as UNORM8×4 →
  1590 pixels.
- `tex`: (2.25, 2.25), (62.5, 4.75), (6.75, 61.5); `texcoord0` = position/16, `texture_matrix` (0.25, 0.25,
  1/32, 0) → u = x/64 + 1/32, v = y/64; alpha 255 / 191 / 96. A 16×16 RGBA8 texture
  (r = 17i, g = 17j, b = 255 or 40 checker, a = 255 − 8i) in Mesa's linear a5xx layout (pitch 256, 32 rows,
  8 KB layer), nearest / clamp-to-edge, LOD clamp 0…0.125 (Mesa's non-mipmapped clamp), `lod_bias` = 0.
  Every sample lands ≥ 0.125 texel from a texel edge (airref reports it). → 1779 pixels.

## 3. The command stream: `tools/oceangpu/gen-pipe.py`

`python3 -I tools/oceangpu/gen-pipe.py build/mesa build/oceangpu/m7/sh build/oceangpu/m7` writes
`ogpu_pipe.h` (stream, relocation table, shader code, vertex buffer, texture), `<pipe>.scene` (input of airref)
and `<pipe>.dump` (the finished stream decoded again: every pkt4/pkt7 header re-parsed with parity, every
register looked up in a5xx.xml, all bitfields printed by name). gen-tri.py is unchanged; the copied parts
(restore, sysmem prep, fini) are identical apart from the target size. A register-by-register diff of the
M5 triangle stream and the `tex` stream shows only the intended changes (viewport/scissors for 64×64,
program, varyings, consts, textures, vertex fetch).

Checking: as in gen-tri.py every register write gives name **and** offset, both checked against Mesa's
`a5xx.xml`. New: values are built from named bitfields (`db.F(reg, FIELD=...)`, `db.D(domain, dword, ...)`),
checked against a5xx.xml / adreno_common.xml / adreno_pm4.xml for field names, widths, enum value names,
fixed-point radix and `shr` alignment.

Sequence (Mesa freedreno a5xx, `src/gallium/drivers/freedreno/a5xx/`):
- `fd5_emit_restore`, `fd5_emit_sysmem_prep` as in M5;
- `fd5_program_emit` (`fd5_program.c`): `setup_stages` (constlen in units of 4 vec4, VS consts at 0, FS after;
  FS instructions at the top of the 64-unit instruction memory), `link_vs` + `ir3_link_shaders`
  (`ir3_shader.h`) ported to Python: FS varyings at their inloc, position appended at `max_loc`, giving
  `VPC_VAR[*].DISABLE`, `SP_VS_OUT[i]` (two outputs each), `SP_VS_VPC_DST[i]` (four locations each),
  `SP_PRIMITIVE_CNTL.VSOUT`, `VPC_CNTL_0` (stride = max_loc, VARYING), `VPC_PACK.NUMNONPOSVAR`,
  `HLSQ_CONTROL_3_REG.IJ_PERSP_PIXEL` = r0, `GRAS_CNTL` / `RB_RENDER_CONTROL0.IJ_PERSP_PIXEL`,
  `SP_FS_CTRL_REG0.VARYING`, `PC_PRIMITIVE_CNTL.STRIDE_IN_VPC`; `VPC_VARYING_INTERP` all smooth.
  For `tex`: VS outputs texcoord r3.zw → loc 0–1, colour r1.z..r2.y → loc 2–5, position r2.z..r3.y → loc 6–9.
- after the program (`fd5_emit_state`; its `HLSQ_UPDATE_CNTL` write drops state loaded before it):
  `ir3_emit_user_consts` (`ir3_const.h`) as direct `CP_LOAD_STATE4` `SB4_VS_SHADER`/`SB4_FS_SHADER`
  `ST4_CONSTANTS`, DST_OFF = const_offset/16, NUM_UNIT in vec4, truncated to constlen;
- `emit_textures` (`fd5_emit.c`): `SB4_FS_TEX ST4_SHADER` = 4-dword samplers (`fd5_sampler_state_create`,
  `fd5_texture.c`), `SB4_FS_TEX ST4_CONSTANTS` = 12-dword descriptors for t0..t3 (t0–t2 zero, as Mesa's
  dummy view; t3 from `fd5_sampler_view_create`/`fill_tex_const`: TFMT5_8_8_8_8_UNORM, swizzle XYZW, WZYX,
  PITCHALIGN 2, PITCH 256, 2D, ARRAY_PITCH 8 KB, base address relocated with DEPTH 1 ORed into the high
  word), `TPL1_FS_TEX_COUNT` = 4; no border colour (clamp to edge);
- `fd5_emit_vertex_bufs`: per fetched attribute `VFD_FETCH[j]` (base = buffer + offset, size, stride 20 / 28),
  `VFD_DECODE[j]` (VFMT5_32_32_32_32_FLOAT, VFMT5_32_32_FLOAT, VFMT5_8_8_8_8_UNORM; WZYX, UNK30, FLOAT),
  `VFD_DEST_CNTL[j]` (compmask, regid), `VFD_CONTROL_0.VTXCNT`;
- `CP_DRAW_INDX_OFFSET` 0x884 / 1 instance / 3 vertices (the M5 value), `fd5_emit_sysmem_fini`.
- `CP_SCRATCH_REG6` progress markers 1..8 (8 = done) as in M5.

Addresses are not in-band placeholders any more: `m7_<pipe>_relocs[]` lists (dword, region, hi/lo, offset,
OR value); ogpu-pipe patches them with the ALLOCed buffer's GPU address. Buffer layout (one 80 KB ALLOC per
pipe): IB 0x0, VS 0x4000, FS 0x5000, scratch 0x6000, vertex buffer 0x7000, texture 0x8000, target 0x10000.
Streams: `grad` 618 dwords / 18 relocations, `tex` 730 / 22.

## 4. The CPU reference: `tools/oceangpu/airref.cpp`

`airref SCENE VS.bc FS.bc OUT.h NAME` loads the two AIR modules with LLVM 23, and
- removes fast-math flags and fp-math function attributes (IEEE evaluation, one of the results fast math
  permits; it also prevents FMA contraction), sets the host triple/data layout;
- gives the called `air.*` functions bodies: `fmax/fmin/max/min`, `mix`, `saturate`, `clamp`, `fabs`, `floor`
  …, `rsqrt`, `fract`, `dot`, `any/all`, `convert`, and `sample_texture_2d` (calls a C helper: nearest,
  clamp to edge, level 0, offset must be 0; the result is rounded to the declared `half4`). Unknown ones are
  an error. For these two pairs only `sample_texture_2d.v4f16`, `fmax.f16` (dead branch), `mix.v4f16` and
  `any.v3i1` occur;
- builds a wrapper per entry point (`void wrap(args, ret)`, 32-byte slots) from the `!air.vertex` /
  `!air.fragment` metadata and JITs everything with ORC `LLJIT` for the host CPU;
- runs the vertex function per vertex (vertex fetch converts like the VFD: UNORM8 → k/255, then to the
  declared `half4`), then for every pixel centre inside the triangle interpolates perspective-correctly in
  double, rounds to the declared input type (float2 / half4), runs the fragment function, and stores
  clamp(x)·255 rounded to nearest-even.

Output: `expect_<pipe>.h` (`m7_expect_<pipe>[64*64]`, R in the low byte, 0x55555555 uncovered), the
covered count, edge/texel-margin checks, and an ASCII preview. An independent Python model of both pairs,
hand-translated from the `.ll` (scratch check, not in the tree), produced bit-identical images.

## 5. The client: `tools/oceangpu/ogpu-pipe.c`

Same style as ogpu-test.c (raw syscalls, `/dev/console`, libSystem stub only). For each pipe: ALLOC, copy the
stream and patch relocations, WRITE IB / shaders / vertex buffer / texture and the sentinel-filled target,
SUBMIT (2 s), READ the target, FREE, compare with the embedded expected image, print
`expected covered / got covered / exact / off-by-1 / mismatching (value, missing, extra) / max error`,
the first mismatch, and a 64×32 ASCII view (GPU result with `X` at pixels beyond tolerance | expected).
Stops if the GPU is no longer ready after a submit.

**Tolerance:** 1/255 per channel, coverage exact. The reference rounds through half precision exactly where
the AIR does; the GPU fetches UNORM8 colour into full registers (the compiled VS widened the `half4`
interface), interpolates with its own fixed-point ij, converts UNORM8 → f16 in the texture unit and multiplies
half sources into a full destination (`mul.f r0.x, hr0.y, hr0.x`), so the last bit can differ. Anything
beyond ±1 or any coverage difference is a failure.

Build: `tools/oceangpu/build.sh` now builds `ogpu-test` and `ogpu-pipe` (running `build-m7.sh` first if the
generated headers are missing) and fails if either binary imports anything but `dyld_stub_binder`.
`tools/oceangpu/build-m7.sh` redoes everything PC-side: air2ir3 → gen-pipe.py → airref.

A host build of ogpu-pipe against a fake `/dev/oceangpu` (`-DOGPU_PIPE_HOSTTEST`, mock in the scratchpad)
checked the 64-bit relocation patching (the RT address parsed back out of the IB), the compare paths
(exact → PASS, ±1 → PASS with off-by-1 counts, ±3 → FAIL with `X` marks) and the output format.

## 6. Running it on the phone

```
tools/oceangpu/build.sh                      # -> build/oceangpu/ogpu-pipe (after build-m7.sh)
# ORIG = an exact copy of the phone's current /data/iosroot.img (pull it first if unsure)
cp ORIG.img build/iosroot-m7.img
sudo tools/ocean-ogpu-install.sh build/iosroot-m7.img build/oceangpu/ogpu-pipe
# installed as /usr/local/bin/ogpu-test, run once at boot by the existing launchd job com.ocean.ogpu-test
python3 -I tools/ocean-image-sync.py ORIG.img build/iosroot-m7.img     # changed blocks only (adb root, Android up)
# boot with oceangpu=5 (or 6; the kernel's own triangle tests run first), oceansmmu=1 optional
```

Expected on the USB log (`/dev/console`):

```
ogpu-pipe: started (M7: CoreAnimation shaders via air2ir3)
ogpu-pipe: INFO 0x0 chip 0x5000600 ready 0x1
ogpu-pipe: grad: ALLOC 0x0 gpu 0x... WRITE 0 stream dwords 618 relocs 18 SUBMIT 0 seq 0x.. rbbm 0x1
ogpu-pipe: grad: expected covered 1590 got covered 1590 exact N off-by-1 M mismatching 0 (...) max error 0|1
|<64 columns GPU>|<64 columns expected>|      x 32 rows
ogpu-pipe: grad: PASS (matches the CPU reference within 1/255)
ogpu-pipe: tex: ... expected covered 1779 got covered 1779 ... mismatching 0 ...
ogpu-pipe: tex: PASS (matches the CPU reference within 1/255)
ogpu-pipe: all pipelines match the CPU reference (M7)
```

How to read a failure: SUBMIT ≠ 0 (timeout) means the CP or a shader hung; the kernel log has RBBM_STATUS and
the last `CP_SCRATCH_REG6` marker (5 = after program/consts/textures, 6 = after vertex fetch, 7 = after the
draw). `got covered 0` with SUBMIT 0: nothing rasterised (VPC/VFD setup). Right coverage but wrong colours:
varying locations, constants, or (tex) the texture descriptor/sampler. `grad` passing and `tex` failing
isolates the texture path.

## 7. Open risks

- Not run on hardware. The varying, constant, vertex-fetch and texture state is new relative to the M5 triangle,
  which used none of it.
- Mixed-precision ALU (`mul.f` with half sources and full destination) and `bary.f` into a half register on
  a5xx come from Mesa's ir3 and are assumed correct for gen 5.
- FS thread size is TWO_QUADS (as M5) although ir3 may have chosen double threadsize; air2ir3's JSON does
  not export `double_threadsize`, `branchstack`, `need_pixlod`; gen-pipe derives or rejects what it needs.
- The texture slots t0–t2 get all-zero descriptors (Mesa does the same for unbound views); the FS reads only t3.
- `samb` computes an implicit LOD from derivatives (+ bias 0); with one level and MIN/MAX_LOD 0…0.125 it
  should always sample level 0 with the nearest filter, as the reference assumes.
- Constants use the a5xx partitioning (VS from 0, FS after VS constlen) and `SP_*_CONFIG_MAX_CONST` stay 0 as
  in Mesa's restore.
- Rounding: if the GPU's UNORM8→f16 or f16 products round differently by more than 1 LSB in some cases, the
  tolerance would need revisiting — the counts of exact vs off-by-1 pixels will show it.
- The VPC/VS-output linkage is by Metal varying name in gen-pipe; a real driver must do the same at pipeline
  creation (air2ir3 numbers VARn per function).
