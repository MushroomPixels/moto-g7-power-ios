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

#endif
