# M9 bring-up: the first boot where backboardd composites on OceanMetal

Status 2026-12-28: tooling built and checked offline only (§11: specialised shaders and the cheaper draw path, offline too) (`tools/oceandev/build.sh`,
`tools/oceandev/host-test.sh`, `tools/oceanmetal/build.sh`, `tools/oceanmetal/check.sh`). Not booted
yet. Labels as in docs/metal-ca-compositing.md: **[obs]** seen in a binary or a log, **[inf]** inferred.

The driver passes M6-M11 in mtl-probe (boots 83-86, PORTING-PLAN.md). This note makes the next step
(backboardd, the CoreAnimation render server, on our GPU) deterministic, observable and recoverable,
without a root-image change and without a kernel change.

## 1. What the boot logs show (timing)

From the three payload boots of 2026-12-27 (`device-info/logs/live-20261227-200855.txt`,
`-205834.txt`, `-210823.txt`) [obs]:

| log | `exec backboardd` | `exec ocean-devload` | `md0 mounted` | backboardd loads OceanMetal |
| --- | --- | --- | --- | --- |
| 200855 | line 843 | 867 | 914 | 1150 |
| 205834 | 809 | 840 | 878 | 1128 |
| 210823 | 857 | 826 | 892 | 1135 |

- launchd starts backboardd and the loader in the same burst, in either order. `exec SpringBoard`
  comes even earlier (line 740 in 210823).
- backboardd loads Metal's plugin when it creates its Metal context, after IOMobileFramebuffer and
  HID setup, about 240 console lines after the mount. All three boots won the race; nothing orders it.
- If backboardd ever wins, `/System/Library/Extensions/OceanMetal.bundle` is a dangling symlink and
  Metal finds no plugin. There is no retry [obs]: Metal builds its device list once per process
  (`MTLDeviceArrayInitialize` under `dispatch_once`, docs/metal-driver-re.md §1.1), and
  CoreAnimation's `CAMetalContextCreate` also runs once per process (docs/metal-ca-usage.md). A nil
  device therefore means the software renderer until backboardd exits.
- CoreAnimation reads its debug options once (`init_debug`, a `dispatch_once_f`). Any option has to
  be in place when backboardd starts.

So the only robust order is: mount the payload, put the environment in place, then **restart
backboardd**. The bundle cannot wait or retry: before the mount it is not loaded at all.

## 2. Getting options into backboardd without touching the root

- **No CFPreferences.** `init_debug` (QuartzCore, 20H392) calls
  `CFPreferencesCopyMultiple(NULL, "com.apple.coreanimation", user, host)` only if
  `CADeviceHasInternalBuild()` is true. That is `os_variant_has_internal_ui("com.apple.coreanimation")`,
  false on a customer build [obs, disassembly of `init_debug` and its block]. Each option is then
  `CADefaultsGetInt(dict, 0, name)`: `getenv(name)` first, the dictionary (NULL here) second [obs]. A
  `com.apple.coreanimation.plist` for mobile or root is ignored on 16.7.16, and a plist written behind
  cfprefsd's back would be stale anyway. (`CAEnableMetalWhippet` is a separate
  `CFPreferencesGetAppBooleanValue` in `CA::CG::AccelRenderer::acquire`, i.e. apps' accelerated CG
  drawing [obs]. It is not needed here, because the gate keeps every app off the device; see §4.)
- **No launchd plist and no launchctl.** `EnvironmentVariables` in
  `/System/Library/LaunchDaemons/com.apple.backboardd.plist` is a root change. The image has no
  `launchctl` (its `/bin` has only `df` and `ps`) [obs, root listing].
- **What is used: the kernel's injection** (topaz patch 0919, `bsd/kern/kern_exec.c`
  `exec_inject_env`). The writable sysctl `kern.exec_inject` holds `LIBRARY NAME...` groups. A
  program whose file name is a NAME starts with `DYLD_INSERT_LIBRARIES=LIBRARY`. dyld accepts it
  because our AMFI policy allows every DYLD_ variable (`sweet_amfi.c`, `SWEET_AMFI_DYLD_ALLOW_ALL`).
  The kernel logs `topaz: backboardd starts WITH|without DYLD_INSERT_LIBRARIES` at every
  backboardd exec [obs].
  - `lib/ocean-caenv.dylib` (`tools/oceandev/ocean-caenv.c`) is that library. Its constructor
    reads the payload's `devpayload.conf` and `m9.conf` and does `setenv(NAME, VALUE, 1)` for every
    `caenv PROG NAME=VALUE` line whose PROG is the program's name (or `*`). It logs one line:
    `ocean-caenv[57 backboardd]: OCEANMETAL_ALLPROCS=1 CA_...=1 ...`. An inserted library's
    initialiser runs right after libSystem's and before every framework's [inf: dyld4 order], so
    QuartzCore and OceanMetal see the variables.
  - It also carries OceanMetal's own switches: `OCEANMETAL_ALLPROCS=1` enables the device in
    backboardd only.
- **ocean-devload's new lines** (`tools/oceandev/ocean-devload.c`, docs/dev-payload.md):
  `inject LIB PROG...` (appends to `kern.exec_inject`; refuses a LIB that is not a Mach-O,
  because dyld aborts a program whose inserted library is missing), `caenv` (logged only),
  `kickstart LABEL [PROC]` and `watch PROC SECONDS [N]` (§5).
  - `kickstart com.apple.backboardd`: SIGTERM to every process named `backboardd`, SIGKILL after
    5 s. launchd starts it again (`KeepAlive`, ThrottleInterval 10 s). The loader logs the new pid
    and writes `/private/var/tmp/oceanmetal-kick-backboardd.txt` (`boot=S pid=P`), so the crash
    guard does not count this stop as a failure.
- **No root-loader update needed.** `ocean-devpayload.sh` puts these lines into `m9.conf` and ships
  the current loader as `bin/ocean-devload`. `devpayload.conf` only says
  `wait bin/ocean-devload --conf m9.conf`, which the installed loader understands.

## 3. The bring-up option set (`tools/ocean-devpayload.sh --m9`)

All names are in QuartzCore's option tables [obs, `qc_cstr.txt`]; effects from
docs/metal-ca-compositing.md §4 and docs/metal-ca-variants.md.

| option | why |
| --- | --- |
| `OCEANMETAL_ALLPROCS=1` | the device in backboardd only. With boot-arg `oceanmetal=1`, SpringBoard, UIKit and apps stay on the gate (no device, CPU drawing, no Whippet). Simpler than `oceanmetal=2`, which gives every Metal client the GPU |
| `CA_FORCE_GENERIC_SHADERS=1` | only the generic uber-shader sets (1 FS + 1 VS per attachment count) plus the no-constant functions: the smallest shader surface, the fewest cache misses (a miss aborts CA). Needs the driver's global feature flag 0x100000, or CA's generic pipelines are nil without a pipelinelib (§9, boot 94). `--m9-specialised` sets `CA_DISABLE_GENERIC_SHADERS=1` instead: specialised sets, fast shaders, misses fall back (§11) |
| `CA_DISABLE_PRECOMPILED_PIPELINES=1` | the pipelinelib holds Apple-GPU sets (2-3 attachments, memoryless); compile from default.metallib instead |
| `CA_DISABLE_TILE_SHADERS=1`, `CA_DISABLE_INPLACE_SHADERS=1` | no imageblock / tile paths (we report none, this makes sure) |
| `CA_DISABLE_FRAMEBUFFER_COMPRESSION=1` | no compressed swap surfaces |
| `CA_FORCE_RESOURCE_SYNC=1` | `finish_image` waits for completion (context flag bit 14): no CPU/GPU races on images |
| `CA_DISABLE_DIRTY_REGIONS=1` | every frame full: what the panel shows is the whole GPU frame, easy to judge. The first to drop if the frame rate is too low (GPU still at 19.2 MHz) |
| `CA_DISABLE_ACCELERATED_HDR=1`, `CA_DISABLE_HDR_PREWARM=1`, `CA_DISABLE_APL_FILTER=1`, `CA_DISABLE_TONEMAPPING=1` | keep HDRProcessor / compute (APL) away |
| `OCEANMETAL_FRAMELOG_S=10` | the driver's frame line every 10 s (§6) |

Left out on purpose:
- `CA_DISABLE_DETACHED` and `CA_DISABLE_ASYNCHRONOUS` change the display path. That path works today
  in software, so it stays the same.
- `CA_PRINT_SHADERS`, `CA_COLOR_*`, `CA_DUMP_*` and `CA_ENABLE_PERF_SIGNPOSTS` are for a second boot.
  Add them with `--caenv "backboardd CA_COLOR_FLUSH=1"` and so on.
- `METAL_DEVICE_WRAPPER_TYPE`, `MTL_DEBUG_LAYER` and `MTL_SHADER_VALIDATION` would wrap our objects.

## 4. Gate, guard and boot-args

- **Gate** (`oceanmetal.c`, `om_gate.c`; single apps: docs/metal-apps.md section 3): the device is
  registered in mtl-probe, in processes listed by `--metal-apps` / `OCEANMETAL_APPS`, and otherwise only with
  boot-arg `oceanmetal=2` or `OCEANMETAL_ALLPROCS=1`. Recommended M9 boot: `oceanmetal=1` (the
  kernel publishes `MetalPluginName`) plus the caenv line, so the GPU has one CA client.
- **Kernel**: `/dev/oceangpu` opens for backboardd (uid 501) only with `oceangpuallow=1`
  (docs/gpu-uapi.md, kernel 2086+). It also needs K1 scattered imports (`oceansmmu=1`, 2082), the
  K3 swap fence (2084) and hang recovery (`oceanrecover=1`, 2075). IRQ fences are on by default
  (2078).

Boot-args: the default string of `tools/mkboot-xnu.sh` plus
`oceangpu=6 oceansmmu=1 oceanrecover=1 oceanmetal=1 oceangpuallow=1 sweetfb_hz=60 sweetfps=1`
(the last two only for watching: a 60 Hz panel copy and a `SWEET FPS:` line a second).
`oceanmetal=2` instead of `1` is variant B, for a later boot: every process gets the device and
every process gets its own crash guard.

## 5. Recovery

Three layers, from the inside out:

1. **OceanMetal crash guard** (`tools/oceanmetal/om_guard.c`, hooked into `oceanmetal_init`).
   - It runs in every process the gate enables except mtl-probe and ca-swap.
   - At device registration it reads `/private/var/tmp/oceanmetal-guard-backboardd.txt`
     (`boot= fails= armed= cleared=`; the directory is mode 1777, the file 0666).
   - A record that is still armed means the previous start died before it cleared it. That counts
     as a failure, unless its pid is in this boot's kick marker.
   - After **2 failures on the same boot** the driver registers nothing. It logs
     `guard: DISABLED: 2 starts on this boot ended early (limit 2): no OceanMTLDevice ...`. Metal
     then finds no device, CoreAnimation renders in software, and the UI comes back on that start.
   - A start counts as good after 30 commits, or 120 s after arming with at least one commit. The
     guard counts commits by wrapping `-commit` / `-commitAndWaitUntilSubmitted`
     (`class_replaceMethod`; cmdbuf.c is unchanged).
   - A new boot forgets the record (`kern.boottime`).
   - Knobs: `OCEANMETAL_GUARD=0`, `OCEANMETAL_GUARD_LIMIT`, `OCEANMETAL_GUARD_CLEAR`.
   - Reset by hand: reboot, or delete the file.
2. **Loader watch** (`watch backboardd 900 4`, a child of ocean-devload). If backboardd starts 4
   more times within 15 minutes, it removes every payload library from `kern.exec_inject` and logs
   `watch: backboardd restarted 4 times in N s: payload libraries removed`. The next start is
   stock: no caenv, so no `OCEANMETAL_ALLPROCS`, and no device with `oceanmetal=1`. This covers
   what the guard cannot see: dyld refusing the inserted library, or crashes before the driver
   loads or in CoreAnimation's bring-up paths. With the guard acting at the third start, a normal
   driver crash loop never reaches 4.
3. **The phone stays reachable without any UI.** The USB live log, the `fastboot` datagram and the
   screenshot request are kernel code (`bsd/dev/sweet_usb.c`: CDC-ECM, UDP 5141 in, 5140 out,
   PS_HOLD reset on "fastboot"; patches 2015-2019, 2025) [obs]. They need no userland process.
   - `tools/ocean-boot.sh IMAGE` reboots from XNU through that datagram (XNU, then Android, then
     fastboot) and boots the next image.
   - A panic resets after 60 s (`oceanpanicfb=60`).
   - A GPU hang is recovered by the kernel (`oceanrecover=1`).
   - A hung but living backboardd (no crash) is not caught by either layer. The UI freezes; the
     USB log keeps running. Reboot with the fallback image.

**Fallback image**: build it next to the M9 image, same kernel, same payload, with `oceandev=1`
added to the boot-args. The payload is mounted but no job runs: no inject, no kickstart, stock
backboardd in software. The boot-86 image works too.

## 6. Observability

What to expect on the USB log (`/dev/console`), in order:

| source | lines |
| --- | --- |
| loader | `ocean-devload: wait bin/ocean-devload --conf m9.conf`, `running /private/var/ocean/dev/m9.conf`, one `caenv backboardd ...` per option, `inject: kern.exec_inject = /private/var/ocean/dev/lib/ocean-caenv.dylib backboardd`, `kickstart com.apple.backboardd: backboardd pid P: SIGTERM`, `kickstart: backboardd restarted as pid Q after N s`, `watch: backboardd for 900 s, ...` |
| kernel | `exec backboardd` (once per start: count them), `topaz: backboardd starts WITH DYLD_INSERT_LIBRARIES` |
| caenv | `ocean-caenv[Q backboardd]: OCEANMETAL_ALLPROCS=1 CA_FORCE_GENERIC_SHADERS=1 ...` |
| driver | `oceanmetal[Q backboardd]: guard: armed: failures on this boot 0 of 2`, `loaded; OceanMTLDevice : _MTLDevice registered ...` |
| kernel GPU | `OCEAN GPU: ... client N opened by pid Q (backboardd, uid 501): allowed: allowlist (oceangpuallow=1)` (a refusal names the reason, e.g. `CS_VALID clear`) |
| driver, first calls | every selector's first call and up to four callers (`om_note`): the Metal surface CA uses |
| driver, per commit | the first 16 commits of the process (`commit: D draws, W dwords, SUBMIT2 x n seq S: Completed`) and every failed one (`: Error: why`); `commitAndWaitUntilSubmitted: returns once queued ...` once |
| driver, rate-limited | `guard: frames: N commits, +d in 10 s` (every `OCEANMETAL_FRAMELOG_S` s while frames come), `guard: cleared after 30 commits, T s` |
| driver, steady state | `frames: N in T s (F fps); GPU avg A max M ms; encode avg A max M ms; submit ioctl avg A ms; draws/frame D; wait avg A max M ms (K waits); fallback draws X; errors E`, every `OCEANMETAL_FRAMELOG_S` s (0 off) in which frames retired (cmdbuf.c `fl_emit`: GPU = first submit to retirement, encode = first render encoder to commit, wait = `commitAndWaitUntilSubmitted` calls that blocked until completion, fallback = M8 draws through a generic fc fallback) |
| driver, after each frames line | two lines, `frame CPU (ms per frame): encode E = driver D + rest R; driver: encoders .. xN, setters .. xN (bytes xN KB K same xN), draws .. xN (emitter ..), om_note .. xN` and `frame CPU (ms per frame), driver: textures .. xN, IOSurface textures .. xN, buffers .. xN (arenas xN), pipelines .., functions .., uploads .., pre-commit ..; of them: imports .. xN, import frees .. xN, scheduler lock .. xN, log .. xN; commit ..` (omperf.c, docs/metal-m10.md "CPU per frame"): the encode time split into the driver's timed code and the rest (CoreAnimation itself, untimed driver methods) |
| driver, shader misses | `oceanmetal[Q backboardd]: fc-miss: <variants line>  # fc-miss digest=... proc=backboardd`, once per set, also appended to `/private/var/tmp/oceanmetal-fc-misses.txt` (docs/metal-ca-variants.md §8.1) |
| kernel display | `SWEET FB: N swaps so far (+d)`, `SWEET FPS:` (with `sweetfps=1`) |
| failure | `guard: the previous start (pid P) ended before ...`, `guard: DISABLED: ...`, `watch: ... payload libraries removed` |

Collect (PC, `tools/ocean-usblog.sh` running):

```bash
log=$(ls -t device-info/logs/live-*.txt | head -1)
grep -a -E 'ocean-devload|ocean-caenv|topaz: backboardd|^exec backboardd|oceanmetal\[[0-9]+ backboardd\]|OCEAN GPU: .*backboardd|SWEET (FB: .*swaps|FPS)' "$log"
grep -a -c '^exec backboardd' "$log"                      # starts (1 + kickstart + crashes)
python3 -I tools/metalsh/fc-misses.py -o build/metalsh/ca-misses.variants "$log"   # next cache
python3 -I tools/ocean-screenshot.py build/m9-shot.png    # what the panel shows
python3 -I tools/ocean-screenshot.py build/m9-grab.png --grab --count 16 --scale 4   # whole presented frames,
                                                          # copied at present time (xnu 2150; "shot" mixes frames)
```

## 7. Runbook

0. Prerequisites: a kernel with 2082-2086 (2086 or newer: the boot-87/88 kernels) and a
   root with the one-time loader (`tools/ocean-devload-install.sh`, boot 85). Nothing else changes
   on the root.
1. Build (PC):
   ```bash
   tools/oceanmetal/build.sh && tools/oceanmetal/check.sh
   tools/oceandev/build.sh && tools/oceandev/host-test.sh
   tools/ocean-devpayload.sh --m9 build/devpayload-m9.img
   # optional: --m9 --oceanmetal also runs mtl-probe 60 s later (another GPU client; keep it off
   # on the first M9 boot so every GPU line is backboardd's)
   args="debug=0xc serial=3 cpus=4 keepsyms=1 -noprogress wdt=-1 sweetbattery=0 sweetcpufreq=0 sweetfb_direct=0 rd=emmcroot0 emmcrw=1 rootrw=1 unentitled_ios_sim_launch=1 ignition_level=1 wdt_test=no_user_checkin launchd_unsecure_cache=1 sweetnull=SpringBoard sweetusb=2 oceanpanicfb=60 sweetfb_native=1 oceangold=1401 sweetfb_stayon=1 sweetfb_noconsole=1 oceanlean=1 oceanleanallow=biomed sweetnoexec=fairplayd.H2,bluetoothd,ReportCrash -v oceangpu=6 oceansmmu=1 oceanrecover=1 oceanmetal=1 oceangpuallow=1 sweetfb_hz=60 sweetfps=1"
   tools/mkboot-xnu.sh --devpayload=build/devpayload-m9.img xnu/out/kernel.development.sweet \
       build/ocean-xnu-boot89-m9.img "$args"
   tools/mkboot-xnu.sh --devpayload=build/devpayload-m9.img xnu/out/kernel.development.sweet \
       build/ocean-xnu-boot89-fallback.img "$args oceandev=1"
   ```
2. Start `tools/ocean-usblog.sh`, then `tools/ocean-boot.sh build/ocean-xnu-boot89-m9.img`.
3. Check in order (§6): the loader's inject and kickstart lines; `topaz: backboardd starts WITH
   DYLD_INSERT_LIBRARIES`; the `ocean-caenv[...]` line; `guard: armed`; `registered`; the GPU
   client open for backboardd; the first commits `Completed`; `guard: cleared`; swaps counting up.
   A screenshot shows the lock screen drawn by the GPU.
4. Outcomes:
   - **Works**: keep the log. Note the frame lines and the fc-miss lines, then build the next cache
     from the misses. Then drop options one by one (dirty regions first, then generic shaders).
   - **Crash loop**: expect at most 3 `exec backboardd` after the kickstart, then
     `guard: DISABLED` and a software UI. The cause is in the lines before each restart: the
     last driver lines, and `Error:` commits.
   - **No `WITH DYLD_INSERT_LIBRARIES`**: the inject line failed (its log line says why), or the
     kernel lacks 0919. backboardd then runs without the options and without the device. Nothing
     is lost; the guard is not even armed.
   - **`allowed`/`refused` for the GPU open**: with `refused`, the driver logs the open failure,
     backboardd gets no usable device (its first command buffers fail) [inf]. Check
     `oceangpuallow=1` and the CS_VALID reason.
   - **Frozen UI, no restarts**: a hang. Reboot with the fallback image; the log up to the freeze
     is the data.
5. Back to normal: boot the fallback or any image without `--m9`. Nothing persists except
   `/private/var/tmp/oceanmetal-*.txt` (ignored on a new boot) and the fc-miss file.

## 8. Risks and what is not verified

- **Wrong pictures are not crashes.** Boot 88's shader sweep failed 351 of 459 tests, mostly in
  texture sampling (being debugged). M9 may composite with wrong textures. Neither the guard nor the
  watch acts on that: judge the result by screenshot, and fall back if needed. At 19.2 MHz a full
  720x1520 frame took 19.1 ms of GPU time in boot 87's ca-swap (9 fps). Expect a slow but responsive
  UI; the DVFS boot-args of 2088/2089 (`oceangpumax`, `oceangpufreq=4`) are left out until they
  have been booted on their own.

- `kern.exec_inject` and DYLD_INSERT_LIBRARIES into backboardd have not run on ocean; the topaz phone
  used them. If dyld refuses the library (code signature from md0), backboardd aborts at every
  start. The watch removes the injection after 4 restarts (about 1 minute with the 10 s throttle).
- `kickstart` is a full display-server restart. SpringBoard is already running when the loader
  acts (it execs before backboardd). Its connections drop and it relaunches; the ca-swap notes say
  minutes before the UI is back. It happens early in the boot, before the lock screen.
- `proc_listallpids` / `proc_name` / `kill` from the loader (root) are standard libproc calls, checked
  against the dyld cache exports. The PC test uses Linux `/proc` instead.
- The guard's 30-commit threshold: an idle lock screen commits rarely (one swap per 30 s once
  settled), so the 120 s rule is what clears it there.
- The guard only sees crashes in processes that registered the device. A hang is not a crash.
- The CA options are read from the environment; their effects come from static analysis, not from a
  run. `CA_FORCE_GENERIC_SHADERS` drawing everything with the generic set is [inf].
- Order of initialisers: that ocean-caenv's constructor runs before QuartzCore's is [inf: dyld4],
  though QuartzCore reads the options lazily in any case.
- Offline checks done: `tools/oceandev/host-test.sh` covers inject (append, refusal of a missing
  library), kickstart (SIGTERM, respawn detected, kick marker), watch (a 0.3 s respawn loop loses the
  injection after 3 restarts), the nested `--conf` loader, and ocean-caenv preloaded into `sh`.
  `tools/oceanmetal/check.sh` runs guard-host.c on the guard's decision (kickstart excused, two
  crashes disable, a new boot forgets, another boot's kick marker ignored). Every new import of the
  bundle, the loader and the dylib is in the 20H392 dyld cache (check-cache.py).

## 9. Boot 94: the first frame, and the abort in it

Log: `device-info/logs/live-20261228-015657.txt`. backboardd (pid 114, then 204) used OceanMetal for
the first time: CoreAnimation made its command queues, compiled its blur/clear/home-affordance
pipelines from our cache, loaded HDRProcessing's default.metallib (0 of 166 functions cached), made
its textures, wrapped the 720x1520 BGRA swap IOSurface (surface 2, bytesPerRow 2880) and started its
first frame: `commandBuffer`, `setProtectionOptions:`, `enqueue`, `addCompletedHandler:`,
`renderCommandEncoderWithDescriptor:`, `setViewport:` (QuartzCore+0x5a750). Then SIGABRT, the same
for pid 204, after which the guard disabled the device and CA drew in software.

**Symbolicated** [obs]. The `slide 0x4036c000` of the CRASH line is the shared cache's slide: `pc`
- slide = `__pthread_kill`+8 (libsystem_kernel 0x1c2617190), and every other frame lands on a call
return:

| frame | unslid | symbol |
| --- | --- | --- |
| pc | 0x1c2617198 | libsystem_kernel `__pthread_kill`+0x8 |
| lr | 0x1d1ba65f8 | libsystem_pthread `pthread_kill`+0xd0 |
| 0 | 0x18dc5c4b8 | libsystem_c `abort`+0x7c |
| 1 | 0x18dcb0d8c | libsystem_c `__assert_rtn` (the return after its tail `abort`; the next symbol is `err`) |
| 2 | 0x1882cbfe4 | QuartzCore `CA::OGL::MetalContext::draw(MTLPrimitiveType, ...)`+0x231c |
| 3 | 0x1882d5658 | `CA::OGL::MetalContext::draw_elements(...)`+0x74 |
| 4 | 0x188303454 | `CA::OGL::Context::ClippedArray::next_rect(CA::Bounds&)`+0x148 |
| 5 | 0x1882fe7b8 | `CA::OGL::emit_one_part_rect(...)`+0xe8 |
| 6 | 0x1882eb554 | `CA::OGL::fill_rect(...)`+0xf4 |
| 7 | 0x1884d920c | `CA::OGL::fill_round_rect(...)`+0x1c0 |
| 8 | 0x188315c48 | `CA::OGL::render_solid_background(...)`+0x714 |
| 9 | 0x1882d7244 | `CA::OGL::render_background(...)`+0x18c |

**What aborted.** The call before frame 2's return is `__assert_rtn("get_pipeline", "ogl-metal.mm",
6455, "pipeline && pipeline->is_complete ()")`: the first draw of the frame (the solid background)
had no pipeline state. Nothing reached the driver after `setViewport:` (no pipeline, function or
unrecognized-selector line), so CA decided on its own:
- With `CA_FORCE_GENERIC_SHADERS=1` (debug option byte 0x763) `draw` takes `Pipeline::Spec::
  get_generic`'s spec and compiles it synchronously with `create_pipeline_state`.
- `get_generic` sets bit 2 of the spec's halfword at +0xd (it stores `... ^ 0x1044`). For such a spec,
  `create_pipeline_state` tries `load_pipeline_state` (the AGX pipelinelib) unless the context
  flags at +0x1e0 have 0x100000 (`ldrb [ctx,0x1e2]; tbnz 4`), and if that finds nothing it
  returns nil without building anything (`ldurh [spec,0xd]; tbnz 2`).
- `CA_DISABLE_PRECOMPILED_PIPELINES=1` (byte 0x764) means no pipeline library, so: nil, assert.
  Generic pipelines are meant to come only from the pipelinelib.
- Context +0x1e0 is `CARenderGetGlobalFeatureFlags() | renderer flags`, written in
  `new_metal_context` and again in `EAGLServer::renderer` after it returns. Bit 0x100000 is read in
  two places only: here, and in `load_shader_function`/`create_pipeline_state` to log each compile
  (with `CA_PRINT_SHADERS`). It is "compile pipelines at run time".

**Fix (driver).** `om_ca_runtime_pipelines` (objects.c) ORs 0x100000 into CoreAnimation's global
feature flags (`CARenderSetGlobalFeatureFlags`, found with `dlsym`, only where QuartzCore is loaded)
at device creation and again at every `newCommandQueue`. Both come before EAGLServer's store.
`OCEANMETAL_CA_RUNTIME_PIPELINES=0` turns it off. CA then compiles the generic set from
default.metallib. That is `fixed_vert_lph_gen` (generic, layout 0, cache entry 447) plus
`fixed_frag_lph_cpf` generic A1/A2/A3, all cached. fc-host checks that the 6 pipelines (3 sets x
BGRA8/RGBA16F) pass the emitter's pipeline check. The alternative, `CA_DISABLE_GENERIC_SHADERS=1`
instead of `CA_FORCE_GENERIC_SHADERS=1`, compiles specialised sets only. That means more cache misses
(fallback or nil) but faster shaders. It stays an option for a later boot.

**Render targets.** The PM4 path refused everything but RGBA8/BGRA8 level 0. CA's warmup_shaders
renders into a 776x24 RGBA16Float texture with 10 levels, level by level, and into BGR5A1 (43).
Now:
- any format of the emitter's colour table can be a colour attachment: RGBA8/BGRA8 (+sRGB),
  RGBA16F, RGBA32F, R8, A8, RG8, R16F, RG16F, R32F, and new from fd5_format.c, B5G6R5 (40),
  BGR5A1 (43), RGB10A2 (90) and BGR10A2 (94);
- any level/slice/depth plane of a 2D, array, cube or 3D texture, with the attachment's
  `level`/`slice`/`depthPlane`;
- the loadAction Clear draw (om_pm4.h) takes the format (RB_MRT_BUF_INFO / SP_FS_MRT COLOR_FORMAT
  and COLOR_SRGB), and float targets get the clear colour unclamped;
- pm4-check.py checks that RGBA16F, sRGB and BGR5A1 change exactly those two dwords.

**Format 550** is RGB10A8_2P_XR10: two planes, CA's CIF10 format. warmup_shaders asks for it (and
552/554) when `CADeviceUseCIF10`. That is a device-model gate, not a Metal query, so the device
cannot make CA stop asking. Real surfaces check `supportsExtendedXR10Formats` (NO) first. The
driver returns nil for 550/551 and for XR10 render targets (552-555 with usage RenderTarget). A
render pass whose colour attachment has no texture now draws nothing instead of failing its command
buffer, so the rest of the warmup runs.

**GPU readiness.** backboardd 114/204 made their device before `/dev/oceangpu` was ready. The
kernel's GPU bring-up (M1 ... "M4: ready for submissions") finished long after SpringBoard started.
The driver already retries the open every 500 ms at each resource or commit. Command buffers before
that complete with an error ("no GPU memory for the render target (/dev/oceangpu not open yet?)"),
which CA survived on boot 94. The loader now has `waitgpu SECONDS`: wait until `/dev/oceangpu`
opens and `OGPU_INFO` says ready. `--m9` puts `waitgpu 240` (`M9_WAITGPU`) before the backboardd
kickstart. So the restart happens later in the boot, after SpringBoard is up (SpringBoard drops its
connection and relaunches, as with any kickstart).

**Offline.** mtl-probe's new "CA frame" test (`mtl-probe-ca.c`, `--no-ca` skips it) runs on the
phone:
- the global flag after QuartzCore is loaded;
- the generic pipeline;
- CA's first-frame sequence on a 2880-byte-row IOSurface;
- an RGBA16F level-3 pass, a BGR5A1 clear, and a nil-attachment pass.

On the PC: pm4-check.py (formats), fc-host (generic pipelines), host-test.sh (waitgpu ready, not
ready, absent).

**Next boot should show:**
- `CoreAnimation: global feature flags 0x0 -> 0x100000` in backboardd;
- `waitgpu: /dev/oceangpu ready after N s`, then the kickstart;
- `/dev/oceangpu open` in backboardd before its first pass;
- no "render target format/pitch" failures;
- after `setViewport:`, `newFunction: fixed_frag_lph_cpf ... generic` and `fixed_vert_lph_gen` lines,
  then `newRenderPipelineStateWithDescriptor: fixed_vert_lph_gen (entry 447) + fixed_frag_lph_cpf
  ...: ok`, `drawIndexedPrimitives`, and the first `Completed` frame;
- `guard: cleared` after 30 commits.

The generic FS is about 32.5k instructions (docs/metal-ca-variants.md), so expect slow frames.

## 10. Boot 98: the 0x100000 flag works; an exception in CA's descriptor log

Log: `device-info/logs/live-20261228-030955.txt`. `waitgpu` waited, the kickstart followed, then
`CoreAnimation: global feature flags 0x0 -> 0x100000`. backboardd (uid 501, allowlist) opened
`/dev/oceangpu` with API 3. The warmup ran, and the generic set was looked up in the cache:
`fixed_frag_lph_cpf` 26 constants (entry 1108) and `fixed_vert_lph_gen` (entry 447). Then pids 504
and 551 both aborted.

**Symbolicated** (cache slide 0x3970000) [obs]:

| frame | symbol |
| --- | --- |
| pc / lr | `__pthread_kill`+0x8 / `pthread_kill`+0xd0 |
| 0 | libsystem_c `abort`+0x7c |
| 1 | libc++abi (the frame after `demangling_terminate_handler`'s abort) |
| 2 | libc++abi `demangling_terminate_handler()`+0x12c |
| 3 | libobjc `_objc_terminate()`+0x7c |
| 4 | libc++abi `std::__terminate`+0xc |
| 5 | libc++abi `std::terminate`+0x34 |
| 6 | libdispatch `_dispatch_client_callout`+0x24 |
| 7-9 | `_dispatch_lane_serial_drain`, `_dispatch_lane_invoke`, `_dispatch_workloop_worker_thread` |

The abort is an uncaught Objective-C exception in a block on a serial queue (CA's pipeline queue).
The last driver lines are two `FORWARDED -[... formattedDescription:] on OceanMTLFunction`, called
from `-[MTLRenderPipelineDescriptorInternal formattedDescription:]`+0x360 and +0x394. That method
stores `[vertexFunction formattedDescription:]` and `[fragmentFunction formattedDescription:]` in an
array literal. nil from our null sink makes the array literal raise `NSInvalidArgumentException`
(nil element). Flag 0x100000 is what makes `create_pipeline_state` log `[descriptor description]`
before it compiles.

**Fix.** Every OceanMetal class answers `-formattedDescription:` with "NAME <Class: 0x...>", where
NAME is the function name or the label (objects.c `om_formattedDescription`). This covers objects,
library and function, events and handles, and samplers. mtl-probe's CA frame test calls the
generic pipeline descriptor's `-description`.

**Next boot should show:** no FORWARDED `formattedDescription:` line, then
`newRenderPipelineStateWithDescriptor: fixed_vert_lph_gen (entry 447) + fixed_frag_lph_cpf (entry 1108) ...: ok`
and the first frame's draws and commits, as listed at the end of §9.
## 11. Fast frames: specialised shaders and a cheaper draw path

Status 2026-12-28: built and checked offline (`check.sh`). **Not run on the phone.** Before this, boot 92
measured a full-screen Metal frame (ca-swap: a clear plus one quad) at 4.3 ms GPU and 5.6 ms render, of
which 1.1 ms encode and 1.9 ms commit on the CPU, at 400 MHz GPU.

### 11.1 Which shader mode to boot

| payload | CA option | what CA compiles | per pixel (image layer) | cache misses |
| --- | --- | --- | --- | --- |
| `--m9` (default, `M9_SHADERS=generic`) | `CA_FORCE_GENERIC_SHADERS=1` | `fixed_vert_lph_gen` + `fixed_frag_lph_cpf` generic, one pair per attachment count | the uber shader, 21.5k issue slots, 32 fibres in flight | none: both sets are cached |
| `--m9-specialised` (or `M9_SHADERS=specialised --m9`) | `CA_DISABLE_GENERIC_SHADERS=1` | one `fixed_frag_lph_c{ph,pf}` set (58 constants) per layer kind, with its `fixed_vert_lph_spc` | `TimgA2Xhf_Isrc/A1`: 11 slots, 1024 fibres | a set outside the cache falls back to the generic entry and is logged (docs/metal-ca-variants.md §8) |

**Use `--m9-specialised`** once the generic boot has shown that backboardd draws at all (it has the
fewest moving parts: two pipelines). What makes the specialised mode safe:
- The whole vertex space CA can ask for, `fixed_vert_lph_spc` with layout 0..2 and texcoord counts 0..3
  each (48 sets), is cached: a vertex set never misses.
- Every cached A1 fragment set (322) links with its vertex set into a pipeline for BGRA8Unorm and
  RGBA16Float with source-over blending, and its program packets prebake (`fc-host`, new line:
  `specialised pipelines (CA_DISABLE_GENERIC_SHADERS): 48/48 ... 644 of 644 pipelines`).
- A fragment set the cache lacks gets the generic entry with the driver-bound config (fc-host --miss:
  all 322 cached sets treated as misses fall back, link and prebake). It is slower, not wrong. The miss
  file turns into the next cache's variants (`fc-misses.py`).
- What still fails as before: a set with attachment count other than 1, `fc_dest_index` ≠ 0, a memoryless
  input, framebuffer fetch 0 or `fc_has_attachment_N` 1. None of these follows from our device's answers
  (no memoryless targets, framebuffer fetch always on) [inf].
- [inf] With `CA_DISABLE_GENERIC_SHADERS`, CA has no generic pipeline to draw with while a specialised one
  compiles; our `newRenderPipelineStateWithDescriptor:` (and its completion-handler forms) is synchronous,
  so a pipeline is ready when CA first needs it. The runtime-pipelines flag (§9) stays on: it is what lets
  CA compile at run time at all with `CA_DISABLE_PRECOMPILED_PIPELINES=1`.

Next boot with `--m9-specialised` should show `newFunction: fixed_frag_lph_cph ... (cache entry N)` lines
with 58 constants and `newRenderPipelineStateWithDescriptor: fixed_vert_lph_spc (entry ...) + fixed_frag_lph_cph`,
and few or no `fc-miss:` lines. Each `fc-miss:` line is a set to add to the cache.

### 11.2 Driver changes

- **FS thread size** (docs/metal-shader-perf.md §4). The emitter programs FOUR_QUADS for every fragment
  shader the cache flags `DOUBLE_THREADSIZE` (render.c no longer forces `OA5_COMPAT_FS_TWO_QUADS`): 1024
  instead of 512 fibres for the hot CA shaders. `OCEANMETAL_FS_TWO_QUADS=1` restores TWO_QUADS for every
  FS (M7's streams exactly). m8-check: the default stream differs from M7's only in
  `HLSQ_CONTROL_0_REG.FSTHREADSIZE` and `SP_FS_CTRL_REG0.THREADSIZE`.
- **Constant buffers** (§3.1 there). `emit_consts` uploads zeros for a pushed range whose buffer is unbound
  (what an `ldc` through a zero-size UBO descriptor reads) and clamps pushes from a GPU-only buffer to the
  bound length (the CPU path already did). So mkcache now compiles with `air2ir3 -ubo-speculate-all` by
  default (`--ubo-speculate all|used|none`, `--air2ir3-flag`): 1541 → 10 `ldc` over the cache, the generic
  fallback 300 → 0 `ldc` and 22.3k → 21.5k issue slots, `fixed_vert_lph_gen` 207 → 173.
- **Draws** (docs/metal-m8.md "Pipelines and draws"). A render pass's later draws no longer repeat the
  restore, the sysmem prep and the CCU flush of the draw before them, the program packets of each pipeline
  are made once (prebaked) and left out when the pipeline does not change, draws are written straight into
  the command buffer's stream without a relocation table, and each resource is kept and listed once per
  encoder instead of once per draw. `OCEANMETAL_DRAW_FULL=1` restores the old per-draw sequence.
- **Commits** (docs/metal-m10.md). Command streams (192 KB) come from a pool instead of a malloc (a fresh
  mapping and its page faults) per command buffer; the segment list of the usual command buffer is inline.

Host numbers (x86, `m8-host bench`: the M8 textured pipeline with blending, 50 draws in one pass, emitter
only): 739 → 275 dwords per draw, 1.0 → 0.37 µs per draw. A 50-draw frame's stream goes from 148 KB to
55 KB, which is also what the commit copies into the IB ring. What the phone does with this is unmeasured:
mtl-probe's new CA frame timing (§11.3) is the measurement. The SUBMIT2 ioctl's own cache maintenance of
the 4.4 MB render target (clean + invalidate in the kernel) stays in the commit time; that is kernel work.

### 11.3 Measuring it: mtl-probe "CA frame timing"

`mtl-probe` (part of the CA frame test, `--no-ca-timing` skips it) draws a CoreAnimation-like frame into a
720x1520 BGRA IOSurface: 50 image layers (a full-screen wallpaper and 49 128x128 icons; BGRA8 textures,
source-over, one `drawIndexedPrimitives` and one `setFragmentTexture:` per layer) with CA's specialised
image-layer pipeline, then 5 frames of the same through the generic fallback:

```
mtl-probe: CA frame timing (specialised TimgA2Xhf_Isrc/A1): 50 image layers per frame (...): encode E ms,
  commit C ms, GPU G ms, frame F ms (one at a time); pipelined P ms/frame over 30 frames; pixels ...: ok
mtl-probe: CA frame timing (generic fallback): ...
```

The two lines side by side are the generic-versus-specialised decision in numbers. With
`OCEANMETAL_DRAW_FULL=1` and/or `OCEANMETAL_FS_TWO_QUADS=1` in mtl-probe's environment the same test shows
the old draw path and thread size.

**Boot 111: the specialised frame was the clear colour.** The source texels read back right, the output
stayed 0xff000000. The image-layer FS (`fixed_frag_lph_cph` TimgA2Xhf_Isrc/A1, 11 instructions:
`samb t#3, s#0`) is flagged `FB_FETCH` by its `[[color(0)]]` argument (`fc_framebuffer_fetch` 1), so its
textures go through the emitter's indirect descriptor table, which render.c put in the `set*Bytes` arena
at a 16-byte aligned offset (after the 64 + 64 + 4 bytes of `set*Bytes` data: 0x90, then 0x800 apart).
The shader sweep, which passes, has its tables at aligned addresses of its own; M8 `tex` (passes) has no
table. The YCbCr pipeline's planes read 0 the same way (docs/metal-ca-compositing.md §6.5). Changes:
- render.c and compute.c put descriptor tables and border colours at 256-byte aligned arena offsets
  (`TABLE_ALIGN`) [inf: the texture unit needs an aligned table base; not verified];
- the emitter loads the direct texture / sampler state (slots 0..15) as well when it uses the table, for
  the plain `t#`/`s#` forms such shaders contain next to `sam.s2en`;
- the CA frame test runs three more variants of the same frame, each with the same expected picture:
  `specialised, OCEANMETAL_DRAW_FULL` (the old per-draw sequence: isolates the continued-pass / prebaked
  path), `specialised, blending off` (0x00000000 = the FS wrote transparent black, the texture read 0;
  the clear colour = nothing rasterised), and the generic fallback (now also after a failure).

## 12. Boot 100: frames complete, the panel stays black

Log: `device-info/logs/live-20261228-032647.txt`. backboardd (pid 499) composited on the GPU: the
generic set (`fixed_frag_lph_cpf` entry 804, one BGRA8 attachment, 22347 instructions, framebuffer
fetch), `guard: cleared after 30 commits`, frames of `4 draws, 3047 dwords` (the loadAction clear
plus three 6-index quads), then one commit a minute (nothing changes). The panel copies
(`build/oceangpu/boot100-screen*.png`) are opaque black, one colour.

**Scale.** Not involved: the swap surfaces are 720x1520 BGRA with bytesPerRow 2880 (pixels, as the
panel), imported zero-copy (`client 0 imported IOSurface N ... + 0x54c000`), and the screenshots are
360x760 points.

**Cause 1: the display copies the surface before the GPU drew it** [obs + inf]. Every frame logs
`OCEAN GPU: swap: surface N still in use by GPU submit S after 100 ms (done S-1), shown anyway`
(16 of 16 logged, surfaces 7 ... 24). `commitAndWaitUntilSubmitted` returned once queued
(`om_submit_return_early`), relying on SwapEnd's wait (patch 2084). That wait is 100 ms at most; on
timeout it does not invalidate the CPU caches, and the presenter copies the surface once (its own
wait is 0 ms). CA makes a new IOSurface for nearly every frame (ids 7 ... 50: the old ones are still
counted in use), so what was copied is a fresh zero-filled surface, i.e. black, and nothing copies
it again after the GPU finishes. Fix (cmdbuf.c): the early return only while frames are fast. The
driver measures commit-to-completion when it waits; under 50 ms it returns once queued again (and
re-measures every 16th frame). `OCEANMETAL_SWAP_EARLY=0` always waits, `=1` restores the early
return.

**Cause 2 (not the black, but wrong): an SMMU write fault per draw.** 620 times
`SMMU fault interrupt: CB0 FSR 0x2 FAR 0 FSYNR0 0x12 (write)`. The framebuffer-fetch barrier
(`oa5_emit_fb_read_barrier`, before every draw whose FS reads the render target: the generic CA
shader) is a `CCU_FLUSH_COLOR_TS` event with the memory-write bit and address 0. It now writes its
timestamp to the CCU scratch (as `fd5_event_write` writes to `blit_mem`).

**Diagnostics** (`OCEANMETAL_DUMP=N`, `--m9` sets 1 = 16 frames): per draw (the first 8 x N)
`dump draw K: VS + FS (entry E, fb fetch) prim P n C; rt WxH fmt F pitch P ga A; vp x,y,w,h sc
x,y,w,h; blend src/dst,src/dst op o,o mask M cull C; fs buffers I+off ...` and one
`dump draw K: fs texture I: WxH fmt F pitch P ga A surface S plane P import|copy|repack` per bound
texture; at completion of the first N command buffers, per written render target,
`dump readback seq S (Completed) target I: <texture>; (x,y)=pixel at the four quarter points and the
centre; grid: colour C alpha A of T` (16-pixel grid). It also makes `commitAndWaitUntilSubmitted`
wait.

**Next boot should show:** no SMMU fault lines; `commitAndWaitUntilSubmitted: waits for completion:
a frame took N ms`; no `shown anyway` lines; the `dump readback` of the 720x1520 swap surface with
non-zero colour in its grid, and the panel no longer black. If the grid is all zero colour with
alpha set, the draws write black: the `dump draw` lines (viewport/scissor in pixels, blend, the
bound textures and their surfaces) are where to look next (SpringBoard's content may also simply not
be in the tree yet: three quads per frame).

## 13. Boot 108: the frozen clock is memory exhaustion; CA's swap-surface pool

Log: `device-info/logs/live-20261228-052223.txt`. The lock screen froze on 4:03.

**What stops CA is memory, not a missing completion signal** [obs]. backboardd composited 227
commits (`guard: frames: 211 commits, +65 in 10 s` at line 6584; only the first 16 frames log a
`commit:` line, OCEANMETAL_DUMP=1), then +1 commit per ~20 s, then nothing. The kernel's TOP line
goes from `wired 136 ... avail 1336 MB` (line 1879) to `wired 1332 ... avail 54 MB` (6823) and
`wired 1347 ... file 0 ... avail 30 MB` (6960): +1196 MB, about 215 x 5,554,176 bytes, one
720x1520 swap surface per frame (IOSurface ids 7 ... 231 in this boot). The SMP samples show the
render thread inside `IOSurfaceCreate` (sample 2) and in our `newTextureWithDescriptor:iosurface:`
(sample 1), not blocked on a wait. Software-rendered boots (2026-12-27) create exactly two swap
surfaces (ids 2, 3) and reuse them.

**What CA's swap pool checks (QuartzCore, iOS 16.7, facts)**:
- `IOMFBDisplay` keeps a list of `Buffer`s (display + 0x4a0; refcount +8, damage shape +0x10,
  `WindowServer::Surface` +0x20) and 2 `Page`s (display + 0x3a8 + 0x30 * i: pending +0, buffer
  +8, swap id +0x18, flags +0x28).
- `can_update_`: for every page but the one shown last, `IOMobileFramebufferSwapWait(swap id)`;
  on success the page's buffer is released (refcount - 1) and goes back to the pool. Our sel 6
  returns success at once, so CA never waits here.
- `begin_update` -> `allocate_buffer(page, bool, protection)`: the free buffer (refcount 0) whose
  surface's `IOSurfaceGetProtectionOptions` equals the frame's protection, least damage first;
  else a new buffer.
- `render_display` -> `update_surface` -> `current_page_surface`: the buffer's surface is kept only
  if width, height, pixel format (`IOSurfaceGetPixelFormat` vs the requested one), the passthrough
  bit and `IOSurfaceGetProtectionOptions` (vs the update's protection, update + 0x100) all match;
  otherwise `Display::allocate_surface` (a 5-frame free list with the same keys) or a new
  `IOSurfaceCreate`. Requested format: the software renderer (`sw_renderer_p`) forces 'BGRA';
  Metal asks `AppleDisplay::compressed_pixel_format(framebuffer_pixel_format())` (not 'BGRA' but
  'b3a8': see section 14; the kernel logs the format after its own conversion).
- `finish_update_` -> `collect_buffers(protection)`: frees free buffers whose surface's protection
  differs; `Display::purge_surfaces` destroys free-list surfaces after 5 frames.
- Not used for swap surfaces [obs: every IOSurfaceIsInUse call site]: `IOSurfaceIsInUse`, use
  counts, purgeability, IOMFB swap-complete callbacks. `IOSurfaceIsInUse` is only called by
  `ImageQueue::did_display`, CABackingStore `buffer_is_unused`, HDRProcessor and CAPSEProcessor.
  The driver's use-count increments (cmdbuf.c, balanced at completion) and the kernel's display
  hold do not decide swap-surface reuse.
- `CAIOSurfaceCreate` puts `kIOSurfaceProtectionOptions` into the create dictionary when the
  protection is non-zero; SweetSurface does not parse it and its lock result leaves +0x60
  (IOSurfaceClient + 0xc8, what `IOSurfaceGetProtectionOptions` returns) zero.

**Most likely cause of the per-frame surface** [inf, wrong: boots 114-115 log protection 0 on every
surface and still churn; the cause is the pixel format, section 14]: a protection mismatch. It is the one key
compared at all four places (allocate_buffer, current_page_surface, the free list,
collect_buffers), which matches what the log shows (no surface ever reused), and MetalContext is
the only context with `enforces_protection` = 1 (Context and SWContext return 0). Not proven:
the frame's protection value is not visible from the driver.

**Kernel requirements (SweetSurface, for the kernel agent)** (all three done in xnu patch 2093: the
leak was trapRelease's kept views, which retained the SweetSurface and with it the pixels, up to 256
per process; the state page now stays without the surface. Expect `SWEET SURF: census: N surfaces
alive (M made, F freed), W MB wired in buffer surfaces` every 64 makes/frees with N and W flat,
`protection 0x...` in the create lines, and `SWEET FB: SwapWait ...: done after U us` lines):
1. Memory of a surface every process has released must be freed. Boot 108 leaked one swap
   surface per frame. Check `trapRelease` -> `sweet_surface_put` -> `SweetSurface::free` for a
   surface that was (a) shown by SweetFramebuffer (fPendHold / fShowHold / fRetireHold must each
   drop their retain when the next frame replaces it) and (b) imported by ocean_gpudev
   (`OGPU_FREE` -> zombie -> `od_reap` -> `ocean_gpu_surface_release`). The driver's new
   `swap surfaces:` lines (below) say which side holds them.
2. Store `IOSurfaceProtectionOptions` (u64) from the create dictionary and return it at lock
   result + 0x60 (sel 0 and sel 4/34 lookups), so `IOSurfaceGetProtectionOptions` round-trips.
3. SwapWait (sel 6, swap id) should return once the display no longer reads that swap's surfaces
   (the next swap latched and the copy finished). Today's immediate success is what lets CA
   re-render a surface the vsync copy may still be reading, once surfaces are reused.

**Driver diagnostic** (surface.c, OCEANMETAL_SURFLEAK=0 turns it off): for every render-target
IOSurface texture of 1 MB or more the driver releases, it notes whether another retain exists in
backboardd, and 16 frames later looks the id up again. Every 64 releases:
`swap surfaces: render-target IOSurface textures imported / released N / M`,
`... still retained elsewhere in this process R, looked up again 16 frames later: C`,
`... still alive 16 frames after the texture's release (leaked) L, of them retained by nobody but
our lookup (kernel side): K`, plus up to 4 `IOSurface still alive ... id I, retain count ...`.
L near C with K near L: the kernel keeps released surfaces (requirement 1). L near C with K small:
CA's pool keeps them (look at protection, requirement 2). L zero and wired still climbing: the
memory goes elsewhere.

**Dirty regions**: CA_DISABLE_DIRTY_REGIONS stays in `--m9` while every frame gets a new surface:
CA tracks damage per buffer, a new buffer's damage is the whole screen, so partial updates cannot
save anything yet. When surfaces are reused, `M9_DIRTY_REGIONS=1 tools/ocean-devpayload.sh --m9`
leaves the option out. The driver side is ready for it: a reused, zero-copy imported surface
keeps its contents under loadAction Load (the GPU renders straight into the IOSurface pages,
sysmem bypass mode), and per-draw scissor/viewport are emitted as CA sets them (`dump draw` shows
`vp`/`sc`). CA_FORCE_RESOURCE_SYNC stays for now (finish_image waits for completion: images CA
writes from the CPU are not raced by our asynchronous submit).

**Next boot should show**: the `swap surfaces:` lines every 64 frames; with a kernel fix for
requirement 1, a flat `wired` in TOP lines and no freeze even while surfaces still churn; with
requirement 2 as well, two swap surface ids reused (no `SWEET SURF: backboardd create` per frame).

## 14. Boots 114-115: the leak is gone, the churn is the pixel format (CIF10)

Logs: `device-info/logs/live-20261228-063838.txt`, `-072639.txt`. Patch 2093 works: `SWEET SURF:
census: 12 surfaces alive (134 made, 122 freed), 47 MB` stays flat. But backboardd still makes one
720x1520 surface per frame (made/freed climb by 32 per census; the driver's `swap surfaces:` lines:
every imported render-target surface is released within 16 frames, `leaked` stays 2).

**What the logs show** [obs]: every backboardd swap surface is `protection 0`. The two from the
software-rendered backboardd (ids 2, 3) are `bpr 3072 size 4669440 keys 11`; every Metal one
(ids 7, 8, ...) is `bpr 2880 size 5554176 keys 10`, a different create dictionary. So protection
is not the failing key (0 == 0 everywhere), and Metal does not ask for what the software path asks
for. The warmup asks for formats 550/554 (`b3a8`/`w30r`) and the pipelines use `_cpf` (float
colour) fragment shaders: both only happen when `CADeviceUseCIF10` is on.

**The failing check** [obs, QuartzCore 16.7]:
- `IOMFBDisplay::current_page_surface` (0x18853c4cc) keeps the page buffer's surface only if
  `Surface+0x18/+0x1c` (width, height), `Surface+0x20` (format) == the requested format, bit 24 of
  `+0x38` (passthrough) and `protection_options()` (vtable +0xc8, `IOSurfaceGetProtectionOptions`)
  match. `Display::allocate_surface` (0x18837622c, the free list at display + 0xd8) compares the same
  plus `ycbcr_matrix()` (vtable +0x18, 0 here) and the create flags (bits 24/29/34). `Surface+0x20`
  is `IOSurfaceGetPixelFormat` at wrap time (`IOSurface::wrap_buffer` 0x1883552a0).
- The requested format is `compressed_pixel_format(framebuffer_pixel_format())`.
  `IOMFBDisplay::framebuffer_pixel_format` (0x1882c5320) returns `'b3a8'` when display + 0x220 bit 3
  is set and framebuffer compression is off (CA_DISABLE_FRAMEBUFFER_COMPRESSION), else
  `compressed_pixel_format('BGRA')` = 'BGRA'. Bit 3 is set in `AppleDisplay::AppleDisplay`
  (0x1883ad034) from `CADeviceUseCIF10()`.
- `CADeviceUseCIF10` (block 0x188381f38) = `MGGetBoolAnswer("Aixt/MEN2O2B7f+8m4TxUA")`, which a
  CFPreferences `CAEnableDeepFramebuffer` can only turn off. In libMobileGestalt that question
  (table entry 0x1d730cae0, precacheable, cache index 327, handler 0x19c566a88) is
  `IODeviceTree:/product artwork-display-gamut == "P3"`. Our ADT copies D22AP's /product, which says
  `P3`.
- SweetSurface makes `'b3a8'` as one-plane `'BGRA'` (sweet_surface_layout: 10-bit formats become
  BGRA) and `IOSurfaceGetPixelFormat` answers `'BGRA'`. `'BGRA' != 'b3a8'`: current_page_surface
  drops the surface, the free list never matches, every frame is `IOSurfaceCreate` + import + SMMU
  map, and `purge_surfaces` frees the 5-frame-old ones (the 12 alive). The software renderer forces
  'BGRA' (current_page_surface's third argument), which is why it reuses ids 2 and 3.

**Fix (ADT, `tools/mkadt_ocean.py`, committed)**: `/product artwork-display-gamut = "sRGB"` (the
panel is 8-bit sRGB; `OCEAN_ARTWORK_GAMUT=P3` builds the old value). Then CIF10 is off, the
framebuffer format is 'BGRA', CAIOSurfaceCreate makes the same surfaces as ids 2/3 and
`IOSurfaceGetPixelFormat` matches. No kernel or driver change. Side effects [inf]: UIKit's display
gamut and MobileGestalt's artwork gamut become sRGB; CA stops asking for the XR10 warmup formats and
uses `_cph` fragment shaders (the cache has the recorded `cph` sets, metal-ca-variants.md 9.5; a set
not in it costs one generic fallback, as any miss).

**The MobileGestalt cache must be rebuilt once**: the CIF10 answer is precached (index 327) and a
device tree change does not invalidate the cache (display-scaling.md 1.3). Without this step the
new ADT changes nothing. **Now automatic** (docs/mobilegestalt.md §2): payloads start with the
`mgcache` line, which moves the cache aside when boot-arg `oceanmg=` (the ADT hash
tools/mkboot-xnu.sh adds) differs from `/private/var/ocean/mg-adt-stamp`; the first boot with it
always moves it (no stamp yet). The manual ways below are only needed without it. It is the same one-time root change as boot 99 and needs the user's OK:
the payload line `wait bin/ocean-putfile --move-mg-cache` (bin/ocean-putfile is in the payload with
`--uikit-prefs`) before the backboardd kickstart, for one boot, or
`tools/ocean-root-tweaks.py MNT --ogpu-only --mg-cache-reset` on a root copy (display-scaling.md
section 4, step 4). The cache is moved aside, never deleted; libMobileGestalt rebuilds it from the
new ADT.

**Next boot should show** (new boot image for the ADT, plus the cache move):
- no `newTextureWithDescriptor: type 2 format 550 ...` / `format 554` warmup lines in backboardd
  (CIF10 off: the quickest check that the MG answer changed);
- backboardd's swap surfaces created like ids 2/3, `720x1520 fmt 0x42475241 bpe 4 bpr 3072 planes 0
  size 4669440 keys 11 protection 0`, two (three at most with an assembly buffer) after the
  kickstart, then no more `SWEET SURF: backboardd create ... 720x1520` lines;
- the census logs only every 64 makes + frees, so after the UI is up its lines become rare, and
  `made`/`freed` stop growing with frames (e.g. `census: 12 surfaces alive (70 made, 58 freed)` and
  the next one only when apps create surfaces), `alive` and MB flat;
- no more `swap surfaces: render-target IOSurface textures imported / released` lines (they print
  every 64 releases), and newTextureWithDescriptor:iosurface: only for the two swap surface ids;
- then dirty regions are worth trying (`M9_DIRTY_REGIONS=1`, section 13).
If CA still churns with 'BGRA' requested, the remaining keys are width/height (CA's
`[x26, 8]`/`[x26, 0xc]` of the update bounds vs `IOSurfaceGetWidth/Height`) and the passthrough bit
(`needs_passthrough`, vtable +0x5c8).

## 15. Boot 119: black bands in Control Center are frames drawn in place on the panel

`device-info/ui-runs/20261228-081022/04-control-center-open.png` has two full-width black bands
(half-res rows 192-249 and 575-636). They are not a scissor / viewport / blit bug:
- outside the bands the shot equals the finished Control Center frame pixel for pixel (shot 05);
- each band starts and ends inside a row (row 192 black from x 144 on, row 249 up to x 215), the
  rows just below each band hold an earlier, darker state of the same frame, and the bottom band's
  last rows show the home screen's Search pill: the shot (read row by row over 0.8 s from the panel
  memory) caught the screen while it changed, twice, ~0.4 s apart (two ~70 ms Control Center frames);
- backboardd's swap chain is IOSurface 7 **and IOSurface 1** (`OCEAN GPU: swap: surface 1 ...`,
  `newTextureWithDescriptor:iosurface:plane: ... surface 1 ... bytesPerRow 2880`), and surface 1 is
  AppleCLCD's layer-0 default surface over the boot framebuffer (`SWEET FB: AppleCLCD 720x1520
  stride 2880 at 0x90001000, default surface 1`), the memory LK's video pipe scans and the
  screenshot reads. Every other frame the GPU drew straight onto the panel: clear, home screen,
  backdrop copy and blur, then the material and modules. At ~12 ms per home frame nobody saw it; at
  ~70 ms per Control Center frame the half-drawn frame is on screen most of the time (flicker on the
  phone, bands in the shot). The kernel's CPU copies of surface 7's frames into the same memory
  also raced the GPU drawing the next frame there.

Fix (surface.c, `OM_SURF_SCANOUT`): the driver asks IOMobileFramebuffer (dlsym, backboardd only)
for the main display's layer-0 default surface once. Textures of that surface are not imported;
they render into a private GPU copy (cached mapping, so CPU readers such as the backdrop's
`copyFromTexture:` see the frame so far), and the command buffer's retirement copies the finished
frame into the surface (memcpy + `sys_dcache_flush`), before `-waitUntilCompleted` /
`-commitAndWaitUntilSubmitted` return and CA's SwapEnd. Cost: one 4.4 MB copy per frame drawn into
surface 1, on the completion thread (logged). `OCEANMETAL_SCANOUT=0` restores drawing in place (for
an A/B), `OCEANMETAL_SCANOUT=N` names the surface id. mtl-probe SURF has a `scanout` case.

**Next boot should show** (backboardd):
- `display scanout surface: IOMobileFramebuffer main display, layer-0 default surface: IOSurface 1
  (drawn into a private copy, published when the command buffer is done)` once;
  `none (...)` there means the lookup failed: set `OCEANMETAL_SCANOUT=1` for backboardd;
- `display scanout surface: published 1 / 16 / 1024 ... finished frame(s) into IOSurface 1, copy
  avg U us, max U us`: the price per frame (a few ms expected; tens of ms would mean the user
  mapping of the framebuffer is uncached and the copy should move to the GPU);
- Control Center / Notification Center screenshots without bands, no flicker on the panel;
- no more `OCEAN GPU: swap: surface 1 waited for GPU submit` (surface 1 is no longer GPU-written).

## 16. Boot 123: the CPU publish costs three ways; publish on the GPU instead

Boot 123 (`device-info/logs/live-20261228-084750.txt`, UI run `device-info/ui-runs/20261228-085104`)
ran section 15's fix: no bands, but Control Center at ~4 fps. Boot 123 also had `oceanlean=0`
(CPUs ~70 % busy), so compare with boot 122 (`live-20261228-082956.txt`: `oceanlean=0` as well,
surface 1 still drawn in place). Three costs came with the private copy, only one of them the copy:
- **The copy itself**: `published 16 finished frame(s) into IOSurface 1, copy avg 12645 us, max
  60093 us` (a 4.4 MB memcpy + `sys_dcache_flush`, on the completion thread under the scheduler
  lock: the next command buffer's retirement and every `-waitUntilCompleted` waits behind it; the
  60 ms max is CPU contention from `oceanlean=0`). The line was logged at 1 / 16 / 1024 publishes
  only, so the Control Center frames themselves have no number.
- **Pipelining lost**: a written IOSurface that is a copy reaches its memory only at retirement, so
  `-commitAndWaitUntilSubmitted` waits for completion (`commitAndWaitUntilSubmitted: waits for
  completion (... a copied IOSurface written)` at line 3443, right after the first publish). Every
  other frame CoreAnimation's render thread blocked for the whole GPU frame plus the copy (frame
  lines: `wait avg 21-31 ms`, `post-GPU sync` 29-60 ms in Control Center); boot 122 had `0 waits`.
- **GPU memory**: the private copy was a 4.7 MB `OGPU_ALLOC`, which counts against the kernel's
  128 MB pool of contiguous buffers shared by every client. In Control Center 16 allocations of
  4.7 MB (backdrop textures) failed with ENOMEM after `om_life_relief` (`waited for in-flight
  command buffers to retire: 0`, up to 100 ms each): `frame CPU ... driver: textures 86-156 ms`
  per frame, against at most 7 ms in boot 122 (same `oceanlean=0`, no private copy, no ENOMEM).
  This, not the copy, is most of Control Center's 100-150 ms encode time.

`oceanlean=0` explains the slow CPU copies' spread and the generally higher encode times (boot 122's
home screen frames already show 6-20 ms encode), but not the waits or the ENOMEM stalls.

Fix (surface.c, cmdbuf.c, blit.c, om_blit2d.h):
- **GPU publish** (`OCEANMETAL_SCANOUT_PUBLISH=gpu`, the default): surface 1 is imported as well,
  but only as the destination of one 2D-engine blit (`om_b2d_image`, Mesa fd5_blitter emit_blit, as
  blit.c's copies) of the whole private copy, which `-commit` appends after all other GPU work of the
  command buffer that drew the frame (`publish_emit`). The panel memory only ever receives finished
  frames, written in one burst by the GPU. The import is listed with SUBMIT2 as written (the
  kernel's surface fence makes SwapEnd wait for the blit), the private copy no longer counts as a
  copied IOSurface, so `-commitAndWaitUntilSubmitted` returns once queued again. Two `RB_DONE_TS`
  timestamps around the blit give its GPU time; at retirement an `OGPU_SYNC` invalidate of surface 1
  keeps CPU readers of the IOSurface itself coherent (timed). CPU readers of the texture
  (`getBytes:`, CPU blits, the backdrop's `copyFromTexture:`) read the private copy as before.
- **Private copy outside the pool**: an IOSurface of our own (same width, height, bytesPerRow and
  pixel format), imported: its pages are mapped through the SMMU and do not count against the
  128 MB of `OGPU_ALLOC`; an `OGPU_ALLOC` only if that fails (logged which).
- `OCEANMETAL_SCANOUT_PUBLISH=cpu`: boot 123's CPU copy at retirement, for an A/B; also the fallback
  per frame when the surface cannot be imported or the blit cannot be emitted (logged, counted).
  `OCEANMETAL_SCANOUT=0 / N` as before.
- Host checks: blit2d-host (the publish stream for 720x1520 at pitch 2880: one CP_BLIT, both
  addresses, the timestamps, refusals), m10-host (the SUBMIT2 list with the surface's import first
  and written, early return with the GPU publish, none with the CPU one). mtl-probe SURF runs the
  `scanout` case in both modes and checks `-oceanScanoutPublishes` (the mode asked for did both
  publishes).

A race this does not remove: with `oceanfb_now=1` the kernel's present thread CPU-copies surface 7's
frames into the same memory after their fence. If that copy of frame N is still running when frame
N+1's blit lands, rows of N and N+1 mix (two finished frames, never a half-drawn one) or N wins until
N+2. Steering CoreAnimation's swap chain off surface 1 altogether (so the kernel copies every frame,
or `oceanfbgpu=1` blits it) would need AppleCLCD to hand out a layer-0 default surface that is not
the boot framebuffer, a kernel change.

**Next boot should show** (backboardd):
- `display scanout surface: IOMobileFramebuffer main display, layer-0 default surface: IOSurface 1
  (drawn into a private copy, published by a GPU blit at the end of the command buffer that drew
  it; ...)` once;
- `display scanout surface: the private copy is an IOSurface of our own, imported (outside the
  kernel's 128 MB OGPU_ALLOC pool); IOSurface id 0x..., bytes 0x...` (the OGPU_ALLOC variant means
  the import failed: look for the reason above it);
- `display scanout surface: imported as the GPU publish's destination (a 2D blit target only,
  never a render target); IOSurface id 0x1, GPU address 0x...`;
- `display scanout surface: published 1 / 16 / 128 / 512 ... finished frame(s) into IOSurface 1:
  GPU blit N (GPU avg U us, max U us; CPU: emit avg U us, invalidate avg U us, max U us; untimed 0),
  CPU copy 0; blits not emitted (CPU copy instead) 0, failed command buffers 0`. Expected: GPU
  in the order of 1-2 ms per blit (4.4 MB read, 4.4 MB written; not measured on this phone yet),
  emit well under 100 us, the invalidate around 1 ms (if it is more, it can go: 60fps-plan item 3,
  the present thread invalidates anyway). `CPU copy` above 0 with `blits not emitted 0` means the
  import failed;
- `commitAndWaitUntilSubmitted: returns once queued` and no `waits for completion (... a copied
  IOSurface written)`; frame lines with `wait avg` near 0 again (as boot 122);
- no `GPU handles / memory exhausted` / `OGPU_ALLOC failed ... ENOMEM` in Control Center, and
  `frame CPU ... driver: textures` back to single-digit ms;
- `OCEAN GPU: swap: surface 1 waited for GPU submit` lines come back (surface 1 is GPU-written
  again, by the blit only: SwapEnd waiting for it is the no-tearing guarantee);
- Control Center / Notification Center screenshots still without bands. With `oceanlean=1` again,
  Control Center fps should be at least boot 119's (in place) minus ~2 ms of GPU per frame.
