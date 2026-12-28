# What a CoreAnimation frame costs on the A506, and what to cut

Status 2026-12-28. Analysis on the PC from the boot 115 log (`device-info/logs/live-20261228-072639.txt`,
UI run `device-info/ui-runs/20261228-073022/`) and the shader cache's work files. **The new measurement
(§2) and the Control Center probe case (§6) have not run on the phone yet.**

Related: `docs/metal-shader-perf.md` (per-shader cost, thread size), `docs/metal-ca-variants.md` §9 (which
sets each screen uses), `docs/metal-tile-shaders.md` §2 (CA's non-tile blur path), `docs/gpu-dvfs.md`
(clock and bus levels), `docs/60fps-plan.md` (per-step frame budget, the clock model `T = a + b/f`, the
ranked work list), `docs/m9-bringup.md` §13-14 (swap surfaces, dirty regions).

## 1. What backboardd runs (boot 115)

From the `newFunction` lines (one per pipeline CA built; the specialised sets are 70 `fixed_frag_lph_cpf`
lines plus one miss that took the generic fallback):

| function | role | issue slots | full / half vec4 | threads, fibres | tex |
|---|---|---|---|---|---|
| `fixed_frag_lph_cpf` sets (image, fill, corners, masks) | layers | 5-79 (§6 of metal-shader-perf.md) | 2 / 0-3 | FOUR, 512-1024 | 0-2 |
| `downsample_4_frag_lph` | blur x4 step | 53 | 2 / 6 | FOUR, 384 | 4 |
| `downsample_8_frag_lph` | blur x8 step | 141 | 5 / 17 | FOUR, 128 | 16 |
| `narrow_blur_7/11/15/19/23/27_frag_lph` | separable blur | 58 / 73 / 93 / 109 / 123 / 127 | 2-3 / 11-32 | 96-256 | 4-14 |
| `single_pass_blur_3_lph` | small blur | 63 | 2 / 10 | TWO, 288 | 4 |
| `downsample_blur_vert_lph`, `std_vert0/1_lph`, `path_blit_vert_lph`, 5 `fixed_vert_lph_spc` sets | VS | 17-22 | 4 | 384-512 | 0 |
| `p3_clamp_lph`, `luma_boost_lph`, `home_affordance_base_lph`, `attachment_clear_frag_lph` | helpers | 161 / 45 / 82 / 5 | | | 1 / 2 / 2 / 0 |

(`python3 -I tools/metalsh/shstats.py` now lists all of these.) The blur shaders are already CA's cheap
form: bilinear tap pairs (a 23-tap blur is 12 fetches), the sums in f16 (`mad.f16`), only the texture
coordinates in f32. Those must stay f32: a half has an 11-bit mantissa, about 1/2048 of the texture
width, which is not enough to address 720 or 1520 texels. The weights arrive as packed halves and cost
4-6 unpack instructions (`cov.u32u16`, `shr.b`) per fragment; a5xx ir3 has no half-constant reads, so this
stays. **Shader-level conclusion: nothing worth changing**; the blurs' cost is their texture fetches at low
occupancy (96-160 fibres for the wide ones), and they run at 1/16 of the screen's pixels.

Render targets CA made: 64 BGRA 720x1520 IOSurfaces (the swap surfaces), offscreen textures 509x275,
776x24 (10 levels, RGBA16F / BGRA8 / BGR5A1), 64x64 RG8 (37 of them). The driver renders into a mip level
or a smaller texture at that level's size (objects.c `enc_target`: window scissor, viewport and pitch of
the level), so reduced-resolution blur passes cost reduced-resolution work. Sampled textures always use
their level 0 / view (render.c `texture_view`, `mip_levels` 1): CA's blur shaders sample with an explicit
LOD 0 (`saml ... r1.x = 0`) of per-level views, so this matches.

Most Control Center, Notification Center and Settings frames of boot 115 failed (command buffer full,
fixed elsewhere; Control Center: 8 errors in 27 frames, GPU avg 15.6 max 27.5 ms at 56 draws), so
their real pass list is not in the log yet.

## 2. What the frame line's "GPU" time contains

`frames: ... GPU avg A max M ms` is host time from the first submit to retirement (cmdbuf.c). For a frame
into a 720x1520 IOSurface that includes, besides the GPU's work:
- the submit ioctl's cache clean + invalidate of every listed IOSurface (OGPU_SUBMIT2, K5): **1.4-2.5 ms**
  per frame in boot 115 (`submit ioctl avg`);
- the fence interrupt and the completion thread's wake-up;
- the post-GPU `OGPU_SYNC_INVAL` over the written target (objects.c `res_invalidate`): **about 1.6 ms**
  for 4.4 MB (`post-GPU sync` in the probe's CPU breakdown, boot 105 log `live-20261228-060625.txt`).

So 3-4 ms of every frame's "GPU" is CPU cache maintenance of the swap surface. The SwapEnd path invalidates
the same range again in the kernel (K3), so the driver's post-GPU invalidate only matters for a CPU reader
in backboardd. Skipping it would need a lazy invalidate at `IOSurfaceLock`, which is a kernel trap: not
done here.

**New (driver, off by default): `OCEANMETAL_GPU_TIME=1`** (tools/oceanmetal/gputime.c). Each render pass
gets two `CP_EVENT_WRITE RB_DONE_TS | TIMESTAMP` packets (Mesa fd5's time-elapsed query): before its first
packet and after its last draw. They write the 19.2 MHz always-on counter into a write-combined slot buffer;
at retirement the driver sums the passes. The frame line then ends in

```
...; errors E; GPU exec avg A max M ms (N timed), passes/frame P, target kpx/frame X
```

and `-[MTLCommandBuffer oceanGPUExecTime]` returns the seconds. Without the switch the command streams are
unchanged (m8-check: M8 grad/tex identical, multi-draw passes identical). `tools/ocean-devpayload.sh --m9`
now sets it for backboardd (`M9_GPU_TIME=0` leaves it out), so the next UI run says how much of the 11-19
ms is the GPU. mtl-probe switches it on for its own timing frames (`oceanSetGPUTime:`).

## 3. Where the GPU time goes: bandwidth

The driver renders in sysmem (bypass): every blended pixel is a DRAM read and write of the target, every
clear a write. A model (clears and writes 4 B/px, blending another 4 B/px, each texel the taps reach read
once):

| frame | passes | DRAM by the model |
|---|---|---|
| home screen: clear, full-screen wallpaper, 24 icons, dock and labels | 1 | ≈ 18 MB |
| Control Center-like (the probe's "full", §6) | 7 + a copy | 49.7 MB |
| of it: backdrop pass (clear, wallpaper, 24 icons) | 1 | 18.4 MB |
| of it: the backdrop copy (720x1520, read + write) | blit | 8.8 MB |
| of it: x4 downsample + 2 x (H + V) narrow_blur_23 at 180x380 | 5 | 6.8 MB |
| of it: final pass (Load, blurred backdrop full screen, 16 platters, 80 glyphs) | 1 | 15.7 MB |

The GPU's DDR vote at level 4 (400 MHz, the current hold) is bus index 7: BIMC 768 MHz x 8 B = **6.1 GB/s
peak**, about 3.5-4 GB/s in practice. 18 MB is then 4.5-5 ms, 50 MB 12.5-14 ms: the same order as the
measured home-screen frames once the 3-4 ms of §2 are taken off, and as the 60fps-plan's fit (a clear plus
one full-screen quad: 3.55 ms that does not scale with the clock out of 4.3 ms at 400 MHz). ALU is not the limit: the image layer is
11 issue slots, about 1 ms per full screen even at 32 fibre-instructions per clock. The blur passes are
small in bytes; their texture fetches at low occupancy are the open question (§6 measures them as "blur
only").

So for CA's real workload the levers, in order:
1. **Bytes per blended full-screen layer** (8 B/px in sysmem, §4 GMEM).
2. **The DDR vote** (§5).
3. Fewer full-screen layers: dirty regions (§7), occlusion.

## 4. GMEM (tiled) rendering: evaluation

Implemented after boot 137 (`OCEANMETAL_GMEM`, fb-fetch passes by a resolve before each fetch draw):
docs/metal-gmem.md.

A506: 136 KB GMEM (Mesa `freedreno_devices.py`), one CCU. A 720x1520 BGRA8 target is 4.4 MB, so about 36
bins of ~30k pixels (e.g. 224x144). In GMEM a pass reads its textures, blends in GMEM, and writes each
pixel once at the resolve; a clear is free; a Load costs one restore read.

| pass | sysmem | GMEM (estimate) |
|---|---|---|
| backdrop (clear, wallpaper, icons) | 18.4 MB | ≈ 6.5 MB (resolve 4.4 + textures) |
| blur passes at 180x380 | 6.8 MB | same (1-2 bins, nothing to save) |
| final (Load: blurred layer, platters, glyphs) | 15.7 MB | ≈ 9.5 MB (restore 4.4 + resolve 4.4 + textures); ≈ 5 MB with Clear |
| backdrop copy | 8.8 MB | same (or a resolve of the backdrop bins straight into the copy) |
| Control Center-like frame | 49.7 MB | ≈ 31 MB (−40 %) |
| home screen | ≈ 18 MB | ≈ 7 MB |

What it costs (Mesa `fd5_gmem.c`, MIT, ~830 lines to port):
- per bin: window offset/scissor, the pass's draws replayed (CA's 50-120 draws x 36 bins: ~1.5-2 MB of
  command stream per frame without a binning pass, or the visibility-stream binning pass of
  `fd5_emit_tile_init` with VSC pipes), then `RB_BLIT_CNTL` resolve;
- restore (`mem2gmem`) for loadAction Load passes;
- **framebuffer-fetch draws do not work in GMEM**: the driver emulates them by reading the target as a
  texture behind a CCU flush (`oa5_emit_fb_read_barrier`), which in GMEM would read stale memory. CA's
  vibrancy / material sets (`Bvcm`, `Tbds`, colour matrices on `Idst`) read the destination, so such a pass
  must stay sysmem (Mesa a5xx never exposes fbfetch);
- the CPU-side encode doubles (per-bin replay) at backboardd's current 8-14 ms encode times.

Recommendation: the backdrop copy (8.8 MB, on the CPU today) and the Load restore limit the gain on
material screens. Worth it only after the §2 numbers confirm the passes are bandwidth-bound (GPU exec close
to model MB / 3.5-4 GB/s). Then: GMEM for passes with no fb-fetch draw and at least ~0.5 Mpx, sysmem for
the rest, chosen per pass at endEncoding (the encoder knows its draws).

## 5. Clock and bus

From `docs/gpu-dvfs.md` §1.1 (stock table, never above 725 MHz / CX 0x180):

| level | GPU | bus index (DT) | BIMC | GPU DDR peak |
|---|---|---|---|---|
| 4 (today: `oceangpufreq=304`) | 400 MHz | 7 | 768 MHz | 6.1 GB/s |
| 3 | 510 MHz | 9 | 844.8 MHz | 6.8 GB/s (+10 %) |
| 2 | 560 MHz | 10 | 931.2 MHz | 7.4 GB/s (+21 %) |
| 0 | 725 MHz | 10 | 931.2 MHz | 7.4 GB/s |

For a bandwidth-bound frame the core clock buys little; the bus vote does. Level 2 is the cheapest point
with the top DDR step (CX NOM_PLUS 0x140, stage S4 of the test plan). The stock DT allows bus index 5..8
at level 4, so a kernel could also vote index 8 (806 MHz, +5 %) at 400 MHz; that is a kernel change and
is only noted here. With the governor (`oceangpufreq=4`, untested) the busy signal is the RBBM counter: a
bandwidth-bound GPU is busy, so it will climb to the cap; the cap (`oceangpumax`) is the setting that
matters. At 60 fps the budget is 16.7 ms: the Control Center-like 50 MB needs ≈ 3 GB/s average, close to
what level 4 gives in practice, and not together with 3-4 ms of cache maintenance per frame and the encode
times. The clock fit and the staged unlock are in `docs/60fps-plan.md` §3.

## 6. mtl-probe: Control Center frame (new)

`tools/oceanmetal/mtl-probe-cc.c`, run after the CA frame timing (`--no-ca-timing` skips both). CA's own
shaders from the cache: backdrop pass (720x1520 BGRA8, clear, full-screen wallpaper, 24 icons),
the 720x1520 IOSurface (clear, full-screen wallpaper, 24 icons: the home screen under the material), CA's
backdrop copy (`copyFromTexture:toTexture:` into a 720x1520 texture: today a CPU step in blit.c, see
60fps-plan §4 item 5), `downsample_blur_vert_lph` + `downsample_4_frag_lph` into 180x380,
`narrow_blur_23_frag_lph` H then V, twice, then the screen again with Load: the blurred texture full
screen, 16 platters (48 % of the screen) and 80 glyphs. The blur uniforms are decoded from the shaders' code (offsets float2 from byte 0,
weights as halves from byte 64, a premultiply flag at byte 80, `edr_scale` a half at buffer 6).

Five variants, 10 frames one at a time and 10 pipelined each:

```
mtl-probe: CC frame (full: B copy D H V H V F, 49.7 MB by the model): GPU G ms, GPU exec X ms (B GB/s), pipelined P ms/frame
mtl-probe: CC frame (no blur: B F, 34.1 MB by the model): ...
mtl-probe: CC frame (final pass only: F, 20.1 MB by the model): ...
mtl-probe: CC frame (blur only: D H V H V, 6.8 MB by the model): ...
mtl-probe: CC frame (backdrop copy only: copy, 8.8 MB by the model): GPU G ms, GPU exec n/a, ...
mtl-probe: CC frame: the blur's share (full - no blur): GPU ... ms, GPU exec ... ms, pipelined ... ms
mtl-probe: CC frame: blurred texel 0xff604020, screen pixel 0xff604020 (want 0xff604020 within 3): ok
mtl-probe: CA frame: Control Center frame: PASS
```

How to read it: GB/s close to 3.5-4 for "final pass only" and "no blur" means bandwidth-bound (then §4 and
§5 are the levers); "blur only" with low GB/s and a high ms means the blur is fetch/latency-bound (then
fewer taps or the x8 step would help, which is CA's choice, not ours). GPU minus GPU exec is the §2
overhead plus, in "full" and "copy", the CPU copy (GPU exec counts render passes only).

## 7. Dirty regions

Boot 115 still made a new swap surface per frame (`imports created 1266 reused 17` over 1267 commits):
CA asked for 'b3a8' surfaces because the ADT said P3, and never found a matching one in its free list.
`a305b97` (ADT artwork-display-gamut sRGB, docs/m9-bringup.md §14) should make CA reuse them. Once it
does, `CA_DISABLE_DIRTY_REGIONS` (docs/m9-bringup.md §13) is worth dropping: CA then redraws only the
damaged rectangle into a reused surface with loadAction Load. What that needs:
- driver: nothing new. A zero-copy import keeps its pixels under Load (sysmem), per-draw scissor and
  viewport are emitted as CA sets them, the frame line's `target kpx/frame` (§2) will show the saving;
- kernel: SwapWait (sel 6) returns at once today. With partial redraws CA renders into a surface the vsync
  copy may still read: tearing, not corruption (docs/m9-bringup.md §13 requirement 3);
- first check on the next boot that the `usage:` line's `reused` count follows the commits.

Try it with `M9_DIRTY_REGIONS=1 tools/ocean-devpayload.sh --m9` on a UI run: static screens (Settings,
lock screen clock) should drop from full-screen to a few percent of the pixels.

## 8. Changed in this round

- `tools/oceanmetal/gputime.c` (new), `objects.c` (pass begin / end hooks), `cmdbuf.c` (frame line,
  `oceanGPUExecTime`), `om_obj.h`, `build.sh`: §2. Off by default; streams unchanged without it.
- `tools/oceanmetal/mtl-probe-cc.c` (new), `mtl-probe-ca.c` (calls it, shares its image-layer pipeline):
  §6. Needs the phone: the blur uniform layout is decoded from the shader code, not from Apple headers,
  so a WRONG pixel line there first means "check the layout".
- `tools/ocean-devpayload.sh`: `OCEANMETAL_GPU_TIME=1` in `--m9`'s backboardd environment.
- `tools/metalsh/shstats.py`: the boot 115 helper shaders in the ranked table.

Not changed, with the reason: GMEM (§4, large, needs the §2 data first), the per-draw `CP_WAIT_FOR_IDLE`
before the viewport (Mesa emits it only when the viewport changes; dropping it within a pass whose
viewport does not change saves a pipeline drain per draw, 120 per Control Center frame, at most ~0.5 ms;
it changes the M8 multi-draw streams and needs the emitter to know the previous draw's viewport), the
post-GPU invalidate (§2, needs a kernel hook), the clock (kernel).

## 9. Boot 119: the blur screens' 60 ms is the generic fallback

Log `device-info/logs/live-20261228-080721.txt`, UI run `device-info/ui-runs/20261228-081022/`, with
`OCEANMETAL_GPU_TIME=1` (§2). Frame-line windows (GPU exec = the passes' GPU time):

| screen | passes/frame | target kpx/frame | draws/frame | fallback draws/frame | GPU exec avg |
|---|---|---|---|---|---|
| lock screen, static | 1 | 1094 | 3 | 0 | 3.8 ms |
| Settings, scrolling | 17-20 | 8400-8700 | 90-120 | 1 | 9.0-9.8 ms |
| keyboard | 18 | 8666 | 104 | 1 | 10.3 ms |
| home pages / App Library | 8-10 | 3800-3900 | 48-70 | 1-2 | 47-70 ms |
| Control Center, Notification Center | 19-35 | 7500-15300 | 150-170 | 7 | 68-73 ms |
| app switcher | 10-13 | 4300-6800 | 60-100 | 1-5 | 63-69 ms |

The pixels do not explain it: Settings pushes twice the target pixels of a home page in a seventh of the
time (≈ 1.1 ms per Mpx of pass target), and the blur screens carry a nearly constant ≈ 55-60 ms extra
whether they have 1 or 7 fallback draws a frame. What they share: every frame there has a draw through
the **generic fallback** (11 fc-miss sets this boot, all `fixed_frag_lph_cph` with
`fc_framebuffer_fetch=1`; blend 54/46/41/26). The big one is CA's material composite (blend 54,
`fc_has_lod_bias=1`, one texture: the blurred backdrop sampled with a LOD bias through a colour matrix,
digest `caafeda9a3fdf8c2`), a full-screen draw on the App Library, Today view, Control Center,
Notification Center and the switcher. The blur passes themselves (downsample_4/8, narrow_blur_*) were
all specialised (no miss) and are at 1/16 of the screen.

What the fallback costs, measured (boot 117 `live-20261228-074130.txt`, mtl-probe "CA frame timing", the
same 50-layer 720x1520 frame): specialised 7.3 ms GPU, generic fallback **534 ms**: 73x. From the
cache's work files (`shstats.py`):

| FS | issue slots | branches | full / half vec4 | fibres in flight |
|---|---|---|---|---|
| generic fallback (`fixed_frag_lph_cpf` generic, entry 984) | 21558 | 1035 | 16 / 48 | 32 |
| the 11 boot 119 misses, specialised | 27-188 | 0-2 | 2 / 2-18 | 160-640 |
| `caafeda9a3fdf8c2` (the material composite) | 41 | 0 | 2 / 6 | 384 |

One 720x1520 draw through the generic shader is thus ≈ 50 ms by itself, which is the extra. The 11
digests are in the cache now (`ocean-variants-update.py`, 2659 entries; both `cph` and `cpf` forms), so
on the next boot these draws run 41-188-slot shaders: expected **GPU exec on the blur screens ≈ 5-17
ms** (home pages ≈ 5 ms at 3.9 Mpx, Control Center ≈ 16 ms at 15 Mpx, at Settings' ≈ 1.1 ms/Mpx).
Every new screen can bring new misses: each one that covers much of the screen costs tens of ms until
the miss loop adds it, so the miss loop after every UI run stays the first lever.

Not the cost (checked): the blur shaders' code (§1: f16 sums, bilinear tap pairs, 96-384 fibres), the
framebuffer-fetch emulation (one `CCU_FLUSH_COLOR_TS` + `WAIT_FOR_IDLE` per fetching draw, a few µs),
clears and Load passes (sysmem: a Load costs nothing, a clear one write of the target).

Seen on the screenshots (not a speed issue, for the texture agents): the App Library background
(`03-home-pages-page2.png`) shows the blurred wallpaper in ≈ 16-pixel blocks, i.e. the low-resolution
blur result magnified without filtering. It was drawn by the generic fallback; check whether the
specialised composite (sampler `s#0`, `samb` with the LOD bias, texture view with one level) is smooth.

**New: the "GPU passes" line** (gputime.c, with `OCEANMETAL_GPU_TIME=1`), after each frame line:

```
GPU passes: N timed, X ms/frame; fallback passes F ms/frame (K); by FS (ms/frame): generic 55.10,
  fixed_frag_lph_cph 4.20, narrow_blur_23_frag_lph 0.60, ...; slowest: 58.20 ms 720x1520 6 draws
  1 fallback generic(21568), 3.10 ms 720x1520 40 draws fixed_frag_lph_cph(96), ...
```

Each timed pass is filed under its longest fragment shader (cache name and instruction count; "generic"
when it had a fallback draw, "clear" when it only cleared) and the window adds up the GPU time per name;
"slowest" lists the window's three longest passes with their target size and draws. What to read on the
next boot:
- `fallback passes` should be 0.00 on the screens above; if not, the miss lines name the sets (run
  the miss loop) and the "slowest" entry says how big the draw's pass is;
- blur screens: GPU exec should fall from 60-70 ms to ≈ 5-17 ms; the "by FS" list then says whether
  the rest is layer passes (`fixed_frag_lph_cph`: sysmem bandwidth, §3-4) or the blur steps
  (`downsample_8_frag_lph`, `narrow_blur_27_frag_lph`: fetch-bound, §6);
- Control Center at 35 passes and 15 Mpx of targets is the one that will still be near 16 ms; GMEM (§4)
  for its layer passes and dirty regions (§7: imports are now reused, 11 created for 736 commits, so
  `M9_DIRTY_REGIONS=1` is worth a run) are the next levers.
