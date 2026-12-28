# ca-swap: backboardd's GPU display path as a standalone test

Status 2026-12-27: built and checked offline (build, Mach-O checks, every import in the 20H392
dyld cache, dev payload with fsck). **Not run on the phone yet.** The numbers under "Expected
output" are the format and what to look for, not measurements.

`tools/oceanmetal/ca-swap.c` (built by `tools/oceanmetal/build.sh` into `build/oceanmetal/ca-swap`)
is step 1 of "Suggested order on the phone" in docs/metal-ca-compositing.md: a client that renders
with Metal into 720x1520 BGRA IOSurfaces and presents them through IOMobileFramebuffer, as
backboardd will once it composites on the GPU.

## What it does

1. **Surfaces.** Two (`--buffers=3`: three) IOSurfaces with backboardd's swap-surface properties
   (boot logs: ids 2 and 3, `720x1520 fmt 0x42475241 bpr 3072`, 4,669,440 bytes): IOSurfaceWidth 720,
   Height 1520, BytesPerElement 4, BytesPerRow 3072, AllocSize 4669440, PixelFormat `BGRA`,
   MemoryRegion `PurpleGfxMem` (CAIOSurfaceCreate's region; SweetSurface ignores it). No
   compression. SweetSurface gives them ordinary wired pages (not contiguous, cached user mapping),
   because the GPU pool is for `backboardd` with `gpu=1` on topaz only.
2. **Metal.** `MTLCreateSystemDefaultDevice()`. The bundle registers its device only in `mtl-probe`
   unless `OCEANMETAL_ALLPROCS=1` is in the environment when it loads (oceanmetal.c), so ca-swap
   sets that and re-executes itself (absolute `argv[0]`, or `$OCEAN_DEV/argv[0]` under the dev
   payload loader) before anything of Metal runs. Without a published `MetalPluginName` it falls
   back to mtl-probe's direct load (`$OCEANMETAL_BUNDLE` or the Extensions path). Then
   `-oceanOpenGPUWithTimeout:` (default 600 s, `--gpu-wait=S`) and one texture per surface through
   `newTextureWithDescriptor:iosurface:plane:` (BGRA8Unorm, usage 5, plane 0).
3. **Frames.** Each frame is one command buffer on the next surface: a render pass with loadAction
   Clear to a colour that walks around a hue wheel, then CoreAnimation's gradient pipeline (QuartzCore
   `default.pipelinelib/functions` libraries 3 and 4, `fixed_vert_lph_spc` / `fixed_frag_lph_cph`,
   the M8 "grad" pair) drawing a 200x200 four-colour quad that bounces across the screen
   (`setViewport:`, cull/winding/fill state, vertices and the pixel-to-NDC matrix by
   `setVertexBytes:`). If that pipeline cannot be built (no shader cache in the bundle, no
   pipelinelib) or with `--m5`, the built-in M5 triangle (static, orange) over the animated clear.
4. **Present.** As backboardd's `IOMFBDisplay::finish_update`:
   `IOMobileFramebufferGetMainDisplay`, then per frame `SwapBegin`, `SwapSetLayer(layer 0, surface,
   0,0,720,1520 both rects, flags 0)`, `SwapEnd`, `SwapWait(token, 100)`.
5. **Pacing.** Before a surface is rendered again, its previous command buffer must be complete and
   (unless `--ignore-hold`) the display must have let go of it: `IOSurfaceIsInUse` reads the
   +0x18 hold counter SweetFramebuffer keeps on a shown surface until the next shown frame
   replaced it and one more vsync passed (CoreAnimation tests the same before reusing a buffer).
   200 ms at most per frame, counted in the summary.

### IOMobileFramebuffer: exports and our kernel

All six functions are exported by `/System/Library/PrivateFrameworks/IOMobileFramebuffer.framework`
in the 20H392 cache (161 exports; the stub is `tools/oceanmetal/tbd/IOMobileFramebuffer.tbd`). Each
export jumps through a per-display function table that `IOMobileFramebufferOpen` fills; for a real
display (not a virtual one) the implementations do:

| function | arguments (registers) | user client call | SweetFramebuffer.cpp |
|---|---|---|---|
| GetMainDisplay(&fb) | x0 | (framework's display list) | services matching IOMobileFramebuffer, opened with type 0 |
| GetDisplaySize(fb, CGSize *) | x0, x1 | sel 8, 2 scalars out, cached as doubles | `fLogicalW/H` |
| SwapBegin(fb, int *token) | x0, x1 | sel 4, 1 scalar out; zeroes the 0x46c record, token at +0x50 | `++fSwapID` (one counter for all clients) |
| SwapSetLayer(fb, layer, surface, CGRect src, CGRect dst, flags) | x0-x3 + d0-d7 | none: `IOSurfaceGetID` into +0x54 + 4*layer, rects, mask bit at +0x104; layer >= 4 is refused | read at SwapEnd |
| SwapEnd(fb) | x0 | sel 5, struct in 0x46c | `AppleCLCD::swap`: holds the surface, **K3: waits up to 100 ms for the last SUBMIT2 that listed it** (patch 2084), records the frame for the vsync copy |
| SwapWait(fb, token, timeout) | x0-x2 | sel 6, 3 scalars (token, timeout, 0) | no-op |

The user client has no entitlement check and keeps a list of clients, so a second process can open
and swap beside backboardd. Its first use of each selector is not logged (backboardd used 4/5/6
first; the "sel N" log line is once per selector per boot).

## The fence measurement

`--sync` (default) waits for completion (`waitUntilCompleted`) before SwapEnd. It is correct with
every driver and kernel, also when the driver falls back to its copy for a surface the kernel cannot
import (the copy-back runs at retirement, on the CPU). `--fence` does what CoreAnimation does:
commit, then SwapEnd straight away. Per frame the program compares its own clocks (mach time, the
same base as the driver's `GPUEndTime`):

- `fence -`: sync mode, the GPU finished before SwapEnd.
- `fence idle`: the command buffer had already completed at SwapBegin.
- `fence waited (GPU done +x ms)`: busy at SwapBegin, and the driver saw it finish no later than
  2 ms after SwapEnd returned: SwapEnd was held for the GPU. The swap ms then include the GPU's
  remaining time.
- `fence NOT waited (GPU done +x ms after SwapEnd)`: SwapEnd returned while the GPU was still
  writing the surface, so the vsync copy may show a half-drawn or old frame.

`GPUEndTime` is the driver's retirement time (completion thread, after OGPU_WAIT), so it lags the
real end by the thread's wake-up; the 2 ms slack covers that. The kernel logs its own view for the
first 8 waits: `OCEAN GPU: swap: surface N waited for GPU submit S: done after U us (done D), CPU
caches invalidated (the GPU wrote it)`, and `swap: surface N still in use by GPU submit S after 100 ms
... shown anyway` when the 100 ms ran out.

**Today's driver does not arm the fence.** The kernel fence is set only by `OGPU_SUBMIT2` with the
surface in the resource list (patches 2083/2084). OceanMetal (cmdbuf.c `s_submit`) submits with
`OGPU_SUBMIT_ASYNC` and checks `OGPU_VERSION >= 2` only, so in `--fence` mode every busy frame should
read `NOT waited`, the summary says so, and the run FAILs. That is the expected result until the
driver moves to SUBMIT2 (driver item 3 / K3 in docs/metal-ca-compositing.md); then the same run
should read `waited` with no kernel "still in use" lines. Copy-fallback surfaces (import refused:
`OGPU_IMPORT of IOSurface failed ... copying it at each commit` in the bundle's log, e.g. without
`oceansmmu=1` on 2082+) are never safe in `--fence` mode even with SUBMIT2.

## backboardd, SpringBoard and the boot config

- `sweetnull=SpringBoard` in tools/mkboot-xnu.sh's boot-args does **not** turn SpringBoard off. It
  names the processes whose writes to `/dev/null` are copied to the console as `|name| text`
  (bsd/dev/mem.c; the default is `backboardd,SpringBoard`). SpringBoard runs, draws the lock and
  home screens, and backboardd composites them with its CPU renderer (OceanMetal registers no device
  in backboardd: boot 85 "back off (device gated to mtl-probe)").
- backboardd presents rarely once nothing on screen changes: surfaces 2 and 3, a burst while the
  lock screen comes up, then about one swap per 30 s (`SWEET FB: N swaps so far (+1)` in
  `live-20261227-200855.txt`), e.g. the clock.
- Both processes swap into the same AppleCLCD. The vsync tick shows the latest recorded frame, so a
  backboardd swap during the test replaces one of ours until the next of ours (a flash, nothing
  breaks). Its swap also drops the hold on our pending surface, which is harmless.

Safe approaches, in order of preference:

1. **Run alongside** (default): the occasional backboardd frame is visible for one frame. Nothing to
   undo.
2. **`--pause-backboardd`** (boot-arg `oceancaswap=2` with `--gate`): `SIGSTOP` to backboardd just
   before the first frame, `SIGCONT` right after the last. A guardian child, forked before Metal
   starts any thread, holds the read end of a pipe and sends `SIGCONT` when the pipe closes, so a
   crash or kill of ca-swap still resumes backboardd. While stopped, SpringBoard's calls into
   backboardd block and HID events queue up; there is no userland watchdog that fires here
   (backboardd hosts SpringBoard's own watchdog, and `wdt=-1`). After `SIGCONT` the panel keeps our
   last frame until backboardd's next swap (up to ~30 s on an idle lock screen).
3. **Do not** `launchctl stop` / `bootout` / `kill -9` backboardd: it is KeepAlive, SpringBoard
   depends on it, and a restart is a full display-server restart (minutes on this phone before the
   UI is back).

ca-swap never presents unless it was started on purpose: by hand, by a payload line written for it,
or with `--gate` only when the boot-args carry `oceancaswap=1` (or `=2`).

## Running it

Kernel: 2081+ with `oceangpu=6 oceanmetal=1` (the boot-85 set). For zero-copy surfaces the
scattered imports of 2082 need `oceansmmu=1`; for the fence test 2083 + 2084 (and a SUBMIT2 driver,
see above). Recommended for watching: `sweetfb_hz=60` (the vsync copy otherwise shows 10 frames a
second) and `sweetfps=1` (a `SWEET FPS:` line a second from the kernel). Needs root
(`/dev/oceangpu`), which payload jobs are.

```bash
tools/oceanmetal/build.sh                      # also builds build/oceanmetal/ca-swap
tools/oceanmetal/check.sh                      # Mach-O + import checks (ca-swap included)
tools/ocean-devpayload.sh --oceanmetal --ca-swap build/devpayload.img
# adds bin/ca-swap and the line "run bin/ca-swap --gate --delay=180"
tools/mkboot-xnu.sh --devpayload=build/devpayload.img xnu/out/kernel.development.sweet \
    build/ocean-xnu-bootNN.img "<the usual boot-args> oceancaswap=1 sweetfb_hz=60 sweetfps=1"
fastboot boot build/ocean-xnu-bootNN.img
```

Without `oceancaswap` in the boot-args the same boot image only prints `ca-swap: boot-arg
oceancaswap not set (--gate): not presenting anything`. Other runs, with `--run` lines instead of
`--ca-swap` (the bundle and the binary must still be in the payload, e.g. `--oceanmetal` plus
`build/oceanmetal/ca-swap`):

```bash
tools/ocean-devpayload.sh --oceanmetal build/devpayload.img build/oceanmetal/ca-swap \
    --run "bin/ca-swap --delay=180 --frames=300" \
    --run "bin/ca-swap --delay=240 --fence --frames=300 --pause-backboardd"
```

(Several `run` lines start at the same time; give them different delays. The 180 s keeps clear of
mtl-probe, which starts at 60 s and uses the GPU for its M10 timing.)

Options: `--frames=N` (300), `--buffers=2|3`, `--sync` / `--fence`, `--m5`, `--ignore-hold`,
`--pause-backboardd`, `--gate`, `--delay=S`, `--gpu-wait=S`, `--interval-ms=N` (sleep between
frames), `--quiet` (summary only), `--stdout` (else `/dev/console`, which the USB live log shows).
Exit status 0 = PASS.

## Expected output

On the console (values illustrative; the bundle's own `oceanmetal[pid ca-swap]` lines interleave):

```
ca-swap: 300 frames, 2 surfaces, sync (waitUntilCompleted before SwapEnd) mode, waiting for the display to release a surface, uid 0
ca-swap: backboardd runs: left running (its own swaps, rare when nothing on screen changes, replace a frame now and then)
ca-swap: MTLCreateSystemDefaultDevice() = OceanMTLDevice
ca-swap: device OceanMTLDevice, asynchronous commits yes (M10)
ca-swap: IOMobileFramebufferGetMainDisplay 0x0, display 720x1520
ca-swap: surface id 41: 720x1520 fourcc 0x42475241 bytesPerRow 3072 allocSize 4669440, planes 0, texture <the driver's texture class>
ca-swap: surface id 42: ...
ca-swap: CoreAnimation grad pipeline (BGRA8Unorm): ok
ca-swap: frame   0 surf 41 hold   0.00 render  12.80 (enc  0.90 commit  0.20 wait  11.70) gpu  11.40 swap   0.30 swapwait  0.05 ms fence -
ca-swap: frame 0 read back through the IOSurface: pixel (712,8) 0xffd92641, clear colour 0xffd92641: ok; quad centre (100,100) 0xff7f007f (drawn)
ca-swap: frame   1 surf 42 hold   0.00 render ...
ca-swap: frame   2 surf 41 hold  95.00 render ...        (hold: waiting for the display to let go)
...
ca-swap: summary
ca-swap:   hold     avg ...
ca-swap:   encode   avg ...
ca-swap:   commit   avg ...
ca-swap:   wait     avg ...
ca-swap:   render   avg ...
ca-swap:   gpu      avg ...
ca-swap:   swap     avg ...
ca-swap:   swapwait avg ...
ca-swap: 300 frames in 30050.0 ms: 9.98 fps (sync, 2 surfaces)
ca-swap: kernel swap fence: not exercised (sync mode: 300 frames finished on the GPU before SwapEnd; --fence tests it)
ca-swap: command buffer errors 0, IOMFB errors 0, display holds not released within 200 ms 0
ca-swap: PASS
```

What to check:
- the read-back line says `ok` and `(drawn)` (or the M5 fallback line, then the triangle colour
  0xffff8000 at the centre): the GPU wrote the IOSurface's own memory (or the copy path did);
- the panel shows the changing colour and the moving quad (every frame with `sweetfb_hz=60`);
- `swap` is well under 1 ms in sync mode (SwapEnd only records the frame on ocean);
- **fps with display holds:** the shown surface is released one vsync after the next frame was
  shown, so with 2 surfaces a frame waits for one panel copy: about `sweetfb_hz` fps (10 by
  default; about 30 with `sweetfb_hz=60`: two vsyncs per frame). `--buffers=3` or `--ignore-hold`
  show what render + GPU alone allow (with `--ignore-hold` the panel copy may catch a frame being
  drawn: tearing, harmless). `hold` in the summary is that wait;
- with `--fence`: `kernel swap fence (own clocks): waited W, idle I, NOT waited N`. The driver submits
  through `OGPU_SUBMIT2` on API 3 (docs/metal-m10.md, *API 3: OGPU_SUBMIT2*), so on a kernel with 2084
  expect N = 0, busy frames read `waited`, `swap` grows by the GPU time, the kernel log has the 8
  `OCEAN GPU: swap: surface N waited for GPU submit S` lines, and the bundle's commit lines say
  `SUBMIT2 x1`. A `NOT waited` frame means the submit went out without the list (an API 2 kernel, or
  the `OGPU_SUBMIT2: ENOTTY` log line).
- kernel side: `SWEET FPS: F frames in ...` (sweetfps=1) counts ours plus backboardd's swaps.

Failures and their lines: `no OceanMTLDevice` (bundle missing, or loaded before the environment
was set), `no /dev/oceangpu`, `no main display`, `surface N: IOSurfaceCreate ... nil`
(newTextureWithDescriptor:iosurface:plane: refused the surface), `grad pipeline ... nil` (then the
M5 fallback runs), `frame N: command buffer status 5 (error: ...)`, `SwapBegin 0x... SwapEnd 0x...`,
`5 bad frames in a row: stopping`.

## Risks

- **GPU writes past the surface.** SweetSurface notes that the GPU resolves whole tiles and gives
  its gpu=1 surfaces 64 spare rows; ca-swap's surfaces have none (as backboardd's own 4,669,440
  bytes). With zero-copy imports a bin resolve past row 1520 would land outside the surface (an SMMU
  fault in the VA window, or the next pages without the SMMU). The M9 IOSurface clear of the same
  size passed on boot 85, but through the copy path. Watch the kernel log for SMMU faults on the
  first zero-copy run. Analysis (docs/metal-m10.md, *Imported surfaces: nothing written past the last
  row*): OceanMetal renders in sysmem BYPASS mode with the window scissor and `RB_RESOLVE_CNTL` set to
  the render target, so there is no bin resolve at all and the last write is row 1519's; surface.c
  only imports a surface whose GPU footprint fits the import (else the padded copy path). What is left
  unverified is the CCU's partial-line write-back, hence still the SMMU fault watch.
- **SIGSTOP of backboardd**: if both ca-swap and its guardian were killed with SIGKILL together,
  backboardd stays stopped (frozen UI) until `kill -CONT` by hand or a reboot.
- **Interleaving with backboardd** (without the pause): a frame of backboardd's now and then; the
  frame statistics are unaffected.
- **GPU sharing**: mtl-probe or another Metal client running at the same time shares the one ring,
  which skews the GPU times. Separate them with delays.
- **Timing source**: render/swap/hold come from mach_absolute_time in ca-swap; `gpu` and the fence
  verdict depend on the driver's `GPUStartTime`/`GPUEndTime` (first submit, retirement).
- The IOMobileFramebuffer prototypes are not from a header (there is no SDK): their argument
  registers were read from the 20H392 implementations (table above). A wrong prototype would show
  as an IOMFB error or a rejected layer, not as a crash of the kernel.
