# Metal for apps: access, the per-app gate, a test client, and presenting app frames

Written 2026-12-28 from the code (tools/oceanmetal, refs/xnu-8796) and the 20H392 dyld cache string
and call lists in build/metalre-ca. Nothing here has run on the phone yet. Labels: **[obs]** seen in
the code or binary; **[inf]** inferred, not checked.

Today only backboardd (the `--m9` payload injects `OCEANMETAL_ALLPROCS=1` into it) and the test
tools get an OceanMetal device. This document is the userland side of giving apps Metal, plus what
the kernel has to add (section 6; the kernel agent implements it, userland copes without it).

## 0. Summary

| piece | where | state |
| --- | --- | --- |
| one transport interface, `/dev/oceangpu` or an IOKit user client | `transport.c`, `om_tx.h` | done; the user client needs the kernel (6.2) |
| per-app gate: bundle ids / program names in a payload plist or the environment | `om_gate.c`, `--metal-apps` | done |
| app-like test client: animated CAMetalLayer in its own remote CAContext | `mtl-app.c`, `--mtl-app` | built and signed, not run |
| present at Scheduled (as Metal) when the kernel orders the readers | `drawable.c`, `events.c`, `surface.c` | done, off until the kernel has `OGPU_SURF_WAIT` (6.3) |
| IOSurfaceSharedEvent on drawables (CA's own wait) | `drawable.c` `OCEANMETAL_PRESENT=event` | experimental; needs kernel IOSurface events (6.4) |

## 1. Who can reach the GPU, and the sandbox

- **The kernel's rule is the only gate today.** Since xnu 2097 (docs/gpu-security.md section 4)
  `od_access` lets in root; everyone else only with GPU isolation on (2096's per-client page tables
  and CP_PROTECT: `oceansmmu=1`, `oceangpuiso` bits 0 and 2, or the bring-up bypass
  `oceangpuallow&4`), and then with the entitlement `com.ocean.gpu`, or as the real launchd-spawned
  `/usr/libexec/backboardd` (`oceangpuallow=1`), or a test identifier (`oceangpuallow&2`) [obs, doc].
  An app runs as `mobile` (501), is not backboardd and has no such entitlement: EPERM.
- **There is no app sandbox on this port.** SWEET registers a MAC policy named "Sandbox" only so that
  libsystem_sandbox's `__mac_syscall("Sandbox", ...)` succeeds (`bsd/kern/sweet_amfi.c`,
  `sweet_sandbox_mac_ops`): it has `mpo_policy_syscall` and `mpo_priv_grant` and no vnode or IOKit
  hooks; profile setup "succeeds", sandbox extension issue/consume (ops 5/6) return ENOENT [obs]. So
  a containerised app can `open("/dev/oceangpu")` as far as the sandbox goes; only `od_access` says no.
- **On a kernel with Apple's Sandbox.kext** the container profile denies arbitrary device nodes and
  allows `iokit-open` for a fixed list of user-client classes, the GPU's among them (on AGX devices
  the IOGPU / AGX device, shared, context and command-queue user clients) [inf: from Apple's
  published behaviour; the compiled profiles live in Sandbox.kext, which this port does not have, so
  the list was not read]. Metal's IOGPU layer opens the accelerator with `IOServiceOpen` types 1 and 2
  and talks `IOConnectCallStructMethod` selectors 0..13 [obs, build/metalre/ioaccel_calls.txt].
  That is why the driver also speaks to an IOKit user client on IOAcceleratorES (section 2): it is
  the route that survives a real sandbox. A sandbox extension for `/dev/oceangpu` (issued by a root
  daemon, consumed by the app) would also work there, but extensions are stubs on SWEET (ENOENT) and
  need a trusted issuer; not pursued.
- **CoreAnimation's own client rules.** QuartzCore's strings include render-server entitlements:
  `com.apple.QuartzCore.displayable-context`, `secure-mode`, `secure-capture`, `global-capture`,
  `get-info`, ... [obs, qc_cstr.txt]. A process outside FrontBoard that wants a context of its own on
  the screen (mtl-app) asks for `displayable-context` [inf: that the server enforces it]. Real apps do
  not need it: FrontBoard hosts their contexts.

## 2. Transport (transport.c)

One interface, two ways in. The driver keeps calling `ioctl(g_fd, ...)`; `om_obj.h` maps every such
call to `om_tx_ioctl` (a macro, so new ioctls in cmdbuf.c and friends go through it automatically),
and `gpu_try_open` (objects.c) calls `om_tx_open` / `om_tx_close`.

- `OCEANMETAL_TRANSPORT=auto` (default): `open("/dev/oceangpu")`; if that fails with EPERM, EACCES,
  ENOENT or ENXIO, the user client. `dev`: only the node. `uc`: only the user client.
- User client: `IOServiceGetMatchingService(IOServiceMatching("IOAcceleratorES"))` (SweetFramebuffer's
  "sgx"), `IOServiceOpen(svc, mach_task_self(), 'OGPU' = 0x4f475055, &conn)`. Ioctl number N (the
  request's low byte) is external method N through `IOConnectCallStructMethod`: the ioctl structure
  is the input when the request has the IN bit, the output when it has OUT, its size from the
  request (bits 16..28). Everything the ioctls do stays the same, including user pointers inside the
  structures (OGPU_WRITE/READ buffers, SUBMIT2's `res`): an external method runs in the caller's
  task, so the kernel's `copyin` / `createMappingInTask(current_task())` work unchanged.
- While the user client is the transport `g_fd` is a pseudo descriptor (`0x3f000000`), so every
  `g_fd >= 0` test keeps working. IOReturn -> errno: `0xe3ff8000 | E` (`iokit_vendor_specific_err`)
  is errno E; MACH_SEND_INVALID_DEST / NoDevice / NotOpen / Offline are EBADF (so cmdbuf.c's device
  lost handling reopens), NotPrivileged / NotPermitted EPERM, NoMemory ENOMEM, BadArgument EINVAL,
  Unsupported ENOTTY, Busy EBUSY, Timeout ETIMEDOUT, anything else EIO.
- Logs: `transport: cannot open /dev/oceangpu, trying the IOAcceleratorES user client: errno 0x1`,
  `transport: GPU client through the IOAcceleratorES user client`, or
  `transport: IOServiceOpen(IOAcceleratorES, 'OGPU') refused (logged 4 times): kr K, errno E`. On
  today's kernel (no user client) an app that the node refuses therefore logs the refusal once and
  stays without GPU, as before.

## 3. The per-process gate (om_gate.c)

`oceanmetal.c` registers `OceanMTLDevice` in: mtl-probe; any process with `OCEANMETAL_ALLPROCS=1`;
every process with boot-arg `oceanmetal=2`; and now **a process whose main bundle identifier
(`[[NSBundle mainBundle] bundleIdentifier]`) or program name (`getprogname()`, for plain executables)
is listed** in
- `OCEANMETAL_APPS`, a list in the environment (spaces, commas or colons), or
- the apps plist: `$OCEANMETAL_APPS_PLIST`, default `/private/var/ocean/dev/oceanmetal-apps.plist`
  (the dev payload's root). Either `{Apps = (ID, ...)}` or a bare array of strings.

Entries are exact names, or prefixes ending in `.*` (`com.example.*` matches `com.example.game`, not
`com.example`); `*` alone never matches (that is `oceanmetal=2`). A process that cannot read the plist
stays off (fails closed). The crash guard (om_guard.c) applies to gated apps too: two failed starts
on one boot and that app gets no device until reboot. The log line is
`gate: enabled in this process: bundle identifier com.example.demo listed in /private/var/ocean/dev/oceanmetal-apps.plist`;
a process left out logs the usual `loaded but not enabled in this process (...)`.

Payload: `tools/ocean-devpayload.sh --metal-apps "com.example.demo mtl-app" ...` writes the plist
(repeatable; `--mtl-app` adds `mtl-app` itself). Boot with `oceanmetal=1` (the kernel publishes
MetalPluginName; nobody else is enabled), keep `--m9` for backboardd. `gate-host.c` (check.sh) tests the
matching.

Enabling an app gives the device to everything in it that uses Metal, not only its own MTKView /
CAMetalLayer: CoreImage, AVFoundation's Metal paths, SceneKit/SpriteKit, and CoreAnimation's
accelerated CG drawing (only with the `CAEnableMetalWhippet` preference, off). UIKit's normal layer
rendering happens in backboardd, not in the app.

## 4. Test client: mtl-app

`tools/oceanmetal/mtl-app.c`, built by build.sh as `build/oceanmetal/mtl-app`, no UIKit:
1. `--as-mobile`: setgid/setuid 501 (the payload loader runs jobs as root);
2. `MTLCreateSystemDefaultDevice()`: Metal loads the bundle through MetalPluginName, and the gate
   must say yes for `mtl-app` (no ALLPROCS);
3. a `CAMetalLayer` (BGRA8Unorm, `--size`, default 360x360, framebufferOnly NO) as the layer of a
   remote `CAContext` (`+remoteContextWithOptions:` `{displayable: YES, ignoresHitTest: YES}`, level
   `--level`, default 1e7 so it sits above SpringBoard), committed with `[CATransaction commit]` +
   `flush`;
4. `--seconds` (60) of frames: `nextDrawable`, a clear to a colour cycling through the hues every 6 s,
   a blit of a 64x64 ring sprite bouncing around (`--gpu-only`: no blit, so the frame qualifies for
   the Scheduled present, section 5), `presentDrawable:`, commit, wait for the completed handler,
   `[CATransaction flush]`;
5. every 5 s: `mtl-app: N frames in T ms (F fps); nextDrawable: nil K, slowest W ms; presented handlers P; failed command buffers E`,
   then `mtl-app: done: ...: PASS|FAIL`.

How to read it: a drawable comes back only when the render server released its IOSurface (CAImageQueue,
docs/metal-cametallayer.md 2.3), so **hundreds of frames with nil 0 mean backboardd composited them**;
`nextDrawable nil (after 1 s)` after 3 frames means nothing consumed the layer (context not shown, or no
render server). The screen shows a square in the top-left corner (360x360 pixels, or 720x720 if the
context is in points at the panel's @2x [inf]) changing colour, with the ring moving.

Signing: lld's ad-hoc signature cannot carry entitlements, and there is no ldid/codesign here, so
`tools/oceanmetal/sign-ents.py` re-signs mtl-app: CodeDirectory (flags adhoc, not linker-signed), an
empty requirement set and the XML entitlements of `mtl-app.entitlements` (`com.ocean.gpu`,
`com.apple.QuartzCore.displayable-context`) in special slot 5, the slot SWEET AMFI reads. check.sh
verifies the page hashes (they match lld's own for unmodified binaries) and the blobs.
`com.ocean.gpu` is what lets uid 501 open `/dev/oceangpu` on today's kernel (od_access's entitlement
rule, which since 2097 also needs GPU isolation on: `oceansmmu=1` with the default `oceangpuiso=7`).

Payload: `tools/ocean-devpayload.sh --m9 --oceanmetal --mtl-app OUT.img` (adds `bin/mtl-app`, the gate
entry and `run bin/mtl-app --delay=300 --as-mobile --seconds=60`; `MTL_APP_DELAY` changes the delay).
Boot-args as docs/m9-bringup.md section 4 (`oceanmetal=1 oceangpuallow=1 oceansmmu=1 ...`). Expected
log, in order: `gate: enabled in this process: program name mtl-app listed in .../oceanmetal-apps.plist`,
`OCEAN GPU: /dev/oceangpu client N opened by pid P (mtl-app, uid 501): allowed: entitlement com.ocean.gpu`,
`mtl-app: remote CAContext id ...`, `presentDrawable: presenting at command buffer completion (...)`,
the 5 s lines. Without `--as-mobile` it runs as root (rule 1), which separates gate/compositing
problems from access ones.

**A real (App Store-style) app later**, once there is an SDK (a Mac):
1. Build a UIKit app with an MTKView or CAMetalLayer, bundle id e.g. `com.ocean.metaldemo`; sign it
   ad-hoc with `com.ocean.gpu` in its entitlements until the kernel has the app rule (6.1), then
   without. App Store binaries are FairPlay-encrypted and will not run on this port; use your own.
2. Install it where installd puts apps (`/private/var/containers/Bundle/Application/<UUID>/X.app`, with
   its data container), so FrontBoard launches it as `mobile` in its container like any app.
3. Payload: `--metal-apps com.ocean.metaldemo` with `--m9`; boot `oceanmetal=1` (not 2).
4. Launch from SpringBoard. Look for the gate line with the bundle identifier, the kernel's open line
   (`entitlement com.ocean.gpu` now, the app rule later), `presentDrawable:` lines, the app's frames on
   screen; `/private/var/tmp/oceanmetal-guard-<prog>.txt` if it crashed twice.
5. A shader the AOT cache lacks fails the pipeline (`newRenderPipelineStateWithDescriptor:` nil): the
   app's own metallib must go through tools/metalsh/mkcache.py like CoreAnimation's.

## 5. App frames to the display: when to present

**Today** (`OCEANMETAL_PRESENT=completion`, the default on this kernel): the drawable is presented at
command buffer completion, after the GPU finished and the IOSurface was read back or its CPU caches
invalidated (docs/metal-cametallayer.md section 3). Always correct, one frame later than Metal.

**Why Scheduled is safe for GPU readers already** [obs, docs/gpu-uapi.md]: there is one ring; every
submit is `CP_INDIRECT_BUFFER` + `CACHE_FLUSH_TS` + `CP_WAIT_FOR_IDLE`, so a later submit starts after
the earlier one's writes reached memory, and draws invalidate the texture cache (the emitter's
`oa5_emit_tex_invalidate`). backboardd samples an app drawable through its own import of the same
IOSurface (surface.c), and its submit is queued after the app's SUBMIT2 if the app presents after
submitting. SUBMIT2 also does the CPU cache maintenance for imported surfaces. What is not ordered:
- a **CPU reader in another process**: backboardd's copied/repacked textures (om_surfplan.h picks copy
  for surfaces the GPU cannot use directly) read the IOSurface with the CPU at commit, and the display's
  SwapEnd already waits (K3). For these the kernel must expose the surface fence: `OGPU_SURF_WAIT` (6.3).
  surface.c's `om_surf_sync` now calls `om_tx_surf_wait(surface)` before every CPU read of a copied
  IOSurface (a no-op below API 4);
- the app's **CPU (blit) steps**, which run at completion; and copied (non-import) drawables.

**The modes** (`OCEANMETAL_PRESENT`, drawable.c):
- `completion`: as above.
- `scheduled`: drawable.c adds one scheduled handler per command buffer that presents (a global block,
  `addScheduledHandler:`); when it runs with the status Scheduled, every GPU range went through SUBMIT2
  (`nsubmit2 == nsubmit`), there are no CPU steps, and every presented drawable's texture is an
  IOSurface import the command buffer writes, it takes the presents out of the command buffer's record
  (`om_ev_cb_take_presents`) and presents them then, in encode order. Otherwise they stay for
  completion (`presentDrawable: at completion, not at Scheduled (logged 4 times): <why>`). A command
  buffer that fails after Scheduled has already presented, as in Metal.
- `auto` (default): `scheduled` when the kernel reports API 4 (`OGPU_SURF_WAIT`), else `completion`. So
  nothing changes on today's kernel; the earlier present turns on by itself with the kernel change.
- `event`: `scheduled` plus a per-layer `IOSurfaceSharedEvent` (`+new`) set as the drawable's
  `sharedEvent`. CoreAnimation's `layer_private_present` then calls `IOSurfaceSignalEvent(surface, event,
  drawableID, 0)` and inserts the image only when the event reaches the drawable id
  (`notifyListener:atValue:block:`), and presents at once when `IOSurfaceSignalEvent` fails
  (docs/metal-cametallayer.md 2.2) [obs]. With kernel IOSurface events (6.4) that makes CA itself wait
  for the GPU, which also covers CPU readers and lets apps present before the GPU finished. SWEET's
  IOSurface has no events, so `+new` is expected to return nil: logged once, presents without one.
  Also CA's extra layer/context condition for the event path is not understood [inf].

`mtl-probe`'s drawable test (fake drawable, in-process CAMetalLayer) is unchanged under `auto` on
today's kernel. Its fake drawable is not an IOSurface import, so it stays at completion in every mode.
`mtl-app --gpu-only` with `OCEANMETAL_PRESENT=scheduled` (in mtl-app's environment) exercises the
Scheduled path on the phone. Without the kernel's surface wait it is unsafe only for CPU readers.

## 6. Kernel requirements

**Status 2026-12-28:** 6.2 and 6.3 are implemented by xnu 2130 as specified (one difference:
`OGPU_SURF_WAIT` flag 2, `OGPU_SURF_WAIT_INVAL`, also cleans + invalidates the surface's CPU caches;
transport.c passes it). 6.1 is xnu 2131 in a simpler form: no identifier list, but every platform
binary at `/Applications/<name>.app/<file>` spawned by launchd, with `oceangpuallow&8`; the userland
gate picks the apps. Details and the boot test: docs/apps.md section 4-5. Not booted yet.

### 6.1 App access rule (smallest change, works for both transports)
- `od_access` (2097, docs/gpu-security.md 4.1) gets an **app allowlist** rule after the backboardd one,
  behind the same isolation gate (rule 2), off by default (boot-arg `oceangpuapps=1`). The list is
  code-signing identifiers (for apps: the bundle identifier) written by root into a sysctl, e.g.
  `kern.oceangpu.apps` (space-separated, root-only write, at most 32 entries / 1 KB). The dev payload's
  loader can fill it from the same `oceanmetal-apps.plist` (an `ocean-devload` line, later).
- An identifier is the signer's choice and `/private/var` is on the root filesystem (gpu-security F4),
  so, as for backboardd: `CS_VALID`; the executable's path (`proc_getexecutablevnode` + `vn_getpath`)
  under `/private/var/containers/Bundle/Application/<UUID>/<name>.app/` or `/Applications/`, in a
  directory tree that mobile cannot write (installd's, root's) [inf: the owner of the containers tree on
  this root is to be checked]; and spawned by launchd (`proc_original_ppid == 1`: FrontBoard launches
  apps through launchd [inf]), which keeps out `DYLD_INSERT_LIBRARIES` from a mobile parent (F5).
- Log as the other rules: `allowed: app allowlist (oceangpuapps=1): identifier com.example.demo at
  /private/var/containers/Bundle/Application/.../Demo.app/Demo, spawned by launchd`.

### 6.2 The IOKit user client (the sandbox-proof route)
- On `IOAcceleratorES` (SweetFramebuffer.cpp; today a bare `IOService`): `newUserClient(task, sid,
  type = 0x4f475055 'OGPU', ...)` makes an `IOUserClient` subclass (suggested `OceanGPUUserClient`)
  that is one /dev/oceangpu client: the same slot table (`od_client[]`, the 8-client limit shared with
  the node), the same `od_access` decision (made at `newUserClient` with the caller's credentials;
  `IOCurrentTaskHasEntitlement` works there), the same log lines with "user client" instead of
  "/dev/oceangpu". Other types: `kIOReturnUnsupported` (Metal's own IOGPU never opens this service with
  our plugin, but keep its types 1/2 free).
- `externalMethod(selector N, args)`: N in 1..14 is ioctl N. Check the struct input/output sizes against
  `IOCPARM_LEN` of the ioctl's request and its IN/OUT bits (structure input = the ioctl argument for IN,
  structure output for OUT; both for IN|OUT; FREE: 4-byte input; INFO/VERSION: output only), copy into a
  kernel buffer, call the existing `od_ioctl_fn` body with that buffer and the client's slot, copy out.
  Return `kIOReturnSuccess`, or `0xe3ff8000 | errno` (`iokit_vendor_specific_err(errno)`) so userland
  gets the exact errno (transport.c `uc_errno`).
- User pointers inside the structures (WRITE/READ `ptr`, SUBMIT2 `res`) are the caller's: external
  methods run in the calling task, so the existing `copyin` / `copyout` work. `OGPU_MAP`'s
  `createMappingInTask(current_task())` also works there; mapping through `clientMemoryForType` is not
  needed.
- `clientClose` and `clientDied` do what `od_close_fn` does (free the client's buffers after the GPU
  retires them, log the close line).
- Class name and the sandbox: on SWEET nothing checks it. If a real Sandbox.kext ever runs, the
  container profile's `iokit-user-client-class` list decides; the class then has to carry a name that
  list allows to Metal clients (one of the IOGPU/AGX device user-client names) [inf].

### 6.3 OGPU_SURF_WAIT (ioctl / selector 14, API version 4)
`struct ogpu_surf_wait {u32 surface_id, timeout_ms, flags; u32 result, seq, done;}`, IN|OUT,
`OGPU_IOC(IN|OUT, 14, 24)` (om_tx.h). Waits until the last SUBMIT2 that wrote (`flags` bit 0,
`OGPU_SURF_WAIT_WRITE`) or used (`flags` 0) the IOSurface with that global id has finished or been
aborted, at most `timeout_ms` (0 = look, at most 1000), from **any** client, whether or not that client
imported the surface: it is the K3 per-surface fence that SwapEnd already waits on, made available to
every CPU reader. `result` as OGPU_WAIT (DONE / BUSY / ABORTED); `seq` the submit (0 with DONE when the
surface was never listed); `done` the ring's done number. An unknown surface id answers DONE with seq 0
(userland only waits). No device lock (like WAIT). OGPU_VERSION returns 4 once it exists,
which turns on the Scheduled present (`auto`). The information it leaks to another client is the
timing of a surface's GPU use, which SwapEnd's wait already exposes to the display path.

### 6.4 Kernel IOSurface shared events (later, for `OCEANMETAL_PRESENT=event`)
SweetSurface.cpp implements no IOSurface events: unknown selectors return `kIOReturnUnsupported`
[obs]. For CoreAnimation's sharedEvent path, the IOSurfaceRootUserClient selectors behind
`IOSurfaceSharedEvent` (create, signal, wait, listener notification through a mach port) and
`IOSurfaceSignalEvent(surface, event, value, options)` are needed, with the semantics "set the event to
`value` once the surface's outstanding GPU writes (K3 fence) are done". Their selector numbers and
structures have to be read from IOSurface.framework in the dyld cache first (not done). Once they work,
`event` mode makes CA wait without OceanMetal blocking anything, across processes.

### 6.5 Security before untrusted apps
xnu 2096 gives every client its own GPU page table and protects the CP's registers, ring and microcode
(docs/gpu-security.md section 3), so an app's command buffer no longer reaches backboardd's buffers,
and the non-root rules require that isolation. What remains for apps (gpu-security section 6): each
table switch drains the GPU (backboardd plus one app alternate, so expect a cost per app frame),
fences can be forged only for ordering, and the entitlement rule trusts any ad-hoc signature (F6:
SWEET AMFI honours every signer). The app allowlist (6.1) is therefore for our own test apps until
entitlements come from a trust cache (gpu-security 4.3). With per-client tables, an app's drawable
IOSurface is mapped separately in the app's and backboardd's tables (each imports it); the ordering
argument of section 5 is unchanged, because the switch waits for idle.

## 7. Checks (no phone)

`tools/oceanmetal/check.sh`: mtl-app's imports bind to the stub .tbd files and exist in the dyld cache
(also the bundle's new IOKit imports: `IOServiceOpen`, `IOServiceClose`, `IOConnectCallStructMethod`,
`mach_task_self_`); `gate-host.c` (23 matching cases); `sign-ents.py --verify` on mtl-app.
