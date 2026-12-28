# M9 bring-up: the first boot where backboardd composites on OceanMetal

Status 2026-12-28: tooling built and checked offline only (`tools/oceandev/build.sh`,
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
| `CA_FORCE_GENERIC_SHADERS=1` | only the generic uber-shader sets (1 FS + 1 VS per attachment count) plus the no-constant functions: the smallest shader surface, the fewest cache misses (a miss aborts CA) |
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

- **Gate** (`oceanmetal.c`): the device is registered in mtl-probe; in other processes only with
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
