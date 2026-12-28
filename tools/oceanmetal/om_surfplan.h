/*
 * How an IOSurface plane becomes GPU memory (surface.c), as plain functions
 * that the offline check (surf-host.c) runs too. Background:
 * docs/metal-ca-compositing.md "IOSurface planes and formats".
 *
 * The A5xx sampler and colour target read a linear image at BASE with a row
 * PITCH (tools/metalsh/ocean_a5xx_emit.c): the pitch must be a multiple of 64
 * bytes (TEX_CONST_2.PITCH; PITCHALIGN is derived from it) and the base
 * address 32-byte aligned (TEX_CONST_4.BASE_LO is bits [31:5]); OceanMetal
 * asks for 64 (one CCU / UCHE line, so no line straddles two rows). An import
 * (OGPU_IMPORT) maps the whole surface at a page-aligned GPU address, so a
 * plane is at import gpu_addr + plane offset (IOSurfaceGetBaseAddressOfPlane
 * - IOSurfaceGetBaseAddress). Three outcomes:
 *   - zero copy: bytesPerRow % 64 == 0 and the plane's GPU address % 64 == 0;
 *   - copy: bytesPerRow % 64 == 0 but the plane base is misaligned (a client's
 *     own IOSurfacePlaneOffset), or the kernel cannot import: a GPU buffer
 *     with the same pitch, refreshed from the plane at every commit;
 *   - repack: bytesPerRow % 64 != 0: a GPU buffer whose pitch is the row
 *     length rounded up to 64 bytes, rows copied one by one (sampling only:
 *     such a texture is not a colour attachment).
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef OM_SURFPLAN_H
#define OM_SURFPLAN_H

#include <stdint.h>

#define OM_SURF_ALIGN 64u       /* pitch and base alignment OceanMetal uses for IOSurface planes */

/* OM_SURF_SCANOUT: the surface is the memory the panel scans (the display's default surface,
 * surface.c om_scanout_id): a private GPU copy, published into the surface after the GPU work */
enum om_surf_mode { OM_SURF_NONE = 0, OM_SURF_IMPORT = 'i', OM_SURF_COPY = 'c', OM_SURF_REPACK = 'r', OM_SURF_SCANOUT = 's' };

struct om_surf_plan {
	uint32_t gpu_pitch;     /* the pitch the GPU sees (TEX_CONST_2.PITCH, RB_MRT_PITCH) */
	uint32_t row;           /* bytes of one row of the texture: width * bytes per pixel */
	int repack;             /* rows are re-packed into a GPU copy with gpu_pitch */
	int may_import;         /* layout allows the zero-copy import (the import's address decides the rest) */
	const char *why;        /* NULL, or why the plane cannot be zero copy */
};

static inline uint32_t
om_align64(uint64_t v)
{
	return (uint32_t)((v + OM_SURF_ALIGN - 1) & ~(uint64_t)(OM_SURF_ALIGN - 1));
}

/* W texels of BPP bytes per row, the plane's BPR and its offset inside the surface */
static inline void
om_surf_plan(uint32_t w, uint32_t bpp, uint32_t bpr, uint64_t plane_off, struct om_surf_plan *p)
{
	p->row = w * bpp;
	p->why = 0;
	if (bpr % OM_SURF_ALIGN) {
		p->repack = 1;
		p->may_import = 0;
		p->gpu_pitch = om_align64(p->row);
		p->why = "bytesPerRow not a multiple of 64: rows repacked into a GPU copy";
	} else {
		p->repack = 0;
		p->gpu_pitch = bpr;
		p->may_import = plane_off % OM_SURF_ALIGN == 0;
		if (!p->may_import) {
			p->why = "plane offset not 64-byte aligned: GPU copy";
		}
	}
}

/* the plane of an import at GPU address GA (page aligned by the kernel) can be sampled in place */
static inline int
om_surf_base_ok(uint64_t ga, uint64_t plane_off)
{
	return (ga + plane_off) % OM_SURF_ALIGN == 0;
}

/* ROWS rows of ROW bytes from SRC (pitch SPITCH) to DST (pitch DPITCH) */
static inline void
om_surf_rows(uint8_t *dst, uint32_t dpitch, const uint8_t *src, uint32_t spitch, uint32_t row, uint32_t rows,
    void (*cpy)(void *, const void *, uint64_t))
{
	for (uint32_t y = 0; y < rows; y++) {
		cpy(dst + (uint64_t)y * dpitch, src + (uint64_t)y * spitch, row);
	}
}

/* the MTLPixelFormat CoreAnimation asks for per plane when the device reports
 * no Apple GPU family (supportsFamily: 1001 NO, limits bit 0x4 clear: no
 * native YCbCr texture formats): CA::OGL::four_cc_to_mtl_format for one-plane
 * surfaces, MetalContext::update_surface's plane loop for bi-planar YCbCr
 * (docs/metal-ca-compositing.md "IOSurface planes and formats"); 0 when CA
 * does not sample the fourcc through Metal */
static inline uint32_t
om_ca_plane_format(uint32_t fourcc, uint32_t plane)
{
	switch (fourcc) {
	case 0x42475241u: return plane ? 0 : 80;        /* 'BGRA' BGRA8Unorm (sRGB views: 81) */
	case 0x52474241u: return plane ? 0 : 70;        /* 'RGBA' */
	case 0x4c303038u: return plane ? 0 : 10;        /* 'L008' R8Unorm */
	case 0x4c303136u: return plane ? 0 : 20;        /* 'L016' R16Unorm */
	case 0x41303038u: return plane ? 0 : 1;         /* 'A008' A8Unorm */
	case 0x4c413038u:                               /* 'LA08' RG8Unorm */
	case 0x4c413838u: return plane ? 0 : 30;        /* 'LA88' */
	case 0x52476841u: return plane ? 0 : 115;       /* 'RGhA' RGBA16Float */
	case 0x34323066u:                               /* '420f' */
	case 0x34323076u: return plane == 0 ? 10 : plane == 1 ? 30 : 0;     /* '420v': R8Unorm luma, RG8Unorm CbCr */
	case 0x78343230u:                               /* 'x420' */
	case 0x78663230u: return plane == 0 ? 20 : plane == 1 ? 60 : 0;     /* 'xf20': R16Unorm, RG16Unorm [inf] */
	default: return 0;
	}
}

#endif
