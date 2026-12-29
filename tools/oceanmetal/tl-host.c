/*
 * Host check of om_tl.h (tiled.c's TILE5_3 copies): a texture, command buffers encoded,
 * committed (or dropped) and run by a GPU in commit order, CPU writes and CPU blit steps,
 * all in random orders, driven through the om_tl calls exactly where tiled.c / cmdbuf.c make
 * them. The model keeps the texture's content as a version number: a GPU write or a step
 * bumps it when it runs, a CPU write at once, a build copies it into the copy when it runs.
 * Every draw that om_tl_draw let sample the copy must, when it runs, find the copy equal to
 * the texture. CPU writes only happen while no committed command buffer that uses the texture
 * waits for the GPU and no open one sampled the copy (Metal's rule; tiled.c counts and logs the
 * second case). Also: the copy is used at all (the static texture's draws end up on it), a
 * texture written every frame is never copied, om_tl_layout against fdl5_layout_image's rules.
 *   cc -O1 -Wall -Wextra -Werror -I tools/oceanmetal tools/oceanmetal/tl-host.c
 * SPDX-License-Identifier: MIT
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "om_tl.h"
#include "ocean_a5xx_emit.h"

static int g_bad;
static void
check(int ok, const char *what)
{
	if (!ok && g_bad++ < 20) {
		printf("  WRONG: %s\n", what);
	}
}

enum { OP_WRITE, OP_BUILD, OP_DRAW, OP_STEP };
struct op {
	int kind, use;
};
#define MAXOPS 64
struct cb {
	uint64_t id;
	int open, committed, done;
	struct op ops[MAXOPS];
	int nops;
	int wcounted;           /* cmdbuf.c target_tl: its write listing counted once */
	int nbld;
	int steps_pending;      /* OP_STEP ops recorded (write_begin each), not run */
	int sampled_copy;       /* tl_open */
};

#define NCB 6
static struct cb g_cb[NCB];
static struct om_tl g_t;
static int g_L, g_S;            /* the texture's content, the copy's */
static int g_queued;            /* on tiled.c's build queue */
static uint64_t g_next = 1;
static int g_gpuq[64], g_ngpuq; /* committed command buffers in commit order, not run yet */
static long g_uses, g_draws, g_builds;
static uint32_t g_need = 3;

static uint32_t g_rng = 12345;
static uint32_t
rnd(uint32_t n)
{
	g_rng = g_rng * 1103515245u + 12345u;
	return (g_rng >> 8) % n;
}

static void
cb_new(int i)
{
	memset(&g_cb[i], 0, sizeof(g_cb[i]));
	g_cb[i].id = g_next++;
	g_cb[i].open = 1;
}

static int
add(struct cb *c, int kind, int use)
{
	if (c->nops >= MAXOPS) {
		return 0;
	}
	c->ops[c->nops].kind = kind;
	c->ops[c->nops].use = use;
	c->nops++;
	return 1;
}

/* the end of an open command buffer: commit (OK) or dropped */
static int g_have_copy, g_refreshes;

static void
cb_end(int i, int ok)
{
	struct cb *c = &g_cb[i];
	c->sampled_copy = 0;
	om_tl_build_done(&g_t, c->id, ok);
	if (c->wcounted) {
		om_tl_write_end(&g_t);
	}
	if (c->wcounted || c->steps_pending) {
		/* tiled.c om_tl_cb_end: other open command buffers sampled the copy: a refresh after
		 * this writer's GPU work and CPU steps */
		int others = 0;
		for (int k = 0; k < NCB; k++) {
			others |= k != i && g_cb[k].open && g_cb[k].sampled_copy;
		}
		if (ok && others && g_have_copy && add(c, OP_BUILD, 0)) {
			om_tl_refreshed(&g_t);
			g_refreshes++;
		}
	}
	c->open = 0;
	if (ok) {
		c->committed = 1;
		g_gpuq[g_ngpuq++] = i;
	} else {
		for (int k = 0; k < c->steps_pending; k++) {
			om_tl_write_end(&g_t);  /* step_drop */
		}
		c->steps_pending = 0;
		c->done = 1;
	}
}

/* the GPU runs the oldest committed command buffer */
static void
gpu_run(void)
{
	if (g_ngpuq == 0) {
		return;
	}
	struct cb *c = &g_cb[g_gpuq[0]];
	memmove(g_gpuq, g_gpuq + 1, sizeof(int) * (size_t)--g_ngpuq);
	for (int k = 0; k < c->nops; k++) {
		struct op *o = &c->ops[k];
		switch (o->kind) {
		case OP_WRITE: g_L++; break;
		case OP_BUILD: g_S = g_L; break;
		case OP_STEP: g_L++; om_tl_write_end(&g_t); c->steps_pending--; break;
		case OP_DRAW:
			if (o->use) {
				check(g_S == g_L, "a draw sampled the tiled copy while it was older than the texture");
			}
			break;
		}
	}
	c->done = 1;
}

/* a committed command buffer that uses the texture has not run, or an open one sampled the copy */
static int
cpu_write_forbidden(void)
{
	for (int i = 0; i < NCB; i++) {
		if (g_cb[i].open && g_cb[i].sampled_copy) {
			return 1;
		}
	}
	return g_ngpuq != 0;
}

static void
run(uint32_t seed, int steps, int writes_pct, int *used_frac)
{
	g_rng = seed;
	memset(&g_t, 0, sizeof(g_t));
	memset(g_cb, 0, sizeof(g_cb));
	g_L = g_S = 0;
	g_queued = 0;
	g_have_copy = 0;
	g_ngpuq = 0;
	long uses0 = g_uses, draws0 = g_draws;
	for (int s = 0; s < steps; s++) {
		int i = (int)rnd(NCB);
		struct cb *c = &g_cb[i];
		uint32_t a = rnd(100);
		if (!c->open) {
			if (c->committed && !c->done) {
				gpu_run();
				continue;
			}
			cb_new(i);
			continue;
		}
		if (a < 40) {           /* a draw samples it */
			int q = 0;
			int use = om_tl_draw(&g_t, c->id, g_need, &q);
			if (q) {
				/* again while an entry is on the queue only if a refresh came in between (that
				 * entry then finds the state changed: om_tl_build 0) */
				g_queued++;
			}
			if (use) {
				c->sampled_copy = 1;
			}
			g_draws++;
			g_uses += use;
			(void)add(c, OP_DRAW, use);
		} else if (a < 50) {    /* a render pass starts: the queue is built */
			if (g_queued) {
				g_queued--;
				if (om_tl_build(&g_t, c->id)) {
					if (rnd(10) == 0 || !add(c, OP_BUILD, 0)) {
						om_tl_drop(&g_t);       /* no stream room */
					} else {
						g_builds++;
						g_have_copy = 1;
					}
				}
			}
		} else if (a < 50 + (uint32_t)writes_pct) {     /* the GPU writes it (render target, blit) */
			if (!c->wcounted) {
				c->wcounted = 1;
				om_tl_write_begin(&g_t);
			}
			(void)add(c, OP_WRITE, 0);
		} else if (a < 52 + (uint32_t)writes_pct && writes_pct) {      /* a CPU blit step into it */
			if (add(c, OP_STEP, 0)) {
				om_tl_write_begin(&g_t);
				c->steps_pending++;
			}
		} else if (a < 54 + (uint32_t)writes_pct && writes_pct) {      /* replaceRegion: */
			if (!cpu_write_forbidden()) {
				g_L++;
				om_tl_write(&g_t);
			}
		} else if (a < 90) {
			cb_end(i, rnd(20) != 0);
		} else {
			gpu_run();
		}
	}
	while (g_ngpuq) {
		gpu_run();
	}
	if (used_frac) {
		long d = g_draws - draws0;
		*used_frac = d ? (int)((g_uses - uses0) * 100 / d) : 0;
	}
}

/* frames as CoreAnimation makes them: one command buffer at a time, a draw of the texture, a
 * pass start; WRITE_EVERY: the texture is a render target every frame too */
static int
frames(int n, int write_every)
{
	memset(&g_t, 0, sizeof(g_t));
	g_queued = 0;
	int used = 0;
	for (int f = 0; f < n; f++) {
		uint64_t id = g_next++;
		int q = 0;
		if (g_queued) {
			g_queued = 0;
			(void)om_tl_build(&g_t, id);
		}
		if (write_every) {
			om_tl_write_begin(&g_t);
		}
		used += om_tl_draw(&g_t, id, g_need, &q);
		if (q) {
			g_queued = 1;
		}
		om_tl_build_done(&g_t, id, 1);
		if (write_every) {
			om_tl_write_end(&g_t);
		}
	}
	return used;
}

int
main(void)
{
	printf("== tiled copies (om_tl.h, tl-host.c): never sampled stale, used when static, layout\n");
	/* 1. random orders, many seeds, rare and frequent writes */
	int frac_static = 0, frac;
	for (uint32_t seed = 1; seed <= 400; seed++) {
		run(seed, 4000, seed % 4 == 0 ? 0 : (int)(seed % 3) * 3 + 1, &frac);
		if (seed % 4 == 0) {
			frac_static += frac;
		}
	}
	printf("  random: %ld draws, %ld sampled the copy, %ld builds, %d refreshes by a writer; static runs: %d %% of "
	    "the draws on the copy\n", g_draws, g_uses, g_builds, g_refreshes, frac_static / 100);
	check(g_uses > 0 && g_builds > 0, "the copy was never built or used");
	check(frac_static / 100 > 50, "a static texture's draws mostly not on the copy");
	/* 2. CoreAnimation's frames: a static wallpaper image, and a target rewritten every frame */
	int u = frames(60, 0);
	printf("  60 frames, static texture: %d draws on the copy (frames %u..59)\n", u, g_need);
	check(u == 60 - (int)g_need, "static texture: the copy from the frame that builds it on");
	u = frames(60, 1);
	printf("  60 frames, texture also written every frame: %d draws on the copy\n", u);
	check(u == 0, "a texture written every frame got a copy");
	/* 3. a build encoded but not committed: only its own command buffer's later draws use it */
	memset(&g_t, 0, sizeof(g_t));
	int q = 0;
	for (uint64_t id = 100; id < 103; id++) {
		(void)om_tl_draw(&g_t, id, 3, &q);
	}
	check(q && g_t.state == OM_TL_QUEUED, "queued after 3 command buffers");
	check(om_tl_build(&g_t, 200), "built");
	check(om_tl_draw(&g_t, 200, 3, &q) == 1, "the building command buffer's later draw uses it");
	check(om_tl_draw(&g_t, 201, 3, &q) == 0, "another open command buffer does not");
	om_tl_build_done(&g_t, 200, 1);
	check(om_tl_draw(&g_t, 201, 3, &q) == 1, "after the commit every command buffer does");
	om_tl_write_begin(&g_t);
	check(om_tl_draw(&g_t, 202, 3, &q) == 0, "not while a writer is pending");
	om_tl_write_end(&g_t);
	check(om_tl_draw(&g_t, 203, 3, &q) == 0, "not after the writer committed");
	/* 4. layout: fdl5_layout_image (pitch 64 texels at 4 bytes, 128 texels below; field log2 - 6) */
	static const struct { uint32_t w, h, cpp, pitch, rows, pa; } L[] = {
		{ 1271, 1823, 4, 5120, 1824, 2 }, { 1326, 1326, 4, 5376, 1344, 2 }, { 1326, 1160, 4, 5376, 1184, 2 },
		{ 1271, 1823, 1, 1280, 1824, 1 }, { 1326, 1326, 1, 1408, 1344, 1 }, { 650, 683, 2, 1536, 704, 2 },
		{ 64, 32, 4, 256, 32, 2 }, { 720, 1520, 4, 3072, 1536, 2 },
	};
	for (unsigned i = 0; i < sizeof(L) / sizeof(L[0]); i++) {
		uint32_t p, r, a;
		int ok = om_tl_layout(L[i].w, L[i].h, L[i].cpp, &p, &r, &a);
		check(ok && p == L[i].pitch && r == L[i].rows && a == L[i].pa, "om_tl_layout");
		check(ok && p % (64u << a) == 0 && p >= L[i].w * L[i].cpp, "pitch aligned as PITCHALIGN says");
	}
	uint32_t p, r, a;
	check(!om_tl_layout(100, 100, 8, &p, &r, &a) && !om_tl_layout(100, 100, 3, &p, &r, &a), "8 / 3 byte texels refused");
	/* 5. the emitter's TEX_CONST words for a copy (fd5_texture.c: TILE_MODE, PITCHALIGN of the tiled slice) */
	static const struct { uint32_t fmt, w, h, cpp; } F[] = { { 80, 1271, 1823, 4 }, { 70, 1326, 1326, 4 }, { 10, 1271, 1823, 1 },
		{ 30, 650, 683, 2 } };
	for (unsigned i = 0; i < sizeof(F) / sizeof(F[0]); i++) {
		struct oa5_texture t;
		memset(&t, 0, sizeof(t));
		t.pixel_format = F[i].fmt;
		t.texture_type = 2;
		t.width = F[i].w;
		t.height = F[i].h;
		t.array_length = t.mip_levels = 1;
		check(om_tl_layout(F[i].w, F[i].h, F[i].cpp, &p, &r, &a), "layout");
		t.pitch = p;
		t.layer_size = p * r;
		t.base.bo = 0;
		t.base.offset = 0x52340000ull;
		uint32_t d[12], d0[12];
		char msg[160] = "";
		int e0 = oa5_texture_words(&t, t.base.offset, d0, msg, sizeof(msg));
		t.tile_mode = OM_TL_TILE5_3;
		int e1 = oa5_texture_words(&t, t.base.offset, d, msg, sizeof(msg));
		check(e0 == 0 && e1 == 0, msg[0] ? msg : "emitter refused a copy");
		check((d[0] & 3u) == 3u && (d0[0] & 3u) == 0, "TEX_CONST_0.TILE_MODE: 3 for the copy, 0 linear");
		check((d[0] & ~3u) == (d0[0] & ~3u) && d[1] == d0[1] && d[3] == d0[3] && d[4] == d0[4] && d[5] == d0[5],
		    "the copy's words differ from the linear ones only in TILE_MODE and PITCHALIGN");
		check((d[2] & 0xfu) == a && (d[2] >> 7 & 0x3fffffu) == p && (d[2] & ~0xfu) == (d0[2] & ~0xfu),
		    "TEX_CONST_2: PITCHALIGN as fdl5_layout_image (log2 - 6), PITCH the tiled pitch");
		t.pitch = p + (F[i].cpp == 1 ? 64u : 128u);
		check(oa5_texture_words(&t, t.base.offset, d, msg, sizeof(msg)) != 0, "a tiled pitch off its alignment is refused");
		t.pitch = p;
		t.base.offset += 0x40;
		check(oa5_texture_words(&t, t.base.offset, d, msg, sizeof(msg)) != 0, "a tiled base not 4 KB aligned is refused");
	}
	printf(g_bad ? "  tl-host: FAIL\n" : "  tl-host: ok\n");
	return g_bad ? 1 : 0;
}
