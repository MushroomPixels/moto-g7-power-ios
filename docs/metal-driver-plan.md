# Metal driver for the Adreno 506: design and milestones

Built from docs/metal-driver-re.md (how Metal loads a driver), docs/metal-ca-usage.md (what
CoreAnimation uses), docs/metal-shader-path.md (AIR -> ir3 compiler) and the working kernel GPU
path (PORTING-PLAN.md, M1-M5). Status 2026-12-27: design; compiler PoC compiles CoreAnimation's
shaders offline; nothing of the driver runs yet.

## Shape
- **Discovery:** our kernel's `IOAcceleratorES` service gets `MetalPluginName = OceanMetal` and
  `MetalPluginClassName = OceanMTLDevice`. Metal loads `/System/Library/Extensions/OceanMetal.bundle`
  and calls `[[OceanMTLDevice alloc] initWithAcceleratorPort:]`.
- **User space ("own route"):** `OceanMTLDevice` subclasses Metal's `_MTLDevice` directly (not
  Apple's IOGPU classes), with our own queue, command buffer, encoder, buffer, texture, sampler,
  library/function and pipeline classes. No iOS SDK on the build machine: the classes are created
  at load time through the Objective-C runtime API (`objc_allocateClassPair`, `class_addMethod`,
  `class_addProtocol`) from C, linked against stub `.tbd` files, as tools/oceangpu already does
  for libSystem.
- **Kernel:** /dev/oceangpu API 2 (docs/gpu-uapi.md, patch 2080): several clients that each own
  their buffers (freed at close or on a crash), buffers mapped into the process (`OGPU_MAP`, for
  `MTLBuffer.contents`) at a stable GPU address (SMMU identity map), async submits with fence waits
  that sleep on the GPU interrupt (`OGPU_SUBMIT_ASYNC` / `OGPU_WAIT`), and imports of contiguous
  IOSurfaces and the framebuffer. Open needs root or the `com.ocean.gpu` entitlement. It uses ioctls,
  not an IOKit user client, because xnu's mmap() refuses character devices; gpu-uapi.md has the
  reasons. Still open: a GPU VA allocator for scattered IOSurfaces (designed in gpu-uapi.md), and
  whether backboardd, which runs as mobile, can carry the entitlement.
- **Shaders:** tools/metalsh/air2ir3 (AIR -> NIR -> ir3). First ahead of time on the PC for
  CoreAnimation's known functions, keyed by the metallib HASH tag + function-constant values,
  shipped as a cache file the driver loads; later cross-compiled into the bundle for runtime
  compiles. Imageblock/tile shaders and raster order groups are reported unsupported; framebuffer
  fetch works by reading the render target as a texture (we render in sysmem/bypass mode).
- **Render back end:** the hand-built PM4 stream generator (tools/oceangpu/gen-tri.py) grows into
  a state emitter for the Metal pipeline/encoder state CoreAnimation uses (BGRA8 and RGBA16F
  targets, fixed-function blend, scissor/viewport, vertex buffers, textures/samplers; no depth,
  no MSAA).

## Milestones
- **M6** Standalone client: `MTLCreateSystemDefaultDevice()` returns our device; a command buffer
  with a render pass clears a texture; then the M5 triangle through Metal objects.
- **M7** A real CoreAnimation shader on the GPU: an air2ir3-compiled pipelinelib vertex/fragment
  pair renders through our back end and matches a CPU reference (LLVM JIT of the same AIR).
- **M8** QuartzCore's `default.metallib` loads through our library class and its pipelines come
  from the AOT cache; backboardd's `new_metal_context` succeeds (with `CAEnableMetalWhippet` off,
  so apps keep CPU CG drawing at first).
- **M9** backboardd composites the UI on the GPU into IOSurfaces our framebuffer driver presents.
- **M10** Smooth: GPU interrupts instead of polling, SMMU isolation, GPU clock scaling up to the
  Adreno 506's top rate with the CX vote via RPM, triple buffering, direct scan-out of finished
  surfaces instead of CPU copies.

## Order of risk
1. The size of `_MTLDevice`'s required method surface (MTLDeviceSPI) Metal itself calls before
   CoreAnimation: answered by a logging stub device (M6, first step).
2. Shader correctness on hardware (M7).
3. Performance of CoreAnimation's uber-shaders on an A506 (22k-instruction generic variant).
