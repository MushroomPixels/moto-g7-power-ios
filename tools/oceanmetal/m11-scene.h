/*
 * The M11 compute test's parameters (docs/metal-m11.md), shared by
 * mtl-probe-m11.c (on the phone) and compute-host.c / m11-check.py (offline
 * stream check). The kernels are in m11-kernels.ll.
 * SPDX-License-Identifier: MIT
 */
#ifndef OM_M11_SCENE_H
#define OM_M11_SCENE_H

#define M11_LIB "m11"                   /* the cache's library name of m11.metallib */

/* m11_pattern: out[gid] = gid * 0x9e3779b1 ^ K, ids[gid] = tg << 16 | lid */
#define M11_PAT_GROUPS  16u
#define M11_PAT_LOCAL   64u
#define M11_PAT_N       (M11_PAT_GROUPS * M11_PAT_LOCAL)
#define M11_PAT_K       0x5eed1234u
/* the same kernel through dispatchThreads: with a partial last threadgroup */
#define M11_PAT_THREADS 1000u

/* m11_reduce: out[tg] = sum over the group of in[gid] * 3 + 1 */
#define M11_RED_GROUPS  8u
#define M11_RED_LOCAL   32u
#define M11_RED_N       (M11_RED_GROUPS * M11_RED_LOCAL)
#define M11_RED_TGMEM   (M11_RED_LOCAL * 4u)

/* m11_image: dst (BGRA8Unorm) = src (RGBA8Unorm) .zyx, 1 - w; 32x32 in 8x8 groups */
#define M11_IMG_W       32u
#define M11_IMG_H       32u
#define M11_IMG_LOCAL   8u

/* m11_sample: out[y * w + x] = src.sample(nearest, pixel centre); 16x16 in 8x8 groups */
#define M11_SMP_W       16u
#define M11_SMP_H       16u
#define M11_SMP_LOCAL   8u

/* compute_apl_fast (QuartzCore's default.metallib; constexpr sampler: linear, pixel
 * coordinates, clamp to zero): thread gid samples (16 gid.x + 1 + 2i, 2 gid.y + 1),
 * i = 0..7, i.e. the 2x2 texel blocks of a 16 x 2 strip, maps r, g, b through the
 * gamma LUT and the threadgroup's sum goes to destination[group]. A 32x8 RGBA8Unorm
 * texture, 2 x 1 groups of 4 x 4 threads: half the threads sample past the texture
 * (zero). The LUT maps a half to itself (entry k = the half with bits 2k). */
#define M11_APL_W       32u
#define M11_APL_H       8u
#define M11_APL_LOCAL   4u
#define M11_APL_GROUPS  2u
#define M11_APL_TGMEM   256u            /* one float4 per simdgroup */
#define M11_APL_LUT     131072u         /* GammaLUTs: half gamma_to_linear[32768], linear_to_gamma[32768] */

/* the source texel patterns (RGBA8, little endian: r | g << 8 | b << 16 | a << 24) */
static inline unsigned
m11_img_src(unsigned x, unsigned y)
{
	return (x * 8u) | (y * 8u) << 8 | ((x ^ y) * 4u + 3u) << 16 | (255u - x - y) << 24;
}

static inline unsigned
m11_smp_src(unsigned x, unsigned y)
{
	return (x * 16u + 1u) | (y * 16u + 2u) << 8 | ((x + y) * 7u) << 16 | 0xffu << 24;
}

/* compute_apl_fast's texture: r on odd columns, g on odd rows above y = 4, b left of x = 8
 * (bilinear 2x2 averages 0, 0.5 or 1; nearest would read the odd texel only) */
static inline unsigned
m11_apl_src(unsigned x, unsigned y)
{
	return ((x & 1u) ? 0xffu : 0u) | (((y & 1u) && y < 4u) ? 0xffu : 0u) << 8 | (x < 8u ? 0xffu : 0u) << 16 |
	       0xffu << 24;
}

/* the expected destination[group].rgb, times 4 (exact: every tap is a multiple of 1/4) */
static inline void
m11_apl_expect(unsigned group, unsigned out4[3])
{
	out4[0] = out4[1] = out4[2] = 0;
	for (unsigned ly = 0; ly < M11_APL_LOCAL; ly++) {
		for (unsigned lx = 0; lx < M11_APL_LOCAL; lx++) {
			unsigned gx = group * M11_APL_LOCAL + lx, gy = ly;
			for (unsigned i = 0; i < 8; i++) {
				unsigned x0 = 16u * gx + 2u * i, y0 = 2u * gy;   /* the block under (x0 + 1, y0 + 1) */
				for (unsigned c = 0; c < 3; c++) {
					unsigned s = 0;
					for (unsigned k = 0; k < 4; k++) {
						unsigned x = x0 + (k & 1u), y = y0 + (k >> 1);
						if (x < M11_APL_W && y < M11_APL_H)
							s += (m11_apl_src(x, y) >> (8 * c) & 0xffu) ? 1u : 0u;
					}
					out4[c] += s;                       /* 4 * (s / 4) */
				}
			}
		}
	}
}

#endif
