/*
 * Offline check of the IOSurface plane path (check.sh; docs/metal-ca-compositing.md
 * "IOSurface planes and formats"): for the surfaces the UI and the wallpaper
 * poster use, per plane,
 *   - the MTLPixelFormat CoreAnimation asks for (om_ca_plane_format, from
 *     QuartzCore's four_cc_to_mtl_format / update_surface with no Apple GPU family);
 *   - the plan surface.c follows (om_surf_plan: zero-copy import, copy, repack)
 *     and the GPU pitch;
 *   - the A5XX_TEX_CONST words the draw emitter writes for that texture
 *     (oa5_texture_words): FMT, swizzle, WIDTH / HEIGHT, PITCH, PITCHALIGN and
 *     the base = import GPU address + plane offset, against values written
 *     here from a5xx.xml (not from the emitter's table);
 *   - that the emitter refuses what the plan avoids (a pitch that is not a
 *     multiple of 64, a base that is not 32-byte aligned);
 *   - the row repacking both ways.
 * Plane offsets / bytesPerRow default as SweetSurface.cpp computes them
 * (rows aligned to 64 bytes, planes at 16 KB page boundaries) unless a case
 * gives its own (a client's IOSurfacePlaneOffset / IOSurfacePlaneBytesPerRow).
 *
 *   cc -I tools/oceanmetal -I tools/metalsh surf-host.c tools/metalsh/ocean_a5xx_emit.c
 *
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "om_surfplan.h"
#include "ocean_a5xx_emit.h"

#define FCC(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))
#define UPAGE 16384u
#define IMPORT_GA 0x10004000ull /* a GPU VA window address (gpu-uapi.md version 3: page aligned) */

/* a5xx.xml enum a5xx_tex_fmt / a5xx_tex_swiz */
enum { T8 = 0x03, T88 = 0x0f, T16 = 0x15, T1616 = 0x43, T8888 = 0x30, T16F4 = 0x62 };
enum { X = 0, Y = 1, Z = 2, W = 3, Z0 = 4, O1 = 5 };

struct tcase {
	const char *name;
	uint32_t fourcc, plane, w, h;
	uint32_t bpp;           /* bytes per pixel of the plane's texture */
	uint32_t bpr;           /* 0: SweetSurface's default (align 64) */
	int64_t off;            /* -1: SweetSurface's default (after the previous plane, page aligned) */
	uint32_t prev_bytes;    /* the planes before this one: bytes (for the default offset) */
	/* expected */
	uint32_t fmt;           /* MTLPixelFormat */
	int mode;               /* 'i' import, 'c' copy, 'r' repack */
	uint32_t pitch, tfmt, pitchalign;
	uint8_t swz[4];
};

static const struct tcase cases[] = {
	/* poster renderer (docs/wallpaper-statusbar.md 2.2): 1326x1326 BGRA at 6144 bytes per row */
	{ "poster BGRA 1326x1326 bpr 6144", FCC('B', 'G', 'R', 'A'), 0, 1326, 1326, 4, 6144, 0, 0,
	  80, 'i', 6144, T8888, 2, { Z, Y, X, W } },
	{ "BGRA 1326 tight rows (bpr 5304)", FCC('B', 'G', 'R', 'A'), 0, 1326, 8, 4, 5304, 0, 0,
	  80, 'r', 5312, T8888, 0, { Z, Y, X, W } },
	{ "backboardd swap BGRA 720x1520 bpr 3072", FCC('B', 'G', 'R', 'A'), 0, 720, 1520, 4, 3072, 0, 0,
	  80, 'i', 3072, T8888, 2, { Z, Y, X, W } },
	{ "snapshot BGRA 720x1520 bpr 2880", FCC('B', 'G', 'R', 'A'), 0, 720, 1520, 4, 2880, 0, 0,
	  80, 'i', 2880, T8888, 0, { Z, Y, X, W } },
	/* masks */
	{ "mask L008 1326x1326", FCC('L', '0', '0', '8'), 0, 1326, 1326, 1, 0, 0, 0,
	  10, 'i', 1344, T8, 0, { X, Z0, Z0, O1 } },
	{ "mask L008 650x684", FCC('L', '0', '0', '8'), 0, 650, 684, 1, 0, 0, 0,
	  10, 'i', 704, T8, 0, { X, Z0, Z0, O1 } },
	{ "L008 650 tight rows (bpr 650)", FCC('L', '0', '0', '8'), 0, 650, 684, 1, 650, 0, 0,
	  10, 'r', 704, T8, 0, { X, Z0, Z0, O1 } },
	{ "A008 256x64", FCC('A', '0', '0', '8'), 0, 256, 64, 1, 0, 0, 0,
	  1, 'i', 256, T8, 0, { Z0, Z0, Z0, X } },
	{ "LA08 100x20", FCC('L', 'A', '0', '8'), 0, 100, 20, 2, 0, 0, 0,
	  30, 'i', 256, T88, 1, { X, Y, Z0, O1 } },
	{ "LA08 96x20 bpr 192", FCC('L', 'A', '0', '8'), 0, 96, 20, 2, 192, 0, 0,
	  30, 'i', 192, T88, 0, { X, Y, Z0, O1 } },
	{ "L016 64x16", FCC('L', '0', '1', '6'), 0, 64, 16, 2, 0, 0, 0,
	  20, 'i', 128, T16, 1, { X, Z0, Z0, O1 } },
	{ "RGhA 540x1140", FCC('R', 'G', 'h', 'A'), 0, 540, 1140, 8, 0, 0, 0,
	  115, 'i', 4352, T16F4, 0, { X, Y, Z, W } },
	/* bi-planar YCbCr: R8 luma + RG8 CbCr at half size (poster 512x512 and 1105x1160) */
	{ "420f 512x512 plane 0 (Y)", FCC('4', '2', '0', 'f'), 0, 512, 512, 1, 0, -1, 0,
	  10, 'i', 512, T8, 0, { X, Z0, Z0, O1 } },
	{ "420f 512x512 plane 1 (CbCr)", FCC('4', '2', '0', 'f'), 1, 256, 256, 2, 0, -1, 512 * 512,
	  30, 'i', 512, T88, 1, { X, Y, Z0, O1 } },
	{ "420f 1105x1160 plane 0 (Y)", FCC('4', '2', '0', 'f'), 0, 1105, 1160, 1, 0, -1, 0,
	  10, 'i', 1152, T8, 0, { X, Z0, Z0, O1 } },
	{ "420f 1105x1160 plane 1 (CbCr)", FCC('4', '2', '0', 'f'), 1, 553, 580, 2, 0, -1, 1152 * 1160,
	  30, 'i', 1152, T88, 1, { X, Y, Z0, O1 } },
	{ "420v 1105x1160 plane 1 (CbCr)", FCC('4', '2', '0', 'v'), 1, 553, 580, 2, 0, -1, 1152 * 1160,
	  30, 'i', 1152, T88, 1, { X, Y, Z0, O1 } },
	/* xnu 2091's default planes (IOSurfaceCreate with width, height and '420f'/'420v' only):
	 * Y 720x1520 bpr 768 at 0, CbCr 360x760 bpr 768 at 1179648 (the 16 KB page after 1167360) */
	{ "420f 720x1520 plane 0 (Y, default)", FCC('4', '2', '0', 'f'), 0, 720, 1520, 1, 0, -1, 0,
	  10, 'i', 768, T8, 0, { X, Z0, Z0, O1 } },
	{ "420f 720x1520 plane 1 (CbCr, default)", FCC('4', '2', '0', 'f'), 1, 360, 760, 2, 0, -1, 768 * 1520,
	  30, 'i', 768, T88, 1, { X, Y, Z0, O1 } },
	{ "420v 720x1520 plane 1 (CbCr, default)", FCC('4', '2', '0', 'v'), 1, 360, 760, 2, 0, -1, 768 * 1520,
	  30, 'i', 768, T88, 1, { X, Y, Z0, O1 } },
	{ "420f plane 1 at a client offset +16", FCC('4', '2', '0', 'f'), 1, 56, 32, 2, 128, 112 * 64 + 16, 0,
	  30, 'c', 128, T88, 1, { X, Y, Z0, O1 } },
	{ "420f plane 1, client bpr 112", FCC('4', '2', '0', 'f'), 1, 56, 32, 2, 112, 128 * 64, 0,
	  30, 'r', 128, T88, 1, { X, Y, Z0, O1 } },
	{ "x420 640x480 plane 0 (Y, 10-bit)", FCC('x', '4', '2', '0'), 0, 640, 480, 2, 0, -1, 0,
	  20, 'i', 1280, T16, 1, { X, Z0, Z0, O1 } },
	{ "x420 640x480 plane 1 (CbCr, 10-bit)", FCC('x', '4', '2', '0'), 1, 320, 240, 4, 0, -1, 1280 * 480,
	  60, 'i', 1280, T1616, 2, { X, Y, Z0, O1 } },
};

static int g_fail;

static void
check(int cond, const char *name, const char *what)
{
	if (!cond) {
		printf("  WRONG %s: %s\n", name, what);
		g_fail = 1;
	}
}

static void
cpy(void *d, const void *s, uint64_t n)
{
	memcpy(d, s, n);
}

static void
repack_test(void)
{
	/* 650-byte rows at pitch 650 -> pitch 704 and back; padding untouched */
	const uint32_t row = 650, sp = 650, dp = 704, rows = 37;
	uint8_t *src = malloc(sp * rows), *dst = malloc(dp * rows), *back = malloc(sp * rows);
	for (uint32_t i = 0; i < sp * rows; i++) {
		src[i] = (uint8_t)(i * 7 + (i >> 9));
	}
	memset(dst, 0xee, dp * rows);
	memset(back, 0, sp * rows);
	om_surf_rows(dst, dp, src, sp, row, rows, cpy);
	om_surf_rows(back, sp, dst, dp, row, rows, cpy);
	int ok = memcmp(src, back, sp * rows) == 0;
	for (uint32_t y = 0; y < rows; y++) {
		ok &= memcmp(dst + y * dp, src + y * sp, row) == 0 && dst[y * dp + row] == 0xee && dst[y * dp + dp - 1] == 0xee;
	}
	printf("surf-host: repack 37 rows of 650 bytes, pitch 650 -> 704 -> 650: %s\n", ok ? "ok" : "WRONG");
	g_fail |= !ok;
	free(src);
	free(dst);
	free(back);
}

int
main(void)
{
	unsigned n = 0;
	for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		const struct tcase *c = &cases[i];
		uint32_t bpr = c->bpr ? c->bpr : om_align64((uint64_t)c->w * c->bpp);
		uint64_t off = c->off >= 0 ? (uint64_t)c->off
					   : c->plane == 0 ? 0 : ((uint64_t)c->prev_bytes + UPAGE - 1) / UPAGE * UPAGE;
		uint32_t fmt = om_ca_plane_format(c->fourcc, c->plane);
		check(fmt == c->fmt, c->name, "CoreAnimation's plane format");
		struct om_surf_plan p;
		om_surf_plan(c->w, c->bpp, bpr, off, &p);
		int mode = p.repack ? 'r' : p.may_import && om_surf_base_ok(IMPORT_GA, off) ? 'i' : 'c';
		check(mode == c->mode, c->name, "import / copy / repack");
		check(p.gpu_pitch == c->pitch, c->name, "GPU pitch");
		check(p.gpu_pitch % 64 == 0 && p.gpu_pitch >= c->w * c->bpp, c->name, "GPU pitch: 64-byte multiple, holds a row");
		/* the texture the draw binds: the import's address + plane offset, or a page-aligned copy */
		uint64_t ga = mode == 'i' ? IMPORT_GA + off : 0x10100000ull;
		struct oa5_texture t;
		memset(&t, 0, sizeof(t));
		t.pixel_format = fmt;
		t.texture_type = 2;
		t.width = c->w;
		t.height = c->h;
		t.array_length = 1;
		t.mip_levels = 1;
		t.pitch = p.gpu_pitch;
		t.layer_size = p.gpu_pitch * c->h;
		t.base.bo = 0;
		t.base.offset = ga;
		uint32_t d[12];
		char msg[192] = "";
		int r = oa5_texture_words(&t, ga, d, msg, sizeof(msg));
		check(r == 0, c->name, msg[0] ? msg : "emitter refused the texture");
		uint32_t pa = d[2] & 0xf, tf = d[0] >> 22 & 0xff;
		if (r == 0) {
			check((d[0] >> 22 & 0xff) == c->tfmt, c->name, "TEX_CONST_0.FMT");
			check((d[0] & 3) == 0, c->name, "TEX_CONST_0.TILE_MODE linear");
			for (int k = 0; k < 4; k++) {
				check((d[0] >> (4 + 3 * k) & 7) == c->swz[k], c->name, "TEX_CONST_0.SWIZ");
			}
			check((d[1] & 0x7fff) == c->w && (d[1] >> 15 & 0x7fff) == c->h, c->name, "TEX_CONST_1 WIDTH/HEIGHT");
			check((d[2] >> 7 & 0x3fffff) == c->pitch, c->name, "TEX_CONST_2.PITCH");
			check((d[2] & 0xf) == c->pitchalign, c->name, "TEX_CONST_2.PITCHALIGN");
			check(d[4] == (uint32_t)ga && (d[5] & 0x1ffff) == (uint32_t)(ga >> 32), c->name, "TEX_CONST_4/5 base");
			check((d[4] & 31) == 0, c->name, "base 32-byte aligned (BASE_LO [31:5])");
		}
		/* what the plan avoids is what the emitter refuses */
		if (mode == 'r') {
			t.pitch = bpr;
			check(oa5_texture_words(&t, ga, d, msg, sizeof(msg)) != 0, c->name, "emitter takes the raw bytesPerRow");
		}
		if (mode == 'c' && off % 64) {
			t.pitch = p.gpu_pitch;
			t.base.offset = IMPORT_GA + off;
			check(oa5_texture_words(&t, IMPORT_GA + off, d, msg, sizeof(msg)) != 0 || (off % 32) == 0, c->name,
			    "emitter takes a misaligned base");
		}
		printf("surf-host: %-40s fmt %3u plane %u %4ux%-4u bpr %4u off %7llu -> %c pitch %4u PITCHALIGN %u FMT 0x%02x\n",
		    c->name, fmt, c->plane, c->w, c->h, bpr, (unsigned long long)off, mode, p.gpu_pitch, pa, tf);
		n++;
	}
	repack_test();
	/* formats CoreAnimation does not sample through Metal here: none */
	check(om_ca_plane_format(FCC('4', '2', '0', 'f'), 2) == 0, "420f plane 2", "no third plane");
	printf("surf-host: %u plane cases: %s\n", n, g_fail ? "FAIL" : "ok");
	return g_fail;
}
