/*
 * mtl-probe's image-layer function-constant set (TimgA2Xhf_Isrc/A1, docs/metal-ca-variants.md
 * section 5: all 58 constants of fixed_frag_lph_cph) and its cache-miss variant, shared by
 * mtl-probe-ca.c (the CA frame tests) and fc-host.c (check.sh: the miss variant must not be in
 * the cache and must take the generic fallback).
 *
 * The miss variant is the same set with fc_clamp_color 1: the colour is clamped to [0, 1],
 * which changes nothing for BGRA8 texels, so the fallback's output must equal the cached set's.
 * (Until boot 150 the variant was fc_noise_width 7 without a noise texture or noise scale: the
 * shader then adds NaN, compiled to a constant 0 output, so no draw could pass; that set also
 * reached the cache through the console's fc-miss lines, so the "fallback" test ran a cached
 * 5-instruction shader. fc-misses.py now leaves mtl-probe's misses out.)
 * SPDX-License-Identifier: MIT
 */
#ifndef PROBE_IMGSET_H
#define PROBE_IMGSET_H

static const char *const pis_u8[] = {
	"fc_attachment_count", "fc_blend_function", "fc_color_inputs0", "fc_color_inputs1", "fc_coord_function0",
	"fc_coord_function1", "fc_dest_count", "fc_dest_index", "fc_destination_function", "fc_filter0", "fc_filter1",
	"fc_image_count", "fc_image_function0", "fc_image_function1", "fc_memoryless_index0", "fc_memoryless_index1",
	"fc_noise_width", "fc_plane_count0", "fc_plane_count1", "fc_texcoord_count0", "fc_texcoord_count1",
	"fc_texture_function", "fc_vertex_layout",
};
static const unsigned char pis_u8v[] = { 1, 54, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0, 1, 0, 1, 0 };
static const char *const pis_b1[] = {
	"fc_clamp_color", "fc_color_opaque0", "fc_color_opaque1", "fc_debug_xr", "fc_extended_range",
	"fc_framebuffer_fetch", "fc_framebuffer_sample", "fc_generic", "fc_has_asg_77_weights", "fc_has_attachment_0",
	"fc_has_attachment_1", "fc_has_attachment_2", "fc_has_color_cube0", "fc_has_color_cube1", "fc_has_color_params",
	"fc_has_color_trc0", "fc_has_color_trc1", "fc_has_edr_factor", "fc_has_gamma_luts", "fc_has_hdr_scale",
	"fc_has_image_0A", "fc_has_image_0B", "fc_has_image_0C", "fc_has_image_1A", "fc_has_image_1B", "fc_has_image_1C",
	"fc_has_lod_bias", "fc_has_lut_tex", "fc_has_noise_scale", "fc_has_noise_tex", "fc_has_premultiply",
	"fc_has_ycbcr_matrix", "fc_unbounded_range",
};
static const unsigned char pis_b1v[] = { 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0,
	1, 0, 0, 0, 0, 0, 0 };
_Static_assert(sizeof(pis_u8) / sizeof(pis_u8[0]) == sizeof(pis_u8v) &&
    sizeof(pis_b1) / sizeof(pis_b1[0]) == sizeof(pis_b1v) && sizeof(pis_u8v) + sizeof(pis_b1v) + 2 == 58,
    "58 constants (plus fc_color_opcodes0/1, uchar3 0)");
/* the miss variant: pis_b1[PIS_MISS_B1] = 1 */
#define PIS_MISS_B1 0   /* fc_clamp_color */

#endif
