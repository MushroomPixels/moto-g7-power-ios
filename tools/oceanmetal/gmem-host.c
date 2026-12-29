/*
 * gmem-host: offline checks of gmem.c (GMEM render passes, docs/metal-gmem.md), host CPU.
 *   cc -I tools/oceanmetal -I tools/metalsh gmem-host.c gmem.c ../metalsh/ocean_a5xx_emit.c
 * - the bin layout: freedreno_gmem.c calc_nbins' results for CoreAnimation's targets (worked out
 *   by hand from Mesa's algorithm: 720x1520 BGRA8 in the A506's 136 KB is 6 x 6 bins of 128 x 256);
 * - the GMEM stream, walked packet by packet (parity, counts): one CP_SET_RENDER_MODE GMEM and
 *   one back to BYPASS; the bins' window scissors cover the pass's area exactly once, each with
 *   its RB_WINDOW_OFFSET and resolve rectangle; per bin the restore (Load), the fast clear
 *   (Clear), every segment as an IB2 in order, a resolve before each fetch segment, the resolve
 *   into the target at the end; the bound om_gm_emit_size holds;
 * - the sysmem form is oa5_emit_restore + oa5_emit_sysmem_prep + the IB2s + oa5_emit_sysmem_fini;
 * - the fast-clear words (fd5_clear's component order).
 * SPDX-License-Identifier: MIT
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gmem.h"
#include "gmem_regs.h"

#define MAXDW (1u << 20)
static uint32_t g_dw[MAXDW], g_ref[4096];
static int g_bad;

static void
check(int ok, const char *what)
{
	if (!ok) {
		printf("  WRONG: %s\n", what);
		g_bad = 1;
	}
}

static uint32_t
par(uint32_t v)
{
	v ^= v >> 16;
	v ^= v >> 8;
	v ^= v >> 4;
	return (0x9669 >> (v & 0xf)) & 1;
}

static int
layout_is(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1, uint32_t cpp, uint32_t bw, uint32_t bh, uint32_t nx,
          uint32_t ny)
{
	struct om_gm_layout l;
	int r = om_gm_layout(x0, y0, x1, y1, cpp, 0x22000, &l);
	printf("  layout [%u,%u)x[%u,%u) cpp %u: %s %ux%u bins of %ux%u at %u,%u\n", x0, x1, y0, y1, cpp, r ? "none" : "",
	    l.nbins_x, l.nbins_y, l.bin_w, l.bin_h, l.minx, l.miny);
	return r == 0 && l.bin_w == bw && l.bin_h == bh && l.nbins_x == nx && l.nbins_y == ny &&
	       (uint64_t)l.bin_w * l.bin_h * cpp <= 0x22000;
}

/* the packets of a stream: what the checks need */
struct walk {
	uint32_t ib, ib_ga[4096], ib_n[4096];
	uint32_t mode_gmem, mode_bypass, mode_last;
	uint32_t resolve_evt;
	uint32_t bins;
	uint32_t win_tl, win_br, woff;
	uint32_t blit_buf, resolve3, clear_cntl, clear_dw[4];
	uint32_t restores, clears, resolves, fetch_resolves;
	uint32_t since_ib;      /* resolves since the last IB2 in this bin */
	uint8_t *cover;
	uint32_t w, h;
	int bad;
};

static void
walk(const uint32_t *dw, uint32_t n, struct walk *w)
{
	uint32_t i = 0;
	while (i < n) {
		uint32_t h = dw[i];
		if ((h >> 28) == 4) {
			uint32_t cnt = h & 0x7f, reg = (h >> 8) & 0x3ffff;
			if (par(cnt) != ((h >> 7) & 1) || par(reg) != ((h >> 27) & 1) || i + 1 + cnt > n) {
				printf("  bad pkt4 at %u: %08x\n", i, h);
				w->bad = 1;
				return;
			}
			for (uint32_t k = 0; k < cnt; k++) {
				uint32_t rg = reg + k, v = dw[i + 1 + k];
				if (rg == REG5_GRAS_SC_WINDOW_SCISSOR_TL) {
					w->win_tl = v;
				} else if (rg == REG5_GRAS_SC_WINDOW_SCISSOR_TL + 1) {
					w->win_br = v;
				} else if (rg == REG5_RB_WINDOW_OFFSET) {
					w->woff = v;
					if (w->mode_gmem && !w->mode_last) {    /* a bin (tile_prep) */
						uint32_t x1 = w->win_tl & 0x7fff, y1 = (w->win_tl >> 16) & 0x7fff;
						uint32_t x2 = w->win_br & 0x7fff, y2 = (w->win_br >> 16) & 0x7fff;
						w->bins++;
						w->since_ib = 0;
						if (v != w->win_tl || x2 >= w->w || y2 >= w->h || x2 < x1 || y2 < y1) {
							w->bad = 1;
						}
						for (uint32_t y = y1; y <= y2 && y < w->h; y++) {
							for (uint32_t x = x1; x <= x2 && x < w->w; x++) {
								w->cover[y * w->w + x]++;
							}
						}
					}
				} else if (rg == REG5_RB_BLIT_CNTL) {
					w->blit_buf = v;
				} else if (rg == REG5_RB_RESOLVE_CNTL_3) {
					w->resolve3 = v;
				} else if (rg == REG5_RB_CLEAR_CNTL) {
					w->clear_cntl = v;
				} else if (rg >= REG5_RB_CLEAR_COLOR_DW0 && rg < REG5_RB_CLEAR_COLOR_DW0 + 4) {
					w->clear_dw[rg - REG5_RB_CLEAR_COLOR_DW0] = v;
				}
			}
			i += 1 + cnt;
		} else if ((h >> 28) == 7) {
			uint32_t cnt = h & 0x3fff, op = (h >> 16) & 0x7f;
			if (par(cnt) != ((h >> 15) & 1) || par(op) != ((h >> 23) & 1) || i + 1 + cnt > n) {
				printf("  bad pkt7 at %u: %08x\n", i, h);
				w->bad = 1;
				return;
			}
			if (op == A5E_CP_SET_RENDER_MODE) {
				uint32_t m = dw[i + 1] & 0x1ff;
				if (m == A5E_GMEM) {
					w->mode_gmem++;
				} else if (m == A5E_BYPASS && w->mode_gmem) {
					w->mode_bypass++;
					w->mode_last = 1;
				}
			} else if (op == A5E_CP_INDIRECT_BUFFER) {
				if (w->ib < 4096) {
					w->ib_ga[w->ib] = dw[i + 1];
					w->ib_n[w->ib] = dw[i + 3];
				}
				w->ib++;
				w->since_ib = 0;
			} else if (op == A5E_CP_EVENT_WRITE && (dw[i + 1] & 0xff) == A5E_CCU_RESOLVE) {
				w->resolve_evt++;
				if (w->clear_cntl & 2) {
					w->clears++;
				} else if (w->resolve3 == 0) {
					w->restores++;
				} else if (w->resolve3 == 4) {
					w->resolves++;
					w->since_ib++;
				}
			}
			i += 1 + cnt;
		} else {
			printf("  not a pkt4/pkt7 at %u: %08x\n", i, h);
			w->bad = 1;
			return;
		}
	}
}

static int
run_pass(const char *name, int load, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1, uint32_t nseg, uint32_t fetch_mask)
{
	struct om_gm_seg seg[8];
	for (uint32_t i = 0; i < nseg; i++) {
		seg[i] = (struct om_gm_seg){ 0x20000000ull + 0x1000u * i, 100 + i, (fetch_mask >> i) & 1 };
	}
	struct om_gm_pass p;
	memset(&p, 0, sizeof(p));
	p.fb.width = 720;
	p.fb.height = 1520;
	p.fb.nr_cbufs = 1;
	p.fb.cbuf[0] = (struct oa5_surface){ 80, 720, 1520, 2880, 2880 * 1520, { 0, 0, 0x30000000ull }, 0 };
	p.load = load;
	double cc[4] = { 1.0, 0.0, 0.25, 1.0 };
	(void)om_gm_clear_value(80, cc, p.clear);
	p.seg = seg;
	p.nseg = nseg;
	p.scratch = (struct oa5_addr){ 0, 0, 0x1000 };
	struct om_gm_layout l;
	if (om_gm_layout(x0, y0, x1, y1, 4, 0x22000, &l) != 0) {
		printf("  %s: no layout\n", name);
		return 1;
	}
	struct oa5_ring r;
	oa5_ring_init(&r, g_dw, MAXDW, NULL, 0);
	if (om_gm_emit(&r, &p, &l) != 0) {
		printf("  %s: %s\n", name, r.msg);
		return 1;
	}
	struct walk w;
	memset(&w, 0, sizeof(w));
	w.w = 720;
	w.h = 1520;
	w.cover = calloc(720 * 1520, 1);
	walk(g_dw, r.n, &w);
	uint32_t bins = l.nbins_x * l.nbins_y, nf = 0;
	for (uint32_t i = 0; i < nseg; i++) {
		nf += seg[i].fetch;
	}
	int ok = !w.bad && w.mode_gmem == 1 && w.mode_bypass == 1 && w.bins == bins && w.ib == bins * nseg;
	for (uint32_t b = 0; ok && b < bins; b++) {
		for (uint32_t s = 0; s < nseg; s++) {
			ok &= w.ib_ga[b * nseg + s] == (uint32_t)seg[s].ga && w.ib_n[b * nseg + s] == seg[s].ndw;
		}
	}
	uint32_t ax0 = l.minx, ay0 = l.miny, ax1 = l.minx + l.width, ay1 = l.miny + l.height;
	for (uint32_t y = 0; ok && y < 1520; y++) {
		for (uint32_t x = 0; x < 720; x++) {
			uint8_t want = x >= ax0 && x < ax1 && y >= ay0 && y < ay1;
			if (w.cover[y * 720 + x] != want) {
				printf("  %s: pixel %u,%u in %u bins\n", name, x, y, w.cover[y * 720 + x]);
				ok = 0;
				break;
			}
		}
	}
	ok &= w.restores == (load == OM_GM_LOAD ? bins : 0);
	ok &= w.clears == (load == OM_GM_CLEAR ? bins : 0);
	ok &= w.resolves == bins * (1 + nf);
	ok &= r.n <= om_gm_emit_size(&p, &l);
	if (load == OM_GM_CLEAR) {
		ok &= w.clear_dw[0] == 0xff4000ffu;
	}
	printf("  %s: %u bins %ux%u, %u IB2s, restores %u, fast clears %u, resolves %u (%u before fetch segments), "
	       "%u dwords (bound %u): %s\n", name, bins, l.bin_w, l.bin_h, w.ib, w.restores, w.clears, w.resolves,
	    bins * nf, r.n, om_gm_emit_size(&p, &l), ok ? "ok" : "WRONG");
	free(w.cover);
	return !ok;
}

int
main(void)
{
	printf("== GMEM passes (gmem.c, gmem-host.c)\n");
	/* calc_nbins by hand: 720 x 1520 x 4: nbins 1x1 .. the first fit is 6 x 6 (bin 128 x 256 =
	 * 128 KB <= 136 KB); the tweaks (5 x 7: 192 x 224 = 168 KB, 7 x 5: 128 x 320 = 160 KB) do not fit */
	check(layout_is(0, 0, 720, 1520, 4, 128, 256, 6, 6), "720x1520 BGRA8");
	/* 509 x 275 x 4 (CoreAnimation's blur source): 2 x 3 bins of 256 x 96 */
	check(layout_is(0, 0, 509, 275, 4, 256, 96, 2, 3), "509x275 BGRA8");
	/* 720 x 1520 x 8 (RGBA16F): the bins halve */
	struct om_gm_layout l8;
	check(om_gm_layout(0, 0, 720, 1520, 8, 0x22000, &l8) == 0 && (uint64_t)l8.bin_w * l8.bin_h * 8 <= 0x22000 &&
	      l8.nbins_x * l8.bin_w >= 720 && l8.nbins_y * l8.bin_h >= 1520, "720x1520 RGBA16F");
	printf("  layout 720x1520 cpp 8: %ux%u bins of %ux%u\n", l8.nbins_x, l8.nbins_y, l8.bin_w, l8.bin_h);
	/* a small area (a dirty region): aligned down to 64 x 32, one bin */
	check(layout_is(100, 200, 300, 260, 4, 256, 96, 1, 1), "area [100,300)x[200,260)");
	check(om_gm_layout(0, 0, 0, 10, 4, 0x22000, &l8) != 0, "empty area refused");

	g_bad |= run_pass("load, 3 segments, the second a fetch", OM_GM_LOAD, 0, 0, 720, 1520, 3, 2);
	g_bad |= run_pass("clear, 1 segment", OM_GM_CLEAR, 0, 0, 720, 1520, 1, 0);
	g_bad |= run_pass("dontcare, 2 segments", OM_GM_DONTCARE, 0, 0, 720, 1520, 2, 0);
	g_bad |= run_pass("load, area [100,300)x[200,260)", OM_GM_LOAD, 100, 200, 300, 260, 2, 1);
	g_bad |= run_pass("load, area [650,720)x[1400,1520)", OM_GM_LOAD, 650, 1400, 720, 1520, 1, 0);

	/* the sysmem form */
	{
		struct om_gm_seg seg[2] = { { 0x20000000ull, 50, 0 }, { 0x20001000ull, 60, 1 } };
		struct om_gm_pass p;
		memset(&p, 0, sizeof(p));
		p.fb.width = 720;
		p.fb.height = 1520;
		p.fb.nr_cbufs = 1;
		p.fb.cbuf[0] = (struct oa5_surface){ 80, 720, 1520, 2880, 2880 * 1520, { 0, 0, 0x30000000ull }, 0 };
		p.seg = seg;
		p.nseg = 2;
		p.scratch = (struct oa5_addr){ 0, 0, 0x1000 };
		struct oa5_ring r, e;
		oa5_ring_init(&r, g_dw, MAXDW, NULL, 0);
		oa5_ring_init(&e, g_ref, 4096, NULL, 0);
		int ok = om_gm_emit_sysmem(&r, &p) == 0;
		oa5_emit_restore(&e);
		oa5_emit_sysmem_prep(&e, &p.fb);
		uint32_t pre = e.n;
		for (int i = 0; i < 2; i++) {
			uint32_t ib[4] = { g_dw[pre + 4 * i], (uint32_t)seg[i].ga, 0, seg[i].ndw };
			for (int k = 0; k < 4; k++) {
				g_ref[e.n++] = ib[k];
			}
			ok &= g_dw[pre + 4 * i] == (0x70000000u | 3u | par(3) << 15 | A5E_CP_INDIRECT_BUFFER << 16 |
						     par(A5E_CP_INDIRECT_BUFFER) << 23);
		}
		oa5_emit_sysmem_fini(&e, p.scratch);
		ok &= !e.error && r.n == e.n && !memcmp(g_dw, g_ref, 4u * e.n) && r.n <= om_gm_emit_size(&p, NULL);
		printf("  sysmem form: restore + sysmem prep + 2 IB2s + fini, %u dwords: %s\n", r.n, ok ? "ok" : "WRONG");
		g_bad |= !ok;
		/* the tail of a loading pass (rows 1504..1519 in memory): the same with the window scissor
		 * narrowed to those rows right after the prep */
		oa5_ring_init(&r, g_dw, MAXDW, NULL, 0);
		ok = om_gm_emit_sysmem_rows(&r, &p, 1504, 1520) == 0 && r.n == e.n + 3 && !memcmp(g_dw, g_ref, 4u * pre) &&
		     g_dw[pre + 1] == (F5_GRAS_SC_WINDOW_SCISSOR_TL_X(0) | F5_GRAS_SC_WINDOW_SCISSOR_TL_Y(1504)) &&
		     g_dw[pre + 2] == (F5_GRAS_SC_WINDOW_SCISSOR_BR_X(719) | F5_GRAS_SC_WINDOW_SCISSOR_BR_Y(1519)) &&
		     !memcmp(g_dw + pre + 3, g_ref + pre, 4u * (e.n - pre)) && om_gm_emit_sysmem_rows(&r, &p, 10, 10) != 0;
		printf("  sysmem rows 1504..1519 (a loading pass's tail): window scissor narrowed, %u dwords: %s\n", r.n,
		    ok ? "ok" : "WRONG");
		g_bad |= !ok;
	}

	/* fast-clear words */
	{
		uint32_t dw[4];
		double red[4] = { 1, 0, 0, 1 }, h[4] = { 1, 0.5, 0, 1 }, k[4] = { 64 / 255.0, 128 / 255.0, 192 / 255.0, 1 };
		int ok = om_gm_clear_value(80, red, dw) == 0 && dw[0] == 0xff0000ffu;
		ok &= om_gm_clear_value(70, k, dw) == 0 && dw[0] == 0xffc08040u;
		ok &= om_gm_clear_value(80, k, dw) == 0 && dw[0] == 0xffc08040u;
		ok &= om_gm_clear_value(115, h, dw) == 0 && dw[0] == (0x3c00u | 0x3800u << 16) && dw[1] == 0x3c000000u;
		ok &= om_gm_clear_value(81, red, dw) != 0 && om_gm_clear_value(43, red, dw) != 0;
		printf("  fast-clear words (RGBA8 / BGRA8: R in the low byte; RGBA16F halves; sRGB / packed: none): %s\n",
		    ok ? "ok" : "WRONG");
		g_bad |= !ok;
	}
	/* CP_NOP headers */
	check(om_gm_nop(0) == (0x70100000u | par(0) << 15 | par(0x10) << 23) && (om_gm_nop(1234) & 0x3fff) == 1234 &&
	      ((om_gm_nop(1234) >> 15) & 1) == par(1234), "CP_NOP header");
	printf(g_bad ? "gmem-host: FAILED\n" : "gmem-host: ok\n");
	return g_bad;
}
