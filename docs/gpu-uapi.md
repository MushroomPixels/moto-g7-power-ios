# /dev/oceangpu user API (version 2)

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

- `/dev/oceangpu` is `0666 root:wheel`. Open needs root (`kauth_cred_issuser`) **or** the boolean
  entitlement `com.ocean.gpu` (`IOCurrentTaskHasEntitlement`). Nobody else is let in (EPERM).
  The entitlement check costs one call, so it is there now. Whether this port's AMFI passes ldid-signed
  entitlements through has not been tested; root always works.
- Up to 8 opens at the same time. Each open is a client that owns the buffers it allocates or imports.
  Another client's handle gets EINVAL from every ioctl. A 9th open, or a second open that races another
  open for the same free minor, fails with EBUSY. Retry it.
- At close, including a crash or kill, every buffer the client still owns is freed as `OGPU_FREE` frees
  it. The kernel logs `OCEAN GPU: /dev/oceangpu client N (pid P) closed: B buffers freed, S submits; Z
  freed buffers wait for the GPU`.
- **No isolation on the GPU.** All clients share one SMMU context bank, which is an identity map of
  every live buffer. A command buffer can read and write any client's buffers, and the import ranges
  too. Only trusted clients should get access, which today means root and the entitlement.
- Lifetime: a freed buffer's handle and process mapping disappear at once. Its memory and SMMU mapping
  are released only after the GPU has retired every submit queued before the free, so a submit still in
  flight cannot fault or scribble on reused memory. Freed buffers are reaped at the start of every ioctl.
  If the GPU is marked hung (no recovery), they are never released, because the hung GPU may still
  write to them.
- Limits: 256 buffers in total, 32 MB per buffer, 128 MB in total (allocated buffers plus freed ones
  the GPU may still use). Allocations are physically contiguous (`kmem_alloc_contig`) and can fail
  with ENOMEM long before the limit when memory is fragmented.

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
| 12 | `OGPU_VERSION` | `uint32_t` (out) | **new**: 2. Version 1 kernels answer ENOTTY |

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
  `done`. `ABORTED` maps to `MTLCommandBufferStatusError` with `MTLCommandBufferErrorTimeout` or
  `PageFault`; the reason is in the kernel log.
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

Limits of the identity map, and what is still missing:
- The surface must be one physically contiguous range aligned to 4 KB, the SMMU's page size (patch 2081: xnu's pages are 16 KB, and the boot framebuffer starts at 0x90001000). Mapping such an import into a process maps the whole 16 KB pages around it, and the returned `addr` includes the offset. Today that covers the framebuffer
  surface (`sweet_surface_create_physical`), surfaces from the topaz GPU scanout pool (`gpuPool`) and
  contiguous IOBufferMemoryDescriptor surfaces. Anything else returns ENOTSUP: ordinary pageable
  surfaces CoreAnimation creates for CPU rendering, and wrapped task memory, which the task could unmap.
- Two imports of overlapping memory return EBUSY, because the identity map has one page-table entry per
  page and the first FREE would unmap the second import. For example, a process cannot import the
  framebuffer twice.
- **Design for CoreAnimation presentation (next step).** (1) Give the SMMU code a VA allocator above the
  identity range: L1 slots 2..3, `ocean_gpu_smmu_map_pages(gva, pa[], n)`. Imports of scattered
  surfaces then get a contiguous GPU VA over their page list (`IOMemoryDescriptor::prepare` +
  `getPhysicalSegment` per page), and the import's `gpu_addr` becomes that VA. The ABI does not change,
  because `gpu_addr` is already opaque to userland. The same allocator also removes the overlap rule
  (refcounted pages). (2) Have IOSurface allocations from OceanMetal (`IOSurfaceCreate` with a
  `com.ocean.gpu` property) come from contiguous memory, as topaz's gpuPool does, so the window
  server's render targets can be imported and scanned out directly by AppleCLCD's direct-present path.
  (3) Presentation itself stays AppleCLCD's SwapEnd. The driver renders into the imported surface,
  WAITs (or later passes `seq` in the swap record so the framebuffer waits), and then SwapEnd shows it.

## Kernel log lines

- At start: `OCEAN GPU: M4: /dev/oceangpu (major N), API 2: up to 8 clients (root or com.ocean.gpu),
  mapping, async submits and fence waits, imports; GPU addresses are ...`
- Kernel self-test after the M4 one, on every boot with oceangpu>=5: `OCEAN GPU: API 2 self-test: 4
  async submits (seq a..b) queued in X us (0); wait on the last: 0 result 0 done b after Y us;
  zero-timeout wait on the first: result 0; wait on ... (never queued): 22; words 0xa5c0 0xa5c1 0xa5c2
  0xa5c3: async submits and fence waits work` and `OCEAN GPU: API 2 self-test: framebuffer import 0
  (...), a second import 16 (EBUSY expected), free 0: framebuffer import works`.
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
2 submits` when the test exits. Client 1 has nothing left at close and logs nothing.
Killing a client while it holds buffers gives the same close line.
