/*
 * Host check of the growable command streams (run by check.sh; docs/metal-m10.md
 * "Growable command streams"): CoreAnimation-like command buffers of 500+ draws
 * and 200+ imported textures recorded the way cmdbuf.c / render.c / objects.c
 * do it, with m10core.c's om_place_draw / om_place_retry (where a draw goes,
 * and the retry in a new chunk), om_stream_cut / om_stream_find (the segment
 * list, the chunk of a range) and om_reslist_split (SUBMIT2 lists beyond
 * OGPU_MAXRES); a mock emitter writes recognisable packets and fails, as
 * tools/metalsh's does, when its room runs out mid-draw.
 *
 * A frame: render passes (an encoder each: lazy M5 clear, then M8 draws that
 * continue the pass when nothing came between them, pipeline changes, now and
 * then an M5 draw or a draw with a large push-constant block), CPU steps
 * (blits) between some passes, every draw binding textures out of a pool of
 * 300 imported IOSurfaces (some as views), cached buffers, render targets the
 * GPU writes (imported, or copied surfaces). Chunks are the driver's sizes
 * (192 KB first, 768 KB after: one more submit per big frame, none once the
 * big-frame hint makes the first chunk big) and small ones (100 KB) that
 * chain many times. Checked, per command buffer:
 *   - no draw fails for want of room; the command buffer fails cleanly only
 *     when it needs more than CB_MAXCHUNKS chunks;
 *   - the segment list: GPU ranges in stream order between the CPU steps,
 *     each inside one chunk (om_stream_find), together the whole stream;
 *   - the mock GPU runs the submits in order: every range starts with a
 *     complete draw (restore + prep, or an M5 sequence), a continued draw
 *     only right after a draw of its own pass in the same range, every range
 *     ends with a complete fini, every dword is part of a packet; the draws
 *     run exactly once each, in the order they were encoded, the CPU steps
 *     between the right ones;
 *   - each SUBMIT2 list: at most OGPU_MAXRES entries, each handle once, READ
 *     always, WRITE exactly for written imports, every written import listed;
 *     every import is listed or cleaned by the driver (never both), the
 *     driver's only when there are more than 64; the early-return rule.
 * Prints the cost: chunks, submits per frame and the dwords a broken
 * continuation adds, against one unbounded stream.
 *
 *   cs-host [FRAMES]    "cs-host: ... ok" lines, exit 1 on a failure
 * SPDX-License-Identifier: MIT
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "m10core.h"

static int g_bad;
#define CHECK(c, ...) do { if (!(c)) { if (g_bad++ < 20) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } } while (0)

static uint64_t g_rng = 0x2545f4914f6cdd1dull;
static uint32_t
rnd(uint32_t n)
{
	g_rng ^= g_rng << 13;
	g_rng ^= g_rng >> 7;
	g_rng ^= g_rng << 17;
	return (uint32_t)(g_rng % n);
}

/* the driver's sizes (om_obj.h, render.c, cmdbuf.c) */
#define IB_MAX_DW       (0x30000u / 4u)
#define IB_BIG_DW       (4u * IB_MAX_DW)
#define DRAW_MAXDW      (24u << 10)
#define CB_MAXCHUNKS    64u
#define CB_MAXTARGETS   512u
#define FINI            12u     /* om_m8_fini_dwords(1) */
#define PREP            260u    /* restore + sysmem prep */
#define M5_DW           96u

/* mock packets */
#define P_RESTORE 0xa0000000u   /* | draw: a draw that starts a pass; PREP - 1 words 0xa1.. follow */
#define P_PREP    0xa1000000u
#define P_CONT    0xc0000000u   /* | draw: a draw that continues the pass */
#define P_STATE   0xb0000000u
#define P_DRAW    0xd0000000u   /* | draw */
#define P_FINI    0xf0000000u   /* | k, k = 0..FINI-1 */
#define P_M5      0xe0000000u   /* | id; M5_DW - 2 words 0xe1.., then 0xef.. */
#define P_M5B     0xe1000000u
#define P_M5E     0xef000000u
#define ID(w)     ((w) & 0xffffffu)
#define OP(w)     ((w) & 0xff000000u)

struct ring {
	uint32_t *dw, n, cap;
	int error;
};

static void
put(struct ring *r, uint32_t v)
{
	if (r->n >= r->cap) {
		r->error = 1;   /* "command buffer full" */
		return;
	}
	r->dw[r->n++] = v;
}

/* om_m8_emit_ex as packets: CONT leaves out the restore and the prep */
static int
emit_m8(struct ring *r, uint32_t id, int cont, uint32_t state)
{
	if (cont) {
		put(r, P_CONT | id);
	} else {
		put(r, P_RESTORE | id);
		for (uint32_t i = 1; i < PREP; i++) {
			put(r, P_PREP | i);
		}
	}
	for (uint32_t i = 0; i < state; i++) {
		put(r, P_STATE | (i & 0xffffu));
	}
	put(r, P_DRAW | id);
	for (uint32_t k = 0; k < FINI; k++) {
		put(r, P_FINI | k);
	}
	return r->error ? -1 : 0;
}

static void
write_fini(uint32_t *dw)
{
	for (uint32_t k = 0; k < FINI; k++) {
		dw[k] = P_FINI | k;
	}
}

/* ---- the command buffer (cmdbuf.c's om_cb, reduced) */

struct res {
	uint32_t h;
	uint8_t import, surf, written;
};

struct step {
	uint32_t dw_end;
	uint32_t after;         /* draws encoded before it */
};

struct cb {
	struct om_chunk ch[CB_MAXCHUNKS];       /* full chunks, then the one being written at nch */
	uint32_t nch;
	uint32_t *dw, n, cap, base;             /* the chunk being written (c->dw, c->s) */
	struct step steps[256];
	uint32_t nsteps;
	struct om_resin tg[CB_MAXTARGETS];
	const struct res *tgr[CB_MAXTARGETS];
	uint32_t ntg;
	uint32_t ndraws, *order;                /* draw ids in encode order */
	uint32_t *pass;                         /* draw id -> its render pass */
	int bad;
	uint32_t chains;
};

struct enc {
	uint32_t cont_end, cont_epoch, cont_pipe;
	int started;
};

static uint32_t g_first_cap, g_next_cap, g_hint;
static uint32_t g_nalloc;

static int
chunk_new(struct cb *c, uint32_t cap)
{
	c->dw = malloc((size_t)cap * 4u);
	if (c->dw == NULL) {
		return 0;
	}
	memset(c->dw, 0x55, (size_t)cap * 4u);  /* garbage the GPU must never run */
	c->cap = cap;
	c->n = 0;
	g_nalloc++;
	return 1;
}

static uint32_t pos(const struct cb *c) { return c->base + c->n; }
static uint32_t epoch(const struct cb *c) { return c->nsteps + (c->nch << 16); }

/* cb_stream */
static int
stream(struct cb *c)
{
	if (c->dw) {
		return 1;
	}
	uint32_t cap = g_hint ? g_next_cap : g_first_cap;
	if (g_hint) {
		g_hint--;
	}
	return chunk_new(c, cap);
}

/* cb_stream_chain */
static int
chain(struct cb *c)
{
	if (c->n == 0 || c->nch + 1 >= CB_MAXCHUNKS) {
		return 0;
	}
	c->ch[c->nch++] = (struct om_chunk){ c->dw, 0, 1, 1, c->cap, c->base, c->n };
	c->base += c->n;
	c->chains++;
	return chunk_new(c, g_next_cap);
}

/* cb_use: each resource once (by object), the written flag ORed */
static int
use(struct cb *c, const struct res *r, int writes)
{
	for (uint32_t i = 0; i < c->ntg; i++) {
		if (c->tgr[i] == r) {
			c->tg[i].written |= (uint8_t)(writes != 0);
			return 1;
		}
	}
	if (c->ntg >= CB_MAXTARGETS) {
		return 0;
	}
	c->tgr[c->ntg] = r;
	c->tg[c->ntg++] = (struct om_resin){ r->h, r->import, r->surf, (uint8_t)(writes != 0) };
	return 1;
}

/* cb_emit (objects.c's clears and M5 draws: om_pm4, overflow flag) */
static int
emit_m5(struct cb *c, uint32_t id)
{
	if (!stream(c)) {
		return 0;
	}
	for (int attempt = 0; attempt < 2; attempt++) {
		struct ring r = { c->dw + c->n, 0, c->cap - c->n, 0 };
		put(&r, P_M5 | id);
		for (uint32_t i = 2; i < M5_DW; i++) {
			put(&r, P_M5B | i);
		}
		put(&r, P_M5E | id);
		if (!r.error) {
			c->n += r.n;
			return 1;
		}
		if (attempt || !chain(c)) {
			return 0;
		}
	}
	return 0;
}

/* render.c m8_draw's emission */
static int
draw_m8(struct cb *c, struct enc *e, uint32_t id, uint32_t pipe, uint32_t state)
{
	if (!stream(c)) {
		return 0;
	}
	struct om_place pl;
	struct ring r;
	for (;;) {
		om_place_draw(c->n, c->cap, epoch(c), e->cont_pipe != 0, e->cont_end, e->cont_epoch, FINI, DRAW_MAXDW, &pl);
		r = (struct ring){ c->dw + pl.start, 0, pl.room, 0 };
		if (emit_m8(&r, id, pl.cont, state) == 0) {
			break;
		}
		if (!om_place_retry(&pl, c->n, FINI, DRAW_MAXDW) || !chain(c)) {
			return 0;
		}
		if (pl.cont) {          /* the failed emission overwrote the previous draw's fini */
			write_fini(c->ch[c->nch - 1].dw + pl.start);
		}
	}
	c->n = pl.start + r.n;
	e->cont_end = c->n;
	e->cont_epoch = epoch(c);
	e->cont_pipe = pipe;
	c->order[c->ndraws++] = id;
	return 1;
}

static void
cb_free(struct cb *c)
{
	for (uint32_t i = 0; i < c->nch; i++) {
		free(c->ch[i].dw);
	}
	free(c->dw);
	free(c->order);
	free(c->pass);
}

/* ---- a frame */

#define NTEX 300
#define NBUF 24
#define NRT 6
static struct res g_tex[NTEX], g_view[NTEX], g_buf[NBUF], g_rt[NRT];

static void
pools(void)
{
	for (uint32_t i = 0; i < NTEX; i++) {
		g_tex[i] = (struct res){ 1000 + i, 1, 1, 0 };
		g_view[i] = g_tex[i];   /* a view: another object, the parent's handle */
	}
	for (uint32_t i = 0; i < NBUF; i++) {
		g_buf[i] = (struct res){ 5000 + i, 0, 0, 0 };   /* cached buffer: synced, not listed */
	}
	for (uint32_t i = 0; i < NRT; i++) {
		g_rt[i] = (struct res){ 9000 + i, i < 4, 1, 0 };        /* 4 imported targets, 2 copied surfaces */
	}
}

struct frame_stats {
	uint32_t draws, textures, chunks, gpu_segs, steps, dwords;
};

/* records FRAME (seeded) into C; 0 when a draw failed (C->bad) */
static int
record(struct cb *c, uint64_t seed, uint32_t ndraws, uint32_t ntex_used)
{
	uint64_t keep = g_rng;
	g_rng = seed;
	c->order = calloc(ndraws * 2u + 64u, sizeof(uint32_t));
	c->pass = calloc(ndraws * 3u + 64u, sizeof(uint32_t));
	uint32_t id = 1, d = 0, pipe = 1, npass = 0;
	while (d < ndraws && !c->bad) {
		npass++;
		struct enc e = { 0, 0, 0, 0 };
		const struct res *rt = &g_rt[rnd(NRT)];
		uint32_t nd = 1 + rnd(40);
		int clear = rnd(2);
		for (uint32_t k = 0; k < nd && d < ndraws && !c->bad; k++, d++) {
			if (!e.started) {       /* enc_begin: the render target, the lazy clear */
				e.started = 1;
				if (!use(c, rt, 1) || (clear && !emit_m5(c, id++))) {
					c->bad = 1;
					break;
				}
			}
			if (rnd(50) == 0) {     /* an M5 draw: the pass does not continue across it */
				if (!emit_m5(c, id++)) {
					c->bad = 1;
				}
				continue;
			}
			if (rnd(8) == 0) {
				pipe++;
			}
			const struct res *t = &g_tex[rnd(ntex_used)];
			if (!use(c, t, 0) || (rnd(5) == 0 && !use(c, &g_view[rnd(ntex_used < 40 ? ntex_used : 40)], 0)) ||
			    (rnd(3) == 0 && !use(c, &g_buf[rnd(NBUF)], 0))) {
				c->bad = 1;
				break;
			}
			uint32_t state = 60 + rnd(400);
			if (rnd(100) == 0) {
				state = 15000 + rnd(DRAW_MAXDW - 15000 - PREP - 64);   /* a large push-constant block */
			}
			c->pass[id] = npass;
			if (!draw_m8(c, &e, id++, pipe, state)) {
				c->bad = 1;
			}
		}
		if (!c->bad && rnd(10) == 0 && c->nsteps < 256) {      /* a blit between passes */
			c->steps[c->nsteps++] = (struct step){ pos(c), c->ndraws };
		}
	}
	g_rng = keep;
	return !c->bad;
}

/* the segment list (build_segs) and the mock GPU running it; the SUBMIT2 lists */
static void
run(struct cb *c, struct frame_stats *fs, uint32_t api)
{
	struct om_seg sg[2 * 256 + CB_MAXCHUNKS + 1];
	uint32_t ns = 0, p = 0;
	for (uint32_t i = 0; i < c->nsteps; i++) {
		if (c->steps[i].dw_end > p) {
			ns += om_stream_cut(c->ch, c->nch, p, c->steps[i].dw_end, sg + ns);
			p = c->steps[i].dw_end;
		}
		sg[ns++] = (struct om_seg){ OM_SEG_CPU, i, i, NULL, 0, 0 };
	}
	if (pos(c) > p) {
		ns += om_stream_cut(c->ch, c->nch, p, pos(c), sg + ns);
	}
	/* the chunk being written as the last of the list (cb_chunk_of) */
	c->ch[c->nch] = (struct om_chunk){ c->dw, 0, 1, 1, c->cap, c->base, c->n };
	uint32_t ran = 0, expect_pos = 0, nsub = 0, prev_draw = 0;
	for (uint32_t s = 0; s < ns; s++) {
		if (sg[s].kind == OM_SEG_CPU) {
			CHECK(c->steps[sg[s].from].after == ran, "CPU step %u after %u draws, ran %u", sg[s].from,
			    c->steps[sg[s].from].after, ran);
			continue;
		}
		CHECK(sg[s].from == expect_pos && sg[s].to > sg[s].from, "segment %u: [%u, %u) expected from %u", s,
		    sg[s].from, sg[s].to, expect_pos);
		expect_pos = sg[s].to;
		int k = om_stream_find(c->ch, c->nch, sg[s].from, sg[s].to);
		CHECK(k >= 0 && (uint32_t)k <= c->nch, "segment %u: [%u, %u) not in one chunk", s, sg[s].from, sg[s].to);
		if (k < 0) {
			continue;
		}
		const struct om_chunk *ch = &c->ch[k];
		CHECK(sg[s].from >= ch->base && sg[s].to <= ch->base + ch->n, "segment %u outside chunk %d", s, k);
		nsub++;
		/* the SUBMIT2 list of this range (s_submit) */
		if (api >= 3) {
			struct om_resent res[OM_MAXRES];
			static uint8_t drv[CB_MAXTARGETS];
			int unf = 0;
			int nr = om_reslist_split(c->tg, c->ntg, res, OM_MAXRES, drv, &unf);
			uint32_t nimp = 0;
			for (uint32_t i = 0; i < c->ntg; i++) {
				int dup = 0;
				for (uint32_t j = 0; j < i; j++) {
					dup |= c->tg[j].import && c->tg[j].handle == c->tg[i].handle;
				}
				nimp += c->tg[i].import && !dup;
			}
			CHECK(nr >= 0 && nr <= (int)OM_MAXRES && nr == (int)(nimp < OM_MAXRES ? nimp : OM_MAXRES),
			    "list of %d for %u imports", nr, nimp);
			for (int e = 0; e < nr; e++) {
				for (int f = 0; f < e; f++) {
					CHECK(res[f].handle != res[e].handle, "handle %u listed twice", res[e].handle);
				}
				CHECK(res[e].flags & OM_RES_READ, "entry without READ");
			}
			for (uint32_t i = 0; i < c->ntg; i++) {
				if (!c->tg[i].import) {
					CHECK(!drv[i], "a non-import for the driver");
					continue;
				}
				int at = -1, w = 0;
				for (int e = 0; e < nr; e++) {
					at = res[e].handle == c->tg[i].handle ? e : at;
				}
				for (uint32_t j = 0; j < c->ntg; j++) {
					w |= c->tg[j].handle == c->tg[i].handle && c->tg[j].written;
				}
				CHECK((at >= 0) != (drv[i] != 0), "import %u: listed %d, driver %u", c->tg[i].handle, at, drv[i]);
				CHECK(at < 0 || ((res[at].flags & OM_RES_WRITE) != 0) == (w != 0), "import %u: WRITE flag",
				    c->tg[i].handle);
				CHECK(!w || at >= 0, "written import %u not listed (no surface fence)", c->tg[i].handle);
				CHECK(!drv[i] || nimp > OM_MAXRES, "import for the driver with only %u imports", nimp);
			}
			CHECK(!unf, "unfenced with %u written targets", (uint32_t)NRT);
		}
		/* the mock GPU runs [from, to) of chunk k */
		const uint32_t *w = ch->dw + (sg[s].from - ch->base);
		uint32_t n = sg[s].to - sg[s].from, i = 0;
		int in_draw = 0;        /* 0 between draws, 1 after a draw packet (its fini or a continued draw next) */
		uint32_t cur = 0;
		while (i < n) {
			uint32_t v = w[i];
			if (OP(v) == P_RESTORE || OP(v) == P_CONT) {
				int cont = OP(v) == P_CONT;
				cur = ID(v);
				CHECK(cont ? in_draw == 1 : in_draw == 0, "range %u: %s draw %u at %u (state %d)", s,
				    cont ? "continued" : "starting", cur, i, in_draw);
				CHECK(!cont || c->pass[cur] == c->pass[prev_draw], "draw %u continues another pass", cur);
				i++;
				for (uint32_t j = 1; !cont && j < PREP && i < n; j++, i++) {
					CHECK(w[i] == (P_PREP | j), "range %u: prep word %u of draw %u", s, j, cur);
				}
				while (i < n && OP(w[i]) == P_STATE) {
					i++;
				}
				CHECK(i < n && w[i] == (P_DRAW | cur), "range %u: draw packet of %u", s, cur);
				i++;
				CHECK(ran < c->ndraws && c->order[ran] == cur, "draw %u ran as number %u, encoded %u", cur, ran,
				    ran < c->ndraws ? c->order[ran] : 0);
				ran++;
				prev_draw = cur;
				in_draw = 1;
				if (i < n && w[i] == P_FINI) {
					for (uint32_t kk = 0; kk < FINI; kk++, i++) {
						CHECK(i < n && w[i] == (P_FINI | kk), "range %u: fini of %u word %u", s, cur, kk);
					}
					in_draw = 0;
				}
			} else if (OP(v) == P_M5) {
				CHECK(in_draw == 0, "M5 sequence inside a draw");
				i += M5_DW - 1;
				CHECK(i < n && w[i] == (P_M5E | ID(v)), "range %u: M5 sequence %u", s, ID(v));
				i++;
			} else {
				CHECK(0, "range %u: word %u = %08x is no packet", s, i, v);
				break;
			}
		}
		CHECK(in_draw == 0, "range %u ends inside a draw (no fini)", s);
	}
	CHECK(expect_pos == pos(c), "segments end at %u, stream at %u", expect_pos, pos(c));
	CHECK(ran == c->ndraws, "%u of %u draws ran", ran, c->ndraws);
	/* -commitAndWaitUntilSubmitted: every written target imported and listed, or no early return */
	int early = om_submit_return_early(api, nsub, api >= 3 ? nsub : 0, 0, c->tg, c->ntg);
	int copied_w = 0;
	for (uint32_t i = 0; i < c->ntg; i++) {
		copied_w |= c->tg[i].surf && c->tg[i].written && !c->tg[i].import;
	}
	CHECK(early == (api >= 3 && !copied_w), "early return %d (api %u, copied written %d)", early, api, copied_w);
	uint32_t ntex = 0;
	for (uint32_t i = 0; i < c->ntg; i++) {
		ntex += c->tgr[i] >= g_tex && c->tgr[i] < g_tex + NTEX;     /* distinct textures, not views */
	}
	fs->draws = c->ndraws;
	fs->textures = ntex;
	fs->chunks = c->nch + 1;
	fs->gpu_segs = nsub;
	fs->steps = c->nsteps;
	fs->dwords = pos(c);
}

static void
config(const char *name, uint32_t first, uint32_t next, int frames, uint32_t ndraws, uint32_t ntex)
{
	g_first_cap = first;
	g_next_cap = next;
	g_hint = 0;
	uint64_t chunks = 0, segs = 0, segs_ref = 0, dw = 0, dw_ref = 0, tex = 0, draws = 0;
	uint32_t maxchunks = 0, failed = 0;
	int bad0 = g_bad;
	for (int f = 0; f < frames; f++) {
		uint64_t seed = 0x9e3779b97f4a7c15ull * (uint64_t)(f + 1) ^ (uint64_t)ndraws;
		struct frame_stats fs, ref;
		/* the reference: one unbounded stream (what the frame costs without chunks) */
		uint32_t h = g_hint, fc = g_first_cap;
		g_first_cap = ndraws * 1200u + 64u * DRAW_MAXDW;
		g_hint = 0;
		struct cb *r = calloc(1, sizeof(*r));
		int ok_ref = record(r, seed, ndraws, ntex);
		run(r, &ref, 3);
		cb_free(r);
		free(r);
		g_first_cap = fc;
		g_hint = h;
		struct cb *c = calloc(1, sizeof(*c));
		int ok = record(c, seed, ndraws, ntex);
		CHECK(ok && ok_ref, "%s: frame %d: a draw failed (%u draws recorded)", name, f, c->ndraws);
		failed += !ok;
		run(c, &fs, f & 1 ? 3 : 2);
		if (pos(c) > IB_MAX_DW) {
			g_hint = 8;     /* cb_stream_put: the next command buffers start big */
		}
		cb_free(c);
		free(c);
		chunks += fs.chunks;
		maxchunks = fs.chunks > maxchunks ? fs.chunks : maxchunks;
		segs += fs.gpu_segs;
		segs_ref += ref.gpu_segs;
		dw += fs.dwords;
		dw_ref += ref.dwords;
		tex += fs.textures;
		draws += fs.draws;
	}
	printf("cs-host: %s: %d frames, %.0f draws and %.0f imported textures per frame: chunks %.2f per frame (max %u), "
	       "GPU ranges %.2f per frame (%.2f unchunked: +%.2f submits), %.1f KB per frame (+%.2f%% for passes broken at "
	       "chunk ends), %u failed: %s\n", name, frames, (double)draws / frames, (double)tex / frames,
	       (double)chunks / frames, maxchunks, (double)segs / frames, (double)segs_ref / frames,
	       (double)(segs - segs_ref) / frames, (double)dw * 4 / 1024 / frames,
	       dw_ref ? 100.0 * (double)(dw - dw_ref) / (double)dw_ref : 0.0, failed, g_bad > bad0 ? "FAIL" : "ok");
}

int
main(int argc, char **argv)
{
	int frames = argc > 1 ? atoi(argv[1]) : 200;
	pools();
	/* busy screens on boot 115 (75 draws of ~650 dwords overflowed 192 KB), then far beyond */
	config("driver sizes, 80-draw frames", IB_MAX_DW, IB_BIG_DW, frames, 80, 60);
	config("driver sizes, 500-draw frames", IB_MAX_DW, IB_BIG_DW, frames, 520, NTEX);
	config("driver sizes, 1500-draw frames", IB_MAX_DW, IB_BIG_DW, frames / 4 + 1, 1500, NTEX);
	config("100 KB chunks, 600-draw frames", 25600, 25600, frames, 600, NTEX);
	/* more than CB_MAXCHUNKS chunks: the command buffer fails cleanly (a draw fails), nothing breaks */
	g_first_cap = g_next_cap = 25600;
	g_hint = 0;
	struct cb *c = calloc(1, sizeof(*c));
	int bad_before = g_bad;
	int ok = record(c, 77, 9000, NTEX);
	CHECK(!ok && c->nch == CB_MAXCHUNKS - 1, "9000 draws in 100 KB chunks: ok %d with %u chunks", ok, c->nch + 1);
	cb_free(c);
	free(c);
	printf("cs-host: more than %u chunks: the command buffer fails cleanly: %s\n", CB_MAXCHUNKS,
	    g_bad > bad_before ? "FAIL" : "ok");
	return g_bad ? 1 : 0;
}
