# 60 fps plan: backboardd on OceanMetal (Adreno 506, Moto G7 Power)

Status 2026-12-28. This is a plan made from boot 115's measurements; section 8 adds boot 144 and the
changes made from it, section 9 boot 147's large textured passes (TILE5_3 copies, samplers), section 13 items 5 and 6 (GPU blits, framebuffer-fetch barriers), section 14 where the frame time goes between the encode, the GPU and the panel (frames in flight, xnu 2180-2181), section 15 the driver CPU per draw and per commit (boot 167 onwards). The analysis script is `tools/ocean-frame-budget.py`, which only reads files.

Sources:
- the boot 115 log `device-info/logs/live-20261228-072639.txt`;
- the UI run `device-info/ui-runs/20261228-073022/report.txt` (kernel 2082-2101, `oceangpufreq=304`,
  i.e. 400 MHz held; Gold at 1401.6 MHz; `--m9-specialised` payload, `OCEANMETAL_FRAMELOG_S=2`);
- boots 89-92 (DVFS sweep, ca-swap) and 103-114 (mtl-probe CA frame) in PORTING-PLAN.md;
- docs/gpu-dvfs.md, docs/metal-m10.md, docs/metal-shader-perf.md, docs/m9-bringup.md, docs/gpu-uapi.md;
- xnu 2102 (present on completion; not booted yet).

**Answer in short.**
- Boot 115 runs at 25-35 swaps/s. The cause is the render thread, not the GPU clock: encode plus
  submit plus SwapEnd come to 15-25 ms, so CoreAnimation (CA) misses every other 60 Hz tick. Busy
  screens are black because their command buffer overflows.
- After xnu 2102 the GPU *window* (14-24 ms) becomes the limit. Most of that window is not shader
  work. It holds:
  - the 4.4 MB render-target cache clean inside the submit;
  - the post-GPU invalidate;
  - CPU blit steps in the middle of the command buffer;
  - per-draw framebuffer-fetch drains;
  - queueing.
- A higher GPU clock saves only 8-22 % of the GPU time at 725 MHz. 400 MHz is enough for lock, home,
  app switcher and Settings once those overheads leave the window. 510-560 MHz is cheap margin.
  Control Center, Settings scroll and the keyboard need their GPU work cut by about 30 % *and* the top
  level.
- Order of work:
  1. growable command buffers (correctness);
  2. 2102 pacing;
  3. take CPU work out of the GPU window and the submit;
  4. drop `CA_FORCE_RESOURCE_SYNC`;
  5. GPU blits / fewer barriers;
  6. surface reuse, then dirty regions;
  7. GPU DVFS S2-S6;
  8. Gold at 1.8 GHz;
  9. GMEM last.

---

## 1. What the stat lines contain

These definitions come from the code (`tools/oceanmetal/cmdbuf.c` `fl_frame`, `s_submit`, `s_retired`).
They matter for the budget.

| field | from | to | includes |
|---|---|---|---|
| encode | first render encoder of the command buffer (`t_enc0`) | `commit` | CA's own CPU work while it encodes, the driver's per-draw work, **CPU waits inside the window** (`CA_FORCE_RESOURCE_SYNC`: `finish_image` waits for completion). It does not include CA's work before the first encoder, the swap-surface `IOSurfaceCreate`, or the texture import |
| submit ioctl | around `OGPU_SUBMIT2` | | the kernel's clean + invalidate of every listed IOSurface (about 1 ms for the 4.4 MB render target; docs/gpu-uapi.md K5) |
| GPU | just **before** the first submit ioctl (`t_gpu_start`) | retirement on the completion thread | the submit ioctl, waiting behind earlier submits, the GPU itself, **CPU blit steps between GPU ranges** (blit.c copies on the CPU, docs/metal-m10.md rule 3), the fence IRQ and the thread wake, the post-GPU `OGPU_SYNC_INVAL` of the render target (about 1 ms) |
| wait | `commitAndWaitUntilSubmitted` calls that blocked until completion | | failed command buffers always block (rule 3); so do frames that wrote a copied (not imported) surface |
| errors | command buffers that failed | | they submit nothing (GPU about 0.1 ms) but paid the full encode |
| SWEET FPS | swaps per second | | `late` = came after the tick; `came X us after the tick` = one sample |
| OCEAN FB (CPU copy) | per 300 frames | | SwapEnd (GPU wait + 5.5 MB invalidate on CA's render thread, before 2102), the CPU copy (3.0-3.4 ms), present latency |

So "GPU ms" is an upper bound on GPU execution. Per completed frame:

    GPU exec ≈ GPU − submit − 1 ms

The 1 ms is the post-GPU invalidate. What remains still includes queueing and CPU blit steps. Section 5
asks for a per-submit timestamp from the GPU's always-on counter, which would remove this uncertainty.

## 2. Per-frame budget (boot 115, 400 MHz, Gold 1.4 GHz)

Command:

    tools/ocean-frame-budget.py device-info/logs/live-20261228-072639.txt \
        --report device-info/ui-runs/20261228-073022/report.txt --md

GPU and submit are per *completed* frame; encode is per frame.

| step | frames ok/err | draws | encode ms (max) | submit ms | GPU ms (max) | blocking waits n × ms | swaps/s | late % | gap max ms | failures |
|---|---|---|---|---|---|---|---|---|---|---|
| 01 lock screen | 143/0 | 7 | 5.5 (143) | 2.58 | 15.9 (104) | 10 × 18.9 | 31.9 | 80 | 106 | 8 handlers dropped |
| 02 unlock | 52/0 | 45 | 13.1 (91) | 2.50 | 15.9 (28) | 4 × 13.7 | 25.0 | 100 | 117 | - |
| 03 home pages | 40/85 | 68 | 12.4 (74) | 2.25 | 16.1 (21) | 87 × 1.2 | - | - | - | cb full 93 |
| 04 Control Center | 19/8 | 56 | 11.2 (18) | 2.05 | 22.1 (27) | 9 × 3.6 | 19.7 | 100 | 331 | cb full 67 |
| 05 notifications | 0/83 | 76 | 13.5 (27) | - | - | 83 × 1.1 | 36.9 | 100 | 40 | cb full 67 |
| 06 app switcher | 99/18 | 54 | 9.4 (32) | 2.30 | 16.3 (31) | 25 × 5.0 | 24.3 | 98 | 434 | - |
| 07 open Settings | 15/0 | 48 | 7.5 (13) | 1.92 | 12.7 (14) | 0 | 26.7 | 96 | 69 | cb full 18 |
| 08 Settings scroll | 18/214 | 71 | 11.7 (37) | 5.09 | 24.5 (29) | 216 × 1.4 | 25.5 | 76 | 498 | cb full 201 |
| 09 keyboard | 1/115 | 74 | 13.9 (42) | 2.38 | 41.8 (1 frame) | 115 × 1.5 | 24.3 | 86 | 466 | cb full 107 |
| 10 back home | 224/94 | 54 | 12.7 (183) | 2.34 | 18.0 (62) | 108 × 3.6 | 28.8 | 97 | 359 | cb full 76, tex table 20, 114 handlers dropped, ENOSPC 14 |

Notes on the table:
- The lock-screen window starts at backboardd's first frame, so its maxima are boot frames.
- In the steady state, CA makes one command buffer per displayed frame. In unlock, frames are 51 per
  2 s and swaps 21-30 per s.
- The busy screens (Control Center, Notification Center, Settings, keyboard) do 70-80 draws and about
  49 000 dwords per frame against a 49 152-dword stream (`IB_MAX_DW`). That is about 650 dwords per
  draw; the 50-draw host bench does 275.

**Critical path.** There are three stages per frame, and each must stay under 16.7 ms. They overlap
only where noted.

1. **CA render thread (serial).** It runs CA's pre-encode work (unmeasured), then encode, then the
   submit ioctl, then any blocking wait, then SwapEnd. With 2 swap pages, `can_update_`'s SwapWait
   also waits until the page from two frames back has been copied.
2. **GPU (overlaps the next frame's encode).** The submit is asynchronous: the next encode starts
   while the GPU runs, and `commitAndWaitUntilSubmitted` returns at Scheduled (API 3 rule).
3. **Present (on its own thread with 2102; at the tick before 2102).** Fence wait, then a 5.5 MB
   invalidate (about 1 ms), then the CPU copy (3.0-3.4 ms avg, max 11 ms).

| step | render thread now (enc + sub + wait share + SwapEnd) | with 2102 (SwapEnd 0) | GPU window | GPU exec est. | present | bound now → with 2102 | vsync fps now → with 2102 |
|---|---|---|---|---|---|---|---|
| 01 lock screen | 14.9 = 5.5 + 2.6 + 1.3 + 5.5 | 9.4 | 15.9 | 12.3 | 4.3 | 15.9 → 15.9 (GPU) | 60 → 60 |
| 02 unlock | 22.1 = 13.1 + 2.5 + 1.1 + 5.5 | 16.6 | 15.9 | 12.4 | 4.3 | 22.1 → 16.6 (CPU) | 30 → 60 (no margin) |
| 03 home pages | 22.2 = 12.4 + 2.2 + 0.8 + 6.8 | 15.4 | 16.1 | 12.9 | 4.3 | 22.2 → 16.1 (GPU) | 30 → 60 (no margin) |
| 04 Control Center | 20.0 = 11.2 + 2.0 + 1.2 + 5.5 | 14.5 | 22.1 | 19.1 | 4.3 | 22.1 → 22.1 (GPU) | 30 → 30 |
| 05 notifications | 20.0 = 13.5 + 0 + 1.1 + 5.5 | 14.6 | none completed | ? | 4.3 | 20.0 → ? | 30 → ? |
| 06 app switcher | 17.6 = 9.4 + 2.3 + 1.1 + 4.8 | 12.8 | 16.3 | 13.0 | 4.0 | 17.6 → 16.3 (GPU) | 30 → 60 (no margin) |
| 07 open Settings | 14.9 = 7.5 + 1.9 + 0 + 5.5 | 9.4 | 12.7 | 9.8 | 4.3 | 14.9 → 12.7 | 60 → 60 |
| 08 Settings scroll | 23.6 = 11.7 + 5.1 + 1.3 + 5.5 | 18.1 | 24.5 | 18.4 | 4.3 | 24.5 → 24.5 (GPU) | 30 → 30 |
| 09 keyboard | 19.4 = 13.9 + 2.4 + 1.5 + 1.7 | 17.8 | 41.8 (1 frame) | ? | 4.4 | 41.8 → 41.8 | 20 → 20 |
| 10 back home | 24.9 = 12.7 + 2.3 + 1.2 + 8.6 | 16.2 | 18.0 | 14.7 | 4.4 | 24.9 → 18.0 (GPU) | 30 → 30 |

The model checks out against the data. It predicts 30 fps for most steps today, and the kernel saw
25-32 swaps/s. The swaps above 30 are uneven ticks: the old tick re-armed after its copy, at about
50 Hz.

With `--swapend none` the script prints the 2102 columns.

**Targets for robust 60 fps.** The render thread must leave room for CA's unmeasured pre-encode work.

| stage | target per frame |
|---|---|
| render thread | ≤ 12 ms (encode ≤ 9, submit ≤ 1, no blocking waits) |
| GPU exec | ≤ 13 ms (a 14 ms window) |
| present thread | ≤ 10 ms |

## 3. GPU: how the time scales with the clock, and the clock 60 fps needs

**Data points.**

- **ca-swap** (boot 92 vs earlier 19.2 MHz runs): a clear plus one full-screen quad takes 4.3 ms at
  400 MHz and 19.1 ms at 19.2 MHz. Fitting `T = a + b/f` gives:
  - a = 3.55 ms that does not scale with the clock;
  - b = 298 ms·MHz, about 0.3 M core cycles: 0.75 ms at 400 MHz.

  The fixed share at 400 MHz is therefore **F = 0.83**. It is made of:
  - the 2 × 4.4 MB of DDR traffic of sysmem bypass rendering (the clear writes the target; the blended
    quad reads and writes it);
  - submit and fence latency;
  - the invalidate.

  A full-screen layer is memory- and latency-bound, not ALU-bound.
- **The boot 89 triangle stream:** 712 µs per submit at 19.2 MHz, about 300 µs at ≥ 133 MHz. So one
  submit-to-fence round trip costs about 0.3 ms whatever the clock is. Every synchronous wait pays at
  least that.
- **mtl-probe, 50 image layers** (boot 103): 7.0 ms GPU at 400 MHz. That is about 0.1 ms per 128×128
  layer plus one full-screen wallpaper.
- **The hot CA shaders** (docs/metal-shader-perf.md §6) are 5-41 issue slots with 1024 fibres in
  flight. ALU per pixel is small. The per-pixel cost is DDR: in sysmem bypass, every blended or
  framebuffer-fetch pixel is read and written through the CCU.

**What does not scale with the clock in backboardd's window:**
- the submit (2-2.6 ms, CPU);
- the post-invalidate (about 1 ms, CPU);
- CPU blit steps (CPU);
- DDR traffic (bus vote: BIMC 768 MHz at level 4, 844.8 at level 3, 931.2 at levels 0-2);
- one per-draw drain per framebuffer-fetch draw (`oa5_emit_fb_read_barrier`: CCU flush + WFI, then a
  UCHE invalidate + WFI for continued draws).

**Projected GPU window per completed frame.** The model is `T(f) = T400 × (F + (1 − F) × 400/f)`. The
script's `--fixed-frac` output, at 725 / 650 / 560 / 510 MHz:

| step | GPU window @400 | F = 0.5 | F = 0.83 | GPU exec est. @400 → @725 (F 0.5 .. 0.83) |
|---|---|---|---|---|
| lock screen | 15.9 | 12.3 / 12.8 / 13.6 / 14.2 | 14.7 / 14.9 / 15.1 / 15.3 | 12.3 → 9.5 .. 11.4 |
| unlock | 15.9 | 12.3 / 12.8 / 13.6 / 14.2 | 14.7 / 14.8 / 15.1 / 15.3 | 12.4 → 9.6 .. 11.5 |
| home pages | 16.1 | 12.5 / 13.0 / 13.8 / 14.4 | 14.9 / 15.1 / 15.4 / 15.5 | 12.9 → 10.0 .. 11.9 |
| Control Center | 22.1 | 17.1 / 17.8 / 18.9 / 19.7 | 20.4 / 20.6 / 21.0 / 21.3 | 19.1 → 14.8 .. 17.6 |
| app switcher | 16.3 | 12.7 / 13.2 / 14.0 / 14.6 | 15.1 / 15.3 / 15.5 / 15.7 | 13.0 → 10.1 .. 12.0 |
| open Settings | 12.7 | 9.9 / 10.3 / 10.9 / 11.4 | 11.8 / 11.9 / 12.1 / 12.3 | 9.8 → 7.6 .. 9.1 |
| Settings scroll (18 ok frames) | 24.5 | 19.0 / 19.8 / 21.0 / 21.9 | 22.7 / 22.9 / 23.3 / 23.6 | 18.4 → 14.3 .. 17.0 |
| back home | 18.0 | 14.0 / 14.6 / 15.5 / 16.1 | 16.7 / 16.9 / 17.2 / 17.4 | 14.7 → 11.4 .. 13.6 |

**Clock needed per screen** (GPU exec ≤ 13 ms, after the non-GPU items of §4 leave the window):
- **lock screen, open Settings, app switcher: 400 MHz** (already enough).
- **unlock and home: 400 MHz works with no margin; 510-560 MHz gives about 1-2 ms of margin.**
- **back home: 510-650 MHz.**
- **Control Center and Settings scroll: 725 MHz plus about 15-30 % less GPU work.** The clock alone
  gives 14.3-17.6 ms. The needed cuts are blur / backdrop copies and barriers (§4 items 5-6).
- **keyboard and notifications:** unknown until their frames complete (growable command buffers).

**Are 510-725 MHz (2088) or the governor (2089) needed?**
- The stock levels give margin, not the fix. Under the F range they save 8-22 % of the GPU time.
- They are cheap: the code exists and only test boots are needed. So run them in parallel with the
  driver work.
- At 37-40 °C on TSENS 15 at 400 MHz there is thermal room.
- The governor is a power feature, not a performance one. For 60 fps, hold the top passing level
  (`oceangpufreq=30N`). After S8, use `oceangpufreq=4` with the top level as cap; it must reach the
  cap within 2-3 16 ms windows of an animation start (§8.3 S7/S8 check this).
- What the measurements must settle is F itself (§5, boot B). If F is close to 0.83 on the real UI,
  the bus vote matters more than the core clock. Stock allows bus index 10 (931.2 MHz BIMC) from
  level 2 up, and up to index 10 at level 3 (range 6..10). That is still within the stock table.

**Staged unlock of 510-725 MHz** (docs/gpu-dvfs.md §8.3, one boot each). Base boot-args as in boot 115
(`oceangpu=6 oceansmmu=1 oceanrecover=1 oceanmetal=1 oceangpuallow=1 oceanrpm=1 sweetfb_hz=60
sweetfps=1`). Needs xnu 2094 (R1-R4 fixed). The phone is on USB power, battery above 50 %, on a hard
surface, not in a case. After each boot run
`tools/ocean-dvfs-check.py $(ls -t device-info/logs/live-*.txt | head -1)`, and move on only on PASS.

| boot | boot-args | gate (checker PASS plus) | then also run |
|---|---|---|---|
| S1 | `oceangpufreq=2` | sweep `8 7 6 5 4 5 6 7 8`, ≤ 1 %, `sweep done 19.2-400` | - |
| S2 | `oceangpufreq=2 oceangpumax=3` | `gpll3 -> 510 MHz (VCO 1020) ... locked`, `/2` check 255 ok, 510 within 1 %, TSENS < 60 °C | - |
| S3 | `oceangpufreq=303 oceangpumax=3` | hold ok at level 3, TSENS < 70 °C over ≥ 10 min | **the full UI scenario** (§5 boot C): GPU at 510 for the F fit |
| S4 | `oceangpufreq=2 oceangpumax=2` | `cx vlvl 0x140 ack`, `/2` check 280 ok | - |
| S5a / S5b | `oceangpufreq=2 oceangpumax=1`, then `=0` | `cx vlvl 0x180 ack`, `/2` checks 325 / 362.5, 650 / 725 within 1 %, `sweep done 19.2-650` / `-725` | - |
| S6 | `oceangpufreq=300 oceangpumax=0` | hold ok at level 0; checker `--max-c 100`; 10-20 min of the UI scenario in a loop | **the UI scenario at 725** |
| S7 | `oceangpufreq=4` | `gov: on`, all `: 0`, 10 s summaries, no `busy counter did not move` | the UI scenario: summaries show the cap during swipes |
| S8 | `oceangpufreq=4 oceangpumax=3`, then `=0` | as S7, time at 510 (and 560-725) under load, back to 19.2 when idle | the UI scenario |

**Stop conditions** (go back to the last passing boot-args; docs/gpu-dvfs.md §8.4):
- any checker FAIL, `did NOT lock`, a `WRONG` /2 check, an RCG that did not take, or a measured clock
  more than 1 % off;
- no `sweep done` / `holding level` line (freeze or reboot): read the probe lines and the last level
  line before any retry;
- TSENS 15 ≥ 95 °C outside S6, or ≥ 100 °C in S6;
- any RPM NACK / `no ACK` / `late answer` line, or USB / eMMC / display errors after a CX or bus vote;
- a GPU recovery or timeout in a stage whose previous stage had none;
- for the UI runs: more `errors` or `OCEAN GPU: ... hang` lines than the 400 MHz run of the same
  scenario.

Never change the table. Never pass a cap below 0. 725 MHz at CX 0x180 is the ceiling.

## 4. Remaining work ranked by fps gain per effort

Gains are per frame against the §2 budget. Effort: XS (a boot-arg or payload option), S (≤ 1 day),
M (a few days), L (a week or more).

| # | item | what it fixes (data) | gain | effort / risk | depends on |
|---|---|---|---|---|---|
| 1 | **Growable command buffers**, plus the texture-table arena, more than 16 completed handlers, and GPU handle pressure | Control Center, Notification Center, Settings and keyboard frames fail: 70-80 draws × ~650 dw overflow the 49 152-dw stream (cb full 93-201 per step). Also 20 `no memory for the texture table`, **130 completed / scheduled handlers dropped** (CA's handlers never run: a correctness bug and a pacing risk), 14 ENOSPC (256 handles) | busy screens from **0 visible fps to the 30-60 of the rest**. Every failed frame also blocks in `commitAndWaitUntilSubmitted` (83-216 waits per step) | S-M. The simplest form splits the stream into a second SUBMIT2 range at a draw boundary (restore + sysmem prep again); an IB chain is the alternative. Make the handler list a growable array. Agent on it | - |
| 2 | **Frame pacing: xnu 2102** (present on GPU completion, fixed 60 Hz grid) | SwapEnd held CA's render thread 1.7-8.6 ms (GPU wait + invalidate); the tick ran at about 50 Hz and unevenly; 76-100 % of frames late, gaps of 250-498 ms | render thread −5 to −8.6 ms: unlock / home / app switcher / back home go from 30 to the GPU bound (§2) | XS: written, needs a boot. Risk: CA's display link on the new grid; SwapWait now waits for the present thread | - |
| 3 | **CPU work out of the submit and the GPU window**: a "GPU-only render target" hint in SUBMIT2 (skip the kernel clean + invalidate of a surface the CPU never wrote), no post-GPU `OGPU_SYNC_INVAL` for swap surfaces (the present thread invalidates anyway, and the GPU copy needs none) | submit 1.9-2.6 ms (5.1 in scroll) on the render thread; about 1 ms more in every GPU window | render thread −1 to −2 ms; GPU window −2 to −3 ms | S-M (uapi flag; kernel and driver). Risk: a CPU writer the hint misses. CA's swap surfaces are written only by the GPU (OceanMetal's `replaceRegion:` and CPU blits must clear the hint). **Written: xnu 2170 + driver (API 5), §12.1, not booted** | - |
| 4 | **Drop `CA_FORCE_RESOURCE_SYNC`** (measure first) | `finish_image` waits for completion inside the encode window. Each wait is ≥ 0.3 ms of round trip, plus waiting behind the previous frame's GPU work (up to 16 ms). This is the likeliest reason encode is 10-13 ms in backboardd vs 1.16 ms for mtl-probe's 50 draws | encode −2 to −8 ms if the waits are what they seem [inf: needs the wait counters of §5] | XS (payload option; add `M9_RESYNC=0` to `ocean-devpayload.sh`). Risk: image uploads racing the asynchronous submit (the reason it is on); the driver's rule 3 / 4 ordering should cover CPU blits. **Payload option and `frames3:` counters written, §12.2, not booted** | - |
| 5 | **GPU blits instead of CPU blit steps** (texture→texture copies as a textured-quad draw or CP_BLIT, the 2092 sequence) | blit.c runs `copyFromTexture:` on the CPU *between* GPU ranges. The GPU drains, the CPU copies (at about 1-2 GB/s), then the GPU restarts. CA uses `copy_surface` for offscreen and backdrop work (docs/metal-ca-compositing.md §1.5) [inf: backdrops for blur]. Blur screens are the slow ones: Control Center 22 ms, keyboard 42, scroll 24.5 | GPU window −2 to −6 ms on material screens (Control Center, Notification Center, dock, keyboard, app switcher) [inf] | M. Risk: low (same results; the M9 tests cover copies). **Done** for every copy (93b8351, §7); only `generateMipmapsForTexture:` is left on the CPU, 0.03-0.14 per frame (§13) | counters (§5) to confirm the blit count |
| 6 | **Fewer per-draw drains**: emit the framebuffer-fetch barrier (CCU flush + WFI + UCHE invalidate + WFI) only if the compiled FS really samples `fb_fetch_tex`, and only if the draw overlaps an earlier draw of the pass | CA's specialised FS take `[[color(0)]]`, so `FB_FETCH` is set even where the code does not read it (`TimgA2Xhf_Isrc` is `bary`, `samb t#3`, `end`). Each barrier drains the GPU: 45-79 draws per frame | GPU −1 to −4 ms (est.: 50 drains × 20-80 µs) | S (offline check with shstats / the cache flags, then an emitter flag). Risk: a missed fb read, which shows up as wrong pixels in the M8/M9 checks. **Done**: the FS check in 93b8351 (§7), the overlap test and `shstats.py --fb` in §13 | - |
| 7 | **Surface reuse** (CA's swap pool: 2 surfaces instead of one per frame) | `SWEET SURF: census` +32 made per census window: still a new 720x1520 surface for nearly every frame after 2093. Each frame pays `IOSurfaceCreate` + `OGPU_IMPORT` (1140 SMMU pages) + zero-fill + the K5 clean of fresh pages, outside the measured encode. Handle churn (ENOSPC 14) | render thread −2 to −4 ms [est., unmeasured]; enables item 9 | M (find the key that still mismatches: protection round-trip after 2093, pixel format, the passthrough bit; docs/m9-bringup.md §13). Agent on it | - |
| 8 | **GPU clock 510-725 MHz** (S2-S6; governor S7-S8 later) | GPU window 13-24 ms at 400 | GPU −8 to −22 % (−1 to −5 ms) | XS-S per boot (code exists, 2094 review fixes). Risk: CX/bus votes (staged, stop conditions in §3) | - |
| 9 | **Dirty regions** (`M9_DIRTY_REGIONS=1`) | CA redraws the whole 720x1520 every frame | GPU in proportion to the damage. Large for the clock tick, typing, the cursor and small animations; **none** for swipes, scrolls and unlock (full damage). Mostly power, plus margin while typing | XS (payload option) | item 7 (damage is tracked per buffer) |
| 10 | **Gold 1401.6 → 1804.8 MHz** (stock max, corner 7, open-loop voltage from fuses ≤ the 990 mV ceiling, APM switch at 875 mV, mem-acc; PORTING-PLAN "Gold cores to 1.8 GHz") | CA's encode (most of the 10-13 ms is CA's own CPU work), SpringBoard / Settings commits, the present thread's copy | ×1.2-1.29 on CPU-bound work: encode −2 to −3 ms | **Done (2155, boots 155-156)**: 1804 MHz at 990 mV, peak 54 C, UI mean 29.9 -> 33.5 fps | - |
| 11 | **Panel path**: the GPU copy (`oceanfbgpu=1`, 2092) instead of the CPU copy | the present thread: 1 ms invalidate + 3.0-3.4 ms copy (max 11) per frame on a CPU core (about 25 % of one core at 60 fps; it competes with CA and the app on 4 cores) | CPU −4.3 ms per frame off the critical cores. The GPU gains about 1.5-2 ms of blit (8.8 MB) in exchange. Use it on CPU-bound screens; keep the CPU copy while GPU-bound | XS (boot-arg exists; single-layer frames only). Direct scanout (moving the panel's scan address, no copy, no tearing) needs MDP access ocean does not have: research, L | item 2 |
| 12 | **GMEM rendering** (binning) | sysmem bypass: every blended / fb-fetch pixel goes to DDR. GMEM on the A506 is 136 KB (Mesa), so 720x1520 BGRA needs ≥ 33 bins | large for overdraw-heavy screens; uncertain for 50-80 draws × 33 bins of CP work | L. Risk: a new render path, and resolve clipping (docs/metal-m10.md "nothing written past the last row"). Consider it only for the small blur downsample targets first | items 5-6 |

**Expected path to 60 fps**, from the §2 numbers. These are estimates and must be re-measured after
each step.
1. **Items 1 + 2.** Every screen draws. Lock screen and open Settings reach 60. Unlock, home and app
   switcher reach 60 with no margin. Control Center, scroll and back home stay at 30, GPU-bound.
2. **Items 3 + 4.** The render thread falls to about 8-12 ms (target met). The GPU window falls by
   2-3 ms: unlock / home / app switcher / back home reach 60 with margin.
3. **Items 5 + 6 + 8 (725 MHz).** The GPU work on material screens falls by 3-10 ms. Control Center
   and Settings scroll come to about 11-15 ms, which is 60 or close to it.
4. **Items 7, 9, 10, 11** make it robust: CPU margin, power and typing. Item 12 only if a screen is
   still GPU-bound after item 3.

## 5. Measurements for the next boots

Run every UI scenario with `tools/ocean-usblog.sh` running. Then:

    tools/ocean-ui.py run                       # default scenario, tools/ocean-ui-default.txt
    R=$(ls -td device-info/ui-runs/*/ | head -1)report.txt
    L=$(ls -t device-info/logs/live-*.txt | head -1)
    tools/ocean-frame-budget.py "$L" --report "$R" --md
    tools/ocean-dvfs-check.py "$L"              # every boot with oceangpufreq

**Stat lines to compare per step** (the same 10 steps as boot 115):
- `oceanmetal[... backboardd]: frames:`: errors → 0; GPU per ok frame; encode; submit ioctl; waits;
  draws/frame.
- `SWEET FPS:`: swaps/s, late, longest gap. With 2102 also the new `N shown; SwapWait N, avg U max U
  us`.
- `OCEAN FB: 300 frames by CPU copy: present latency ... (SwapEnd to copied once the GPU finished ...)`
  and `SwapEnd avg` (expect about 0 with 2102). With `oceanfbgpu=1`, the `by GPU copy` line.
- `SWEET SURF: census: N surfaces alive (M made, F freed)`: M per 2 s ≈ frames means no reuse yet; M
  flat means item 7 works.
- Counts of `command buffer will fail`, `more than 16: dropped`, `ENOSPC`, `fc-miss`.
- `OCEAN GPUFREQ: hold level N: tsens15` (temperature per step).

**Boots in order:**

| boot | change | boot-args / payload | compare |
|---|---|---|---|
| A | xnu 2102 + growable command buffers (when ready) | as boot 115 | §2 table: render thread −SwapEnd; Control Center, Notification Center, Settings and keyboard get ok frames; SWEET FPS late % and gaps fall; fps per step |
| B | **clock scaling, the F fit** | three boots of the same scenario at `oceangpufreq=304`, `=305` (320 MHz), `=306` (200 MHz) | `tools/ocean-frame-budget.py --compare L4:R4:400 --compare L5:R5:320 --compare L6:R6:200 --md` gives a, b and F per step, and the lowest level ≤ 14 ms. If F > 0.7, prioritise items 3, 5, 6 and the bus vote over the clock |
| C | S2-S3 (510 MHz) | §3 table; the scenario during S3 | add the 510 run to `--compare`: the fit must predict it within about 10 % |
| D | `CA_FORCE_RESOURCE_SYNC` off (item 4) | payload `M9_RESYNC=0` (§12.2) | encode per step; wait counters (`frames3:`, §12.2); any image corruption in the step screenshots |
| E | GPU copy (item 11) | `oceanfbgpu=1` | `OCEAN FB: GPU copy self-test ... PASS`, the `by GPU copy` line, GPU per frame (+1.5-2 ms expected), fps on CPU-bound steps |
| F | S4-S6 (560-725) | §3 table; the scenario at `oceangpufreq=300` | `--compare` with all levels; TSENS over a 10-20 min loop of the scenario |
| G | dirty regions (item 9), after item 7 | `M9_DIRTY_REGIONS=1` | GPU per frame on the lock screen (clock tick) and the keyboard (typing) |

**Counters to add before boot B** (small driver / kernel changes, so the budget stops being an
estimate):
1. In the `frames:` line or a `frames2:` line next to it:
   - `blit steps/frame` and their CPU ms (blit.c `record`);
   - `fb barriers/frame` (`oa5_emit_fb_read_barrier` calls);
   - `render passes/frame`;
   - `waitUntilCompleted` calls and their ms per frame (`om_perf` `wait_calls` / `wait_ticks`
     exist);
   - driver encode ms per frame (`draw_ticks` + `set` / `cb_new` / `renc_new`), against the
     encode window. That splits CA's CPU time from ours.
2. **GPU execution time per submit.** Have the kernel's SUBMIT2 bracket each IB with `CP_REG_TO_MEM`
   of `RBBM_ALWAYSON_COUNTER` (0x4d2) at the start and end. Log `GPU exec avg A max M ms, queued avg
   Q ms` per 2 s. This turns "GPU window" into exec + queue + CPU.
3. The DVFS hold line (`hold level N: tsens15 ...`) also prints the RBBM busy % since the last line
   (the counters 2089 sets up). Busy % × window / frames is a second GPU-exec estimate.
4. The swap-surface time: `IOSurfaceCreate` + `newTextureWithDescriptor:iosurface:` + `OGPU_IMPORT`
   ms per frame (surface.c), to size item 7.

## 6. Uncertainties

- F for the real UI is unknown. The 0.5-0.83 range is a model, bounded by ca-swap. Boot B measures
  it.
- That CPU blit steps are in CA's per-frame path is an inference, as is how much of the 10-13 ms
  encode is `CA_FORCE_RESOURCE_SYNC` waits. Counter 1 settles both.
- Settings scroll and keyboard GPU numbers come from 18 and 1 completed frames. They may be the
  non-scrolling frames.
- The lock-screen window includes the boot frames; its 7-draw 15.9 ms GPU window is the clearest sign
  that the window is mostly not draws.
- The CPU model assumes 2 swap pages and CA rendering on the display-link tick. A render thread over
  16.7 ms costs a whole tick.
- Thermal: 37-40 °C at 400 MHz held. The levels above 400 MHz have never run on this phone.

## 7. Driver defects fixed after boot 119 (tools/oceanmetal)

- **Completion / scheduled handlers**: any number per command buffer, in order (om_hlist.h; the
  old fixed 16 dropped 130 in boot 115 and 137 in boot 119). Host check: hlist-host.c.
- **Framebuffer-fetch barrier** only when the FS's code samples a `[[color(n)]]` slot
  (oa5_fs_reads_fb: sam.s2en or a plain t#23..30, unless mkcache.py's fb_reads proved it unread,
  `OSC_F_FB_UNREAD`). In the current cache 1262 of the 2263 FB_FETCH entries (the specialised
  image layers among them) read only plain t#: no drain for them; a rebuilt cache drops 27 more.
  Checks: m8-host `pass` (fetch / unread pairs), the mkcache.py fb_reads self-test.
- **GPU blits**: copyFromTexture: (all forms), buffer -> buffer and buffer <-> texture run on the
  2D engine (CP_BLIT, Mesa's fd5_blitter sequence, om_blit2d.h) inside the GPU stream. CPU steps
  remain for odd texel sizes, bases / pitches not 64-byte aligned, repacked IOSurface planes,
  coordinates past 16383, overlapping buffer copies, fills and mipmaps.
  `OCEANMETAL_BLIT_CPU=1` restores the CPU path. Checks: blit2d-host.c, b2d-check.py.
- **Handle pressure**: an OGPU_ALLOC that fails for want of handles / memory frees the pools
  (idle imports, pooled streams and arenas), then waits up to 100 ms for in-flight command
  buffers to retire, and retries, before nil. The arena pool is 32, and an arena that cannot be
  made is recycled from the pool once in-flight work retires (boot 119's 21 "no memory for the
  texture table" frames were ENOSPC on the 64 KB arena). The frames line ends in
  `GPU handles N (peak P, kernel limit 256 for all)`. Sub-allocation of the small ones: see
  "GPU memory" below.
- **GPU memory (boot 125, the first with the lock-screen wallpaper)**. Boot 125
  (`device-info/logs/live-20261228-091542.txt`, UI run `device-info/ui-runs/20261228-092003`) fell
  to 2-7 fps on most screens (boot 120, no wallpaper: 20-50). Census from the log:
  - Handles 18 -> 112 (lock screen) -> 166 -> 256 (all of them) after the UI run's screens; the
    usage line at 256 said `allocs 251 26.2 MB, imports 5 21.7 MB`: ~100 KB per allocation, almost
    all CA's small buffers / textures and our 64 KB set*Bytes arenas; only ~50 MB in use. At 256
    the arena path waited 2 s per frame ("arena: no new buffer ... none came free within 2 s").
  - The 17 ENOMEMs (4718592, 6365184, 7225344, 9338880 bytes: wallpaper-sized textures, 1536-pixel
    rows) were not the 128 MB pool: they came with 37 MB in use, right after kernel lines
    `vm_page_find_contiguous(num=570): found 0 pages ... scanned 91693 pages ... zone_gc called`,
    twice per ioctl. OGPU_ALLOC is `kmem_alloc_contig`, and after boot memory is too fragmented for
    a 9 MB run. Each failure cost two full scans in the ioctl, then om_life_relief's 100 ms wait,
    and the retries failed the same way: 513 reliefs, frames of 50-115 ms.
  - No leak found: every handle path frees (res_destroy at -dealloc after the command buffers that
    used the resource retired; imports through the cache with orphan / age / cap eviction; streams
    and arenas pooled with caps). The count grew with the number of distinct small resources CA
    keeps (its texture / buffer caches per screen), one handle each.
  - CoreAnimation asked the device only for `maxBufferLength` (from MTLAddDevice) in boot 125: it
    does not size its caches from `recommendedMaxWorkingSetSize` / `currentAllocatedSize`. They are
    implemented now anyway (128 MB; this process' live buffer / texture bytes), and
    `maxBufferLength` is 16 MB (what new_buffer accepts) instead of the 256 MB placeholder.
  Changes (objects.c res_backing, om_slab.h, life.c):
  - **Slabs**: buffers and textures of 64 KB or less take 4 KB units of shared 1 MB OGPU_ALLOCs
    (om_slab.h: first fit, fullest slab first, one spare empty slab per cache mode, the rest freed;
    reuse at -dealloc is safe because command buffers retain what they use until retired). Boot
    125's 251 allocations become a handful of handles (slab-host.c: 7). `OCEANMETAL_SUBALLOC=0`: off.
  - **IOSurface backing**: textures of 1 MB or more (`OCEANMETAL_SURF_BACKING=BYTES`, 0 off) live
    in an IOSurface of our own, imported outside the import cache (its pages through the SMMU: no
    contiguous memory, not in the pool), as 6728425 did for the scanout copy. Any other
    OGPU_ALLOC that fails with ENOMEM falls back to one too.
  - **No repeated stalls**: after a kernel ENOMEM, allocations at least that large fail at once for
    500 ms (no ioctl, no contiguous scan) and go to the IOSurface path; ENOMEM no longer frees idle
    imports (they are not in the pool); om_life_relief waits for in-flight work at most once a
    second, and empty slabs go in its round 0.
  - **Census**: a `census:` line follows every usage line (now every 20 s, `OCEANMETAL_USAGE_S`) and
    the first reliefs: buffers / textures / render-target textures with count, bytes and where they
    live (OGPU_ALLOC / slab / IOSurface), OGPU_ALLOC-backed ones by size, slabs (used of total),
    kernel ENOMEMs (and fast fails), IOSurface fallbacks, and handles split into resources and
    others (IOSurface textures' imports, streams, rings, timestamps). Each resource of 1 MB or more
    is logged once with its descriptor and backing (the first 48).
  - **Kernel 2105**: 1024 handles (768 per client, in OGPU_INFO's pad; the lines then say `kernel
    limit 768 for this client`), 256 MB pool, 1024 VA ranges. Headroom, not the fix.
  Next boot: the census lines; `GPU handles` should stay well under 100 for the same UI run; no
  `vm_page_find_contiguous ... found 0` lines from backboardd's allocations (an IOSurface instead:
  `resource of 1 MB or more ...: IOSurface of our own`); `OGPU_ALLOC failed` / `GPU handles /
  memory exhausted` / `arena: no new buffer` absent or rare; fps on the wallpaper screens back near
  boot 120's. SweetSurface's own census (`SWEET SURF: census: N surfaces alive`) grows by the
  backing surfaces (a few, 1-10 MB each).
- **Boot 131: the wallpaper in blocks** (`device-info/logs/live-20261228-100827.txt`,
  `build/boot131-lock.png`). Every layer now draws, but rectangles of it are black, shifted or show
  other parts of the picture; block edges are not on a fixed grid (half-res columns 126 / 311,
  rows 221 / 267 / 357 / 447 / 528 ...), some blocks have smeared rows or columns. Census: no
  ENOMEM failures, no nil resources; the large textures are IOSurfaces of our own (1271x1823,
  1326x1326, 1326x1160, 650x683, the 1380xN strips) and CA's offscreen targets (681x718, 720x724,
  828x828, new ones nearly every frame); 140-170 small textures in slabs.
  - **Most likely not the driver: the poster's HEIC decode.** CollectionsPoster decodes each HEIC
    layer through one 512x512 '420f' tile surface and one 512x512 BGRA tile surface into the full
    BGRA / L008 surfaces (`SWEET SURF: CollectionsPoster create` lines: for every image a full-size
    L008 + BGRA pair and then exactly one 512x512 420f + one 512x512 BGRA, reused for all 9-12
    tiles), with no hardware HEVC decoder (no AppleAVD, section 3 of wallpaper-statusbar.md) and no
    Metal device in that process. A tile whose decode fails leaves the previous tile's pixels in the
    reused tile buffer (content from elsewhere / shifted at the next tile's place) or zeroes (black);
    512 px of a 1326-wide layer shown 720 wide is ~280 device px, the block size seen. backboardd
    only copies those surfaces into its textures (replaceRegion:), so it would draw what it is given.
    The source surfaces are not in the log, so this is the leading hypothesis, not proven.
  - **A driver bug found on the way, fixed** (objects.c back_surf): a new IOSurface is zeroed by
    SweetSurface through its cached kernel mapping and nothing cleans it (OGPU_ALLOC does: od_alloc
    "the zeroes, for the GPU"; our own imports are not in SUBMIT2's list). back_surf marked the
    texture clean, so a texture the GPU writes first (CA's offscreen render targets, blit
    destinations) had dirty zero lines in the CPU caches: memory still held the recycled pages' old
    pixels, and the OGPU_SYNC_INVAL after the GPU wrote (clean + invalidate) or an eviction put
    zeroes over what the GPU drew. Now the texture starts dirty: res_flush cleans it before the
    GPU's first use (one clean, also covering CPU uploads), as back_slab does after its memset.
  - **mtl-probe BIGTEX** (mtl-probe-big.c, `--no-bigtex` to skip): BGRA8 / R8 at 1271x1823 and
    2048x2048 through the same path (`backing oo` = IOSurfaces of our own; `-oceanResourceBacking`),
    uploaded by replaceRegion: in 256x256 tiles, GPU-copied into a new texture, a new render target
    cleared, every pixel read back (wrong / zero counts, first wrong texel); with the M11 library the
    upload sampled at every third texel of every third row (every 16 KB page). Then "slab churn":
    48 64x64 slab textures replaced while their GPU copy runs.
  Next boot: `mtl-probe: BIGTEX PASS` (each case `blit: status 4, 0 wrong`, `clear ... 0 wrong`,
  `sample ... 0 wrong`, `slab churn ... 0 wrong`). If BIGTEX passes and the blocks stay, the GPU
  path is clear and the source is the decode: check with `OCEANMETAL_SURF_BACKING=0` and
  `OCEANMETAL_SUBALLOC=0` (blocks unchanged = not our memory paths), and by converting one
  wallpaper's HEIC assets to PNG (or another non-HEIC poster, wallpaper-statusbar.md 6.6): if the
  blocks go, it is the decode. A FAIL with `zero` counts in `blit` / `clear` would mean the cache
  fix did not take; wrong non-zero texels in `sample` with `backing o` would point at the import's
  page mapping.
- **Honest stats**: gputime.c's pass timestamps are on by default (`OCEANMETAL_GPU_TIME=0` turns
  them off; GPU blits are timed too), and a `frames2:` line follows each frames line: `GPU exec`
  (timestamps), the GPU window split into exec + submit ioctl + CPU steps + post-GPU sync + other
  (queueing, fence IRQ, wake-up), then per frame: render passes, fb-fetch barriers, blits on the
  GPU / CPU (CPU steps, ms), waitUntilCompleted calls (ms), the driver's encode ms of the encode
  window, IOSurface textures made (ms).
- **Failed command buffers say why**: the first encode-time failure (cb_fail) becomes the commit
  line's and -error's reason instead of "something the driver does not support". Boot 119's
  62-110 draw commits with that message were the texture-table (arena ENOSPC) failures.

## 8. Boot 144 (650 MHz held): where a frame goes, and three driver changes

Log `device-info/logs/live-20261228-143525.txt`, UI runs `device-info/ui-runs/20261228-143929/` and
`-144027/` (two passes of the default scenario; the table is the first). GMEM off, specialised
shaders, `OCEANMETAL_SWAP_EARLY=1`. Per step, frame-weighted over the 2 s windows of the `frames:`,
`frames2:` and `frame CPU` lines (ms per frame):

| step | windows (frames) | GPU exec | post-GPU sync | other | submit ioctl | GPU window | encode | driver draws (emitter) | commit | CA rest | draws | passes | fb barriers |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| 02 unlock | 2 (77) | 20.6 | 5.7 | 15.4 | 3.1 | 44.9 | 17.2 | 3.2 (1.5) | 6.1 | 12.8 | 55 | 9 | 7.9 |
| 03 home pages | 4 (77) | 25.3 | 6.7 | 2.6 | 4.5 | 39.1 | 22.8 | 8.2 (2.6) | 9.1 | 13.1 | 102 | 14 | 13.8 |
| 04 Control Center | 2 (55) | 28.4 | 9.5 | 3.1 | 5.1 | 46.2 | 30.5 | 11.0 (3.6) | 9.3 | 15.5 | 141 | 27 | 17.6 |
| 05 notifications | 2 (48) | 27.2 | 6.7 | 2.6 | 5.3 | 41.8 | 23.2 | 12.2 (4.5) | 8.8 | 9.1 | 187 | 32 | 20.5 |
| 06 app switcher | 3 (113) | 18.5 | 6.4 | 3.3 | 3.0 | 31.2 | 15.9 | 4.6 (1.7) | 7.1 | 9.9 | 74 | 13 | 11.8 |
| 07 open Settings | 2 (65) | 12.6 | 5.9 | 2.5 | 2.0 | 22.9 | 19.3 | 3.6 (1.2) | 4.6 | 9.9 | 45 | 11 | 6.8 |
| 08 Settings scroll | 4 (194) | 10.0 | 5.1 | 3.0 | 1.7 | 19.9 | 13.5 | 7.8 (2.5) | 3.3 | 3.7 | 126 | 20 | 7.3 |
| 09 keyboard | 3 (114) | 10.5 | 4.7 | 2.8 | 1.7 | 19.8 | 13.8 | 7.9 (2.2) | 3.3 | 3.7 | 109 | 18 | 7.2 |
| 10 back home | 2 (165) | 12.1 | 3.5 | 29.4 | 1.8 | 46.8 | 12.3 | 3.1 (1.0) | 4.4 | 7.0 | 52 | 9 | 7.5 |

(`commit` is the `frame CPU ... commit` field: -commit on CA's render thread, which pumps the
scheduler and so runs the pre-GPU cleans and the SUBMIT2 ioctl itself; `CA rest` is the encode
window minus the driver's measured methods. The unlock and back-home `other` are a few frames of
100-300 ms in their windows.)

What the numbers say:
1. **Cache maintenance is the largest non-shader cost, and it is CPU time on the critical path.**
   mtl-probe's CA frame (same boot) prices it: one 720x1520 IOSurface written by the GPU costs
   `ioctl 3.24 ms` in SUBMIT2 (the kernel's clean + invalidate, line by line: ~0.7 ms per MB, ~46 ns
   per 64-byte line with the cluster snoop) and `post-GPU sync 3.03 ms` (OGPU_SYNC_INVAL after the
   fence). In backboardd the post-GPU sync is 3.5-9.5 ms per frame: every render target a frame
   wrote, i.e. CA's offscreen targets (IOSurfaces of our own, 1-4.7 MB: backdrops, groups, the blur
   chain's large steps) and the scanout surface's 4.4 MB private copy. No CPU ever reads them. The
   submit ioctl, 1.7-5.3 ms, is the kernel cleaning the read imports (the import cache holds 11-12
   surfaces, ~50 MB; `imports reused ... (seed changed 0)`: their contents never changed).
2. **GPU exec** 10-12.6 ms on Settings / keyboard, 18.5 on the app switcher, 25-28 ms on home,
   Control Center and notifications: `fixed_frag_lph_cph` layer passes are 85-95 % of it (the
   "slowest" passes: 720x1520 Load passes into the scanout copy, 5-14 draws, 6.9-7.6 ms each). Their
   cost is DRAM traffic (metal-gmem.md §1: 13.2 MB per blended full-screen layer); the poster
   wallpaper layers sample 1271x1823 / 1326x1326 / 1326x1160 BGRA textures without mipmaps, ~7-9 MB
   of texels per layer. Which of the 14-32 passes per frame are full-screen is not in the log: the
   "GPU passes" line keeps only sums and the three slowest of a window (hence PASSLOG below).
3. **Driver CPU** 3-12 ms per frame: draws 55-65 µs each in backboardd against 26 µs in the probe's
   50-layer frame; the emitter is a third of it. CA's own encode CPU (`CA rest`) is 4-15 ms. CA's
   render thread per frame is therefore encode 13-30 + the part of commit not overlapped.
4. **fb-fetch barriers** 7-20 per frame (each drains the GPU): a smaller item.
5. **Swap surfaces are reused now** (`SWEET SURF: census` grows by ~30 per minute, not per frame):
   dirty regions (60fps-plan item 9) are no longer blocked. The driver keeps a target's pixels
   under Load (sysmem; the scanout private copy is only ever written by CA's passes), so
   `M9_DIRTY_REGIONS=1` should be correct; it is a GPU win only for small damage (clock, cursor,
   typing, a toggle), not for swipes.

Changes (tools/oceanmetal, host checks: `check.sh` passes):
- **Deferred post-GPU invalidates** (default on; `OCEANMETAL_LAZY_INVAL=0` off). post_targets no
  longer invalidates driver-private textures (OGPU_ALLOC, slab and own-IOSurface backed textures,
  and the scanout private copy) after the GPU wrote them; it marks them `gpu_stale`, and
  `res_cpu_view` invalidates at the next CPU access: getBytes: / replaceRegion: (tex_copy), CPU blit
  steps (both objects), the dump readback, the CPU publish. A stale clean line cannot reach memory
  (every CPU-dirtied line is cleaned before the GPU runs), so leaving it until a CPU reads (or
  partially writes) the range is safe. Not deferred: buffers and textures over buffers (-contents is
  read unannounced), other IOSurface textures (other processes, base-address readers), shadows,
  and everything while OCEANMETAL_DUMP is on. Expected: post-GPU sync 3.5-9.5 → ~0.1-0.5 ms per frame,
  the GPU window down by the same, the completion thread (which holds the scheduler lock across it)
  free sooner. frames2 ends in `invalidates left out N KB` (expect 4000-20000 KB per frame).
- **OCEANMETAL_SEED_SKIP=1** (opt-in): a read-only import whose IOSurface seed equals the seed read
  before its last clean (same open), and which the driver did not write, is left out of the SUBMIT2
  list and not cleaned at all. Writers lock their surfaces and SweetSurface bumps the seed on every
  non-read-only unlock (trapUnlock); the driver's own CPU writes to IOSurface textures now do a write
  lock / unlock too. The risk is a writer that never unlocks (its writes would show late), hence
  opt-in until a boot's screenshots and the app switcher / notifications look right with it.
  Expected: submit ioctl 1.7-5.3 → ~0.3-1 ms per frame on CA's render thread. frames2: `read
  imports R (seed-skipped S, K KB)`.
- **OCEANMETAL_PASSLOG=K**: every K-th timed command buffer, its passes in order (`frame passes: N,
  exec X ms, span Y ms: T ms WxH LS D (B bl, K KB) fs(instrs); ...`, continued on `frame passes
  (cont.):` lines): blended draws and the KB of fragment textures each pass samples say whether a
  pass is texture- or blend-bound; span against exec shows the GPU idle between passes. frames2 also
  reports the driver's own pre-GPU cleans (`pre-GPU sync X ms (N OGPU_SYNC)`: CA's cached buffers
  are cleaned whole before each range, their CPU writes are not tracked).

Expected, from the table (estimates): GPU window −4 to −10 ms per frame (all steps) from the
deferred invalidates; render thread −1.5 to −4.5 ms on home / Control Center / notifications from
the seed skip. That moves Settings scroll / keyboard to a ~14-15 ms GPU window and ~10 ms of
render-thread driver time (60 fps reachable if CA's own ~4 ms and encode fit); home / Control Center
/ notifications stay GPU-exec bound at 25-28 ms (~35-40 fps) until their layer passes get cheaper.

**Next boot (A)**: the base payload plus the pass log:

    M9_SHADERS=specialised tools/ocean-devpayload.sh --wkfix --m9 --caenv "backboardd OCEANMETAL_DUMP=0" \
        --caenv "backboardd OCEANMETAL_FRAMELOG_S=2" --caenv "backboardd OCEANMETAL_SWAP_EARLY=1" \
        --caenv "backboardd OCEANMETAL_PASSLOG=60" --oceanmetal build/devpayload-NNN.img

Read: `frames2:` (post-GPU sync ~0, `invalidates left out` in MB, `pre-GPU sync`, `read imports`),
`frames:` fps per step against the table above, `frame passes:` lines on home / Control Center /
notifications (which passes are full-screen, their tex KB and blended draws), mtl-probe `CA frame
timing ... post-GPU sync` (≈ 0 now) and every mtl-probe PASS (BIGTEX, CA frame, CC frame / GMEM
compare: they read render targets back through getBytes:, i.e. through res_cpu_view), screenshots
unchanged. If anything reads wrong: `--caenv "backboardd OCEANMETAL_LAZY_INVAL=0"` restores the
eager invalidate.

**Then (B)**: A plus `--caenv "backboardd OCEANMETAL_SEED_SKIP=1"`. Read `read imports R
(seed-skipped S, ...)` (S close to R on steady screens), `submit ioctl` and `frame CPU ... commit`
down; check that the app switcher snapshots, notification content, the clock and wallpaper changes
update (a stale texture would show old content).

**Then (C)**: A (or B) with `M9_DIRTY_REGIONS=1` in front of the command. Read the lock screen's and
the keyboard's `frames:` `target kpx/frame` and GPU exec (they should fall to the damaged area), and
compare screenshots of every step with A's.

## 9. Boot 147: the big textured layer passes (texture layout, mipmaps, samplers)

Log `device-info/logs/live-20261228-191913.txt` (`OCEANMETAL_PASSLOG=60`). On home, Control Center and
notifications every frame (9-41 passes, GPU exec 19.5-28.6 ms) has the same three large passes:

| pass (`frame passes:` entry) | ms | what it samples |
|---|---|---|
| `720x1520 LS 8 (3 bl, 12592 KB) fixed_frag_lph_cph(64)` | 6.06-6.88 | the poster's 1271x1823 image and others |
| `828x828` / `693x765 CT 4 (4 bl, 9248 KB)` | 2.87-3.22 | the 1326x1326 image, into an offscreen group |
| `720x1520 LS 14 (10 bl, 34976-35568 KB) fixed_frag_lph_cph(48)` | 5.92-6.79 | the group, the other layers |

Three entries say that texture bytes are not the whole story: the lock screen's first pass `5.98 720x1520 LS
4 (0 bl, 144 KB)` costs the same with almost nothing to sample; `luma_boost` (3 draws, 12 KB) costs 3-4 ms;
`720x1520 LS 20 (15 bl, 27626 KB)` costs 0.85-1.35 ms. "KB" is the level-0 size of every bound texture summed
per draw, not the area sampled, and a full-screen draw into the 720x1520 sysmem target costs about 1-1.5 ms
however little it samples. So these passes are part fill / blend (sysmem writes and destination reads of a
linear target), part texture fetch; the log cannot split the two. The mtl-probe TILED timing line (below)
measures it: the same 4 full-screen draws with the 1271x1823 image and with a 256x256 one.

Backboardd's large static textures (`resource of 1 MB or more ... usage 0x1`, i.e. ShaderRead only, uploaded
once by `replaceRegion:`): 1271x1823, 1326x1326, 1326x1160, 720x1520, 504x1064, 650x683 (BGRA8, IOSurfaces of
our own, 32 MB together). The poster's L008 masks never appear as backboardd textures: CA samples
CollectionsPoster's IOSurfaces for those.

Findings, by the four questions:
1. **Layout.** Every texture the GPU samples is linear: `tex_words` (tools/metalsh) wrote TILE5_LINEAR for
   everything. A 1271x1823 BGRA8 image has 5 KB rows: each texel row of a footprint is another 4 KB SMMU
   page (the import maps 4 KB pages, docs/gpu-smmu-notes.md) and another DRAM page; a 32x32-pixel screen
   tile at 0.83x touches about 40 texel rows. **Changed** (below): such textures are sampled from a TILE5_3
   copy, opt-in.
2. **Mipmaps.** `texture_view` (render.c) binds level 0 only (`mip_levels = 1`), whatever the texture has.
   The poster image is aspect-filled at 0.83x (1271x1823 -> 1060x1520, the middle 720 columns), the
   1326x1326 one at 0.62x (into 828x828): LOD 0.26-0.68, so level 0 bilinear is the right level and what an
   Apple GPU would mostly read too. A half-size copy would be sampled magnified 1.25-1.6x: visibly softer,
   not within any pixel tolerance, and it would save at most the 1.45-2.6 texels per pixel that level 0
   costs at these scales. **Not done.** (Only a layer minified 2x or more would gain; none is in the log.)
3. **Formats, samplers, UBWC.** The images are BGRA8 / R8 (cache-friendly already; no conversion would
   shrink them without changing the output). CoreAnimation sets `maxAnisotropy` on some sampler states
   (docs/metal-ca-usage.md); with level 0 only, an anisotropic sampler is up to that many bilinear taps for a
   minified texture. **Changed**: the first 8 such samplers are logged (`sampler with maxAnisotropy N`), the
   pass log counts their draws (`, A an`), and `OCEANMETAL_ANISO_MAX=N` caps them (default 16: unchanged).
   UBWC not touched: every reader (sampler, 2D engine, display, CPU) would need the flag buffers.
4. **Other.** Blending in sysmem costs a destination read (4.4 MB per full-screen draw), but whether a
   blended layer is really opaque depends on its pixels (CA decides from the layer's contents): the driver
   cannot know without reading them. Not changed. The bigger lever the numbers point at is the render
   target itself: CA's passes write a linear 720x1520 target (the scanout private copy) at 1-1.5 ms per
   full-screen draw. Mesa renders into TILE5_3 surfaces in sysmem too (fd5_gmem.c `emit_mrt` takes the
   surface's tile mode when not binning) and the 2D engine untiles (RB_2D_SRC_INFO TILE_MODE), so a tiled
   private copy with a tiling publish blit is possible; it is in the scanout-blit code another agent owns,
   so only noted here (next item for after this boot's numbers).

### 9.1 TILE5_3 copies of large static textures (tools/oceanmetal/tiled.c, om_tl.h)

`OCEANMETAL_TILED=1` (default off: Mesa enables A5xx tiled textures only with `FD_MESA_DEBUG=ttile`, so the
path never ran on this GPU; on once mtl-probe TILED passes and the pass times drop). Facts from Mesa's
freedreno (MIT): fd5_layout.c (a tiled level's pitch aligned to 64 texels for 4-byte texels, 128 below;
rows to 16, 32 for 1 byte; PITCHALIGN = log2 - 6), fd5_resource.c / fd5_blitter.c (TILE5_3 for textures;
the 2D engine converts linear -> tiled with TILE_MODE in RB_2D_DST_INFO / GRAS_2D_DST_INFO, swap WZYX),
fd5_texture.c (TEX_CONST_0 TILE_MODE, TEX_CONST_2 PITCHALIGN / PITCH of the tiled slice).
- **Which textures**: root 2D textures of the driver's own memory (not views, not over a buffer, not
  IOSurfaces: other processes and the CPU write those unannounced; not NoCopy), BGRA8 / RGBA8 (sRGB too),
  R8 / A8, RG8, at least `OCEANMETAL_TILED_MIN` texels (262144 = 512x512): the six images above.
- **When**: a texture sampled by `OCEANMETAL_TILED_AFTER` (3) command buffers in a row with no write in
  between is queued; the next render pass start of any command buffer (objects.c `enc_begin_ex`, before the
  pass's first packet) allocates the copy (a texture of our own, `om_tl_layout`) and emits the 2D-engine
  copy (blit.c `om_blit_tile`, a `blit` entry in the pass log, about 2-3.5 ms once per image); from then on
  `texture_view` gives the draws the copy's descriptor (TILE_MODE 3, its pitch and address) and the
  command buffer keeps the copy. Memory: `OCEANMETAL_TILED_MB` (64); the copy goes with its texture.
- **Never stale** (om_tl.h has the argument): every write counts (a command buffer listing the texture as
  written, at encode and again at commit; a CPU blit step, when recorded and when it runs; `replaceRegion:`),
  and the copy is used only while no write happened since its blit and no writer is pending. One more
  order: a draw on the copy in an open command buffer, and a writer encoded later that commits first: that
  commit appends a refresh of the copy. A failed command buffer throws away the copies it built.
  tl-host.c drives these rules through random orders of encodes, commits, drops, GPU runs, CPU writes
  and steps (6 million draws in the stress run, 400 seeds in check.sh): no draw ever samples a copy
  older than its texture. The one case it cannot cover, `replaceRegion:` on a texture whose copy a not yet
  committed command buffer's draws sample, is counted and logged (`OCEANMETAL_TILED: replaceRegion: on a
  texture whose TILE5_3 copy ...`).
- **Counters** (`-oceanTiledCounters:count:`): copies made and KB, draws on a copy, queued, changed before
  the build, allocation failures, blits not emitted, budget refusals, thrown away by a failed command
  buffer, late CPU writes, refreshes, bytes. The pass log marks the draws (`(B bl, K KB, N tl)`).
- **mtl-probe TILED** (mtl-probe-tiled.c, after YCBCR; `--no-tiled`): the 1271x1823 BGRA8 ramp + hash image
  and an R8 one drawn 4 times a frame into 720x1520 through CA's TimgA2Xhf_Isrc pipeline with a linear
  sampler, aspect fill (x 1.18) and fit (x 1.77), opaque and source-over: GPU ms per frame linear and tiled,
  a 256x256 texture for scale, every pixel tiled against linear (must be 0 differ), both against a CPU
  bilinear reference of the ramps (within 4), and an update (200x200 texels replaced while the copy is
  current: the next frame shows them; the copy is made again).
- Host checks (check.sh): tl-host.c (the orders above, `om_tl_layout` against fdl5_layout_image's rules,
  the emitter's TEX_CONST words for a copy: only TILE_MODE and PITCHALIGN differ), blit2d-host.c (the
  linear -> TILE5_3 copy's registers). With `OCEANMETAL_TILED` unset every stream is as before (m8-check,
  pm4-check unchanged).

Expected: unknown until the probe's timing line; a guess of 10-30 % of the texture-bound part of the three
big passes, i.e. 1-4 ms per frame on home / Control Center / notifications (GPU exec 23-29 ms), nothing on
Settings / keyboard (no large static images). If tiled is not faster in the probe, leave it off. Risk: a
wrong layout shows as a scrambled wallpaper (blocks of the image in the wrong place), not a hang: the copy is
written by the 2D engine inside its own memory and only ever read by the sampler.

**Next boot (D)**: the base payload plus

    --caenv "backboardd OCEANMETAL_TILED=1"

Read:
- mtl-probe: `TILED timing: ...` (fill / fit opaque, source-over: linear against tiled; the 256x256 line
  says how much of a draw is texture fetch), `TILED picture (fill)` / `(fit)` `0 of 1094400 pixels differ`
  and `0 wrong` against the CPU, `TILED R8 ... 0 pixels differ`, `TILED update ... 0 of N`, `TILED PASS`;
- backboardd: `OCEANMETAL_TILED=1: ...` once, then `OCEANMETAL_TILED: TILE5_3 copy of a 1271x1823 texture
  (format 80 ...)` for the six images (about 32 MB), no `replaceRegion: on a texture whose TILE5_3 copy`;
- `frame passes:`: the big passes with `, N tl` and their ms against boot 147 (6.06 / 3.00 / 5.92), a
  `blit` entry of 2-4 ms once per copy; `frames:` GPU exec on home / Control Center / notifications;
- `sampler with maxAnisotropy` lines and `, A an` in the pass log: if the big passes' draws are
  anisotropic, one more boot with `--caenv "backboardd OCEANMETAL_ANISO_MAX=1"` (compare screenshots);
- screenshots: the wallpaper exactly as before. Anything wrong: drop the option (default off).

## 10. Boot 147: the per-frame fixed costs (luma boost, scanout publish, driver CPU per draw)

Log `device-info/logs/live-20261228-191913.txt`. Even an idle frame is `3.94 720x1520 CS 3 (1 bl, 12 KB)
luma_boost_lph(32)` + `1.74 blit` (the publish), plus ~1 ms of pre-GPU sync; busy frames end with a 2.3-4 ms
luma boost pass. Driver CPU: 61 µs per CoreAnimation draw (28 of them the emitter) against 46 (15.6) in
mtl-probe's 50-layer frame; encode 20-31 ms per frame on home / Control Center.

### 10.1 What the luma boost pass is (QuartzCore 20H392, read-only disassembly; facts only)

- `luma_boost_lph`: `rgb += u.x * u.z * lut(dot(rgb, Rec.709) * u.y)`, alpha kept; `lut` is a 128x1 R8
  curve (`MetalContext::bind_luma_boost` computes it once); framebuffer fetch, so every pixel of the
  target is read and written: a full-screen pass every frame.
- CA draws it in `render_prepared_layers` when `Display::luma_boost_scale()` is not 0 (it skips the draw
  itself at 0), with `u.x = scale × a global`, `u.y, u.z = 1` or powers of the EDR factor.
- `IOMFBDisplay::begin_update` sets the scale: only on devices `CADeviceNeedsLumaBoost` lists (22
  `MGGetProductType` hashes: the OLED iPhones; this phone passes as one), as a function of
  `sdr_nits × edr_headroom × IOMFB "Brightness_Scale" / reference`: 1 below a low threshold, a polynomial
  ramp above it, 0 from the upper threshold, faded in / out over frames. So it is CA's low-brightness boost
  for OLED panels; this phone's LCD does not need it, and the scale says the panel brightness CA believes in
  is low (nobody sets `sdr_nits`: CoreBrightness's backlight path is off unless `sweetbl=1`).
- It cannot go into the publish blit: the 2D engine only copies bits. Drawing it straight into the panel
  surface would need it to be the frame's last full-screen draw and would leave the private copy unboosted
  (CA's next frame Loads it): not done.

Changes (`tools/oceanmetal/render.c luma_skip`): its uniforms are logged (`luma boost: u (a, b, c) / 1000,
boost x.z N / 1000: drawn ...; V vertices, viewport WxH, scissor ...; left out K of M`: the first 4 and
every change, 40 lines); it is left out when `u.x * u.z` is 0 (the identity); `OCEANMETAL_LUMA_BOOST=0`
leaves every luma boost draw out (not the identity: dark tones are not lifted). Expected with
`OCEANMETAL_LUMA_BOOST=0`: −2.3 to −4 ms GPU per frame, every frame, and on idle frames most of the 3.94 ms
pass. A cleaner later fix is on the brightness side (a backlight / nits path CA believes, so its scale
reaches 0); not attempted without a boot.

### 10.2 Scanout publish

- **The private copy was cleaned before every frame.** `flush_targets` marks every IOSurface target dirty
  on a command buffer's first range ("anyone may have drawn into them"); the scanout private copy has the
  panel surface as `r->surf`, so its 4.4 MB were cleaned with OGPU_SYNC before every frame (the
  `pre-GPU sync 0.92-1.0 ms (1.5-2.5 OGPU_SYNC)` of idle frames). It is our own memory and our CPU writes
  set `dirty`: no longer marked. `OCEANMETAL_SCAN_CLEAN=1` restores it. Expected: pre-GPU sync ~1 → ~0.05 ms
  per frame on CA's render thread.
- **Dirty-rectangle publish** (`OCEANMETAL_SCANOUT_DIRTY`, default on; `=0` whole frames): the 2D blit copies
  the union of the command buffer's draw rectangles (viewport ∩ scissor) instead of the whole 720x1520;
  whole after a clear, a GMEM pass, any blit / compute write, a CPU write, an M5 draw, or when nothing was
  tracked. Correct because the panel holds the last frame shown (ours, or the kernel's copy of the other
  swap surface: CA alternates IOSurface 1 and its own, e.g. 25) and CA redraws in a surface all that changed
  since that surface was last drawn. Without CA's dirty regions every frame is full damage: no change; with
  `M9_DIRTY_REGIONS=1` small updates (clock, cursor, typing) publish a few kpx instead of 1094 (the 1.5-1.8 ms
  blit scales with the area). Publish line: `dirty rectangles N of M, avg K kpx a publish`.
  mtl-probe `scanout dirty publish`: frame A, the panel surface scribbled by the CPU, frame B (Load, scissor
  64x64): only the square republished (inside wrong 0, outside scribble kept = all).
- Not done: rendering the final pass straight into the panel surface (boot 119's tearing / half-drawn
  frames; the publish is what makes the panel see only finished frames).

### 10.3 Driver CPU per draw

- **Write-combined memory.** The command stream and the arena (texture tables, border colours) are GPU
  memory mapped write-combined. The emitter wrote them a dword at a time, and the indirect texture-table code
  read back from them (`d[5] |= ...`: an uncached load per texture; CA's specialised FS use 31-slot tables,
  2 KB per stage and draw, plus a 2 KB memset). The PC runs the same emitter at 0.4 µs per draw (m8-host
  bench): 15.6-28 µs on the phone is memory-bound. Now (`OCEANMETAL_EMIT_SCRATCH`, default on; `=0` the old
  way) each draw is emitted into cached scratch (dwords, tables, border colours) and copied with one memcpy
  each. Same bytes at the same place: m8-host's bench compares the scratch-and-copy stream with the direct
  one (check.sh via m8-check.py). Expected: emitter 28 → ~5-10 µs per draw, i.e. −2 to −4 ms of encode on
  frames of 80-180 draws [inf: the WC cost per store is not measured]; mtl-probe prints the A/B
  (`CA frame timing (specialised, OCEANMETAL_EMIT_SCRATCH=0)` against the default run's emitter ms).
- CA's own buffers (`MetalBufferPool::allocate_buffer`: `newBufferWithLength:options:0`) are cached, so the
  pushed-constant copies from them are not the WC problem (set*Bytes already uses a cached copy).
- **Breakdown for the rest**: the `frame CPU` line and the probe's CPU line split draws into `emitter`,
  `bindings` (buffer / texture views and keeping resources) and `tables` (arena allocations); the remaining
  ~30 µs per draw outside the emitter is to be located from those.

### 10.4 Tiled render target (measurement first)

Boot 151's TILED timing: ~1 ms per full-screen draw is fill / blend into the linear sysmem target, texture
fetch ~20 %. Mesa renders TILE5_3 resources in sysmem (fd5_gmem.c `emit_mrt`: COLOR_TILE_MODE from the
resource when not binning). The emitter now takes a colour buffer tile mode (MRT and the framebuffer-fetch
descriptor: TILE_MODE, PITCHALIGN as a tiled texture). Probe only: `-oceanSetTiledTarget:` marks a 768x1536
BGRA8 texture of our own tiled (no clear: the clear quad writes linear; no GMEM; nothing else reads it), the
blit encoder's `-oceanUntileTexture:toTexture:` untiles it on the 2D engine. mtl-probe `tiled target`:
`50 layers into 768x1536 BGRA8, GPU per frame: opaque linear X / tiled Y ms, source-over linear X / tiled Y
ms; untiled tiled frame against the linear one: N/N pixels equal`. If tiled is clearly faster and the
pixels are equal: a tiled scanout private copy, untiled by the publish blit (and the CPU readers of the
private copy: getBytes / CPU blit steps / the CPU publish through a 2D untile first), is the next step; the
clear quad and the first-frame copy of the panel would need the tiled form too. That next step is now
written (§10.6), opt-in, so the probe's numbers and backboardd's can come from the same boot.

### 10.5 Also fixed in this round

- mtl-probe `CA frame: generic fallback: FAIL` (every boot since 07:41): the test's miss set
  (`fc_noise_width` 7 without noise texture / scale) adds NaN and compiles to a constant-0 FS, and it had
  reached the cache through the console's fc-miss lines; not a driver bug. docs/metal-ca-variants.md §8 has
  the details; the test now uses `fc_clamp_color` 1 and prints `generic-fallback draws N of M`.
- `OCEANMETAL_SEED_SKIP=1` (boots 149/150: Control Center cut by a band): some writer changes surfaces
  without a seed bump. A skip now also needs an unchanged sampled hash of the surface (256 words of the
  coherent CPU view); a surface caught changing under the same seed is logged (`seed skip: IOSurface N
  (WxH, K KB) changed without a seed bump`) and never skipped again. Still opt-in (a change between two
  samples can be missed); the log line says which surfaces the unlocking writer owns (`SWEET SURF: <proc>
  create id N`).

**Next boot (E)**: the base payload (it already has `OCEANMETAL_PASSLOG=60`); everything above but the luma
boost skip is default on. Read:
- `frame CPU ...: draws X xN (emitter E, bindings B, tables T)`: E per draw against boot 147's 28 µs (home,
  Control Center); mtl-probe `CA frame timing (specialised TimgA2Xhf_Isrc/A1)` emitter ms against
  `(specialised, OCEANMETAL_EMIT_SCRATCH=0)`;
- `frames2:` `pre-GPU sync` ~0.05 ms (was 0.9-1.0 on idle frames);
- `luma boost: u (...)` lines: the scale CA uses and whether it ever reaches 0;
- `display scanout surface: published ... dirty rectangles N of M, avg K kpx` (full damage: K ≈ 1094);
- mtl-probe: `scanout dirty publish ... : PASS`, `tiled target: ... ms ... N/N pixels equal`, `generic
  fallback: PASS` with `generic-fallback draws 50 of 50` (the first real test of the generic shader on the
  GPU), all other CA frame lines PASS;
- screenshots unchanged.
If anything is wrong: `OCEANMETAL_EMIT_SCRATCH=0`, `OCEANMETAL_SCANOUT_DIRTY=0`, `OCEANMETAL_SCAN_CLEAN=1`.

**Then (F)**: E plus `--caenv "backboardd OCEANMETAL_LUMA_BOOST=0"` (and `M9_DIRTY_REGIONS=1` in front of
the command for the dirty publish): `left out K of M` in the luma lines, the `luma_boost_lph` passes gone
from `frame passes:`, idle frames' GPU exec ~4.1 → ~2 ms, busy frames −2 to −4 ms; screenshots slightly
darker in dark areas (the boost no longer lifts them), nothing else different.

### 10.6 Tiled scanout copy and GMEM for small offscreen targets (written, opt-in, not booted)

Latest data (boots 155-156, 650 MHz, Gold 1804 MHz): GPU exec 21-28 ms per frame on home / switcher, the GPU
the bottleneck again; fill / blend into the linear sysmem target ~1 ms per full-screen draw. Two switches,
both off by default, both with an mtl-probe case that runs on every boot (the probe switches the modes at run
time, so it measures them whatever the payload sets).

**`OCEANMETAL_TILED_SCANOUT=1`** (tools/oceanmetal/tscan.c). The scanout private copy (§10.2) gets a second,
TILE5_3 form (om_tl_layout: 720x1520 -> pitch 3072, 1536 rows, 4.6 MB more, a texture of the driver's own).
Every render pass into the copy draws into the tiled form (RB_MRT_BUF_INFO COLOR_TILE_MODE 3, as Mesa's
fd5_gmem.c emit_mrt does in sysmem; the clear quad too: `om_draw.tile`, so the old "loadAction Clear on a
TILE5_3 render target" refusal is gone, also for the probe's tiled target); the publish blit untiles it into
the panel's memory (2D engine, RB_2D_SRC_INFO TILE_MODE 3, the dirty rectangle as before). Which form holds
the newest pixels is tracked in encode order (the GPU's order for the copy: one render thread, one queue),
and every conversion is a 2D blit in the stream of the command buffer that needs it:
- a render pass starts with the linear form newer (the first frame's copy of the panel, a CPU write, a CPU
  step): retile linear -> tiled first, then publish whole;
- draws sampling the copy: the tiled form (TEX_CONST TILE_MODE 3, as tiled.c's copies);
- GPU blits (copyFromTexture:): the 2D engine reads / writes the tiled side directly (blit.c
  `gpu_tex_region` takes a tile mode per side); buffer <-> texture copies of it take the CPU path;
- CPU blit steps: untile tiled -> linear in the GPU range before the step; a step writing it makes the
  linear form the newer one;
- the publish cannot be emitted: tiled -> linear at the end of the stream, for the CPU publish;
- getBytes: / replaceRegion:: a command buffer of the driver's own untiles it and is waited for (not
  published: the panel keeps what it shows); never on the completion thread (logged, counted);
- a view of the copy sampled or drawn into while the tiled form is newer, or compute on it: the command
  buffer fails with a reason naming the option (CoreAnimation does none of these);
- a failed command buffer puts the state back (a retile that did not run: the linear form again).
Off while `OCEANMETAL_DUMP` reads targets back, and with `OCEANMETAL_SCANOUT_PUBLISH=cpu`.

Log lines (backboardd):
- once: `OCEANMETAL_TILED_SCANOUT=1: the scanout private copy is drawn in TILE5_3 (...): 720x1520, tiled pitch
  3072 rows 1536, 4608 KB more` (without the option: `display scanout surface: drawn linear
  (OCEANMETAL_TILED_SCANOUT=1: TILE5_3): 720x1520`);
- the publish line (`display scanout surface: published N finished frame(s) ...`) ends in `; tiled
  (OCEANMETAL_TILED_SCANOUT): passes P, retiles R, untiles for CPU steps S / getBytes: G / CPU publish C,
  GPU blits on it B, draws sampling it D, publishes untiled U (dirty rectangles K), no memory 0, failed
  command buffers 0, CPU readers of an old frame 0, refused 0`. Expect R small (the first frame, then once
  after each CPU write), U close to the GPU blit count of the line, the last four 0;
- `frame passes:` / `GPU passes`: the 720x1520 `LS` passes' ms against boots 155-156; the publish entry
  (`blit`, ~1.7 ms) about the same (an untile instead of a bit copy).

mtl-probe `tiled scanout` (mtl-probe-ca.c `ca_tiled_scanout`, after `tiled target`): two scanout textures,
one linear and one tiled, the same sequence (a clear frame, 10 + 10 Load frames, a GPU blit and a CPU step
from it, one more frame and getBytes:, replaceRegion: and a scissored Load frame):

    mtl-probe: CA frame: tiled scanout: 50 layers into the 720x1520 scanout copy, GPU per frame with the
      publish: source-over linear X / tiled Y ms, opaque linear X / tiled Y ms; tiled against linear: clear
      frame 1094400/1094400, Load frames 1094400/1094400, getBytes: 1094400/1094400, GPU blit 65536/65536,
      CPU step 65536/65536, replaceRegion: frame 1094400/1094400; block on the panel 4096/4096; tiled passes
      N, retiles N, untiles for steps N / getBytes: N, GPU blits on it N, publishes untiled N; status 4
    mtl-probe: CA frame: tiled scanout: PASS

Host checks: blit2d-host.c (the untiling publish of the whole image is om_b2d_untile_image's stream word for
word; a dirty rectangle: source TILE5_3 in RB / GRAS / TPL1, pitches 3072 / 2880, the rectangle's corners on
both sides; refusals; `om_b2d_rect_t`'s tile modes); pm4-check and m8-check unchanged (tile 0 is the old
stream).

Expected gain [inf, unmeasured]: the probe's two lines (`tiled target`, `tiled scanout`) of the same boot say
how much of a full-screen draw's ~1 ms tiling saves. If it is 30-50 %, the 3-5 full-screen passes of 3-14
draws on home / Control Center save 2-6 ms per frame drawn into the copy. Only frames drawn into the panel's
own surface go through the private copy; CoreAnimation alternates it with its own swap surface (§10.2), which
stays linear (the kernel's present copy reads it linear), so on average about half of that, 1-3 ms per frame.
A retile (~1.5 ms) follows each CPU write of the copy; getBytes: of it costs a waited-for untile.

Risks: TILE5_3 rendering in sysmem, a tiled 2D-engine source and partial rectangles of a tiled surface have
not run on this GPU except in the probe's tiled-target and TILED cases. A wrong layout shows as a scrambled
screen, not a hang; the default (off) is the way back. A CPU reader the driver does not route through
tex_copy, the step hook or the publish would read an old frame (none is known).

**`OCEANMETAL_GMEM_SMALL=N`** (1..8; objects.c `gm_small`; docs/metal-gmem.md §9): with any `OCEANMETAL_GMEM`
mode, 0 included, a pass into an offscreen texture (not an IOSurface) whose draws' area needs at most N bins
runs in GMEM (no binning pass: N bounds the replay); Load allowed (one restore), framebuffer fetch in a
single bin. These are CoreAnimation's material targets (Control Center, dock, keyboard, app switcher: the
downsampled backdrop copies, blur steps, small groups): 128x256 BGRA8 is one bin (128 KB of the 136 KB),
256x256 two. Log: `OCEANMETAL_GMEM_SMALL: offscreen passes that fit in GMEM run there (...), bins at most N,
GMEM bytes 139264` once; `GPU passes` entries tagged `gmem1` / `gmem2`; `-oceanGMEMCounters:count:` entries
8-9 (passes, bins). mtl-probe `GMEM small` (`ca_gmem_small`, after `tiled scanout`): 128x256, 180x190,
256x256 and 360x380 BGRA8, a Clear and a Load pass of 50 layers each, in memory and with
`-oceanSetGMEMSmall:2`: `GPU per command buffer: in memory X / OCEANMETAL_GMEM_SMALL=2 Y ms; passes in GMEM by
the rule 22 (bins B); pixels equal N/N` (360x380: 0 passes, it needs more than 2 bins). Expected [inf]: the
material passes' blending stays on chip; CoreAnimation's blur steps are mostly one opaque draw, which GMEM
does not make cheaper, so the gain is in the few-layer passes over the backdrop: 0.5-2 ms per frame on Control
Center / app switcher, nothing on home. Risk: the GMEM path's known edges (docs/metal-gmem.md §7); its latch
turns GMEM off for the process after a failed command buffer.

**How to A/B on the phone** (the main session boots; one change per boot):
1. The base payload plus `--caenv "backboardd OCEANMETAL_TILED_SCANOUT=1"`. Read mtl-probe `tiled target`
   (linear / tiled ms), `tiled scanout` (PASS, the two ms pairs) and `GMEM small` (PASS, the ms pairs);
   backboardd's once-line, the publish line's tiled counters, `frame passes:` for the big `LS` passes and
   `frames:` GPU exec on home / Control Center / app switcher against boots 155-156 (21-28 ms); screenshots
   identical. Anything wrong: drop the option.
2. Then, if the probe's `GMEM small` lines show GMEM faster, the same plus `--caenv "backboardd
   OCEANMETAL_GMEM_SMALL=2"`: `gmem1` / `gmem2` entries in the `GPU passes` lines on Control Center / app
   switcher, their ms against the in-memory ones of step 1; screenshots of Control Center and the dock
   identical.

### 10.7 Boots 167-168: tiled frames wrong, GMEM small clipped (diagnosis written, not booted)

Boot 167 (`device-info/logs/live-20261229-095519.txt`): tiling is fast but the pixels are wrong.
- `tiled target`: opaque linear 24.9 / tiled 11.5 ms, source-over 20.7 / 7.7 ms, but the untiled frame
  had only 196608 of 1094400 pixels right. `tiled scanout`: clear frame 196608 right, everything after 0.
  The scene is mostly solid colours (the wallpaper texture is one colour), so a pixel can be "right"
  by coincidence; the round count says little about where the error is.
- `TILED` (the 2D engine's linear -> TILE5_3 copy, sampled by the texture unit): exact (0 differ, R8 too).
  So the 2D engine writing TILE5_3 and the texture unit reading it agree. Not verified anywhere: a
  draw writing TILE5_3 (RB_MRT COLOR_TILE_MODE 3, sysmem) and the 2D engine reading TILE5_3
  (RB_2D_SRC / TPL1_A2D TILE_MODE 3, the untile). Both failing cases use both, so either can be wrong.
- The register setup matches Mesa (fd5_gmem.c emit_mrt, fd5_blitter.c emit_blit) except for what Mesa
  itself does differently between draws and the 2D engine: the draws run with fd5_emit_restore's
  RB_MODE_CNTL 0x42 and TPL1_MODE_CNTL 0x4c4, the 2D engine with emit_setup's 0x02 and 0x2c4 (the 0x40 /
  0x200 / 0x400 bits are unnamed in a5xx.xml). Mesa only tiles with FD_MESA_DEBUG=ttile, so it is no
  proof that sysmem tiled rendering works on an A506.
- Not the cause: tscan.c (the probe's own tiled target fails the same way without it).

So the fix needs the phone. The next boot finds the broken piece and tests candidate fixes in one run:
- **mtl-probe `tiled layout`** (mtl-probe-ca.c `ca_tiled_layout`, before `tiled scanout`): a 768x1536
  texture whose texel (x, y) holds `x | y << 10` is written TILE5_3 by a draw (RB) and by the 2D engine
  (`-oceanTileTexture:toTexture:`, new). Each is read back three ways: as raw memory (getBytes: of a tiled
  texture is its memory as it lies), untiled by the 2D engine, and sampled by a draw (render.c now gives
  a `-oceanSetTiledTarget:` texture its TILE_MODE 3 descriptor). This is done for
  `OCEANMETAL_TILE_2D_MODE` 0..7 (`-oceanSetTile2DMode:`, blit.c, default 0 = as before):
  - bit 0: 2D copies with a tiled side use the draws' RB_MODE_CNTL (0x42);
  - bit 1: they use the draws' TPL1_MODE_CNTL (0x4c4);
  - bit 2: draws into a tiled target use the 2D engine's RB_MODE_CNTL (0x02; ocean_a5xx_emit.c
    `oa5_tiled_rt_rb_mode_cntl`).
  Lines:

      tiled layout: pattern drawn into a linear texture: exact 1179648/1179648      (the test is sound)
      tiled layout: OCEANMETAL_TILE_2D_MODE M: RB -> 2D untile E, 2D -> 2D untile E, RB -> sampled E,
        2D -> sampled E, RB memory = 2D memory E (of 1179648)
      tiled layout: mode 0 dwords holding no texel: RB J, 2D J
      tiled layout: RB (draw): (0,0) at 0x0, x1 0x.., x2 .., ..., y1024 ..; texels at the xor of their bits' offsets L/1179648
      tiled layout: 2D engine: (same)
      tiled layout: RB != 2D at (x,y): RB 0x.. 2D 0x.. xor 0x..; ...
      tiled layout: status 4, every round trip exact with OCEANMETAL_TILE_2D_MODE=M   (or: no mode ...)
      tiled layout: PASS                      (PASS only if mode 0 already works)

  How to read it:
  - "2D -> 2D untile" < all: the untile (tiled 2D source) is the broken piece.
  - "RB -> sampled" < all while "2D -> sampled" is exact: the draws write another layout.
  - The per-bit offsets of RB and 2D show how the two layouts differ, e.g. an xor of one address bit
    for rows with some y bit set (a bank swizzle). That is enough for a CPU model and host check
    next time.
  - If a mode makes every round trip exact, use it: `--caenv "backboardd OCEANMETAL_TILE_2D_MODE=M"`,
    then make it the default.
- Then `tiled target` and `tiled scanout` should pass in that mode. Until then
  OCEANMETAL_TILED_SCANOUT stays off (the default).

Boot 169 (`device-info/logs/live-20261229-101909.txt`): `tiled layout` failed its own baseline
(`pattern drawn into a linear texture: exact 768/1179648`, one row). The cause was the probes, not the
driver. `fixed_vert_lph_spc` computes `tc = uv * texture_matrix.xy + texture_matrix.zw` (buffer 3,
docs/metal-m7-validation.md), and the CA-frame scene, `image filter` and mtl-probe-tiled.c passed a 4x4
identity, whose first float4 is (1, 0, 0, 0). So v was 0 for every pixel. The same bug is why `image filter
nearest` has shown 1024/4096 on every boot since 2026-12-28, and why `TILED` showed `CPU reference ... 119520
wrong` and failed `update`. The solid-colour scenes (CA frame, `tiled target`, `tiled scanout`) never
noticed. Fixed: `texture_matrix` (1, 1, 0, 0) in all three.

`tiled layout` also no longer depends on the draw being exact, because half-precision texcoords over 1536
rows may not be:
- RB's runs are compared with what the same draw writes into a linear texture, and RB's memory with the 2D
  engine's tiling of that linear result;
- the mode loop always runs;
- each comparison of mode 0 prints `exact E/N, rows all right R/1536, columns all right C/768; first wrong
  row Y, column X, texel (x,y): expected 0x.. got 0x.. (pattern texel x',y')`.

On the next boot, read:
- `image filter linear/nearest`: should now be 4096/4096, PASS;
- `TILED` fill / fit / update: should now PASS;
- the `tiled layout` lines, as described above.

Boot 171 (`device-info/logs/live-20261229-103516.txt`, driver 7ce0371): the corrected test pins the bug
on the draws. The baseline is exact, and so are 2D -> 2D untile and 2D -> sampled. RB -> untile and RB ->
sampled are 4608/1179648 in every `OCEANMETAL_TILE_2D_MODE` (the mode registers do not matter), and RB
leaves 1069056 dwords without a pattern texel.

Per-bit offsets (2D = the texture unit's layout):
- 2D: x1..x512 at 0x4, 0x10, 0x40, 0x80, 0x700, 0x1a00, 0x1000, 0x2000, 0x4000, 0x8000; y1..y32 at
  0x8, 0x20, 0x600, 0x1300, 0xe000, 0x18000; y64..y1024 at 0x30000 (64 rows x 3072), 0x60000, ...
- RB: y1..y32, x256 and x512 as 2D. But RB's x1..x16 land at 2D's y64..y1024 (0x30000 ...), and RB's
  y64..y1024 at 2D's x1..x16 (0x4 ...); x32..x128 are never seen.

So the draws' TILE5_3 swaps the low x bits with the band (64-row) index. No pitch or array-pitch value
produces that, and our RB_MRT_BUF_INFO / PITCH / ARRAY_PITCH are what Mesa's fd5_gmem.c emit_mrt writes
for a tiled sysmem surface. Mesa never shipped that path (FD_MESA_DEBUG=ttile only), so there is no
reference that it works. Last cheap experiment (mtl-probe `tiled layout`, after the mode loop):
`-oceanSetTiledRTMode:` 1..3 (ocean_a5xx_emit.c `oa5_tiled_rt_tile_mode`) draws with another
COLOR_TILE_MODE; the surface and its readers stay TILE5_3. Line: `draws with RB COLOR_TILE_MODE K: RB
memory = 2D memory of the same image E, RB -> 2D untile E, RB -> sampled E (of 1179648), dwords holding no
pattern texel J`, its per-bit layout, then `the draws write the readers' TILE5_3 with RB COLOR_TILE_MODE K`
or `no RB COLOR_TILE_MODE ...`.

Is it worth it? With a correct pattern, the tiled target's gain is ~10 % (opaque 2.81 -> 2.53 ms,
source-over 4.18 -> 3.77 ms for 50 layers). The earlier 2-3x was the draws leaving most of the surface
unwritten. Only frames drawn into the panel's own surface would gain (about half), and the publish untile
costs what the linear publish did. That is [est.] 0.3-1 ms per frame at best, against 4.6 MB more memory,
a retile after CPU writes, and a code path the hardware does not appear to support. **Recommendation:**
- if the `COLOR_TILE_MODE` experiment finds no mode, stop here: leave `OCEANMETAL_TILED_SCANOUT` off and
  remove tscan.c later;
- spend the effort on bigger levers (the luma boost pass 2-4 ms, dirty regions, the generic-fallback
  sets, GMEM with a binning pass).

Boot 168 (`OCEANMETAL_GMEM_SMALL=2`, `device-info/logs/live-20261229-100330.txt`): Control Center's
modules were clipped and a stale strip of the home screen showed. Likely cause (the probe's GMEM small cases
only had Clear and full-target Load passes): a **DontCare pass whose draws cover part of the target**. In
memory, the pixels the draws leave alone keep what the target held. In GMEM, the bins cover the draws' area
aligned down to 64 x 32, and the resolve writes all of it, so those pixels became whatever GMEM held. Fixed
(objects.c `gm_finish`): such a pass restores first (runs as Load). The count is `-oceanGMEMCounters:count:`
entry 10; `OCEANMETAL_GMEM_DONTCARE_LOAD=1` does this for every DontCare pass, also one whose viewport covers
the target but whose draws might not. mtl-probe `GMEM small` gained three cases:
- a DontCare pass scissored to 40x30 inside a pre-filled 128x256;
- a Load pass and a DontCare pass into level 1 of a mipmapped 256x256.

Each compares every level against the in-memory run:
`GMEM small: <case>: passes in GMEM by the rule 1, DontCare run as Load D; texels of every level equal to
the in-memory run N/N`. Keep `OCEANMETAL_GMEM_SMALL` off in backboardd until those pass and a Control Center
screenshot matches boot 167's. fps showed no gain at boot 168 either.

## 11. The DDR / BIMC clock under XNU, and the bus vote (xnu 2175-2176, not booted yet)

§8 item 2 and §10.4 put most of the 21-28 ms GPU exec on home, Control Center and notifications down
to DRAM traffic. The question here: what clock do DDR / BIMC actually run at, and does a higher bus vote help?

### 11.1 What is sent today

- **The GPU's vote is already the stock maximum at 560, 650 and 725 MHz.** ocean_gpu.c's level table uses
  the stock grp3d vectors (kgsl-3d0 `qcom,msm-bus,vectors-KBps`, 11 vectors, master 26 → slave 512) by
  each `qcom,gpu-pwrlevel`'s `qcom,bus-freq`. Levels 0-2 use vector 10: ib 7449.6 MB/s, which is BIMC
  931.2 MHz at the 8-byte bus width. That is the top of the stock table, and the DT's `qcom,bus-max` is
  10 for those levels.
- ocean_rpm.c sends the aggregate of two apps clients (crypto, GPU):
  - `bslv 0` (slv-ebi) `bw` = sum of ab;
  - `clk2 0` (BIMC) `KHz` = max ib / 8.
- Boot 156 (`oceangpufreq=301 oceangpumax=1 oceanrpm=1`) logged:
  `bimc client 1 ab 1862400000 ib 7449600000: bw 2256000000 ack, clk2 931200 kHz ack`.
  With `qcom,util-fact` 153 on fab-bimc, 1.53 × sum(ab) = 3.45 GB/s, which is below the ib. So ib sets
  the clock, and a higher ab would not raise it.
- **Within the stock limits, the 650 MHz hold cannot get a higher bus vote.** Vector 10 is the ceiling
  (the hard rule: never above the stock table's top for the GPU's top level). 2175 now clamps every
  apps BIMC vote to it, checked at compile time.
- Only the lower levels have room, up to their `bus-max`:
  - 510 MHz: vector 9 → 10;
  - 400 MHz: 7 → 8;
  - 320 MHz: 4 → 6;
  - 200 and 133 MHz: 3 → 4.
  This only matters under the governor (`oceangpufreq=4`).

### 11.2 What the rate really is: unknown, and it may not be 931.2 MHz

- An RPM ACK means the request was accepted. It does not mean the clock changed.
- Linux's clock driver does two things at boot (facts from downstream msm-4.9 clock-gcc-8953.c and
  clock-rpm.c):
  - its probe first votes BIMC to the maximum (`vote_bimc(&bimc_clk, INT_MAX)`);
  - it then sends the RPM **clock scaling enable** (`clk0` id 2, key `Enab` = 1, to the sleep set and
    then the active set).
- XNU has never sent the scaling enable. If the RPM only honours apps clock votes after it, our
  `clk2 931200` is ACKed but ignored. The DDR then stays wherever the bootloader and the RPM's own
  defaults left it. That could be the top rate or a much lower one.
- The apps side has never measured any bus clock. The current rate is therefore **unknown**:
  - **931.2 MHz** if the RPM follows apps votes without the scaling enable;
  - **the boot rate** otherwise.
  Both are plausible.
- A second, unaddressed difference: the GPU master `mas-oxili` is AP-owned (`qcom,ap-owned`, BIMC QoS
  port 2, `qos-mode fixed`, priority 0). Linux programs that QoS port itself, and XNU leaves it as the
  boot left it. 2175 does not change it.

### 11.3 The kernel change

**2175, `oceanbus=1` (measurement):**
- The GCC debug mux and its frequency counter. The facts come from downstream clock-gcc-8953 and
  clock-local2, and the hwio header confirms the offsets:
  - `GCC_DEBUG_CLK_CTL` 0x1874000: select [8:0], enable bit 16;
  - the counter at +4 / +8;
  - the 4.8 MHz reference `GCC_XO_DIV4_CBCR` 0x1830034;
  - a ~13.7 ms count.
- Selectors: bimc_clk 0x15a, gcc_bimc_gpu 0x157, gcc_bimc_gfx 0x2d, snoc 0, sysmmnoc 1, pcnoc 8.
- Only the mux, the counter and the XO/4 branch are written. The mux and the branch are restored after
  each measurement. No clock, no PLL and no RPM state changes because of a measurement.
- Once, before the GPU's first level, the probe:
  1. measures all six clocks as the boot left them;
  2. measures bimc with the GPU client's vote at vector 3 (3072 MB/s; the aggregate clk2 is 492000 kHz
     with the crypto vote) and then at vector 10 (931200 kHz);
  3. puts that vote back.
  It concludes whether the RPM follows the apps' clk2 vote.
- After that, bimc and gcc_bimc_gpu are measured every 10 s and after each logged GPU level change. The
  measurement runs in a thread call, never under the GPU or RPM lock. Each line carries the aggregator's
  votes and a verdict: below / = / above the clk2 vote.

**2176, `oceanbus=2` / `=3` (bus step):**
- `oceanbus=2`: each GPU level's vector goes one stock step up. `oceanbus=3`: each level uses its
  `bus-max`. Both are capped by the DT's `bus-max` and by vector 10.
- Compile-time checks: bus-freq ≤ bus-max ≤ 10. At start, each bus-freq vector is checked against the
  level's table ib; if one differs, the steps stay off.
- A NACKed raised vote returns to the stock vectors for the rest of the boot.
- Both modes include `oceanbus=1`'s measurements.

**Not implemented: the RPM scaling enable.** Once it is sent, the RPM may also scale down or switch off
every RPM clock that apps has not voted for. Linux votes all of these: pcnoc and snoc keepalive,
sysmmnoc, the XO buffers (bb_clk, rf_clk for WCNSS), qdss, ipa and others. Sending it without those
votes risks a bus or eMMC hang. It is the next step only if boot A says the RPM ignores our vote, and it
then needs keep-alive votes at the rates boot A measured. That is a separate change with its own review.

### 11.4 Boot plan (one stage per boot; the main session boots)

Base: boot 156's boot-args, including `oceangpufreq=301 oceangpumax=1 oceanrpm=1`. A kernel with 2175
and 2176 and **no other change**.

| boot | boot-args added | read | stop / decide |
|---|---|---|---|
| A | `oceanbus=1` | `OCEAN BUS: oceanbus=1: as the boot left them (MHz): bimc X, gcc_bimc_gpu, gcc_bimc_gfx, snoc, sysmmnoc, pcnoc ...`; `OCEAN BUS: probe: gpu ib 3072 MB/s (ack, clk2 492000 kHz): bimc Y MHz; gpu ib 7449.6 MB/s (ack, clk2 931200 kHz): bimc Z MHz; ...: <verdict>`; `OCEAN BUS: GPU level 1: bimc ... (= / BELOW the clk2 vote)`; `OCEAN BUS: 10 s: ...` during the UI scenario | Stop on any `?` (the counter timed out) or `GCC debug mux mapping failed`; then drop oceanbus. Stop on any `OCEAN RPM: ... NACK` / `no ACK`, or on display, USB or eMMC errors right after the probe. If Z ≈ 931.2 and the verdict is "follows": **the DDR already runs at the stock top**. The bus vote cannot help the 650 MHz hold, so the bandwidth work is fewer bytes (§10.4 tiled target, GMEM, mipmaps, dirty regions). If Z ≈ Y ≈ X and the verdict is "does NOT follow": the DDR is at the boot rate X. Write the scaling-enable change (§11.3) before anything else. |
| B (only with the governor) | `oceangpufreq=4 oceangpumax=1 oceanbus=2` instead of `oceangpufreq=301` | `OCEAN BUS: oceanbus=2: GPU bus vector per level ...: 725 10, 650 10, 560 10, 510 10*, 400 8*, 320 5*, 200 4*, 133 4*`; the 10 s lines (bimc per load); `gov: 10 s:` time per level against boot S8's | Stop on `the raised bus vote (vector N) was NACKed` (the kernel has already gone back to stock) or any RPM NACK. Useful only if A said "follows". |
| C | as B with `oceanbus=3` | `... 320 6*` | as B |

Boots B and C change nothing at the 650 MHz hold: `oceanbus=2/3` with `oceangpufreq=301` logs the same
votes as `oceanbus=1`. The frame-time question for the hold is answered by boot A alone.

Risks:
- The probe briefly lowers the GPU client's vote (vector 3) while the GPU is still at XO. Display scanout
  needs about 0.3 GB/s, far below 492 MHz BIMC.
- The probe measurement busy-waits about 0.15 s once at boot. Each report busy-waits about 28 ms in a
  thread call every 10 s, on whichever CPU runs it.
- A wrong selector would only report a different clock. The mux register is restored after each
  measurement.

## 12. Items 3 and 4: GPU-only hints (xnu 2170, API 5) and the CA_FORCE_RESOURCE_SYNC A/B (not booted yet)

### 12.1 Item 3: cache maintenance out of the submit and the GPU window

After §8's deferred invalidates, the driver-private targets (CA's offscreen IOSurfaces of our own, the
scanout private copy) no longer pay a post-GPU invalidate. CA's **own swap surfaces** still do. CA
alternates the display's surface 1 (drawn through the private copy) and its own 720x1520 BGRA
IOSurfaces (e.g. 25); the second kind are OGPU_IMPORTs that the GPU renders into directly. Each frame
into one of them paid three passes over 4.4 MB, and no CPU ever writes these surfaces:
1. the kernel's clean + invalidate in OGPU_SUBMIT2, on CA's render thread. mtl-probe prices it at
   `ioctl 3.24 ms` per surface (§8 item 1);
2. OceanMetal's OGPU_SYNC_INVAL after the fence, on the completion thread, with the scheduler lock held
   (`post-GPU sync 3.03 ms` in the probe);
3. the swap path's own invalidate before the CPU copy (`ocean_gpu_surface_wait`, K3). The GPU copy
   (`oceanfbgpu=1`) does no maintenance.

Pass 1 is only needed if a CPU dirtied lines (a dirty line evicted later would land on the GPU's data).
Pass 2 is only needed by a CPU reader, and pass 3 is that reader. The display surface 1 itself is boot
framebuffer memory with no cached alias, so `ocean_gpu_cache` already skips it.

**Kernel, xnu 2170** (`OGPU_VERSION` 5; docs/gpu-uapi.md "Version 5"):
- `OGPU_RES_GPU_ONLY` (4) in a SUBMIT2 entry. The kernel leaves the clean out only if:
  - it did this handle's maintenance itself before (od_buf `cdone`), and
  - the surface's lock seed is still the one it read then. Any IOSurfaceUnlock that was not read-only
    bumps it.
  The first listing of a handle and every seed change still get the full clean.
- `OGPU_SYNC_SWAP` (4) with `OGPU_SYNC_INVAL` alone. The invalidate is left out if `AppleCLCD::swap` has
  shown the surface (SweetSurface `oceanSwapped`, set for every layer surface except the panel's own).
- Backward compatibility:
  - an API 4 driver sends neither flag, so nothing changes for it;
  - an API 5 driver sends them only to a kernel that answered 5. An API 4 kernel refuses unknown flags
    with EINVAL.
- Boot-arg `oceangpuonly=0` makes the kernel ignore both hints.

**Driver** (OceanMetal; `OCEANMETAL_GPU_ONLY=0` turns it off):
- A root IOSurface texture becomes "GPU-only" (`om_res.gpu_only`, tied to its import handle and open)
  when both hold:
  - it is an import (`OM_SURF_IMPORT`);
  - a successful SUBMIT2 listed it as written.
  From then on its entries carry `OGPU_RES_GPU_ONLY`.
- `om_surf_cpu_wrote` clears the flag and bumps the seed. It runs for `replaceRegion:` (tex_copy) and
  for the destination of every CPU blit step (run_step: copies, buffer -> texture, CPU mipmaps). So the
  next listing after a CPU write of ours is not hinted, and the kernel would see the seed change anyway.
- The post-GPU invalidate of every written import goes out with `OGPU_SYNC_SWAP`, and the texture is
  marked `gpu_stale`. The driver's own CPU readers (getBytes:, CPU blit sources, the dump) invalidate at
  access through `res_cpu_view`, which now uses the plane's offset inside an import. That
  invalidate is a plain `OGPU_SYNC_INVAL`, never skipped.
- The seed skip (§8, opt-in) no longer hashes GPU-only surfaces: the kernel's hint covers them.

Host checks: `tools/oceanmetal/check.sh` (m8-host bench included) passes. The hint is only set at
runtime against an API 5 kernel, so no stream changes.

**Expected** (estimates; the share of frames that go into CA's own swap surfaces rather than surface 1 is
not in the logs):
- on such a frame: submit ioctl −~3 ms (render thread) and post-GPU sync −~3 ms (GPU window and
  completion thread);
- frame-weighted: about −1.5 to −3 ms each if CA alternates the two kinds;
- render thread −1.5 to −3 ms, GPU window −1.5 to −3 ms, which is the gain §4 item 3 expects.
Read imports (wallpaper, app surfaces from other processes) are unchanged. Their clean is the seed skip's
job.

**Risks:**
- A CPU writer that the seed and the driver miss: one that writes a GPU-only surface without locking it.
  That would show as stale or wrong pixels in the swap surface (the old frame's lines, or garbage
  blocks).
- A CPU reader of a swap surface in some process other than the kernel's swap path, reading without its
  own invalidate. It would read lines older than the GPU's frame. For example, a CPU snapshot of the
  screen surface; the USB grab reads the panel memory and is not affected.
- Turn it off with `--caenv "backboardd OCEANMETAL_GPU_ONLY=0"` (driver) or `oceangpuonly=0` (kernel).

### 12.2 Item 4: dropping CA_FORCE_RESOURCE_SYNC, and the wait counters

- `M9_RESYNC=0` in front of `tools/ocean-devpayload.sh ... --m9 ...` leaves `CA_FORCE_RESOURCE_SYNC=1`
  out of backboardd's CA options. The default (`1`) stays as before.
- With the flag, `finish_image` calls the command buffer's `waitUntilCompleted` and the texture's
  `waitUntilComplete` (resource SPI, docs/metal-ca-compositing.md §1.4).
- A new `frames3:` line follows every `frames2:` line, per frame over the same window:

      frames3: per frame: waitUntilCompleted C calls (blocked B, of them >= 1 ms L; already completed D),
      blocked M ms (window max X ms) of encode E ms; texture waitUntilComplete T; command buffers
      committed K; GPU-only hints (API 5) on: SUBMIT2 entries H (S KB), post-GPU invalidates marked SWAP
      V (W KB)

  - **B / L / M against E** answer §5's question: is `finish_image` waiting inside the encode window?
  - **T** > 0 only with `CA_FORCE_RESOURCE_SYNC`. It tells finish_image's waits apart from CA's other
    `waitUntilCompleted` callers.
  - `blocked` counts calls that found the command buffer not completed. `already completed` counts the
    free ones.
- The GPU-only counters show whether item 3 is active: `off (kernel API < 5)` when the kernel lacks 2170,
  and `off (OCEANMETAL_GPU_ONLY=0)` when it was turned off.
- Expected: if M is a real share of E with the flag, `M9_RESYNC=0` cuts encode by about M (§4 item 4
  guessed −2 to −8 ms). If M is small, the flag costs nothing and can stay.
- Risk: an image upload racing the asynchronous submit (the reason the flag is on). It would show as
  flicker or wrong content in the step screenshots. The driver's rule 3 / 4 ordering (CPU steps after
  earlier GPU work; copied surfaces wait for their writers) should cover it.

### 12.3 Boot plan (the main session boots)

The kernel needs 2170 (and whatever else is on main: 2175-2176 do nothing without `oceanbus=`). Boot-args
are those of the last good boot, unchanged. The payload base is §8's:

    M9_SHADERS=specialised tools/ocean-devpayload.sh --wkfix --m9 --caenv "backboardd OCEANMETAL_DUMP=0" \
        --caenv "backboardd OCEANMETAL_FRAMELOG_S=2" --caenv "backboardd OCEANMETAL_SWAP_EARLY=1" \
        --caenv "backboardd OCEANMETAL_PASSLOG=60" --oceanmetal build/devpayload-NNN.img

| boot | change | read |
|---|---|---|
| I1 | new kernel + new bundle, base payload (item 3 on, `CA_FORCE_RESOURCE_SYNC` on) | `/dev/oceangpu open: ... API 5`; `OCEAN GPU: GPU-only hints (API 5, patch 2170) honoured (oceangpuonly=1)`; the first `GPU-only hint (API 5): SUBMIT2 clean left out ...: handle H, 4560 KB` and `OGPU_SYNC invalidate left to the swap path ...` lines, then `GPU-only hints so far: ...` (cleans left out ≫ cleaned; `seed changed` should stay near 0); `frames3:` `GPU-only hints (API 5) on: SUBMIT2 entries` ≈ the share of frames into CA's swap surfaces; `frames2:` `submit ioctl` and `post-GPU sync` against the previous boot's, per step; `frames3:` waitUntilCompleted / texture waitUntilComplete with the flag on (the A side of item 4); the step screenshots unchanged |
| I0 (only if I1 looks wrong, or for a clean A/B) | I1 plus `--caenv "backboardd OCEANMETAL_GPU_ONLY=0"` (or boot-arg `oceangpuonly=0`: the kernel ignores the hints) | the same lines: `frames3: ... off (OCEANMETAL_GPU_ONLY=0)`, submit ioctl and post-GPU sync back to the old values. If the wrong pixels go away, item 3 missed a CPU writer |
| J | I1 with `M9_RESYNC=0` in front of the command (`M9_RESYNC=0 M9_SHADERS=specialised tools/ocean-devpayload.sh ...`) | `frames3:` texture waitUntilComplete 0.00, waitUntilCompleted blocked / ms against I1's per step; `frames:` encode avg per step and fps against I1; the step screenshots against I1's (images that flicker, show old content or are half uploaded mean the flag is needed) |

Keep the setting of the faster boot (I1 against I0, J against I1) only if its screenshots match.

## 13. Items 5 and 6: GPU blits and framebuffer-fetch barriers (tools/oceanmetal)

Status of both items from the code and the logs of boots 147-162, and what this round adds.

### 13.1 Item 5: blits

- **Already on the GPU** (93b8351, §7): every `copyFromTexture:` form, buffer → buffer and buffer ↔
  texture copies run on the 2D engine (CP_BLIT, Mesa's fd5_blitter sequence, the same packets as the
  2092 publish blit) inside the GPU stream: no drain. CPU steps remain only for odd texel sizes (3, 6,
  12 bytes), bases / pitches not 64-byte aligned, repacked IOSurface planes, coordinates past 16383,
  overlapping buffer copies, `fillBuffer:` and `generateMipmapsForTexture:`. `OCEANMETAL_BLIT_CPU=1`
  sends every copy to the CPU path again (A/B).
- **What backboardd still does on the CPU**: only `generateMipmapsForTexture:`. Boot 147
  (`live-20261228-191913.txt`) and boot 162 (`live-20261229-042511.txt`): `blit: on the CPU ...` lines
  name only that call, frames2 has `blits ... CPU 0.03-0.14` per frame with `CPU steps 0.01-0.09 ms`
  (one mipmap chain about 0.7 ms of CPU, plus the drain around it, every 7-30 frames), and every copy
  CA makes is a GPU blit. No fills, no copy fallbacks.
- **Not done: mipmaps on the GPU.** The 2D engine copies bits without scaling (Mesa's a5xx blitter
  refuses scaled blits; the BLIT_OP_SCALE path is unverified on this GPU), so a GPU path needs a
  textured-quad draw per level with a downsample shader of our own, i.e. a new internal draw path
  (sampler, texture state, varyings) for ~0.1 drains per frame. Left until the new counters show more.
- **Added**: frames2 splits the CPU blit count by kind (`CPU X (mipmaps M, fills F; CPU steps K, T
  ms)`, the rest are copies the engine could not address), and the first 8 mipmap generations are
  logged with their texture (`blit: generateMipmapsForTexture: on the CPU (the first 8 logged): WxH
  format F, N levels`), to size a GPU path.

### 13.2 Item 6: framebuffer-fetch barriers

- **FS check** (93b8351, §7): the barrier (CCU flush + WFI, then UCHE invalidate + WFI for a continued
  draw) is emitted only when the compiled FS samples a `[[color(n)]]` slot (mkcache.py `fb_reads` on
  the ir3 assembly; `OSC_F_FB_UNREAD` otherwise). Offline check, new: `python3 -I
  tools/metalsh/shstats.py --fb [LABEL ...]` classifies every work file. Current cache: 2293 work
  files declare `[[color(n)]]`, **1009 read it** (barrier), 1284 never do. Every hot UI shader
  (image layer, colour fill, opacity, corners, masks, cross-fade, colour-matched images) never reads
  it; the readers are the generic fallback, `luma_boost_lph`, `p3_clamp_lph` and the blend-mode sets
  (`fc_blend_function` ≠ 54 / `fc_dest_count` 1, e.g. `BpldA2Xhf/A1`). Boot 162's lock screen: 6
  barriers per frame, busy frames 7-23.
- **Overlap test (new, render.c + m8core.c `om_fbw_need` / `om_fbw_note`)**: a continued draw that
  reads the render target reads only its own pixels, so it needs the barrier only if a draw since the
  last colour flush (the pass's first draw in the stream, or the last barrier) wrote a pixel it can
  touch. Each draw's rectangle is viewport ∩ scissor (`gm_draw_rect`; the emitter programs both as
  scissors, so nothing outside is written or read); the encoder keeps the rectangles drawn since the
  last flush (64, then a bounding box: only ever larger). The first draw of a pass in the stream keeps
  its barrier (it comes after the previous draw's fini and the restore: the pipeline is already
  drained there). The GMEM recording path is unchanged. Argument for pixel (not cache-line)
  granularity: a pixel no draw wrote since the flush has its flushed value in memory, whatever the
  colour cache holds for its neighbours; a texture-cache line fetched since the last invalidate can
  only be stale for pixels written after the fetch, and those are in the list.
- How much it can leave out: CoreAnimation does scissor its reading draws (`OCEANMETAL_DUMP` boots
  02:32 / 02:40, `live-20261229-023210.txt`, `-024040.txt`: `sc 369,185,256,256`, `sc 61,1,34,13`
  on 192x64 targets), but many are full-screen (`luma_boost`, `p3_clamp`). Replaying the 105 dumped
  reading draws of those boots through the rule: 15 of 105 would leave the barrier out (14 %; the
  dump covers only the first draws). So expect **1-3 fewer drains per busy frame**, not most of them.
- **Env vars**: `OCEANMETAL_FB_OVERLAP=0` restores the old rule (every reading draw drains);
  `OCEANMETAL_FB_BARRIER=all` goes back to boot 115 (every FS that declares `[[color(n)]]`, overlap
  test off). mtl-probe switches the overlap test with `-oceanSetFbOverlap:`.

### 13.3 Checks

- **m8-host `pass`** (check.sh via m8-check.py): a continued reading draw without the barrier is
  exactly the continued stream minus the barrier and the texture cache invalidate; `pass fbw`:
  200000 random draws against a per-pixel model of what was written since the last flush (a reading
  draw over a written pixel always gets the barrier: `all got the barrier: yes`), and CA's shape (a
  full-screen layer, a 5x8 grid of scissored reading cells, the grid shifted by half a cell): 2
  barriers, 78 left out of 80.
- **mtl-probe CA frame `fb fetch overlap`** (mtl-probe-ca.c, after `tiled target`): that frame on the
  GPU with CA's plus-darker fill (`BpldA2Xhf/A1`), 10 frames with the overlap test off (the old path)
  and 10 with it on; both pictures must be equal pixel for pixel, and the wallpaper, a cell over the
  wallpaper and a cell over a cell must be three different colours (the reads happened and saw the
  earlier draws). It also gives the price of a drain: GPU ms per frame with 80 against 2 barriers.
  With GMEM on for the pass (`OCEANMETAL_GMEM`, not the default) the recording keeps every barrier
  and the test fails on `left out 0`.

### 13.4 Next boot: what to read

Any of §12.3's boots (I1 onwards: the same bundle carries this); nothing to add to the payload (the overlap
test is on by default). Read:
- mtl-probe: `CA frame: fb fetch overlap: barriers 2 / left out 78 (old path 80 / 0), GPU per frame X
  ms (old path Y ms); 1094400/1094400 pixels equal; wallpaper 0xffc0a080, one cell ..., two cells
  ... : PASS`. (Y − X) / 78 is the cost of one drain on this GPU (the plan's estimate: 20-80 µs).
  The `plus-darker estimate` is informative (CA's exact formula is not known), not a criterion.
- backboardd `frames2:`: `fb-fetch barriers B (left out L: no overlap)`: L / (B + L) per screen (the
  replay says ~15 %); `blits GPU G / CPU X (mipmaps M, fills F; ...)`: X = M expected;
  `blit: generateMipmapsForTexture: on the CPU` lines (which textures).
- screenshots of every step unchanged; anything wrong in blend-mode content (Control Center modules,
  the dock, vibrancy) → `--caenv "backboardd OCEANMETAL_FB_OVERLAP=0"` and compare.

**Expected gain**: GPU exec −(L × drain cost) per frame: with 1-3 drains left out and 20-80 µs each,
0.02-0.25 ms per frame. Small; the mtl-probe line turns the drain cost into a measurement, which
also says whether the remaining 6-23 barriers per frame are worth more work (e.g. GMEM for the
reading passes, item 12). Item 5 adds nothing measurable now: its gain (every copy off the CPU) came
with 93b8351. **Risk**: a reading draw whose pixels lie outside its viewport ∩ scissor would read stale
memory; the emitter's screen and viewport scissors make that impossible for writes and fragment
invocations, and the probe's pixel A/B covers the overlapping and the disjoint case.

## 14. Where the frame time goes: one frame in flight (xnu 2180-2181, frames4, not booted yet)

The question from boot 167 (`device-info/logs/live-20261229-095519.txt`, the window at line 8369): encode
8.86 ms (driver 3.23, CA 5.62), GPU window 18.60 = exec 11.48 + submit ioctl 0.79 + post-GPU sync 0.26 +
**other 6.06 ms**, yet 25-37 fps with most frames late. If encode and GPU overlapped, it would be ~50 fps.
Boots 172-173 (`-104317`, `-105135`: `oceanfbgpu=1`, then the luma boost off) are used below as well.

### 14.1 Findings

1. **"other" is not a per-frame cost.** In the steady windows of boot 167 it is 0.7-2.6 ms (lines 6407,
   6433, 6525-6632, 7850, 8014: 0.70, 0.91, 1.96, 1.22, 1.33, 1.11, 2.09, 2.02, 0.83, 1.32). It holds the
   pre-GPU sync (0.18-0.34 ms, done in the submit path but outside the ioctl), the resource list and the IB
   copy, the wait behind the previous frame on the ring, and the fence interrupt plus the completion
   thread's wake-up.
   - The large values (6773: 4.39, 6836: 20.50, 6923: 18.59, 7956: 8.27, 8370: 6.06) all come from windows
     whose GPU max is 79-235 ms while exec max is 20-51 ms. So a few frames sat 100-200 ms outside GPU
     execution: app launches (new imports at 6836-6905) and the frame grab's draw dumps (8065-8366,
     `OCEANMETAL_GRABDUMP`, in the very window the question quotes).
   - Inside a frame the GPU never idles: every `frame passes:` line has span = exec. The gap sits before
     the first pass or after the last one.
   - Nothing splits it further today. That is what the new `frames4:` line does (14.2).
2. **Only one frame is ever in flight between SwapEnd and the panel.** The kernel's first SwapWait lines show
   the order per frame: `SwapWait 1`, `SwapWait 2`, swap 3; `SwapWait 2`, `SwapWait 3`, swap 4. That is
   SwapWait(N-1), SwapWait(N), SwapBegin(N+1). The SWEET FPS counts confirm 2 calls per frame (120 at 60
   frames, 90 at 45, 64 at 32).
   - The second call is for the swap CoreAnimation made last. It returns only when the present thread has
     N on the panel: N's GPU work done, plus (for a frame in CA's own swap surface) the 4.4 MB invalidate
     and the CPU copy.
   - So CA can swap N+1 no sooner than N's **present latency** P after N's SwapEnd. Boot 167: P = 17.3-20.4
     ms avg (max 46-57) by CPU copy, copy 4.1-4.5 ms, for about half the frames (CA alternates IOSurface 1
     and its own surface). Boots 172-173, GPU copy: P = 17.2 / 11.0-14.7 ms avg, max 37-62.
   - With P > 16.7 ms every swap comes P − 16.7 ms later than the one before. After two or three frames CA
     misses a tick, and that frame shows for 33 ms: 30-45 fps.
   - It also matches SwapWait's 1-5 ms average per call (the slipping part) and the 50-90 % "late".
3. **CA's render thread does not wait for the GPU through Metal.**
   - `commitAndWaitUntilSubmitted` returns once queued (`wait avg 0.00`, 0 waits).
   - waitUntilCompleted: 0.04 calls per frame. In the quoted window they total 0.92 ms per frame, window
     max 67.8 ms (`CA_FORCE_RESOURCE_SYNC`); elsewhere 0.
   - The driver queues every frame at once (s_can_start only holds frames that write copied resources). So
     the only frame-to-frame coupling is the IOMFB SwapWait above.
4. **Where SwapWait is ~0, the limit is upstream.** SwapWait is 2-6 us in Settings / keyboard and many boot
   173 windows. Boot 167 Settings: encode 10-16 ms plus CA's own work. Boot 173 windows of 27-36 fps: encode
   7-9 ms and GPU window 8-16 ms. In those windows the render thread or SpringBoard's commit rate sets the
   pace, not the GPU or the panel. Two frames in flight gains nothing there; frames4's commit-to-commit bins
   tell the two cases apart.
5. **The 60 Hz grid.** Since 2102 the present is not on the grid: the present thread copies at GPU
   completion, and the panel scans by itself. The grid paces only CA's display link. A frame that is not
   swapped before the next tick waits for the one after, which is the 33 ms.
   - Presenting "at the next grid tick" would add latency and gain nothing.
   - Triple buffering would need a third page inside CA, which has 2 (docs/m9-bringup.md §13).
   - The kernel can give the same effect by not holding the swap of N+1 on N (14.2).

### 14.2 Changes

- **xnu 2180** (`oceanfb_depth`, default 1 = unchanged). With **`oceanfb_depth=2`**, SwapWait of the *newest*
  swap (id = the last SwapBegin's) returns at once when that frame reaches the panel in GPU order:
  - every enabled layer is the panel's own surface (OceanMetal draws into its private copy and blits it into
    the panel memory inside the command buffer), or
  - the frame went to the GPU copy (2092, `oceanfbgpu=1`), queued on the ring right behind the frame.

  Whatever CA draws next is queued after it on the single ring. So even if CA's pool hands the same surface
  out again at once, the GPU still reads it before it is overwritten. CA then swaps N+1 while N is on the
  GPU: two frames in flight. The page-reuse wait (SwapWait of the older swap) and every CPU-copied frame
  wait as before.

  New log line after each SWEET FPS (`sweetfps=1`):

      SWEET FPS2: SwapWait newest swap N, avg U max U us (K at once: oceanfb_depth=D), older M, avg U max U us;
      newest waited for U us after its SwapEnd; last SwapWait to next SwapEnd avg U max U us; SwapEnd to SwapEnd
      avg U us (<= 18 ms a, <= 35 ms b, longer c); CPU-path frames P: queued U + GPU fence and invalidate U
      (max U) + copy U us; replaced before shown R

  The first 8 SwapWait calls also log CA's 2nd and 3rd arguments (`SWEET FB: SwapWait N: arguments 2 and 3
  ...`; one may be a timeout).
- **xnu 2181**: the frame grab (2150) on the GPU-copy path. gpuWatch grabs once a copy's fence passed. With
  `oceanfbgpu=1` (now the boot-ui default) the grab otherwise fell back to one flagged copy.
- **OceanMetal `frames4:`** (two lines after `frames3:`, logging only, no switch). Per timed frame, the GPU
  window is cut at:
  - the first submit ioctl;
  - the first pass's start and the last pass's end (always-on counter);
  - the completion thread's OGPU_WAIT entry and return.

  The host / GPU clock offset is the window's best fence-to-wake. So "to the first pass" is too long and the
  fence-to-wake too short by the best wake-up latency (tens of us); their sum is exact.

      frames4: per frame (K of N timed): GPU window W = setup S (resource list, pre-GPU sync, IB copy) + submit
      ioctl I + to the first pass Q (behind earlier GPU work B, in J frames) + passes P (gaps G) + fence to the
      completion thread F (of it busy with earlier frames C) + retirement R ms; in flight at submit avg A max X;
      GPU idle before a frame avg D ms (back to back M of L)
      frames4: commit to commit avg T ms (<= 18 ms a, <= 35 ms b, longer c); slowest GPU window Y = setup ...
      + ioctl ... + to the first pass ... + passes ... + fence to the completion thread ... + retirement ... ms;
      GPU clock offset from the best fence-to-wake (clock jumps Z)

  The fields:
  - "behind earlier GPU work": the previous timed frame's last pass ended after this frame's submit.
  - "busy with earlier frames": the completion thread entered its OGPU_WAIT after the frame's last pass
    ended.
  - "in flight": command buffers committed and not yet retired at the first submit, this one included.
  - "clock jumps": the GPU counter restarted (a power collapse), so a new offset was taken.
- Host checks: `tools/oceanmetal/build.sh` and `check.sh` pass (`OM_RE_ROOT` = the main checkout). The xnu
  patches are built by CI.

### 14.3 Boot plan (the main session boots; one change per boot)

The kernel is main's CI build with 2180-2181. The base is boot 173's boot-args and payload, `oceanfbgpu=1`
included (`build/boot-ui.sh` default).

| boot | change | read |
|---|---|---|
| L1 | new kernel + new bundle, nothing else (`oceanfb_depth` 1) | `SWEET FB: oceanfb_depth=1: ...`. `SWEET FPS2:` per second: newest-swap SwapWait avg (expect ≈ P − 16.7 when busy, 1-5 ms), older ≈ 0. "last SwapWait to next SwapEnd" should be ≈ 0.1 ms: the wait sits right before the swap (finish_update), which is the assumption behind 2180; ≈ encode time would mean it sits before the encode. SwapEnd bins (<= 35 ms dominating on busy steps). `frames4:` on home / swipes: Q, B, F and C per frame, in flight ≈ 1-2. The 2nd / 3rd SwapWait arguments |
| L2 | L1 + boot-arg **`oceanfb_depth=2`** | `SWEET FB: oceanfb_depth=2: ...`; `SWEET FPS2: ... (K at once ...)` with K ≈ the newest count (every frame GPU-ordered with `oceanfbgpu=1`); newest avg → ~0; SwapEnd bins move to <= 18 ms; `SWEET FPS` frames/s and late per step against L1; `frames4:` in flight max 2-3, "behind earlier GPU work" up (frames now queue: the GPU window grows, that is expected; throughput is the SWEET FPS / commit-to-commit numbers); `replaced before shown` small. Step screenshots against L1's (old or torn frames would mean a surface reused too early); `OCEAN GRAB` lines (2181: grabs on GPU copies, no flagged fallbacks) |

Without `oceanfbgpu=1` only the frames into IOSurface 1 (about half) are GPU-ordered. `oceanfb_depth=2`
then helps only those, and the CPU-copied ones wait as before.

### 14.4 Expected gain and risks

- **Expected** [est.]: only where the newest-swap SwapWait is the limit, i.e. SwapWait avg 1-3 ms per call.
  These are the home / app-switcher / swipe windows of boots 167 and 173 at 33-47 fps with encode 7-11 ms and
  GPU exec 11-14 ms.
  - With two frames in flight the swap of N+1 no longer waits for P(N). The constraint becomes the page
    reuse (P ≤ 33 ms) and the throughput max(CA's frame, GPU per frame).
  - That is ~50-60 fps where both are under 16.7 ms: +10-15 fps on those steps, roughly a quarter more on
    them.
  - Nothing on the CA-bound windows (SwapWait ~0) or the GPU-bound ones (Control Center / notifications,
    exec 20-28 ms).
  - Latency: one frame more between the commit and the panel.
- **Risks**:
  - A CPU writer of a swap surface that the GPU order does not cover. OceanMetal's CPU blit steps and
    `replaceRegion:` run after the frame's own earlier GPU work, not after the kernel's GPU copy. CA does
    not CPU-write swap surfaces, so none is known. It would show as a torn or early frame.
  - The present thread drops a pending frame that a newer one replaces (counted).
  - 2181 holds fCopyLock during a grab copy, so SwapEnd's GPU copy waits a few ms while a grab is armed.
  - The CPU-copy ordering hazard of today stays when `oceanfbgpu=0`: a CPU copy of frame N can land after
    the GPU publish of frame N+1.
  - Off: drop `oceanfb_depth` (default 1).

### 14.5 Boot 177: hard hang with 2180-2181; xnu 2182 switches

Boot 177 ran 2180-2181 with `oceanfb_depth=2` and `oceanfbgpu=1` (`device-info/logs/live-20261229-113756.txt`).

- depth 2 worked: `SWEET FPS2: SwapWait newest swap 53, avg 2 max 7 us (53 at once ...)`. The older-swap
  wait took over (avg 4.8 ms, max 23.5 ms), and the SwapEnd bins moved to <= 18 ms (50 of 60).
- Then the phone hung hard during mtl-probe's GMEM tests. The log stops at line 5852; USB was gone and the
  phone reset about 2 minutes later with no panic record.
- Boot 178 ran the same payload on the kernel without 2180-2181 and was fine.

Review of 2180-2181: no lock cycle was found.
- No lock is held across a fence wait.
- The early return takes only fLock.
- gpuWatch takes fCopyLock only after the copy's fence passed, and only while a grab is armed. No grab was
  armed in boot 177.
- The one unusual construct was the statistics' IOSimpleLock: short sections with preemption off, on the
  SwapEnd, SwapWait and present-thread paths.
- The hang is not explained yet. It may also be the GMEM tests themselves (one good boot of each does not
  rule that out).

**xnu 2182** makes each part switchable and turns the least proven one off by default:
- The SWEET FPS2 statistics use an IOLock (mutex). `oceanfbstat2=0` removes them, with no lock and no
  counting.
- 2181's grab on the GPU-copy path now needs `oceangrabgpu=1` (default off).
- `oceanfb_depth` stays default 1.
- `oceanfbstat2=0 oceangrabgpu=0` (with `oceanfb_depth` at 1) behaves as the kernel before 2180. Start line:
  `SWEET FB: patch 2182: SWEET FPS2 statistics on|off (oceanfbstat2), frame grab on the GPU-copy path
  on|off (oceangrabgpu)`.

Bisect (new kernel, boot 178's payload; stop at the first hang):

| boot | boot-args added | tests |
|---|---|---|
| M1 | `oceanfbstat2=0` | the 2180-2182 code with everything new off: should equal boot 178 |
| M2 | (none: statistics on, IOLock) | the statistics |
| M3 | `oceanfb_depth=2` | two frames in flight |
| M4 | `oceanfb_depth=2 oceangrabgpu=1` | the GPU-copy grab |

If M1 hangs, the hang is not in these patches; rerun boot 178's kernel to separate it from the GMEM tests.

## 15. Driver CPU per draw and per commit (boot 167 onwards; tools/oceanmetal)

### 15.1 What the logs say

Boot 167 (`device-info/logs/live-20261229-095519.txt`, the window at line 8373, 112 frames, 40 draws a
frame), per frame:

| item | ms | per call | measured parts |
|---|---|---|---|
| draws | 2.38 (x39.2) | 61 µs | emitter 23, bindings 3, tables 12: **23 µs not attributed** |
| om_note | 0.17 (x262.5) | 0.65 µs | the table lock and hash lookup of every method call |
| commit | 1.32 | | `frames2:` submit ioctl 0.79 + pre-GPU sync 0.34 (1.39 OGPU_SYNC) = 1.13 of it |
| log | 0.25 (x10.3) | 24 µs a line | the frame grab's `dump draw` lines (OCEANMETAL_GRABDUMP, 1147 in this log) |

Later logs have the same shape and are heavier. `live-20261229-105135.txt` has 58-75 µs per draw
(emitter ~28, tables ~18). Its **commit is 2.75-2.83 ms, and 2.3-2.7 ms of that is the submit
ioctl**: `read imports 2.0` per frame, i.e. the kernel cleans the read-only imports (the wallpaper's
surfaces, for example) in every SUBMIT2. The pre-GPU sync is 0.2-0.36 ms.

What this means:
- **Logging is already cheap when nothing is dumped.** Windows without a grab show `log 0.00-0.05
  ms x0.1-1.0`, which is the frame lines themselves. Nothing is formatted before it is due:
  - the periodic lines are formatted only when their window ends (`fl_on`, `om_perf_window`);
  - om_note formats only first calls and new callers;
  - the "first N" lines test their counter before formatting.

  The 0.25 ms is the dump that a PC screenshot asks for: 400 draws, about 10 lines a frame, one
  console write each. `OCEANMETAL_GRABDUMP=0` turns it off.
- **Commit is the kernel's cache maintenance**, not driver bookkeeping. 85-95 % of it is two cleans:
  - SUBMIT2's clean of the listed read imports;
  - the driver's pre-GPU clean of CoreAnimation's cached buffers. Whole buffers are cleaned,
    because their `-contents` writes are not tracked.

  The driver's own part is about 0.1-0.2 ms. The lever for the first clean is
  `OCEANMETAL_SEED_SKIP=1` (§8, §10.5): an import whose seed and sampled hash are unchanged is
  neither listed nor cleaned. It is still opt-in.
- **The per-draw time cannot be profiled on the PC.**
  - m8-host's bench runs the same emitter at 0.45 µs per draw (a continued draw of one pipeline,
    266 dwords). Built with the device's `-fno-builtin` it is 7 % slower, because every `memcpy` /
    `memset` becomes a call.
  - A CoreAnimation draw is 440-900 dwords plus a 2 KB texture table. The table covers 31 slots
    because the draw's `[[color(0)]]` input is slot 30.
  - The phone takes 23-28 µs for that draw. That is about 50x the PC's time for about 3x the work.
  - The difference is memory (write-combined stores, cache misses between CoreAnimation's own work)
    and call overhead, and only the phone can measure those. Hence the counters below, printed in
    every window.

### 15.2 The new counters (om_perf version 4) and the line to read

A third `frame CPU` line follows the two of §10.3 in every frame-line window:

    frame CPU (us per draw): draw D = pre P + lock L + state S + bindings B + tables T + prep R +
    emitter E (WC copy C, KB K) + post O + untimed U; timer N ns; around the body A; keeps xK (new xN);
    per frame: prebakes xP (Z us each), arena switches xS (Y us each; copies xC), viewport kept xV,
    om_note fast xF of xM; commit C = submit S (pre-GPU sync Y, ioctl Z; ranges xR) + rest Q

- **draw** is the first line's `draws` divided by its count, split into `m8_draw_body`'s phases:

  | phase | what it covers |
  |---|---|
  | `pre` | from the call to the draw lock: the pass, the framebuffer, the shader code views and their keeps |
  | `lock` | waiting for the draw lock |
  | `state` | the 4 KB draw-state template copy, viewport, scissor |
  | `bindings`, `tables` | as before |
  | `prep` | index buffer, program prebake check and prebakes, stream room and placement |
  | `emitter` | as before; of it, `WC copy` is the scratch → stream / arena copy, `KB` per draw |
  | `post` | stream end, rectangles, pass log, the dump poll, the first-draw lines |
  | `untimed` | what the phases miss: the timers themselves and the gaps between them |

- **timer** is what one `mach_absolute_time` costs in this process, measured when the line is made
  (64 calls). It tells how much the counters cost: a draw now reads the timer about 8 more times than
  before. `OCEANMETAL_DRAW_PHASES=0` turns the phase timers off; the phases then read 0 and the draw
  time is the uninstrumented one.
- **around the body** is `m8_draw`'s own time outside `m8_draw_body` (the luma test), per draw.
- **keeps** per draw counts the `keep()` calls (shader code, buffers, textures, arena tables).
  `new` counts those that reached the command buffer through `om_cb_hold`, i.e. were not yet kept by
  this encoder.
- **prebakes** counts program packets built. That happens once per pipeline, so it is frequent only
  on screens with new pipelines.
- **arena switches** counts the times the current 64 KB arena was full and the next one was taken.
  `copies` counts the `set*Bytes` cached copies made (15.3).
- **viewport kept** counts the draws that used `OCEANMETAL_VP_CACHE` (15.3).
- **om_note fast** counts the calls answered without the table lock (15.3), next to all om_note
  calls.
- **commit** is the first lines' `commit`, split:
  - `submit` is `s_submit` run on the committing thread (CA's render thread, where `om_sched_add`
    pumps the scheduler), with its pre-GPU sync and SUBMIT2 ioctl;
  - `ranges` is how many GPU ranges went out that way; the completion thread submitted the rest;
  - `rest` is the driver's own commit work: dispatch groups, locks, the segment list, the scheduler.

mtl-probe prints the same phases for its CA frame:

    CA frame timing (...): draw phases per frame: pre ..., lock ..., state ..., ...; commit's submit ...

It also has a new test, `viewport cache` (15.3).

### 15.3 Changes (tools/oceanmetal; `build.sh` and `check.sh` pass, the M8 streams IDENTICAL)

1. **om_note without the lock** (oceanmetal.c). An entry whose four caller slots are taken can log
   nothing more, so a call to it only counts. Boot 167 makes 262 om_note calls a frame, almost all of
   this kind.
   - Such entries are published in a lock-free table by `onc_hash`, once, under the lock, with
     release.
   - A call that finds its own entry there adds to its count atomically and returns.
   - Every other call takes the locked path as before, so the logging decisions do not change.
     note-host.c's check of notecore.h still holds, because the table logic is untouched.
2. **memcpy / memset inline** (`sysinc/string.h`). `-fno-builtin` made every `memcpy` / `memset` a
   call into libSystem. That included the 2- and 4-byte ones in the emitter's inner loops:
   `emit_consts` reads each pushed constant with a 4-byte memcpy, and `fui` and the border colour
   fields use them too.
   - The header now maps both to `__builtin_memcpy` / `__builtin_memset`. Small constant sizes are
     inlined; the rest still call libSystem.
   - `memset(p, 0, n)` becomes `bzero`. `bzero` is now in `tbd/libSystem.tbd`, and check-cache finds
     it in the 20H392 cache.
   - The emitter's call sites went from 43 to 3. The semantics and the bytes are the same.
3. **Arena copies only when used** (render.c). The cached copy of an arena (64 KB) is needed only for
   `set*Bytes` data (§10.3's pushed-constant reads). Every arena switch malloc'ed a new copy and freed
   the old one, yet boot 167's backboardd makes no `set*Bytes` call at all (`bytes x0.0`).
   - The copy is now made at the arena's first `set*Bytes`.
   - Bytes handed out before that have no copy and are read from the arena. That is the old path for
     a failed malloc.
4. **OCEANMETAL_VP_CACHE=1** (render.c). This one changes the stream, so it is opt-in. A draw that
   continues the pass in memory, with the same viewport as the previous draw, leaves out the WFI, the
   viewport registers and the viewport-scissor registers (`ds.vp_cached`, 11 dwords).
   - Mesa's fd5_emit_state writes these registers, after a WFI, only when the viewport is dirty. Our
     GMEM recordings already skip them the same way.
   - It is correct because a continued draw follows the previous one in the stream with nothing in
     between (the previous draw's fini is overwritten). The registers therefore still hold that draw's
     values.
   - Before, every continued draw drained the GPU once for the WFI.

   Checks:
   - m8-host `pass` (check.sh): for every pipeline pair, the continued draw with `vp_cached` must be
     the continued stream with exactly one 11-dword block left out: the WFI,
     `GRAS_CL_VPORT_XOFFSET_0` x6 and the viewport scissor. The relocations must be the same, shifted
     past the block. A deliberately wrong expectation fails all 8 pairs.
   - mtl-probe `viewport cache`, the pixel test, runs after `fb fetch overlap`. It draws that test's
     frame (a wallpaper and 80 scissored plus-darker cells, one viewport) 10 times with the cache off
     and 10 times with it on (`-oceanSetVpCache:`):
     - the two pictures must be equal pixel for pixel;
     - with the cache on, 80 of the 81 draws must keep the viewport; with it off, none.

     It also prices the WFIs:

         mtl-probe: CA frame: viewport cache: kept 80 of 81 draws (off 0), GPU per frame X ms (off Y ms);
         1094400/1094400 pixels equal, status 4: PASS

5. **The counters** (15.2): om_perf.h version 4, the render.c phases, cmdbuf.c `s_submit` on the
   committing thread, and omperf.c's line. The phase counters inside the draw lock are plain stores,
   not atomics. ARMv8.0 has no LSE, so each atomic add would be an exclusive-monitor loop.

### 15.4 Not done (and why)

- **Commit ≤ 0.4 ms** requires taking the kernel's clean of unchanged read imports out of SUBMIT2.
  That is `OCEANMETAL_SEED_SKIP=1` (boot B below), not a driver-side shortcut.
  - A range-limited clean of CoreAnimation's cached buffers (only what the frame's draws bound) would
    cut the pre-GPU sync. It needs per-binding byte ranges: vertex counts, index ranges, shader buffer
    sizes.
  - Left until the `pre-GPU sync` share of `commit` shows it is worth doing.
- **Skipping unchanged state groups in the emitter** and **trimming the 31-slot texture tables** both
  change the streams beyond the viewport case.
  - The state groups are blend, rasterizer, vertex fetch, and the 16 direct texture descriptors that
    an indirect FS also gets.
  - They are worth doing if `emitter` / `WC copy` dominate the new line. The emitter (tools/metalsh)
    is unchanged.
- **The 4 KB draw-state copy** per draw stays until `state` shows that it matters.

### 15.5 Next boot, what to read, expected gain, risks

**Boot A**: any boot with the new bundle (§12.3's payload, or §14.3's L1: nothing to add, the counters are always on). Read:
- `frame CPU (us per draw)`:
  - which phase holds the ~23 µs that boot 167 could not place (`pre`, `state`, `prep`, `post`,
    `untimed`);
  - how much of `emitter` is the `WC copy`;
  - `timer N ns`. If it is hundreds of ns, the kernel gives user space no timebase and every counter
    costs that much; then use `OCEANMETAL_DRAW_PHASES=0` for the timing boots;
  - `arena switches` and their µs;
  - `om_note fast`, which should be close to all calls;
  - `commit = submit (pre-GPU sync, ioctl) + rest`.
- The first two `frame CPU` lines: `om_note` ms should be down. Compare `draws` µs per draw against
  boot 167 and the 105135 log at the same draw counts.
- mtl-probe:
  - `viewport cache: ... PASS`, and its GPU ms off and on (the price of the WFIs);
  - the `draw phases per frame` line;
  - every other CA frame line PASS.

**Boot B**: A plus `--caenv "backboardd OCEANMETAL_VP_CACHE=1"` and `--caenv "backboardd
OCEANMETAL_SEED_SKIP=1"`. Read:
- `viewport kept` per frame: it should cover most continued draws;
- `frames2:` `GPU exec` against A;
- `read imports R (seed-skipped S, ...)`;
- `frame CPU (us per draw): commit = submit (..., ioctl Z)`, with Z near 0;
- the screenshots of every step against A. A wrong viewport shows as misplaced or clipped layers; a
  stale import as old wallpaper or snapshot content.

**Expected gain** (estimates):

| change | expected |
|---|---|
| om_note | 0.65 → ~0.2 µs a call, −0.1 ms per frame |
| inlined copies | −1 to −3 µs per draw (−0.05 to −0.2 ms per frame) [inf: the phone's libcall cost is not measured] |
| lazy arena copy | one 64 KB malloc / free fewer per arena switch (a few per frame) |
| the counters themselves | ~8 more timer reads per draw (the `timer` field prices them) |
| VP cache (B) | 11 dwords and one GPU drain fewer per continued draw; with 40-80 continued draws a frame, tens of µs to ~1 ms of GPU exec (mtl-probe measures it) |
| SEED_SKIP (B) | commit −0.7 ms (boot 167) to −2.3 ms (the 105135 log) on CA's render thread, i.e. commit at ~0.3-0.5 ms |

Without the opt-ins, driver CPU falls by about 0.2-0.4 ms per frame. Getting draws to ≤ 25 µs needs
the step that the new line points at.

**Risks**:
- The VP cache changes the stream. It is opt-in; the probe compares pixels and m8-check compares the
  words.
- The seed skip can miss a writer that changes a surface without unlocking it. It has been opt-in
  since boot 150.
- The other changes keep the streams and the logging decisions as they were.

### 15.6 Boot 176: `pre` and `post`, om_note's callers, the emitter

The boot 176 log is `device-info/logs/live-20261229-111851.txt`, with OCEANMETAL_VP_CACHE=1 and
OCEANMETAL_SEED_SKIP=1. Its last window:

    draw 52.8 = pre 13.6 + lock 0.4 + state 2.1 + bindings 2.6 + tables 4.5 + prep 1.0 + emitter 16.6
    (WC copy 1.6, KB 4.4) + post 11.3 + untimed 0.6; timer 103 ns; ...; om_note fast x27.9 of x263.7;
    commit 1.07 = submit 0.91 (pre-GPU sync 0.27, ioctl 0.62) + rest 0.15

`viewport cache` PASSes (80 of 81 draws keep the viewport; GPU 5.38 against 5.56 ms; pixels equal).
Read imports are 0.42 a frame, 0.16 of them seed-skipped.

Over the log's 40 windows:
- `post` is 2.3-7.5 µs, except for the windows with a frame grab's draw dump: 11-39 µs (1119 `dump
  draw` lines in the log).
- `pre` swings from 5 to 72 µs. It is low in windows with many draws per pass and high in those with
  few, so it is a per-pass cost charged to each pass's first draw. That first draw begins the pass
  (`enc_begin_ex`):
  - the target's listing (`cb_add_target`, IOSurface use count);
  - the timestamp;
  - for a Clear pass, the M5 clear quad, whose ~575 dwords `cb_emit` wrote one at a time straight
    into the write-combined stream.
- Only 28 of 264 om_note calls a frame took the lock-free path. Most selectors have fewer than four
  callers, so their entries never become full.

Changes (streams unchanged; check.sh passes):
1. **The clear quad through cached scratch** (cmdbuf.c `cb_emit`). The quad is emitted into a
   1024-dword stack buffer and copied with one memcpy. om_pm4.h only appends, so the stream is
   position independent and the bytes are the same (pm4-check compares om_pm4.h with gen-tri.py).
   A chunk without room, or a draw larger than the buffer, takes the old path.
2. **Pass begins counted** (objects.c): `pass_begins`, their time, and within it the clear and the
   target listing. These counters split `pre` into the per-pass part and the per-draw part.
3. **The draw dump written off the render thread** (oceanmetal.c `line_emit_bg`, render.c `m8_dump`).
   - Each line is copied into a 64 KB buffer (two of them, swapped), and a serial dispatch queue
     writes each batch with one `write`.
   - The dump lines stay in order among themselves; other lines may come between them.
   - With no /dev/console, or with the buffer full, the line goes out through `line_emit` as before.
   - `dump_lines` / `dump_ticks` count what the render thread still spends formatting.
4. **om_note by known caller** (oceanmetal.c). A call whose first non-plumbing caller is already one
   of its entry's callers cannot log. Neither can a call with no caller after the first call. Both
   cases are now answered lock-free: (selector, kind, caller) → entry, published once under the
   lock. The decision is the one `onc_count` would make (not the first call, not a new caller), so
   the logging is unchanged. The caller walk was already done outside the lock; it now happens
   first. The fast paths also time only one call in 8 (x8), because a timer read is 103 ns here.

The new fourth line (the third one shortened; the rest moved here):

    frame CPU (per frame): prebakes x.. (.. us each), arena switches x.. (.. us each; copies x..),
    viewport kept x.., om_note fast x.. (by caller x..) of x..; passes xP (U us each: clear C, target T),
    dump lines xD (E us each); commit .. = submit .. (pre-GPU sync .., ioctl ..; ranges x..) + rest ..

Read on the next boot:
- `pre` against boot 176 at the same draw counts, and `passes ... us each` with its `clear` and
  `target` split. If `target` is large, the IOSurface use-count call is the cost (CoreAnimation's
  buffer-reuse test needs it).
- `post` in grab windows: it should be about 3 µs like the others, with `dump lines ... us each` the
  formatting only.
- `om_note fast` should be close to `of x`.

**Emitter (16.6 µs, of which the WC copy is 1.6): state-group skipping is not done.**
- The emitter's time is computing the words, not storing them. Dropping unchanged register packets
  from a draw that was already computed (a shadow of the pass's register values) would save only
  the copy, ≤1.6 µs, and GPU front-end work.
- The CPU gain needs the emitter (tools/metalsh/ocean_a5xx_emit.c) to skip computing unchanged
  groups. Two candidates:
  - memoise the texture / sampler block (the 16 direct descriptors, the 31-slot table, the sampler
    words), keyed by the shader entry and the bound textures and samplers;
  - memoise the blend / rasterizer / depth block, keyed by the pipeline.
- That is a change to a shared file (the tiled-layout work changes the same emitter), and it needs
  its own m8-host check (memoised = recomputed, word for word, over random binding sequences) and a
  probe pixel A/B like `viewport cache`. It is the next step if `emitter` stays the largest phase
  once `pre` and `post` are down.
- Repeated per-draw parsing (`tex_counts` / `oa5_stage_samplers` run in `oa5_border_size`, in the
  table sizes and again in the emitter) is part of the same memoisation.

Expected (estimates):
- `post` back to ~3 µs per draw in grab windows (−8 to −36 µs per draw there);
- `pre` −5 to −15 µs per Clear pass (the clear's WC stores), i.e. −1 to −3 µs per draw at 5-10 draws
  a pass;
- om_note −0.05 to −0.1 ms per frame (~230 more calls lock-free, 7 in 8 untimed).

**Luma boost default (2026-12-29):** OceanMetal now leaves every luma boost draw out by default (the
user chose off: this LCD panel does not need the OLED low-brightness lift; boot 173: GPU exec
16.7 → 13.9 ms). `OCEANMETAL_LUMA_BOOST=1` draws it again; `=0` above is now the default.
