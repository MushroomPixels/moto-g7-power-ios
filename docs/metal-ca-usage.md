# Which Metal CoreAnimation uses (iOS 16.7.16 / 20H392): the subset for an Adreno 506 driver

Collected 2026-12-27 by static analysis on the PC. Sources: this build's dyld shared cache
(`QuartzCore`, `Metal`, symbols from the `.symbols` file), `QuartzCore.framework` shader files from
`build/iosroot-phone.img`, `/usr/libexec/backboardd`, and the phone logs `device-info/logs/live-*.txt`.
This file has names and facts only. It contains no Apple code.

Labels: **[obs]** means seen directly in the binary or files (a call site, a constant, a string). **[inf]** means
inferred from those facts and not checked on the phone.

Tools, all git-ignored under `build/metalre-ca/`:
- `ca.py`: selector refs and class refs.
- `syms.py`: local symbols from `.symbols`, plus the image symtab and imports.
- `calls.py` + `resolve.py`: BL call sites mapped to `objc_msgSend$sel` stubs and imports.
- `selloads.py`: selectors loaded directly, used for `methodForSelector:` IMP caching.
- `dis.py`: rizin disassembly with symbol, selector and CFString notes. Run rizin with `-n`.
- `xref.py`: string xrefs.
- `dicts.py`: constant NSDictionaries.
- `metallib.py`: metallib function list.
- Extracted files are in `build/metalre-ca/root/`.

## 1. How CoreAnimation picks its renderer

### Where the server renders [obs]
- backboardd runs the render server. Its own Metal calls are only `MTLSetShaderCachePath` and
  `MTLMakeShaderCacheWritableByAllUsers`. All drawing runs in QuartzCore's `CA::WindowServer` inside
  backboardd.
- The display server class for IOMFB displays is `CA::WindowServer::EAGLServer`. The name is historical; it
  is used for Metal too. Its constructor calls `EAGLServer::renderer()` once.
- `EAGLServer::renderer()` tries three renderers in this order:
  1. **Metal.** It calls `CAMetalContextCreate()`. If that returns a device, it calls
     `CA::OGL::new_metal_context(..., MetalPriority 4, "com.apple.coreanimation.EAGLServer")` and creates a
     `CA::OGL::Renderer` on it. `IOMFBDisplay::get_ctx` and `VirtualServer::renderer` use the same pattern.
  2. **OpenGL ES 3.** This step runs only when the Metal device is nil and the flag `enable_ogl` is set.
     - `enable_ogl` defaults to 1. Env `CA_ENABLE_OGL=0` turns it off.
     - It runs `[[EAGLContext alloc] initWithAPI:3 properties:]`, then API 2 if that fails.
     - It requires `-[EAGLContext API] == 3`. Then it builds `CA::OGL::GLESContext` and a `Renderer`. GLES2
       is not accepted.
  3. **Software.** If both fail, `Server::render_update` and `Server::render_surface` use
     `Server::sw_renderer()` (`CA::OGL::SWContext`). It logs "CoreAnimation: Failed to initialize Metal or
     OpenGLES contexts!". This is what the phone does today.
- `CAMetalContextCreate()` runs a dispatch_once block once per process:
  - It polls `IOServiceGetMatchingServices(IOServiceMatching("IOAcceleratorES"))` up to 300 times, with
    `usleep(100000)` between tries (30 s).
  - It then returns `MTLCreateSystemDefaultDevice()`.
  - Our empty `IOAcceleratorES` (SweetFramebuffer.cpp) removes the wait. Metal skips that service because it
    has no `MetalPluginName`/`MetalPluginClassName`, so the device is nil.
- How Metal discovers a device [obs, strings in Metal.framework]:
  - `MTLRegisterDevices` reads `MetalPluginName` and `MetalPluginClassName` from `IOAcceleratorES`.
  - It loads `/System/Library/Extensions/<MetalPluginName>.bundle`.
  - The new device must conform to `@protocol(MTLDevice)` and `@protocol(MTLDeviceSPI)`.
  - Metal provides a `_MTLDevice` base class, which also implements `newLibraryWithURL:error:`.
- **Today's logs [obs]:**
  - `SWEET FB: empty IOAcceleratorES published (no 30 s wait in CAMetalContextCreate)`.
  - backboardd and SpringBoard match `IOAcceleratorES` (found) and `AGXAccelerator` (none).
  - cfprefsd fails to read `com.apple.Metal.plist` (ENOENT).
  - There are no CoreAnimation os_log lines in the captures. The SW path is inferred from the absence of a
    device, not from a log line.

### Switches that force or disable things [obs]
| Name | Kind | Effect |
|---|---|---|
| `CA_ENABLE_OGL` | env | GLES fallback on/off (default on) |
| `CA_NO_ACCEL` | env | turns off `CA::CG::AccelQueue` (accelerated CG backing-store drawing) |
| `CAEnableMetalWhippet` | CFPreferences app bool | default **true**. CG drawing ("Whippet", `CA::CG::AccelRenderer`) through `CAMetalContextCreate` + `new_metal_context(..., 0xd, ..., priority 3)` in app processes |
| `CADynamicBackendSwitching` | CFPreferences app bool | Whippet backend switching |
| `CA_ENABLE_MEMORYLESS` | env | memoryless render targets (only if `supportsMemorylessRenderTargets`) |
| `CA_DISABLE_PRECOMPILED_PIPELINES`, `CA_DISABLE_TILE_SHADERS`, `CA_DISABLE_INPLACE_SHADERS`, `CA_FORCE_GENERIC_SHADERS`, `CA_DISABLE_GENERIC_SHADERS`, `CA_ENABLE_MPS_BLURS`, `CA_ENABLE_CACHE_DROP_HINTS`, `CA_DISABLE_FRAMEBUFFER_COMPRESSION`, `CA_FORCE_FP16_FRAMEBUFFER`, `CA_CAPTURE_FRAMES`, `CA_METAL_IMAGE` | env (debug-option table) | shader and pipeline choices |

[inf] Bring-up order for a new driver:
1. Leave `IOAcceleratorES` without `MetalPluginName` (SW renderer).
2. Test the driver with a standalone client, for example `CARenderer _initWithMTLTexture:` or a test app.
3. Only then publish `MetalPluginName`.

Two cautions:
- Once a device appears, every process gets it. App processes also start Whippet. You can set
  `CAEnableMetalWhippet=false` (global preferences) until the driver is solid.
- A crash in `new_metal_context` takes down backboardd.

### What `new_metal_context` asks the device [obs]
The order follows the code. Values come from `mov w2,#imm` at each call.
- `[queue device]` if a queue is passed in (assert "!shared_context || !queue").
- `newCommandQueue`, with labels "com.apple.coreanimation.command-queue" and "CoreAnimation Renderer".
  SPI on the queue: `setGPUPriority:`, `setBackgroundGPUPriority:`, `setSubmissionQueue:`,
  `setCompletionQueue:` (dispatch queues "com.apple.coreanimation.mtl_submission" and
  "com.apple.coreanimation.mtl_completion").
- `[MTLRenderPassDescriptor renderPassDescriptor]`, and `newDepthStencilStateWithDescriptor:` with a default
  `MTLDepthStencilDescriptor`.
- `supportsMemorylessRenderTargets`, plus `getenv("CA_ENABLE_MEMORYLESS")`.
- `MTLCaptureManager sharedCaptureManager`, `newCaptureScopeWithCommandQueue:`, `supportsDestination:2`.
  These are Metal-side.
- `minConstantBufferAlignmentBytes`.
- **`[NSBundle bundleWithIdentifier:@"com.apple.QuartzCore"] URLForResource:@"default" withExtension:@"metallib"`
  → `newLibraryWithURL:error:`. A nil result is fatal:** it logs "Metal failed to load library", then
  `abort_with_payload` and `brk`.
- `pathForResource:@"default" ofType:@"pipelinelib"` → `newPipelineLibraryWithFilePath:error:` (SPI).
  - A nil result is **not** fatal. It logs "Metal failed to load pipeline library".
  - Then it calls `setDisableRunTimeCompilation:1` on it.
  - This step is skipped for GPU capture, via a feature flag, on "unsupported hardware", or via a debug option.
- `supportsFamily:` arguments:
  - 1001 (Apple1). Its result gates the ROG/Apple-only flag bits and the `supportsRasterOrderGroups` query.
  - 1002 ×4, 1003 ×2, 1005 ×2.
  - 2002 (Mac2). Asked only when `vendorName` lowercased contains "intel" and native FP16 is absent.
- `vendorName`, `maxFragmentTextures`, `maxFragmentSamplers` (the lower one is used), `maxTextureWidth2D` (capped
  at 8192 for one limit), `maxColorAttachments` (clamped to 3).
- `supportsYCBCRFormats12`, and `respondsToSelector:` + `supportsYCBCRPackedFormats12`.
- `supportsNativeHardwareFP16`, `supportsTileShaders`, `supportsSIMDGroup`.
- `iosurfaceReadOnlyTextureAlignmentBytes` → `CADeviceSetMinimumAlignment`.
- `maxTextureWidth2D`/`maxTextureHeight2D` with `IOSurfaceGetPropertyMaximum` → `CADeviceSetMaxRenderableIOSurfaceSize`.
- Starts a pipeline warmup queue (log "Render pipeline warmup took ...").

[inf] Most of the query results only set feature bits. For an Adreno device, report
`supportsFamily:` NO for all of them, and NO for tile shaders, ROG, SIMD group and memoryless. Report
`supportsNativeHardwareFP16` YES. This sends CA down its most generic path, and the lph (half) shaders still
need FP16.

Not answered statically: whether `supportsFamily:1001`=NO also turns off framebuffer fetch. The
`fc_framebuffer_fetch` function constant exists, but the bit-to-feature mapping in the context flags is not
decoded.

Feature-set queries: `load_pipeline_state`/`load_pipeline` also call `supportsFeatureSet:`, with values read
from a table, when they pick precompiled pipelines.

## 2. Metal API surface, by priority

The Metal call sites are in `CA::OGL::MetalContext` (280 symbols), `CA::OGL::MetalBufferPool`,
`CA::OGL::new_metal_context`, `CA::Render::MetalTexture`, `CA::CG::MetalContext` (Whippet), `-[CAMetalLayer]` and
`-[CAMetalDrawable]`.

The encoder hot path caches IMPs with `methodForSelector:` [obs]:
- `setRenderPipelineState:`
- `setFragmentTexture:atIndex:`
- `setFragmentSamplerState:atIndex:`
- `setVertexBuffer:offset:atIndex:`
- `setVertexBufferOffset:atIndex:`
- `setFragmentBuffer:offset:atIndex:`
- `setFragmentBufferOffset:atIndex:`
- `drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:`

So the encoder must be a real ObjC object, and these must be ordinary methods.

C imports from Metal [obs]:
- `MTLCreateSystemDefaultDevice`
- `MTLPixelFormatGetInfoForDevice`
- `MTLGetTextureLevelInfoForDeviceWithOptions`
- `MTLPixelFormatGetName`

Classes [obs]:
- `MTLRenderPassDescriptor`, `MTLRenderPipelineDescriptor`, `MTLVertexDescriptor`
- `MTLTextureDescriptor`, `MTLSamplerDescriptor`, `MTLDepthStencilDescriptor`
- `MTLFunctionDescriptor`, `MTLFunctionConstantValues`
- `MTLTileRenderPipelineDescriptor`, `MTLHeapDescriptor`
- `MTLCaptureManager`, `MTLCaptureDescriptor`
- `IOSurfaceSharedEvent`, `IOSurfaceSharedEventListener`

Metal.framework implements the descriptor objects. The driver consumes them.

### P0: the minimum for backboardd's compositor to draw a frame
**Device** (`MTLDevice` + `MTLDeviceSPI`):
- Everything listed in §1 under `new_metal_context`.
- `newCommandQueue`
- `newLibraryWithURL:error:` (AIR metallib; see §4)
- `newBufferWithLength:options:` (options 0 = shared)
- `newTextureWithDescriptor:`
- `newTextureWithDescriptor:iosurface:plane:`
- `newSamplerStateWithDescriptor:`
- `newRenderPipelineStateWithDescriptor:error:` (**a nil result is fatal**: "Metal failed to build render
  pipeline" → `abort_with_payload`)
- `newDepthStencilStateWithDescriptor:`
- `registryID`, `name`, `supportsExtendedXR10Formats` (asked before creating XR10 surfaces)

**Library/function:**
- `newFunctionWithDescriptor:error:` with `MTLFunctionDescriptor` `setName:` + `setConstantValues:`, filled by
  `setConstantValue:type:withName:` (44 call sites).
- A failure to specialize a vertex or fragment function, or to build a compute or tile pipeline, is fatal
  (`abort_with_payload` in `create_vertex_shader`, `create_fragment_shader`, `get_compute_pipeline` and
  `get_tile_pipeline`).

**Render pipeline descriptor fields used:**
- `vertexFunction`, `fragmentFunction`, `label`.
- `vertexDescriptor.attributes[i]` `format`/`offset`/`bufferIndex`.
- `vertexDescriptor.layouts[i]` `stride`/`stepFunction`.
- `colorAttachments[0..2]`: `pixelFormat`, `blendingEnabled`, `source`/`destinationRGBBlendFactor`,
  `source`/`destinationAlphaBlendFactor`, `rgbBlendOperation`, `alphaBlendOperation`, `writeMask`.

**Textures** (descriptor via `texture2DDescriptorWithPixelFormat:width:height:mipmapped:`):
- Descriptor settings: `setUsage:` (5 = ShaderRead|RenderTarget), `setStorageMode:` (0 shared, 2 private;
  3 memoryless only with the env var), `setMipmapLevelCount:`, `setTextureType:` (2 = 2D, 7 = 3D),
  `setWidth:`/`setHeight:`/`setDepth:`/`setPixelFormat:`, `setProtectionOptions:` (SPI).
- Display-surface descriptor SPI (`get_surface`): `setRotation:`, `setFramebufferOnly:`.
- Texture methods: `width`, `height`, `depth`, `pixelFormat`, `usage`, `storageMode`, `mipmapLevelCount`,
  `protectionOptions`, `setLabel:`, `replaceRegion:mipmapLevel:withBytes:bytesPerRow:`,
  `replaceRegion:mipmapLevel:slice:withBytes:bytesPerRow:bytesPerImage:`, `newTextureViewWithPixelFormat:`,
  `getBytes:bytesPerRow:(bytesPerImage:)fromRegion:mipmapLevel:(slice:)`, `setPurgeableState:`.
- IOSurface textures are checked against row-byte alignment (`iosurfaceReadOnlyTextureAlignmentBytes`), the
  descriptor's row bytes, and the block size. The checks fail with "Failed to allocate MTLTexture from IOSurface ...".

**Buffers:** `contents`, `length`, `setLabel:`, `setPurgeableState:`.

**Samplers:** `min`/`mag`/`mipFilter`, `s`/`tAddressMode`, `maxAnisotropy`.

**Command buffer:**
- From the queue: `commandBuffer`.
- Calls: `enqueue`, `commit`, `commitAndWaitUntilSubmitted` (SPI), `addScheduledHandler:`,
  `addCompletedHandler:`, `waitUntilScheduled`, `waitUntilCompleted`, `status`, `error`, `setLabel:`,
  `protectionOptions`/`setProtectionOptions:` (SPI).
- Timing: `GPUStartTime`/`GPUEndTime`, `kernelStartTime`/`kernelEndTime`.
- Encoders: `renderCommandEncoderWithDescriptor:`, `blitCommandEncoder`.

**Render pass:** `colorAttachments[i]` `setTexture:`, `setLevel:`, `setLoadAction:`, `setStoreAction:`,
`setClearColor:`; `setRenderTargetWidth:`/`setRenderTargetHeight:`.

**Render encoder:**
- State and draws: `setRenderPipelineState:`, `setVertexBuffer:offset:atIndex:`, `setVertexBufferOffset:atIndex:`,
  `setFragmentBuffer:offset:atIndex:`, `setFragmentBufferOffset:atIndex:`, `setFragmentTexture:atIndex:`,
  `setFragmentSamplerState:atIndex:`, `setFragmentTexture:atTextureIndex:samplerState:atSamplerIndex:` (SPI),
  `drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:` (16-bit indices [inf, from the
  `unsigned short*` argument]), `drawPrimitives:vertexStart:vertexCount:(instanceCount:)`.
- Fixed state: `setScissorRect:`, `setViewport:`, `setCullMode:`, `setFrontFacingWinding:`,
  `setTriangleFillMode:`, `setDepthBias:slopeScale:clamp:`, `setDepthStencilState:`,
  `setBlendColorRed:green:blue:alpha:`, `setVisibilityResultMode:offset:`.
- SPI: `setFineGrainedBackgroundVisibilityEnabled:`.
- Encoding: `endEncoding`, `pushDebugGroup:`/`popDebugGroup`/`insertDebugSignpost:`, `setLabel:`.

**Blit encoder:**
- `copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toTexture:destinationSlice:destinationLevel:destinationOrigin:`
- `generateMipmapsForTexture:`
- `copyFromBuffer:sourceOffset:toBuffer:destinationOffset:size:`
- `endEncoding`

### P1: needed soon (uploads, images, efficiency)
- Zero-copy image upload: `newTextureWithBytesNoCopy:length:descriptor:deallocator:` (SPI),
  `newBufferWithBytesNoCopy:length:options:deallocator:`,
  `newLinearTextureWithDescriptor:offset:bytesPerRow:bytesPerImage:` (SPI),
  `deviceLinearReadOnlyTextureAlignmentBytes` (SPI), `minimumLinearTextureAlignmentForPixelFormat:`,
  `cpuCacheMode`/`setCpuCacheMode:`.
- Resource SPI: `setOwnerWithIdentity:` (texture ownership), `waitUntilComplete`.
- `newHeapWithDescriptor:` (`MetalBufferPool::create_external_buffer`: `setSize:`, `setHazardTrackingMode:`,
  `setProtectionOptions:`).
- 3D textures (color cubes, LUTs, overdrive; `sample_texture_3d` in shaders), mipmaps, YCbCr multi-plane
  IOSurface textures (one texture per plane).

### P2: optional or switchable (report NO, or the path is gated)
- Tile shaders: `newRenderPipelineStateWithTileDescriptor:options:reflection:error:`, `setTileFunction:`,
  `setThreadgroupSizeMatchesTileSize:`, `dispatchThreadsPerTile:`, `setTileTexture:atIndex:`,
  `setTileBytes:length:atIndex:`, `tileWidth`/`tileHeight`. Gated by `supportsTileShaders` and
  `CA_DISABLE_TILE_SHADERS`.
- Compute (`compute_surface_apl_dimming_factor`, OLED APL dimming): `computeCommandEncoderWithDispatchType:`,
  `newComputePipelineStateWithFunction:error:`, `setComputePipelineState:`, `setBuffer:offset:atIndex:`,
  `setTexture:atIndex:`, `setThreadgroupMemoryLength:atIndex:`, `dispatchThreadgroups:threadsPerThreadgroup:`,
  `threadExecutionWidth`, `maxTotalThreadsPerThreadgroup`. [inf] Gated by display features.
- Precompiled pipelines (SPI): `newPipelineLibraryWithFilePath:error:`, `setDisableRunTimeCompilation:`,
  `newRenderPipelineStateWithName:options:reflection:error:`. These are AGX binaries only (see §4). Return nil.
- Cache hints SPI: `newResourceGroupFromResources:count:`, `encodeCacheHintTag:resourceGroups:count:`,
  `encodeCacheHintFinalize:resourceGroups:count:` (only with `CA_ENABLE_CACHE_DROP_HINTS`).
- MPS (blur with `CA_ENABLE_MPS_BLURS`, screen telemetry), HDR processor / backward display mapping, GPU
  capture (`MTLCaptureManager`).

### P3: app-facing `CAMetalLayer` (games and Metal apps, not the compositor)
- Drawables are created in `allocate_drawable_texture` with `newTextureWithDescriptor:iosurface:plane:` plus
  descriptor SPI `setIsDrawable:`, `setResourceIndex:`, `setForceResourceIndex:`, `setRotation:`,
  `setFramebufferOnly:`. `newTextureLayoutWithDescriptor:isHeapOrBufferBacked:` is also used.
- `MTLDrawable` `present`/`presentAtTime:`/`presentAfterMinimumDuration:`/`drawableID`.
- `MTLSharedEvent` `notifyListener:atValue:block:` via `IOSurfaceSharedEvent`/`IOSurfaceSharedEventListener`.

### Not used anywhere in QuartzCore [obs: absent from its 2309 selector refs]
- Depth or stencil attachments.
- MSAA: no `sampleCount`/`rasterSampleCount`, no resolve textures.
- Argument buffers and argument encoders.
- Indirect command buffers.
- `MTLFence` and `MTLEvent` encoding (`encodeSignalEvent`/`encodeWaitForEvent`). The "fences" in QuartzCore
  are CA's own mach-port fences.
- Counters, ray tracing, `setVertexBytes`/`setFragmentBytes`. All constants go through pooled `MTLBuffer`s.

## 3. Formats, texture types and blending

**Pixel-format codes** (constant dictionary for `get_MTLPixelFormat_decoder`, code → `MTLPixelFormat`) [obs]:
- `A008` 1 (A8Unorm), `L008` 10 (R8Unorm), `L016` 20 (R16Unorm), `LA88` 30 (RG8Unorm), `L565` 40 (B5G6R5),
  `4444` 42 (ABGR4), `L555` 43 (BGR5A1).
- `2C16` 60 (RG16Unorm), `2C0h` 65 (RG16Float), `RGBA` 70, `BGRA` 80, `0081` 81 (BGRA8Unorm_sRGB),
  `R10k` 90 (RGB10A2), `l10r` 94 (BGR10A2), `l64r` 110 (RGBA16Unorm), `RGhA` 115 (RGBA16Float),
  `RGfA` 125 (RGBA32Float).
- XR codes: `b3a8` 550, `0551` 551, `w40a` 552 (BGRA10_XR), `0553` 553 (BGRA10_XR_sRGB), `w30r` 554
  (BGR10_XR), `0556` 556.
- [inf] By the order of Metal's name table: 550/551 = RGB10A8_2P_XR10(_sRGB), 556 = R10Unorm_X6.

**Precompiled pipeline list**: 1079 names in a constant dictionary.
- Their render-target formats are `b3a8` 301, `w40a` 262, `BGRA` 256, `w30r` 225, `RGhA` 13, `L555` 6,
  `L008` 4, `0551`/`0553` 3 each, `0081`/`LA88`/`RGBA` 2 each.
- [inf] The iPhone X compositor works in the XR10 formats. Our panel and swap surfaces are `BGRA` (log:
  `fmt 0x42475241`, 720x1520, bpr 3072). `BGRA8Unorm` (and `_sRGB` views) is the first format to support. If
  `supportsExtendedXR10Formats` is NO, `create_surface` checks it before creating the XR formats.

**IOSurface fourCCs accepted for textures** (`four_cc_to_mtl_format`) [obs]:
- RGB: `BGRA`, `RGBA`, `RGhA`, `RGfA`, `l10r`, `R10k`, `w30r`, `w40a`, `b3a8`, `L008`, `L016`, `A008`, `LA88`,
  `LA08`, `L555`, `L565`, `4444`, `2C0h`, `2C16`, `l64r`.
- YCbCr: 8-bit bi-planar `420v`/`420f`/`422v`/`422f`/`444v`/`444f`, 10-bit `x420`/`x422`/`x444`/`xf20`/
  `xf22`/`xf44`, `p420`/`p422`/`p444`/`pf20`..., packed `2vuy`/`yuvs`/`yuvf`/`y416`, and the `&`-prefixed
  compressed variants.
- [inf] For bring-up, BGRA alone covers UI. Video needs the bi-planar formats.

**Texture types and usage** [obs]:
- 2D (2) everywhere, 3D (7) for color cubes, LUTs and overdrive.
- No cube arrays, no 2D arrays in the CA code paths.
- Usage 5 (ShaderRead|RenderTarget) for offscreen surfaces and IOSurface destinations.
- Storage shared (0) or private (2); memoryless (3) only with `CA_ENABLE_MEMORYLESS`.

**Samplers** [obs]: nearest/linear min/mag filters, linear mip filter, two address-mode variants, and
`maxAnisotropy` set on some states.

**Blending** [obs]:
- Fixed-function blend through the pipeline descriptor (factors, operations, write mask, blend color).
- The blend-function code table has 55 entries: `clr`, `cpy`, `dst`, `sov`, `sin`, `sot`, `sap`, `dov`, `din`,
  `dot`, `dap`, `xor`, `add`, `mul`, `scn`, `ovl`, `drk`, `ltn`, `cdg`, `cbn`, `hlt`, `slt`, `dif`, `exc`, `hue`,
  `sat`, `col`, `lum`, `min`, `max`, `pld`, `pin`, the vibrancy modes `vcm`/`vdr`/`vds`/`vlr`/`vls`, ...
- In the 1079 precompiled pipelines: no blend 504, `sov` 472, `dot` 33, `add` 31, `mul` 19, `din` 13, `sap` 3,
  `sbs` 2, `ldg` 1, `scn` 1.
- [inf] The Porter-Duff modes map to fixed-function factors. The separable and non-separable "photoshop"
  modes (overlay, color dodge, hue, ...) use framebuffer fetch inside the shader: the compile flag
  `air.compile.framebuffer_fetch_enable` is present, the function constants `fc_framebuffer_fetch` and
  `fc_blend_function` exist, and render-target colors are used as fragment inputs. Otherwise they go through
  an offscreen copy.

**Not used:** MSAA, depth and stencil (see §2).

## 4. Shaders

**`/System/Library/Frameworks/QuartzCore.framework/default.metallib`** (1,014,944 bytes) [obs]:
- Header `MTLB`, file version 2.7, platform byte 0x82, OS 16.7. Function list at 0x58, public metadata,
  private metadata, then a bitcode area of 0xcaa10 bytes.
- **141 functions: 39 vertex, 95 fragment, 7 kernel.**
- Every function body is **AIR LLVM bitcode** (wrapper magic `0x0B17C0DE`, triple `air64-apple-ios16.7.0`,
  AIR 2.5, MSL 3.0, "Apple metal version 31001.722"). There is no GPU binary.
- Each entry has NAME/TYPE/HASH/OFFT/MDSZ/VERS/RFLT tags.
- Function families, most in `_lph` (half) and `_lpf` variants:
  - Vertex shaders: `std_vert0/1`, `upsample`, `downsample_blur`, `asg`, `variable_blur`, path fill/stroke,
    `path_blit`, `buffer_image_blit`, `stroke_line`, `read_surf_vert`.
  - Fragment shaders: blur (`narrow_blur_7..27`, `downsample_*`, `variable_blur`), gradient shading, EDR/P3,
    overdrive, `luma_boost`, `harmony`, path, clears.
  - Uber-shaders: **`fixed_vert_lph_gen`/`_spc`, `fixed_vert_lpf_gen`/`_spc`, `fixed_frag_lph_cph`,
    `fixed_frag_lph_cpf`**.
  - Kernels: `compute_apl`, `compute_apl_fast`, `sum_apl_and_compute_dimming_factor`, `tile_downsample_1/2/4/8`.
- QuartzCore also names `fixed_frag_lpf_cpf`, which is **not** in this metallib.
- Most UI drawing goes through the `fixed_*` uber-shaders. They are specialized at run time by about 60
  function constants: `fc_generic`, `fc_vertex_layout`, `fc_framebuffer_fetch`, `fc_framebuffer_sample`,
  `fc_attachment_count`, `fc_blend_function`, `fc_destination_function`, `fc_image_count`,
  `fc_image_function0/1`, `fc_coord_function0/1`, `fc_plane_count0/1`, `fc_texcoord_count0/1`,
  `fc_filter0/1`, `fc_color_opcodes0/1`, `fc_has_*`, `fc_memoryless_index0/1`, ...
- The fixed vertex shader pulls vertices itself from a buffer by `vertex_id` (`air.unpack.unorm4x8`); there
  is no vertex fetch for it.
- AIR intrinsics seen (the compiler work):
  - Math: `convert`, `clamp`, `saturate`, `mix`, `dot`, `fma`, `fmin`/`fmax`, `floor`/`fract`, `sqrt`/`rsqrt`,
    `exp`/`log`/`powr`, `sin`/`cos` (fast variants), `sign`, `fabs`.
  - Derivatives: `dfdx`/`dfdy`/`fwidth`.
  - Logic: `any`/`all`.
  - Textures: `sample_texture_2d`/`3d`, `read_texture_2d`, `write_texture_2d`, `get_height_texture_2d`.
  - Subgroup: `quad_shuffle_xor`, `simd_sum` (kernels).
  - `imageblock` (tile functions).
  - Function-constant predicates.
  - Mostly half-precision types.

**`default.pipelinelib/`** (a directory) [obs]:
- `functions`: 3.6 MB `LPPM` container holding **451 small AIR metallibs**. These are specialized copies of
  `fixed_frag_lph_cpf` (305), `fixed_frag_lph_cph` (139), `fixed_vert_lph_spc` (6) and `fixed_vert_lph_gen` (1).
- `pipelines.desc`: 1.6 MB. Pipeline descriptions named `com.apple.coreanimation.{vert,frag,draw}.<spec>`
  (993 / 1430 / 1079 strings) with their `fc_*` values.
- `pipelines.g4g/g4p/g5p/g9g/g9p/g10p/g11p/g12p/g13g/g13p/g14g/g14g_a0/g14p/g15p`: 4.8–7.5 MB each, **AGX GPU
  binaries**. For example, `g10p` holds 711 Mach-O objects with cputype 0x01000013 (Apple GPU), cpusubtype 34,
  and sections `__fragment`/`__GPU_METADATA`.
- [inf] `g10p` is the A11/iPhone X file. None of this is usable on Adreno. Our device returns nil from
  `newPipelineLibraryWithFilePath:error:`, and CA compiles from AIR at run time.
- [inf] The 451 specialized AIR functions plus `pipelines.desc` are a ready list of the specializations CA
  actually uses. They can be used to precompile and test an AIR→Adreno compiler offline.

**What compiles AIR on iOS** [obs: Metal strings]:
- `MTLCompiler` talks to the `com.apple.MTLCompilerService` XPC service.
- The service loads a per-driver "compiler plugin" (`-[MTLCompiler initWithTargetData:cacheUUID:pluginPath:device:compilerFlags:]`).
- AGX ships `AGXCompilerConnection-S2A8`, `AGXCompilerCore` and `GPUCompiler.framework`.
- [inf] An Adreno driver needs its own AIR (LLVM 14-era bitcode) → Adreno a5xx ISA compiler:
  - either in-process in our `newFunctionWithDescriptor:` / `newRenderPipelineStateWithDescriptor:`,
  - or as a plugin for `MTLCompilerService`.
- This is the largest single piece of the work. Mesa's freedreno ir3 backend is the obvious target IR.

## Open questions
1. Which `MTLDeviceSPI` methods Metal.framework itself calls on a new device during `MTLRegisterDevices` /
   `MTLCreateSystemDefaultDevice`, before CA runs. Check by stubbing a logging device.
2. Whether `_MTLDevice`'s `newLibraryWithURL:error:` and `_MTLLibrary`/`newFunctionWithDescriptor:` handle the
   AIR parse and function-constant specialization generically, with the driver only receiving
   pipeline-creation requests (via `MTLCompiler` + `pluginPath`), or whether the driver must implement them.
3. What the flag bits set by `supportsFamily:1001..1005` gate exactly: framebuffer fetch, ROG, the in-place
   and tile paths. Does `fc_framebuffer_fetch=0` give a correct result for every blend mode on a non-Apple
   device? (Adreno a5xx has `GL_EXT_shader_framebuffer_fetch` in some drivers; to be checked against freedreno.)
4. Which IOSurface pixel format CA picks for the IOMFB swap chain once a Metal device exists. Today it is
   `BGRA` from our framebuffer driver. It may pick XR10 if `supportsExtendedXR10Formats` says YES.
5. Whether the GLES3 fallback (`EAGLContext` API 3 → `CA::OGL::GLESContext`) is a cheaper first step than
   Metal. It needs a GLD driver (see `opengl-es-plan.md`) and GLES3, and CA would use GLSL shaders, not AIR.
6. Which `supportsFeatureSet:` values `load_pipeline_state` reads from its table, and whether returning nil
   from `newPipelineLibraryWithFilePath:` (instead of an "unsupported hardware" path) has side effects. One
   gate reads a byte related to `CADeviceIsVirtualized`.
