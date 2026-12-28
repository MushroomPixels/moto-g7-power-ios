/*
 * The two M7 scenes (docs/metal-m7-validation.md section 2,
 * tools/oceangpu/gen-pipe.py PIPES) as Metal client data: shared by
 * mtl-probe's M8 test (through the Metal API) and m8-host.c (the offline
 * check of the driver's stream against gen-pipe.py). Needs uint8_t /
 * uint32_t from the includer. Our data, no Apple content.
 * SPDX-License-Identifier: MIT
 */
#ifndef OM_M8_SCENE_H
#define OM_M8_SCENE_H

#define M8_W 64
#define M8_H 64
#define M8_SENTINEL 0x55555555u
#define M8_TEX_W 16
#define M8_TEX_H 16

/* pixel space -> NDC (x/32 - 1, 1 - y/32), column-major float4x4: exact */
static const float m8_mvp[16] = { 1.0f / 32, 0, 0, 0, 0, -1.0f / 32, 0, 0, 0, 0, 1, 0, -1, 1, 0, 1 };
static const float m8_texmat[4] = { 0.25f, 0.25f, 1.0f / 32, 0.0f };
static const float m8_lodbias[1] = { 0.0f };

struct m8_vtx_grad {            /* attribute 0 Float4 @0, attribute 3 UChar4Normalized @16 */
	float pos[4];
	uint8_t color[4];
};
struct m8_vtx_tex {             /* attribute 0 Float4 @0, 1 Float2 @16, 3 UChar4Normalized @24 */
	float pos[4];
	float tc[2];
	uint8_t color[4];
};
_Static_assert(sizeof(struct m8_vtx_grad) == 20, "grad stride");
_Static_assert(sizeof(struct m8_vtx_tex) == 28, "tex stride");

static const struct m8_vtx_grad m8_grad_vtx[3] = {
	{ { 4.25f, 3.5f, 0.5f, 1.0f }, { 255, 0, 0, 255 } },
	{ { 60.75f, 10.25f, 0.5f, 1.0f }, { 0, 255, 0, 160 } },
	{ { 20.5f, 61.75f, 0.5f, 1.0f }, { 0, 0, 255, 64 } },
};
static const struct m8_vtx_tex m8_tex_vtx[3] = {
	{ { 2.25f, 2.25f, 0.5f, 1.0f }, { 2.25f / 16, 2.25f / 16 }, { 255, 255, 255, 255 } },
	{ { 62.5f, 4.75f, 0.5f, 1.0f }, { 62.5f / 16, 4.75f / 16 }, { 255, 255, 255, 191 } },
	{ { 6.75f, 61.5f, 0.5f, 1.0f }, { 6.75f / 16, 61.5f / 16 }, { 255, 255, 255, 96 } },
};

/* Metal viewport {0, 0, 64, 64, znear 0.5, zfar 1}: z scale/offset 0.5 as M7's GL-style range */
#define M8_VP_ZNEAR 0.5
#define M8_VP_ZFAR 1.0

/* texel (i, j) of the 16x16 RGBA8 texture, R in the low byte */
static inline uint32_t
m8_texel(unsigned i, unsigned j)
{
	uint32_t r = 17 * i, g = 17 * j, b = ((i + j) & 1) ? 255 : 40, a = 255 - 8 * i;
	return r | g << 8 | b << 16 | a << 24;
}

/* the M7 shader pairs: pipelinelib function index (QuartzCore default.pipelinelib/functions,
 * the Nth embedded metallib, = build/metalre-sh/pl/libs/NNN.metallib) and function name */
#define M8_GRAD_VS_LIB 3
#define M8_GRAD_FS_LIB 4
#define M8_TEX_VS_LIB 5
#define M8_TEX_FS_LIB 70
#define M8_VS_NAME "fixed_vert_lph_spc"
#define M8_FS_NAME "fixed_frag_lph_cph"

#endif
