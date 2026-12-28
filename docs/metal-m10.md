# M10 (driver side): mapped memory and asynchronous command buffers in OceanMetal

Status 2026-12-27: implemented in `tools/oceanmetal`, builds, passes `check.sh` offline (including the new
host check of the scheduler). **Not run on the phone.** Builds on docs/gpu-uapi.md (kernel API 2:
`OGPU_MAP`, `OGPU_SYNC`, `OGPU_SUBMIT_ASYNC`, `OGPU_WAIT`, `OGPU_IMPORT`, `OGPU_VERSION`),
docs/metal-m6.md, docs/metal-m8.md and docs/metal-ca-compositing.md. Before M10 every commit copied
every live buffer in, submitted, blocked until the GPU finished and copied the render targets back.
After M10:

- the CPU and the GPU share the memory of buffers and textures (no per-commit copies);
- `commit` queues the GPU work and returns, and a completion thread retires command buffers in order;
- only the resources a command buffer references are synced, and only when they need it.

The old path stays. It is used with API 1 kernels (`OGPU_VERSION` answers ENOTTY), when the IB ring or
the completion thread cannot be created, and in legacy mode (`-[OceanMTLDevice oceanSetLegacyCommits:YES]`,
which mtl-probe uses for the comparison).

## Files
| file | what |
|---|---|
| `m10core.[ch]` | no Objective-C, no ioctls: `om_sched` (the in-order queue of committed command buffers and its rules), `om_ibring` (IB space of in-flight submits), the `OGPU_SUBMIT2` resource list and the `commitAndWaitUntilSubmitted` rule |
| `m10-host.c` | host check: drives m10core against a mock kernel (in-order GPU, wrapping fences, injected submit errors and hangs) and checks the ordering rules; built and run by `check.sh` |
| `cmdbuf.c` | rewritten commit: segments, the `om_sched` callbacks (submit, wait, post-GPU sync, CPU steps, retire), the completion thread, the synchronous fallback |
| `objects.c` | `res_backing` (mapped GPU memory or shadow), cache-aware `res_flush` / `res_invalidate`, the clear-colour shader slots, `om_cb_use_buffer`, the IB ring and slot buffers at open, the private `oceanSetLegacyCommits:` / `oceanAsyncCommits` |
| `render.c` | registers every buffer an M8 draw reads (`om_cb_use_buffer`), makes the code heap and arenas write-combined, reuses arenas from a pool |
| `surface.c` | `newTextureWithDescriptor:` gets mapped memory |
| `mtl-probe.c`, `mtl-probe-m8.c` | the M10 timing tests |

## 1. Memory

`res_backing` (objects.c) gives a new buffer or texture its memory. With API 2 (and not legacy mode) it is
an `OGPU_ALLOC` mapped into the process with `OGPU_MAP`; `-contents`, `replaceRegion:`, `getBytes:`, the
CPU blits and the M8 emitter use that mapping directly (`r->cpu`, `r->mapped`). The mapping lives until
`OGPU_FREE` at dealloc, and the kernel keeps the memory until the GPU retired every submit queued before
the free.

| resource | mapping | before GPU work that reads it | after GPU work that writes it |
|---|---|---|---|
| buffer, `MTLResourceCPUCacheModeWriteCombined` (M8 code heap, M8 arenas) | write-combined | nothing (the submit ioctl orders the writes) | not listed (the GPU does not write buffers in this driver) |
| buffer, default cache mode | write-back | `OGPU_SYNC` clean, whenever referenced (`-contents` writes are not tracked) | - |
| texture (`newTextureWithDescriptor:`, NoCopy) | write-back | clean if the CPU changed it (`dirty`: replaceRegion, CPU blits, mipmaps) | `OGPU_SYNC` invalidate |
| IOSurface texture | import (unchanged, surface.c) | clean (re-read on the first range of each commit); API 3: the kernel's, through the `OGPU_SUBMIT2` list | invalidate |
| IOSurface the kernel cannot import, any API 1 resource, resources made before the GPU was open or in legacy mode | shadow + GPU copy | `OGPU_WRITE` | `OGPU_READ` |

Textures are cached because the CPU reads them (`getBytes:`, the CPU blits, mipmap generation);
reading write-combined memory is uncached and slow. Buffers default to cached as Metal's
`MTLCPUCacheModeDefaultCache` says; buffers the CPU only writes should be created write-combined, as
render.c now does for its own.

Texture views keep pointing into the parent's mapping (`om_root`). The mapping is made at creation only:
a resource created before the GPU was open keeps its shadow (its `contents` pointer must not move).

### Only what the command buffer references

The per-commit upload of every live buffer (`g_live`) is gone. A command buffer's resource list
(`cb_use`, now 64 entries) holds its render targets (written), sampled textures, and, new in M10, every
buffer an M8 draw reads: bound vertex / fragment buffers, the index buffer, the shader code heap chunks
and the `set*Bytes` arenas (`om_cb_use_buffer` in render.c, next to the existing `m_keep`).
Write-combined mapped buffers are not listed at all (`cb_use_read`): nothing to do for them, and render.c
keeps them alive. Before each GPU range the listed resources that need it are cleaned / copied in, after
the GPU work the written ones are invalidated / copied back. Nothing outside the list is touched.

### Clear colours

The M6 clear draws the M5 triangle with a fragment shader whose immediates are the colour, and the
command stream embeds that shader's GPU address at encode time. The old code kept 16 per-command-buffer
copies at fixed offsets of the shared ring buffer, which concurrent submits would overwrite. Now each
colour has a slot of a 64 KB buffer (256 slots, 256 bytes apart), keyed by the colour words and pinned by
every live command buffer that uses it (unpinned at dealloc, after the GPU finished). Only an unpinned
slot is rewritten for a new colour.

## 2. Asynchronous command buffers

At `commit` the command buffer's steps become segments: GPU ranges of its IB, separated by CPU steps
(blit.c's copies, fill, mipmaps). It is retained and appended to one device-wide `om_sched` queue
(m10core.c). Under one lock, every segment that may start is started:

1. **Command buffers start in commit order.** None starts a segment before every segment of the one
   committed before it has started. The queue is device-wide, which is stricter than Metal's per-queue
   order and keeps the single kernel ring in order too.
2. **A GPU range starts at once.** It is copied into the IB ring (`g_ib`, 1 MB write-combined, or smaller
   when memory is fragmented) and queued with `OGPU_SUBMIT_ASYNC`; the GPU runs submits in order, so no
   wait is needed. Ring space is reused only after the submit that used it retired, so a full ring makes
   `commit` wait for the oldest submit.
3. **A CPU step starts only when its command buffer is the oldest unfinished one** (every earlier
   command buffer has retired: its GPU work is done and invalidated / copied back) **and its own earlier
   GPU work has finished**. That work is invalidated / copied back first. Until then the queue stops at
   the step, so the command buffer's later GPU ranges and every later command buffer wait behind it.
   Blits therefore see everything the GPU wrote before them, and the GPU sees everything they wrote.
4. **Copied resources.** When a command buffer's GPU work writes a resource that is copied rather than
   shared (a shadow, or an IOSurface the kernel could not import), later command buffers that reference
   that resource do not start until it retired, so that their copy-in cannot overwrite what the GPU is
   writing into the copy, and the copy-back happens first. Shared memory needs no such rule: the GPU's
   own order covers it.
5. **Failures.** A submit error, or a fence the kernel reports `ABORTED` (hang, timeout, recovery), fails
   the command buffer: its remaining segments are skipped, it still retires in order, with status Error
   and `MTLCommandBufferErrorDomain` code 2 (Timeout) for aborts and timeouts, else 1. A command buffer
   that already failed while encoding goes through the queue the same way.

The completion thread (one pthread per process, started at the first asynchronous commit) loops: it
waits with `OGPU_WAIT` (1 s steps, sleeping on the kernel's fence interrupt) on the oldest unfinished
command buffer's fence (its latest submit, or, if it has no GPU work of its own, the last submit before
it). Then it retires every finished command buffer in order (post-GPU sync, busy counts, status Completed
or Error, `GPUEndTime`), starts whatever became startable (CPU steps, later ranges, later command
buffers), and outside the lock decrements the IOSurface use counts, wakes waiters and dispatches the
completed handlers. With nothing queued it sleeps on a semaphore that `commit` signals.

- `waitUntilCompleted`: `OGPU_WAIT` on the command buffer's fence (once all its segments started), then
  waits for its retirement (a dispatch group the completion thread leaves).
- `waitUntilScheduled`: until every segment started.
- `commitAndWaitUntilSubmitted` (YES): on API 3 once queued, else after completion; the rule is in
  *API 3: OGPU_SUBMIT2* below.
- Scheduled handlers are dispatched when every segment started, completed handlers at retirement, both
  to the queue's completion queue (or the driver's serial queue). They never run on the committing thread;
  on a serial queue the scheduled ones run first.
- Times: `kernelStartTime` commit, `kernelEndTime` = `GPUStartTime` the first submit, `GPUEndTime`
  retirement.
- Switching to the synchronous path (legacy mode) first waits until the asynchronous queue is empty, so
  order holds across the switch.

`m10-host.c` checks these rules offline: thousands of random rounds of command buffers (any mix of GPU
ranges, empty ranges and CPU steps, encode failures, injected submit errors and hangs that abort every
queued submit, fences starting just below 2^32) are committed interleaved with completion-thread
iterations and GPU progress. It checks the start order, that CPU steps run only after all earlier GPU work
finished, every earlier command buffer retired and the post-GPU sync ran, retirement order and the
`failed` flag, the absence of livelock, and that the IB ring never hands out bytes an unfinished submit
uses. Mutating the ordering rules in m10core.c makes it fail.

### API 3: OGPU_SUBMIT2

With `OGPU_VERSION` 3 (patches 2082-2085, docs/gpu-uapi.md) every GPU range of a command buffer goes out
with `OGPU_SUBMIT2` instead of `OGPU_SUBMIT_ASYNC` (cmdbuf.c `s_submit`). Its resource list
(`om_reslist_build`, m10core.c) holds every **imported** resource of the command buffer's list (`cb_use`:
IOSurface textures whose `OGPU_IMPORT` worked), each handle once (a view and its parent share one; the
flags are ORed): `OGPU_RES_READ` always, `OGPU_RES_WRITE` too when the GPU writes it (render targets;
they may also be read through the load action or blending). Allocated buffers and copied surfaces are
not listed: the kernel does nothing for them, and `OGPU_SYNC` / `OGPU_WRITE` stay the driver's. Each
range of a command buffer lists all of its imports again, because a CPU step between two ranges may
have written one.

- **Cache maintenance.** The kernel cleans a listed surface (read) or cleans and invalidates it
  (written) before the IB runs, so the driver's own `OGPU_SYNC_CLEAN` of imported surfaces before GPU
  work is gone on this path. The `OGPU_SYNC_INVAL` after the fence stays (`post_targets`): the kernel
  invalidates only before the GPU work and in SwapEnd for the display's copy, and a CPU reader of the
  surface (`getBytes:`, a CPU blit, the IOSurface's own mapping after `waitUntilCompleted`, ca-swap's
  read-back) may otherwise see lines fetched while the GPU was writing.
- **Surface fence.** The kernel records the submit on every listed surface, and SwapEnd waits for it
  (100 ms at most) before the display copies the surface.
- **Limits.** `OGPU_MAXRES` is 64, and a command buffer lists at most 64 resources (`CB_MAXTARGETS`,
  `_Static_assert`ed), so its imports always fit one submit. Should either limit change,
  `om_reslist_build` returns -1 and the command buffer fails with a clear reason: one IB cannot be split
  by resource.
- **Fallbacks.** API 2 kernels, legacy mode and the synchronous path keep `SUBMIT_ASYNC` / `SUBMIT` with
  the driver's own cache maintenance. A kernel that answers 3 but `ENOTTY` to `OGPU_SUBMIT2` switches the
  process to `SUBMIT_ASYNC` (the imports of that range are cleaned by the driver first). The commit log
  line says `SUBMIT2 x` when every range of the command buffer went through it.

**`commitAndWaitUntilSubmitted`** returns once every segment of the command buffer is queued (Scheduled)
when all of these hold (`om_submit_return_early`), else after completion as before:
1. API 3 and the asynchronous path;
2. every GPU range of the command buffer went out with `OGPU_SUBMIT2` (none fell back to `SUBMIT_ASYNC`,
   which arms no fence);
3. the command buffer has not failed;
4. every IOSurface its GPU work writes is imported. A copied surface reaches its IOSurface only at
   retirement (`OGPU_READ`), so the display must not see it before.

The display path calls it before SwapEnd, and SwapEnd now waits for the GPU itself, so with the rule the
render thread no longer sits out the GPU time. Status, completed handlers and the IOSurface use counts
(CoreAnimation's buffer reuse test) still follow completion. A command buffer whose GPU work is still
behind an earlier command buffer's CPU step returns only once that step ran and its ranges were queued.

`m10-host.c` runs most rounds as API 3: every submit's list must pass the kernel's checks (handles once,
known imports only, READ always, WRITE exactly for written ones, every import present), the mock arms
the listed surfaces' fences, and whenever the rule lets a command buffer return at Scheduled, a SwapEnd of
each surface it wrote must find a fence at or after its last submit. API 2 rounds must never return
early. It also checks the 64 / 65 boundary of `OGPU_MAXRES` and the rule's cases.

### Imported surfaces: nothing written past the last row

docs/ca-swap-test.md raised the risk that the GPU resolves whole tiles past the last row of a surface
with no spare rows (backboardd's 720x1520 surfaces are exactly 4,669,440 bytes, 1140 pages, and the
kernel maps an unmapped 4 KB guard page right after each VA range, so such a write would fault). What
OceanMetal's two emitters (om_pm4.h for the M5/M6 draws and clears, tools/metalsh/ocean_a5xx_emit.c for
M8) program:
- sysmem **BYPASS** rendering: `CP_SET_RENDER_MODE` BYPASS, `RB_CNTL` BYPASS, `GRAS_SC_BIN_CNTL` 0,
  `VISIBILITY_OVERRIDE`. There are no GMEM bins and no resolve blit (no `RB_BLIT_CNTL` / BLIT event is
  emitted): the RB writes covered pixels straight to `RB_MRT[0]` through the CCU, and
  `PC_CCU_FLUSH_COLOR_TS` writes back the dirty lines;
- `GRAS_SC_WINDOW_SCISSOR` and `RB_RESOLVE_CNTL_1/2` = (0,0)-(w-1,h-1) of the render target, the
  screen scissor (MTLScissorRect) and the viewport scissor clamped inside it, so no pixel outside the
  render target is generated;
- a linear colour target whose pitch is the surface's `bytesPerRow` (a multiple of 64, `rt_ok`) and whose
  base is 64-byte aligned, so every 64-byte line the CCU writes lies inside one row; no depth, stencil,
  LRZ or flag (UBWC) buffer is bound.

So the last byte the GPU can write is that of row h-1, inside the surface. The whole-tile resolve (and
SweetSurface's 64 spare rows for gpu=1 surfaces) belongs to GMEM rendering, which this driver does not
use. To keep that true if a texture's size and the surface ever disagree, surface.c imports a surface only
if the plane's GPU footprint, `(h - 1) * pitch + align64(w * bpp)` from the plane offset, fits the import;
otherwise the texture takes the copy path (a GPU buffer padded to a multiple of 32 rows). Unverified on
the hardware: whether the CCU in bypass mode writes back partial lines with byte masks (assumed, as Mesa
relies on for linear sysmem targets); sampling reads use clamp / wrap inside the image and the same
per-row lines. A GMEM (binning) path, if one is ever added, must clip its resolves to the surface or
render into padded memory.

## 3. Test on the phone

Same as M6/M8/M9 (`mtl-probe` as root once `/dev/oceangpu` exists). The existing tests wait for their
command buffers, so they keep their lines and PASS conditions. New (`--no-m10` skips them):

```
mtl-probe: M10 clear legacy sync: 200 commits in T ms: N commits/s, F ms per frame: ok
mtl-probe: M10 clear M10 sync: 200 commits in T ms: N commits/s, F ms per frame: ok
mtl-probe: M10 clear M10 async: 200 commits in T ms: N commits/s, F ms per frame: ok
mtl-probe: M10 clear timing PASS
...
mtl-probe: M8 PASS
mtl-probe: M10 grad legacy sync: 200 commits in T ms: N commits/s, F ms per frame: ok
mtl-probe: M10 grad M10 sync: 200 commits in T ms: N commits/s, F ms per frame: ok
mtl-probe: M10 grad M10 async: 200 commits in T ms: N commits/s, F ms per frame: ok
mtl-probe: M10 grad timing PASS
```

"clear" is 200 command buffers each clearing the 256x256 BGRA8 target (two alternating colours; the last
one must cover every pixel). "grad" is 200 command buffers each drawing the M8 gradient triangle with
loadAction Load (the image must equal the M7 reference, or without it be the same in every mode).
"legacy sync" is the M6-M9 path (shadow copies, `OGPU_SUBMIT` inside `commit`), "M10 sync" the new path
with `waitUntilCompleted` after every commit, "M10 async" commits all 200 and waits for the last. The
asynchronous modes print `skipped` on an API 1 kernel. Expected: legacy slowest (a blocking submit and a
256 KB read-back per clear commit); M10 sync saves the copies; M10 async also overlaps encoding with GPU work, so its ms per
frame approaches the GPU time of one frame. The kernel log shows nothing new (no per-commit
`OGPU_WRITE`/`READ` of resources); the bundle's open line now ends with `API 2: asynchronous submits, IB
ring 1024 KB mapped, resources mapped into the process`.

## Gaps
- `OGPU_SUBMIT2` (API 3) is not run on the phone yet. The `OGPU_SYNC_INVAL` of every written import at
  retirement costs about a millisecond per 4.4 MB surface on the completion thread even when no CPU reads
  it; tracking CPU readers (or making `getBytes:` invalidate lazily) would save that.
- Not run on the hardware: the cache maintenance choices, the write-combined IB ring and slot buffer,
  the 256-byte clear-shader slots (M5 used 4 KB pages; the M8 heap already packs code 64-byte aligned)
  and the timing numbers are all unverified.
- Default-cache buffers are cleaned on every range that references them (one `OGPU_SYNC` each); a
  write-combined default for buffers, or dirty tracking via `didModifyRange:`, would save that.
- The GPU never writes buffers here (no compute, blits run on the CPU), so buffers are never invalidated.
  GPU blits or compute will need cached buffers listed as written.
- One device-wide order: independent queues cannot overtake each other. CPU blits stall the queue until
  the GPU drained; a GPU blit path would remove most of those stalls.
- `MTLFence` is still a no-op. `MTLEvent` / `MTLSharedEvent` (signal at completion, CPU-side waits
  that hold the commit) and `presentDrawable:` (present at completion) are in events.c / drawable.c,
  see docs/metal-cametallayer.md.
- Waiters (and the completion thread) depend on the kernel ending every submit: a GPU that hangs is
  only noticed when the kernel reports `ABORTED` (its per-submit timeout, 2 s here).
- Scheduled handlers on a concurrent completion queue may overtake the completed handlers (Metal does not
  promise more either).
