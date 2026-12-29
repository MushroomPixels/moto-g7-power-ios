/*
 * GPU-side render pass timing (on by default: the frames / frames2 lines'
 * real GPU execution time; OCEANMETAL_GPU_TIME=0 turns it off, and the
 * command streams are then unchanged). GPU blits (blit.c) are timed as passes. docs/metal-ca-gpu-cost.md section 2.
 *
 * The frame line's "GPU" time is host time from the first submit to
 * retirement: it includes the submit ioctl's IOSurface cache maintenance, the
 * fence interrupt and the completion thread's post-GPU invalidate (about
 * 3 ms per 720x1520 target). With this switch every render pass gets two
 * CP_EVENT_WRITE RB_DONE_TS | TIMESTAMP packets (as Mesa's fd5 time-elapsed
 * query, fd5_query.c timestamp_resume / time_elapsed_pause): one before the
 * pass's first packet (the RB is done with everything before it) and one
 * after its last draw (the RB is done with the pass). Each writes the GPU's
 * 19.2 MHz always-on counter (64 bits) into a slot of a write-combined
 * (uncached) GPU buffer, so the CPU reads it after retirement without cache
 * maintenance. The sum over a command buffer's passes is its GPU execution
 * time; with it the pass count and the pixels of their targets.
 *
 * The frame line then ends in "; GPU exec avg A max M ms, passes/frame P
 * (target Mpx/frame X)"; -[MTLCommandBuffer oceanGPUExecTime] returns the
 * seconds (0 when unknown) and -[MTLDevice oceanSetGPUTime:] switches it, for
 * mtl-probe's timing cases.
 *
 * SPDX-License-Identifier: MIT
 */
#include "om_obj.h"
#include "m8.h"

#define GT_SLOTS        2048u   /* 16 bytes each: start, end */
#define GT_EVENT_RB_DONE_TS 0x16u
#define GT_TIMESTAMP    (1u << 30)
#define GT_CP_EVENT_WRITE 0x46u

static os_unfair_lock g_gt_lock;
static int g_gt_on = -1;        /* -1: OCEANMETAL_GPU_TIME not read yet */
static uint32_t g_gt_gen, g_gt_next;
static uint64_t g_gt_ga;
static volatile uint64_t *g_gt_cpu;

int
om_gt_enabled(void)
{
	if (g_gt_on < 0) {
		const char *e = getenv("OCEANMETAL_GPU_TIME");
		g_gt_on = !(e && e[0] == '0');  /* on unless OCEANMETAL_GPU_TIME=0 (the frames2 line's GPU exec) */
	}
	return g_gt_on;
}

/* the slot buffer for the current /dev/oceangpu open; 0 if there is none */
static int
gt_buffer(void)
{
	if (g_gt_cpu && g_gt_gen == g_gpu_gen) {
		return 1;
	}
	g_gt_cpu = NULL;        /* an old open's memory went with it */
	uint32_t h = 0;
	uint64_t ga = 0;
	void *p = NULL;
	os_unfair_lock_lock(&g_gpu_lock);
	if (gpu_alloc(GT_SLOTS * 16u, &h, &ga)) {
		p = gpu_map(h, 0);
		if (p == NULL) {
			gpu_free(h);
		}
	}
	os_unfair_lock_unlock(&g_gpu_lock);
	if (p == NULL) {
		g_gt_on = 0;
		om_log("OCEANMETAL_GPU_TIME: no mapped GPU buffer for the timestamps: off", NULL);
		return 0;
	}
	g_gt_ga = ga;
	g_gt_gen = g_gpu_gen;
	g_gt_cpu = p;
	return 1;
}

static int
gt_put(struct om_cb *c, uint64_t ga)
{
	/* fd5_query.c: OUT_PKT7(CP_EVENT_WRITE, 4), event | TIMESTAMP, address, 0 */
	uint32_t dw[5] = { ogpu_pkt7(GT_CP_EVENT_WRITE, 4), GT_EVENT_RB_DONE_TS | GT_TIMESTAMP, (uint32_t)ga,
		(uint32_t)(ga >> 32), 0 };
	if (!cb_stream_room(c, 5)) {    /* a new stream chunk when this one is full */
		return 0;
	}
	om_memcpy(c->dw + c->s.n, dw, sizeof(dw));
	c->s.n += 5;
	return 1;
}

void
om_gt_pass_begin(struct om_cb *c, uint32_t w, uint32_t h)
{
	if (!om_gt_enabled() || c->gt_open || c->ngt >= OM_GT_PASSES) {
		c->gt_lost |= c->ngt >= OM_GT_PASSES;
		return;
	}
	os_unfair_lock_lock(&g_gt_lock);
	int ok = gt_buffer();
	uint32_t s = g_gt_next++ % GT_SLOTS;
	os_unfair_lock_unlock(&g_gt_lock);
	if (!ok) {
		return;
	}
	g_gt_cpu[2 * s] = 0;
	g_gt_cpu[2 * s + 1] = 0;
	if (!gt_put(c, g_gt_ga + 16ull * s)) {
		c->gt_lost = 1;
		return;
	}
	c->gt_pass[c->ngt] = (struct om_gt_pass){ NULL, 0, (uint16_t)(w > 0xffffu ? 0xffffu : w),
		(uint16_t)(h > 0xffffu ? 0xffffu : h), 0, 0, 0, 0, 0, 0, 0, 0, 0 };
	c->gt_slot[c->ngt++] = (uint16_t)s;
	c->gt_gen = g_gt_gen;
	c->gt_px += (uint64_t)w * h;
	c->gt_open = 1;
}

void
om_gt_pass_end(struct om_cb *c)
{
	if (!c->gt_open) {
		return;
	}
	c->gt_open = 0;
	if (!gt_put(c, g_gt_ga + 16ull * c->gt_slot[c->ngt - 1] + 8)) {
		c->gt_lost = 1;
	}
}

/* objects.c: the open pass's loadAction and whether its target is an IOSurface, and that it runs
 * in GMEM in BINS bins (gmem.c) */
void
om_gt_pass_load(struct om_cb *c, uint32_t load, int surf)
{
	if (c->gt_open && c->ngt) {
		c->gt_pass[c->ngt - 1].load = (uint8_t)(load < 3 ? load : 3);
		c->gt_pass[c->ngt - 1].surf = surf != 0;
	}
}

void
om_gt_pass_gmem(struct om_cb *c, uint32_t bins)
{
	if (c->gt_open && c->ngt) {
		c->gt_pass[c->ngt - 1].gm_bins = (uint16_t)(bins < 0xffffu ? bins : 0xffffu);
	}
}

/* render.c, after each M8 draw: the open pass's draw count and its longest fragment shader
 * (the generic fallback counts as "generic": 21k instructions, the slowest there is) */
static const char g_generic[] = "generic";

void
om_gt_draw(id cb, const char *fs, uint32_t fs_instrs, int fallback)
{
	struct om_cb *c = om_gt_enabled() && cb ? ST(cb, K_CB) : NULL;
	if (c == NULL || !c->gt_open || c->ngt == 0) {
		return;
	}
	struct om_gt_pass *p = &c->gt_pass[c->ngt - 1];
	p->draws += p->draws < 0xffffu;
	if (fallback) {
		p->fallback += p->fallback < 0xffffu;
		fs = g_generic;
	}
	if (fs && (p->fs == NULL || (p->fs != g_generic && (fallback || fs_instrs > p->fs_instrs)))) {
		p->fs = fs;
		p->fs_instrs = fs_instrs;
	}
}

static void put_gms(struct line *l, uint64_t ticks);

void
om_gt_draw_mem(id cb, uint32_t tex_kb, int blend, uint32_t tiled, uint32_t aniso)
{
	struct om_cb *c = om_gt_enabled() && cb ? ST(cb, K_CB) : NULL;
	if (c == NULL || !c->gt_open || c->ngt == 0) {
		return;
	}
	struct om_gt_pass *p = &c->gt_pass[c->ngt - 1];
	p->tex_kb = p->tex_kb + tex_kb < p->tex_kb ? ~0u : p->tex_kb + tex_kb;
	p->blend += blend != 0;
	p->tiled += tiled != 0;
	p->aniso += aniso != 0;
}

/*
 * OCEANMETAL_PASSLOG=K (0 or unset: off): every K-th timed command buffer, a line (and continuation
 * lines, "frame passes (cont.):") with each of its passes in order (docs/60fps-plan.md section 8, where a frame's GPU time goes):
 *   frame passes: N, exec X ms, span Y ms: T ms WxH LS D (B bl, K KB[, N tl][, A an]) fs(instrs); ...
 * (N tl: draws that sampled a TILE5_3 copy, tiled.c; A an: draws with an anisotropic sampler)
 * span is first start to last end (exec plus the gaps between passes: barriers, blits not timed,
 * CPU steps, the publish); "tex" sums each draw's fragment textures (level 0) as a bandwidth hint.
 */
static uint32_t
passlog_every(void)
{
	static uint32_t v = ~0u;
	uint32_t o = __atomic_load_n(&v, __ATOMIC_RELAXED);
	if (o == ~0u) {
		const char *e = getenv("OCEANMETAL_PASSLOG");
		o = 0;
		for (; e && *e >= '0' && *e <= '9' && o < 1000000u; e++) {
			o = o * 10u + (uint32_t)(*e - '0');
		}
		__atomic_store_n(&v, o, __ATOMIC_RELAXED);
	}
	return o;
}

static void
passlog(const struct om_cb *c, uint64_t sum)
{
	static uint32_t n;
	uint32_t k = passlog_every();
	if (k == 0 || __atomic_fetch_add(&n, 1, __ATOMIC_RELAXED) % k != 0) {
		return;
	}
	uint64_t first = ~0ull, last = 0;
	for (uint32_t i = 0; i < c->ngt; i++) {
		uint64_t a = g_gt_cpu[2 * c->gt_slot[i]], b = g_gt_cpu[2 * c->gt_slot[i] + 1];
		first = a < first ? a : first;
		last = b > last ? b : last;
	}
	struct line l;
	line_begin(&l);
	put_s(&l, "frame passes: ");
	put_u(&l, c->ngt);
	put_s(&l, ", exec ");
	put_gms(&l, sum);
	put_s(&l, " ms, span ");
	put_gms(&l, last > first ? last - first : 0);
	put_s(&l, " ms:");
	for (uint32_t i = 0; i < c->ngt; i++) {
		const struct om_gt_pass *p = &c->gt_pass[i];
		if (l.n > sizeof(l.b) - 140) {  /* continued on the next line */
			line_emit(&l);
			line_begin(&l);
			put_s(&l, "frame passes (cont.):");
			put_s(&l, " ");
		} else {
			put_s(&l, i ? "; " : " ");
		}
		put_gms(&l, g_gt_cpu[2 * c->gt_slot[i] + 1] - g_gt_cpu[2 * c->gt_slot[i]]);
		put_s(&l, " ");
		if (p->w == 0) {
			put_s(&l, "blit");
			continue;
		}
		put_u(&l, p->w);
		put_s(&l, "x");
		put_u(&l, p->h);
		put_s(&l, p->load == 2 ? " C" : p->load == 1 ? " L" : " D");
		put_s(&l, p->surf ? "S " : "T ");
		put_u(&l, p->draws);
		put_s(&l, " (");
		put_u(&l, p->blend);
		put_s(&l, " bl, ");
		put_u(&l, p->tex_kb);
		put_s(&l, " KB");
		if (p->tiled) {         /* draws that sampled a TILE5_3 copy (tiled.c) */
			put_s(&l, ", ");
			put_u(&l, p->tiled);
			put_s(&l, " tl");
		}
		if (p->aniso) {         /* draws with an anisotropic sampler (render.c aniso_cap) */
			put_s(&l, ", ");
			put_u(&l, p->aniso);
			put_s(&l, " an");
		}
		put_s(&l, ") ");
		if (p->gm_bins) {
			put_s(&l, "gmem");
			put_u(&l, p->gm_bins);
			put_s(&l, " ");
		}
		put_s(&l, p->fs ? p->fs : "clear");
		if (p->fs) {
			put_s(&l, "(");
			put_u(&l, p->fs_instrs);
			put_s(&l, ")");
		}
	}
	line_emit(&l);
}

/*
 * The "GPU passes" line: one per frame-line window (cmdbuf.c fl_emit calls om_gt_window_emit
 * after the frame line), from the timed command buffers that retired in it:
 *   GPU passes: N timed, X ms/frame; fallback passes F ms/frame (K); GMEM passes M ms/frame (J);
 *   passes of 512x512 and up: load a, clear b, dontcare c; by FS: name A, name B, ... (ms/frame);
 *   slowest: T ms WxH D draws LS [gmemB] [G fallback] name(instructions), ...
 * L is the pass's loadAction (C clear, L load, D dontcare), S its target (S an IOSurface: a swap
 * surface; T an offscreen texture), gmemB: it ran in GMEM in B bins (objects.c, gmem.c).
 * "by FS" sorts each pass by its longest fragment shader (a pass of blur steps is its blur
 * shader, a layer pass is fixed_frag_lph_cph, "generic" when it had a fallback draw, "clear"
 * when it only cleared) and adds up the passes' GPU time per name: where the GPU time goes.
 */
#define GW_CATS 12u
#define GW_SLOW 3u
static os_unfair_lock g_gw_lock;
static struct {
	uint64_t frames, ticks, fb_ticks, fb_passes, other, gm_ticks, gm_passes, load[4];
	struct { const char *fs; uint64_t ticks; uint32_t passes; } cat[GW_CATS];
	uint32_t ncat;
	struct { uint64_t ticks; struct om_gt_pass p; } slow[GW_SLOW];
} g_gw;

/* lock held: pass P took T ticks */
static void
gw_pass(const struct om_gt_pass *p, uint64_t t)
{
	const char *fs = p->fs ? p->fs : "clear";
	g_gw.ticks += t;
	if (p->fallback) {
		g_gw.fb_ticks += t;
		g_gw.fb_passes++;
	}
	if (p->gm_bins) {
		g_gw.gm_ticks += t;
		g_gw.gm_passes++;
	}
	if (p->w >= 512 && p->h >= 512) {
		g_gw.load[p->load & 3]++;       /* the large passes' loadActions */
	}
	uint32_t i = 0;
	while (i < g_gw.ncat && g_gw.cat[i].fs != fs && !om_streq(g_gw.cat[i].fs, fs)) {
		i++;
	}
	if (i == g_gw.ncat && g_gw.ncat < GW_CATS) {
		g_gw.cat[g_gw.ncat++] = (__typeof__(g_gw.cat[0])){ fs, 0, 0 };
	}
	if (i < g_gw.ncat) {
		g_gw.cat[i].ticks += t;
		g_gw.cat[i].passes++;
	} else {
		g_gw.other += t;
	}
	for (uint32_t k = 0; k < GW_SLOW; k++) {
		if (t > g_gw.slow[k].ticks) {
			for (uint32_t m = GW_SLOW - 1; m > k; m--) {
				g_gw.slow[m] = g_gw.slow[m - 1];
			}
			g_gw.slow[k].ticks = t;
			g_gw.slow[k].p = *p;
			break;
		}
	}
}

/* 19.2 MHz ticks as milliseconds with two decimals */
static void
put_gms(struct line *l, uint64_t ticks)
{
	uint64_t us = (ticks * 10u + 96u) / 192u;
	char b[4] = { '.', (char)('0' + us % 1000 / 100), (char)('0' + us % 100 / 10), 0 };
	put_u(l, us / 1000);
	put_s(l, b);
}

void
om_gt_window_emit(void)
{
	if (!om_gt_enabled()) {
		return;
	}
	os_unfair_lock_lock(&g_gw_lock);
	uint64_t n = g_gw.frames;
	if (n) {
		struct line l;
		line_begin(&l);
		put_s(&l, "GPU passes: ");
		put_u(&l, n);
		put_s(&l, " timed, ");
		put_gms(&l, g_gw.ticks / n);
		put_s(&l, " ms/frame; fallback passes ");
		put_gms(&l, g_gw.fb_ticks / n);
		put_s(&l, " ms/frame (");
		put_u(&l, g_gw.fb_passes);
		put_s(&l, "); GMEM passes ");
		put_gms(&l, g_gw.gm_ticks / n);
		put_s(&l, " ms/frame (");
		put_u(&l, g_gw.gm_passes);
		put_s(&l, "); passes of 512x512 and up: load ");
		put_u(&l, g_gw.load[1]);
		put_s(&l, ", clear ");
		put_u(&l, g_gw.load[2]);
		put_s(&l, ", dontcare ");
		put_u(&l, g_gw.load[0]);
		put_s(&l, "; by FS (ms/frame):");
		uint8_t done[GW_CATS] = { 0 };
		for (uint32_t k = 0; k < 6 && k < g_gw.ncat; k++) {   /* the 6 largest */
			uint32_t b = GW_CATS;
			for (uint32_t i = 0; i < g_gw.ncat; i++) {
				if (!done[i] && (b == GW_CATS || g_gw.cat[i].ticks > g_gw.cat[b].ticks)) {
					b = i;
				}
			}
			done[b] = 1;
			put_s(&l, k ? ", " : " ");
			put_s(&l, g_gw.cat[b].fs);
			put_s(&l, " ");
			put_gms(&l, g_gw.cat[b].ticks / n);
		}
		put_s(&l, "; slowest:");
		for (uint32_t k = 0; k < GW_SLOW && g_gw.slow[k].ticks; k++) {
			const struct om_gt_pass *p = &g_gw.slow[k].p;
			put_s(&l, k ? ", " : " ");
			put_gms(&l, g_gw.slow[k].ticks);
			put_s(&l, " ms ");
			put_u(&l, p->w);
			put_s(&l, "x");
			put_u(&l, p->h);
			put_s(&l, " ");
			put_u(&l, p->draws);
			put_s(&l, " draws ");
			put_s(&l, p->load == 2 ? "C" : p->load == 1 ? "L" : "D");     /* loadAction */
			put_s(&l, p->surf ? "S " : "T ");       /* IOSurface (swap surface) / offscreen texture */
			if (p->gm_bins) {
				put_s(&l, "gmem");
				put_u(&l, p->gm_bins);
				put_s(&l, " ");
			}
			if (p->fallback) {
				put_u(&l, p->fallback);
				put_s(&l, " fallback ");
			}
			put_s(&l, p->fs ? p->fs : "clear");
			if (p->fs) {
				put_s(&l, "(");
				put_u(&l, p->fs_instrs);
				put_s(&l, ")");
			}
		}
		line_emit(&l);
	}
	om_memset(&g_gw, 0, sizeof(g_gw));
	os_unfair_lock_unlock(&g_gw_lock);
}

/* at retirement: c->gt_exec = the sum of the passes' GPU ticks (19.2 MHz), 0 if any is missing */
void
om_gt_finish(struct om_cb *c, int ok)
{
	uint64_t sum = 0;
	int good = ok && c->ngt && !c->gt_lost && c->gt_gen == g_gt_gen && g_gt_cpu;
	for (uint32_t i = 0; good && i < c->ngt; i++) {
		uint64_t a = g_gt_cpu[2 * c->gt_slot[i]], b = g_gt_cpu[2 * c->gt_slot[i] + 1];
		if (a == 0 || b < a || b - a > 19200000ull) {
			good = 0;       /* not written (a pass without its end), or nonsense (> 1 s) */
		}
		sum += b - a;
	}
	c->gt_exec = good ? sum : 0;
	c->gt_first = c->gt_last = 0;
	for (uint32_t i = 0; good && i < c->ngt; i++) {         /* cmdbuf.c frames4: where the frame sat on the GPU */
		uint64_t a = g_gt_cpu[2 * c->gt_slot[i]], b = g_gt_cpu[2 * c->gt_slot[i] + 1];
		c->gt_first = i == 0 || a < c->gt_first ? a : c->gt_first;
		c->gt_last = b > c->gt_last ? b : c->gt_last;
	}
	if (good) {
		os_unfair_lock_lock(&g_gw_lock);
		g_gw.frames++;
		for (uint32_t i = 0; i < c->ngt; i++) {
			gw_pass(&c->gt_pass[i], g_gt_cpu[2 * c->gt_slot[i] + 1] - g_gt_cpu[2 * c->gt_slot[i]]);
		}
		os_unfair_lock_unlock(&g_gw_lock);
		passlog(c, sum);
	}
}

static double
cb_oceanGPUExecTime(id self, SEL _cmd)
{
	NOTE(self, _cmd);
	struct om_cb *c = ST(self, K_CB);
	return c ? (double)c->gt_exec / 19.2e6 : 0.0;
}

/* -[device oceanSetGPUTime:YES/NO]: mtl-probe's timing cases switch it for their own passes */
static void
dev_oceanSetGPUTime(id self, SEL _cmd, BOOL on)
{
	NOTE(self, _cmd);
	g_gt_on = on ? 1 : 0;
}

int
om_gt_init(Class cb, Class dev)
{
	return om_add(cb, "oceanGPUExecTime", (void *)cb_oceanGPUExecTime, "d16@0:8") &
	       om_add(dev, "oceanSetGPUTime:", (void *)dev_oceanSetGPUTime, "v20@0:8B16");
}
