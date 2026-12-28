# CAMetalLayer on OceanMetal: drawables, presents and events

Collected 2026-12-27 by static analysis on the PC (iOS 16.7.16 / 20H392 dyld cache: QuartzCore,
Metal, IOGPU; `build/glre/dsc.py`, `build/metalre-ca/{calls,selloads,dis}.py`, with Metal's and
IOGPU's call lists made in the session scratchpad). Names and facts only, no Apple code. This is the
app side of Metal on screen; docs/metal-ca-compositing.md covers the compositor (backboardd) side,
which does not use `CAMetalLayer` (its §2.1).

Labels: **[obs]** seen in the binary; **[inf]** inferred, not checked on the phone.

## 0. Summary

1. **CAMetalLayer asks the device for one thing per drawable**: a texture on an IOSurface that CA
   allocates itself (`newTextureWithDescriptor:iosurface:plane:`, plane 0) [obs]. It does not create
   events, command queues or command buffers, and sends no command buffer selector [obs]. The only
   other device query is `supportsExtendedXR10Formats` (pixel format check) [obs].
2. **The command buffer presents, not CA.** `presentDrawable:` and its variants are Metal's
   `_MTLCommandBuffer` methods: a scheduled handler that sends `-present` (or `presentAtTime:`,
   `presentAfterMinimumDuration:`, `presentWithOptions:`) to the drawable unless the command buffer
   failed [obs]. Our command buffer is not an `_MTLCommandBuffer` (docs/metal-ca-compositing.md §0.6),
   so OceanMetal implements them (drawable.c). It presents at **completion**, not at Scheduled: there
   is no kernel fence between the GPU's writes of the drawable's IOSurface and its readers yet.
3. **The `sharedEvent` path is dormant.** `-[CAMetalDrawable present]` waits for the drawable's
   `sharedEvent` (an `IOSurfaceSharedEvent`, via `IOSurfaceSignalEvent` + `notifyListener:atValue:block:`)
   only when one was set, and nothing in QuartzCore, Metal, IOGPU or the AGX driver calls
   `setSharedEvent:` [obs]. Without it the present goes straight to the image queue.
4. **Drawables are recycled through CAImageQueue.** Presented IOSurfaces go into the layer's image queue;
   a drawable comes back once the consumer (the render server) lets go of its buffer [obs/inf]. Without
   a consumer, `nextDrawable` runs out after `maximumDrawableCount` (2 or 3) and returns nil after 1 s
   [inf, the probe reports it].
5. **Events are implemented on the CPU** (events.c, evcore.c): `newEvent`, `newSharedEvent`,
   `signaledValue`, `setSignaledValue:`, `notifyListener:atValue:block:`, handles,
   `encodeSignalEvent:value:` (set at completion) and `encodeWaitForEvent:value:` (holds the commit).
   Apps use them for CPU/GPU pacing; CA itself does not.

## 1. What CAMetalLayer does with Metal (QuartzCore)

### 1.1 Layer
- `-[CAMetalLayer init]` [obs]: `CAImageQueueCreate_` (+ `SetCollectableCallback`, `SetFlags`), two
  dispatch queues ("com.apple.coreanimation.CAMetalLayerEventListenerQueue",
  "...CAMetalLayerTimeoutQueue" from the strings), `-[MTLSharedEventListener initWithDispatchQueue:]`
  (Metal's own listener class, stored in the layer and used only by the sharedEvent path, §2.2),
  `registryID` (of a device [inf: the default device, for the layer's device default]), a memory
  warning observer (`CA::Render::add_observer` -> `layer_private_memory_warning` ->
  `layer_private_flush_backbuffers`), and the property defaults (`isOpaque`,
  `presentsWithTransaction`, `allowsNextDrawableTimeout`, `fenceEnabled`, `serverSyncEnabled`,
  `lowLatency`, `allowsDisplayCompositingWithCopy`).
- `setDevice:`, `setPixelFormat:`, `setDrawableSize:`, `setFramebufferOnly:`, `setTextureUsage:`,
  `setProtectionOptions:` all end in `layer_private_flush_async`: drawables not in use are released
  and the next ones are made with the new parameters [obs].
- `setPixelFormat:` -> `layer_private_check_pixel_format` -> `fourcc_to_format` and the device's
  `supportsExtendedXR10Formats`; an unsupported format raises [obs].
- `setMaximumDrawableCount:` accepts 2 or 3, else raises "CAMetalLayerInvalidMaximumDrawableCount" [obs].

### 1.2 nextDrawable
`-[CAMetalLayer nextDrawable]` [obs]:
1. nil device -> NSLog "returning nil because device is nil".
2. Drawable size from `drawableSize`, or `bounds.size * contentsScale` (`size`, `contentsScale`), then
   `CAImageQueueSetSize`.
3. `CAImageQueueCollect_` (take back buffers the consumer released), then `get_unused_drawable`:
   - reuse the head of the free list (`x_list_remove_head`) if its size, format and rotation match
     (colorspace and EDR metadata are re-applied: `iosurface_set_colorspace`, `setMetadata:onSurface:`),
     else `release_drawable` it;
   - otherwise allocate: `CA::Render::create_iosurface_with_pixel_format` (CA makes the IOSurface,
     named "CAMetalLayer Display Drawable"), then `allocate_drawable_texture`, then `register_drawable`
     (`CAImageQueueRegisterIOSurfaceBuffer`: the image queue knows the surface by id).
4. None free: wait (pthread condition, `CAImageQueueCollect_` again, `[CATransaction flush]` on older
   SDKs); after 1 s with `allowsNextDrawableTimeout` (default) NSLog "returning nil due to 1 second
   timeout"; allocation failure: "returning nil because allocation failed".
5. `-[CAMetalDrawable initWithDrawablePrivate:layer:]`, autoreleased.

There is no check for a CAContext or a display on this path [obs: none of its calls touch one], so
`nextDrawable` works in a process without the window server, until the drawables run out.

### 1.3 allocate_drawable_texture (the device call)
[obs, in call order]:
- `+[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:width:height:mipmapped:]` (NO);
- `IOSurfaceGetPixelFormat` + `fourcc_compressed_of_type` (compressed surfaces: not on our path);
- descriptor `setRotation:` (when rotated), `setIsDrawable:`, `setFramebufferOnly:`, `setUsage:`
  (the layer's `textureUsage`), `setForceResourceIndex:` + `setResourceIndex:` (when a resource index
  is given: `newTextureWithResourceIndex:`), all Metal's descriptor class;
- **device `newTextureWithDescriptor:iosurface:plane:`** (plane 0);
- texture `setLabel:`.

OceanMetal's surface.c already answers that constructor (M9, docs/metal-ca-compositing.md §1.2), the
same as for backboardd's swap surfaces. `-[CAMetalDrawable texture]` returns that texture; after the
drawable was presented it logs "should not be called after already presenting" [obs: string].

## 2. Presents

### 2.1 Metal's presentDrawable: (what drawable.c replaces)
`-[_MTLCommandBuffer presentDrawable:]` [obs]:
1. `__MTLShouldRemapPresent(drawable)`: a once-initialised flag and `respondsToSelector:
   presentWithOptions:`; when set it calls `presentDrawable:options:` with a 3-entry dictionary
   (`presentationMode`, `enableFIFO`, `presentTimeInterval`) instead.
2. nil drawable / not `MTLDrawable`: `_MTLReportFailure`.
3. `addScheduledHandler:` with a block: if the command buffer has an `error`, it signals the queue's
   `_presentScheduledSemaphore` (when the present was counted), else it sends `present` to the drawable.
4. Sets a flag and increments a per-command-buffer present count, then
   `[drawable addPresentScheduledHandler:]` with a block that signals the same semaphore (the queue's
   limit on presents in flight).

`presentDrawable:atTime:` and `presentDrawable:afterMinimumDuration:` are the same with
`presentAtTime:` / `presentAfterMinimumDuration:` (remapped to `presentDrawable:options:` with
`presentTimeInterval` when the flag is set); `presentDrawable:options:` copies the options, reads
`enableFIFO`, and its scheduled handler sends `presentWithOptions:` ("drawable does not implement
presentWithOptions:, is it a CAMetalDrawable?" otherwise) [obs].

So Metal presents when the command buffer is **scheduled**. On AGX that is safe because the kernel
orders the display's reads of the IOSurface after the GPU's writes [inf].

### 2.2 -[CAMetalDrawable present] and friends
- `present`: `CADeviceDisableMinimumFrameDuration`, `CADevicePrefers60HzAPT`, host time, then
  `layer_private_present(layer, drawable, time, flags)`. `presentAtTime:` /
  `presentAfterMinimumDuration:` compute the time and call the same; `presentWithOptions:` reads its
  dictionary (`objectForKey:`, `doubleValue`, `intValue`) and calls one of the three [obs].
- `layer_private_present` [obs]: a second present of the same drawable warns once ("Each
  CAMetalLayerDrawable can only be presented once!", flag bit 5 of the drawable's private byte 0x69).
  Then, **if** the drawable has a `sharedEvent` and a layer condition holds (bit 3 of a layer flag
  word clear and a context-side flag set [inf: the layer is attached to a context]):
  `IOSurfaceSignalEvent(drawable surface, sharedEvent, drawableID, 0)` and, if that succeeds,
  `[sharedEvent notifyListener:<the layer's listener> atValue:drawableID block:^{ present_impl }]`.
  Otherwise `layer_private_present_impl` at once.
- Who sets `sharedEvent`: `-[CAMetalDrawable setSharedEvent:]` is a plain property setter; no call
  site in QuartzCore, Metal, IOGPU or the AGX driver lists [obs]. The path needs a kernel
  `IOSurfaceSharedEvent`; OceanMetal's events are not ones (§3).
- `layer_private_present_impl` [obs]: `CAImageQueueInsertImage_` (the drawable's IOSurface becomes
  the layer's next image), drawable `setStatus:`, `didScheduledPresent` (runs the
  `addPresentScheduledHandler:` blocks), `setPresentScheduledInsertSeed(Valid):`, `didPresentAtTime:`
  (the `addPresentedHandler:` blocks; also from `dealloc`, `releasePrivateReferences:` and the cleanup
  callbacks when a drawable is dropped), `CA::Transaction::create` + `Layer::set_commit_needed` (the
  layer commits so the server picks up the queue), `mainDisplay` / `hasNativeFrameRateRequest`,
  `dirtyRect`, and a frame-timing object (`lock`, `setLowLatency:`, `setInputTime:`, `unlock`).

### 2.3 Recycling
Each drawable's IOSurface is a registered buffer of the layer's CAImageQueue. The consumer (the render
server, through the layer's context) releases a buffer when it is done with it; the queue's
collectable callback (`layer_collectable_signal`) wakes `nextDrawable` and runs the cleanup callbacks,
and `CAImageQueueCollect_` puts the drawable back on the free list [obs: call graph; inf: who
releases]. `isDrawableAvailable` checks the same. `removeBackBuffers` / memory warnings flush the free
list, `discardContents` consumes and flushes the queue [obs]. In a process with no render server
nothing consumes the queue [inf]: after 2-3 presents `nextDrawable` times out (probe, §5).

## 3. OceanMetal (events.c, evcore.c, drawable.c)

Hooks in cmdbuf.c (the only shared-file changes): `om_ev_commit_hook` in `-commit` (after the status is
Committed), `om_ev_cb_done` in `cb_finish` (after the copy-back / invalidate and IOSurface use counts,
before `waitUntilCompleted` returns and the completed handlers are dispatched), `om_ev_cb_dealloc`, and
`om_cb_commit_now` (the GPU part of `-commit`, for held commits). The no-op `presentDrawable:` /
`encodeSignalEvent:` / `encodeWaitForEvent:` stubs are gone from cmdbuf.c.

**presentDrawable:** (`presentDrawable:`, `:atTime:`, `:afterMinimumDuration:`, `:options:`): recorded on
the command buffer (after commit: logged, ignored), and at completion the drawable gets `present` /
`presentAtTime:` / `presentAfterMinimumDuration:` / `presentWithOptions:` (falling back to `present`
when it does not respond), in encode order, in one work item on the command buffer's completion queue
dispatched before its completed handlers. A failed command buffer does not present (as Metal). No
`addPresentScheduledHandler:` in-flight limit. Order an app sees: scheduled handlers -> GPU done and
read back -> present (and CA's present-scheduled handlers inside it) -> completed handlers.

**Events**: `OceanMTLEvent` (`newEvent`, conforms to `MTLEvent`), `OceanMTLSharedEvent`
(`newSharedEvent`, `MTLSharedEvent`), `OceanMTLSharedEventHandle`.
- `signaledValue`, `setSignaledValue:` (any value, as Metal: not forced to increase).
- `notifyListener:atValue:block:`: the block runs once on the listener's `dispatchQueue` (our serial
  queue if it has none) when the value is >= `atValue`, at once if it already is; it gets the event
  and the value at that moment.
- `waitUntilSignaledValue:timeoutMS:` (iOS 17's API, harmless here).
- `newSharedEventHandle` / `newSharedEventWithHandle:`: same process only (no mach port);
  `newSharedEventWithMachPort:` returns nil.
- `encodeSignalEvent:value:`: the value is set at completion (also on failure, so waiters do not hang).
- `encodeWaitForEvent:value:`: `-commit` sets Committed and holds the command buffer until every wait
  is met; then the driver's serial events queue submits it. Command buffers committed later on the
  same queue are held behind it, in commit order; other queues are not. `waitUntilCompleted`,
  `waitUntilScheduled` and `commitAndWaitUntilSubmitted` block on a held command buffer as usual (so a
  thread that would signal the event itself after `commitAndWaitUntilSubmitted` deadlocks; Metal
  would return once it is queued).
- Limits: waits all happen at the start and signals at the end of the command buffer (not between
  encoders); a foreign event (not ours) is signalled with `setSignaledValue:`, and a wait for one is
  treated as met; events are not `IOSurfaceSharedEvent`s, so they cannot be shared with another
  process or fed to `IOSurfaceSignalEvent`.

evcore.c (no Objective-C) holds the waiter lists and the held-commit list; tools/oceanmetal/ev-host.c
checks it on the PC (check.sh): waiter order and reach rules, and randomised rounds of command buffers
on 3 queues, each leaving only after its waits were reached and in commit order per queue.

**Since 2026-12-28** (docs/metal-apps.md section 5): `OCEANMETAL_PRESENT` picks the moment;
`completion` above is what `auto` does on a kernel without `OGPU_SURF_WAIT`; `scheduled` presents from a
scheduled handler when every presented drawable is a written IOSurface import and the command buffer
has no CPU steps; `event` also sets a per-layer `IOSurfaceSharedEvent` on the drawable.

## 4. What the later milestone (backboardd compositing) adds

- The render server consumes the layer's CAImageQueue: it samples the drawable IOSurfaces with the
  same `newTextureWithDescriptor:iosurface:plane:` (docs/metal-ca-compositing.md §1.2), and releasing
  them recycles the app's drawables (§2.3). Nothing more is needed from the driver on the app side for
  a first picture: the present happens only after the GPU's writes are in the IOSurface.
- To present at Scheduled (Metal's timing, a frame earlier) the kernel must order the readers of the
  surface after the GPU write (the SUBMIT2 surface fence, docs/metal-m10.md, covers SwapEnd only).
- Kernel-backed events (`IOSurfaceSharedEvent`, docs/gpu-uapi.md) would allow GPU-side waits and
  signals between encoders and cross-process handles; the CPU model here keeps the API working.

## 5. Test: mtl-probe "drawable" (tools/oceanmetal/mtl-probe-drawable.c)

Run with the rest of mtl-probe (skip with `--no-drawable`); no SpringBoard apps or window server:
- events (empty command buffers, no GPU needed): shared event basics; `notifyListener` not early, once,
  with the value, and at once for a passed value; `encodeSignalEvent` set by the time
  `waitUntilCompleted` returns and seen by the completed handler; `encodeWaitForEvent` holds the
  command buffer and the next one on its queue (both Committed after 200 ms) while another queue's
  completes, then both complete in order after `setSignaledValue:`; `MTLEvent` across two queues;
  handle round trip.
- presentDrawable: with a fake drawable (our own `MTLDrawable` class): 4 frames, one per variant: each
  present arrives once, with its argument, with the command buffer Completed and the frame's clear
  colour already in the texture, after the scheduled and before the completed handler.
- CAMetalLayer in process (no CAContext): 3 frames of `nextDrawable` (64x64 BGRA8Unorm), IOSurface
  texture of the right size, cleared by the GPU and read back through `IOSurfaceLock`, then
  `presentDrawable:`; the drawable's present-scheduled / presented handler counts and whether a 4th
  `nextDrawable` returns a drawable are printed as "info" (they depend on a consumer).
Lines: `mtl-probe: drawable: <step>: PASS|FAIL`, then `mtl-probe: drawable PASS|FAIL`. Not yet run on
the phone.
