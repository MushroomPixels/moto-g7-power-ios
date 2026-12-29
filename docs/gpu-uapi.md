# /dev/oceangpu user API (version 3)

This is the kernel interface the OceanMetal driver (docs/metal-driver-plan.md) builds on. Kernel side:
`refs/xnu-8796/bsd/dev/ocean_gpudev.c` (the device), `bsd/dev/ocean_gpu.c` (ring, fences, SMMU) and
`iokit/Kernel/arm/SweetSurface.cpp` (user mappings, IOSurface lookup). Patch 2080. User-side header:
`tools/oceangpu/oceangpu.h`. Test program: `tools/oceangpu/ogpu-api2.c`. Version 1 (M4, patch 2069)
was root only, one open at a time, synchronous submits and no CPU mapping. Every version 1 ioctl keeps
its number, layout and behaviour.

The device exists once the GPU passed M3 with boot-arg `oceangpu=5` (or higher). `oceansmmu=1`
turns on GPU address translation, and the GPU interrupts are on by default (`oceanirq=0` polls instead).
Without `oceansmmu=1`, a command buffer can reach all of RAM.

## Why ioctls on /dev/oceangpu and not an IOKit user client

- **Mapping.** xnu's `mmap()` returns `ENODEV` for every character device
  (bsd/kern/kern_mman.c: the VCHR branch exists only for the old /dev/zero case), so `d_mmap` is never
  called. `OGPU_MAP` does what `clientMemoryForType` + `IOConnectMapMemory` would do: it builds an
  `IOMemoryDescriptor::withPhysicalAddress` over the buffer and calls `createMappingInTask(current_task(),
  kIOMapAnywhere | cache mode)`. That is the same call SweetSurface.cpp already uses to map surfaces, so
  it is known to work in this kernel. The IOMemoryMap is kept per buffer and released at FREE or close,
  which removes the mapping from the process.
- **Per-client state.** A cloning devfs node (`devfs_make_node_clone`, as perfmon and ptmx use) gives
  each open its own minor number. That minor is the client, and `d_close` runs on its last close, also
  when the process dies. This replaces an IOUserClient's `clientClose` / `clientDied`.
- **Cost.** An IOKit user client would need a new C++ class on IOAcceleratorES, external-method
  tables, `IOConnectCallMethod` stubs in the freestanding user code, and a second copy of the buffer
  and submit logic. The ioctl path reuses the M4 code and all of its kernel self-tests. If Metal ever
  needs a real `IOAccelerator` user client (for example for `IOGPU`-style surface sharing with
  CoreAnimation), it can call the same functions.

## Access and clients

- `/dev/oceangpu` is `0666 root:wheel`. `od_access` in `ocean_gpudev.c` lets an open in when one of
  these holds, checked in this order (patch 2086). Everyone else gets EPERM.
  1. **Root**: effective uid 0 (`kauth_cred_issuser`). Always works.
  2. **Entitlement**: the boolean entitlement `com.ocean.gpu` (`IOCurrentTaskHasEntitlement`).
  3. **Allowlist**, only with boot-arg `oceangpuallow=1` (default 0 = off). The main binary's
     code-signing identifier (`csproc_get_identity`, the code directory's identifier) must be in
     `od_allow[]`. Its signature must still be valid (`CS_VALID`), and it must be a platform binary.
     The list: `com.apple.backboardd`, and the test clients `mtl-probe`, `ogpu-test`, `ogpu-api2` and
     `ogpu-pipe` (`ld64.lld -adhoc_codesign` uses the output file name as the identifier).
     `oceangpuallow=3` also accepts the four test identifiers from binaries that are not platform
     binaries, for example on the read-only dev payload. backboardd always has to be a platform
     binary.
- **Why the allowlist exists.** backboardd (CoreAnimation's compositor) runs as `mobile`. Its signature
  is Apple's, so we cannot add `com.ocean.gpu` to it. On the iOS root here it is ad-hoc signed
  (CodeDirectory flags 0x2) with identifier `com.apple.backboardd` and an XML entitlements blob that
  has no `com.ocean.gpu`.
- **Why the platform-binary rule.** Whoever signs a binary picks its identifier, so anyone can ad-hoc
  sign a binary as `com.apple.backboardd`. On this port SWEET AMFI (`bsd/kern/sweet_amfi.c`,
  `sweet_amfi_vnode_check_signature`) marks every signed binary on the root filesystem
  (`MNT_ROOTFS`) as a platform binary, because there are no trust caches. So an allowlisted
  identifier counts only for a binary that only root can put there. With `oceangpuallow=3`, a
  non-root process can ad-hoc sign a binary as `ogpu-api2` and get in. That bit is for tests only.
- **Entitlements for ad-hoc signatures (checked by reading the code, not on the phone).** SWEET AMFI
  attaches entitlements to every signature as the signature is added (`ubc_cs_blob_add` -> MAC hook
  `vnode_check_signature`). It parses the XML entitlements blob (special slot 5, magic `0xfade7171`)
  after `csblob_get_entitlements` has checked the blob against its code-directory hash. Every
  `IOCurrentTaskHasEntitlement` query is answered from that blob
  (`queryEntitlementBooleanWithProc`). Nothing checks who signed the binary, so
  `ldid -Sents.plist` (it writes XML and DER) or `codesign -s - --entitlements` works for an ad-hoc
  binary of ours. A DER-only signature (slot 7 without slot 5) gets no entitlements. The process
  must be `CS_SIGNED`, which the hook sets. Boot-arg `sweet_amfi_debug=1` logs the entitlement count
  of each signature. The entitlement cannot help backboardd, though: we cannot re-sign it without
  changing the system image, and the allowlist avoids that.
- Up to 8 opens at the same time. Each open is a client that owns the buffers it allocates or imports.
  Another client's handle gets EINVAL from every ioctl. A 9th open, or a second open that races another
  open for the same free minor, fails with EBUSY. Retry it.
- At close, including a crash or kill, every buffer the client still owns is freed as `OGPU_FREE` frees
  it. The kernel logs `OCEAN GPU: /dev/oceangpu client N (pid P) closed: B buffers freed, S submits; Z
  freed buffers wait for the GPU` for every client (since patch 2086, also when nothing was left).
- **8 clients for backboardd and apps.** OceanMetal (`tools/oceanmetal/objects.c`, `gpu_try_open`)
  opens `/dev/oceangpu` once per process (`O_CLOEXEC`), not once per device or queue. So backboardd
  and our test clients use one client each, and 8 is plenty. (Apps: docs/metal-apps.md, which also
  specifies the app rule, an IOAcceleratorES user client and OGPU_SURF_WAIT for the kernel.) Apps (user `mobile`, not on the list)
  get EPERM. If apps are ever allowed in, each Metal app uses one more client. A refused open is
  retried once a second (`om_gpu_open`), which is why only the first 32 refusals are logged.
  The buffer limits are global, not per client (patch 2105 adds a per-client cap, below): 256 handles (`OD_MAXBUF`) and 128 MB of
  allocated buffers (`OD_MAXTOTAL`), shared by all clients. Every imported IOSurface uses a handle
  until FREE. A compositor that imports every layer surface and never frees one would use up the
  handles for everyone, so it should free imports it no longer needs. The kernel reclaims a client's
  handles at close or process death, after the GPU retires its submits. A forked child shares the
  open, and its buffers go when the last descriptor closes.
- **No isolation on the GPU.** All clients share one SMMU context bank, which is an identity map of
  every live buffer. A command buffer can read and write any client's buffers, and the import ranges
  too. Only trusted clients should get access: root, the entitlement, and with `oceangpuallow=1` the
  allowlisted platform binaries.
- Lifetime: a freed buffer's handle and process mapping disappear at once. Its memory and SMMU mapping
  are released only after the GPU has retired every submit queued before the free, so a submit still in
  flight cannot fault or scribble on reused memory. Freed buffers are reaped at the start of every ioctl.
  If the GPU is marked hung (no recovery), they are never released, because the hung GPU may still
  write to them.
- Limits: 256 buffers in total, 32 MB per buffer, 128 MB in total (allocated buffers plus freed ones
  the GPU may still use). Allocations are physically contiguous (`kmem_alloc_contig`) and can fail
  with ENOMEM long before the limit when memory is fragmented (boot 125: 4.5-9.3 MB failed with
  37 MB in use; each failure scans all of RAM twice in the ioctl).
- **Patch 2105**: 1024 handles in total (`OD_MAXBUF`), at most 768 live ones per client
  (`OD_MAXCLIENTBUF`; ENOSPC past either), 256 MB in total (`OD_MAXTOTAL`), 1024 ranges in the GPU VA
  window (`OG_VA_MAX`). `OGPU_INFO` returns the per-client handle limit in `pad` (0 before 2105:
  256 for all clients together); OceanMetal prints it on its usage and frame lines.

## GPU addresses

`gpu_addr` is the buffer's physical address. Without the SMMU the GPU uses physical addresses. With
`oceansmmu=1` the SMMU identity-maps each buffer from ALLOC/IMPORT until it is reaped (patch 2073), so
the GPU address is still the physical address. It stays the same for the buffer's whole life, so
command buffers and descriptors can embed it. A future non-identity allocator (needed for scattered
IOSurfaces, see below) would keep this contract: the address returned at ALLOC/IMPORT is valid until
FREE.

## ioctls

All structures are in `tools/oceangpu/oceangpu.h`. The numbers are BSD `_IO*('g', n, struct)`.

| n | name | struct | what it does |
|---|---|---|---|
| 1 | `OGPU_INFO` | `ogpu_info` (out) | chip id 0x05000600, GMEM 0x22000, ready |
| 2 | `OGPU_ALLOC` | `ogpu_alloc` | zeroed contiguous buffer: handle, gpu_addr |
| 3 | `OGPU_FREE` | `uint32_t` handle | see *Lifetime* |
| 4 | `OGPU_WRITE` | `ogpu_xfer` | copyin into a buffer and clean the cache (allocated buffers only) |
| 5 | `OGPU_READ` | `ogpu_xfer` | invalidate the cache and copyout (allocated buffers only) |
| 6 | `OGPU_SUBMIT` | `ogpu_submit` | queue an IB and wait for it: version 1 semantics, ETIMEDOUT when it hung |
| 7 | `OGPU_MAP` | `ogpu_map` | **new**: map the whole buffer into the calling process |
| 8 | `OGPU_SYNC` | `ogpu_sync` | **new**: CPU cache maintenance over a range |
| 9 | `OGPU_SUBMIT_ASYNC` | `ogpu_submit` | **new**: queue an IB and return its fence number at once |
| 10 | `OGPU_WAIT` | `ogpu_wait` | **new**: sleep until a fence number is reached, with a timeout |
| 11 | `OGPU_IMPORT` | `ogpu_import` | **new**: an IOSurface or the framebuffer as a GPU buffer |
| 12 | `OGPU_VERSION` | `uint32_t` (out) | 3 since patch 2083 (2 for patches 2080-2082). Version 1 kernels answer ENOTTY |
| 13 | `OGPU_SUBMIT2` | `ogpu_submit2` | **version 3**: SUBMIT_ASYNC plus the buffers the IB reads / writes (cache maintenance, surface fence) |

### OGPU_MAP (7)

In: `handle` and `flags`. `flags` is 0 for write-combined (Normal non-cacheable) or `OGPU_MAP_CACHED`
(write-back). Out: `addr` and `size` (the whole buffer). One mapping exists per buffer. Calling MAP again
from the same process returns the same address and keeps the first cache mode. Calling it from another
process (an inherited fd) returns EBUSY. The mapping lasts until FREE or close, and the address does not
change in that time, so `MTLBuffer.contents` can point at it.

- Write-combined is the default and is what `MTLStorageModeShared` should use. CPU writes go to memory
  without cache maintenance. Issue `dsb sy` (or any syscall) before the submit that reads them. Reading
  GPU results through it is correct but slow (uncached).
- Cached is for buffers the CPU reads a lot, such as readback. Use `OGPU_SYNC_CLEAN` after CPU writes
  and before the submit, and `OGPU_SYNC_INVAL` after the fence and before CPU reads.
- The kernel's own mapping of an allocated buffer is cacheable, which makes a WC user mapping an alias
  with different attributes. The kernel only touches that mapping in WRITE/READ, and it cleans or
  invalidates around those, so mixing WRITE/READ with a WC mapping is safe. A user mapping that a
  privileged client duplicated itself (`vm_remap`) is not removed at FREE. Do not do that.
- Imports can be mapped too. That is a physical-range mapping of the surface or framebuffer memory.

### OGPU_SYNC (8)

`handle`, `offset`, `len` and `op`: `OGPU_SYNC_CLEAN` (1) cleans the CPU caches to memory, and
`OGPU_SYNC_INVAL` (2) cleans and invalidates them, so the next CPU read fetches from memory. It works by
physical address on any buffer of the client, imports included. It is only needed with cached
mappings, and with cached IOSurfaces that the CPU drew into.

### OGPU_SUBMIT_ASYNC (9) and OGPU_WAIT (10)

SUBMIT_ASYNC takes the same `struct ogpu_submit` as SUBMIT: `handle`, `offset` (4-byte aligned), `ndw`
and `timeout_ms` (1..10000). It returns `seq` straight away. `rbbm_status` is 0. The IB must lie
inside one of the client's allocated buffers. Everything it points to may be any mapped GPU address.

- Submits run in order, one after another: each ring entry is CP_INDIRECT_BUFFER, then
  CACHE_FLUSH_TS writing `seq` to the fence slot, then CP_WAIT_FOR_IDLE. A larger `seq` therefore
  finishes later, and `done` is a single number.
- `timeout_ms` is the submit's own time limit. The clock starts when it becomes the oldest unfinished
  submit, so queueing many submits does not eat into their limits. When the oldest submit passes its
  limit, or an error interrupt arrives and the fence then stops moving for 10 ms, the kernel handles a
  hang as it always has: `og_hang_decode` explains it, then `oceanrecover=1` soft-resets and restarts
  the CP, otherwise the GPU is marked hung. Every unfinished submit, not only the oldest, is then
  aborted: the recovery resets the ring.
- At most 255 submits can be in flight. A further SUBMIT_ASYNC sleeps until the oldest finishes.

WAIT takes `seq` and `timeout_ms` (0 just looks, at most 60000). It returns 0 and fills in `result`:
`OGPU_WAIT_DONE` (0) finished, `OGPU_WAIT_BUSY` (1) still running when the timeout ran out, or
`OGPU_WAIT_ABORTED` (2) aborted by a hang or recovery, or the GPU is hung. `done` is the highest
number up to which everything has finished or been aborted. A `seq` that was never queued returns
EINVAL. With interrupts on (the default), the waiter sleeps on the fence event that the CACHE_FLUSH_TS
interrupt wakes, so there is no busy polling. With `oceanirq=0` it sleeps in 1 ms steps. WAIT does not
take the device lock, so many threads and clients can wait at the same time.

Sequence numbers are global (one ring), 32-bit and wrap. Compare them with `(int32_t)(a - b) > 0`.

Metal mapping:
- `commit`: SUBMIT_ASYNC, keeping `seq` in the command buffer.
- `waitUntilCompleted`: WAIT with a long timeout, in a loop while `result == BUSY`.
- Completion handlers: one completion thread per device, looping WAIT on the oldest outstanding
  command buffer's `seq` and calling the handlers of every command buffer whose `seq` is at or below
  `done`. `ABORTED` maps to `MTLCommandBufferStatusError` with `MTLCommandBufferErrorTimeout` (2) for
  the command buffer that held the oldest submit, and `Internal` (1, Metal's mapping of InnocentVictim)
  for the ones the recovery took with it. WAIT does not say why the kernel aborted (a fault looks like a
  timeout), so `PageFault` (3) is never reported; the reason is in the kernel log. WAIT remembers only
  the last aborted range (`og_abort_lo`, `og_abort_hi`]: a submit aborted by an earlier recovery reads
  as DONE afterwards. OceanMetal's mapping and its device-lost handling: docs/metal-m10.md
  "Robustness".
- `MTLSharedEvent` / `MTLFence` with CPU waits: the same, through the `seq` of the command buffer that
  signals.

### OGPU_IMPORT (11)

`kind` is one of:
- `OGPU_IMPORT_SURFACE` (1), with `id` an IOSurface id (the global id `IOSurfaceGetID` returns, the one
  SweetSurface.cpp keeps in its table). The kernel takes a reference on the surface, so it outlives the
  client's `CFRelease` until FREE.
- `OGPU_IMPORT_FRAMEBUFFER` (2), with `id` ignored: the boot framebuffer that the panel scans out
  (`PE_current_console`, 720 x 1520 BGRA, stride 2880 on this phone). This is what od_panel_tri drew
  into in M5.

Out: `handle`, `gpu_addr` (identity, see above) and `size` (rounded to pages). The range is SMMU-mapped
until FREE plus retirement, like an allocated buffer. MAP, SYNC and FREE work on imports, and the
GPU can render into them or sample them. WRITE, READ and use as an IB buffer do not work on imports,
because they have no kernel mapping (EINVAL).

Limits of the identity map (without `oceansmmu=1`; with it, see *Version 3*), and what is still missing:
- The surface must be one physically contiguous range aligned to 4 KB, the SMMU's page size (patch 2081: xnu's pages are 16 KB, and the boot framebuffer starts at 0x90001000). Mapping such an import into a process maps the whole 16 KB pages around it, and the returned `addr` includes the offset. Today that covers the framebuffer
  surface (`sweet_surface_create_physical`), surfaces from the topaz GPU scanout pool (`gpuPool`) and
  contiguous IOBufferMemoryDescriptor surfaces. Anything else returns ENOTSUP: ordinary pageable
  surfaces CoreAnimation creates for CPU rendering, and wrapped task memory, which the task could unmap.
- Two imports of overlapping memory return EBUSY, because the identity map has one page-table entry per
  page and the first FREE would unmap the second import. For example, a process cannot import the
  framebuffer twice.
- **Design for CoreAnimation presentation.** (1) is done in version 3 (patches 2082-2084, see below; the
  window is 0x10000000-0x3fffffff, below DRAM, not L1 slots 2..3, which hold RAM), and SwapEnd waits for
  the surface's last SUBMIT2 itself. Original notes: (1) Give the SMMU code a VA allocator above the
  identity range: L1 slots 2..3, `ocean_gpu_smmu_map_pages(gva, pa[], n)`. Imports of scattered
  surfaces then get a contiguous GPU VA over their page list (`IOMemoryDescriptor::prepare` +
  `getPhysicalSegment` per page), and the import's `gpu_addr` becomes that VA. The ABI does not change,
  because `gpu_addr` is already opaque to userland. The same allocator also removes the overlap rule
  (refcounted pages). (2) Have IOSurface allocations from OceanMetal (`IOSurfaceCreate` with a
  `com.ocean.gpu` property) come from contiguous memory, as topaz's gpuPool does, so the window
  server's render targets can be imported and scanned out directly by AppleCLCD's direct-present path.
  (3) Presentation itself stays AppleCLCD's SwapEnd. The driver renders into the imported surface,
  WAITs (or later passes `seq` in the swap record so the framebuffer waits), and then SwapEnd shows it.

## Version 3 (patches 2082-2085): scattered surfaces, SUBMIT2, the surface fence

Version 3 is additive: every version 2 ioctl keeps its number, layout and behaviour, except that
`gpu_addr` of a surface import is no longer its physical address when the SMMU translates (it was
always documented as opaque).

### K1: scattered IOSurface imports (patch 2082, needs `oceansmmu=1`)

- **GPU VA window: 0x10000000-0x3fffffff** (L1 slot 0 of the 32-bit LPAE table, 768 MB). The phone's
  DRAM is 0x40000000-0xffffffff (`device-info/iomem.txt`, nothing above 4 GB), so the identity map of
  RAM can never collide with it; `ocean_gpu_smmu_map` refuses an identity range inside the window.
  It starts at 256 MB so a small bad pointer still faults. First fit over a sorted list of at most
  256 ranges (1024 since patch 2105), each followed by one unmapped 4 KB guard page.
- With translation on, **every** `OGPU_IMPORT_SURFACE` (scattered or contiguous) is mapped this way:
  the surface's descriptor is prepared (wired), its 4 KB physical pages are collected with
  `getPhysicalSegment`, mapped one by one at consecutive GPU addresses, and `gpu_addr` is the start of
  the range. `size` is the descriptor length rounded to 4 KB. The overlap rule (EBUSY) no longer
  applies to surfaces: the same surface can be imported twice and gets two ranges. Limit 64 MB per
  import (EFBIG); a segment that does not start on a 4 KB boundary is ENOTSUP. Wrapped task memory
  (`IOSurfaceWrapClient*`) stays ENOTSUP.
- `OGPU_IMPORT_FRAMEBUFFER` is unchanged (identity, EBUSY on overlap).
- Without `oceansmmu=1` (or if the SMMU did not turn on) a contiguous surface is imported at its
  physical address as before and a scattered one is **ENOTSUP**.
- FREE: the handle goes at once; the range is unmapped, the TLB invalidated (TLBIALL + TLBSYNC) and the
  VA given back only once the GPU retired every submit queued before the FREE (the deferred free of
  version 2).
- MAP of a surface import maps the surface through its own descriptor (scattered or not). SYNC works
  page by page on VA-mapped imports. SYNC skips memory xnu does not manage (the boot framebuffer has
  no cached alias; a SYNC on it would have panicked in `phystokv`).
- Log: `OCEAN GPU: client N imported IOSurface I: P pages in R physical runs (first PA) at GPU address
  GVA + SIZE as handle H`.

### OGPU_SUBMIT2 (13) and K5 cache maintenance (patch 2083)

`struct ogpu_submit2`: `handle`, `ndw`, `offset`, `timeout_ms` as in `ogpu_submit`; `seq` out;
`nres` (0..64) entries of `struct ogpu_res {handle, flags}` at the user pointer `res`; `flags` must be
0. `OGPU_RES_READ` (1): the GPU reads it, `OGPU_RES_WRITE` (2): the GPU writes it (both may be set).
Every handle must be a live buffer of the client and each entry needs a flag (EINVAL). The submit is
asynchronous (it returns `seq`; use WAIT).

Cache scheme (the simplest correct one): ordinary IOSurfaces are mapped write-back into their users
(`kIOMapDefaultCache`), so for every **imported surface** listed:
- before the IB is queued, READ only: clean the CPU caches over it to memory (CPU writes reach the GPU);
- before the IB is queued, WRITE: clean + invalidate, so no dirty CPU line can later be evicted over
  what the GPU writes;
- after the fence, a CPU reader with a cached mapping calls `OGPU_SYNC_INVAL` (after WAIT). The display
  does this itself in SwapEnd (K3 below), because its copy reads surfaces through their cached kernel
  mapping.

Allocated buffers and the framebuffer import get no maintenance in SUBMIT2 (their user mappings are
write-combined by default; `OGPU_SYNC` as before). A 4.4 MB screen surface costs about a millisecond
of cache maintenance per listing. SUBMIT and SUBMIT_ASYNC do no maintenance (as in version 2).
IOSurfaceLock / Unlock (traps 2/3) still do none.

### K3: the surface fence (patch 2084)

SUBMIT2 records its `seq` on every imported surface it lists (and separately when the GPU writes it).
`AppleCLCD::swap`, i.e. IOMobileFramebuffer SwapEnd (selector 5), waits for that submit on every
enabled layer's surface before the frame is recorded for the vsync copy, **100 ms at most**. Then, if
the GPU wrote the surface, it invalidates the CPU caches over it. The vsync copy itself only checks
(no wait). An aborted submit (hang / recovery) counts as finished. So a driver can SUBMIT2 a frame
into a surface and SwapEnd it at once, without WAIT. Surfaces never listed cost one load.

Log lines:
- `OCEAN GPU: swap: surface N waited for GPU submit S: done after U us (done D), CPU caches invalidated
  (the GPU wrote it)` for the first 8 waits.
- `OCEAN GPU: swap: surface N still in use by GPU submit S after 100 ms (done D), shown anyway (K times
  so far)` when the bound runs out (the first 16 times, then every 100th).

### The display's GPU copy (patch 2092, `oceanfbgpu=1`, needs `oceansmmu=1`)

Kernel only; nothing in the user API changes. On ocean the display has no MDP access, so every frame
used to reach the panel by CPU: SwapEnd waited for the frame's SUBMIT2 and invalidated the CPU caches
over the 4.4 MB surface (K3), and the next vsync tick (`sweetfb_hz`) memcpy'd 720x1520x4 into the
boot framebuffer. With `oceanfbgpu=1` a one-layer frame whose surface a SUBMIT2 wrote last (no
IOSurface write lock/unlock since) and which a client imported is copied by the GPU instead:
SwapEnd queues a 2D-engine blit (CP_BLIT, Mesa's fd5_blitter sequence after the M5 stream's restore
part) from the surface's GPU address to the framebuffer, right behind the frame's own submit on the
ring, and returns. No wait, no cache maintenance, no CPU copy; the frame is on the panel when the
blit's fence passes (a few ms after the frame finished, not at the next tick). Everything else
(several layers, CPU-drawn surfaces, a surface not imported, the console, power off) takes the CPU
path unchanged; a CPU copy first waits for a GPU copy queued before it, and a pending CPU frame is
dropped when a newer GPU frame was queued. The cache maintenance at SUBMIT2 (K5) stays: the kernel
cannot know whether the CPU wrote the surface (OceanMetal's replaceRegion: and CPU blits write it
without a lock), so skipping it would need a hint from user space.

At start, after the other self-tests, a 768x1520 IOSurface (3072-byte rows, CoreAnimation's) is
blitted into a 720x1520 buffer with a guard behind it; every pixel, the guard and the SMMU fault
counter are checked. Only a PASS turns the copy on; the kernel then keeps the framebuffer imported
(a client's `OGPU_IMPORT_FRAMEBUFFER` gets EBUSY). A copy aborted by a GPU hang turns it off again.

Log lines:
- `OCEAN FB: GPU copy self-test: IOSurface N (768x1520, 3072 bytes a row) import 0, target 0, copy 0
  (seq S, RBBM_STATUS 0x...) 720x1520 in G us on the GPU, Q us from queue to fence; 0 pixels wrong
  (first 0,0: 0), 0 guard words changed, 0 SMMU faults (FSR 0); a CPU copy of the same rows: C us: PASS`
  then `OCEAN FB: GPU copy on: GPU-drawn frames go into the framebuffer (0x90001000) by CP_BLIT right
  behind the frame; SwapEnd neither waits nor invalidates, no CPU copy`. On failure `: FAIL: the
  display keeps the CPU copy`; without the GPU or SMMU `OCEAN FB: GPU copy (oceanfbgpu=1) needs the
  GPU ready and oceansmmu=1: stays off`.
- Every `oceanfbstat=N` frames (default 300, 0 = off), per path, also without `oceanfbgpu`:
  `OCEAN FB: 300 frames by CPU copy: present latency avg A max B us (SwapEnd to copied at the vsync
  tick), copy avg C max D us on the CPU, SwapEnd avg E us (GPU wait + cache invalidate)` and
  `OCEAN FB: 300 frames by GPU copy: present latency avg A max B us (SwapEnd to the copy's fence),
  copy avg C max D us on the GPU, SwapEnd avg E us on the CPU (no wait, no cache maintenance, no CPU
  copy); CPU copy instead: a not drawn by the GPU, b geometry / not imported, c no free slot, d queue
  errors`.
- `OCEAN FB: GPU copy off after K copies: a copy was aborted (GPU hang / recovery); the display is
  back to the CPU copy`.

### Boot self-test (patch 2085, `oceangpu>=5` and `oceansmmu=1`)

After the API 2 self-test, an IOSurface made in the kernel like CoreAnimation's (1024x64 BGRA, 256 KB
of ordinary wired pages, cached) is filled with 0x5a5a5a5a and left dirty in the CPU caches, imported
(64 SMMU pages; every PTE is checked), and one SUBMIT2 listing it as written `CP_MEM_WRITE`s 4 words
across each of its 63 page boundaries through the GPU address. Then the SwapEnd wait, SYNC_INVAL, a
CPU read of all 65536 words, FREE and a check that no PTE is left. Expected:

`OCEAN GPU: import self-test: IOSurface I (256 KB, 64 pages in R physical runs) import 0 at GPU
0x10000000 + 0x40000 (VA window), 0 PTEs wrong; SUBMIT2 0 (seq S), swap wait 0 after U us, SYNC 0; 252 of
252 words across 63 page boundaries right, 0 wrong (first at word 0: 0), 0 other words changed; free
0, 0 PTEs left: PASS: scattered IOSurface import, cache maintenance and surface fence work`

`R` is the number of physically contiguous runs (more than 1 = really scattered; `, contiguous by
chance` is added when it is 1). The GPU address may be higher than 0x10000000 if something else holds
the start of the window.

## Version 5 (patch 2170): GPU-only hints

`OGPU_VERSION` answers 5. Two hints that a client sends only when it read 5 (a version 4 kernel
refuses the unknown flags with EINVAL); a version 4 client sends neither and sees no change.
Boot-arg `oceangpuonly=0` makes the kernel ignore both (full maintenance, as version 4). Why and
what it saves: docs/60fps-plan.md section 12.

- `OGPU_RES_GPU_ONLY` (4) in a `struct ogpu_res` (with READ and / or WRITE): the client says no CPU
  wrote the surface since this handle's last SUBMIT2 maintenance. The kernel leaves the clean (READ)
  or clean + invalidate (WRITE) out when it did that maintenance itself (any earlier SUBMIT2 listing
  of this handle, hinted or not, that was not skipped) and the surface's lock seed is still the one it
  read before it (every IOSurfaceUnlock that was not read-only bumps the seed). Otherwise the full
  maintenance runs, as without the hint. The K3 surface fence is recorded either way.
- `OGPU_SYNC_SWAP` (4) in `OGPU_SYNC`'s `op`, together with `OGPU_SYNC_INVAL` and nothing else: the
  invalidate is left out when the surface is a display swap surface (one `AppleCLCD::swap` has shown:
  every kernel reader of it waits for its GPU write and invalidates first, K3; the GPU copy needs no
  maintenance). Anything else is invalidated as before. The client's own CPU readers must invalidate
  before they read (OceanMetal: `res_cpu_view`).

Log lines: `OCEAN GPU: GPU-only hints (API 5, patch 2170) honoured (oceangpuonly=1): ...` at start;
the first 4 of each decision `OCEAN GPU: GPU-only hint (API 5): SUBMIT2 clean left out (cleaned
before, seed unchanged): handle H, K KB` / `SUBMIT2 cleaned in full (first listing of this handle, or
its seed changed)` / `OGPU_SYNC invalidate left to the swap path (a display swap surface)` /
`OGPU_SYNC invalidate done (not a display swap surface yet)`; then every 4096 hinted entries
`OCEAN GPU: GPU-only hints so far: SUBMIT2 N hinted entries, S cleans left out (M MB), C cleaned
(first listing F, seed changed G); OGPU_SYNC_SWAP D invalidates left to the swap path (M MB), R done
(not a swap surface)`.

## Kernel log lines

- At start: `OCEAN GPU: M4: /dev/oceangpu (major N), API 2: up to 8 clients (root or com.ocean.gpu),
  mapping, async submits and fence waits, imports; GPU addresses are ...`
- Kernel self-test after the M4 one, on every boot with oceangpu>=5: `OCEAN GPU: API 2 self-test: 4
  async submits (seq a..b) queued in X us (0); wait on the last: 0 result 0 done b after Y us;
  zero-timeout wait on the first: result 0; wait on ... (never queued): 22; words 0xa5c0 0xa5c1 0xa5c2
  0xa5c3: async submits and fence waits work` and `OCEAN GPU: API 2 self-test: framebuffer import 0
  (...), a second import 16 (EBUSY expected), free 0: framebuffer import works`.
- Access at start: `OCEAN GPU: /dev/oceangpu allowlist off (oceangpuallow=0): root and com.ocean.gpu
  only`, or `OCEAN GPU: /dev/oceangpu allowlist on (oceangpuallow=1): platform binaries signed as
  com.apple.backboardd, mtl-probe, ogpu-test, ogpu-api2, ogpu-pipe` (with `=3`, `; the four test
  clients also when not platform binaries`).
- Every open: `OCEAN GPU: /dev/oceangpu client N opened by pid P (NAME, uid U): allowed: WHY; K of 8
  clients open`. WHY is `root`, `entitlement com.ocean.gpu`, or `allowlist (oceangpuallow=1):
  identifier com.apple.backboardd, platform binary` (a test client from the dev payload with `=3`:
  `test client, NOT a platform binary (oceangpuallow&2)`). backboardd opening the GPU proves the
  allowlist: `client 1 opened by pid P (backboardd, uid 501): allowed: allowlist (oceangpuallow=1):
  identifier com.apple.backboardd, platform binary`.
- Refused opens, the first 32: `OCEAN GPU: /dev/oceangpu open by pid P (NAME, uid U) refused (EPERM):
  WHY`. WHY is one of `not root, no com.ocean.gpu entitlement, identifier X, allowlist off
  (oceangpuallow=0)`, `... identifier X not in the allowlist`, `... not signed`, `identifier X in
  the allowlist but not a platform binary (not on the root filesystem)`, or `... its signature is no
  longer valid (CS_VALID clear)`. For EBUSY: `refused (EBUSY): minor M taken (all 8 clients open, or
  a racing open: retry); access itself was allowed: WHY`. After the 32nd: `32 refused opens, not
  logging more`.
- Imports: `OCEAN GPU: client N imported the framebuffer 0: PA + size as handle H`.
- Hangs: as before (`M4 submit S (IB ..., N dwords) timed out after T ms: fence F (K submits in
  flight)`, the hang decode, recovery).
- `IRQ submit S: fence ... signalled by the CACHE_FLUSH_TS interrupt` stays for synchronous submits
  (the first 8, or all of them with oceanirq=3).

## Test on the phone

Build with `tools/oceangpu/build.sh`, which writes build/oceangpu/ogpu-api2. Copy it to the phone and run
it as root once /dev/oceangpu exists. The expected console output ends with `ogpu-api2: PASS:
/dev/oceangpu API 2 works`, with an `ok:` line for each step 1-7. The kernel log shows `client 2 (pid
P) closed: 3 buffers freed, 0 submits` (from step 7, the third open), then `client 0 ... 0 buffers freed,
2 submits` when the test exits. Client 1 has nothing left at close and logs `0 buffers freed, 0
submits`. Every open first logs `client N opened by pid P (ogpu-api2, uid 0): allowed: root`.

To test the allowlist without root, boot with `oceangpuallow=3`. Then run ogpu-api2 from the dev payload
as `mobile`, for example as a launchd job with `UserName` `mobile`. The opens log `allowed: allowlist
(oceangpuallow=3): identifier ogpu-api2, test client, NOT a platform binary (oceangpuallow&2)`. With
`oceangpuallow=1`, the same run is refused: `identifier ogpu-api2 in the allowlist but not a platform
binary`. With 0 it is refused with `allowlist off`.
Killing a client while it holds buffers gives the same close line.
