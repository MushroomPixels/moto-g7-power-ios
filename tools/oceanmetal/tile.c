/*
 * OceanMetal: tile shaders are not supported (docs/metal-tile-shaders.md).
 *
 * The device says supportsTileShaders NO (surface.c) and no Apple GPU family
 * (supportsFamily: NO), so CoreAnimation never builds a tile pipeline: its
 * only tile users (BlurState::tile_downsample, MetalContext::warmup_shaders)
 * are gated by that answer and fall back to render-pass downsamples. This
 * file makes the rest of the tile API answer consistently with that instead
 * of going through the generic zero stub / null sink (oceanmetal.c), which
 * would return a nil pipeline with no NSError and drop a tile dispatch
 * silently:
 *
 *   device   newRenderPipelineStateWithTileDescriptor:options:reflection:error:
 *            (and the completionHandler: form): nil plus an NSError;
 *   pipeline imageblockSampleLength, imageblockMemoryLengthForDimensions:,
 *            maxTotalThreadsPerThreadgroup (tile threads) 0,
 *            threadgroupSizeMatchesTileSize NO;
 *   encoder  tileWidth / tileHeight 0 (no tiles: sysmem rendering);
 *            dispatchThreadsPerTile: fails the command buffer (logged);
 *            setTileBytes/Buffer/Texture/SamplerState: logged no-ops.
 *
 * mtl-probe's M11 tile line checks these values.
 *
 * SPDX-License-Identifier: MIT
 */
#include "om_obj.h"
#include "m8.h"

#define TILE_WHY "tile shaders are not supported (supportsTileShaders NO)"
#define SZ "{MTLSize=QQQ}"

static id
dev_newTilePipeline(id self, SEL _cmd, id desc, uint64_t options, id *reflection, id *error)
{
	(void)desc;
	(void)options;
	NOTE(self, _cmd);
	om_log("newRenderPipelineStateWithTileDescriptor: ", TILE_WHY);
	if (reflection) {
		*reflection = NULL;
	}
	if (error) {
		*error = om_nserror("newRenderPipelineStateWithTileDescriptor", TILE_WHY);
	}
	return NULL;
}

static void
dev_newTilePipelineHandler(id self, SEL _cmd, id desc, uint64_t options, void *block)
{
	(void)desc;
	(void)options;
	NOTE(self, _cmd);
	om_log("newRenderPipelineStateWithTileDescriptor: ", TILE_WHY);
	if (block) {
		id err = om_nserror("newRenderPipelineStateWithTileDescriptor", TILE_WHY);
		/* MTLNewRenderPipelineStateWithReflectionCompletionHandler: (state, reflection, error) */
		((void (*)(void *, id, id, id))((struct om_block *)block)->invoke)(block, NULL, NULL, err);
	}
}

static uint64_t
zero_u64(id self, SEL _cmd)
{
	NOTE(self, _cmd);
	return 0;
}

static uint64_t
zero_u64_size(id self, SEL _cmd, struct mtl_size s)
{
	(void)s;
	NOTE(self, _cmd);
	return 0;
}

static BOOL
no_b(id self, SEL _cmd)
{
	NOTE(self, _cmd);
	return NO;
}

static void
renc_dispatchThreadsPerTile(id self, SEL _cmd, struct mtl_size s)
{
	(void)s;
	NOTE(self, _cmd);
	struct om_cb *c = om_enc_cb(self);
	if (c) {
		cb_fail(c, "dispatchThreadsPerTile: " TILE_WHY);
	}
}

static void
renc_nop_p_q_q(id self, SEL _cmd, const void *a, uint64_t b, uint64_t c)
{
	(void)a;
	(void)b;
	(void)c;
	NOTE(self, _cmd);
}

static void
renc_nop_id_q_q(id self, SEL _cmd, id a, uint64_t b, uint64_t c)
{
	(void)a;
	(void)b;
	(void)c;
	NOTE(self, _cmd);
}

static void
renc_nop_id_q(id self, SEL _cmd, id a, uint64_t b)
{
	(void)a;
	(void)b;
	NOTE(self, _cmd);
}

/* class_addMethod keeps a method the class already has (another file's real
 * implementation, registered earlier, wins) and then only returns NO: not an
 * init failure here */
static int
add(Class c, const char *sel, void *imp, const char *types)
{
	(void)class_addMethod(c, sel_registerName(sel), (IMP)imp, types);
	return 1;
}

int
om_tile_init(Class dev)
{
	int ok = 1;
	ok &= add(dev, "newRenderPipelineStateWithTileDescriptor:options:reflection:error:",
	    (void *)dev_newTilePipeline, "@48@0:8@16Q24^@32^@40");
	ok &= add(dev, "newRenderPipelineStateWithTileDescriptor:options:completionHandler:",
	    (void *)dev_newTilePipelineHandler, "v40@0:8@16Q24@?32");

	Class c = g_cls[K_PIPE];
	ok &= add(c, "imageblockSampleLength", (void *)zero_u64, "Q16@0:8");
	ok &= add(c, "imageblockMemoryLengthForDimensions:", (void *)zero_u64_size, "Q40@0:8" SZ "16");
	ok &= add(c, "maxTotalThreadsPerThreadgroup", (void *)zero_u64, "Q16@0:8");
	ok &= add(c, "threadgroupSizeMatchesTileSize", (void *)no_b, "B16@0:8");

	c = g_cls[K_RENC];
	ok &= add(c, "tileWidth", (void *)zero_u64, "Q16@0:8");
	ok &= add(c, "tileHeight", (void *)zero_u64, "Q16@0:8");
	ok &= add(c, "dispatchThreadsPerTile:", (void *)renc_dispatchThreadsPerTile, "v40@0:8" SZ "16");
	ok &= add(c, "setTileBytes:length:atIndex:", (void *)renc_nop_p_q_q, "v40@0:8r^v16Q24Q32");
	ok &= add(c, "setTileBuffer:offset:atIndex:", (void *)renc_nop_id_q_q, "v40@0:8@16Q24Q32");
	ok &= add(c, "setTileTexture:atIndex:", (void *)renc_nop_id_q, "v32@0:8@16Q24");
	ok &= add(c, "setTileSamplerState:atIndex:", (void *)renc_nop_id_q, "v32@0:8@16Q24");
	return ok;
}
