# Tile shaders: does CoreAnimation need them?

Status 2026-12-27. **Decision: no.** OceanMetal keeps `supportsTileShaders` NO. CoreAnimation has a complete
non-tile path, and on the A506 (sysmem rendering, no tile memory) a tile dispatch would not save bandwidth. The
driver now gives explicit "not supported" answers for the rest of the tile API (`tools/oceanmetal/tile.c`).
mtl-probe checks that these answers agree with each other (`mtl-probe-tile.c`). Nothing has run on the phone.

Sources: QuartzCore from the 20H392 dyld cache, read with `build/glre/dsc.py` and
`build/metalre-ca/dis.py` (rizin), plus the symbol and call lists in `build/metalre-ca`. Tags: [obs] means read
in the binary, [inf] means inferred. Related: docs/metal-shader-cache.md §6 (`air2ir3 -tile-fallback`),
docs/metal-m11.md (compute), docs/metal-ca-usage.md and docs/metal-ca-compositing.md (CA's Metal use).

## 1. Where CA uses tile shaders

How CA learns the answer [obs]:
- `new_metal_context` sends `supportsTileShaders` once. It stores the answer as bit 23 (0x800000) of the
  context's feature word at `+0xa3c`.
- `MetalContext::get(ContextProperty 0x25)` returns that bit AND NOT a debug-option byte. [inf] The byte is
  most likely `CA_DISABLE_TILE_SHADERS`.
- Only one other piece of code reads the bit directly: `MetalContext::warmup_shaders` at `0x18847f1ac`.
  It checks the bit (and not the debug option) before it builds the tile pipelines and does a test
  `dispatchThreadsPerTile:`.

Every reader of property 0x25. These are all the `mov w1,#0x25` sites before a call through vtable
slot 0xa0, over all of QuartzCore's `__text` [obs]:

| function | use |
|---|---|
| `BlurState::tile_downsample(int N)` | the only caller of `MetalContext::tile_downsample_surface` (vtable slot 0x338). If the property is 0, it returns false before doing anything. |
| `GaussianBlurFilter::filter_alignment` | if the property is 0, it skips its tile-specific alignment |
| `ShadowNode::propagate_roi` | if the property is 0, it skips its tile-specific ROI adjustment |

Rows 2 and 3 [inf]: they pad offscreen bounds so that the tile kernel's integer `/N` works. They make no
draw calls.

What `tile_downsample_surface` does [obs]:
1. It takes `get_tile_pipeline(tile_downsample_N, attachment pixel format)`.
2. On the current render encoder it sends `setRenderPipelineState:`, `setTileTexture:dst atIndex:0` and
   `setTileBytes:` (a 4-byte `short2` offset: source origin / N − destination origin).
3. It calls `dispatchThreadsPerTile:{tileWidth/N, tileHeight/N, 1}`.

So the kernel reads the attachment that is being rendered and writes a destination 1/N the size.
`Context::tile_downsample_surface`, the base class version, returns 0.

`BlurState::tile_downsample` takes the tile path only if all of these hold [obs]:
- property 0x25 is set;
- the blur source is the surface currently attached as the render target (`ctx+0x118`);
- a 4-bit field of the source surface is ≥ N;
- a PingPong destination of size bounds/N can be created.

Otherwise it returns false.

## 2. The non-tile path (complete)

`Context::blur_surface` calls `tile_downsample` in three places [obs]. Each call is followed directly by the
non-tile code for the same step:

| step | tile attempt | fallback when it returns false |
|---|---|---|
| ×8 box downsample loop (property 0xe, always 1 on Metal) | `tile_downsample(8)` at `0x188338508` | `attach_dest`, `bind_surface` (source as a texture), `process_edges`, `PingPongState::render_pass`, `array_flush`, `unbind_surface`, `pop_surface`: one render pass into a 1/8 surface, drawn with bilinear taps of the source |
| ×4 loop | `tile_downsample(4)` at `0x188338734` | the same, as a 1/4 render pass |
| ×2 loop | `tile_downsample(2)` at `0x188338aac` | `BlurState::downsample_box_2` (render pass) |

Everything else in a blur uses only render passes: `downsample_blur_2/4`, `narrow_blur`, `single_pass_blur`,
`scale_and_dilate`, the upsample passes, `Context::downsample_surface` (`downsample4/6`, `asg`, `upsample`) and
`variable_masked_blur_surface`. Filters, masks and group opacity never reach the tile code. The fragment shaders of
this path are in the shader cache (`downsample_*`, `narrow_blur_*`, `upsample`, ...; docs/metal-shader-sweep.md).
They need no tile or imageblock support. [inf] This is the path Apple ships on GPUs without tile shaders
(A7–A10, Apple families 1–3), so it is a supported configuration, not a degraded one.

Gating summary: with `supportsTileShaders` NO:
- property 0x25 is 0;
- warmup skips its tile block;
- `get_tile_pipeline` is never called, so its `abort_with_payload` on failure cannot fire;
- the `CA_DISABLE_TILE_SHADERS` env var is not needed.

## 3. What tile shaders would save

Per `blur_surface` call, at most the first downsample step can use the tile kernel. Only that step has the
attached surface as its source; each later step reads the previous step's destination, which is not attached.

Savings per blur [obs + inf]:
- one render pass: attaching the 1/N destination, one quad, the pass end;
- on an Apple TBDR GPU, also the source's store and reload. The tile kernel reads the source from tile memory
  before the pass ends.
- A typical blur has 3 to 6 passes (downsamples, blur passes, upsample), so this is 1 of them.

On the A506 we render in sysmem (no GMEM binning), so both paths read the W×H source from memory once and write
W×H/N² [inf]:
- **Fallback:** a render-target switch plus one textured quad, a few hundred dwords of state, the same as every
  other CA pass.
- **Tile emulation:** a CCU flush, so the dispatch sees the pass's colour writes. Then a CS dispatch (about 280
  dwords, like the M11 streams) that reads the target through texture 30 − n and writes through an image store.

The bandwidth is the same, and the command-stream cost is about the same.

[inf] Quality differs slightly. `tile_downsample_8` averages all 64 texels. The 1/8 fallback approximates the
average from a few bilinear taps. That is CA's own choice for devices without tile shaders.

## 4. Why we do not implement them

Emulating them correctly needs all of the following:
1. A render-encoder dispatch with an end-of-pass compute dispatch.
2. A CCU flush between the pass's draws and the dispatch.
3. The `-tile-fallback` compile (docs/metal-shader-cache.md §6).
4. `tileWidth`/`tileHeight` = the whole target, so that one tile is the target.

Item 4 runs into a limit. `thread_position_in_threadgroup` then spans (W/N, H/N), far over the
1024-thread group limit. The fallback compile would have to remap it to the grid position, and the
`setThreadgroupSizeMatchesTileSize:` contract would be broken. The benefit is one pass per blur with no
bandwidth gain (§3).

**Recommendation:** keep `supportsTileShaders` NO and every Apple family NO. Revisit only if a profile on the
phone shows blur passes dominating and the pass-switch overhead (not bandwidth) as the cause.

## 5. Driver answers (`tools/oceanmetal/tile.c`)

Before this file, these calls went to the generic zero stub or null sink (oceanmetal.c). The tile pipeline
call returned nil without an NSError, and a tile dispatch was dropped silently. They now answer as follows:

| object | call | answer |
|---|---|---|
| device | `supportsTileShaders` (surface.c) | NO |
| device | `newRenderPipelineStateWithTileDescriptor:options:reflection:error:` | nil, with an NSError: "tile shaders are not supported (supportsTileShaders NO)" |
| device | `...:options:completionHandler:` | calls the block once with nil, nil, error |
| render pipeline | `imageblockSampleLength`, `imageblockMemoryLengthForDimensions:`, `maxTotalThreadsPerThreadgroup` | 0 |
| render pipeline | `threadgroupSizeMatchesTileSize` | NO |
| compute pipeline | `imageblockMemoryLengthForDimensions:` (compute.c) | 0 |
| render encoder | `tileWidth`, `tileHeight` | 0 (no tiles) |
| render encoder | `dispatchThreadsPerTile:` | fails the command buffer (logged; status Error) |
| render encoder | `setTileBytes/Buffer/Texture/SamplerState:` | logged no-ops |

`tile.c` adds its methods with `class_addMethod`, which keeps a method the class already has. A real
implementation registered earlier wins.

## 6. mtl-probe check

`mtl-probe-tile.c` runs after M11 and is part of mtl-probe's exit status. It checks:
- `supportsTileShaders` NO, and `supportsFamily:` Apple4–Apple7 NO;
- an `MTLTileRenderPipelineDescriptor` (BGRA8, threadgroupSizeMatchesTileSize) gives nil + error, in both forms;
- on a clearing pass on a 16×16 BGRA8 target: `tileWidth`/`tileHeight` are 0 and the pass completes (status 4);
- the same pass with `dispatchThreadsPerTile:` ends in status 5.

Expected line:
```
mtl-probe: M11 tile queries: supportsTileShaders NO, Apple4-7 NO, tile pipeline nil + error (newRenderPipelineStateWithTileDescriptor: tile shaders are not supported (supportsTileShaders NO)), completionHandler: calls 1 (nil, error), tileWidth 0 tileHeight 0, pass status 4, with dispatchThreadsPerTile: status 5: PASS
```
The probe also keeps M11's check that `tile_downsample_1` is refused as a compute pipeline.
