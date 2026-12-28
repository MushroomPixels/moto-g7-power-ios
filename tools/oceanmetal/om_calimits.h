/*
 * OceanMetal: CoreAnimation's Metal limits word, corrected where CA reads it
 * (docs/metal-ca-compositing.md 6.2, "CA limits word").
 *
 * CA::OGL::new_metal_context (QuartzCore 20H392) packs device answers into
 * a 32-bit limits word at MetalContext + 0xa3c. supportsFamily: Apple1
 * (YES from _MTLDevice's featureProfile 0) sets, among others:
 *   0x1  PVRTC compressed images (formats 160-166: refused by this driver),
 *   0x4  '420f' / '420v' / 'yuvs' as Metal's native YCbCr formats (500 / 501:
 *        one texture whose sampler converts; the A5xx has no YUV formats),
 *   0x8  '2vuy' native (562).
 * Answering Apple1 NO clears them but also bit 0x100000 (half-precision
 * shaders, ORed with supportsNativeHardwareFP16) and 0x600000, and CA then
 * asks for fixed_frag_lpf_cpf, which the shader cache does not have
 * (boots 140/141: "Metal failed to specialize fragment function", backboardd
 * aborted twice). So Apple1 stays YES and only those three format bits are
 * cleared, in place, right after new_metal_context's last store before it
 * reads them back: at its supportsTileShaders call. There the caller's x21
 * is the MetalContext, and the code at the return address is
 *   ldr w8, [x21, #0xa3c]; cmp w0, #0; mov w9, #0x800000
 * which this checks word for word (and that the context's device at + 0xb20
 * is the device being asked) before touching anything. With bit 0x4 clear,
 * CA draws a bi-planar '420f' surface as an R8 and an RG8 plane texture
 * (TimgA2Xhfc_Iybr and friends, mtl-probe YCBCR).
 *
 * Pure function, host-tested (calimits-host.c).
 * SPDX-License-Identifier: MIT
 */
#ifndef OM_CALIMITS_H
#define OM_CALIMITS_H

#include <stdint.h>

#define OM_CA_LIMITS_OFF 0xa3cu         /* MetalContext: the limits word */
#define OM_CA_DEVICE_OFF 0xb20u         /* MetalContext: id<MTLDevice> */
#define OM_CA_LIMITS_CLEAR 0xdu         /* 0x1 PVRTC, 0x4 native 420/yuvs, 0x8 native 2vuy */

/* the three instructions after new_metal_context's bl to supportsTileShaders */
static const uint32_t om_ca_tile_site[3] = { 0xb94a3ea8u, 0x7100001fu, 0x52a01009u };

/* CODE: the words at the caller's return address; CTX: the caller's x21; SELF: the device.
 * Returns the bits cleared (0: not that call site, or nothing to clear); *OLD gets the word as
 * it was (0 when not the site). */
static inline uint32_t
om_ca_limits_fix(const uint32_t *code, uint8_t *ctx, const void *self, uint32_t *old)
{
	*old = 0;
	if (code == 0 || ((uintptr_t)code & 3u) != 0 || code[0] != om_ca_tile_site[0] ||
	    code[1] != om_ca_tile_site[1] || code[2] != om_ca_tile_site[2]) {
		return 0;
	}
	if (ctx == 0 || ((uintptr_t)ctx & 7u) != 0 || *(const void *const *)(ctx + OM_CA_DEVICE_OFF) != self) {
		return 0;
	}
	uint32_t *w = (uint32_t *)(ctx + OM_CA_LIMITS_OFF);
	*old = *w;
	uint32_t clr = *w & OM_CA_LIMITS_CLEAR;
	*w &= ~OM_CA_LIMITS_CLEAR;
	return clr;
}

#endif
