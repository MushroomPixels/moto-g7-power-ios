/*
 * TILE5_3 copies of large static textures for fragment sampling (om_tl.h has the why and
 * the ordering rules; docs/60fps-plan.md section 9).
 *
 *   OCEANMETAL_TILED=1        on (default off: the A5xx tiled texture path never ran on
 *                             this GPU; mtl-probe's TILED case checks it)
 *   OCEANMETAL_TILED_MIN=N    texels a texture needs (default 262144, 512 x 512)
 *   OCEANMETAL_TILED_AFTER=K  command buffers in a row that sample it unchanged before
 *                             the copy is made (default 3)
 *   OCEANMETAL_TILED_MB=M     memory for the copies (default 64)
 *   -[MTLDevice oceanSetTiled:] 1 on / 0 off / -1 the environment's, at run time;
 *   -oceanTiledCounters:count: (mtl-probe-tiled.c)
 *
 * Which textures: a root texture (not a view, not over a buffer, not an IOSurface: those
 * other processes or the CPU write unannounced, not newTextureWithBytesNoCopy:) of the
 * driver's own memory, 2D, BGRA8 / RGBA8 (sRGB too), R8 / A8 or RG8, of at least
 * OCEANMETAL_TILED_MIN texels: CoreAnimation's wallpaper / poster images (1271x1823,
 * 1326x1326, 1326x1160 BGRA8 and their L008 masks), uploaded once by replaceRegion:.
 *
 * The flow: render.c's texture_view asks om_tl_sample for every bound fragment texture;
 * an eligible one counts sampling command buffers (om_tl_draw) and is queued; the next
 * render pass start of any command buffer (objects.c enc_begin_ex, before the pass's
 * first packet) allocates the copy (a texture object of our own, om_tl_layout's pitch and
 * rows) and emits the 2D-engine copy (blit.c om_blit_tile) with the source listed as read
 * and the copy as written; commit settles it (om_tl_cb_end), a failed command buffer
 * throws it away (cb_finish). Writers (cmdbuf.c cb_use, CPU steps, replaceRegion:) count
 * into the texture's om_tl. The copy lives until the texture is released.
 *
 * SPDX-License-Identifier: MIT
 */
#include "om_obj.h"
#include "ocean_a5xx_emit.h"

uint64_t om_gpu_scratch(void);

static os_unfair_lock g_tl_lock;
static int g_tl_mode = -1;      /* -1 not read yet */
static int g_tl_ever;           /* it was on at some point: writes are counted from then on (a copy made
				 * before -oceanSetTiled:NO must not survive writes made while off) */
static uint32_t g_tl_min = 512u * 512u, g_tl_after = 3;
static uint64_t g_tl_cap = 64ull << 20, g_tl_bytes;
static uint64_t g_tl_cbid;
static uint32_t g_tl_nlog;

/* counters (-oceanTiledCounters:count:): copies made (committed), their KB, draws that sampled a
 * copy, queued, dropped because the texture changed before its build, allocation failures, blits
 * that could not be emitted, refused for the budget, thrown away by a failed command buffer, CPU
 * writes (replaceRegion:) to a texture whose copy a not yet committed command buffer's draws
 * sample (those draws show the old content: the one ordering om_tl.h cannot cover; logged; also
 * a refresh that could not be emitted), refreshes appended by a writer's commit (om_tl_refreshed);
 * then the copies' bytes */
enum { TLC_BUILT, TLC_KB, TLC_DRAWS, TLC_QUEUED, TLC_CHANGED, TLC_NOMEM, TLC_NOEMIT, TLC_BUDGET, TLC_GPUFAIL, TLC_LATE,
	TLC_REFRESH, TLC_N };
static uint64_t g_tl_ctr[TLC_N];

#define TLQ 16
static id g_tlq[TLQ];
static uint32_t g_ntlq;

static uint64_t
env_u(const char *name, uint64_t def, uint64_t max)
{
	const char *e = getenv(name);
	if (e == NULL || *e < '0' || *e > '9') {
		return def;
	}
	uint64_t v = 0;
	for (; *e >= '0' && *e <= '9' && v <= max; e++) {
		v = v * 10u + (uint64_t)(*e - '0');
	}
	return v > max ? max : v;
}

static int
tl_on(void)
{
	int m = __atomic_load_n(&g_tl_mode, __ATOMIC_RELAXED);
	if (m < 0) {
		const char *e = getenv("OCEANMETAL_TILED");
		m = e && e[0] == '1' && e[1] == 0;
		g_tl_min = (uint32_t)env_u("OCEANMETAL_TILED_MIN", g_tl_min, 1u << 28);
		g_tl_after = (uint32_t)env_u("OCEANMETAL_TILED_AFTER", g_tl_after, 1000);
		g_tl_cap = env_u("OCEANMETAL_TILED_MB", 64, 1024) << 20;
		if (g_tl_after == 0) {
			g_tl_after = 1;
		}
		__atomic_store_n(&g_tl_mode, m, __ATOMIC_RELAXED);
		if (m) {
			__atomic_store_n(&g_tl_ever, 1, __ATOMIC_RELAXED);
			logf2("OCEANMETAL_TILED=1: large static textures are sampled from a TILE5_3 copy (om_tl.h); texels at least",
			    " ", g_tl_min, ", after command buffers ", g_tl_after);
		}
	}
	return m == 1;
}

/* writes are counted */
static int
tl_counting(void)
{
	(void)tl_on();
	return __atomic_load_n(&g_tl_ever, __ATOMIC_RELAXED);
}

static int
tl_format(uint64_t f)
{
	return f == MTL_PF_BGRA8UNORM || f == MTL_PF_BGRA8UNORM_SRGB || f == MTL_PF_RGBA8UNORM ||
	       f == MTL_PF_RGBA8UNORM_SRGB || f == MTL_PF_R8UNORM || f == MTL_PF_A8UNORM || f == MTL_PF_RG8UNORM;
}

/* the texture's properties allow a copy (they never change) */
static int
tl_eligible(const struct om_res *r)
{
	uint32_t bpp = om_bpp(r);
	return r->is_tex && r->base == NULL && r->surf == NULL && r->nocopy_ptr == NULL && !r->tl_shadow && r->mapped &&
	       r->h && !r->gpitch && r->type == MTL_TEX_2D && (r->layers ? r->layers : 1) == 1 && tl_format(r->fmt) &&
	       (bpp == 1 || bpp == 2 || bpp == 4) && r->w >= 64 && r->ht >= 32 && r->w < 16384 && r->ht < 16384 &&
	       (uint64_t)r->w * r->ht >= g_tl_min && r->pitch == r->level_pitch[0] && r->level_off[0] == 0;
}

/* R (a root) takes part: its om_tl is kept up to date */
static int
tl_tracked(struct om_res *r)
{
	if (r == NULL || r->tl.elig == 2) {
		return 0;
	}
	if (r->tl.elig == 0) {
		r->tl.elig = tl_eligible(r) ? 1 : 2;    /* idempotent: a race writes the same value */
	}
	return r->tl.elig == 1;
}

void
om_tl_cb_write(struct om_cb *c, uint32_t i, struct om_res *r)
{
	r = om_root(r);
	if (i >= CB_MAXTARGETS || c->target_tl[i] || !tl_counting() || !tl_tracked(r)) {
		return;
	}
	os_unfair_lock_lock(&g_tl_lock);
	om_tl_write_begin(&r->tl);
	c->target_tl[i] = 1;
	c->ntl_w++;
	os_unfair_lock_unlock(&g_tl_lock);
}

void
om_tl_cb_end(struct om_cb *c, int ok)
{
	if (c->tl_ended) {
		return;
	}
	c->tl_ended = 1;
	if (c->ntl_w == 0 && c->ntl_bld == 0 && c->ntl_use == 0) {
		return;
	}
	c->ntl_w = 0;
	/* writers whose texture's copy draws of other open command buffers sampled: those draws run
	 * after this command buffer's GPU work, so the copy is refreshed at the end of its stream
	 * (om_tl.h om_tl_refreshed) */
	struct { id obj; struct om_res *r; } ref[8];
	uint32_t nref = 0;
	os_unfair_lock_lock(&g_tl_lock);
	for (uint32_t i = 0; i < c->ntl_use; i++) {
		c->tl_use[i]->tl_open--;
	}
	c->ntl_use = 0;
	for (uint32_t i = 0; i < c->ntl_bld; i++) {
		struct om_res *r = c->tl_bld[i];
		om_tl_build_done(&r->tl, c->tl_id, ok);
		if (r->tl.state == OM_TL_VALID) {
			g_tl_ctr[TLC_BUILT]++;
			g_tl_ctr[TLC_KB] += r->tl_res ? r->tl_res->len >> 10 : 0;
		}
	}
	for (uint32_t i = 0; i < c->ntargets; i++) {
		if (c->target_tl[i]) {
			c->target_tl[i] = 0;
			struct om_res *r = om_root(c->targets[i]);
			om_tl_write_end(&r->tl);
			if (ok && r->tl_open && r->tl_obj && nref < 8) {
				ref[nref].obj = c->target_objs[i];
				ref[nref++].r = r;
			}
		}
	}
	for (struct om_step *st = ok ? c->steps : NULL; st; st = st->next) {
		struct om_res *r = st->tl_dst ? om_root(ST(st->obj[1], K_TEX)) : NULL;
		if (r && r->tl_open && r->tl_obj && nref < 8) {
			ref[nref].obj = st->obj[1];
			ref[nref++].r = r;
		}
	}
	if (!ok) {
		c->ntl_bld = 0;
	}
	os_unfair_lock_unlock(&g_tl_lock);
	for (uint32_t i = 0; i < nref; i++) {
		struct om_res *r = ref[i].r, *s = r->tl_res;
		int done = s && s->h && s->gen == g_gpu_gen && res_gpu(r) && r->ga && cb_hold(c, ref[i].obj, r) &&
		    cb_use(c, r->tl_obj, s, 1) &&
		    om_blit_tile(c, om_bpp(r), r->ga, r->pitch, s->ga, s->pitch, s->level_rows[0], r->w, r->ht);
		os_unfair_lock_lock(&g_tl_lock);
		if (done) {
			om_tl_refreshed(&r->tl);
			g_tl_ctr[TLC_REFRESH]++;
		} else {
			g_tl_ctr[TLC_LATE]++;   /* those draws show the old content */
		}
		os_unfair_lock_unlock(&g_tl_lock);
	}
}

void
om_tl_cb_failed(struct om_cb *c)
{
	if (c->ntl_bld == 0) {
		return;
	}
	os_unfair_lock_lock(&g_tl_lock);
	for (uint32_t i = 0; i < c->ntl_bld; i++) {
		struct om_res *r = c->tl_bld[i];
		if (r->tl.state == OM_TL_VALID || (r->tl.state == OM_TL_BUILDING && r->tl.bcb == c->tl_id)) {
			om_tl_drop(&r->tl);
			g_tl_ctr[TLC_GPUFAIL]++;
		}
	}
	c->ntl_bld = 0;
	os_unfair_lock_unlock(&g_tl_lock);
}

void
om_tl_step_begin(struct om_cb *c, struct om_step *st)
{
	struct om_res *r = om_root(ST(st->obj[1], K_TEX));
	if (st->tl_dst || !tl_counting() || !tl_tracked(r)) {
		return;
	}
	os_unfair_lock_lock(&g_tl_lock);
	om_tl_write_begin(&r->tl);
	st->tl_dst = 1;
	c->ntl_w++;             /* om_tl_cb_end looks at its steps */
	os_unfair_lock_unlock(&g_tl_lock);
}

void
om_tl_step_end(struct om_step *st)
{
	if (!st->tl_dst) {
		return;
	}
	struct om_res *r = om_root(ST(st->obj[1], K_TEX));
	os_unfair_lock_lock(&g_tl_lock);
	st->tl_dst = 0;
	if (r) {
		om_tl_write_end(&r->tl);
	}
	os_unfair_lock_unlock(&g_tl_lock);
}

void
om_tl_cpu_wrote(struct om_res *r)
{
	r = om_root(r);
	if (r == NULL || r->tl.elig != 1) {     /* never sampled or written by the GPU yet: nothing to keep */
		return;
	}
	os_unfair_lock_lock(&g_tl_lock);
	om_tl_write(&r->tl);
	int late = r->tl_open != 0;
	if (late) {
		g_tl_ctr[TLC_LATE]++;
	}
	os_unfair_lock_unlock(&g_tl_lock);
	static uint32_t nlate;
	if (late && __atomic_fetch_add(&nlate, 1, __ATOMIC_RELAXED) < 4) {
		logf2("OCEANMETAL_TILED: replaceRegion: on a texture whose TILE5_3 copy draws of a command buffer not "
		      "committed yet sample (they show the old content; the first 4 logged): ", "width ", r->w, " height ", r->ht);
	}
}

/* a new copy for R (R's lock-free fields only; called without the lock) */
static int
tl_make(struct om_res *r, id *obj, struct om_res **res)
{
	uint32_t pitch, rows, pa;
	if (!om_tl_layout(r->w, r->ht, om_bpp(r), &pitch, &rows, &pa)) {
		return 0;
	}
	struct om_res *s = calloc(1, sizeof(*s));
	if (s == NULL) {
		return 0;
	}
	s->is_tex = 1;
	s->w = r->w;
	s->ht = r->ht;
	s->fmt = r->fmt;
	s->type = MTL_TEX_2D;
	s->depth = s->layers = s->levels = 1;
	s->usage = 1;           /* ShaderRead */
	s->purgeable = 2;
	s->tl_shadow = 1;
	s->tl.elig = 2;
	if (!om_tex_layout(s, pitch)) {
		free(s);
		return 0;
	}
	s->level_rows[0] = rows;
	s->len = (uint64_t)pitch * rows;
	if (!res_backing(s, NULL, 1)) {
		free(s);
		return 0;
	}
	if ((s->ga & 4095) != 0 || s->pitch != pitch) {
		res_destroy(s);
		return 0;
	}
	id o = om_create(K_TEX, s);
	if (o == NULL) {
		return 0;
	}
	*obj = o;
	*res = s;
	return 1;
}

static void
tl_log_built(const struct om_res *r, const struct om_res *s)
{
	if (__atomic_fetch_add(&g_tl_nlog, 1, __ATOMIC_RELAXED) >= 16) {
		return;
	}
	struct line l;
	line_begin(&l);
	put_s(&l, "OCEANMETAL_TILED: TILE5_3 copy of a ");
	put_u(&l, r->w);
	put_s(&l, "x");
	put_u(&l, r->ht);
	put_s(&l, " texture (format ");
	put_u(&l, r->fmt);
	put_s(&l, ", linear pitch ");
	put_u(&l, r->pitch);
	put_s(&l, "): pitch ");
	put_u(&l, s->pitch);
	put_s(&l, " rows ");
	put_u(&l, s->level_rows[0]);
	put_s(&l, ", ");
	put_u(&l, s->len >> 10);
	put_s(&l, " KB; copies ");
	put_u(&l, g_tl_bytes >> 10);
	put_s(&l, " KB (the first 16 logged)");
	line_emit(&l);
}

void
om_tl_pass_start(struct om_cb *c)
{
	if (__atomic_load_n(&g_ntlq, __ATOMIC_RELAXED) == 0) {
		return;
	}
	id q[TLQ];
	uint32_t n;
	os_unfair_lock_lock(&g_tl_lock);
	n = g_ntlq;
	for (uint32_t i = 0; i < n; i++) {
		q[i] = g_tlq[i];
	}
	__atomic_store_n(&g_ntlq, 0, __ATOMIC_RELAXED);
	if (c->tl_id == 0) {
		c->tl_id = ++g_tl_cbid;
	}
	os_unfair_lock_unlock(&g_tl_lock);
	for (uint32_t i = 0; i < n; i++) {
		id obj = q[i];
		struct om_res *r = ST(obj, K_TEX);
		os_unfair_lock_lock(&g_tl_lock);
		int go = r && !c->bad && c->ntl_bld < 8 && om_tl_build(&r->tl, c->tl_id);
		int changed = r && !go && r->tl.state == OM_TL_NONE;
		/* a copy of an earlier open of /dev/oceangpu: its memory is gone */
		id old = NULL;
		if (go && r->tl_res && (r->tl_res->gen != g_gpu_gen || !r->tl_res->h)) {
			old = r->tl_obj;
			g_tl_bytes -= r->tl_res->len;
			r->tl_obj = NULL;
			r->tl_res = NULL;
		}
		int need = go && r->tl_obj == NULL;
		if (!go && r && r->tl.state == OM_TL_QUEUED) {
			om_tl_drop(&r->tl);     /* no room for another build in this command buffer */
		}
		os_unfair_lock_unlock(&g_tl_lock);
		if (changed) {
			__atomic_fetch_add(&g_tl_ctr[TLC_CHANGED], 1, __ATOMIC_RELAXED);
		}
		if (old) {
			objc_release(old);
		}
		if (!go) {
			objc_release(obj);
			continue;
		}
		id so = NULL;
		struct om_res *s = NULL;
		if (need) {
			if (!tl_make(r, &so, &s)) {
				os_unfair_lock_lock(&g_tl_lock);
				r->tl.state = OM_TL_FAILED;
				g_tl_ctr[TLC_NOMEM]++;
				os_unfair_lock_unlock(&g_tl_lock);
				objc_release(obj);
				continue;
			}
			os_unfair_lock_lock(&g_tl_lock);
			r->tl_obj = so;
			r->tl_res = s;
			g_tl_bytes += s->len;
			os_unfair_lock_unlock(&g_tl_lock);
		}
		so = r->tl_obj;
		s = r->tl_res;
		int ok = res_gpu(r) && r->ga && cb_hold(c, obj, r) && cb_use(c, so, s, 1) &&
		    om_blit_tile(c, om_bpp(r), r->ga, r->pitch, s->ga, s->pitch, s->level_rows[0], r->w, r->ht);
		os_unfair_lock_lock(&g_tl_lock);
		if (ok) {
			c->tl_bld[c->ntl_bld++] = r;    /* alive: cb_hold retained it */
		} else {
			om_tl_drop(&r->tl);
			g_tl_ctr[TLC_NOEMIT]++;
		}
		os_unfair_lock_unlock(&g_tl_lock);
		if (ok && need) {
			tl_log_built(r, s);
		}
		objc_release(obj);
	}
}

int
om_tl_sample(id cb, id tex, struct oa5_texture *t, id *sobj)
{
	if (!tl_on()) {
		return 0;
	}
	struct om_res *r = ST(tex, K_TEX);
	struct om_cb *c = ST(cb, K_CB);
	if (c == NULL || r == NULL || !tl_tracked(r) || t->base.bo != 0 || t->base.offset != r->ga || t->pitch != r->pitch ||
	    t->width != r->w || t->height != r->ht || t->pixel_format != r->fmt || t->tile_mode != 0) {
		return 0;
	}
	int use = 0, queue = 0, budget = 0;
	os_unfair_lock_lock(&g_tl_lock);
	if (c->tl_id == 0) {
		c->tl_id = ++g_tl_cbid;
	}
	if (om_tl_draw(&r->tl, c->tl_id, g_tl_after, &queue)) {
		struct om_res *s = r->tl_res;
		if (s && r->tl_obj && s->h && s->gen == g_gpu_gen) {
			t->base.offset = s->ga;
			t->pitch = s->pitch;
			t->layer_size = (uint32_t)s->len;
			t->tile_mode = OM_TL_TILE5_3;
			*sobj = r->tl_obj;
			use = 1;
			g_tl_ctr[TLC_DRAWS]++;
			uint32_t k = 0;
			while (k < c->ntl_use && c->tl_use[k] != r) {
				k++;
			}
			if (k == c->ntl_use && k < 8) {
				c->tl_use[c->ntl_use++] = r;    /* alive: the command buffer keeps the texture */
				r->tl_open++;
			}
		} else {
			om_tl_drop(&r->tl);
		}
	}
	if (queue) {
		uint64_t want = r->tl_res ? 0 : (uint64_t)r->w * r->ht * om_bpp(r);
		if (g_ntlq >= TLQ || g_tl_bytes + want > g_tl_cap) {
			budget = g_ntlq < TLQ;
			om_tl_drop(&r->tl);
		} else {
			g_tlq[g_ntlq] = objc_retain(tex);
			__atomic_store_n(&g_ntlq, g_ntlq + 1, __ATOMIC_RELAXED);
			g_tl_ctr[TLC_QUEUED]++;
		}
	}
	if (budget) {
		g_tl_ctr[TLC_BUDGET]++;
		r->tl.state = OM_TL_FAILED;     /* not again for this texture */
	}
	os_unfair_lock_unlock(&g_tl_lock);
	return use;
}

void
om_tl_res_destroy(struct om_res *r)
{
	if (r == NULL || r->tl_obj == NULL) {
		return;
	}
	os_unfair_lock_lock(&g_tl_lock);
	id o = r->tl_obj;
	g_tl_bytes -= r->tl_res ? r->tl_res->len : 0;
	r->tl_obj = NULL;
	r->tl_res = NULL;
	os_unfair_lock_unlock(&g_tl_lock);
	objc_release(o);        /* the copy's memory: the kernel keeps it until the GPU retired */
}

/* ------------------------------------------------------------ private methods (mtl-probe TILED) */

static void
dev_oceanSetTiled(id self, SEL _cmd, int on)
{
	NOTE(self, _cmd);
	(void)tl_on();          /* the other variables from the environment first */
	if (on < 0) {           /* back to OCEANMETAL_TILED */
		const char *e = getenv("OCEANMETAL_TILED");
		on = e && e[0] == '1' && e[1] == 0;
	}
	if (on) {
		__atomic_store_n(&g_tl_ever, 1, __ATOMIC_RELAXED);
	}
	__atomic_store_n(&g_tl_mode, on ? 1 : 0, __ATOMIC_RELAXED);
}

static uint32_t
dev_oceanTiledCounters(id self, SEL _cmd, uint64_t *out, uint32_t n)
{
	NOTE(self, _cmd);
	uint32_t k = n < TLC_N + 1 ? n : TLC_N + 1;
	os_unfair_lock_lock(&g_tl_lock);
	for (uint32_t i = 0; out && i < k; i++) {
		out[i] = i < TLC_N ? g_tl_ctr[i] : g_tl_bytes;
	}
	os_unfair_lock_unlock(&g_tl_lock);
	return k;
}

int
om_tl_init(Class dev)
{
	return om_add(dev, "oceanSetTiled:", (void *)dev_oceanSetTiled, "v20@0:8i16") &
	       om_add(dev, "oceanTiledCounters:count:", (void *)dev_oceanTiledCounters, "I28@0:8^Q16I24");
}
