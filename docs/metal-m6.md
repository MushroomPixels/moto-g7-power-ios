# M6: a standalone Metal client on the Adreno 506

Status 2026-12-27: implemented in `tools/oceanmetal`, builds and passes `check.sh` offline. Not yet
run on the phone. Boot 83 ran the step-1 skeleton: the direct path works there
(`MTLCreateSystemDefaultDevice()` returns `OceanMTLDevice`, "Adreno 506 (ocean)").

## What Metal itself calls (dyld cache 20H392, and the phone in boot 83)
- `MTLAddDevice`: `conformsToProtocol:` (MTLDevice, MTLDeviceSPI), `allowLibrariesFromOtherPlatforms`,
  `initLimits` (calls `featureProfile`, `maxBufferLength`, `argumentBuffersSupport`) and
  `initFeatureQueries` (`initGPUFamilySupport` -> `featureProfile`; `MTLDeviceFeatureQueries
  initWithDevice:` / `validate` do nothing with the device). In boot 83 only `featureProfile`
  (3 call sites) and `maxBufferLength` reached the device. The others are Metal's own methods or
  zero stubs.
- `-[_MTLDevice init]` (our `initWithAcceleratorPort:` calls it) uses `NSBundle mainBundle`,
  `initSerializationPaths` and a resource-list object. It sends nothing to subclass methods.
- The descriptor classes (`MTLRenderPassDescriptor`, `MTLTextureDescriptor`,
  `MTLRenderPipelineDescriptor` and their `*Internal` versions and attachment arrays) never call
  the device. `+renderPassDescriptor` and `+texture2DDescriptorWithPixelFormat:...` are only
  alloc/init plus setters. One check matters: `-[MTLRenderPassColorAttachmentDescriptorInternal
  setTexture:]` runs `conformsToProtocol:` against `MTLTextureImplementation` when Metal
  validation is on, and reports a failure if it is missing. That is why our texture class adopts
  `MTLTexture` and `MTLTextureImplementation`.
- `-[_MTLDevice newCommandQueue]` forwards to `newCommandQueueWithDescriptor:`, which is a nil
  stub in `_MTLDevice`. We override all three queue constructors.

## Objects (tools/oceanmetal/objects.c, cmdbuf.c, surface.c, blit.c)
These are plain NSObject subclasses created at load time. Each has one `_om` ivar that points to
a C struct, and each adopts the matching Metal protocol. A selector a class does not implement is
logged once and forwarded to the null sink, which returns 0 or nil.

| class | implemented |
|---|---|
| OceanMTLDevice (added) | newCommandQueue, newCommandQueueWithMaxCommandBufferCount:, newCommandQueueWithDescriptor:, newBufferWithLength:options:, newBufferWithBytes:length:options:, newTextureWithDescriptor:, newTextureWithDescriptor:iosurface:plane:, newTextureWithBytesNoCopy:length:descriptor:deallocator:, newDepthStencilStateWithDescriptor:, newRenderPipelineStateWithDescriptor:error:, the YCbCr/tile/memoryless/XR supports* queries (NO), deviceLinearReadOnlyTextureAlignmentBytes (0), iosurfaceReadOnlyTextureAlignmentBytes (64), private `oceanOpenGPUWithTimeout:` |
| OceanMTLCommandQueue | commandBuffer, commandBufferWithUnretainedReferences, commandBufferWithDescriptor:, (set)GPUPriority, (set)BackgroundGPUPriority, (set)CompletionQueue, (set)SubmissionQueue, insertDebugCaptureBoundary, finish |
| OceanMTLCommandBuffer | renderCommandEncoderWithDescriptor:, blitCommandEncoder(WithDescriptor:), commit, commitAndWaitUntilSubmitted, enqueue, waitUntilCompleted, waitUntilScheduled, addCompletedHandler:, addScheduledHandler:, status, error, errorOptions, logs, commandQueue, retainedReferences, (set)ProtectionOptions, kernelStartTime, kernelEndTime, GPUStartTime, GPUEndTime, push/popDebugGroup, presentDrawable: (no-op), encodeSignalEvent/WaitForEvent (no-op) |
| OceanMTLBlitCommandEncoder | copyFromTexture: (3 forms), copyFromBuffer:...toBuffer:, buffer <-> texture copies, generateMipmapsForTexture:, fillBuffer:range:value:, synchronize*/optimize*/fences (no-ops), endEncoding (all CPU, at commit in encoding order) |
| OceanMTLDepthStencilState | readsDepth/writesDepth/readsStencil/writesStencil (NO); from newDepthStencilStateWithDescriptor: |
| OceanMTLRenderCommandEncoder | setRenderPipelineState:, drawPrimitives:vertexStart:vertexCount:(instanceCount:), endEncoding, push/popDebugGroup, insertDebugSignpost:; CoreAnimation's IMP-cached selectors and setDepthStencilState: as methods that call the `om_enc_hot` table (surface.c) |
| OceanMTLBuffer | contents, length, gpuAddress, resourceOptions, storageMode, cpuCacheMode, allocatedSize, didModifyRange:, setPurgeableState: |
| OceanMTLTexture | width, height, depth, pixelFormat, textureType, usage, storageMode, mipmapLevelCount, sampleCount, arrayLength, gpuAddress, replaceRegion:mipmapLevel:(slice:)withBytes:..., getBytes:...fromRegion:mipmapLevel:(slice:), isFramebufferOnly, iosurface, iosurfacePlane, parentTexture, newTextureViewWithPixelFormat: (3 forms), setPurgeableState:, setOwnerWithIdentity:, protectionOptions, rotation, swizzle, waitUntilComplete |
| OceanMTLRenderPipelineState | (holds the built-in pipeline) |
| all of them | label, setLabel:, device, dealloc |

- **Memory.** (M6 as written; M10 replaced this with `OGPU_MAP`ped memory and asynchronous submits on
  API 2 kernels and keeps it as the fallback: docs/metal-m10.md.)
  `/dev/oceangpu` has no mmap (`d_mmap = eno_mmap`). Each buffer and texture
  therefore has a CPU shadow (`calloc`) plus an `OGPU_ALLOC` allocation, which is created lazily
  once the GPU is open. `contents` returns the shadow. `res_flush()` / `res_invalidate()` are the
  only two places that copy data (`OGPU_WRITE` / `OGPU_READ`). A commit flushes every live buffer
  and any render target the CPU changed, submits, then reads the render targets back. To move to
  the planned kernel mmap: map in `res_gpu()`, point `r->cpu` at the mapping and set `r->mapped`.
  Both sync functions then become no-ops or cache maintenance; nothing else changes.
- **Execution.** `OGPU_SUBMIT` waits for the GPU, so `commit` runs the whole command buffer on the
  calling thread (2 s timeout per GPU range) and sets the status to Completed (4) or Error (5)
  before it returns. A command buffer is a list of GPU ranges (the IB the render encoder fills) and
  CPU steps (blits), run in encoding order. The scheduled and then the completed handlers run in one
  work item on the queue's completion queue (or the driver's serial queue), after `commit` changed
  the status. `waitUntilCompleted` waits only if another thread is committing. Submits are
  serialised by one lock. Details: the comment at the top of cmdbuf.c.
- **Textures** (surface.c): 1D/2D/array/cube/3D, mipmaps, uncompressed formats. Layout: levels one
  after another, the images of a level one after another, rows 64-byte aligned. IOSurface textures
  use the surface's memory (API 2 import, else a GPU copy refreshed at each commit); see the comment
  at the top of surface.c.
- **GPU memory.** The ctl buffer (3 pages) holds the scratch page, the M5 VS and the M5 FS. The
  ring (256 KB) holds 16 one-page clear-color FS slots and the IB at 0x10000 (48 K dwords, about
  85 draws per command buffer).
- **Rendering** (`om_pm4.h`). This is a C version of `tools/oceangpu/gen-tri.py` (Mesa freedreno
  a5xx sequence and a5xx.xml registers, MIT). `pm4-check.py`, run from `check.sh`, checks that it
  emits the same 575 dwords as gen-tri.py for both of its targets (256x256 RGBA8 and 720x720
  BGRA8), and that the embedded shader words equal `build/oceangpu/tri-{vs,fs}.bin`. Every draw is
  the full sequence: restore, sysmem prep, state, draw, flushes.
  - **loadAction Clear** draws the M5 triangle with the viewport scaled to cover the target
    (XSCALE 2W, YOFFSET 0, YSCALE -H; the scissors crop it). The FS is the M5 FS with its four
    `mov` immediates (dwords 0, 2, 4, 6) replaced by the clamped clear color.
  - **Pipeline.** `newRenderPipelineStateWithDescriptor:error:` with no vertex or fragment function
    returns the built-in M5 triangle pipeline. With functions it returns nil, because the driver
    has no compiler yet.
  - **Target formats.** BGRA8Unorm uses color swap WXYZ; RGBA8Unorm uses WZYX. 2D only, 1 mip,
    1 sample, up to 4096x4096 and 16 MB. The pitch is the width times 4, rounded up to 64 bytes.

## Running on the phone
`tools/oceanmetal/build.sh`, then
`sudo tools/ocean-ogpu-install.sh IMG build/oceangpu/ogpu-test build/oceanmetal`. The launchd job
then runs `/usr/local/bin/mtl-probe --delay=60` as root at boot, with output on `/dev/console`.
By hand (root): `mtl-probe --stdout`. Options are `--gpu-wait=S` (default 600), `--no-m6` and
`--no-direct`. `/dev/oceangpu` is single-open, so ogpu-test and ogpu-pipe must not be running at
the same time. Expected lines:

```
oceanmetal[.. mtl-probe]: /dev/oceangpu open: chip 0x5000600, gmem 0x..., ctl at 0x..., ring at 0x...
mtl-probe: M6 buffers: newBufferWithLength:65536 length 0x10000 gpuAddress 0x... contents[0] 0xc0ffee; newBufferWithBytes: length 0x10 contents[3] 0x44444444: ok
mtl-probe: M6 clear: replaceRegion/getBytes round trip ok
oceanmetal[.. mtl-probe]: commit: 1 draws, 575 dwords, SUBMIT ok seq N rbbm 0x...: Completed
mtl-probe: M6 clear: status 4, completed handler calls 1, 65536/65536 pixels 0xff3366cc (+-1), untouched 0, pixel[0] 0xff3366cc: PASS
oceanmetal[.. mtl-probe]: commit: 2 draws, 1150 dwords, SUBMIT ok ...: Completed
mtl-probe: M6 triangle: status 4, 32768/32768 triangle pixels 0xffff8000 (+-1), 32768/32768 background 0xff000000, wrong 0, apex row 0 pixel[128] 0x...: PASS
mtl-probe: M6 PASS
mtl-probe: M9 command buffer: enqueue status 1, commitAndWaitUntilSubmitted YES, status 4, error nil, handlers scheduled,completed,completed in order, late handler ran, kernel/GPU times ordered, GPU priority 1: PASS
mtl-probe: M9 device: newDepthStencilStateWithDescriptor: = 0x... (OceanMTLDepthStencilState), registryID 0x..., deviceLinearReadOnlyTextureAlignmentBytes 0, iosurfaceReadOnlyTextureAlignmentBytes 64, supportsYCBCRPackedFormats12 NO, supportsFamily: Apple1 YES, Apple2..Apple9 YES 0, supportsTileShaders NO: PASS
mtl-probe: M9 IOSurface: id N bytesPerRow 3072 allocSize 4669440
oceanmetal[.. mtl-probe]: newTextureWithDescriptor:iosurface:plane: type 2 format 80 720x1520 mips 1 usage 0x5 surface N 'BGRA' plane 0 720x1520 bytesPerRow 3072
oceanmetal[.. mtl-probe]: OGPU_IMPORT of IOSurface failed (not contiguous, or imported twice): copying it at each commit; surface id 0x...
mtl-probe: M9 IOSurface: newTextureWithDescriptor:iosurface:plane: = 0x... (OceanMTLTexture), sRGB view 0x... (OceanMTLTexture)
oceanmetal[.. mtl-probe]: commit: 1 draws, 575 dwords, SUBMIT ok seq N rbbm 0x...: Completed
mtl-probe: M9 IOSurface clear: status 4, 1094400/1094400 surface pixels 0xff3366cc (+-1), untouched 0, pixel[0] 0xff3366cc, width/height/iosurface/view ok: PASS
mtl-probe: M9 blit texture->texture: status 4, 65536/65536 pixels 0xff3366cc: PASS
mtl-probe: M9 blit buffers/mipmaps: status 4, copy+fill ok, mipmapLevelCount 3, level 2 pixel 0x80808080: PASS
mtl-probe: M9 PASS
```

The OGPU_IMPORT line appears only with an API 2 kernel and a surface that is not physically
contiguous (the usual case). With the dev payload (docs/dev-payload.md) mtl-probe loads the bundle
from `$OCEANMETAL_BUNDLE` when that is set (the payload sets it), else from
`/System/Library/Extensions/OceanMetal.bundle`.

## Known gaps
- No shader compiler: the only pipeline is the built-in M5 triangle. Vertex buffers, textures,
  samplers, blending, viewport and scissor setters are not implemented; they are logged and
  forwarded to the null sink. A draw other than Triangle 0..3 fails the command buffer.
- The clear is a draw, not a blit or GMEM clear. Store actions are ignored (sysmem always
  stores). Only color attachment 0 is used; depth and stencil are ignored.
- Data goes through copies instead of mmap: every live buffer is uploaded at every commit, and
  targets are read back after it. (Fixed by M10 on API 2 kernels.)
- Command buffers are synchronous (handlers asynchronous; asynchronous since M10) and have no fences or events;
  `presentDrawable:` and drawables are not implemented. Blits run on the CPU.
- Not exercised: concurrency (one lock), more than 256 live buffers, and the logging path in
  sandboxed clients. The cover-viewport clear and the on-GPU result have not been checked on the
  hardware yet.
