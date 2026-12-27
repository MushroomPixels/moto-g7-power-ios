# Metal driver loading and the IOGPU interface (iOS 16.7.x, 20H392)

Interoperability notes for writing our own Metal driver for the Adreno 506. All of
this comes from static reading of the dyld shared cache of build 20H392
(iPhone10,3) and of the root filesystem image. Nothing was run on a device.

How to read the tags:

- **[fact]** means read directly from code, strings, ObjC metadata or plists.
- **[infer]** means a reasonable reading that still needs checking on the phone.

Only names, selector numbers, sizes and struct layouts are recorded here. No
Apple code is reproduced.

The tools are in `build/metalre/` (git-ignored) and build on `build/glre/dsc.py`:

- `objc.py`: class lists, `class_ro`, relative method lists, ivars and protocols.
- `syms.py`: local symbols from `.symbols`.
- `ann.py`: annotated disassembly through `rz-asm`, resolving stubs, branch
  islands, selrefs, cfstrings and the export trie.
- `iocalls.py`: `IOConnectCall*` selector immediates for each function.
- `overrides.py`: per-class override tables.
- `regprops.py`: registry keys passed to `IORegistryEntry*`.

Their text outputs are in the same directory: `agx_classes.txt`,
`iogpu_classes.txt`, `metal_classes.txt`, `agx_overrides.txt`,
`iogpu_calls.txt`, `agx_calls.txt`, `ioaccel_calls.txt` and
`mtldevice_impl.txt`. The extracted `Info.plist` files are in
`build/metalre/root/`.

Images involved (cache base addresses):

| image | base |
|---|---|
| `Metal.framework/Metal` | 0x181a14000 |
| `IOGPU.framework/IOGPU` | 0x1ece14000 |
| `IOAccelerator.framework/IOAccelerator` (legacy) | 0x1b3013000 |
| `Extensions/AGXMetalA11.bundle/AGXMetalA11` | 0x209dee000 |

The single most important finding: on iOS 16 the AGX driver is **not** built on
Metal.framework's `MTLIOAccel*` classes. It subclasses the `IOGPUMetal*` classes
in **IOGPU.framework**, and those talk to the kernel through one IOGPU user
client. The `MTLIOAccel*` classes and IOAccelerator.framework are still shipped,
but nothing on this device uses them (see section 5).

---

## 1. How Metal finds and loads the driver

### 1.1 Call chain [fact]

1. `MTLCreateSystemDefaultDevice()` runs `MTLDeviceArrayInitialize` once, through
   `dispatch_once` on `__ZZL24MTLDeviceArrayInitializevE4pred`. That block:
   - creates `_deviceArray` (an `NSMutableArray`) and the `com.Metal.DeviceArray`
     queue;
   - reads `METAL_LOAD_INTERPOSER`, `METAL_CAPTURE_ENABLED`, `MetalCaptureEnabled`
     and `MetalForceCaptureEnabled`. These are the `/usr/lib/libMTLCapture.dylib`
     and `DYMTLWrapDeviceWithDebugLayer` wrappers;
   - reads `MTL_HUD_ENABLED`, `MetalHudEnabled` and `MetalForceHudEnabled`, which
     load `/usr/lib/libMTLHud.dylib`;
   - finally calls `MTLRegisterDevices()`.
2. `MTLRegisterDevices()`:
   - `IOMasterPort`;
   - `IOServiceGetMatchingServices(IOServiceMatching("IOAcceleratorES"))`;
   - then, for each service:
     - `cls = getMetalPluginClassForService(service)`;
     - if `cls` is set: `dev = [[cls alloc] initWithAcceleratorPort:service]`. The
       argument is the `io_service_t`, a 32-bit `unsigned int` (type encoding
       `@20@0:8I16`);
     - if `dev` is set: `MTLAddDevice(dev)`.

   On failure it only logs `"%s: IOServiceGetMatchingServices failed %x"` or
   `"IOMasterPort failed"`.
3. `getMetalPluginClassForService(service)` is a local function in Metal at
   0x181a3c7c8:
   - Reads `IORegistryEntryCreateCFProperty(service, "MetalPluginName")` and
     requires a CFString.
   - Builds `bundle = [NSBundle bundleWithPath:[@"/System/Library/Extensions"
     stringByAppendingPathComponent:name] + @".bundle"]`. The path is
     `/System/Library/Extensions/<MetalPluginName>.bundle`.
   - Reads `IORegistryEntryCreateCFProperty(service, "MetalPluginClassName")`. If
     it is a CFString it uses `cls = [bundle classNamed:]`. If that is nil or the
     property is missing it falls back to `cls = [bundle principalClass]`.
   - Returns `cls` only if `[cls isSubclassOfClass:[_MTLDevice class]]`, and nil
     otherwise.
   - Those three strings and `IOAcceleratorES` are the only registry keys Metal
     reads in this path. No other `IORegistryEntry*Property` call exists in Metal,
     IOGPU or AGXMetalA11 (checked by scanning all call sites).
4. `MTLAddDevice(dev)` is exported:
   - Asserts `_deviceArray != NULL`.
   - Asserts `[dev conformsToProtocol:@protocol(MTLDevice)]` and
     `@protocol(MTLDeviceSPI)`.
   - Calls `[dev initLimits]` and `[dev initFeatureQueries]`, both implemented in
     `_MTLDevice`.
   - If `_CFMZEnabled()`, calls `[dev allowLibrariesFromOtherPlatforms]`.
   - On the device-array queue it asks for `[dev _deviceWrapper]` (and the capture
     wrapper, if enabled), then `addObject:` to `_deviceArray`.
5. Back in `MTLCreateSystemDefaultDevice`:
   - zero devices: returns nil;
   - one device: returns it, retained;
   - more than one: `MTLReportFailure("MTLCreateSystemDefaultDevice doesn't know
     what to do with more than one device")`.

   So there must be **exactly one** matching service with a valid plugin.

`MTLCopyAllDevices` is not exported on iOS 16 [fact: export trie]. The exported
device functions are `MTLCreateSystemDefaultDevice`, `MTLAddDevice` and
`MTLCreateSimulatorDevice`.

IOGPU.framework has a copy of the same logic in `+[IOGPUMetalDevice
registerService:]`. It uses the same three keys and the same path, and requires
the class to be a subclass of `IOGPUMetalDevice`. It is the hot-plug path used on
macOS. On iOS nothing calls it [infer: no xrefs found], and `+[IOGPUMetalDevice
registerDevices]` just calls `abort()`.

### 1.2 What Apple's A11 driver publishes [fact + infer]

- `AGXMetalA11.bundle/Info.plist` [fact]:
  - `CFBundleExecutable = AGXMetalA11`;
  - `CFBundleIdentifier = com.apple.AGXMetalA11`;
  - `NSPrincipalClass = AGXPrincipalDevice`;
  - `CFBundleVersion = 227.6.5`.
- `AGXPrincipalDevice` [fact]:
  - It is an `NSObject` subclass, not a `_MTLDevice`. The principal-class fallback
    therefore always fails.
  - Its `-initWithAcceleratorPort:` logs `"Attempting to load Metal bundle via
    AGXPrincipalDevice is not supported!"` and returns nil.
- [infer] So the AGX kernel service must publish `MetalPluginName = "AGXMetalA11"`
  and `MetalPluginClassName = "AGXA11Device"`. `AGXA11Device` is the only
  leaf-class subclass of `_MTLDevice` in the bundle with `-initWithAcceleratorPort:`.
  We have no kernelcache here, so these property values are not directly
  confirmed.
- `-[AGXA11Device initWithAcceleratorPort:]` [fact]:
  - calls `-[AGXA11FamilyDevice initWithAcceleratorPort:simultaneousInstances:]`
    with `0x800`;
  - that calls `-[IOGPUMetalDevice initWithAcceleratorPort:options:]`, with
    `options` taken from a 16-bit global (`gatherDeviceOptions`);
  - then calls `-setupCompiler:` with `0x30008`.
- The other driver bundle in `/System/Library/Extensions` on this image is
  `AGXGPURawCounterBundle.bundle`, which has no principal class. Its
  `AppleMetalGLRenderer.bundle` has no `Info.plist` in this image.

### 1.3 What our kernel has to publish [fact for the matching rules, infer for the rest]

- One service whose class is, or inherits from, `IOAcceleratorES`. We already
  publish it as `IOAcceleratorES` named `sgx` in `SweetFramebuffer.cpp`. Without
  the two properties below, Metal finds it and then skips it, which is our
  current state.
- Two string properties:
  - `MetalPluginName`, for example `"AdrenoMetal"`, which gives
    `/System/Library/Extensions/AdrenoMetal.bundle`;
  - `MetalPluginClassName`, for example `"AdrenoMTLDevice"`, which must be a
    `_MTLDevice` subclass in that bundle.
- The bundle is dlopened into every process that touches Metal: backboardd,
  SpringBoard, apps, and so on. It has to be loadable there, meaning
  code-signing or trust-cache in our setup, and must not crash when loaded.
- Only one such service can exist (see 1.1 step 5).

---

## 2. Class architecture

### 2.1 Layers [fact]

```
Metal.framework     _MTLDevice, _MTLCommandQueue, _MTLCommandBuffer, _MTLCommandEncoder,
                    _MTLResource, _MTLHeap, _MTLRenderPipelineState, _MTLSamplerState, ...
                    (+ legacy MTLIOAccel* subclasses, unused by AGX on iOS 16)
IOGPU.framework     IOGPUMetalDevice : _MTLDevice            (isize 736)
                    IOGPUMetalCommandQueue : _MTLCommandQueue
                    IOGPUMetalCommandBuffer : _MTLCommandBuffer
                    IOGPUMetalCommandEncoder : _MTLCommandEncoder
                      Render/Compute/Blit/ResourceState CommandEncoder : IOGPUMetalCommandEncoder
                    IOGPUMetalResource : _MTLResource -> IOGPUMetalBuffer, IOGPUMetalTexture,
                      IOGPUMetalIndirectCommandBuffer, IOGPUMetalAccelerationStructure, ...
                    IOGPUMetalHeap : _MTLHeap, IOGPUMetalFence : _MTLFence,
                    IOGPUMTLEvent / _IOGPUMetalMTLEvent, IOGPUMTLLateEvalEvent,
                    IOGPUMetalDeviceShmem(Pool), IOGPUMetalResourcePool, IOGPUMetalIOCommandQueue, ...
                    + C layer: IOGPUDevice*, IOGPUCommandQueue*, IOGPUResource*,
                      IOGPUNotificationQueue*, IOGPUMetalCommandBufferStorage*
AGXMetalA11         AGXA11Device : AGXA11FamilyDevice : IOGPUMetalDevice, etc.
```

### 2.2 AGXMetalA11 classes (52), superclass, methods overridden from the superclass chain, other methods [fact]

"Other" counts methods that no superclass defines. For encoders and resources
this includes nearly all `MTL*` protocol methods, because the base classes do
not implement them.

| AGX class | direct superclass | overrides | other |
|---|---|---|---|
| AGXA11Device | AGXA11FamilyDevice | 1 (`initWithAcceleratorPort:`) | 0 |
| AGXA11FamilyDevice | IOGPUMetalDevice | 136 | 86 |
| AGXPrincipalDevice | NSObject | 0 | 1 |
| AGXA11FamilyCommandQueue | IOGPUMetalCommandQueue | 9 | 7 |
| AGXA11FamilyCommandBuffer | IOGPUMetalCommandBuffer | 21 | 42 |
| AGXA11FamilyRenderContext | IOGPUMetalRenderCommandEncoder | 75 | 94 |
| AGXA11FamilySampledRenderContext | AGXA11FamilyRenderContext | 21 | 2 |
| AGXA11FamilyComputeContext | IOGPUMetalComputeCommandEncoder | 25 | 47 |
| AGXA11FamilySampledComputeContext | AGXA11FamilyComputeContext | 7 | 2 |
| AGXA11FamilyBlitContext | IOGPUMetalBlitCommandEncoder | 19 | 21 |
| AGXA11FamilyResourceStateContext | IOGPUMetalResourceStateCommandEncoder | 6 | 3 |
| AGXA11FamilyThreadedRenderPass | IOGPUMetalParallelRenderCommandEncoder | 9 | 4 |
| AGXA11FamilyDebugContext | IOGPUMetalDebugCommandEncoder | 3 | 13 |
| AGXBuffer | IOGPUMetalBuffer | 0 | 18 |
| AGXA11FamilyBuffer | AGXBuffer | 3 | 1 |
| AGXTexture | IOGPUMetalTexture | 6 | 54 |
| AGXA11FamilyTexture | AGXTexture | 32 | 1 |
| AGXTextureLayout | IOGPUMetalTextureLayout | 1 | 9 |
| AGXA11FamilyHeap | IOGPUMetalHeap | 8 | 3 |
| AGXA11FamilySparseHeap | _MTLHeap | 3 | 15 |
| AGXA11FamilyRenderPipeline | _MTLRenderPipelineState | 30 | 9 |
| AGXA11FamilyTileRenderPipeline | AGXA11FamilyRenderPipeline | 3 | 1 |
| AGXA11FamilyComputePipeline | _MTLComputePipelineState | 13 | 6 |
| AGXA11FamilyDepthStencilState | _MTLDepthStencilState | 4 | 2 |
| AGXA11FamilySampler | _MTLSamplerState | 2 | 3 |
| AGXA11FamilyIndirectArgumentEncoder | IOGPUMetalIndirectArgumentEncoder | 28 | 3 |
| AGXA11FamilyIndirectArgumentBufferLayout | _MTLIndirectArgumentBufferLayout | 18 | 4 |
| AGXA11FamilyIndirectCommandBuffer | IOGPUMetalIndirectCommandBuffer | 6 | 2 |
| AGXA11FamilyIndirectRenderCommand / ...ComputeCommand | IOGPUMetalIndirect*Command | 23 / 19 | 6 / 1 |
| AGXA11FamilyIndirectRender/ComputeCommandEncoder | NSObject | 1 | 3 / 2 |
| AGXA11FamilyVisibleFunctionTable | IOGPUMetalVisibleFunctionTable | 9 | 6 |
| AGXA11FamilyRayTracing{AccelerationStructure,AccelerationStructureSW} | IOGPUMetalAccelerationStructure | 2 | 5-6 |
| AGXA11FamilyRayTracing{CPU,GPU}Builder | _MTLAccelerationStructureCommandEncoder | 31 / 35 | 2-3 |
| AGXA11FamilyBinaryArchive | _MTLBinaryArchive | 6 | 0 |
| AGXA11FamilyDynamicLibrary | _MTLDynamicLibrary | 3 | 4 |
| AGXA11FamilyFunctionHandle | _MTLFunctionHandle | 1 | 2 |
| AGXA11FamilyRasterizationRateMap | _MTLRasterizationRateMap | 12 | 1 |
| AGXA11FamilyLateEvalEvent | _IOGPUMetalMTLLateEvalEvent | 0 | 1 |
| AGXA11Family{Vertex,Fragment,Compute,Tile,Object,Mesh}Program, ...ComputeOrFragmentOrTileProgram | NSObject | 0-1 | 0-2 |
| AGXA11FamilyDeadlineProfile, AGXA11FamilyResourceGroup, AGXMTLCounterSampleBuffer | NSObject | 1 | 1-8 |

The full lists are in `build/metalre/agx_overrides.txt`. Key observations follow.

**Device**
- AGX supplies these and no base class does: `newBufferWithLength:options:`,
  `newBufferWithBytes:length:options:`,
  `newBufferWithBytesNoCopy:length:options:deallocator:`,
  `newBufferWithIOSurface:`, `newTextureWithDescriptor:`,
  `newTextureWithDescriptor:iosurface:plane:`, `newSamplerStateWithDescriptor:`,
  `newDepthStencilStateWithDescriptor:`, `newHeapWithDescriptor:`,
  `heapBufferSizeAndAlignWithLength:options:`,
  `heapTextureSizeAndAlignWithDescriptor:`, `maxThreadsPerThreadgroup`,
  `maxThreadgroupMemoryLength`, `minimumTextureBufferAlignmentForPixelFormat:`,
  `sparseTileSize...`, `featureProfile`, `singleFPConfig`, `halfFPConfig`,
  `doubleFPConfig`, `supportsSampleCount:` and `metalAssertionsEnabled`.
- It overrides `newCommandQueueWithDescriptor:`, all `newRenderPipelineState*`
  and `newComputePipelineState*` variants, `newLibraryWith*`, `newDefaultLibrary`,
  `compiler`, `cmdBufArgsSize`, `vendorName`, `familyName`, `productName` and
  `architecture`.
- It adds `setupCompiler:`.

**Command queue**
- Overrides `initWithDevice:descriptor:` and `commandBufferWithDescriptor:`.
- Adds `commandBuffer` and `commandBufferWithUnretainedReferences`.
- Inherits submission (`_submitCommandBuffers:count:`) and completion dispatch
  from IOGPU.

**Command buffer**
- Overrides `initWithQueue:retainedReferences:`, `commit`, `commitEncoder`,
  `fillCommandBufferArgs:commandQueue:`, the `encodeSignalEvent`/`encodeWaitForEvent`
  family and `validate`.
- Adds `renderCommandEncoderWithDescriptor:`, `blitCommandEncoder`,
  `computeCommandEncoder...` and `parallelRenderCommandEncoderWithDescriptor:`.

**Render encoder**
- Every `set*` / `draw*` method, `setRenderPipelineState:`, `setViewport:`,
  `setScissorRect:` and so on is AGX's own.
- IOGPU's render encoder provides only `useResource*`/`useHeap*`, fences,
  barriers, store-action plumbing and `initWithCommandBuffer:descriptor:`.

**Buffer and texture**
- The AGX classes provide every init path and implement `replaceRegion:...`,
  `getBytes:...` and texture views.
- IOGPU provides the kernel resource object (`initWithDevice:options:args:argsSize:`),
  `gpuAddress`, `contents` and `virtualAddress`, `resourceID`, purgeability and
  labels.

### 2.3 What `_MTLDevice` (Metal) itself provides [fact]

- `_MTLDevice` implements 319 of 337 `MTLDeviceSPI` required methods and 76 of
  103 `MTLDevice` required methods.
- Many of them are real:
  - `name` builds the name from `vendorName`, `familyName` and `productName`;
  - every `max*` limit reads the `limits` struct, which `initLimits` fills
    according to `-featureProfile`;
  - `supports*` and `supportsFamily:` read `_featureQueries` (ivar at 0x160,
    built by `initFeatureQueries` from `featureProfile`);
  - `newLibraryWithData:error:`, `newLibraryWithURL:error:`, `newDefaultLibrary`
    and the `newRenderPipelineStateWithDescriptor:*` wrappers, which funnel to
    `-[... options:reflection:error:completionHandler:]` through `-compiler`;
  - `newCommandQueue` and `newCommandQueueWithMaxCommandBufferCount:`, which go
    to `newCommandQueueWithDescriptor:`;
  - `newEvent`, which returns a plain `_MTLSharedEvent`.
- Several are stubs that return nil or 0, so a driver must override them:
  - `compiler`;
  - `newCommandQueueWithDescriptor:`;
  - `acceleratorPort`;
  - `newRenderPipelineWithDescriptor:vertexVariant:fragmentVariant:`.

  `featureProfile` is not implemented in `_MTLDevice` at all.
- AGX A11 returns `featureProfile = 5`. `initLimits` branches on profile values
  0, 1, 4, 5 and so on [fact]. [infer] A third-party driver could return an
  existing profile to get a consistent `limits` and feature table, then override
  the individual `supports*`/`max*` that do not hold for Adreno.
- Defined nowhere on iOS (macOS-only API): `isHeadless`, `isLowPower`,
  `isRemovable`, `isDepth24Stencil8PixelFormatSupported`.

### 2.4 Base command queue and buffer contract (Metal) [fact]

- `-[_MTLCommandBuffer commit]` calls `[queue commitCommandBuffer:wake:]`, which
  ends in `-[_MTLCommandQueue _submitAvailableCommandBuffers]`. That calls the
  subclass's `submitCommandBuffers:count:`, an empty method in
  `_MTLCommandQueue`.
- Completion is reported back by calling
  `-[_MTLCommandBuffer didScheduleWithStartTime:endTime:error:]` and
  `-[_MTLCommandQueue commandBufferDidComplete:startTime:completionTime:error:]`,
  which in turn reaches `didCompleteWithStartTime:endTime:error:`.
  `waitUntilCompleted`, `addCompletedHandler:` and `presentDrawable:` are all
  implemented in the base class on top of these.
- `commandBuffer` and `commandBufferWithUnretainedReferences` are not in
  `_MTLCommandQueue`. The subclass provides them (AGX does).

---

## 3. Kernel interface used by IOGPU.framework (the path AGX uses)

### 3.1 Opening [fact]

- `IOGPUDeviceCreateWithAPIProperty(service, "Metal", options)` calls
  `IOServiceOpen(service, mach_task_self(), type = 1 | (options << 16), &conn)`.
  `-[IOGPUMetalDevice initWithAcceleratorPort:options:]` requires
  `options < 0x10000`. `initWithAcceleratorPort:` passes 0, so the type is 1.
- Everything else uses this one connection: device, resources, shared memory,
  command queues, notification queues and events. There are no separate
  user-client types for the context or the queue, unlike the legacy
  IOAccelerator path.
- Right after opening, these calls are made in order:

| sel | call | in | out | use |
|---|---|---|---|---|
| 6 | StructMethod | 16 bytes: API name `"Metal"` (strncpy 16) | none | set API property |
| 2 | StructMethod | none | 0x218 bytes | see below |
| 0 | StructMethod | none | 0x40 bytes `IOGPUDeviceConfigData {IIQQIIQQQII}` | config |
| 4 | StructMethod | none | 0x20 bytes | three u64, at +0, +8 (only if the u32 at +0x18 is at least 4) and +0x10 |

- Selector 2 output (0x218 bytes):
  - `+0x00` u64: a base address mapped into the task [infer];
  - `+0x08` u64;
  - `+0x10` u32: **the size of the driver-private part of every resource-create
    reply** (see sel 9);
  - `+0x14` u32 count N;
  - `+0x18` and `+0x1c...`: N offsets from the base.
  - The meaning of the N pointers is unknown. They are probably shared stamp or
    comm pages [infer].
- `IOGPUDeviceConfigData` (selector 0) feeds `IOGPUDeviceGetConfig64`:
  - `+0` `_configBits` (u32);
  - `+4` `_deviceBits` (u32);
  - `+8` `_textureRam` (u64);
  - `+0x10` `_videoRam` (u64);
  - `+0x18` u32;
  - `+0x20` `sharedMemorySize` (u64, read by `IOGPUDeviceGetSharedMemorySize`);
  - the remaining fields are unknown.

### 3.2 IOGPU user-client selectors [fact: numbers and callers; names come from the calling function]

| sel | caller (IOGPU) | shape |
|---|---|---|
| 0 | DeviceCreate | struct out 0x40 (config) |
| 1 | `IOGPUDeviceGetName` | struct out |
| 2 | DeviceCreate | struct out 0x218 |
| 3 | `IOGPUDeviceGetCurrentTraceFilter` | method |
| 4 | DeviceCreate | struct out 0x20 |
| 5 | `IOGPUDeviceGetNextGlobalTraceID` | struct |
| 6 | DeviceCreate (API name) | struct in 16 |
| 7 | `IOGPUCommandQueueCreateWithQoS` | struct in 0x408 = {char procpath[1024] (`proc_pidpath`), u32 priority/qos, u8 flag}; struct out 16 = {u64 queueID (must be non-zero), u64}. The error 0xe0078001 makes the caller `abort()` |
| 8 | CommandQueue finalize | method |
| 9 | `IOGPUResourceCreate` | struct in = `IOGPUNewResourceArgs` (variable size); struct out = 0x50 + (sel-2 `+0x10` bytes) |
| 10 | Resource finalize | method |
| 11 | `IOGPUResourceFinishEvent` | method |
| 12 | `IOGPUResourceSetPurgeable` | method |
| 13 | `IOGPUDeviceCreateDeviceShmem` | scalar in 2 = {size, type}; struct out 16 = {u64 address, u32 size, u32 shmemID} |
| 14 | `IOGPUDeviceDestroyDeviceShmem` | scalar |
| 15 | `IOGPUNotificationQueueCreate` | scalar in 2 = {0x100, 0x20} (entries, entry size [infer]); struct out 16 = {u64 IODataQueue address, u32 queue id (non-zero)} |
| 16 | NotificationQueue finalize | method |
| 18 / 19 | `-[IOGPUMTLFence initWithDevice:]` / `dealloc` | method |
| 20 / 21 | `-[IOGPUMTLEvent initWithDevice:]` / `dealloc` | out 2 scalars = {u32 eventName, u64} |
| 22 | `IOGPUDeviceGetMemoryData` | struct |
| 24 | `IOGPUDeviceGetAllocatedSize` | scalar |
| 25 | CommandQueueCreate (step 2) | scalar in 2 = {queueID, notificationQueueID}: binds a queue to its notification queue |
| 26 | `IOGPUCommandQueueSubmitCommandBuffers` | scalar in 4 = {queueID, flags (0), count, stride}; struct in = count × stride bytes of per-command-buffer args |
| 27 | `IOGPUCommandQueueSetPriorityAndBackground` | method |
| 28 | `IOGPUCommandQueueSetQualityOfService` | method |
| 29 to 32 | `IOGPUMTLLateEvalEvent` init/dealloc/`setSignaledValue:`/`signaledValue` | method |
| 33 | `IOGPUDeviceSetDisplayParams` | scalar |
| 34 / 35 | `IOGPUDeviceSet/GetAppGPURole` | scalar |
| 36 | `IOGPUResourceSetOwnerIdentity` | scalar |
| 37 | `IOGPUResourceCreateIOSurface` | scalar |
| 38 / 39 | `IOGPUDeviceCreate/DestroyVNIODesc` | method |
| 40 to 49 | `IOGPUIOCommandQueue*` (MTLIO fast resource loading): create, finalize, set notification queue, submit, create/destroy/cancel IO command buffer, PerformIO, complete, barrier-complete | method |
| `IOConnectSetNotificationPort` type 0 | NotificationQueueCreate | port from `IODataQueueAllocateNotificationPort`; reference = queue id |

AGX adds driver-private selectors on the same connection [fact]:

- 0x100 (at device init);
- 0x102 (struct out 0x1c8, device info, at device init);
- 0x105 (from the `AGX::Device` destructor);
- 0x107 (async scalar, three inputs, with its own `IONotificationPort`, at
  device init);
- 0x108 (`-[AGXA11FamilyCommandQueue setCommandQueueConfig:...]`);
- 0x109 (consistent perf state enable, disable and query);
- 0x10b and 0x10c (`AGXA11FamilyDeadlineProfile` init and dealloc).

[infer] Selectors 0 to 0xff belong to the generic IOGPU family user client and
0x100 and up to the AGX subclass.

### 3.3 Resources [fact for layout, infer for meaning]

The type encoding of the input struct is
`IOGPUNewResourceArgs = { IOGPUNewResourceData = {I I S S S S C C C C I Q Q Q I union{ {Q Q Q I}, {I I I I [2Q]} }} }`
followed by driver-specific bytes. AGX's version is `AGXNewTextureDataStruc`,
which embeds `IOGPUNewResourceData`.

- The low 4 bits of the first u32 are the resource type. For type 0 (buffer
  [infer]) the length is read at `+0x48`.
- Bit 6 of the byte at `+0x14` together with reply flag bit 0 asks for
  zero-fill.

The reply (`IOGPUResourceCreate` stores it into the IOGPUResource CF object)
appears to hold:

- `+0x00` GPU virtual address (`IOGPUResourceGetGPUVirtualAddress`);
- `+0x08` CPU address already mapped in the task;
- `+0x10` u64;
- `+0x18` flags;
- `+0x1c` u32 resource ID;
- `+0x20` resident size;
- `+0x28` u64;
- `+0x30` 16 bytes;
- `+0x40` u64;
- `+0x48` GPU VA length;
- `+0x50` onward: driver-private bytes, returned by `IOGPUResourceGetPrivate`.

[infer] The kernel maps resource and shared memory straight into the caller and
returns addresses. User space never calls `IOConnectMapMemory` on this path.

### 3.4 Command buffers: shared memory, kernel commands, submit, completion [fact]

**Shared-memory pools.** `IOGPUMetalDevice` creates one `IOGPUMetalDeviceShmemPool`
per kind, through sel 13 with these `shmemType` values:

| type | kind | default size |
|---|---|---|
| 0 | segment list | 0x4000 |
| 1 | kernel command buffer | 0x4000 |
| 2 | debug buffer | `vm_page_size` |
| 3 | sideband | 0x4000 |
| (separate pool) | IO kernel command list | `vm_kernel_page_size` |

Subclasses can override the sizes with `initial*ShmemSize`.

**Kernel command stream.** The kernel command buffer holds records of
`{u32 type, u32 size, payload}`:

- signal shared event: type 5, size 0x18, payload
  `IOGPUKernelCommandSignalOrWaitEventArgs {u32 eventName, u32, u64 value}`;
- wait event: type 6 with barrier, 0xa without.

GPU work records come from the driver (AGX) through
`IOGPUMetalCommandBufferStorageBeginKernelCommands` /
`EndKernelCommands` and `-reserveKernelCommandBufferSpace:`.

**Segment list (resource residency).**
`IOGPUSegmentListHeader {Q, I, I, IOGPUSegmentResourceListHeader[]}`, where
`IOGPUSegmentResourceListHeader = {Q, I×6, IOGPUSegmentResourceDescriptorGroup[]}`
and `IOGPUSegmentResourceDescriptorGroup = {u32 resID[6], u32 flags[6], u16[6], u16, u16}`.
Header types are `eIOGPUSegmentListShmemHeaderTypeSegmentList` and
`...KernelCommandList`.

**Submit arguments.** `IOGPUCommandQueueCommandBufferArgs {III (@?|Q) (@?|Q) I}`
is 0x28 bytes (`-[IOGPUMetalDevice cmdBufArgsSize]`); AGX uses 0x38:

- `+0x00` kernel-command shmemID;
- `+0x04` segment-list shmemID;
- `+0x08` sideband shmemID (or 0);
- `+0x10` "scheduled" block (the pointer from `_Block_copy`);
- `+0x18` "completed" block;
- `+0x20` debug shmemID (or 0).

`-[IOGPUMetalCommandQueue _submitCommandBuffers:count:]` fills one record per
command buffer with `fillCommandBufferArgs:commandQueue:` and sends them all in
a single sel 26. If the submit fails, every buffer is failed with an MTL
command-buffer error: 0xe00002e2 gives 7, 0x10000003 gives 15, and anything
else gives 1.

**Completion.** It goes through an `IODataQueue` (standard
`IODataQueueShared.h` layout) at the address returned by sel 15:

- Command-queue entries are 32 bytes: `{u64 block, u64 startTicks, u64 endTicks, u32 error}`.
- `IOGPUNotificationQueueDispatchAvailableCompletionNotifications` dequeues
  entries, converts ticks to ns, and calls `block->invoke(block, start, end, err)`
  followed by `_Block_release`.
- The scheduled block calls `-[_MTLCommandBuffer didScheduleWithStartTime:endTime:error:]`.
  The completed block calls `-[_MTLCommandQueue commandBufferDidComplete:startTime:completionTime:error:]`.
- `err` is a `kIOGPUCommandBufferCallbackError*` value: None, Timeout, Hang,
  PageFault, SubmissionsIgnored, BackgroundExecutionNotPermitted, NotPermitted,
  OutOfMemory, ExceededHardwareLimit, OutOfMemoryForParameterBuffer,
  InvalidResource, InnocentVictim, DeviceRemoved, ProtectionViolation and
  StackOverflow.
- IO-queue entries are 16 bytes: `{u64 block, u32 status}`.
- [infer] The kernel wakes user space with the usual IODataQueue
  "data available" mach message on the port registered with
  `IOConnectSetNotificationPort(type 0)`. One notification queue (256 × 32 B)
  is created per command queue.

So, seen from the kernel, one command buffer means: two block cookies, which
must be echoed back exactly (once when scheduled, once when completed); a
kernel command stream; and a resource list.

---

## 4. A minimal third-party driver

### 4.1 Hard requirements from Metal [fact]

1. The registry service and the two properties from 1.3, and exactly one such
   service.
2. A bundle at `/System/Library/Extensions/<MetalPluginName>.bundle` whose
   `<MetalPluginClassName>` is a subclass of `_MTLDevice` and implements
   `-initWithAcceleratorPort:(io_service_t)`.
3. The object must conform to `MTLDevice` and `MTLDeviceSPI`. Both conformances
   are asserted. Inheriting from `_MTLDevice` gives `MTLDeviceSPI` [infer: AGX
   declares it on `AGXA11FamilyDevice`; declare it on our class to be safe].
4. It must respond to `featureProfile`, which `initLimits` and
   `initFeatureQueries` call during `MTLAddDevice`.

### 4.2 Two ways to build it [infer]

**A. Subclass the IOGPU classes, as AGX does.**

The kernel implements the IOGPU user-client protocol on the `IOAcceleratorES`
service (`newUserClient` type 1). In return we get resource objects, shared
memory pools, kernel command and segment-list storage, submit, completion
notification, events and fences, and `registryID`/`acceleratorPort` handling,
all for free.

The minimum kernel surface:

- selectors 6, 2, 0 and 4 (device open);
- 13 and 14 (shmem: five pools are created at init, and init fails if any
  pool fails);
- 9 and 10 (resources);
- 7, 8, 15, 16 and 25 (queue and notification queue);
- 26 (submit, and later two IODataQueue completions per command buffer);
- 20 and 21 (events, if any client uses `MTLSharedEvent`);
- the data-queue notification port.

`IOGPUMetalSuballocator` and the shmem pools also need the IOGPU
`MTLResourceListPool` and related allocations to work.

**B. Subclass the Metal base classes directly**:
`_MTLDevice`, `_MTLCommandQueue`, `_MTLCommandBuffer`, `_MTLCommandEncoder`,
`_MTLResource`, `_MTLRenderPipelineState`, `_MTLSamplerState` and
`_MTLDepthStencilState`.

We define our own user client on `IOAcceleratorES`, for example: open, GEM-like
buffer alloc/map/free, submit an Adreno ring/IB with fence, and a completion
IRQ through an `IODataQueue` or async `IOConnectCallAsync`. This fits what our
kernel already does to drive the Adreno (power, zap, CP, ring). We then
implement `submitCommandBuffers:count:` and call
`didScheduleWithStartTime:...` and `commandBufferDidComplete:...` (or the
`_MTLCommandBuffer` equivalents) ourselves.

This is less coupling to an undocumented ABI, but we also lose IOGPU's resource
accounting, `newFence`, `registryID` and `maxBufferLength` (these come from IOGPU
and we would have to write them ourselves).

### 4.3 Smallest class set that should satisfy CoreAnimation [infer]

- **Device** (`_MTLDevice` or `IOGPUMetalDevice` subclass):
  - `initWithAcceleratorPort:`, `featureProfile`, `vendorName`/`familyName`/
    `productName`, `architecture`, `registryID` (CAMetalLayer `init` reads it),
    `acceleratorPort`;
  - `newCommandQueueWithDescriptor:` (CA calls `newCommandQueue`);
  - `newBufferWithLength:options:` and `newBufferWithBytes:...`;
  - `newTextureWithDescriptor:` and `newTextureWithDescriptor:iosurface:plane:`
    (CA renders into IOSurfaces);
  - `newSamplerStateWithDescriptor:` and `newDepthStencilStateWithDescriptor:`;
  - `newLibraryWithData:` / `newLibraryWithURL:` / `newDefaultLibraryWithBundle:`
    (the base handles metallib parsing);
  - `newRenderPipelineStateWithDescriptor:options:reflection:error:completionHandler:`,
    which needs an AIR to Adreno compiler. This is the real work and is covered
    separately (`build/metalre-sh`);
  - `compiler` (it may return nil if every pipeline path is overridden);
  - `maxThreadsPerThreadgroup`, `minimumTextureBufferAlignmentForPixelFormat:`,
    `heapBufferSizeAndAlignWithLength:options:`, `supportsSampleCount:`,
    `singleFPConfig`/`halfFPConfig`.
  - CA uses `supportsFamily:` (10 sites in `CA::OGL::new_metal_context`) and
    `supportsFeatureSet:` (from the `build/metalre-ca` selector survey). Their
    answers come from `featureProfile` and the `_featureQueries`.
- **Queue**: `commandBuffer`, `commandBufferWithUnretainedReferences`,
  `submitCommandBuffers:count:`.
- **Command buffer**: `renderCommandEncoderWithDescriptor:`, `blitCommandEncoder`,
  and completion reporting. `addCompletedHandler:`, `waitUntilCompleted`,
  `presentDrawable:` and `commit` come from the base.
- **Render encoder**: `setRenderPipelineState:`, `setVertexBuffer:/Bytes:`,
  `setFragmentBuffer:/Bytes:/Texture:/SamplerState:`, `setViewport:`,
  `setScissorRect:`, `setCullMode:`, `setDepthStencilState:`,
  `drawPrimitives:vertexStart:vertexCount:(instanceCount:)`,
  `drawIndexedPrimitives:...` and `endEncoding`. The full list CA uses is in
  `build/metalre-ca/qc_metal_sels.txt`.
- **Blit encoder**: `copyFromTexture:...`, `copyFromBuffer:...toTexture:` and
  `fillBuffer:` as CA needs them.
- **Resources**:
  - buffers: `contents`, `length`, `gpuAddress`, `didModifyRange:`;
  - textures: `replaceRegion:mipmapLevel:slice:withBytes:bytesPerRow:bytesPerImage:`
    (CA uses it), `getBytes:...`, `iosurface`, `newTextureViewWithPixelFormat:`;
  - pipeline, sampler and depth-stencil objects, each wrapping Adreno state.

---

## 5. The legacy MTLIOAccel / IOAccelerator path (present, unused by AGX here) [fact]

- Metal.framework still has a complete parallel set of classes:
  - `MTLIOAccelDevice : _MTLDevice` (isize 54104, with `initWithAcceleratorPort:`
    and ivars `_deviceRef` (`__IOAccelDevice`) and `_sharedRef` (`__IOAccelShared`));
  - `MTLIOAccelCommandQueue`, `MTLIOAccelCommandBuffer`,
    `MTLIOAccelRenderCommandEncoder`, `MTLIOAccelResource`/`Buffer`/`Texture`/
    `Heap`, `MTLIOAccelDeviceShmem(Pool)`, `MTLIOAccelResourcePool`, and others.
- They are built on IOAccelerator.framework, which uses several user-client
  types:
  - `IOServiceOpen` type 1 is the device: selectors 7 (API name), 2, 0, 5 at
    create; 1 name; 6 trace ID; 4 trace filter.
  - Type 2 is `IOAccelShared`: 7 at create; 5 and 6 shmem create/destroy;
    8 fence memory; 9 and 10 events; 11 memory data; 13 allocated size;
    resource create/destroy/pageoff/finish/purgeable are 0/1/2/3/4.
  - Type 4 is the command queue: `IOConnectAddClient` to shared; async 0 for
    completion; 1 submit; 2 priority; 4 QoS; 5.
  - `IOAccelContextCreate` uses a type passed by the caller, plus
    `IOConnectAddClient`: 0 finish; 1 exe name; 2 submit data buffers;
    3 request data buffer; 4 reclaim; 5 fence event; 6 block fences;
    7 background; `IOConnectMapMemory` types 0, 1 and 2.
- AGXMetalA11 does not reference any `MTLIOAccel*` class: its classrefs and
  superclasses are only `IOGPUMetal*` and `_MTL*`. [infer] Path B in 4.2
  could equally subclass `MTLIOAccelDevice` to reuse its storage machinery, but
  then the kernel would have to speak this older, multi-client protocol.

---

## 6. Open questions

1. Confirm the exact `MetalPluginName` and `MetalPluginClassName` values on a
   real A11 kernelcache. The inference is `AGXMetalA11` and `AGXA11Device`; we
   do not need them, only the mechanism.
2. Decide between path A and path B. Path A needs many details still unknown:
   - the meaning of the sel 2 and sel 4 outputs and of the N shared pointers;
   - every field of `IOGPUNewResourceData` and of the resource reply;
   - the shmem headers;
   - whether submit also needs the IOGPU global comm page (`__globalGPUCommPage`).
   Path B needs only our own ABI.
3. Is `MTLDeviceSPI` conformance inherited from `_MTLDevice`, or must the
   subclass declare it? Check `class_conformsToProtocol` at runtime.
4. Which `featureProfile` value suits an Adreno 506 without making CA pick
   features we cannot provide (tile shaders, memoryless, imageblocks)? We have
   to map profile values to families, and decide which of `supports*` and
   `max*` to override.
5. Shader compilation. CA ships AIR inside metallibs (QuartzCore's
   `default.metallib`). The driver has to compile AIR for Adreno in process,
   instead of through MTLCompilerService plus the AGXCompilerCore plugin
   (`-[MTLCompiler initWithTargetData:cacheUUID:pluginPath:device:compilerFlags:]`,
   `AGX::Compiler::initialize`). This is tracked in the shader RE notes.
6. Code signing and loading of a non-shared-cache bundle in every Metal client,
   including the sandboxed apps and daemons that dlopen it.
7. `CAMetalContextCreate` and `CAMetalLayer` may need more from the device than
   the list above, for example `newTextureWithDescriptor:iosurface:plane:`
   semantics or compression and `protectionOptions`. Cross-check with
   `build/metalre-ca`.
