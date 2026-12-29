# iOS apps on ocean: what launches, what crashes, and the apps' own GPU path

Written 2026-12-28 from the live logs of boots 134-146 (`device-info/logs/live-20261228-*.txt`,
symbolicated with `tools/ocean-symbolicate.py` against the 20H392 dyld cache), the kernel source and
the dyld cache. Labels: **[obs]** seen in a log or binary; **[inf]** inferred, not checked on the phone.
Companion documents: docs/photos.md (Photos / assetsd), docs/metal-apps.md (OceanMetal for apps,
design), docs/metal-cametallayer.md.

## 0. Summary

| app / process | state | cause | fix |
| --- | --- | --- | --- |
| Settings (Preferences) | opens, scrolls; ~16 s of CPU to first screen [obs, TOP lines] | one SIGSEGV in boot 137: CoreImage's GL fallback calls a null GL function (section 3) | OceanMetal `om_ciguard.c`: CIContext creation returns nil instead (this change) |
| Photos (MobileSlideShow) | launched in boot 137 only; empty (assetsd dead) | assetsd: TCC sandbox extension (docs/photos.md) | xnu 2107; boots 145/146: assetsd stays up and issues its extensions [obs] |
| every other stock app | **never launched in any log** (the UI scenarios open Settings only) | - | next: a launch sweep (section 6) |
| SpringBoard | one SIGBUS at its first start in boot 144, restarted fine | jump into `_OBJC_CLASS_$_LSRecord` (data) from `-[_LSLocalizedStringRecord stringValueWithPreferredLocalizations:]` while `FBSApplicationLibrary _load` builds the app list (section 2.2) | not reproduced in 12 other boots; watch |
| widgets: GCWidgets, LockScreenPeople, CollectionsPoster | killed every boot, "extension check-in timeout" (namespace 7 code 3) [obs] | the extension process does not check in with ExtensionKit in time [inf: slow start] | open |
| AegirPoster | 33-58 SIGABRT per boot (boots 137-141, and 146) | uncaught exception in a FrontBoardServices serial-queue block (section 2.3) | open (wallpaper work) |
| App Store apps | cannot run | FairPlay: `fairplayd.H2` refused (`sweetnoexec`), binaries encrypted | out of scope: our own unencrypted apps only |

Apps draw with the CPU (CoreGraphics into CA backing stores) and backboardd composites them on the GPU.
No app process has a Metal device today. The kernel side of giving them one is now written (xnu 2130,
2131; section 4), not yet booted.

## 1. Sources and method

- Crash lines: the kernel prints `CRASH name[pid] sig S ... slide ... mh ...`, `pc/lr`, a frame-pointer
  `bt`, the mapping of `far`, and `reason ns N code C` (exit reason namespace / code). ReportCrash is
  refused (`sweetnoexec`), so there are no .ips files. `tools/ocean-symbolicate.py LOG PROC
  --table=build/dyld/a2s.txt` turns the addresses into symbols.
- Exception reasons: boot-arg `sweetscan=PROC` (heap strings of a SIGABRT/SIGTRAP crash, `STR` lines).
- Launches: `exec NAME` lines (every exec), `TOP NAME[pid] cpu ...` (CPU per process), the
  `oceanmetal[pid NAME]: loaded but not enabled ...` line (a process asked Metal for a device).
- Sandbox: SWEET's stand-in "Sandbox" policy only logs `privilege N denied` (priv checks) and, with
  `sweetsbext=2` (2107), every extension it issues. There are no file or IOKit sandbox denials on
  this port: nothing enforces a container profile [obs, bsd/kern/sweet_amfi.c].

## 2. Crash survey (boots 137-146)

Counts of `CRASH` headers per boot [obs]:

| log | boot | crashes |
| --- | --- | --- |
| live-20261228-110526 | 137 | AegirPoster 33, syncdefaultsd 23, assetsd 16, webbookmarksd 2, PosterBoard 3, GCWidgets 2, **Preferences 1 (SIGSEGV)**, LockScreenPeople 1, driverkitd 1, CollectionsPoster 1 |
| live-20261228-114518 / -120324 | 138 / 139 | AegirPoster 58 / 50, syncdefaultsd 13 / 12, assetsd 5 / 5, GCWidgets, ScreenTimeAgent 1, LockScreenPeople, driverkitd |
| live-20261228-121805 | 140 | AegirPoster 58, syncdefaultsd 9, webbookmarksd 4, assetsd 3, backboardd 2 ("Metal failed to specialize fragment function", since fixed), widgets, driverkitd |
| live-20261228-140248 | 141 | as 140 |
| live-20261228-141758 / -142603 | 142 / 143 | syncdefaultsd 12, assetsd 2, widgets, driverkitd |
| live-20261228-143525 | 144 (4 h) | syncdefaultsd 26, assetsd 3, widgets, **SpringBoard 1 (SIGBUS)**, driverkitd |
| live-20261228-185246 | 145 (2107) | widgets 5, ScreenTimeAgent 1, driverkitd 1: **no assetsd, no syncdefaultsd** |
| live-20261228-185951 | 146 (2107) | AegirPoster 58, widgets 4, CollectionsPoster 1, driverkitd 1 |

syncdefaultsd and assetsd: both fixed by 2107 (docs/photos.md 4a/4b), confirmed by boots 145/146.

### 2.1 Settings: CoreImage's OpenGL ES fallback (boot 137)

```
CRASH Preferences[827] sig 11 ... pc 0x0
  lr  CoreImage   CI::GLContext::init() +0xcc
   0  CoreImage   CI::GLContext::GLContext(ShareContextInfo, CGColorSpace*, ...) +0x1f4
   1  CoreImage   +[CIContext(Internal) internalContextWithEAGLContext:options:] +0x244
   2  CoreImage   -[CIContext initWithOptions:] +0x1f8
   3  MobileIcons +[CIContext(IconServicesAdditions) _MI_sharedIconCompositorContext] block
   ... MobileIcons LICGImageCreateCoreImageLanczosScaled <- LICGImageCreateScaled <- createApplicationIconFromImage
```

The line before it: `oceanmetal[827 Preferences]: loaded but not enabled in this process`: CoreImage
asked Metal for a device, got none, and went to OpenGL ES. Section 3 has the mechanism. It happens
only when an icon must be scaled (a cache miss), so Settings survived its later starts; any app
that makes a CIContext (Photos, Camera, image pickers, filters) would die the same way.

### 2.2 SpringBoard SIGBUS (boot 144, once)

`Data/Stack execution not permitted: SpringBoard[pid 26] at virtual address 0x21d8f0000, protections
were read-write`; pc = far = `_OBJC_CLASS_$_LSRecord` (DocumentManagerCore's data), lr in
`___66-[_LSLocalizedStringRecord stringValueWithPreferredLocalizations:]_block_invoke_2`, called from
`-[LSBundleProxy(Localization) localizedName]` <- `-[FBSBundleInfo _initWithBundleProxy:...]` <-
`FBSApplicationLibrary _load` inside `dispatch_apply` (concurrent). A call through a pointer that
holds a class address: memory corruption or a race in LaunchServices' localized-name cache under
dispatch_apply [inf]. Not seen in the 12 other boots, SpringBoard came back in seconds. Watch for it;
if it repeats, `sweetscan=SpringBoard` is the default scan list already (SIGBUS is not scanned).

### 2.3 Extensions and posters

- `GCWidgets`, `LockScreenPeople` (widget extensions), `CollectionsPoster`: `reason ns 7 code 0x3:
  extension check-in timeout` every boot [obs]. Namespace 7 is RunningBoard / ExtensionKit's
  "extension" reason: the process was launched but never checked in. Boot 145 shows ExtensionKit's
  service now issuing their plug-in sandbox extensions (`extensionkitserv issue
  com.apple.pluginkit.plugin-service ... -> 0`), and they still time out: the cause is not the
  extension issue. Slow starts under load (the whole UI starts at once on four A53-class cores) are
  the likely reason [inf]. App extensions (share sheets, keyboards, widgets of apps) go the same way.
- `AegirPoster`: `abort` from `std::terminate` in `_dispatch_client_callout` <-
  `__FBSSERIALQUEUE_IS_CALLING_OUT_TO_A_BLOCK__`: an uncaught exception in a FrontBoardServices
  block, 58 times a boot (its launchd throttle). `sweetscan=AegirPoster` would name it.
- `driverkitd` sig 9 once per boot (`ns 1 code 7`): launchd kills it; harmless so far.

## 3. CoreImage without a GPU it accepts (fixed in userland)

From the 20H392 CoreImage [obs, disassembly]:
1. `-[CIContext initWithOptions:]` runs `can_use_metal()` (CI_ENABLE_METAL_GPU, then
   `CIMetalCopyDefaultDevice` = `MTLCreateSystemDefaultDevice`), then `CIMetalDeviceIsSupported(dev)`
   = `[dev supportsFamily:MTLGPUFamilyApple2] && [dev supportsFamily:MTLGPUFamilyApple3]`.
2. With no device, or an unsupported one, it calls `+internalGLContextWithOptions:`, which calls
   `+internalContextWithEAGLContext:nil options:`.
3. `CIGLIsUsable()` (the only gate before that) is a constant YES (`wrapGLIsUsable`: `mov w0, #1`).
4. `CI::GLContext`'s constructor creates an EAGLContext (API 3, then 2) and never checks it;
   `CI::GLContext::init` gets the GLES dispatch table from `GetMacroContext` (logging, not stopping,
   when it is empty) and calls `glDisable(GL_DEPTH_TEST)` through it: a call to 0.
5. CoreImage has no CPU renderer on iOS 16.

So **every** CIContext on this port crashes: in a process without OceanMetal (no device), and also in
one with it, because OceanMetal is an Apple1-profile device (`OM_FEATURE_PROFILE 0`; Apple2/3 NO) and
fails step 1's check. Even with Apple2/3 claimed, CoreImage would need runtime shader compilation
(`newLibraryWithSource:`, function stitching via `newLibraryWithImageFilterFunctionsSPI:`), which
OceanMetal does not have (AOT shader cache only).

**Fix (tools/oceanmetal/om_ciguard.c):** OceanMetal.bundle is loaded by Metal (kernel
`MetalPluginName`, `oceanmetal=1`) in every process that asks for a device, which is exactly what
CoreImage does in step 1, before the GL fallback. Its constructor now replaces
`+[CIContext internalContextWithEAGLContext:options:]` (class_replaceMethod) with one that logs once
and returns nil, in every process, gated or not. CIContext creation then returns nil and callers get
nil images (MobileIcons: no scaled icon) instead of a SIGSEGV. `OCEANMETAL_CIGL=1` turns it off (for a
future GLES driver). Limit: a process that loaded the bundle before CoreImage was loaded is not
covered (CoreImage is linked by UIKit, so apps have it from the start) [inf].

Log lines: `oceanmetal[PID NAME]: CoreImage: OpenGL ES fallback replaced by nil (no GLES driver)` at
load, and once per process when it triggers: `CoreImage: the OpenGL ES fallback asked for (no Metal
device it accepts): no GLES driver on this port, returning nil ...`.

## 4. The apps' own GPU path

### 4.1 What existed (userland, docs/metal-apps.md)

- OceanMetal registers its device only where enabled: mtl-probe, `OCEANMETAL_ALLPROCS=1` (backboardd
  via the `--m9` payload), boot-arg `oceanmetal=2` (every process), or the gate
  `oceanmetal-apps.plist` (`--metal-apps "ID ..."`, bundle id or program name).
- transport.c: `/dev/oceangpu`, and on EPERM/ENOENT the IOKit user client `IOAcceleratorES` type
  `'OGPU'`; drawable.c presents at Scheduled when the kernel reports API 4 (`OGPU_SURF_WAIT`),
  surface.c fences CPU copies of other processes' surfaces with it.
- Neither the user client nor `OGPU_SURF_WAIT` existed in the kernel, and no rule let an app (uid 501,
  no entitlement) open the GPU: the only non-root ways in were the entitlement `com.ocean.gpu`
  (our own signed tools, e.g. mtl-app) and backboardd's allowlist entry.

### 4.2 xnu 2130: the user client and the surface fence (new)

- `IOAcceleratorES::newUserClient(type 'OGPU' = 0x4f475055)` makes an `OceanGPUUserClient`, which is
  one /dev/oceangpu client: `od_access` decides in the caller's context (same rules and log lines,
  "user client" instead of "/dev/oceangpu"), it takes one of the same 8 slots, owns buffers, and its
  `clientClose` (also on process death) frees them like the node's last close. Other types go to
  IOService (unsupported), so Metal's own IOGPU types stay free.
- External method N = ioctl number N (1-14). Structure input = the ioctl structure for IN requests,
  structure output for OUT, exact sizes; inline structures only. errno E comes back as
  `iokit_vendor_specific_err(E)` = `0xe3ff8000 | E`, which transport.c's `uc_errno` decodes.
  User pointers inside the structures (WRITE/READ, SUBMIT2's list) and `OGPU_MAP` work as for the
  node: external methods run in the calling thread.
- Each open has a generation: a call racing its user client's close can never act on the slot after
  someone else reopened it.
- `OGPU_SURF_WAIT` (`_IOWR('g', 14, 24)`): wait (at most 1000 ms) for the SUBMIT2 that last wrote
  (flag 1) or used an IOSurface by global id, from any client; flag 2 also cleans + invalidates the
  surface's CPU caches once a recorded GPU write is done. Read-only towards the swap path (SwapEnd
  still waits and invalidates for itself). Unknown id: DONE, seq 0. `OGPU_VERSION` = 4, which turns on
  OceanMetal's present at Scheduled (`OCEANMETAL_PRESENT=auto`). transport.c now passes flags 3.
- Log: `OCEAN GPU: M4: /dev/oceangpu (major N) and the IOAcceleratorES user client 'OGPU', API 4 ...`,
  `OCEAN GPU: user client client N opened by pid P (NAME, uid U): allowed: ...`, the first 8
  `OCEAN GPU: surface fence: NAME waited up to 100 ms for surface S's GPU submit Q (last write): done ...`.

### 4.3 xnu 2131: built-in apps may open the GPU (new, off by default)

Rule 5 of `od_access`, boot-arg bit `oceangpuallow&8` (`oceangpuallow=9` = allowlist + apps): a valid
platform binary whose executable is `/Applications/<name>.app/<file>` (one level), a root-owned
regular file not writable by group/other, spawned by launchd. The reasoning is backboardd's (rule 3):
only root writes /Applications, Apple's apps cannot carry `com.ocean.gpu`, and launchd cannot be made
to start them with `DYLD_INSERT_LIBRARIES`. Behind the same isolation requirement (`oceansmmu=1`,
default `oceangpuiso`). Which apps actually get a device stays the userland gate's decision
(`--metal-apps`). Apps installed by installd under `/private/var/containers/Bundle/Application` are not
covered (they would need a trust decision of their own: docs/gpu-security.md 4.3).

### 4.4 Why most stock apps do not need it yet, and what breaks when they get it

- UIKit's drawing does not use Metal in the app: CA's layer trees render in backboardd.
- Apps that do use Metal or MetalKit (Maps' VectorKit, Camera, Measure, Photos' `PXGMetalRenderer`,
  Weather's animations, games) need their own shaders in OceanMetal's AOT cache
  (`tools/metalsh/mkcache.py` over the app's metallib; there is no runtime compiler). Without it the
  pipeline creation fails (nil) and the app may crash where it does not expect nil; the crash guard
  then withholds the device after two failed starts (`/private/var/tmp/oceanmetal-guard-<prog>.txt`).
- CoreImage stays unusable even with a device (section 3).
- So the first users are our own test client (mtl-app) and, after a cache build, one app at a time.

## 5. Boot test for this change (main session)

Kernel: CI artifact of a build with 2130-2131 (branch `apps-gpu-access`, then main). Userland:
`tools/oceanmetal/build.sh`, then the usual payload plus the app client:

```
tools/oceanmetal/build.sh
tools/ocean-devpayload.sh <boot 146's options> --m9 --oceanmetal \
    --env OCEANMETAL_TRANSPORT=uc --mtl-app build/devpayload.img
tools/mkboot-xnu.sh --devpayload=build/devpayload.img xnu/out/kernel.development.sweet build/ocean-xnu-bootNN.img
```

(`--env` before `--mtl-app` so only mtl-app's job gets it; mtl-app runs at +300 s as uid 501.)
Boot-args: boot 146's unchanged (oceangpuallow=1 stays; the app rule is not needed for mtl-app, which
has the entitlement). Optional second test: `oceangpuallow=9` (same length) and
`--metal-apps com.apple.Preferences`; Settings then gets a device (UIKit does not use it; this only
proves rule 5 through a real FrontBoard launch).

Look for:
1. `OCEAN GPU: M4: ... user client 'OGPU', API 4` at boot.
2. API 4 switches OceanMetal's drawable present mode (`OCEANMETAL_PRESENT=auto`) in processes that
   present CAMetalLayer drawables (mtl-app, mtl-probe's drawable test; backboardd does not):
   `presentDrawable: presenting at Scheduled (GPU readers ordered by the ring, CPU readers by
   OGPU_SURF_WAIT)`.
3. mtl-app: `transport: GPU client through the IOAcceleratorES user client`, then
   `OCEAN GPU: user client client N opened by pid P (mtl-app, uid 501): allowed: entitlement com.ocean.gpu`,
   `mtl-app: N frames ... nextDrawable: nil 0 ...`, `mtl-app: done: ...: PASS`, and on its exit
   `OCEAN GPU: user client client N (pid P) closed: K buffers freed`.
4. `OCEAN GPU: surface fence:` lines from backboardd if it copies mtl-app's drawable.
5. Every process that loads OceanMetal: `CoreImage: OpenGL ES fallback replaced by nil`; no
   `CRASH ... CI::GLContext` again. A trigger looks like `CoreImage: the OpenGL ES fallback asked for`.
6. Regressions to rule out: backboardd still opens `/dev/oceangpu` (node path unchanged:
   `/dev/oceangpu client N opened by pid P (backboardd ...)`), mtl-probe PASS lines as before.
   If anything in the GPU path misbehaves, `OCEANMETAL_PRESENT=completion` (env) restores the old
   present mode without a kernel change.
7. With `oceangpuallow=9`: `allowed: built-in app (oceangpuallow=9): identifier com.apple.Preferences,
   platform binary at /Applications/Preferences.app/Preferences, spawned by launchd`; a refusal names
   the failing condition.

## 6. Open problems and next steps

1. **Launch sweep of the stock apps.** No log has any app besides Settings and Photos. A UI scenario
   (tools/ocean-ui.py) that opens each home-screen app for ~20 s and returns home would give the real
   list; per app look at `exec`, `CRASH`, `TOP` and the `oceanmetal[...]` lines. Candidates likely to
   need work: Camera (no camera stack), Maps (VectorKit Metal), Safari (WebContent's GPU process),
   App Store / Music / TV (FairPlay, network).
2. **CoreImage** has no working renderer (section 3): nil contexts avoid the crash, but features built
   on CI (photo editing, filters, some thumbnails) show nothing. A real fix needs either a GLES driver
   (docs/opengl-es-plan.md) or CI on OceanMetal (Apple2/3 family claims just for CI, plus runtime
   function stitching); both large.
3. **Extension check-in timeouts** (widgets, app extensions): measure the launch time of one extension
   (exec to kill) against ExtensionKit's timeout; if it is CPU starvation, a longer timeout or later
   start may be enough.
4. **AegirPoster** loop: `sweetscan=AegirPoster` for its exception reason.
5. **Per-app shader caches** for apps that use Metal (4.4), starting with Photos' PXG renderer once
   Photos shows a library.
6. **App sandbox**: SWEET enforces none; if Apple's Sandbox.kext ever runs, the user client's class
   name must be one its container profile allows (docs/metal-apps.md 6.2).
