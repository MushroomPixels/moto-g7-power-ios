/*
 * Host program for pm4-check.py: prints the om_pm4.h stream for one draw,
 * one dword per line in hex.
 *   pm4-host W H PITCH SWAP RT VS FS SCRATCH VIEWPORT [COLOR_FMT CPP SRGB]
 * (addresses in hex, VIEWPORT 0 normal / 1 cover; COLOR_FMT an a5xx_color_fmt)
 * SPDX-License-Identifier: MIT
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "om_pm4.h"

int
main(int argc, char **argv)
{
	if (argc != 10 && argc != 13) {
		fprintf(stderr, "usage: pm4-host W H PITCH SWAP RT VS FS SCRATCH VIEWPORT [COLOR_FMT CPP SRGB]\n");
		return 2;
	}
	static uint32_t buf[8192];
	struct om_pm4 s = { buf, 0, 8192, 0 };
	struct om_draw d = {
		.w = (uint32_t)strtoul(argv[1], 0, 0), .h = (uint32_t)strtoul(argv[2], 0, 0),
		.pitch = (uint32_t)strtoul(argv[3], 0, 0), .swap = (uint32_t)strtoul(argv[4], 0, 0),
		.rt = strtoull(argv[5], 0, 16), .vs = strtoull(argv[6], 0, 16), .fs = strtoull(argv[7], 0, 16),
		.scratch = strtoull(argv[8], 0, 16), .viewport = atoi(argv[9]),
	};
	if (argc == 13) {       /* a5xx_color_fmt, bytes per pixel, COLOR_SRGB (0 0 0: the M5 RGBA8 stream) */
		d.color_fmt = (uint32_t)strtoul(argv[10], 0, 0);
		d.cpp = (uint32_t)strtoul(argv[11], 0, 0);
		d.srgb = (uint32_t)strtoul(argv[12], 0, 0);
	}
	if (om_emit_draw(&s, &d) != 0 || s.overflow) {
		fprintf(stderr, "om_emit_draw failed\n");
		return 1;
	}
	for (uint32_t i = 0; i < s.n; i++) {
		printf("%08x\n", buf[i]);
	}
	/* the shader words, for the check against build/oceangpu/tri-*.bin */
	for (int i = 0; i < 32; i++) {
		fprintf(stderr, "%08x%c", om_tri_vs[i], i == 31 ? '\n' : ' ');
	}
	for (int i = 0; i < 32; i++) {
		fprintf(stderr, "%08x%c", om_tri_fs[i], i == 31 ? '\n' : ' ');
	}
	return 0;
}
