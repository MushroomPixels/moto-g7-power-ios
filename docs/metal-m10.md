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
| `m10core.[ch]` | no Objective-C, no ioctls: `om_sched` (the in-order queue of committed command buffers and its rules), `om_ibring` (IB space of in-flight submits), the `OGPU_SUBMIT2` resource list (and its split beyond 64 imports), the `commitAndWaitUntilSubmitted` rule, the growable stream's chunk cutting and draw placement |
| `m10-host.c` | host check: drives m10core against a mock kernel (in-order GPU, wrapping fences, injected submit errors and hangs, a GPU that stops or stays hung) and checks the ordering rules, the failure kinds, the watchdog and the device-lost state; built and run by `check.sh` |
| `cmdbuf.c` | rewritten commit: segments, the `om_sched` callbacks (submit, wait, post-GPU sync, CPU steps, retire), the completion thread, the synchronous fallback |
| `objects.c` | `res_backing` (mapped GPU memory or shadow), cache-aware `res_flush` / `res_invalidate`, the clear-colour shader slots, `om_cb_use_buffer`, the IB ring and slot buffers at open, the private `oceanSetLegacyCommits:` / `oceanAsyncCommits` |
| `render.c` | registers every buffer an M8 draw reads (`om_cb_use_buffer`), makes the code heap and arenas write-combined, reuses arenas from a pool |
| `surface.c` | `newTextureWithDescriptor:` gets mapped memory |
| `mtl-probe.c`, `mtl-probe-m8.c` | the M10 timing tests |
| `omlife.[ch]`, `life.c` | section 5: the IOSurface import cache, the process's handle / byte usage, memory warnings, `OCEANMETAL_TEST_HANG_AT` |
| `cs-host.c` | host check of the growable command streams (section 2, *Growable command streams*): 500+-draw frames in chunks, run by a mock GPU; built and run by `check.sh` |
| `life-host.c`, `mtl-probe-soak.c` | section 5.5: 100000 frames against a mock kernel with its limits (`check.sh`), `mtl-probe --soak N` on the phone |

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
   and an `MTLCommandBufferErrorDomain` error (codes in section 4, *Robustness*). A command buffer that
   already failed while encoding goes through the queue the same way.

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
- **Limits.** `OGPU_MAXRES` is 64. A command buffer lists up to 512 resources that need sync
  (`CB_MAXTARGETS`; textures and buffers in write-combined GPU memory are only retained, without a
  limit). When more than 64 distinct imports are used, `om_reslist_split` (m10core.c) lists the written
  ones first (they need the kernel's clean + invalidate and the surface fence), then read ones in order
  up to 64; the read imports left out are cleaned by the driver before the submit (`OGPU_SYNC_CLEAN`, as
  on API 2, `res_unlisted` in `om_perf.h`). Should more than 64 written imports ever be left out, the
  command buffer still runs but `-commitAndWaitUntilSubmitted` waits for completion (`c->unfenced`).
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

### Growable command streams (2026-12-28)

Boot 115: on busy screens (Control Center, Notification Center, Settings, the keyboard) every frame
failed with `draw: command buffer full (561 dwords)` and those screens stayed black: 75 draws of a
frame whose passes rarely continue need ~50000 dwords, and the stream was one 192 KB buffer
(`IB_MAX_DW`, 49152 dwords). Now the stream is a list of chunks (`struct om_chunk`, m10core.h):

- The command buffer writes into its last chunk (`c->dw`, `c->s`); positions count over the whole
  stream (`cb_dw_pos`), the full chunks are `c->chunks` with their base and length.
- A full chunk ends after a complete draw and the command buffer takes another (`cb_stream_chain`):
  a big one (768 KB, `IB_BIG_DW`, GPU memory; at most 4 exist, 2 pooled), else one of 192 KB (GPU, or
  malloc'ed and copied into the IB ring). Up to 64 chunks (`CB_MAXCHUNKS`, 12+ MB); past that the
  command buffer fails cleanly. After a command buffer longer than 192 KB, the next 8 start with a big
  chunk, so a run of busy frames needs no second chunk.
- An M8 draw (render.c) goes where `om_place_draw` says: over the previous draw's fini when it
  continues the pass, else after it. If the emitter runs out of room in a chunk that holds earlier work
  (`om_place_retry`), the previous draw's fini is written back (`om_m8_write_fini`: a continued draw
  overwrote it), a new chunk starts and the draw is emitted again there, complete (restore, sysmem
  prep, program packets): the pass continues in the next chunk, and the draws after it continue from
  there as usual. `om_cb_stream`'s epoch changes with every new chunk, so no draw continues across a
  chunk end. M5 / M6 draws and clears (`cb_emit`), compute dispatches (`om_cb_append`) and the hang test
  do the same with `cb_stream_room`.
- `build_segs` cuts the GPU ranges between CPU steps at chunk ends (`om_stream_cut`); each range is
  submitted from its chunk (`om_stream_find`, `cb_chunk_of`: referenced, or copied when malloc'ed), in
  order, with the command buffer's full resource list, so a second chunk is one more `OGPU_SUBMIT2` in
  the same command buffer, exactly like a range after a CPU step. The synchronous path submits a range
  longer than its 192 KB ring space straight from its (GPU) chunk.

Cost: nothing for a command buffer that fits 192 KB (the common case: the same single submit, one
chunk). A command buffer that needs a second chunk pays one more submit: the ioctl and the kernel's
clean + invalidate of the listed imports again (~1 ms for the 4.4 MB render target), and one complete
draw (~650 dwords instead of ~280) where the pass is broken. Busy frames that follow start with a big
chunk and pay neither until a frame exceeds 768 KB (~1100 non-continued draws). Memory: up to 4 more
GPU buffers (3 MB, a handle each) while busy frames are in flight. Imports beyond 64 cost one
`OGPU_SYNC` ioctl each per range (the kernel would have done the same cleaning). `cs-host.c`
(check.sh) measures it on its frames: 80-draw frames +0.03 submits per frame, 500-draw frames (245
textures) +0.86, 1500-draw frames +3.2, at most 0.11% more dwords; with 100 KB chunks 600-draw frames
take 13 chunks and stay correct.

Tests: `cs-host.c` records CoreAnimation-like frames of 80, 500 and 1500 draws over 200+ imported
textures (views, cached buffers, imported and copied render targets, lazy clears, M5 draws, pipeline
changes, large push-constant blocks, blits between passes) the way cmdbuf.c / render.c do, with
m10core.c's placement, cutting and list functions and a mock emitter that fails mid-draw when its room
runs out, and runs the submits on a mock GPU: every range starts with a complete draw and ends with a
fini, a draw continues only a draw of its own pass in the same range, every dword is a packet, the
draws run once each in encode order with the CPU steps between the right ones, and every SUBMIT2 list
passes the kernel's checks with every written import listed. Breaking `om_place_retry`,
`om_stream_cut`, the continuation rule or the written-first order makes it fail. `m10-host.c` checks
`om_reslist_split` on its own. `mtl-probe`'s CA frame test "300 draws" (on the phone) draws 300 image
layers over 80 IOSurface textures, as one pass without continuation (~210000 dwords) and as 60 passes,
and checks the pixels; it prints the chunks added, the submits and the driver-cleaned imports.

### Per-commit costs

- A command buffer's stream (`IB_MAX_DW`, 192 KB) comes from a pool of 8 (`cb_stream`, cmdbuf.c) and goes
  back at dealloc; it grows by chunks when full (above). Before, each command buffer malloc'ed it: on iOS an allocation that size is a fresh
  mapping, so every frame paid the `vm_allocate` / `vm_deallocate` and a zero-fill fault per page touched.
- The segment list of a command buffer with at most one CPU step lives in the command buffer
  (`seg_inline`): no malloc per commit for render-only command buffers.
- The M8 draws write straight into that stream (render.c), so the per-encoder 96 KB draw buffer and 32 KB
  relocation table are gone, and continued render passes make a 50-draw frame's stream 55 KB instead of
  148 KB: that is what the commit copies into the IB ring (docs/metal-m8.md).
- Not changed: the `OGPU_SYNC` clean of each cached (default cache mode) buffer a command buffer uses, and
  with SUBMIT2 the kernel's clean + invalidate of each imported IOSurface (4.4 MB for backboardd's render
  target) inside the submit ioctl.

### CPU per frame (2026-12-28)

Boot 103, mtl-probe's CA frame (50 textured, blended draws into 720x1520): encode 3.9 ms, commit 1.87 ms,
while the emitter is ~0.37 us/draw on the PC. What the Objective-C side did per draw, counted offline
(the frame calls `setFragmentTexture:atIndex:` + `drawIndexedPrimitives:...` per layer):

| per draw, before | now |
|---|---|
| 2 `om_note` calls, each a linear search of the selector table under a global lock and a frame walk calling `dladdr` on ~3 return addresses (dyld's lock + nearest-symbol search): ~6 `dladdr` per draw, 300 per frame | hash lookup; an entry with its four callers known only counts (no walk); the walk's plumbing test cached per return address (`notecore.h`, `note-host.c`: identical log decisions, 3.1 -> 0.0015 classifier calls per note) |
| `objc_setAssociatedObject` per resource and encoder (`m_keep`: global association lock, a map node) | `cb_hold`: retained in the command buffer's own list (inline 16), released at retirement (arenas become reusable then, not at dealloc) |
| retain/release on every setter, even rebinding the same object | skipped for the same object (`set_same`) |
| a 4 KB memset and a 2 x 31 slot scan of the draw state | a copy of an empty template; only bound slots (bit masks) visited |
| a console `write` for the first draw of every encoder (every frame) | the first 16 encoders of the process |

Commit: the stream is now GPU memory (`cb_stream`, up to 12 OGPU_ALLOCs mapped write-combined, pooled 8):
its ranges are submitted from the stream itself (`OGPU_SUBMIT2` with the stream's handle and offset),
so commit no longer copies ~55 KB into the IB ring (the ring stays for malloc'ed streams: more command
buffers in flight than 12, no mapping, the synchronous path). One SUBMIT2 per GPU range as before; the
default-cache vertex / index buffers still cost an `OGPU_SYNC` clean each, and the kernel's ~1 ms
clean + invalidate of the 4.4 MB render target inside SUBMIT2 is unchanged (kernel). The completion thread is
signalled only when it sleeps (it was signalled at every commit). The post-GPU `OGPU_SYNC_INVAL` of
the render target (~1 ms, completion thread) stays: it delays retirement, not the committing thread.

Overlap: no lock is held across a GPU wait on the commit path except `om_ibring_alloc`'s wait for a
full IB ring (sched lock), which referenced streams no longer reach while at most 12 are in flight.
`CA_FORCE_RESOURCE_SYNC=1` (the --m9 payload) makes CA's `finish_image` wait for completion, which
serialises CPU and GPU per image upload; drop it once uploads are trusted.

Counters: `om_perf.h` (always on), `-[OceanMTLDevice oceanPerfCounters]`; mtl-probe's CA frame timing
prints the per-stage breakdown (cb / encoder creation, draws and the emitter, om_note calls / walks /
dladdr, setters, commit: pre-GPU sync and its ioctls, IB copy or referenced, submit ioctl, ring full,
wake-ups; completion thread: post-GPU sync, finish, loops, OGPU_WAITs; waitUntilCompleted) for the
one-at-a-time and the pipelined frames. Every process also logs the `frames:` line (docs/m9-bringup.md).

#### backboardd's frames (boot 115) and the per-frame breakdown

mtl-probe's frame encodes at ~20 us/draw (1.16 ms for 50 draws), but boot 115's backboardd
(device-info/logs/live-20261228-072639.txt) logged `encode avg 8.3-16.3 ms` at 45-79 draws/frame,
130-200 us/draw. The frame line's encode is first render encoder to `-commit`, so it contains
CoreAnimation's own CPU work between the calls as well as ours; the log alone cannot split the two.
What it does show about CA's pattern, per frame: a new swap IOSurface (`imports created 1266
reused 17` over 1267 commits: one OGPU_IMPORT inside `newTextureWithDescriptor:iosurface:plane:`,
and the previous one's OGPU_FREE in the import cache's commit tick); several render passes (blur /
downsample pipelines); no pipeline or function creation in steady state (85 pipelines, ~100
functions in the whole run); `handles 248 (peak 256)` with `allocs 246 17.9 MB` (~73 KB each, the
size of the set*Bytes arenas) and frames failing with "no memory for the texture table" /
OGPU_ALLOC ENOSPC.

Changes (render.c, cmdbuf.c, omperf.c):
- **one arena for the process**, not one per render encoder: every encoder bump-allocates from the
  current 64 KB arena, a full one goes back to the pool. Before, each encoder started its own arena,
  so a CA frame with E passes held E arenas per frame in flight and, beyond the 8-entry pool, paid an
  OGPU_ALLOC + OGPU_MAP (+ OGPU_FREE later) per encoder and frame, and used up the kernel's handles;
- **a cached copy of set*Bytes data** (`struct arena_sh`): the arena is write-combined, and the emitter
  copies each draw's pushed constant ranges out of the bound buffers 4 bytes at a time
  (emit_consts), i.e. an uncached load per word, every draw; it now reads the copy;
- **unchanged set*Bytes are not copied again**: CA sets its per-layer constants before every draw;
  bytes equal to the slot's (compared against the cached copy) keep the slot's arena range;
- **the commit's queue-room check takes no lock**: it took the scheduler lock, which the completion
  thread holds across OGPU_SUBMIT2 (`submit ioctl avg 2.5 ms` on boot 115) and the post-GPU sync, so
  `-commit` could wait milliseconds before its own work; the remaining waits are counted;
- **always-on breakdown**: after every `frames:` line two `frame CPU (ms per frame): encode E =
  driver D + rest R; driver: ...` lines (omperf.c): time and calls per frame in encoders,
  setters (set*Bytes calls, KB, unchanged), draws (emitter), om_note, newTexture* (IOSurface ones
  with their import), newBuffer* (arenas), pipelines, functions, replaceRegion:, pre-commit, and
  of them OGPU_IMPORT / import OGPU_FREE ioctls, scheduler-lock waits, log lines. `rest` = encode
  minus the driver's timed code: CoreAnimation itself plus driver methods that are not timed (their
  om_note calls are in the count). Process-wide counters, so an estimate.

Target: **encode <= 3 ms for a 75-draw CA frame** in the driver's share. mtl-probe's "CoreAnimation
pattern" case (mtl-probe-ca.c `ca_pattern_run`) is that frame: a new IOSurface texture per frame, 2
passes, 75 draws with 4 set*Bytes (3 unchanged, 1 changing) and setFragmentTexture:atTextureIndex:
samplerState:atSamplerIndex: per draw, a pipeline switch every 15 draws; it prints encode / commit /
GPU, "target <= 3 ms: met / NOT met" and the same breakdown. Not run on the phone yet (no phone in
this change). If backboardd's `rest` stays near its encode time after this, the time is CA's own
(and the core it runs on), not the driver's.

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

## 4. Robustness

A GPU fault in one command buffer must not wedge or crash the compositor. Status 2026-12-27: implemented,
host-checked (`m10-host`), **not run on the phone**.

### Kernel outcomes as Metal errors

Every failed command buffer ends with status Error (5), its completed handlers run as usual (in order, on
the completion queue), and `-error` is an `NSError` in `MTLCommandBufferErrorDomain`. The codes are the
ones Metal itself uses on iOS 16: `-[NSError(MTLIOAccelErrors) initWithIOAccelError:]` in the 20H392
Metal.framework maps `kIOAccelCommandBufferCallbackError` 0..17 through a table to
`0 1 2 2 4 1 7 7 8 9 1 3 10 10 1 1 16 12` (Timeout and Hang to 2, SubmissionsIgnored to 4, InnocentVictim
to 1, PageFault to 3, OutOfMemory to 8, InvalidResource to 9, DeviceRemoved to 1), and its
`NSLocalizedDescription` has the form `<text> (<code %08x>:<kIOAccel name>)` (m10core.h `om_fail_*`).

| what happened | kind (`om_fail`) | code |
|---|---|---|
| the kernel aborted its submit, and it held the oldest unfinished one: it hung, faulted or ran past its limit | Timeout | 2 Timeout |
| aborted by the same recovery, queued behind the culprit | Victim | 1 Internal (Metal's InnocentVictim) |
| the kernel never ended its GPU work: the driver's watchdog gave up | Expired | 2 Timeout |
| refused at once: the GPU is hung, not ready, or `/dev/oceangpu` is gone (EIO / ENXIO / EBADF) | DevLost | 4 AccessRevoked (= Blacklisted; Metal's SubmissionsIgnored) |
| ENOMEM / ENOSPC from a submit, IB ring full, no memory at commit | NoMem | 8 OutOfMemory |
| EINVAL (a listed buffer not live), a resource from before a re-open | Invalid | 9 InvalidResource |
| anything else (encode errors, copy failures) | Internal | 1 Internal |

`NSLocalizedDescription` is "OceanMetal command buffer failed: `<Metal-style text>`: `<the driver's
reason>`", `NSLocalizedFailureReason` the reason alone. `PageFault` (3) is never reported: `OGPU_WAIT`
does not say why the kernel aborted, and its hang decode in the kernel log is the only record.

Culprit or victim (m10core rule 6): the kernel aborts every unfinished submit at once and reports with
the abort `done` = the last submit it aborted. The first job seen aborted beyond the `done` of the last
abort seen held the oldest submit (Timeout); a job whose first submit is at or below it was queued before
that recovery (Victim). The GPU runs while later ranges of a command buffer are still being queued, so a
recovery can fall between two of its ranges: at retirement every earlier range of a multi-range command
buffer is checked too (`OGPU_WAIT`, timeout 0), and one aborted range fails it even if its last ran.
Limits: the kernel remembers only the last aborted range, so two recoveries before the driver looks make
the first one's submits read as DONE, and another client's hung submit makes ours look like the culprit.
Later command buffers keep working after a recovery (`oceanrecover=1`): aborted submits count as finished
for ordering and for IB ring reuse.

### Timeouts

- `OCEANMETAL_GPU_TIMEOUT_MS` (1..10000, default 2000, read once; `-oceanGPUTimeoutMS` returns it) is the
  `timeout_ms` of every submit of every command buffer: the kernel's own limit, counted from when the
  submit is the oldest unfinished one, so a long queue does not eat into it.
- The completion thread waits in steps of at most 1 s. Its watchdog (`om_sched_watchdog`) gives up on the
  head command buffer when the same fence has not moved for 2 x timeout + 1 s (5 s by default: the
  kernel's limit plus the hang decode and recovery). It fails (Expired), its fence counts as passed for
  ordering only (not for IB ring reuse: the GPU may still read the IB), and the device is lost
  (`OM_LOST_STUCK`); everything queued behind it then fails without another full wait each.
- `waitUntilCompleted` waits on the fence for at most the watchdog limit, then for retirement in 100 ms
  steps; `waitUntilScheduled` likewise. Both give up (logged, status not final) only if the completion
  thread itself made no progress for the limit + 2 s. The IB ring's wait for space is bounded the same way.

### Device lost

`om_health` (m10core.c): a submit answered EIO (hung, no recovery), ENXIO (not ready) or EBADF (the
descriptor died), `OGPU_INFO` ready 0 right after an abort, or the watchdog marks the device lost, logged
once ("GPU lost: ..."). From then on `commit` fails every new command buffer at once with AccessRevoked,
still in order behind the earlier ones, without blocking. At most every 500 ms a commit probes
`OGPU_INFO` (and, after the watchdog, `OGPU_WAIT` on the stuck submit): when the kernel says ready again
the state clears ("GPU usable again ... lost for N ms"). A dead descriptor is re-opened (a new client,
`om_gpu_reopen`, only with nothing in flight). Every handle of the old client is gone with it, so
buffers and textures made before are refused (InvalidResource, `res_stale` by `g_gpu_gen`), while
IOSurface textures re-import. Before the first open, a GPU that is not ready is retried at most every
500 ms (each open is a kernel log line). `-oceanGPULost` reports the state.

### Resource exhaustion

The kernel's limits are global, shared by every client: 256 handles (`OD_MAXBUF`, ENOSPC) and 128 MB of
buffers (`OD_MAXTOTAL`, ENOMEM; also ENOMEM when no contiguous memory is left), and per import EFBIG.
`newBufferWithLength:`, `newBufferWithBytes:`, `newTextureWithDescriptor:` and
`newTextureWithDescriptor:iosurface:plane:` return nil on ENOMEM / ENOSPC / EMFILE / ENFILE / EFBIG
(`om_alloc_exhausted`) with a log line saying which limit (the first 16, then every 256th), instead of a
shadow copy that would only fail at the first commit. Other failures (a mapping that fails, an import
that is ENOTSUP) keep the old fallbacks.

Imports are freed promptly: a command buffer releases the resources it retained (and its blit steps) when
it completes, as Metal does, so a texture the client already dropped goes at once, and with it its
`OGPU_IMPORT` handle (`surf_destroy`), not only when the command buffer object is deallocated.

**Idle imports and pressure (section 5).** Plain buffers are never evicted (there is no backing store to
page GPU memory to), so their allocation failures stay nil. IOSurface imports go through the import cache
(`life.c`, section 5.2): one import per surface, shared by its textures, idle ones kept briefly for reuse;
when an import or an `OGPU_ALLOC` fails with ENOSPC / ENOMEM / EMFILE / ENFILE, every idle import is
freed first and the call retried once.

### Test

`check.sh` runs `m10-host`, whose new parts check Metal's codes and descriptions, the errno mapping, the
nil rule, the health state machine (lost once, fail fast, probe rate, back when ready) and the watchdog
on one job. In the random rounds, submit errors (ENOMEM, ENOSPC, EINVAL, ETIMEDOUT, other) give their
kinds, the GPU runs while later ranges are queued, and aborts give Timeout to the job holding the hung
submit and Internal to its recovery's victims. Robustness rounds have a GPU that stops forever (the
watchdog gives up, everything behind it fails fast) or one that stays hung (EIO, ABORTED): every job
retires in order with the right failure, then the kernel recovers and a fresh batch completes. Mutating
the classification, the ranges check, the watchdog, its ordering rule or the probe makes it fail.

On the phone (boot-arg `oceanrecover=1`; it hangs the GPU on purpose, so only with `--robust`):

```
mtl-probe --robust --no-m6 --no-m8 --no-m11
mtl-probe: robust: GPU timeout per command buffer (OCEANMETAL_GPU_TIMEOUT_MS) ms 2000
mtl-probe: robust: warm-up clear: Completed: PASS
mtl-probe: robust: hang command buffer: status 5, domain "MTLCommandBufferErrorDomain" code 2 (...), after ms T: PASS
mtl-probe: robust: command buffer queued behind it: status 5, domain "MTLCommandBufferErrorDomain" code 1 (...): PASS
mtl-probe: robust: completed handlers run 2 of 2: PASS
mtl-probe: robust: next command buffer: status 4, 65536/65536 pixels 0xff3366cc: PASS
mtl-probe: robust PASS
```

The hang is a `CP_WAIT_REG_MEM` (WRITE_EQ, POLL_MEMORY) on a scratch word nothing writes, through the
private `-[OceanMTLDevice oceanEncodeGPUHang:]`; T should be about the timeout plus the recovery. The
kernel log shows the timeout, the hang decode and the recovery. Without `oceanrecover=1` the GPU stays
hung: the next command buffer fails at once with code 4, and the probe says to boot with it.

## 5. Long runs: resource lifetime, faults and memory under backboardd

Status 2026-12-28: implemented, host-checked (`life-host`, 100000 frames in `check.sh`), **not run on the
phone**. The goal: backboardd composites for hours without running out of the kernel's handles, VA
window or memory, and a GPU hang costs a few frames, not the compositor.

### 5.1 What boots 104-108 show

`device-info/logs/live-20261228-051438.txt` and `-052223.txt` (backboardd, pids 487 and 503, about 13 frames/s at
best, mostly idle later):

| | 051438 | 052223 |
|---|---|---|
| commits (last guard frame line) | 224 | 227 |
| `OCEAN GPU: client 0 imported IOSurface N` | 224 (ids 7..232) | 227 (ids 7..235) |
| size of each | 1356 pages (5.3 MB, a 720x1520 BGRA swap surface), 339 physical runs | same |
| handles used for them | 6, 7, 11 (8 once) | 6, 7, 11 |
| refusals (ENOSPC / ENOMEM / EFBIG) | none | none |

So CoreAnimation renders every frame into a **new** IOSurface (the id grows by one per commit) and the
driver imports each one once. The handle numbers cycle through two or three values: each import was freed
as soon as its texture died, which is at the command buffer's completion (section 4), and the kernel
handed the handle out again. At most three of these imports were alive at once (15.9 MB of the 768 MB
window). Extrapolated to 60 frames/s this is about 216000 imports and frees an hour: on the driver's side
neither handles nor VA ranges grow. What did grow in boot 108 is the surfaces' memory (wired +1.2 GB, one
5.5 MB swap surface per frame, until backboardd stopped in `IOSurfaceCreate`; docs/m9-bringup.md
section 13): the released surfaces stayed alive in the kernel, and CA's swap pool never reused one. The
import cache below must not make that worse, so it holds a surface CoreAnimation has let go of only until
the next commit (the orphan rule), and its retain is not counted by surface.c's leak diagnostic
(`om_life_holds`).

### 5.2 The import cache (`omlife.c`, `life.c`)

`om_surf_gpu` / `surf_destroy` (surface.c) import and release through `om_life_import` /
`om_life_unimport`:

- **One import per IOSurface id**, shared by every texture on the surface (the planes of a bi-planar
  surface, CoreAnimation wrapping the same surface in a new `MTLTexture`). The cache retains the
  IOSurface, so the id (IOSurfaceRoot reuses ids) cannot name another surface while the entry exists:
  the id alone is the key. The seed (`IOSurfaceGetSeed`) is recorded and counted ("seed changed"), not
  matched: the import maps memory, not contents, and every listed import is cleaned at each commit
  anyway (`OGPU_SUBMIT2`), so a re-import on a new seed would only cost a handle and a VA range.
- When the last texture goes the entry is **idle** (an LRU). It is freed at the next commit if nobody else
  holds the surface (`CFGetRetainCount` 1: CoreAnimation dropped it, which is the per-frame swap surface
  of 5.1), after 240 commits or 3 s idle, oldest first beyond 8 idle entries or 48 MB
  (`OCEANMETAL_IMPORT_CACHE=COUNT[,MB]`; `0` frees at the last texture as before), on a memory warning,
  and all at once when an import or allocation fails with a pressure errno (then retried once).
- Never while the GPU uses it: a command buffer retains its textures until it completes, and the kernel
  keeps memory and VA range until the GPU retired every submit queued before the free anyway.
- A re-open of `/dev/oceangpu` (new client): entries of the old one are forgotten without `OGPU_FREE`
  (the handle numbers may already be the new client's); textures re-import at their next use.

Usage line (`OCEANMETAL_USAGE_S`, default every 60 s while commits come, `0` off; also after the first
8 imports under pressure and the first 4 memory warnings):

```
oceanmetal[P backboardd]: usage: commits C; handles H (peak P, kernel limit 256 for all): allocs A x.x MB,
  imports I y.y MB (idle K z.z MB), peak w.w MB; imports created N reused R (seed changed S),
  freed orphan/age/cap/pressure/trim/stale a/b/c/d/e/f, failed F (retry ok G); queue peak Q; memory warnings W
```

(one line on the console). Expected in backboardd: H about 20-40 (control buffers, IB ring, GPU command
streams (up to 12), code heap
chunks, arenas, 2-3 swap imports, the layer surfaces), I small and flat, `freed` close to `created`
(mostly orphans), F 0, Q at most 64. Steady growth of H or I over an hour is a leak.

### 5.3 A GPU hang while compositing

What happens (section 4's rules, nothing backboardd-specific): the hung submit is ended by the kernel
after `OCEANMETAL_GPU_TIMEOUT_MS` (2 s), the recovery (`oceanrecover=1`) aborts every unfinished submit,
the completion thread retires the hung command buffer with status Error and `MTLCommandBufferError`
2 (Timeout) and everything queued behind it with 1 (Internal, Metal's InnocentVictim), in order, and runs
their completed handlers (CoreAnimation's handler reads `status` / `error` and logs). Later command
buffers run normally. SwapEnd is never left waiting: the kernel's surface fence waits 100 ms at most
and counts an aborted submit as finished, so the frames of those 2 s are shown late or unfinished, not
stuck; `commitAndWaitUntilSubmitted` returns once queued (fast frames) or after completion (bounded:
the GPU timeout + recovery, then the watchdog). Commits never block for long: at most 64 command buffers
are queued (`OM_MAX_QUEUED`, Metal's default `maxCommandBufferCount`); beyond that `commit` waits,
bounded by the watchdog limit + 2 s. Without `oceanrecover=1` the GPU stays hung: every later command
buffer fails at once with 4 (AccessRevoked) and the panel keeps its last frame.

**Test hook:** `OCEANMETAL_TEST_HANG_AT=N[,M]` in a process's environment appends the
`-oceanEncodeGPUHang:` `CP_WAIT_REG_MEM` to its Nth commit with draws (then every Mth). For backboardd,
through ocean-caenv (docs/m9-bringup.md section 2): `tools/ocean-devpayload.sh --m9 --caenv "backboardd
OCEANMETAL_TEST_HANG_AT=600"`, boot-arg `oceanrecover=1`. Expected lines:

```
oceanmetal[P backboardd]: OCEANMETAL_TEST_HANG_AT: a GPU hang (CP_WAIT_REG_MEM that never matches) goes into commit with draws #600
oceanmetal[P backboardd]: oceanEncodeGPUHang: a CP_WAIT_REG_MEM that never matches: the kernel's time limit must end it, ms 2000
oceanmetal[P backboardd]: test hang: commit with draws #600: GPU hang appended; expected: this command buffer Error, MTLCommandBufferError 2 (Timeout) after about the GPU timeout + recovery (ms 2000), the ones queued behind it Error 1 (victims), then frames Completed again
OCEAN GPU: ... timeout ..., the hang decode, recovery ...            (kernel; docs/gpu-uapi.md)
oceanmetal[P backboardd]: commit: N draws, W dwords, SUBMIT2 x1 seq S: Error: the kernel aborted its GPU work: it held the oldest submit ...
oceanmetal[P backboardd]: test hang: hang commit #600: Error, MTLCommandBufferError 2 (Timeout: expected), ms since the hang T (about 2000-2500)
oceanmetal[P backboardd]: commit: ...: Error: the kernel aborted its GPU work while recovering from an earlier submit's hang   (0..few)
oceanmetal[P backboardd]: test hang: command buffer after the hang: Error, MTLCommandBufferError 1 (victim of the recovery: expected), ms since the hang T   (first 4)
oceanmetal[P backboardd]: test hang: recovered: the first command buffer Completed after the hang commit #600, K failed in between, ms since the hang T
```

then the guard's frame lines keep counting and the panel updates again. Failure signs: `test hang:
... (GPU lost: no oceanrecover=1?)`, `NOT recovered: 4096 command buffers failed`, a backboardd exit
(the guard records it), or frames that stop after the recovery line.

### 5.4 Memory: what the driver keeps

| what | bound | released on a memory warning |
|---|---|---|
| idle IOSurface imports | 8 entries / 48 MB, 240 commits / 3 s, orphans at the next commit | all |
| command streams (`cb_stream`, 192 KB each: GPU buffers, at most 12, else malloc; 768 KB chunks of busy frames, at most 4) | pool of 8 (2 big) | the pool (GPU ones freed, a handle each) |
| `set*Bytes` arenas (64 KB GPU buffers) | pool of 8 | the pool (busy ones go when their command buffer does) |
| shader code heap | 8 x 512 KB chunks, one copy per cache entry | no (pipelines point into it) |
| queued command buffers (and what they retain) | 64 (`OM_MAX_QUEUED`) | - |
| IB ring | 1 MB, 512 in-flight records | - |
| completed / scheduled handlers | 16 per command buffer (more dropped, logged) | - |
| fc-miss log | 512 distinct per process, then silent (one line); the miss file is not appended past 4 MB | - |
| `OCEANMETAL_DUMP` | N frames / 8N draws | - |
| log lines | each kind rate-limited (first N, then every Kth) | - |

Memory warnings come from a `DISPATCH_SOURCE_TYPE_MEMORYPRESSURE` source (warn, critical) on a private
queue: `memory warning (warn, #1): freed I idle imports (x MB), S pooled command streams, A pooled
set*Bytes arenas`, then a usage line. The private `-oceanSimulateMemoryWarning` does the same
("simulated").

### 5.5 Tests

**Host (`check.sh`):** `life-host 100000` runs 100000 CoreAnimation-like frames through `omlife.c` and
`m10core.c` against a mock kernel that enforces 256 handles and 128 MB shared with a second client (whose
use wanders and sometimes takes nearly everything), the 768 MB / 256-range VA window, deferred frees and
reused handle numbers; with a new swap surface most frames (ids reused once a surface is gone), layer
surfaces cached or wrapped anew (two-plane ones as two textures), layer churn, GPU stalls that fill the
queue, a hang every ~2000 frames, memory warnings and re-opens. It checks that the kernel never sees a
free or a submit of a handle that is not ours and live, that imports never fail while the demand fits,
the idle caps and the orphan / age rules, that our imports stay within what live textures use plus the
idle cap, the usage table against the kernel, the queue bound, the hang / victim / recovery outcomes and
that nothing leaks at the end. Removing the pressure retry, the orphan rule, the cap, the surface retain,
the re-open rule or the reuse makes it fail.

```
life-host: 100000 frames, 100000 commits (99731 ok, 52 Timeout, 217 victims), 52 recoveries, 98 GPU stalls, queue peak 64 of 64: ok
life-host: imports 73837 (created 73837, reused 201995, ...), freed 73837 (orphan 72232 age 2 cap 222 pressure 1093 trim 134 stale 154), 994 pressure events (994 retried ok), ...: ok
life-host: 47 memory warnings, 3 re-opens, 25067 swap surfaces wrapped again, usage peak 117 handles: nothing leaked: ok
```

**Phone:** `mtl-probe --soak N [--soak-hang=M] --no-m6 --no-m8 --no-m11 --no-drawable --no-ca` (root,
backboardd may keep running: it is another client). N frames, each a clear into a 256x256 BGRA IOSurface
wrapped by a new texture (a new surface three frames in four) plus 1..4 of 12 layer surfaces wrapped
anew; three in flight; statuses, a pixel grid every 97th frame; a simulated memory warning and a usage
line every 1000 frames:

```
mtl-probe: soak: frames 100000, hang every 0 (no hangs)
mtl-probe: soak: usage: handles H (peak P; allocs A K KB, imports I K KB, idle 0), imports created C reused R failed 0 freed F, memory warnings W, queue peak Q, frame 1000, ms T
...
mtl-probe: soak: end: handles H0-or-less (...imports 0 ...), ...
mtl-probe: soak: frames completed 100000, hangs as Timeout 0, victims 0: PASS
mtl-probe: soak: at the end imports 0, failed 0, handles H (after warm-up H0): orphans freed at the next commit: PASS
mtl-probe: soak PASS
```

H must stay flat through the run (imports about 13-16: the layers plus the recent swap surfaces), R grows
with every frame (re-wrapped layers reuse their import), `failed` stays 0. With `--soak-hang=500`
(`oceanrecover=1`) every 500th frame hangs: `hangs as Timeout` = N/500, a few victims, every other frame
completed. If the end line says "freed by the age rule", IOSurface holds a reference of its own and the
orphan rule never fires on the phone (harmless: idle imports then go after 3 s or beyond the caps).

## Gaps
- `OGPU_SUBMIT2` (API 3) is not run on the phone yet. The `OGPU_SYNC_INVAL` of every written import at
  retirement costs about a millisecond per 4.4 MB surface on the completion thread even when no CPU reads
  it; tracking CPU readers (or making `getBytes:` invalidate lazily) would save that.
- Not run on the hardware: the cache maintenance choices, the write-combined IB ring and slot buffer,
  the 256-byte clear-shader slots (M5 used 4 KB pages; the M8 heap already packs code 64-byte aligned)
  and the timing numbers are all unverified.
- Growable streams (section 2) are checked offline (`cs-host.c`) and by mtl-probe's "300 draws" test,
  not yet on the phone. A second chunk is a second submit with the full resource list (the kernel cleans
  the render target again); chaining chunks inside one submit with `CP_INDIRECT_BUFFER` would avoid that,
  but the streams use IB2-level packets (`CP_SKIP_IB2_ENABLE_GLOBAL`) and A5xx has no IB3, so it was
  left out until it can be tried on the GPU.
- Default-cache buffers are cleaned on every range that references them (one `OGPU_SYNC` each); a
  write-combined default for buffers, or dirty tracking via `didModifyRange:`, would save that.
- The GPU never writes buffers here (no compute, blits run on the CPU), so buffers are never invalidated.
  GPU blits or compute will need cached buffers listed as written.
- One device-wide order: independent queues cannot overtake each other. CPU blits stall the queue until
  the GPU drained; a GPU blit path would remove most of those stalls.
- `MTLFence` is still a no-op. `MTLEvent` / `MTLSharedEvent` (signal at completion, CPU-side waits
  that hold the commit) and `presentDrawable:` (present at completion) are in events.c / drawable.c,
  see docs/metal-cametallayer.md.
- A GPU that hangs is noticed when the kernel reports `ABORTED` (the per-submit limit,
  `OCEANMETAL_GPU_TIMEOUT_MS`, 2 s by default); the driver's watchdog only covers a kernel that never
  ends a submit (section 4).
- Scheduled handlers on a concurrent completion queue may overtake the completed handlers (Metal does not
  promise more either).
