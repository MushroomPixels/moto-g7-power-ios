# GMEM (tiled) render passes for CoreAnimation on the A506

Status 2026-12-28. **Boot 142: correct (every probe case 0 pixels differ), but slower** for
CoreAnimation's passes (§8). Now **off by default**: `tools/ocean-devpayload.sh --m9` no longer sets it;
`M9_GMEM=1` / `M9_GMEM=2` do. Switch: `OCEANMETAL_GMEM` (0 or unset: every pass in memory, 1: GMEM
only for passes with no fetch draw, no Load and at most `OCEANMETAL_GMEM_DRAWBINS` (96) draws x bins,
2: every pass that can).

Related: `docs/metal-ca-gpu-cost.md` (§3 the bandwidth model, §4 the evaluation this implements, §9 the
"GPU passes" line), `docs/60fps-plan.md` (work list item 9), `docs/m9-bringup.md` §13 (dirty regions).

## 1. Where boot 137's GPU time goes

Boot 137 (`device-info/logs/live-20261228-110526.txt`, UI run `device-info/ui-runs/20261228-113256/`),
650 MHz, the layered lock / home wallpaper drawn. From the "GPU passes" lines (per-pass GPU timestamps):

| screen | GPU exec / frame | the passes (720x1520 each) |
|---|---|---|
| lock screen, static | 19.3-20.8 ms | 5 draws `fixed_frag_lph_cph(64)` 7.1 ms; 13 draws 4.8 ms; 7 draws with a generic-fallback draw 4.9 ms; a clear-only pass 1.36 ms every other frame |
| unlock, home pages, Today | 21-25 ms | layer passes 13-17 ms in sum, fallback passes 5-6 ms (17-28 per window), x4 downsample 1-1.7 ms |
| Control Center | 25 ms (38 passes, 16.7 Mpx of targets) | layer passes of 14-35 draws 6.8-7.3 ms each, fallback passes 6 ms |
| Settings / keyboard | 8.6-12 ms | layer passes 4-5 ms, no fallback |

Boot 133 (no wallpaper, 560 MHz) ran ≈ 10 ms; 400 → 650 MHz barely moved the frame rates. A layer pass
of 5 draws taking 7.1 ms is ≈ 35 MB at the ≈ 5 GB/s the bus gives in practice: ≈ 2.7 full-screen
blended layers at 13.2 MB each in sysmem (texture 4.4 + destination read 4.4 + write 4.4). The shaders
are 11-79 instruction slots (metal-ca-gpu-cost.md §1): bandwidth, not ALU.

Two separate costs stand out:
- **the generic fallback** (`generic(15632)`, ≈ 5-6 ms per frame on lock, home and Control Center). Its
  sets are known: `tools/ocean-variants-update.py` on the boot logs finds **8 sets not in the shader cache**
  (the cache in `build/metalsh` is from 08:52, before boots 120-137): `TcimA1X_Iclr`, `TmuaA1Xn_Isrc_Isqr`,
  `TmuaA1X_Iclr_Isqr`, `TcimA1X_Iara`, `TcimA1X_Ixrg`, `TcimBpldA1X_Isup`, `TimgA1X_Ixrg`,
  `TmuaA1X_Iara_Isqr` (digests a780fdb1…, b8ef7b1d…, b2be7cc0…, 43f6b318…, b473609e…, 01c04bb3…,
  6af07908…, 920d28c3…). Running the miss loop and rebuilding the payload removes it; GMEM does not
  help an ALU-bound 15632-instruction shader much;
- **the layer passes' DRAM traffic**: what GMEM removes.

## 2. The options

| | what | verdict |
|---|---|---|
| (a) GMEM | each pass's draws run per bin out of the 136 KB GMEM: blending stays on chip, each pixel is written to memory once | **implemented** (§3) |
| (b) skip the load | in sysmem a Load costs nothing and Clear one write; in GMEM a Load is a restore per bin and Clear / DontCare skip it | part of (a): Clear is a GMEM fast clear, DontCare nothing, only Load restores |
| (c) static wallpaper redrawn every frame | `--m9` sets `CA_DISABLE_DIRTY_REGIONS=1`: CoreAnimation redraws the whole screen into every frame, static or not; nothing in the driver defeats a CA cache otherwise (offscreen textures CA keeps, e.g. `shouldRasterize`, are ordinary textures we keep) | not changed here; with GMEM the damaged area alone is binned (§3.4), so `M9_DIRTY_REGIONS=1` gets cheap: try it once GMEM runs. The "GPU passes" line now says which passes render into an IOSurface (S) or an offscreen texture (T), so the next log shows whether the three full-screen passes of a lock-screen frame are offscreen groups |
| (d) UBWC | bandwidth compression of render targets and textures | too much now: flag buffers per surface, the display and every sampler would have to understand them. Only after GMEM |

## 3. How it works (tools/oceanmetal/gmem.c, objects.c, render.c)

### 3.1 Recording

At a render pass's first M8 draw `enc_begin_ex` decides: with `OCEANMETAL_GMEM` on, a target of at least
256 x 256 pixels (mode 2: any) in a supported colour format of at most 8 bytes per pixel, GMEM reported by
`OGPU_INFO` and the command stream chunk being GPU memory, the pass **records**. Its draws are emitted by
`om_m8_emit_body` (m8core.c): exactly what a draw continuing the pass emits (draw state, prebaked program
unless the pipeline is the same, the draw; the framebuffer-fetch barrier for an FS that reads the target)
without the sysmem prep and the CCU flush. They go into the command stream inside **segments**: each
segment is the payload of a `CP_NOP`, so the CP skips it where it lies; its GPU address and length are
noted. A segment ends at 16383 dwords, at a chunk end, and before every framebuffer-fetch draw. A
recorded draw whose viewport equals the one before it leaves out the WFI and the viewport registers
(Mesa writes them only when the viewport is dirty; in GMEM every draw runs once per bin).

At `endEncoding` (`gm_finish`) the recording runs:
- **GMEM** (gmem.c `om_gm_emit`, a port of freedreno's fd5_gmem.c without the binning pass):
  fd5_emit_tile_init (restore, CCU in GMEM mode, MRT 0 at GMEM offset 0 in TILE5_2, `CP_SET_RENDER_MODE
  GMEM`), then per bin: window scissor / resolve rectangle / window offset, the restore (`mem2gmem`) when
  the loadAction is Load, the fast clear (fd5_clear) when it is Clear, every segment as an IB2
  (`CP_INDIRECT_BUFFER`), the resolve (`gmem2mem`) into the target; then fd5_emit_tile_fini and the CCU
  flush every sysmem pass ends with;
- **in memory**, when GMEM does not pay or cannot run: restore, sysmem prep, the segments as IB2s, the
  fini (the clear, when there is one, as the usual M5 draw before it). Same draws, same result as before.

The recording ends early (what it holds runs, the rest of the pass draws in memory as before) at a
built-in M5 draw, at more than 128 segments, or when the stream's next chunk is not GPU memory.

### 3.2 Bins

`om_gm_layout` is freedreno_gmem.c's calc_nbins / layout_gmem with the A5xx alignment (64 x 32) and the
A506's 0x22000 bytes (`OGPU_INFO`): 720x1520 BGRA8 is **6 x 6 bins of 128 x 256** (128 KB each), 509x275 is
2 x 3 of 256 x 96, 720x1520 RGBA16F 6 x 12 of 128 x 128. `gmem-host.c` checks these and the streams.

### 3.3 Framebuffer fetch

In GMEM the render target is on chip and our fetch reads it from memory (a texture of the target behind a
CCU flush, `oa5_emit_fb_read_barrier`). A segment that starts with a fetch draw is therefore preceded, in
each bin, by a resolve of the bin: memory then holds what GMEM holds for every pixel the bin's fragments
can touch, and the draw reads the right values (its fragments are clipped to the bin). That costs one
resolve of the whole target per fetch draw, about what that draw costs in sysmem; a pass where more than
half the draws fetch runs in memory instead (mode 1). Reading GMEM directly (TILE5_2 texture at the GMEM
base, as this Mesa's a5xx patch_fb_read does) would need the bin offset in the shader: not done.

### 3.4 The area

A Clear pass covers the target. Otherwise the bins cover only what the recorded draws can touch: the
union of their scissor and viewport rectangles, aligned down to 64 x 32 as freedreno's max_scissor. A
dirty-region frame (a Load pass scissored to the clock) is then one or two bins: restore and resolve of
that area only. A pass whose draws touch no pixel runs nothing.

The restore (mem2gmem) reads in 32 x 32 blocks: Mesa's fd5_layout.c pads a level's last rows to 32 for
this over-fetch. CoreAnimation's 720x1520 swap surfaces have no spare row (3072 x 1520 = 4,669,440 bytes,
an unmapped guard page after them, docs/metal-m10.md "nothing written past the last row"), and 1520 is
not a multiple of 32. So a **Load** pass into memory that ends before the next 32-row boundary bins only
the rows down to the last multiple of 32 (1504) and runs its last rows (1504-1519, 1 % of the pixels) in
memory: the same segments once more, the window scissor narrowed to those rows
(`om_gm_emit_sysmem_rows`). Clear and DontCare passes read nothing; the resolve's writes are clipped to
the bin rectangle (Mesa renders the unpadded inner mip levels in GMEM, which a block-sized write would
corrupt).

### 3.5 Switches and safety

- `OCEANMETAL_GMEM` 0/1/2; `-[MTLDevice oceanSetGMEM:]` at run time (mtl-probe);
- after a command buffer with a GMEM pass fails (not at encode time), every pass runs in memory for the
  rest of the process, logged once: `OCEANMETAL_GMEM: a command buffer with a GMEM pass failed on the GPU`;
- counters `-[MTLDevice oceanGMEMCounters:count:]` (passes in GMEM, recorded but in memory, bins, fetch
  resolves, early ends, restores, fast clears, empty passes); `-oceanSetGMEMFetchTest:N` makes every Nth
  recorded draw start a fetch segment (a mid-bin resolve that must not change a pixel).

## 4. Verification

Offline (`check.sh`): `gmem_regs.h` equals gen-a5xx-regs.py's output for gmem.c (every register, field
and enum checked against a5xx.xml); `gmem-host.c`: the layouts above, the GMEM streams walked packet by
packet (parity, one GMEM / BYPASS mode switch, the bins' window scissors cover the area exactly once with
matching window offsets, per bin the restore / fast clear / IB2s in order / a resolve before each fetch
segment / the final resolve, the size bound), the sysmem form equals restore + sysmem prep + IB2s + fini,
the fast-clear words; m8-check's pass: a recorded draw is the continued draw without its fini, and
`vp_cached` leaves out exactly the WFI and the viewport registers. With the switch off the streams are
unchanged (m8-check, pm4-check, cs-host as before).

On the phone (mtl-probe CA frame, after the CC frame timing; `mtl-probe-cc.c gmem_cases`), the same frames
with every pass in memory and every pass in GMEM, compared pixel for pixel on patterned textures (a
bin in the wrong place shows):

```
mtl-probe: GMEM: CC frame full (B copy D H V H V F): 1094400 + 68400 pixels compared, 0 differ; 7 passes in GMEM (N bins, 0 fetch resolves): ok
mtl-probe: GMEM: CC frame final pass only (Clear): ...: ok
mtl-probe: GMEM: CC frame full, a bin resolve before every 4th draw (the fetch path): ...: ok
mtl-probe: GMEM: 722x1522 target, Clear pass + a Load pass scissored to 300x60: 0 of 1098884 pixels differ; passes in GMEM 2, bins ... (the Load pass: 1 bin, a restore): ok
mtl-probe: GMEM: CC frame (full): GPU exec X ms in GMEM, Y ms in memory (-Z %); ...
mtl-probe: CA frame: GMEM against sysmem: PASS
```

The probe has no shader known to read the target (the cache's image layer declares `[[color(0)]]`;
whether its code samples it decides whether its draws get the barrier); the fetch path's new part, the
mid-bin resolve, is what the fetch-test case checks.

## 5. What to expect

Model (metal-ca-gpu-cost.md §3: sysmem 13.2 MB per full-screen blended layer, GMEM 4.4 MB of texture per
layer plus 4.4 MB resolve plus 4.4 MB restore for Load):

| pass | sysmem | GMEM | boot 137 | expected |
|---|---|---|---|---|
| lock screen 5-draw layer pass (≈ 2.7 layers) | 35 MB | 16 MB (Load), 12 MB (Clear) | 7.1 ms | 3-3.5 ms |
| lock screen 13-draw pass | ≈ 24 MB | ≈ 12 MB | 4.8 ms | 2.5-3 ms |
| a pass with a generic-fallback draw | ALU | ALU | 4.9 ms | 4-4.5 ms (≈ 1.5-2 with the 8 sets in the cache) |
| clear-only pass | 4.4 MB | not recorded (no draw) | 1.36 ms | same |

Per bin and draw the replay adds CP work and a pipeline drain at the bin edges: ≈ 0.3-0.8 ms per
full-screen pass of 10-15 draws (36 bins), counted in the expectations above. Frame level: **lock screen
19-21 → ≈ 11-13 ms with GMEM, ≈ 8-9 ms with the 8 missing sets in the cache too; home pages 21-25 → ≈ 12-15
/ 9-11 ms; Control Center 25 → ≈ 14-16 / 11-13 ms**. Below 8 ms on home and Control Center then needs
dirty regions (§2 c) or fewer passes. Passes whose draws fetch (frames2 "fb-fetch barriers" 3-6 per
frame on these screens) gain less: each fetch draw costs a resolve.

## 6. The next boot: what to look for

1. `OCEANMETAL_GMEM: render passes run per bin out of GMEM ..., mode 1, GMEM bytes 0x22000` once.
2. mtl-probe: every `mtl-probe: GMEM:` line `ok` and `GMEM against sysmem: PASS`; its timing lines give
   the GMEM / sysmem ratio on the CC frame (expected −35 to −55 % GPU exec on "full" and "final pass only").
   A `WRONG` with a first differing pixel at a bin edge (x a multiple of 128, y of 256) means the window
   offset / resolve rectangle; everywhere: the restore or the clear words; only in the fetch-test case:
   the mid-bin resolve.
3. backboardd's "GPU passes" lines: `GMEM passes M ms/frame (J)` with J ≈ the full-screen passes per frame,
   the slowest entries tagged `gmem36` (`gmem1`..`gmem6` for scissored passes); `fixed_frag_lph_cph` per frame
   down by about half. The `L/C/D` + `S/T` tags say which loadActions CA uses (Load passes pay a restore)
   and whether the full-screen passes are swap surfaces or offscreen groups (§2 c).
4. frames2 `GPU exec avg`: lock screen ≈ 11-13 ms, home ≈ 12-15 ms, Control Center ≈ 14-16 ms (before the
   cache rebuild).
5. No `OCEANMETAL_GMEM: a command buffer with a GMEM pass failed on the GPU`, no GPU hang / watchdog in the
   kernel log, screenshots identical to boot 137's. If GMEM misbehaves: `M9_GMEM=0` brings back boot 137's
   behaviour without a rebuild.
6. Then run `tools/ocean-variants-update.py` (8 sets wait) and rebuild the payload; after that, try
   `M9_DIRTY_REGIONS=1`.

## 7. Risks

- Never run on this GPU: the A506's GMEM CCU setup (`fd5_ccu_cntl_gmem`: full-size caches at offsets
  1008 / 1016 for one SP core, from this Mesa tree), IB2s (`CP_INDIRECT_BUFFER` from our IB1; the kernel
  only ever ran IB1s), the fast-clear word order and the resolve of partial edge bins are taken from Mesa
  and a5xx.xml, not tested here. A wrong CCU setup or IB2 could hang the GPU: the watchdog ends the
  command buffer, the latch turns GMEM off for the process, the frames after it are sysmem.
- The resolve writing exactly its rectangle is inferred from Mesa (above), not measured: an SMMU fault at
  the end of a swap surface in the kernel log after a Clear pass would say otherwise; then Clear passes
  need the tail too.
- The 128 x 256 x 4 bin is 128 KB of the 136 KB; if the CCU really uses GMEM above 126 KB (offset 1008 in
  128-byte units) the bins would overlap it: then a smaller bin (gmem_bytes - 8 KB) is the fix.
- A pass that relies on DontCare keeping the old pixels outside its draws (not legal Metal, Apple GPUs do
  not keep them either) would differ; the area (§3.4) keeps memory outside the draws untouched anyway.
- Framebuffer fetch in GMEM is only checked by the resolve test, not with a shader that reads the target.
- CPU: recording costs what drawing did; the GMEM wrapper is ≈ 11-12 k dwords per full-screen pass
  (≈ 45 KB written, ≈ 20-40 µs).

## 8. Boot 142: why GMEM lost, and what would win

Boot 142 (`device-info/logs/live-20261228-141758.txt`, UI run `device-info/ui-runs/20261228-142148/`),
`OCEANMETAL_GMEM=1` in backboardd (the first heuristic: GMEM unless more than half the draws fetch).
Correct: all four mtl-probe GMEM cases 0 pixels differ, no latch, no SMMU fault. Slower: backboardd's
GPU exec median 25.4 ms (boot 137, sysmem: 19-21). Every large pass ran in GMEM, nearly all of them
`LS` (Load into a swap surface: restore + resolve of 36 bins):

| pass (720x1520, Load) | boot 137 sysmem | boot 142 GMEM (36 bins) |
|---|---|---|
| 3 draws `luma_boost_lph` | 4.0-4.2 ms | 5.2 ms |
| 5 draws `fixed_frag_lph_cph(64)` | 7.1 ms | 9.7 ms |
| 13-14 draws | 4.8-7.3 ms | 8.9-9.4 ms |
| 27-35 draws | 6.8-7.3 ms | 11.2-19.4 ms |
| 42-71 draws | 5.2-8.3 ms | 7.9-10.3 ms |

Causes, in order:
1. **No visibility pass**: every draw runs in all 36 bins. The probe's Clear pass of 97 draws (no
   restore, no fetch) costs ≈ 7.5 ms more host GPU time in GMEM (17.6 against 10.1 ms): ≈ 2 µs per
   draw and bin (draw state, texture / constant loads, the draw's setup, for a quad mostly outside the
   bin). CA's passes are many small draws over one full-screen one, so this dominates.
2. **Framebuffer fetch**: frames2 counted 5-14 fetch barriers per frame; each fetch draw in a GMEM pass
   resolves every bin first (4.4 MB written + a drain per bin).
3. **Load passes**: the restore reads the whole target once more; with few full-screen layers per pass
   the blending bytes GMEM saves do not cover restore + resolve.

The probe's "GPU exec 0.000 ms in GMEM" was the probe, not the driver: `mtl_probe_cc` switches GPU time
off after its own timing and the GMEM timing ran after that (backboardd's GMEM passes were timed, the
gmemN entries above). Fixed: the probe now times in memory, all GMEM and the driver's choice back to
back with GPU time on:
`mtl-probe: GMEM: CC frame (full): GPU exec A ms in memory, B ms all GMEM, C ms driver's choice (all GMEM
+X %); driver's choice: GMEM passes N, in memory M; GPU ... ms, pipelined ... ms/frame`.

What would make GMEM a win, none of it done:
- the **binning pass** (fd5_gmem.c emit_binning_pass: VSC pipes, `CP_SET_BIN_DATA5`, draws with
  `USE_VISIBILITY`) so a bin skips the draws that miss it. It removes the draws' rasterisation per bin,
  not the CP's state packets; whether that is most of the 2 µs is the open question;
- **framebuffer fetch from GMEM** (TILE5_2 texture of the bin, the bin offset in the shader) instead of
  a resolve per fetch draw;
- **skipping the restore** when the first draw covers the bin opaquely (needs knowing the draw's
  coverage and opacity: CA's backdrop draw is blended);
- dirty regions (`M9_DIRTY_REGIONS=1`), which cut the sysmem bytes directly and do not need GMEM.

Next boot: leave GMEM off (default). The probe's new timing lines (they run on every boot) measure
GMEM against memory with working timestamps; `M9_GMEM=1` now keeps only fetch-free, restore-free passes
of at most 96 draw-bins in GMEM (blur steps, small offscreen targets) and should be neutral; run it once
only to confirm that.

## 9. Small offscreen targets (OCEANMETAL_GMEM_SMALL, written, not booted)

§8's losses are all per bin: every draw replayed in 36 bins, a resolve of 36 bins per fetch draw, a restore of
the whole swap surface. A target that fits in GMEM has none of them. `OCEANMETAL_GMEM_SMALL=N` (1..8, default
0; `-[MTLDevice oceanSetGMEMSmall:]`), with any `OCEANMETAL_GMEM` mode, 0 included: a pass into an offscreen
texture (not an IOSurface: no swap surface, no scanout copy) whose draws' area needs at most N bins is
recorded and runs in GMEM. Load is allowed (one restore of a small target), framebuffer fetch only in a single
bin (one resolve of the small target per fetch draw), no draws x bins limit (N bounds the replay). The other
modes' rules are unchanged for every other pass. Counters: `-oceanGMEMCounters:count:` entries 8 and 9
(passes taken by this rule, their bins). Bins (§3.2): 128x256 BGRA8 is one, 256x256 two, 720x1520 / 4 =
180x380 three.

mtl-probe `GMEM small` (mtl-probe-ca.c `ca_gmem_small`) compares in memory against the rule at N = 2 for
128x256, 180x190, 256x256 and 360x380 BGRA8 (a Clear and a Load pass of 50 layers each, 0 pixels may differ;
the last size is left in memory by the rule) and times both. docs/60fps-plan.md §10.6 has the expected gain
and the A/B.

Boot 168 (OCEANMETAL_GMEM_SMALL=2 in backboardd): Control Center's modules were clipped. A DontCare pass
over part of the target lost the pixels its draws leave alone: in GMEM the whole aligned area is resolved.
Such passes now restore first (`gm_finish`, count in `-oceanGMEMCounters:count:` entry 10;
`OCEANMETAL_GMEM_DONTCARE_LOAD=1`: every DontCare pass). The probe's `GMEM small` checks a scissored
DontCare pass and passes into a mip level against memory (docs/60fps-plan.md §10.7).

