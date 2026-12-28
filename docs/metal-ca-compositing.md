# M9: what backboardd's GPU compositing needs from OceanMetal and the kernel

Collected 2026-12-27 by static analysis on the PC (iOS 16.7.16 / 20H392 dyld cache: QuartzCore,
Metal, IOMobileFramebuffer), the phone's boot logs (`device-info/logs/live-20261227-185514.txt`) and
our kernel sources (`refs/xnu-8796`: SweetFramebuffer.cpp, SweetSurface.cpp, ocean_gpu*.c). Names and
facts only, no Apple code. It builds on docs/metal-ca-usage.md (renderer choice, `new_metal_context`
queries, formats, shaders) and docs/metal-m6.md (what OceanMetal implements today); it lists only
what M9 adds on top of M6 (queue, command buffer, buffer, texture, clear) and M8 (library,
pipelines from the shader cache).

Labels: **[obs]** seen in the binary or a log; **[inf]** inferred, not checked on the phone.

Tools (git-ignored): `build/metalre-ca/` (`qc_calls2.txt` call sites, `qc_msg.txt` selector sends,
`qc_metal_sels.txt` every Metal selector QuartzCore sends with its callers, `dis.py`). New for this
note, in the session scratchpad: an extra BL/B scan of QuartzCore that resolves calls into other
images (IOMobileFramebuffer, IOSurface, libdispatch), a scan for debug-option byte reads, and a
method table of Metal's `_MTL*` base classes from `build/metalre/metal_classes.txt`.

## 0. Top findings

1. **The display path does not change shape.** With Metal, backboardd still allocates its own swap
   IOSurfaces (today: ids 2 and 3, 720x1520 `BGRA`, 3072 bytes per row, 4,669,440 bytes [obs, log]),
   still presents them with `IOMobileFramebufferSwapBegin` / `SwapSetLayer` / `SwapEnd` (our sel 4/5)
   and `SwapWait` (sel 6). What changes: the GPU renders into those IOSurfaces through
   `newTextureWithDescriptor:iosurface:plane:`, and it samples every app's IOSurface-backed layer
   contents the same way. There is no `CAMetalLayer`/`CAMetalDrawable` in the compositor path; those
   are only for apps.
2. **CoreAnimation never waits for the GPU before it swaps.** `MetalContext::flush(true)` calls
   `commitAndWaitUntilSubmitted` (or `commit` + `waitUntilScheduled`), then `IOMFBDisplay::finish_update`
   calls `SwapEnd`. No completion wait sits between the two [obs]. On AGX the kernel makes the display
   wait. Here either OceanMetal makes `commitAndWaitUntilSubmitted` wait for completion (bring-up), or
   the kernel's `AppleCLCD::swap` waits for the GPU fence of the named surface (topaz already does that
   with `topaz_surface_drawn`; ocean has no equivalent yet).
3. **Every IOSurface the compositor touches must be GPU-addressable.** Today OceanMetal only has
   `/dev/oceangpu` buffers with CPU shadow copies (no mmap, root only, single open). SweetSurface's
   ordinary buffer surfaces are wired but not physically contiguous, and the GPU SMMU (when on) is an
   identity map. An uncommitted `ocean_gpu_surface_import()` in SweetSurface.cpp (work in progress at
   the time of writing) accepts only contiguous surfaces. M9 needs one of two things: contiguous
   (below 4 GiB) allocation for surfaces the GPU uses, or a real IOVA mapping of scattered pages.
4. **backboardd runs as `mobile`** (`UserName mobile` in com.apple.backboardd.plist [obs]). The
   root-only, single-open `/dev/oceangpu` cannot serve it. M9 needs a multi-client kernel interface
   (the planned IOAcceleratorES user client / gpu-uapi), or at least a mode bit and multi-open for
   bring-up.
5. **Only two `respondsToSelector:` checks** guard the Metal path: `supportsYCBCRPackedFormats12`
   (new_metal_context) and `setOwnerWithIdentity:` (texture ownership) [obs: the only
   `objc_opt_respondsToSelector` sites in Metal code]. Everything else is sent unconditionally. M6's
   null sink (0/nil for unknown selectors) keeps that from crashing, but several 0/nil answers break
   the frame (section 1.7).
6. **Our objects are NSObject subclasses, not `_MTL*` subclasses** (only the device is a `_MTLDevice`).
   Nothing from Metal's `_MTLCommandBuffer` / `_MTLCommandQueue` is inherited (`commitAndWaitUntilSubmitted`,
   `GPUStartTime`..., `addScheduledHandler:`, `enqueue`). OceanMetal must implement all of them.
7. **Completion handlers must really fire, asynchronously, on time.** CA's buffer pool, image
   deletion (`addScheduledHandler:` in `delete_image`), its render-server fences and frame timing all
   hang off them. M6 runs them synchronously inside `commit`. That is correct but stalls backboardd
   for each frame's whole GPU time. M10 (docs/metal-m10.md) retires command buffers on a completion
   thread from the kernel's fences (API 2).
8. **Cache coherency is new work for the kernel.** App backing stores are drawn by the CPU into cached
   memory, and the GPU then reads them. The GPU writes swap surfaces that the kernel's swap copy
   (write-combined kernel mapping) and cached user mappings read back. The surface use count trap is
   a no-op today (`trapUseCount`). Only the framebuffer's hold counter (+0x18 of the state page, read
   by `IOSurfaceIsInUse`) exists.

## 1. Metal calls, in call order, beyond M6/M8

The order follows each function's code; the order between functions is the frame order below
([inf] where it goes through virtual calls). Device = OceanMTLDevice, Q = queue, CB = command
buffer, RE = render encoder, BE = blit encoder.

### 1.1 Start-up, once per backboardd (after `new_metal_context`, covered in metal-ca-usage.md §1)
- `MetalContext::warmup_shaders` (pipeline warmup, on its own queue) [obs]:
  - Device `newCommandQueue` (a second queue), then Q `commandBuffer`;
  - `MTLRenderPassDescriptor renderPassDescriptor` + `setFineGrainedBackgroundVisibilityEnabled:`
    (descriptor SPI; Metal's class);
  - `texture2DDescriptorWithPixelFormat:...`, `setUsage:`, `setStorageMode:`,
    `setAllowGPUOptimizedContents:` (descriptor; Metal's class);
  - Device `newTextureWithDescriptor:` ×4;
  - CB `renderCommandEncoderWithDescriptor:` ×2, RE `setRenderPipelineState:`, `endEncoding` ×3;
  - CB `blitCommandEncoder`, BE `generateMipmapsForTexture:`,
    `copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toTexture:destinationSlice:destinationLevel:destinationOrigin:`;
  - Device `supportsFeatureSet:` ×2;
  - tile calls `tileWidth`, `tileHeight`, `setTileTexture:atIndex:`, `setTileBytes:length:atIndex:`,
    `dispatchThreadsPerTile:` [inf: only on the tile-shader path; report `supportsTileShaders` NO].
- The warmup block also runs `CAHDRProcessor::warmup_shaders` once. That calls
  `MTLCreateSystemDefaultDevice` and `-[HDRProcessor initWithDevice:config:]` from HDRProcessing.framework
  [obs]. That framework then builds its own Metal objects on our device [inf: not analysed; a
  likely first crash after `new_metal_context` succeeds].
- `HDRProcessorInternal::initialize_metal` (HDR tone mapping, when used): Device `newCommandQueue`,
  Q `setLabel:`, `setSubmissionQueue:`, `setCompletionQueue:` [obs].
- `IOMFBDisplay::get_ctx` creates one more Metal context the same way (`CAMetalContextCreate` +
  `new_metal_context`) [obs].

### 1.2 Display surface binding (once per swap IOSurface, cached per surface in a hash table)
`MetalContext::get_surface` / `set_destination_iosurface` / `create_surface_from_iosurface` [obs]:
1. `four_cc_to_mtl_format` (`BGRA` -> BGRA8Unorm).
2. `is_viable_texture_from_iosurface`: checks the surface's row bytes against
   `iosurfaceReadOnlyTextureAlignmentBytes` and the block size; on failure it logs "Failed to allocate
   MTLTexture from IOSurface ..." and the surface is unusable.
3. `MTLTextureDescriptor texture2DDescriptorWithPixelFormat:width:height:mipmapped:`, then
   `setFramebufferOnly:` + `setRotation:` (descriptor SPI, display surfaces only), `setUsage:` (5),
   `setProtectionOptions:`.
4. **Device `newTextureWithDescriptor:iosurface:plane:`** (IOSurfaceRef, plane 0). Must return a
   texture that renders into the IOSurface's own memory (no shadow copy), with `width`, `height`,
   `pixelFormat`, `storageMode`, `usage`, `protectionOptions`, `iosurface`, `iosurfacePlane`,
   `setLabel:`.
5. `MetalContext::purge_iosurface_cache` drops the cached texture when the surface goes away.

The same constructor is used for every IOSurface-backed layer content (app backing stores,
`CAImageQueue` frames, snapshots), one texture per plane (`update_texture_plane`). Formats seen on
the phone: `BGRA` (swap surfaces, most layers), `LA08` (many SpringBoard surfaces), `RGhA`
(a 540x1140 wrapped client surface) [obs, logs]. `L008`, `A008`, `LA88` and the YCbCr bi-planar
formats follow from the fourcc table in metal-ca-usage.md §3. Per-plane formats, strides and offsets:
section 6.

### 1.3 Per frame
1. **Render pass** (`MetalContext::set_surface`): `colorAttachments[0]` `setTexture:`,
   `setLoadAction:`, `setStoreAction:`, `setClearColor:`, `setLevel:`; `setRenderTargetWidth:` /
   `setRenderTargetHeight:`; reads the texture's `storageMode`. Switching surfaces while the old
   one is in use goes through `flush` + CB `waitUntilCompleted`.
2. **Command buffer** (`start_command_buffer`) [obs]:
   - Q `commandBuffer`. A nil result logs and drops the frame;
   - CB `setLabel:` "com.apple.coreanimation.command-buffer";
   - CB `setProtectionOptions:` (SPI; also `protectionOptions` when the CB is reused);
   - CB `enqueue`;
   - CB `addCompletedHandler:`. The block reads CB `status`, `error` (`localizedDescription`) and
     `label`, and logs an error.
3. **Render encoder** (`start_render_encoder`): CB `renderCommandEncoderWithDescriptor:` (must be
   non-nil), then `methodForSelector:` on it for the 8 hot selectors (metal-ca-usage.md §2), so
   those must be real methods of the encoder class, not forwarded. Then RE `setLabel:`.
4. **Fixed state** (`update_encoder_state`): `setViewport:`, `setVisibilityResultMode:offset:`,
   `setFrontFacingWinding:`, `setCullMode:`, `setDepthBias:slopeScale:clamp:`, `setTriangleFillMode:`,
   `setBlendColorRed:green:blue:alpha:`, `setDepthStencilState:` (the state from
   `newDepthStencilStateWithDescriptor:` at init).
5. **Draws** (`MetalContext::draw`, `MetalBufferPool`):
   - `setScissorRect:`;
   - Device `newSamplerStateWithDescriptor:`, cached per filter/address combination:
     `setMinFilter:`, `setMagFilter:`, `setMipFilter:`, `setSAddressMode:`, `setTAddressMode:`,
     `setMaxAnisotropy:`;
   - `setFragmentTexture:atTextureIndex:samplerState:atSamplerIndex:` (SPI, unconditional),
     `setFragmentTexture:atIndex:`, `setFragmentSamplerState:atIndex:`;
   - `setRenderPipelineState:`;
   - `setVertexBuffer:offset:atIndex:`, `setVertexBufferOffset:atIndex:`,
     `setFragmentBuffer:offset:atIndex:`, `setFragmentBufferOffset:atIndex:`;
   - `drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:` (16-bit indices),
     `drawPrimitives:vertexStart:vertexCount:(instanceCount:)`;
   - debug groups `pushDebugGroup:` / `popDebugGroup` / `insertDebugSignpost:`.
6. **End** (`stop_encoders`): RE/BE `endEncoding`.
7. **Submit** (`MetalContext::flush(bool wait)`) [obs]:
   - `MetalBufferPool::pool_flush`: buffer `length`, `setPurgeableState:`;
   - `wait`: CB **`commitAndWaitUntilSubmitted`** (returns BOOL). On NO it falls back to
     `addScheduledHandler:` + `commit` + `waitUntilScheduled`;
   - no `wait`: `addScheduledHandler:` (CA's submitted callbacks) + `commit`;
   - timing handlers (`addScheduledHandler:` / `addCompletedHandler:`) read `kernelStartTime`,
     `kernelEndTime`, `GPUStartTime`, `GPUEndTime` (CFTimeInterval, host time base) for CA's frame
     statistics.
8. **`MetalContext::finish`** = `flush` + CB `waitUntilCompleted`. Used by `clear_surface`,
   `finish_image`, `set_surface` and the destructor.
9. **Swap** (`IOMFBDisplay::finish_update`, see §2): no Metal calls.

### 1.4 Layer images (app contents that are not IOSurfaces)
- `update_image` / `update_texture`, one of two paths chosen by a flag [obs]:
  - Device `newTextureWithBytesNoCopy:length:descriptor:deallocator:` (SPI);
  - or Device `newTextureWithDescriptor:` + `replaceRegion:mipmapLevel:slice:withBytes:bytesPerRow:bytesPerImage:`.

  A nil result on either path means no texture (no fallback). Then
  `update_texture_ownership` -> `setOwnerWithIdentity:` (optional, respondsToSelector-checked).
- `copy_image_to_texture` (zero-copy linear textures) runs only when Device
  `deviceLinearReadOnlyTextureAlignmentBytes` is non-zero [obs]. It then calls
  `newBufferWithBytesNoCopy:length:options:deallocator:` (label "buffer-client-storage"),
  `cpuCacheMode`/`setCpuCacheMode:`, `storageMode`/`setStorageMode:` and
  `newLinearTextureWithDescriptor:offset:bytesPerRow:bytesPerImage:`. **Override that query to 0**
  to keep this path off.
- `create_texture` (LUTs, gradients, small tables): `newTextureWithDescriptor:` +
  `setMipmapLevelCount:` + `replaceRegion:mipmapLevel:withBytes:bytesPerRow:`.
- `modify_subimage_impl`: `replaceRegion:mipmapLevel:withBytes:bytesPerRow:`.
- `generate_mipmaps_for_texture`: BE `generateMipmapsForTexture:` (`can_generate_mipmaps_for_format`
  decides first).
- `newTextureViewWithPixelFormat:` (sRGB/linear reinterpretation): `update_image`,
  `create_reinterpreted_surface`.
- `delete_image`: `addScheduledHandler:` (frees the image when the CB is scheduled).
- `finish_image`: CB `waitUntilCompleted`, and texture `waitUntilComplete` (resource SPI) when the
  `CA_FORCE_RESOURCE_SYNC` flag (context flag bit 14) is set [obs].

### 1.5 Offscreen work (blur, filters, masks, group opacity)
- `create_surface`: `supportsExtendedXR10Formats`, `newTextureWithDescriptor:` (usage 5, storage
  private 2), `protectionOptions`, `pixelFormat`.
- `copy_surface`: CB `blitCommandEncoder` (via `start_blit_encoder`), BE `copyFromTexture:...`.
- `MetalBufferPool::allocate_buffer`: `newBufferWithLength:options:`, `setLabel:`,
  `setPurgeableState:`, `contents`, `length`. Heaps (`newHeapWithDescriptor:`, `setSize:`,
  `setHazardTrackingMode:`) are used only for protected content (`create_external_buffer` with
  protection options) [obs].
- Reading back: `getBytes:bytesPerRow:fromRegion:mipmapLevel:` in `get_average_luma`,
  `bind_overdrive` and `CAMetalTextureGetBytes`.
- Compute: only `compute_surface_apl_dimming_factor` (OLED APL) [obs]. Tile pipelines: only
  `tile_downsample_surface` and warmup. Both can be left out: no OLED features, no tile shaders.

### 1.6 Queue SPI from `new_metal_context` (sent unconditionally)
Q `setGPUPriority:`, `setBackgroundGPUPriority:`, `setSubmissionQueue:`, `setCompletionQueue:`
(dispatch queues "com.apple.coreanimation.mtl_submission" / "...mtl_completion"). [inf] Handlers
should run on the completion queue, never on the thread that called `commit`, because backboardd's
render thread holds locks the handlers take.

For reference, these are missing from Metal's own base classes too, so no Apple base would supply
them [obs, metal_classes.txt]:
- queue: `setGPUPriority:`, `setBackgroundGPUPriority:`, `setCompletionQueue:`;
- command buffer: `protectionOptions`, `setProtectionOptions:`;
- device: `registryID`, `newSamplerStateWithDescriptor:`, `newDepthStencilStateWithDescriptor:`,
  `newHeapWithDescriptor:` and the NoCopy/linear constructors;
- resource: `setPurgeableState:`, `newTextureViewWithPixelFormat:`, `setOwnerWithIdentity:`,
  `waitUntilComplete`.

### 1.7 Where M6's null sink (0/nil) is not good enough
| call | bad answer | effect |
|---|---|---|
| Q `commandBuffer` | nil | frame dropped, logged |
| CB `renderCommandEncoderWithDescriptor:` / `blitCommandEncoder` | nil | `methodForSelector:` on nil returns a NULL IMP; crash [inf] |
| Device `newTextureWithDescriptor:iosurface:plane:` | nil | display surface or layer missing ("Failed to allocate MTLTexture from IOSurface") |
| Device `newSamplerStateWithDescriptor:` | nil | wrong sampling (our encoder must then pick a default) |
| Device `newBufferWithLength:options:` / buffer `contents` | nil/NULL | CA writes vertices through NULL: crash |
| `newRenderPipelineStateWithDescriptor:error:`, `newFunctionWithDescriptor:error:`, `newLibraryWithURL:error:` | nil | `abort_with_payload` (M8) |
| CB `commitAndWaitUntilSubmitted` | NO (0) | takes the slower `waitUntilScheduled` path; works |
| CB `status` | 0 (NotEnqueued) | the completion block logs an error [inf] |
| Device `maxTextureWidth2D`/`Height2D`, `maxFragmentTextures`/`Samplers`, `maxColorAttachments`, `minConstantBufferAlignmentBytes` | 0 | no renderable IOSurface size, no texture units, broken pool alignment (come from `_MTLDevice` limits via `featureProfile`; check the values) |
| `setPurgeableState:` | 0 | fine for bring-up (return the old state, never really purge) |
| `GPUStartTime` ... | 0 | statistics only |

## 2. How the displayed surface flows

### 2.1 CoreAnimation side (unchanged by Metal) [obs]
- Allocation: `IOMFBDisplay::begin_update` -> `allocate_buffer` / `current_page_surface` ->
  `Display::allocate_surface` -> `WindowServer::IOSurface::allocate_iosurface` -> `CAIOSurfaceCreate`
  (`IOSurfaceCreate` with plane dictionaries and memory region "PurpleGfxMem"). Its pixel format comes
  from `IOMFBDisplay::framebuffer_pixel_format`.
- Compression: `CADeviceUseCompression` (MobileGestalt `ChipID`, CFPreferences
  `CAEnableIOSurfaceCompression`) and `CADeviceUseFramebufferCompression`
  (`CAEnableFramebufferCompression`). Compressed surfaces use the `&`-prefixed fourccs that our driver
  cannot read. Today's surfaces are plain `BGRA`, so this resolves to off [obs, log]. Keep it off.
- Present: `IOMFBDisplay::finish_update` -> `swap_set_layer` -> `IOMobileFramebufferSwapBegin`,
  `SwapSetLayer` (layer, IOSurface, source and destination rects), `SwapSetTimestamps`,
  `SwapSetBackgroundColor`, `SwapDirtyRegion` / `SwapActiveRegion`, `SwapSetColorRemapMode`,
  `SwapEnd`. Then `SwapWait` in `can_update_` / `finish_update`. `present_surface`,
  `finish_skylight_update` and `IOMFBFlipBook::swap_frame` use the same calls.
- Vsync: `IOMobileFramebufferEnableVSyncNotifications` + `GetVSyncRunLoopSource`.
  `IOMFBServer::vsync_callback` also calls `IOGPUDeviceSetDisplayParams` (dlsym'd from IOGPU, an AGX
  timing hint). [inf] That finds no AGX device here and does nothing.
- `CAMetalLayer`/`CAMetalDrawable` (`newTextureWithDescriptor:iosurface:plane:` with `setIsDrawable:`,
  `MTLSharedEvent`, `IOSurfaceSignalEvent`) are only for app layers that use Metal. Not M9.

### 2.2 Kernel side today (software path)
- **No Apple IOSurface.kext.** IOSurface is built into our XNU as `SweetSurface.cpp`
  (`IOCoreSurfaceRoot`, user client sels 0/4/5/9/10/11/12/13/20/27/34/35, traps 0..5). Surfaces are
  wired kernel memory mapped into each task. On ocean they are ordinary `IOBufferMemoryDescriptor`s
  (not contiguous, user mapping default-cached, kernel mapping write-combined). Topaz instead has a
  contiguous GPU pool (`sweet_gpu_pool_eligible`, boot-arg `gpu=1`) and a scanout pool. The use
  count traps are no-ops. `IOSurfaceIsInUse` reads the u64 at +0x18 of the state page, which only
  the framebuffer's hold changes.
- **SweetFramebuffer.cpp (`AppleCLCD`)**: sel 3 GetLayerDefaultSurface (the boot framebuffer
  published as a physical surface), 4 SwapBegin, 5 SwapEnd (record 0x46c: surface id per layer at
  +0x54, rects, layer mask at +0x104), 6 SwapWait, vsync notifications from a 60 Hz timer. On ocean
  there is no MDP programming. SwapEnd records the frame, and the vsync tick copies the enabled
  layers' surfaces by CPU into the panel memory at `sweetfb_hz` (default 10 Hz). A presented surface
  is held "in use" until it is replaced.
- **IOAcceleratorES**: an empty service, or with `oceanmetal=1` one with `MetalPluginName OceanMetal`.
  No user client yet. GPU access is `/dev/oceangpu` (root only, single open, physical or
  identity-SMMU addresses, synchronous submit, with asynchronous queue/wait in progress).

### 2.3 What changes for the Metal path
- The GPU writes the swap surfaces. Before the copy at the next tick, the swap must wait for the
  GPU work that wrote the surface. Ocean needs an equivalent of topaz's `surface->drawn` fence +
  `topaz_surface_drawn()` in `AppleCLCD::swap` / the copy path.
- The GPU reads app surfaces. They must be GPU-mapped (contiguous or IOVA), cleaned from the CPU
  cache before the GPU reads them, and counted "in use" while a command buffer that reads them is in
  flight. Otherwise CABackingStore (`buffer_is_unused` -> `IOSurfaceIsInUse`) reuses a buffer the GPU
  is still reading [inf].
- Nothing in the IOMFB user client ABI changes. Direct scan-out of GPU frames (no CPU copy) stays
  M10.

## 3. Synchronisation CA depends on
- **Command-buffer handlers** (all [obs]): `addCompletedHandler:` (every CB, plus timing),
  `addScheduledHandler:` (submitted callbacks, image deletion, timing), `waitUntilScheduled`,
  `waitUntilCompleted`, `commitAndWaitUntilSubmitted`. Scheduled must fire before completed, each
  exactly once, with `status` 1..3 (Enqueued, Committed, Scheduled) moving to Completed (4) or Error (5).
- **CA's render-server fences** (`EAGLServer::set_fence/test_fence/delete_fence` ->
  `MetalContext::set_fence/test_fence`) are CA's own: a hash table from fence id to a command-buffer
  serial that the completion path advances [inf: from the call graph]. There are no Metal fence
  objects.
- **Not used by the compositor** [obs: absent from QuartzCore's selector refs, metal-ca-usage.md §2]:
  `MTLFence`, `MTLEvent` encode/wait, `newSharedEvent` in the render server.
  `IOSurfaceSharedEvent`/`IOSurfaceSharedEventListener` and `notifyListener:atValue:block:` appear
  only in `CAMetalLayer` present (apps).
- **IOSurface use counts**: CA increments them while it holds a surface
  (`Render::Surface` constructor/destructor, `CAImageQueueInsertImage`) and tests `IOSurfaceIsInUse`
  for backing-store and image-queue reuse. In our kernel only the display hold feeds that counter.
- **IOMFB**: `SwapWait` before reusing a page; the kernel's hold of the presented surface.
- **GPU -> display**: none in CA (finding 2). Our driver or kernel must provide it.

## 4. Knobs for bring-up
**CA debug options** (207 names in `debug_option_env_vars` [obs]): read once by `init_debug` from
the environment, or from the CFPreferences domain `com.apple.coreanimation` (integer values,
`CFPreferencesCopyMultiple`). For backboardd (user mobile) that means `EnvironmentVariables` in
`/System/Library/LaunchDaemons/com.apple.backboardd.plist` or
`/var/mobile/Library/Preferences/com.apple.coreanimation.plist` [inf for the plist location].
**Correction (docs/m9-bringup.md §2):** `init_debug` calls `CFPreferencesCopyMultiple` only when
`CADeviceHasInternalBuild()` (`os_variant_has_internal_ui("com.apple.coreanimation")`) is true [obs];
on a customer 16.7.16 only the environment works. `--m9` payloads set it with an injected library
instead of a plist change.
Useful ones:

| option | effect for us |
|---|---|
| `CA_DISABLE_PRECOMPILED_PIPELINES` | skip the AGX pipelinelib entirely |
| `CA_DISABLE_TILE_SHADERS`, `CA_DISABLE_INPLACE_SHADERS` | stay off imageblock / tile paths |
| `CA_FORCE_GENERIC_SHADERS` / `CA_DISABLE_GENERIC_SHADERS` | fewer, larger uber-shader variants vs many specialised ones (shader-cache coverage) |
| `CA_DISABLE_FRAMEBUFFER_COMPRESSION` | no compressed swap surfaces |
| `CA_FORCE_RESOURCE_SYNC` | `finish_image` waits for completion (context flag bit 14) [obs] |
| `CA_DISABLE_ENCODER_SHARING` | read in `get/set_metal_state` (shared encoder with clients) |
| `CA_DISABLE_DIRTY_REGIONS` | full-frame redraw: simpler to verify |
| `CA_DISABLE_DETACHED`, `CA_DISABLE_ASYNCHRONOUS` | fewer IOMFB layers / async paths |
| `CA_DISABLE_ACCELERATED_HDR`, `CA_DISABLE_HDR_PREWARM`, `CA_DISABLE_APL_FILTER`, `CA_DISABLE_TONEMAPPING` | keep HDRProcessor/compute away (whether HDR_PREWARM gates the warmup block is not confirmed; its only read seen is in `ImageQueue::forward_dm`) |
| `CA_COLOR_FLUSH`, `CA_COLOR_OFFSCREEN`, `CA_COLOR_OPAQUE`, `CA_PRINT_SHADERS`, `CA_PERF_HUD` | visual and log debugging |
| `CA_DUMP_SURFACES`, `CA_DUMP_FRAMEBUFFERS` | `CAIOSurfaceWriteToFileWithSuffix` dumps (compare GPU vs SW frames) |
| `CA_ENABLE_PERF_SIGNPOSTS` | per-CB timing logs in `flush` |
| leave unset | `CA_ENABLE_MPS_BLURS`, `CA_FORCE_FP16_FRAMEBUFFER`, `CA_CAPTURE_FRAMES`, `CA_ENABLE_CACHE_DROP_HINTS` |

**Other environment variables** [obs]: `CA_ENABLE_OGL` (GLES fallback), `CA_NO_ACCEL`, `CA_ENABLE_MEMORYLESS`
(leave unset), `CA_MAX_TEXTURE_SIZE` (`iosurface_max_init`: caps the renderable IOSurface size).

**CFPreferences booleans** [obs]: `CAEnableMetalWhippet` (default on; set false so apps keep CPU
drawing and only backboardd uses the GPU), `CADynamicBackendSwitching`, `CAEnableIOSurfaceCompression`,
`CAEnableFramebufferCompression` (set false).

**Device answers that act as switches**: `deviceLinearReadOnlyTextureAlignmentBytes` 0 (no zero-copy
linear textures), `supportsTileShaders`/`supportsMemorylessRenderTargets`/`supportsExtendedXR10Formats`/
`supportsFamily:` NO, `newPipelineLibraryWithFilePath:error:` nil, `featureProfile` (drives every
`_MTLDevice` limit).

**Metal environment** (present in Metal's strings, effects not analysed): `METAL_FORCE_IMMEDIATE_SUBMISSION`,
`METAL_DEVICE_WRAPPER_TYPE` / `MTL_DEBUG_LAYER` / `MTL_SHADER_VALIDATION` (wrap our objects; avoid
during bring-up), `METAL_CAPTURE_ENABLED`.

**Kernel boot-args**: `oceanmetal=1` (publish the plugin name), `sweetfb_hz` (copy rate),
`sweetfb_nohold`, `oceanirq`, `oceansmmu`.

Note: once `MetalPluginName` is published, `CAMetalLayer init`, UIKit and every Whippet process load
OceanMetal.bundle. AppleMetalGLRenderer.bundle (GLES on Metal) is in the image too, so EAGLContext
clients would also land on our device [inf].

## 5. Prioritised checklist

### Driver (tools/oceanmetal)
1. **IOSurface textures**: `newTextureWithDescriptor:iosurface:plane:` that renders into and samples
   from the surface's own memory (via a kernel import by IOSurface id, see K1). `iosurface`/`iosurfacePlane`,
   BGRA8Unorm (+ sRGB view), R8/RG8 for `L008`/`LA08`, A8, RGBA16Float; honour the bytes per row,
   ignore `rotation` 0 / `framebufferOnly`. Report `iosurfaceReadOnlyTextureAlignmentBytes` to match the
   kernel's 64-byte row alignment.
2. **Command buffer contract** on our NSObject classes: `enqueue`, `commit`,
   `commitAndWaitUntilSubmitted` (BOOL YES), `addScheduledHandler:`/`addCompletedHandler:` (ordered,
   once each, on the queue's completion queue), `waitUntilScheduled`/`waitUntilCompleted`, `status`,
   `error`, `label`, `protectionOptions`/`setProtectionOptions:`, `GPUStartTime`/`GPUEndTime`/
   `kernelStartTime`/`kernelEndTime`. Queue: `setGPUPriority:`, `setBackgroundGPUPriority:`,
   `setSubmissionQueue:`, `setCompletionQueue:`, `setLabel:`.
3. **Display sync for bring-up**: make `commitAndWaitUntilSubmitted` (and `commit` of a CB whose
   attachment is an IOSurface) return only after the GPU finished. Replace it with the kernel fence
   (K3) later.
4. **Full render encoder state** from §1.3 (viewport, scissor, cull, winding, fill mode, depth bias,
   blend color, depth-stencil state object, visibility mode as no-op), vertex/fragment buffers with
   offsets, fragment textures + samplers (including the 4-argument SPI), indexed 16-bit draws,
   instanced draws, debug groups; real methods for the 8 IMP-cached selectors.
5. **Objects**: `newSamplerStateWithDescriptor:`, `newDepthStencilStateWithDescriptor:` (non-nil
   object; no depth attachments are ever used), `registryID` (stable non-zero).
6. **Blit encoder**: texture-to-texture copy, `generateMipmapsForTexture:` (or report it unusable via
   pixel-format capabilities [inf]), `copyFromBuffer:...toBuffer:...`.
7. **Images**: `newTextureWithBytesNoCopy:length:descriptor:deallocator:` (copy and call the
   deallocator, or wrap), `replaceRegion:...slice:...`, `newTextureViewWithPixelFormat:`, `getBytes:...`,
   3D textures for colour cubes/LUTs when filters need them, `setPurgeableState:` returning the old
   state. `deviceLinearReadOnlyTextureAlignmentBytes` = 0.
8. **Asynchronous completion**: handlers from the kernel's completion notification instead of inside
   `commit` (needs K4). Until then the synchronous path is correct but slow. Done in M10 with API 2's
   `OGPU_SUBMIT_ASYNC` + `OGPU_WAIT` (docs/metal-m10.md); `commitAndWaitUntilSubmitted` still waits for
   completion until K3.
9. **Robustness**: survive HDRProcessing.framework's `initWithDevice:config:` (find what it asks
   for, or keep it away with the HDR knobs). Log every unknown selector once.
10. Later / NO: tile pipelines, compute (APL), heaps (protected only), MPS, `CAMetalLayer` drawables and
   `MTLSharedEvent` (apps, M10+).

### Driver status (2026-12-27, offline: builds and passes check.sh, not yet run on the phone)
Implemented in `tools/oceanmetal` (cmdbuf.c, surface.c, blit.c; om_obj.h is the internal interface):
- **1 IOSurface textures**: `newTextureWithDescriptor:iosurface:plane:` for any uncompressed format
  (BGRA8 + sRGB views, R8/RG8/A8, RGBA16Float, ...), the surface's bytes per row as the pitch,
  `iosurface`/`iosurfacePlane`/`rotation` 0, `iosurfaceReadOnlyTextureAlignmentBytes` 64. With API 2 the
  surface is imported (`OGPU_IMPORT`, zero copy, `OGPU_SYNC` around GPU work). The kernel imports only
  contiguous surfaces, so CoreAnimation's ordinary surfaces fall back to a GPU copy that every commit
  refreshes from the surface's CPU mapping and writes back after the GPU wrote it. Scattered-page
  imports (K1) remove the copy without driver changes outside `om_surf_gpu`/`om_surf_sync`.
  Surfaces a command buffer uses get `IOSurfaceIncrementUseCount` until it completes.
- **2 + 3 command buffer contract**: everything listed in item 2. `commit` and
  `commitAndWaitUntilSubmitted` (YES) return after the GPU finished (M10: `commit` returns after
  queueing on API 2 kernels, docs/metal-m10.md). Handlers run in order
  (scheduled, then completed) in one work item on the queue's completion queue, or on the driver's own
  serial queue. `error` is an NSError in MTLCommandBufferErrorDomain with Metal's codes (2 Timeout, 1
  Internal for a recovery's victims and driver errors, 4 AccessRevoked while the GPU is lost, 8 OutOfMemory, 9
  InvalidResource; docs/metal-m10.md "Robustness"). Times are
  host seconds. A command buffer is a list of GPU ranges and CPU steps run in encoding order.
- **5**: `newDepthStencilStateWithDescriptor:` (object, ignored), `registryID` non-zero without a
  service, `supportsYCBCRPackedFormats12` (and the other YCbCr queries) NO, `deviceLinearReadOnlyTextureAlignmentBytes` 0,
  `setOwnerWithIdentity:` (KERN_SUCCESS). The 8 IMP-cached encoder selectors (7 plus `setDepthStencilState:`)
  are real methods that call `om_enc_hot` function pointers, which the draw code fills.
- **6 blit encoder** (CPU, in command buffer order): texture/texture (3 variants), buffer/buffer,
  buffer/texture both ways, `generateMipmapsForTexture:` (box filter for 8-bit, half and float
  formats), `fillBuffer:range:value:`; synchronize/optimize/fences are no-ops.
- **7 images**: textures 1D/2D/array/cube/3D with mipmaps, `replaceRegion`/`getBytes` with levels,
  slices and bytesPerImage, `newTextureWithBytesNoCopy:...` (copies; the deallocator runs when the
  texture is released), texture views, `setPurgeableState:` returns the old state and never purges.
- **9 HDRProcessing**: `-[HDRProcessor initWithDevice:config:]` sends `newCommandQueue`, then
  `allocateResources`, which builds `HDRBackwardDisplayManagement`/`DolbyVisionComposer`/`DolbyVisionDisplayManagement`:
  `newLibraryWithFile:error:`/`newDefaultLibrary`, pipelines from them, `newSamplerStateWithDescriptor:`,
  LUT textures (`setTextureType:`/`setDepth:`/`setArrayLength:` + `replaceRegion:...slice:...bytesPerImage:`),
  `newBufferWithLength:`/`Bytes:` + `contents` (written), `texture2DDescriptor...` + `newTextureWithDescriptor:`,
  `iosurfaceReadOnlyTextureAlignmentBytes`, `registryID` (`hasMetalDeviceChanged:`) [obs, HDRProcessing call
  sites]. The device side of all of these now returns real objects; nil libraries/pipelines/samplers
  only make the later sends go to nil. The live buffer limit is 256 (was 64), because a nil buffer
  would crash at `contents`.
- Test: `mtl-probe` M9 section (`mtl-probe: M9 PASS`), see docs/metal-m6.md.

### Kernel (refs/xnu-8796)
1. **K1 GPU-visible IOSurfaces** (done for `oceansmmu=1`, patch 2082: scattered surfaces in the GPU VA window, docs/gpu-uapi.md): an import by IOSurface id that returns a GPU address. Either
   allocate GPU-used surfaces contiguous below 4 GiB (ocean version of `sweet_gpu_pool_eligible`; the
   720x1520 swap pair is 2 × 4.7 MB plus tile overrun room) or map scattered pages through real SMMU
   page tables (docs/gpu-smmu-notes.md; 32-bit GPU VA). App surfaces need the same (a general IOVA
   mapping is the lasting answer). Finish the uncommitted `ocean_gpu_surface_import()`.
2. **K2 a client interface backboardd can open**: user `mobile`, several processes, buffers
   mappable into the task (no CPU shadows), submit with a resource list (surface ids). That is the
   IOAcceleratorES user client of the plan, or as a stopgap `/dev/oceangpu` with mode 0666 and
   multi-open.
3. **K3 GPU -> display fence** (done, patch 2084: SUBMIT2 records it, SwapEnd waits 100 ms at most): record the last submission's fence on each surface the GPU writes
   (ocean `drawn`). `AppleCLCD::swap` and the vsync copy wait for it (bounded, like
   `topaz_surface_drawn(s, 100)`).
4. **K4 completion notification** to user space (IRQ fences are on by default since 2078; the
   asynchronous queue/wait is in progress): an IODataQueue or async mach message per command buffer
   carrying start/end ticks and an error.
5. **K5 cache maintenance for shared surfaces** (done at SUBMIT2, patch 2083; lock/unlock traps still do none): clean CPU-written surfaces before the GPU reads them
   (at submit for the resource list, or on IOSurface unlock, trap 3), invalidate after GPU writes
   before cached CPU reads (lock, trap 2). The swap copy reads through the write-combined kernel
   mapping and needs no invalidate.
6. **K6 in-flight use counts**: while a command buffer that references a surface runs, raise the +0x18
   in-use counter (and make trap 0/1 real) so CA and apps do not recycle it.
7. **K7 (M10)** GPU-written frames scanned out directly, triple buffering, no CPU copy. Ocean has no
   MDP access; the step there (patch 2092, `oceanfbgpu=1`) is a GPU blit of the frame into the boot
   framebuffer queued behind the frame at SwapEnd, no CPU copy, wait or swap-side cache maintenance
   (docs/gpu-uapi.md, "The display's GPU copy").

### Suggested order on the phone
1. Driver items 1-5 + K1 + K2 stopgap. Run a standalone client that renders into a
   720x1520 BGRA IOSurface and swaps it (sel 4/5) by hand.
   That client is `tools/oceanmetal/ca-swap` (docs/ca-swap-test.md).
2. Item 3 + K3. Publish `oceanmetal=1` with `CAEnableMetalWhippet=false`,
   `CA_DISABLE_PRECOMPILED_PIPELINES=1`, `CA_DISABLE_TILE_SHADERS=1`, `CA_DISABLE_DIRTY_REGIONS=1`,
   the HDR knobs, and compression off. backboardd composites through Metal.
3. Driver items 6-8 + K4-K6: correct images, blurs and offscreens, then asynchronous frames.

## 6. IOSurface planes and formats

Collected 2026-12-28 (QuartzCore of 20H392: `CA::OGL::four_cc_to_mtl_format`, `MetalContext::update_surface`,
`is_viable_texture_from_iosurface`, `new_metal_context`; Mesa's a5xx.xml, fd5_format.c, freedreno_resource.c,
st_program.c; SweetSurface.cpp). Needed by the wallpaper poster (docs/wallpaper-statusbar.md §4: `420f`
bi-planar YCbCr, `L008` masks, `BGRA` 1326 wide at 6144 bytes per row).

### 6.1 What CoreAnimation asks for [obs]
- `new_metal_context` packs device answers into a limits word (`MetalContext` +0xa3c) that
  `four_cc_to_mtl_format(fourcc, limits)` and `update_surface` test. Bits 0x1, 0x4 and 0x8 come from
  **`supportsFamily: 1001`** (Apple1), 0x10 from `supportsFamily: 1002`, 0x20 from
  `supportsYCBCRFormats12`, 0x40 from `supportsYCBCRPackedFormats12` (sent only after
  `respondsToSelector:`). `supportsYCBCRFormats` itself is never sent by QuartzCore.
- `four_cc_to_mtl_format` (evaluated on its disassembly with no bit, each single bit and all bits set):
  `BGRA` 80, `RGBA` 70, `L008` 10 (R8Unorm), `L016` 20 (R16Unorm), `A008` 1 (A8Unorm), `LA08`/`LA88` 30
  (RG8Unorm), `RGhA` 115, `L565` 40, `RGfA` 125 for any bits. The YCbCr fourccs give a native Metal
  YCbCr format only with their bit: `420f`/`420v` 500 and `yuvs` 501 with 0x4, `2vuy` 562 with 0x8,
  `422v` 502, `444v` 503, `x420`/`xf20` 505, `x422` 506 with 0x10; else 0.
- `update_surface` loops over the planes. With bit 0x4 clear (our device: cleared by om_calimits.h, see 6.2)
  a bi-planar `420f`/`420v` surface becomes **two textures through
  `newTextureWithDescriptor:iosurface:plane:`**: plane 0 as R8Unorm (10) at the surface's width and
  height, plane 1 as RG8Unorm (30) at `IOSurfaceGetWidthOfPlane(1)` x `IOSurfaceGetHeightOfPlane(1)`
  (R16Unorm 20 / RG16Unorm 60 for the 16-bit-per-component variants [inf: the flag that picks them
  was not traced for every 10-bit fourcc]). Usage ShaderRead, 1 mip level, the surface's protection
  options. The shader converts (`FragmentShader::Spec::needs_ycbcr_matrices`, the image's
  `ycbcr_matrix` and `chroma_location`, `fc_plane_count` 2).
- `is_viable_texture_from_iosurface` returns YES at once for a surface with planes. For a one-plane
  surface it requires bytesPerRow to be a multiple of `iosurfaceReadOnlyTextureAlignmentBytes` (we say
  64), else it logs "Row bytes (%ld) not %ld aligned" and CA uploads the layer instead. So **only
  planar surfaces reach the driver with arbitrary strides and plane offsets**.

### 6.2 What the A5xx can sample [facts]
- `a5xx_tex_fmt` (a5xx.xml) has no YUV formats at all: 8/8_8/16/16_16 UNORM, RGBA8, packed, float,
  integer, ETC/DXT/RGTC/BPTC/ASTC. a6xx.xml is the first to have NV12-style planar formats.
- Mesa's fd5 has no multi-planar layout (`layout_multiplanar_resource` is set only by fd6). YUV
  images on a5xx are sampled as one R8 view and one RG8 view per plane, and the state tracker
  converts in the shader (`lower_y_uv_external`, samplerExternalOES only; freedreno_screen.c marks YUV
  formats external-only).
- TEX_CONST_2.PITCH is in bytes with PITCHALIGN derived from it (round 1: multiple of 64 bytes, field =
  cpp_shift only if the pitch is a multiple of 64 texels); TEX_CONST_4.BASE_LO is bits [31:5], so a
  texture base must be 32-byte aligned. OceanMetal uses 64 for both (one CCU/UCHE line).

**Decision: keep `supportsYCBCR*` (and every `supportsFamily:`) NO.** CA's generic path (two plane
textures + shader conversion) is exactly what the hardware and Mesa do; a YES would make CA create one
texture with Metal's 2-plane format 500 and expect the sampler to convert, which TEX_CONST cannot express.
The YCbCr queries do not even reach that path (it is `supportsFamily: 1001`, which also gates raster
order groups and other Apple-GPU features). Revisit only for an a6xx-class GPU.

**Correction (2026-12-28, boots 120-137): `supportsFamily: 1001` is YES.** The driver never
answered `supportsFamily:` itself; `_MTLDevice` answers from `featureProfile` 0, which includes Apple1
(mtl-probe printed "supportsFamily: Apple1 yes" on every boot). So CA's limits had 0x1, 0x4 and 0x8, and
every bi-planar `420f` surface was asked for as **one texture of format 500**, which
`newTextureWithDescriptor:iosurface:plane:` refuses (nil: CA draws nothing for that layer):
- SpringBoard's app-switcher snapshots: when an app goes to the background SpringBoard makes a
  503x1064 `BGRA` and then a 503x1064 `420f` (plane 0 bytesPerRow 512) of its snapshot; the switcher
  card draws the `420f` one. UI runs 08:18 and 10:28 (logs `081553`, `102534`): that surface refused
  at step 06, no card drawn; boot 137 (log
  `live-20261228-110526.txt`): 336 refusals of four such surfaces after Settings went home. The
  first SpringBoard `420f` surfaces in the logs are boot 119's, after its step 10; its step-06 card
  (a snapshot from boot 118) still drew [inf: the `420f` cache started with the sRGB artwork gamut,
  `a305b97`]. [open] Boot 137's step-06 card was a 504x1064 BGRA image texture (no refusal) and
  still black: check it again with this change.
- CollectionsPoster's 1105x1160 `420f` wallpaper layers (2081 refusals in boot 137).

**First fix, reverted (f1930cf, boots 140/141):** answering `supportsFamily:` NO for Apple1..Apple9.
Apple1 also feeds limits bit 0x100000 (`supportsNativeHardwareFP16 || Apple1`: half-precision shaders)
and 0x600000, so CA asked for `fixed_frag_lpf_cpf`, which is not in the shader cache: "newFunctionWithName:
fixed_frag_lpf_cpf: not in the library: nil", backboardd aborted twice ("Metal failed to specialize
fragment function") and the crash guard fell back to software rendering.

**Fix (om_calimits.h, surface.c):** Apple1 stays YES (every function CA asks for stays the boot-137
set), and only the three format bits Apple1 brings are cleared in CA's limits word: 0x1 (PVRTC images,
formats 160-166, refused by the driver: software decoding instead), 0x4 (`420f`/`420v`/`yuvs` native:
two plane textures instead) and 0x8 (`2vuy` native). The driver does it in place at
`new_metal_context`'s `supportsTileShaders` call, the first device call after the last store of
those bits and before anything reads them: a trampoline passes the caller's x21 (the MetalContext)
and return address to C, which checks the three instructions at the return address (`ldr w8, [x21,
#0xa3c]; cmp w0, #0; mov w9, #0x800000`, QuartzCore 20H392 at 0x188488a5c) and the context's device
(+0xb20) before clearing `0xd` at +0xa3c. Logged once per context: "CoreAnimation limits word
(om_calimits.h): cleared PVRTC / native YCbCr bits 13, was N". `OCEANMETAL_CA_LIMITS=0` leaves the
word alone (comparison). Host test: calimits-host.c (check.sh). mtl-probe's M9 device test requires
Apple1 YES, Apple2..Apple9 NO and supportsTileShaders NO; the YCBCR test has a fourth case at the
switcher's geometry (503x1064, chroma 252x532).

Compressed snapshots on disk (`SplashBoard/Snapshots/.../*.ktx`, an `AAPL` container with LZFSE
ASTC 4x4 blocks) do not reach the driver: SpringBoard has no Metal device, so ImageIO's
`ASTCTwiddler` has no texture layout, `CGImageTextureDataGetOffsetWithBlock` returns no levels and
`CA::Render::copy_image` decodes the image on the CPU. CA would only upload ASTC with limits bit 0x2
(`supportsFamily: 1002`), still NO.

### 6.3 Driver (surface.c, om_surfplan.h)
- One texture per plane: the plane's CPU base (`IOSurfaceGetBaseAddressOfPlane`), width, height and
  bytesPerRow; the descriptor may not be larger than the plane.
- The kernel import (`OGPU_IMPORT`, docs/gpu-uapi.md) maps the **whole surface** at a page-aligned GPU
  address; SweetSurface puts planes at page boundaries and rows at 64 bytes by default, but honours a
  client's `IOSurfacePlaneOffset` / `IOSurfacePlaneBytesPerRow`. The texture base is
  `import gpu_addr + plane offset`; SYNC covers the plane's bytes from that offset; the footprint check
  (docs/metal-m10.md) is per plane.
- Three outcomes (`om_surf_plan`):
  - **zero copy**: bytesPerRow % 64 == 0 and `(gpu_addr + plane offset) % 64 == 0`;
  - **copy**: bytesPerRow % 64 == 0 but the plane base is misaligned, or the kernel cannot import
    (API 1/2 scattered surfaces): a GPU buffer with the plane's pitch, refreshed at every commit;
  - **repack**: bytesPerRow % 64 != 0: a GPU buffer with pitch `align64(width * bpp)`, rows copied
    through a CPU staging buffer both ways (`om_res.gpitch`; `om_res_view` reports it, so render.c and
    compute.c need no change). Such a texture is not a colour attachment (set_rt).
  The log line of `newTextureWithDescriptor:iosurface:plane:` shows the plane offset and the reason;
  the private texture method `oceanIOSurfaceMode` returns `'i'`, `'c'` or `'r'`.
- Formats added to both emitters: R16Unorm (20) and RG16Unorm (60) (`L016`, 16-bit YCbCr planes). The
  compute emitter now derives PITCHALIGN from the real pitch as the draw emitter does, and both refuse
  a pitch that is not a multiple of 64 (the draw emitter also a base that is not 32-byte aligned).

### 6.4 Tests
- Offline (`check.sh`, `surf-host.c`): 24 plane cases (the poster's BGRA 6144, tight 5304, the swap
  surfaces, `L008` 1326x1326 / 650x684 / tight 650, `A008`, `LA08`, `L016`, `RGhA`, `420f`/`420v` 512x512
  and 1105x1160 both planes at SweetSurface's offsets, a plane at a client offset +16, a plane with a
  112-byte stride, `x420` planes): CA's plane format, import / copy / repack, the GPU pitch, and the
  TEX_CONST words (FMT, swizzle, WIDTH/HEIGHT, PITCH, PITCHALIGN, base = import + offset) against
  values from a5xx.xml; the emitter refuses the raw stride and the misaligned base; repacking both ways.
- On the phone (`mtl-probe`, SURF section, after M11; `--no-surf` skips it): 11 textures from
  `IOSurfaceCreate` (BGRA 1326x8 at 6144 and 5320, `L008` as R8 at 704 and 650 and as A8, `LA08`, `L016`,
  `420f` 112x64 plane 0 and plane 1, plane 1 at offset 8208 and with bytesPerRow 112), filled on the CPU,
  every texel sampled by `m11_sample` and compared:
  ```
  mtl-probe: SURF BGRA 1326x8 bpr 6144 (poster): surface N planes 0 plane 0 1326x8 bpr 6144 offset 0: status 4, 10608/10608 texels right, mode i: PASS
  ...
  mtl-probe: SURF 420f plane 1 at offset 8208 (copy): ... mode c: PASS
  mtl-probe: SURF PASS
  ```
- Boot 103 ran it: every one-plane case PASS; the four planar cases failed only because the kernel
  put each plane's bytesPerRow at the wrong offset of the framework's plane record (read as 0, so
  `newTextureWithDescriptor:iosurface:plane:` refused the plane). Fixed in the kernel (xnu 2091).
- `surf-host.c` also has xnu 2091's default planes of a 720x1520 `420f`/`420v` (plane 0 Y 720x1520
  bpr 768 at 0, plane 1 CbCr 360x760 bpr 768 at 1179648): both zero copy, pitch 768.

### 6.5 How CoreAnimation draws a `420f` layer [obs]

Collected 2026-12-28 from QuartzCore of 20H392 (`MetalContext::update_surface`, `MetalContext::draw`,
`Render::iosurface_ycbcr_matrix`, `Render::iosurface_chroma_location`, `Surface::chroma_location`)
and the AIR of default.metallib's `fixed_vert_lph_spc` / `fixed_frag_lph_cpf` and of the pipelinelib's
pre-specialised `frag.TimgA2Xhfc_Iybr` (pipelinelib function 141).

- **The driver side is the plane path of 6.3** (no change needed): two textures of the same surface,
  plane 0 R8Unorm and plane 1 RG8Unorm, each an `OGPU_IMPORT` of the whole surface (API 3 imports the
  same surface twice) with the texture base at `gpu_addr + plane offset`. xnu 2091's offsets are 16 KB
  pages and its rows 64-byte multiples, so both planes of every default `420f`/`420v` are zero copy.
- **Image function.** `update_surface` makes a bi-planar YCbCr surface one image with image function 20
  (`ybr`; 35 `y3p` for tri-planar), plane count 2, and stores in the `MetalImage` the matrix code
  (+0x39 bits 0-3), the depth code (+0x39 bits 4-5: 1 for 8 bits, 2 for 10) and the chroma location
  (+0x3a bits 0-2). The fragment set is `fixed_frag_lph_cpf` (float colour): `fc_image_function0` 20,
  `fc_plane_count0` 2, `fc_texcoord_count0` 2, `fc_has_image_0A/0B` 1, `fc_has_lod_bias` 1,
  `fc_has_ycbcr_matrix` 1, texture function 1, blend 54. The pipelinelib's `PBGRAXm_TimgA2Xhfc_Iybr`
  pairs it with `VfxU200Xh` (`fixed_vert_lph_spc`, texcoord counts 2 / 0) and **no blending** (no
  `Bsov`).
- **Bindings** (the specialised AIR's argument table): FS texture 3 `img_tex_0A` = Y, texture 5
  `img_tex_0B` = CbCr, sampler 0 `img_samp_0` (both planes), buffer 2 `lod_bias` (float), buffer 3
  `ycbcr_matrix` (half4 pointer), buffer 1 the uniforms (unused). VS buffer 2 the MVP, buffer 3
  `texture_matrix` (float4 per image: texcoord0A = scale.xy * texcoord0 + offset.zw), buffer 4
  `chroma_matrix` (float4 per image: texcoord0B = scale.xy * texcoord0A + offset.zw; it carries the
  chroma siting; MetalContext::draw copies it from the gstate, the code that fills it was not traced
  [inf]).
- **The conversion** (`frag.TimgA2Xhfc_Iybr`): Y = sample(img_tex_0A, texcoord0A).r, (Cb, Cr) =
  sample(img_tex_0B, texcoord0B).rg, both with `lod_bias`; with m the three half4 of `ycbcr_matrix`,
  rgb = clamp(m[0].xyz * Y + (m[0].w, m[1].x, m[1].y) * Cb + (m[1].z, m[1].w, m[2].x) * Cr +
  (m[2].y, m[2].z, m[2].w), 0, 1), alpha 1.
- **The matrix.** `MetalContext::draw` (when `needs_ycbcr_matrices`) allocates FS buffer 3 for both
  images (12 halves each with `_lph`, 12 floats otherwise) and fills image i from its matrix code m
  and depth code d: d and m non-zero, a 16-entry table indexed `(m - 1) * 2 + (d - 1)`; else a
  9-entry table indexed m (entry 0 the identity). `iosurface_ycbcr_matrix`: m = 1 (BT.601) when
  `IOSurfaceGetYCbCrMatrix` fails or answers 7, 3 (BT.709) for 1, 5 (BT.2020) for 9, plus 1 for the
  full-range fourccs (`420f`, `422f`, `444f`, `xf20`, ...). So an untagged `420f` is **BT.601 full
  range** (m 2), an untagged `420v` **BT.601 video range** (m 1). The 8-bit entries are the ITU-R
  equations with offsets 16/255 (Y, video) and 128/255 (chroma), scales 255/219 and 255/224 (video);
  CA's coefficients differ from Kr/Kb-derived ones by under 0.4 % (e.g. 601 full B from Cb 1.7653
  instead of 1.772).
- **Chroma location** (no chroma-location attachment on the surface): code 2 for even matrix codes
  (full range), 1 for odd ones (video range) [inf: 1 = Left, 2 = Center, the first two of the six
  `kIOSurfaceChromaLocation` strings `iosurface_chroma_location` compares]; with any code but 2,
  `update_surface` rounds the luma width down to even.
- **Variants.** The plain layer, `TimgA2Xhfc_Iybr/A1`, was already in cavariants.py's adreno set (and
  its vertex set in the enumerated space). `tools/metalsh/ca-ycbcr.variants` (passed by
  `mkcache-m11.sh`) adds the YCbCr forms of the other A1 image-layer sets CA uses for BGRA layers:
  `Tcim`, `Topa`, `Tmua` with `Icir`/`Isqr`/`Isup` [inf: derived by the rule that turns
  `TimgA2Xhf_Isrc/A1` into the recorded `TimgA2Xhfc_Iybr/A1` bit for bit]. All five compile with
  air2ir3 (70 to 160 dwords). Anything else still draws through the generic fallback.
- **Test** (`mtl-probe`, YCBCR section after the CA frame test, `--no-ycbcr` skips it;
  `mtl-probe-ycbcr.c`): `IOSurfaceCreate` with only width 720, height 1520 and the fourcc; checks the
  default planes, makes the R8 / RG8 plane textures (both must be `'i'`), fills a Y ramp and
  2x2-constant chroma, draws one full-target quad through `VfxU200Xh` + `TimgA2Xhfc_Iybr/A1` from
  QuartzCore's default.metallib with CA's bindings, a nearest sampler, identity texture / chroma
  matrices and the matrix in CA's layout (from the ITU-R coefficients), into a 720x1520 BGRA8
  IOSurface, and compares every pixel with a CPU reference (±3/255, alpha 255). Cases: `420f` BT.601
  full, `420v` BT.601 video, `420v` BT.709 video. Expected:
  ```
  mtl-probe: YCBCR: '420f' / '420v' IOSurfaces drawn through CoreAnimation's YCbCr image-layer pipeline (TimgA2Xhfc_Iybr/A1 + VfxU200Xh) into BGRA8, against a CPU BT.601 / 709 reference
  mtl-probe: YCBCR 420f 720x1520 BT.601 full range: Y 720x1520 bpr 768 offset 0 mode i, CbCr 360x760 bpr 768 offset 1179648 mode i; status 4, 1094400/1094400 pixels right (max error E): PASS
  mtl-probe: YCBCR 420v 720x1520 BT.601 video range: ... PASS
  mtl-probe: YCBCR 420v 720x1520 BT.709 video range: ... PASS
  mtl-probe: YCBCR PASS
  ```
  Not yet run on the phone (needs a boot with xnu 2091).
- **Boot 111** ran it: the planes are right (2 planes, Y bpr 768 at 0, CbCr 360x760 bpr 768 at
  1179648, both `'i'`), the colours not: 3718 / 3524 / 4678 of 1094400 pixels right, first wrong
  pixel (0, 0) 0xff008700 / 0xff008800 / 0xff004d00 against 0xff004200 / 0xff003900 / 0xff001900.
  Offline, the three counts equal **exactly** the pixels whose reference is within 3/255 of the
  matrix applied to Y = Cb = Cr = 0, and the logged pixels are that value (BT.601 full: G = 0.531,
  video: 0.532, BT.709 video: 0.302); with Cr = 0 only, Y = 0 only, swapped Cb/Cr or the Y plane read
  as CbCr the counts differ by thousands. So the conversion (the matrix layout in FS buffer 3, its
  halves, the video-range offsets, lod_bias, the reference and its BGRA order) is right and **both
  plane textures sample as 0**. The compiled shader (cache entry of TimgA2Xhfc_Iybr/A1) is as the AIR:
  `samb` of t#3 at texcoord0A and t#5 at texcoord0B with s#0 and bias c0.x, the matrix halves from
  c4.x..c5.y, three `mad.f16` chains. Same symptom as the CA frame timing test in that boot
  (TimgA2Xhf_Isrc/A1: transparent black = the clear colour under source-over): both are
  `fc_framebuffer_fetch` uber sets (OSC_F_FB_FETCH, `fb_fetch_tex` 30), so their textures go through
  the emitter's indirect descriptor table in render.c's arena, unlike M8 `tex` (direct
  CP_LOAD_STATE4, PASS). The test now also prints how many pixels equal the all-zero input's colour
  and the first wrong pixel's Y/Cb/Cr.
