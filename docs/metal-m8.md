# M8 (driver side): real shaders and render state in OceanMetal

Status 2026-12-27: implemented in `tools/oceanmetal`, builds and passes `check.sh` offline. **Not run on
the phone.** Builds on docs/metal-m6.md (objects), docs/metal-shader-cache.md (cache + A5xx emitter) and
docs/metal-m7-validation.md (the two reference pipelines).

## Files
| file | what |
|---|---|
| `library.c` | `OceanMTLLibrary` / `OceanMTLFunction`; device `newDefaultLibrary`, `newDefaultLibraryWithBundle:error:`, `newLibraryWithFile:error:`, `newLibraryWithURL:error:`, `newLibraryWithData:error:` (dispatch_data), `newLibraryWithSource:...` (nil: no compiler); the shader cache loader |
| `render.c` | pipelines (`newRenderPipelineStateWithDescriptor:error:` with functions, `...options:reflection:error:`, both `completionHandler:` forms), `OceanMTLSamplerState` + `newSamplerStateWithDescriptor:`, render encoder state and draws |
| `m8core.[ch]` | no Objective-C: metallib function list / CNST parsing, function-constant values, descriptor values -> `oa5_pipeline` / `oa5_sampler`, the per-draw sequence through `tools/metalsh/ocean_a5xx_emit.c` (compiled into the bundle as is) |
| `m8.h` | the hooks between objects.c and the M8 files |
| `mtl-probe-m8.c`, `m8-scene.h` | the M8 test in mtl-probe; the scene data shared with the host check |
| `m8-host.c`, `m8-check.py` | offline check of the driver's stream against gen-pipe.py (run by `check.sh`) |
| `sysinc/{stdarg,stdbool,stddef,stdio,string}.h` | freestanding headers for the emitter and cache reader (libSystem `memcpy`, `memset`, `memcmp`, `strcmp`, `snprintf`, `vsnprintf`) |

objects.c changes (small, marked M8): `PIPE_M8` pipelines, `drawPrimitives:` with an M8 pipeline goes to
render.c, a per-encoder state slot, the `m8.h` hooks (`om_res_view`, `om_enc_pass`, `om_cb_append`,
`om_cb_fail`, `om_cb_use_texture`, `om_gpu_scratch`, ...), and textures now use fd5's linear layout (pitch
aligned to 64 pixels, rows padded to 32), which the texture descriptors assume (textures now live in
surface.c's `om_tex_layout`, which keeps that layout per mip level; IOSurface planes keep their own
bytes per row).

## Libraries and functions
- A library is the metallib's function list: NAME, TYPE, HASH (SHA-256 of the wrapped bitcode) and the
  per-function CNST table from the public metadata (`u16 count`, then `name\0, u8 MTLDataType, u16 index,
  u8 flags`). The file is copied; nothing is compiled.
- `newFunctionWithName:` / `...constantValues:error:` / `newFunctionWithDescriptor:error:` (+ the
  `completionHandler:` forms) bind the function to the cache entry (HASH, fc digest). Constant values are read
  with `MTLFunctionConstantValues`' `newIndexedConstantArray` / `newNamedConstantArray` (names resolved with
  the CNST table, `om_fc_add`): scalars (bool, char, short, int, their unsigned forms, half and float bits)
  and 8/16-bit vectors up to 32 bits (CA's `uchar3 fc_color_opcodes`; docs/metal-ca-variants.md). A
  function whose entry is missing is still returned; pipeline creation then fails and says why.
- The cache comes from `$OCEANMETAL_SHADER_CACHE` or `OceanMetal.bundle/ocean-shaders.cache` (next to the
  bundle executable, found with `dladdr`). `build.sh` copies `build/metalsh/ocean-shaders.cache` there
  (override with `OM_SHADER_CACHE`); `ocean-root-tweaks.py --oceanmetal` and the dev payload install it.

## Pipelines and draws
- Pipeline: both functions' cache entries, the vertex descriptor (31 attributes / layouts), colour
  attachments 0..7 (format, blending, factors, ops, write mask), alpha to coverage; `oa5_check_pipeline`
  (varying linkage by name, vertex attributes, formats, unsupported features). The code of each cache entry is
  copied once into a shared code heap (512 KB OceanMTLBuffers). MSAA is refused; depth/stencil formats are
  ignored (logged).
- Encoder: `setVertexBuffer:offset:atIndex:`, `setVertexBytes:length:atIndex:`, `setVertexBufferOffset:`,
  `setVertexBuffers:offsets:withRange:`, the fragment forms, `setVertex/FragmentTexture:atIndex:`,
  `setFragmentTextures:withRange:`, `setVertex/FragmentSamplerState:atIndex:`,
  `setFragmentSamplerStates:withRange:`, `setFragmentTexture:atTextureIndex:samplerState:atSamplerIndex:`,
  `setViewport:`, `setScissorRect:`, `setCullMode:`, `setFrontFacingWinding:`, `setTriangleFillMode:`
  (Fill only), `setBlendColorRed:green:blue:alpha:`, `setDepthBias:...` (ignored);
  `drawPrimitives:vertexStart:vertexCount:(instanceCount:(baseInstance:))`,
  `drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:(instanceCount:(baseVertex:baseInstance:))`.
  The M6 clear and built-in triangle are unchanged.
- Draws go straight into the command buffer's IB (`om_cb_stream`, no relocation table; m8core.c
  `om_m8_emit_ex`). The first draw of a render pass is the full sequence (restore, sysmem prep, fb-read
  barrier if needed, state, draw, CCU flush), like the M6 draws. A draw that directly follows another M8
  draw of the same encoder in the stream (nothing appended and no CPU step in between) continues the pass,
  as Mesa's batches do: it takes the previous draw's CCU flush back off the stream, emits no restore and no
  sysmem prep, and, when the pipeline is the same, no program packets (each pipeline's are made once by
  `oa5_prebake` at its first draw, copied after that). Its FS reading the render target gets the fb-read
  barrier plus the texture cache invalidate the restore did. Every draw ends with the CCU flush, so the
  stream is complete after any of them. Each buffer and texture is kept (`m_keep`) and put on the command
  buffer's list once per encoder, not once per draw. `OCEANMETAL_DRAW_FULL=1` restores the full sequence
  for every draw. Host bench (`m8-host bench`, 50 textured, blended draws): 739 → 275 dwords and 1.0 →
  0.37 µs (x86) per draw. Constant-buffer ranges the shaders push are copied
  into the stream when the draw is encoded; vertex/index/ldc/SSBO buffers and textures are read at execution.
  `set*Bytes:` data goes to a 64 KB per-encoder arena buffer that the command buffer keeps alive
  (associated object). Sampled textures are put on the command buffer's target list so a CPU change is
  uploaded before the submit.
- State choices: Mesa's, except gen-pipe.py's `VPC_VAR_DISABLE` with the position locations
  (`OCEANMETAL_MESA_STATE=1` drops it). The FS thread size is the cache entry's (FOUR_QUADS for
  `DOUBLE_THREADSIZE`, docs/metal-shader-perf.md §4); `OCEANMETAL_FS_TWO_QUADS=1` forces M7's TWO_QUADS,
  and then M8 streams equal M7's. A pushed constant range whose buffer is unbound is uploaded as zeros
  (`air2ir3 -ubo-speculate-all` pushes loads behind branches the draw may not take). Winding:
  `FRONT_CW` = `MTLWindingClockwise` (framebuffer space, as Vulkan/turnip; not verified on hardware).

## Offline check (`check.sh` -> `m8-check.py`)
m8-host cuts pipelinelib 3/4/5/70 out of `default.pipelinelib/functions` as the probe does, binds the
functions by HASH, builds the pipeline and draw state for the probe's Metal calls through m8core.c and the
emitter, and compares with gen-pipe.py:

```
M8 grad: cache entry 467 255; gen-pipe 618 dwords / 18 relocs, driver 618 / 18: IDENTICAL
M8 tex: cache entry 372 242; gen-pipe 730 dwords / 22 relocs, driver 730 / 22: IDENTICAL
M8 stream check passed
```
(the identical streams are the `OCEANMETAL_FS_TWO_QUADS=1` ones). The driver's default stream must differ
from them only in `HLSQ_CONTROL_0_REG.FSTHREADSIZE` and `SP_FS_CTRL_REG0.THREADSIZE` (the 3 known
register differences of the `OCEANMETAL_MESA_STATE=1` variant are listed). `m8-host pass` checks the
multi-draw path: the prebaked first draw equals om_m8_emit's stream (dwords and relocations), and a pass
of two draws (grad+grad, grad+tex, tex+grad, grad+fetch, fetch+fetch; "fetch" with framebuffer fetch)
equals the first draw up to its draw packet followed by the second from its state, without the program
packets for the same pipeline, with barrier + invalidate for fetch. The Objective-C glue
(descriptor reading, binding conversion) is not executed on the PC; m8-host mirrors it.

## Running on the phone
`tools/oceangpu/build-m7.sh` (for `build/oceangpu/m7/expect_*.h`), `python3 -I tools/metalsh/mkcache.py`,
`tools/oceanmetal/build.sh`, then install as in docs/metal-m6.md (or the dev payload). mtl-probe runs M6, then
M8 (`--no-m8` skips it). Expected lines (with the bundle's own `oceanmetal[...]` lines in between):

```
mtl-probe: M8: CoreAnimation shaders through the Metal API (library, pipeline, encoder state)
mtl-probe: M8 library: newLibraryWithURL: /System/Library/Frameworks/QuartzCore.framework/default.metallib: ok, functionNames count 141, newFunctionWithName: fixed_frag_lph_cph ok functionType 2, unknown name: nil
mtl-probe: M8 library: newDefaultLibrary: nil (mtl-probe has no default.metallib): ok
mtl-probe: M8: pipelinelib/3 (4568 bytes): newLibraryWithData: ok, newFunctionWithName: ok functionType 1
mtl-probe: M8: pipelinelib/4 (5992 bytes): ... functionType 2
mtl-probe: M8: pipelinelib/5 (4896 bytes): ... functionType 1
mtl-probe: M8: pipelinelib/70 (7324 bytes): ... functionType 2
mtl-probe: M8 grad: newRenderPipelineStateWithDescriptor: ok
mtl-probe: M8 grad: command buffer status 4 (Completed)
mtl-probe: M8 grad: expected covered 1590 got covered 1590 exact N off-by-1 M mismatching 0 (value 0 missing 0 extra 0) max error 0|1
|<64 columns GPU>|<64 columns expected>|      x 32 rows
mtl-probe: M8 grad: PASS (matches the M7 CPU reference within 1/255)
mtl-probe: M8 tex: ... expected covered 1779 got covered 1779 ... mismatching 0 ...
mtl-probe: M8 tex: PASS (matches the M7 CPU reference within 1/255)
mtl-probe: M8 PASS
```
Since the streams equal M7's, ogpu-pipe's result predicts M8's; a difference between them points at the
Objective-C glue (bindings, uploads) rather than the GPU state.

## Gaps
- Not run on hardware. CA's uber-shader function-constant sets are cached for the specs Apple precompiles
  (adapted to no memoryless attachments, docs/metal-ca-variants.md); a spec outside them has no entry.
- Only colour attachment 0 is rendered (objects.c's pass); no depth/stencil, MSAA, wireframe, compute, tile
  shaders; render.c's texture descriptors cover 2D, level 0 (surface.c can create more types, levels and formats).
- Pushed constants are captured at encode time, not at execution.
- Limits inherited from M6: 64 live buffers (each encoder using `set*Bytes:` adds a 64 KB arena, the code
  heap one per 512 KB), 16 render targets + sampled textures per command buffer, about 60 M8 draws per
  command buffer (48 K-dword IB), every live buffer uploaded at every commit. M10 (docs/metal-m10.md)
  removed the upload (mapped memory, only referenced resources synced), raised the list to 64 entries,
  registers every buffer a draw reads and pools the arenas.
- Reflection (`reflection:` out parameter) is always nil.
