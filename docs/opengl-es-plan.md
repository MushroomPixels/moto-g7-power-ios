# OpenGL ES on the Adreno 506 under iOS 16: findings and plan

Status 2026-12-27: investigation only. Findings come from reading the image list, load commands
and C strings of this build's dyld shared cache (iOS 16.7.16 / 20H392, iPhone10,3) on the PC;
nothing from Apple's software is published here beyond names.

## How iOS 16 OpenGL ES finds its GPU driver (observed)
- `OpenGLES.framework/OpenGLES` (EAGL, the public API) looks for the IOKit service
  `IOAcceleratorES` (or `IOAcceleratorESLegacy`) and loads `OpenGLES.framework/GLEngine.bundle`.
- `GLEngine` is Apple's GL state engine. It links `libGFXShared`, `libGLImage`,
  `libGLProgrammability` (GLSL compiler front end) and `libCVMSPluginSupport`, and no GPU code.
- `libGFXShared.dylib` reads the accelerator service's properties `IOGLESBundleName` and
  `IOGLESMetalBundleName` (choice via `UseMetal` / `IOGLESDefaultUseMetal`), loads
  `/System/Library/Extensions/%s.bundle`, and resolves the GPU driver's entry points by name:
  131 `gld*` functions (`gldInitializeLibrary`, `gldGetVersion`, `gldCreateDevice`,
  `gldPopulateRendererInfo`, `gldChoosePixelFormat`, `gldCreateShareGroup`, `gldCreateContext`,
  `gldAttachDrawable`, `gldPopulateContextDispatch`, `gldUpdateDispatch`, framebuffer, texture,
  buffer, program, vertex-array, fence, query, sampler and compute-queue groups, ...,
  `gldTerminateLibrary`). This is Apple's GLD driver plug-in model (as in macOS OpenGL).
- This build has no GPU-specific GL driver bundle in the cache; the only AGX user-space driver
  is `AGXMetalA11.bundle` (Metal). `GPUSupport.framework/libGPUSupportMercury.dylib` links
  IOAccelerator and the GL helper libraries and references `GLDContext`.
- Our kernel (`SweetFramebuffer.cpp`) already publishes an empty `IOAcceleratorES` service.

## Integration point
Publish `IOGLESBundleName = OceanGLD` on `IOAcceleratorES` and install
`/System/Library/Extensions/OceanGLD.bundle` (outside the shared cache, so it can be added to
the root image). GLEngine then drives our bundle through the `gld*` interface; the bundle drives
the Adreno through `/dev/oceangpu` (later an IOKit user client with SMMU-isolated memory).

## Plan
1. **Fast userland iteration.** Every root-image change costs a 14-minute pull, a sudo install
   and a block sync. Carry development files in the boot image instead (a small HFS ramdisk
   mounted at boot, e.g. under /private/var/ocean), so a driver change only needs a new
   `fastboot boot` image. Implemented (offline-checked, not booted yet): docs/dev-payload.md
   (`tools/ocean-devpayload.sh`, `tools/mkboot-xnu.sh --devpayload=`, the one-time loader
   `ocean-root-tweaks.py --devpayload`; `--devpayload-ext=OceanGLD` for this bundle).
2. **Probe driver.** An `OceanGLD` bundle exporting all 131 `gld*` symbols as logging stubs,
   plus a test program that creates an `EAGLContext`. Log the call order, return values GLEngine
   expects, and the arguments, to learn the ABI step by step.
3. **Reverse-engineer the GLD ABI** where the probe is not enough: what GLEngine passes into
   `gldCreateDevice` / `gldCreateContext` / `gldPopulateContextDispatch` and the structures behind
   them (renderer info, pixel formats, context dispatch, drawable attach), from GLEngine and
   libGFXShared code.
4. **Back end.** Implement the needed `gld*` calls on top of Mesa: the gallium freedreno a5xx
   driver (MIT) and ir3 compiler, built for iOS arm64, submitting through `/dev/oceangpu`.
   Whether GLEngine hands the driver GL state (driver translates state to Adreno packets) or
   lets the driver replace the GL dispatch table (`gldPopulateContextDispatch`) decides how much
   of Mesa's GL front end is used; step 3 answers that.
5. **Presentation.** `gldAttachDrawable` / `gldPresentFramebufferData` with CAEAGLLayer: render
   into IOSurfaces that our framebuffer driver (SweetFramebuffer) composites.
6. **Safety before general use.** GPU SMMU translation (docs/gpu-smmu-notes.md) and an IOKit
   interface usable by non-root apps.

Each step ends in something testable on the phone; steps 2-3 are research with uncertain size.
