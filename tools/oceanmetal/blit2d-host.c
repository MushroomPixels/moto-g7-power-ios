/*
 * Host check of om_blit2d.h, blit.c's GPU copies on the A5xx 2D engine:
 *   - every packet header is a well-formed PM4 type 4 / 7 (counts, parities) and the
 *     stream holds exactly what the OM_B2D_*_DW sizes say (blit.c reserves with them);
 *   - a texture rectangle writes the source / destination surfaces as Mesa's
 *     fd5_blitter.c emit_blit does (format, address, pitch >> 6, array pitch, the
 *     TPL1_A2D source size and pitch, SP_A2D_OUTPUT_INFO) and the CP_BLIT corners;
 *   - buffer copies split as emit_blit_buffer: rows of at most 16 KB - 64, the
 *     addresses aligned down to 64 with the difference as x, every byte once;
 *   - texel sizes map to bit-copy formats (8 / 16 bytes as 2 / 4 RGBA8 texels), others
 *     and unaddressable surfaces (unaligned base or pitch, past 16383) are refused.
 * b2d-check.py compares the register offsets with Mesa's a5xx.xml.
 *   cc -O1 -Wall -Wextra -Werror -I tools/oceanmetal tools/oceanmetal/blit2d-host.c
 * SPDX-License-Identifier: MIT
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "om_pm4.h"
#include "om_blit2d.h"

static int g_bad;

static void
check(int ok, const char *what)
{
	if (!ok) {
		printf("  WRONG: %s\n", what);
		g_bad = 1;
	}
}

/* register values the stream wrote (type 4), and its CP_BLITs (type 7) */
static uint32_t g_reg[0x10000];
static uint32_t g_blit[64][5], g_nblit;

static int
walk(const uint32_t *dw, uint32_t n, uint32_t *bad_hdr)
{
	uint32_t i = 0;
	*bad_hdr = 0;
	while (i < n) {
		uint32_t h = dw[i++];
		if ((h >> 28) == 4) {
			uint32_t cnt = h & 0x7f, reg = (h >> 8) & 0x3ffff;
			if (((h >> 7) & 1) != om_parity(cnt) || ((h >> 27) & 1) != om_parity(reg) || i + cnt > n) {
				(*bad_hdr)++;
				return -1;
			}
			for (uint32_t k = 0; k < cnt; k++) {
				g_reg[(reg + k) & 0xffff] = dw[i + k];
			}
			i += cnt;
		} else if ((h >> 28) == 7) {
			uint32_t cnt = h & 0x3fff, op = (h >> 16) & 0x7f;
			if (((h >> 15) & 1) != om_parity(cnt) || ((h >> 23) & 1) != om_parity(op) || i + cnt > n) {
				(*bad_hdr)++;
				return -1;
			}
			if (op == OM_B2D_CP_BLIT && cnt == 5 && g_nblit < 64) {
				memcpy(g_blit[g_nblit++], dw + i, 20);
			}
			i += cnt;
		} else {
			(*bad_hdr)++;
			return -1;
		}
	}
	return 0;
}

int
main(void)
{
	static uint32_t dw[1 << 16];
	struct om_pm4 s = { dw, 0, 1 << 16, 0 };
	uint32_t bad;

	/* begin / end sizes */
	om_b2d_begin(&s);
	check(s.n == OM_B2D_BEGIN_DW, "om_b2d_begin's size is OM_B2D_BEGIN_DW");
	check(walk(dw, s.n, &bad) == 0, "om_b2d_begin: packet headers");
	check(g_reg[OM_B2D_REG_RB_2D_BLIT_CNTL] == 0x86000000u && g_reg[OM_B2D_REG_GRAS_2D_BLIT_CNTL] == 0x86000000u,
	    "BLIT_CNTL: ROP_COPY, R2D_UNORM8, UNK31 (0x86000000 as the kernel's display copy)");
	check(g_reg[OM_B2D_REG_UNKNOWN_2184] == 9 && g_reg[OM_B2D_REG_RB_CNTL] == 1u << 17 && g_reg[OM_B2D_REG_RB_CCU_CNTL] == 0x04000000u,
	    "emit_setup's UNKNOWN_2184, RB_CNTL BYPASS, sysmem RB_CCU_CNTL");
	s.n = 0;
	om_b2d_end(&s, 0x1000);
	check(s.n == OM_B2D_END_DW, "om_b2d_end's size is OM_B2D_END_DW");
	check(dw[4] == 0x1000 && dw[3] == (1u << 30 | OM_PC_CCU_FLUSH_COLOR_TS), "the colour flush timestamp goes to the scratch");

	/* a BGRA8 texture rectangle: (10, 20) 100 x 50 of a 720 x 1520 surface to (0, 4) of a 256 x 64 one */
	uint32_t fmt, k;
	check(om_b2d_fmt(4, &fmt, &k) && fmt == OM_B2D_RB5_R8G8B8A8_UNORM && k == 1, "4-byte texels: R8G8B8A8");
	struct om_b2d_surf src = { 0x100000000ull, 3072, 720, 1520, 3072 * 1520 }, dst = { 0x2000040ull, 1024, 256, 64, 65536 };
	s.n = 0;
	g_nblit = 0;
	check(om_b2d_rect(&s, fmt, &src, 10, 20, &dst, 0, 4, 100, 50) == 0, "rect accepted");
	check(s.n == OM_B2D_RECT_DW, "om_b2d_rect's size is OM_B2D_RECT_DW");
	check(walk(dw, s.n, &bad) == 0 && g_nblit == 1, "rect: headers, one CP_BLIT");
	check(g_reg[OM_B2D_REG_RB_2D_SRC_INFO] == 0x30 && g_reg[OM_B2D_REG_RB_2D_SRC_INFO + 1] == 0 &&
	    g_reg[OM_B2D_REG_RB_2D_SRC_INFO + 2] == 1 && g_reg[OM_B2D_REG_RB_2D_SRC_INFO + 3] == ((3072u >> 6) | ((3072u * 1520u >> 6) & 0xffffu) << 16),
	    "RB_2D_SRC: format, 64-bit address, PITCH / ARRAY_PITCH >> 6 (truncated as Mesa's macro)");
	check(g_reg[OM_B2D_REG_RB_2D_DST_INFO + 1] == 0x2000040u && g_reg[OM_B2D_REG_RB_2D_DST_INFO + 3] == (16u | 1024u << 16),
	    "RB_2D_DST: address, pitch, array pitch");
	check(g_reg[OM_B2D_REG_TPL1_A2D_SRC_TEXTURE_INFO + 1] == (720u | 1520u << 15) &&
	    g_reg[OM_B2D_REG_TPL1_A2D_SRC_TEXTURE_INFO + 4] == (3072u >> 6) << 9, "TPL1_A2D source size and pitch");
	check(g_reg[OM_B2D_REG_SP_A2D_OUTPUT_INFO] == 0x30u << 3, "SP_A2D_OUTPUT_INFO: 2D float, R8G8B8A8");
	check(g_blit[0][0] == OM_B2D_BLIT_OP_SCALE && g_blit[0][1] == (10u | 20u << 16) && g_blit[0][2] == (109u | 69u << 16) &&
	    g_blit[0][3] == (0u | 4u << 16) && g_blit[0][4] == (99u | 53u << 16), "CP_BLIT corners (inclusive)");

	/* refusals */
	struct om_b2d_surf odd = src;
	odd.ga += 4;
	check(om_b2d_rect(&s, fmt, &odd, 0, 0, &dst, 0, 0, 8, 8) != 0, "an unaligned base is refused");
	odd = src;
	odd.pitch = 3000;
	check(om_b2d_rect(&s, fmt, &odd, 0, 0, &dst, 0, 0, 8, 8) != 0, "a pitch not a multiple of 64 is refused");
	check(om_b2d_rect(&s, fmt, &src, 700, 0, &dst, 0, 0, 30, 8) != 0, "a rectangle past the source is refused");
	check(!om_b2d_fmt(3, &fmt, &k) && !om_b2d_fmt(12, &fmt, &k), "3- and 12-byte texels go to the CPU");
	check(om_b2d_fmt(8, &fmt, &k) && fmt == OM_B2D_RB5_R8G8B8A8_UNORM && k == 2 && om_b2d_fmt(16, &fmt, &k) && k == 4 &&
	    om_b2d_fmt(2, &fmt, &k) && fmt == OM_B2D_RB5_R8G8_UNORM && om_b2d_fmt(1, &fmt, &k) && fmt == OM_B2D_RB5_R8_UNORM,
	    "1, 2, 8, 16-byte texels: R8, R8G8, 2 and 4 R8G8B8A8");

	/* buffers: an unaligned 40000-byte copy */
	uint64_t sa = 0x10000013ull, da = 0x20000025ull, n = 40000;
	s.n = 0;
	g_nblit = 0;
	uint32_t rows = om_b2d_buffer(&s, sa, da, n);
	check(rows == om_b2d_buffer_rows(n) && rows == 3, "40000 bytes: 3 rows of at most 16320");
	check(s.n == rows * OM_B2D_BUFROW_DW, "om_b2d_buffer's size is rows x OM_B2D_BUFROW_DW");
	check(walk(dw, s.n, &bad) == 0 && g_nblit == rows, "buffer: headers, one CP_BLIT a row");
	uint64_t covered = 0;
	for (uint32_t r = 0; r < g_nblit; r++) {
		uint32_t x1 = g_blit[r][1] & 0x3fff, x2 = g_blit[r][2] & 0x3fff, dx1 = g_blit[r][3] & 0x3fff;
		check(x1 == (sa & 63) && dx1 == (da & 63) && x2 < OM_B2D_MAX_COORD, "buffer rows: x is the address's low 6 bits");
		covered += x2 - x1 + 1;
	}
	check(covered == n, "buffer rows cover every byte once");
	/* the display publish (om_b2d_image between two om_b2d_timestamp): the 720 x 1520 BGRA panel surface,
	 * 2880 bytes a row (45 x 64), private copy -> surface, as blit.c om_blit_publish emits it */
	uint64_t ps = 0x40000000ull, pd = 0x7f0001000ull, ts = 0x123440ull;
	s.n = 0;
	g_nblit = 0;
	om_b2d_timestamp(&s, ts);
	check(s.n == OM_B2D_TS_DW && dw[1] == (1u << 30 | OM_B2D_RB_DONE_TS) && dw[2] == (uint32_t)ts && dw[3] == 0,
	    "publish: RB_DONE_TS | TIMESTAMP to the slot (OM_B2D_TS_DW)");
	uint32_t n0 = s.n;
	check(om_b2d_image(&s, 4, ps, pd, 2880, 720, 1520) == 0 && s.n - n0 == OM_B2D_RECT_DW, "publish: one rectangle");
	om_b2d_timestamp(&s, ts + 8);
	check(walk(dw, s.n, &bad) == 0 && g_nblit == 1, "publish: headers, one CP_BLIT");
	check(g_reg[OM_B2D_REG_RB_2D_SRC_INFO + 1] == (uint32_t)ps && g_reg[OM_B2D_REG_RB_2D_SRC_INFO + 2] == 0 &&
	    g_reg[OM_B2D_REG_RB_2D_DST_INFO + 1] == (uint32_t)pd && g_reg[OM_B2D_REG_RB_2D_DST_INFO + 2] == 7 &&
	    (g_reg[OM_B2D_REG_RB_2D_DST_INFO + 3] & 0xffffu) == 45 && (g_reg[OM_B2D_REG_RB_2D_SRC_INFO + 3] & 0xffffu) == 45,
	    "publish: source the private copy, destination the surface (64-bit), pitch 2880 >> 6 both");
	check(g_reg[OM_B2D_REG_TPL1_A2D_SRC_TEXTURE_INFO + 1] == (720u | 1520u << 15) &&
	    g_reg[OM_B2D_REG_TPL1_A2D_SRC_TEXTURE_INFO + 4] == 45u << 9, "publish: TPL1_A2D source 720 x 1520, pitch 45");
	check(g_blit[0][1] == 0 && g_blit[0][2] == (719u | 1519u << 16) && g_blit[0][3] == 0 &&
	    g_blit[0][4] == (719u | 1519u << 16), "publish: CP_BLIT (0, 0)-(719, 1519) on both sides");
	check(om_b2d_image(&s, 4, ps, pd, 2900, 720, 1520) != 0 && om_b2d_image(&s, 4, ps + 4, pd, 2880, 720, 1520) != 0 &&
	    om_b2d_image(&s, 3, ps, pd, 2880, 720, 1520) != 0 && om_b2d_image(&s, 4, ps, pd, 2880, 721, 1520) != 0,
	    "publish: an odd pitch, base, texel size or a row wider than the pitch is refused (CPU copy)");
	/* the dirty-rectangle publish (surface.c OCEANMETAL_SCANOUT_DIRTY): the same surfaces, one CP_BLIT
	 * of the rectangle at the same place on both sides */
	s.n = 0;
	g_nblit = 0;
	check(om_b2d_image_rect(&s, 4, ps, pd, 2880, 720, 1520, 8, 16, 100, 50) == 0 && s.n == OM_B2D_RECT_DW &&
	    walk(dw, s.n, &bad) == 0 && g_nblit == 1, "dirty publish: one rectangle");
	check(g_blit[0][1] == (8u | 16u << 16) && g_blit[0][2] == (107u | 65u << 16) && g_blit[0][3] == (8u | 16u << 16) &&
	    g_blit[0][4] == (107u | 65u << 16) && g_reg[OM_B2D_REG_TPL1_A2D_SRC_TEXTURE_INFO + 1] == (720u | 1520u << 15),
	    "dirty publish: CP_BLIT (8, 16)-(107, 65) on both sides of the whole 720 x 1520 surfaces");
	check(om_b2d_image_rect(&s, 4, ps, pd, 2880, 720, 1520, 700, 0, 21, 10) != 0 &&
	    om_b2d_image_rect(&s, 4, ps, pd, 2880, 720, 1520, 0, 1500, 10, 21) != 0 &&
	    om_b2d_image_rect(&s, 4, ps, pd, 2880, 720, 1520, 0, 0, 0, 10) != 0,
	    "dirty publish: a rectangle past the image or empty is refused");
	/* tiled.c's copies: a linear 1271x1823 BGRA8 texture into a TILE5_3 image (fd5_blitter.c emit_blit
	 * with dtile = TILE5_3: TILE_MODE [9:8] of RB_2D_DST_INFO and GRAS_2D_DST_INFO, the source linear) */
	uint64_t ts0 = 0x40000000ull, td0 = 0x50000000ull;
	s.n = 0;
	g_nblit = 0;
	memset(g_reg, 0, sizeof(g_reg));
	check(om_b2d_tile_image(&s, 4, ts0, 5120, td0, 5120, 1824, 1271, 1823) == 0 && s.n == OM_B2D_RECT_DW,
	    "tiled copy: one rectangle (OM_B2D_RECT_DW)");
	check(walk(dw, s.n, &bad) == 0 && g_nblit == 1, "tiled copy: headers, one CP_BLIT");
	check(g_reg[OM_B2D_REG_RB_2D_DST_INFO] == (0x30u | 3u << 8) && g_reg[OM_B2D_REG_GRAS_2D_DST_INFO] == (0x30u | 3u << 8),
	    "tiled copy: destination R8G8B8A8, TILE5_3 in RB_2D_DST_INFO and GRAS_2D_DST_INFO, swap WZYX");
	check(g_reg[OM_B2D_REG_RB_2D_SRC_INFO] == 0x30u && g_reg[OM_B2D_REG_GRAS_2D_SRC_INFO] == 0x30u &&
	    g_reg[OM_B2D_REG_TPL1_A2D_SRC_TEXTURE_INFO] == 0x30u, "tiled copy: the source linear");
	check(g_reg[OM_B2D_REG_RB_2D_DST_INFO + 1] == (uint32_t)td0 && (g_reg[OM_B2D_REG_RB_2D_DST_INFO + 3] & 0xffffu) == 80u &&
	    (g_reg[OM_B2D_REG_RB_2D_SRC_INFO + 3] & 0xffffu) == 80u, "tiled copy: addresses, pitch 5120 >> 6 both");
	check(g_reg[OM_B2D_REG_TPL1_A2D_SRC_TEXTURE_INFO + 1] == (1271u | 1823u << 15) && g_blit[0][2] == (1270u | 1822u << 16) &&
	    g_blit[0][4] == (1270u | 1822u << 16), "tiled copy: the whole image, (0, 0)-(1270, 1822)");
	s.n = 0;
	check(om_b2d_tile_image(&s, 1, ts0, 1280, td0, 1280, 1824, 1271, 1823) == 0 && g_reg[OM_B2D_REG_RB_2D_DST_INFO] != 0 &&
	    walk(dw, s.n, &bad) == 0 && g_reg[OM_B2D_REG_RB_2D_DST_INFO] == (OM_B2D_RB5_R8_UNORM | 3u << 8), "tiled copy: R8");
	check(om_b2d_tile_image(&s, 8, ts0, 10240, td0, 10240, 1824, 1271, 1823) != 0 &&
	    om_b2d_tile_image(&s, 4, ts0, 5120, td0 + 64, 5120, 1824, 1271, 1823) != 0 &&
	    om_b2d_tile_image(&s, 4, ts0, 5120, td0, 5120, 1800, 1271, 1823) != 0 &&
	    om_b2d_tile_image(&s, 4, ts0, 5000, td0, 5120, 1824, 1271, 1823) != 0,
	    "tiled copy: 8-byte texels, a destination not 4 KB aligned, too few rows, a narrow pitch are refused");
	/* tscan.c: the tiled scanout copy (720x1520 BGRA8, TILE5_3 pitch 3072, 1536 rows) untiled into the
	 * panel's memory (pitch 2880): the whole image is om_b2d_untile_image's stream word for word, a dirty
	 * rectangle the same registers with the rectangle's corners on both sides */
	uint64_t tt = 0x60000000ull, tp = 0x70000040ull;
	static uint32_t dw2[256];
	struct om_pm4 s2 = { dw2, 0, 256, 0 };
	s.n = 0;
	check(om_b2d_untile_image(&s, 4, tt, 3072, 1536, tp, 2880, 720, 1520) == 0 &&
	    om_b2d_untile_rect(&s2, 4, tt, 3072, 1536, tp, 2880, 720, 1520, 0, 0, 720, 1520) == 0 && s.n == s2.n &&
	    s.n == OM_B2D_RECT_DW && memcmp(dw, dw2, s.n * 4u) == 0, "tiled scanout publish: the whole image = om_b2d_untile_image");
	g_nblit = 0;
	memset(g_reg, 0, sizeof(g_reg));
	s2.n = 0;
	check(om_b2d_untile_rect(&s2, 4, tt, 3072, 1536, tp, 2880, 720, 1520, 64, 96, 128, 32) == 0 && walk(dw2, s2.n, &bad) == 0 &&
	    g_nblit == 1, "tiled scanout publish, a rectangle: headers, one CP_BLIT");
	check(g_reg[OM_B2D_REG_RB_2D_SRC_INFO] == (0x30u | 3u << 8) && g_reg[OM_B2D_REG_GRAS_2D_SRC_INFO] == (0x30u | 3u << 8) &&
	    g_reg[OM_B2D_REG_TPL1_A2D_SRC_TEXTURE_INFO] == (0x30u | 3u << 8) && g_reg[OM_B2D_REG_RB_2D_DST_INFO] == 0x30u &&
	    g_reg[OM_B2D_REG_GRAS_2D_DST_INFO] == 0x30u, "tiled scanout publish: source TILE5_3 (RB / GRAS / TPL1), destination linear");
	check((g_reg[OM_B2D_REG_RB_2D_SRC_INFO + 3] & 0xffffu) == 3072u >> 6 && (g_reg[OM_B2D_REG_RB_2D_DST_INFO + 3] & 0xffffu) == 2880u >> 6 &&
	    g_reg[OM_B2D_REG_TPL1_A2D_SRC_TEXTURE_INFO + 1] == (720u | 1536u << 15) && g_reg[OM_B2D_REG_RB_2D_SRC_INFO + 1] == (uint32_t)tt &&
	    g_reg[OM_B2D_REG_RB_2D_DST_INFO + 1] == (uint32_t)tp, "tiled scanout publish: pitches 3072 / 2880, the tiled image's rows");
	check(g_blit[0][1] == (64u | 96u << 16) && g_blit[0][2] == (191u | 127u << 16) && g_blit[0][3] == (64u | 96u << 16) &&
	    g_blit[0][4] == (191u | 127u << 16), "tiled scanout publish: the rectangle, the same place on both sides");
	check(om_b2d_untile_rect(&s2, 4, tt + 64, 3072, 1536, tp, 2880, 720, 1520, 0, 0, 8, 8) != 0 &&
	    om_b2d_untile_rect(&s2, 4, tt, 3072, 1536, tp, 2880, 720, 1520, 700, 0, 21, 8) != 0 &&
	    om_b2d_untile_rect(&s2, 4, tt, 3072, 1500, tp, 2880, 720, 1520, 0, 0, 8, 8) != 0,
	    "tiled scanout publish: a tiled base not 4 KB aligned, a rectangle past the image, too few rows are refused");
	/* gpu_tex_region on the tiled form: om_b2d_rect_t's tile modes land in the right registers */
	struct om_b2d_surf tsf = { tt, 3072, 720, 1520, 3072u * 1536u }, ls = { tp, 2880, 720, 1520, 2880u * 1520u };
	memset(g_reg, 0, sizeof(g_reg));
	g_nblit = 0;
	s2.n = 0;
	check(om_b2d_rect_t(&s2, 0x30u, &ls, 0, 1, 2, &tsf, 3, 5, 6, 10, 10) == 0 && walk(dw2, s2.n, &bad) == 0 &&
	    g_reg[OM_B2D_REG_RB_2D_SRC_INFO] == 0x30u && g_reg[OM_B2D_REG_RB_2D_DST_INFO] == (0x30u | 3u << 8) &&
	    g_blit[0][1] == (1u | 2u << 16) && g_blit[0][3] == (5u | 6u << 16), "a blit into the tiled form: destination TILE5_3");
	check(om_b2d_rect_t(&s2, 0x30u, &ls, 0, 0, 0, &tsf, 2, 0, 0, 8, 8) != 0, "tile mode 2 is refused");
	/* OCEANMETAL_TILE_2D_MODE: mode 0 emits nothing, bit 0 the draws' RB_MODE_CNTL, bit 1 their TPL1_MODE_CNTL,
	 * within OM_B2D_TILEREG_DW */
	for (uint32_t m = 0; m < 4; m++) {
		memset(g_reg, 0, sizeof(g_reg));
		g_nblit = 0;
		s2.n = 0;
		om_b2d_tile_regs(&s2, m);
		check(s2.n == (m & 1 ? 2u : 0u) + (m & 2 ? 2u : 0u) && s2.n <= OM_B2D_TILEREG_DW && walk(dw2, s2.n, &bad) == 0 &&
		    g_reg[OM_B2D_REG_RB_MODE_CNTL] == (m & 1 ? 0x42u : 0u) && g_reg[OM_B2D_REG_TPL1_MODE_CNTL] == (m & 2 ? 0x4c4u : 0u),
		    "OCEANMETAL_TILE_2D_MODE: the mode registers the draws use, nothing for mode 0");
	}
	printf("2D engine copies (om_blit2d.h, blit2d-host.c): packets, surfaces, CP_BLIT corners, buffer rows, refusals, "
	    "display publish, tiled copies, the tiled scanout publish, the tile mode registers: %s\n",
	    g_bad ? "FAILED" : "ok");
	return g_bad;
}
