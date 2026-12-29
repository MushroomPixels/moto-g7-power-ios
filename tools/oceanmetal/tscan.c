/*
 * The display's scanout private copy drawn in the A5xx TILE5_3 layout (docs/60fps-plan.md
 * section 10.4).
 *
 *   OCEANMETAL_TILED_SCANOUT=1   on for the scanout private copy (default off until a boot
 *                                measures it; needs the GPU publish, OCEANMETAL_SCANOUT_PUBLISH=gpu,
 *                                and is off while OCEANMETAL_DUMP reads targets back)
 *   -[MTLDevice oceanSetTiledScanout:] 1 / 0 / -1 (the environment's) for copies made from now on;
 *   -oceanTiledScanoutCounters:count: (mtl-probe "tiled scanout")
 *
 * Why: boot 151's mtl-probe TILED timing put ~1 ms of every full-screen draw into fill / blend of the
 * linear 720x1520 sysmem target (the private copy every CoreAnimation pass of a frame draws into).
 * Mesa renders a tiled resource in sysmem with RB_MRT_BUF_INFO COLOR_TILE_MODE set (fd5_gmem.c
 * emit_mrt, MIT), and the 2D engine converts between linear and TILE5_3 (fd5_blitter.c:
 * RB_2D_SRC_INFO / RB_2D_DST_INFO TILE_MODE). So the copy gets a second form:
 *   L  the linear private copy (r->ga, r->cpu): what CPU readers (getBytes:, replaceRegion:, CPU
 *      blit steps, the CPU publish) and anything this file does not know about see;
 *   T  a TILE5_3 texture of the driver's own (om_tl_layout: pitch 3072, 1536 rows for 720x1520): what
 *      the render passes draw into (the clear quad too), what draws sample, what GPU blits read and
 *      write, and what the GPU publish untiles into the panel's memory.
 * The state (r->tsc_state, OM_TSC_*) says which form holds the newest pixels. It changes in encode
 * order, which is the GPU's order for the scanout copy: only CoreAnimation's render thread draws into
 * it, in one queue, and every conversion is a 2D blit in the stream of the command buffer that needs
 * it, before the work that needs it:
 *   render pass start  L newer: retile L -> T first (the first frame's copy of the panel, a CPU
 *                      write, a CPU step); then T is newer
 *   draw sampling it   T unless L is newer (TEX_CONST TILE_MODE 3, as tiled.c's copies)
 *   GPU blit           reads / writes T unless L is newer (2D engine TILE_MODE on that side)
 *   CPU blit step      T newer: untile T -> L in the GPU range before the step; a step writing it
 *                      leaves L newer
 *   publish (commit)   from T (an untile into the panel, dirty rectangle as before), from L if L is
 *                      newer; if the blit cannot be emitted, T -> L for the CPU publish
 *   getBytes:, replaceRegion: (any thread but the completion thread) T newer: a command buffer of
 *                      our own untiles T -> L and is waited for (not published); a write leaves L
 *                      newer
 * Anything else that would use the copy linearly while T is newer (a view of it, compute) fails its
 * command buffer with a reason that names this option, rather than draw old pixels.
 *
 * SPDX-License-Identifier: MIT
 */
#include "om_obj.h"
#include "om_blit2d.h"
#include "om_tl.h"
#include "ocean_a5xx_emit.h"

int om_on_completion_thread(void);      /* cmdbuf.c */

static os_unfair_lock g_tsc_lock;
static int g_tsc_env = -1;      /* OCEANMETAL_TILED_SCANOUT: -1 not read yet */
static int g_tsc_force = -1;    /* -oceanSetTiledScanout: (-1: the environment's) */
static uint32_t g_tsc_nlog;

/* counters (-oceanTiledScanoutCounters:count:, the publish line): render passes drawn into T, retiles
 * L -> T, untiles T -> L for a CPU step / for getBytes: or replaceRegion: (a command buffer of our own)
 * / for the CPU publish, GPU blits on T, draws sampling T, publishes from T, of them a dirty rectangle,
 * T allocations that failed, command buffers failed with a conversion in them, CPU readers that saw an
 * old L (the completion thread, or the untile failed), uses refused (a view, compute) */
enum { TSC_PASS, TSC_RETILE, TSC_UNT_STEP, TSC_UNT_SYNC, TSC_UNT_PUB, TSC_BLIT, TSC_SAMPLE, TSC_PUB, TSC_PUB_PART,
	TSC_NOMEM, TSC_FAILED, TSC_STALE, TSC_REFUSED, TSC_N };
static uint64_t g_tsc_ctr[TSC_N];
static int g_tsc_used;

static void tsc_add(int k) { __atomic_add_fetch(&g_tsc_ctr[k], 1, __ATOMIC_RELAXED); }

int
om_tsc_mode(void)
{
	int f = __atomic_load_n(&g_tsc_force, __ATOMIC_RELAXED);
	if (f >= 0) {
		return f;
	}
	int v = __atomic_load_n(&g_tsc_env, __ATOMIC_RELAXED);
	if (v < 0) {
		const char *e = getenv("OCEANMETAL_TILED_SCANOUT");
		v = e && e[0] == '1' && e[1] == 0;
		__atomic_store_n(&g_tsc_env, v, __ATOMIC_RELAXED);
	}
	return v;
}

static int tsc_state(struct om_res *r) { os_unfair_lock_lock(&g_tsc_lock); int s = r->tsc_state; os_unfair_lock_unlock(&g_tsc_lock); return s; }
static void tsc_set(struct om_res *r, int s) { os_unfair_lock_lock(&g_tsc_lock); r->tsc_state = (uint8_t)s; os_unfair_lock_unlock(&g_tsc_lock); }

void
om_tsc_init_res(struct om_res *r)
{
	uint32_t pitch = 0, rows = 0, pa = 0;
	int ok = om_tsc_mode() && om_dump_limit() == 0 && r == om_root(r) && om_bpp(r) == 4 && r->levels <= 1 &&
	    r->type == MTL_TEX_2D && r->w >= 64 && r->ht >= 32 && r->w < 16384 && r->ht < 16384 && (r->pitch & 63u) == 0 &&
	    om_tl_layout(r->w, r->ht, 4, &pitch, &rows, &pa);
	os_unfair_lock_lock(&g_tsc_lock);
	r->tsc_on = (uint8_t)ok;
	r->tsc_state = OM_TSC_L;        /* the private copy holds the panel's pixels (or its own after a re-open) */
	os_unfair_lock_unlock(&g_tsc_lock);
	if (ok) {
		__atomic_store_n(&g_tsc_used, 1, __ATOMIC_RELAXED);
	}
	if (__atomic_fetch_add(&g_tsc_nlog, 1, __ATOMIC_RELAXED) < 4) {
		struct line l;
		line_begin(&l);
		put_s(&l, ok ? "OCEANMETAL_TILED_SCANOUT=1: the scanout private copy is drawn in TILE5_3 (render passes, "
			       "the clear, sampling and GPU blits on the tiled form; the publish blit untiles it; CPU readers "
			       "get it untiled first): "
			     : om_tsc_mode() ? "OCEANMETAL_TILED_SCANOUT=1 refused for this scanout copy (needs a 4-byte "
					       "2D image, no OCEANMETAL_DUMP): drawn linear: "
					     : "display scanout surface: drawn linear (OCEANMETAL_TILED_SCANOUT=1: TILE5_3): ");
		put_u(&l, r->w);
		put_s(&l, "x");
		put_u(&l, r->ht);
		if (ok) {
			put_s(&l, ", tiled pitch ");
			put_u(&l, pitch);
			put_s(&l, " rows ");
			put_u(&l, rows);
			put_s(&l, ", ");
			put_u(&l, ((uint64_t)pitch * rows) >> 10);
			put_s(&l, " KB more");
		}
		line_emit(&l);
	}
}

/* a TILE5_3 image of R's size (a texture of our own; called without the lock) */
static int
tsc_make(struct om_res *r, id *obj, struct om_res **res)
{
	uint32_t pitch, rows, pa;
	if (!om_tl_layout(r->w, r->ht, 4, &pitch, &rows, &pa)) {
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
	s->usage = 1 | 4;       /* ShaderRead | RenderTarget */
	s->purgeable = 2;
	s->tl_shadow = 1;       /* tiled.c leaves it alone */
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

/* T for this /dev/oceangpu open, made if needed (lock not held); NULL: none. A new T holds nothing: the
 * state goes to L (after a re-open L may be a frame old; CoreAnimation draws the next one). */
static struct om_res *
tsc_t(struct om_res *r, id *obj)
{
	os_unfair_lock_lock(&g_tsc_lock);
	struct om_res *s = r->tsc_res;
	id o = r->tsc_obj, old = NULL;
	if (s && (s->gen != g_gpu_gen || !s->h || !s->ga)) {
		old = o;
		r->tsc_obj = NULL;
		r->tsc_res = NULL;
		r->tsc_state = OM_TSC_L;
		s = NULL;
	}
	os_unfair_lock_unlock(&g_tsc_lock);
	if (old) {
		objc_release(old);
	}
	if (s) {
		*obj = o;
		return s;
	}
	if (!tsc_make(r, &o, &s)) {
		tsc_add(TSC_NOMEM);
		logf2("OCEANMETAL_TILED_SCANOUT: no memory for the TILE5_3 form of the scanout copy: drawn linear from now on",
		    ", width ", r->w, ", height ", r->ht);
		return NULL;
	}
	os_unfair_lock_lock(&g_tsc_lock);
	if (r->tsc_res == NULL) {
		r->tsc_obj = o;
		r->tsc_res = s;
		r->tsc_state = OM_TSC_L;
		o = NULL;
	}
	struct om_res *cur = r->tsc_res;
	*obj = r->tsc_obj;
	os_unfair_lock_unlock(&g_tsc_lock);
	if (o) {
		objc_release(o);        /* another thread made one first */
	}
	return cur;
}

/* T (current open) and its object if it exists, under the lock; NULL: none */
static struct om_res *
tsc_t_now(struct om_res *r, id *obj, int *state)
{
	os_unfair_lock_lock(&g_tsc_lock);
	struct om_res *s = r->tsc_res;
	*obj = r->tsc_obj;
	*state = r->tsc_state;
	os_unfair_lock_unlock(&g_tsc_lock);
	return s && s->gen == g_gpu_gen && s->h && s->ga ? s : NULL;
}

/* T -> L in C's stream (RECT or all of it): both listed (L as written: invalidated for the CPU after
 * the GPU, but it is the same image, so the publish's dirty rectangle stays); 1 emitted */
static int
tsc_untile(struct om_cb *c, id tex, struct om_res *r)
{
	id so;
	int st;
	struct om_res *s = tsc_t_now(r, &so, &st);
	uint8_t full = c->sd_full;
	int ok = s && res_gpu(r) && r->ga && cb_use(c, so, s, 0) && cb_use(c, tex, r, 1) &&
	    om_blit_untile(c, 4, s->ga, s->pitch, s->level_rows[0], r->ga, r->pitch, r->w, r->ht, NULL, 0);
	c->sd_full = full;
	if (ok) {
		c->tsc_untiled = 1;
		os_unfair_lock_lock(&g_tsc_lock);
		if (r->tsc_state == OM_TSC_T) {
			r->tsc_state = OM_TSC_BOTH;
		}
		os_unfair_lock_unlock(&g_tsc_lock);
	}
	return ok;
}

static void
tsc_refuse(struct om_cb *c, const char *why)
{
	tsc_add(TSC_REFUSED);
	if (c) {
		cb_fail(c, why);
	}
}

int
om_tsc_pass_begin(struct om_cb *c, id tex, struct om_res *r0, uint32_t level, uint32_t slice, uint64_t *ga,
    uint32_t *pitch)
{
	struct om_res *r = om_root(r0);
	if (r == NULL || !r->tsc_on) {
		return 0;
	}
	if (r0 != r || level || slice) {
		/* another image of it, through a view: linear, with L current */
		if (tsc_state(r) == OM_TSC_T && !tsc_untile(c, tex, r)) {
			tsc_refuse(c, "OCEANMETAL_TILED_SCANOUT: a render pass into a view of the tiled scanout copy, and no room "
				      "to untile it first");
			return -1;
		}
		tsc_set(r, OM_TSC_L);
		return 0;
	}
	id so = NULL;
	struct om_res *s = tsc_t(r, &so);
	if (s == NULL) {
		os_unfair_lock_lock(&g_tsc_lock);
		r->tsc_on = 0;          /* tsc_t put the state to L if T was lost: drawn linear for good */
		r->tsc_state = OM_TSC_L;
		os_unfair_lock_unlock(&g_tsc_lock);
		return 0;
	}
	if (!cb_use(c, so, s, 1)) {
		cb_fail(c, "more than 512 resources that need sync in one command buffer");
		return -1;
	}
	if (tsc_state(r) == OM_TSC_L) {
		if (!res_gpu(r) || !r->ga || !cb_use(c, tex, r, 0) ||
		    !om_blit_tile(c, 4, r->ga, r->pitch, s->ga, s->pitch, s->level_rows[0], r->w, r->ht)) {
			cb_fail(c, "OCEANMETAL_TILED_SCANOUT: the retile of the scanout copy's linear form could not be emitted");
			return -1;
		}
		c->tsc_tiled = 1;
		c->sd_full = 1;         /* L may hold what the panel does not (the first frame, a CPU write) */
		tsc_add(TSC_RETILE);
	}
	tsc_set(r, OM_TSC_T);
	tsc_add(TSC_PASS);
	*ga = s->ga;
	*pitch = s->pitch;
	return 1;
}

int
om_tsc_sample(id cb, id tex, struct oa5_texture *t, id *sobj)
{
	struct om_res *r0 = ST(tex, K_TEX), *r = om_root(r0);
	if (r == NULL || !r->tsc_on) {
		return 0;
	}
	id so;
	int st;
	struct om_res *s = tsc_t_now(r, &so, &st);
	if (st == OM_TSC_L || s == NULL) {
		return 0;
	}
	if (r0 != r || t->base.bo != 0 || t->base.offset != r->ga || t->pitch != r->pitch || t->width != r->w ||
	    t->height != r->ht || t->tile_mode != 0) {
		tsc_refuse(ST(cb, K_CB), "OCEANMETAL_TILED_SCANOUT: a draw samples a view of the tiled scanout copy while its "
					 "TILE5_3 form is the newer one");
		return 0;
	}
	t->base.offset = s->ga;
	t->pitch = s->pitch;
	t->layer_size = (uint32_t)s->len;
	t->tile_mode = OM_TL_TILE5_3;
	*sobj = so;
	tsc_add(TSC_SAMPLE);
	return 1;
}

int
om_tsc_blit_surf(struct om_cb *c, struct om_res *r0, uint32_t level, int write, int emit, struct om_b2d_surf *b,
    uint32_t *tile)
{
	struct om_res *r = om_root(r0);
	*tile = 0;
	if (r == NULL || !r->tsc_on) {
		return 0;
	}
	if (r0 != r || level) {
		return -1;      /* a view: the CPU path (om_tsc_step makes L current) */
	}
	id so;
	int st;
	struct om_res *s = tsc_t_now(r, &so, &st);
	if (st == OM_TSC_L) {
		return 0;       /* L is the newer form: the copy uses it (a write keeps L the newer one) */
	}
	if (s == NULL || (!emit && !cb_use(c, so, s, write))) {
		return -1;
	}
	b->ga = s->ga;
	b->pitch = s->pitch;
	b->array_pitch = (uint32_t)s->len;
	*tile = OM_TL_TILE5_3;
	if (emit) {
		if (write) {
			tsc_set(r, OM_TSC_T);
		}
		tsc_add(TSC_BLIT);
	}
	return 1;
}

void
om_tsc_step(struct om_cb *c, struct om_step *st)
{
	for (int i = 0; i < 2; i++) {
		struct om_res *r = om_root(ST(st->obj[i], K_TEX));
		if (r == NULL || !r->tsc_on) {
			continue;
		}
		if (tsc_state(r) == OM_TSC_T) {
			if (tsc_untile(c, st->obj[i], r)) {
				tsc_add(TSC_UNT_STEP);
			} else {
				cb_fail(c, "OCEANMETAL_TILED_SCANOUT: no room to untile the scanout copy for a CPU blit step");
			}
		}
		if (i == 1) {
			tsc_set(r, OM_TSC_L);   /* the step writes L */
		}
	}
}

int
om_tsc_publish_src(struct om_cb *c, struct om_res *r, uint64_t *ga, uint32_t *pitch, uint32_t *rows)
{
	if (!r->tsc_on) {
		return 0;
	}
	id so;
	int st;
	struct om_res *s = tsc_t_now(r, &so, &st);
	if (st == OM_TSC_L || s == NULL) {
		return 0;
	}
	if (!cb_use(c, so, s, 0)) {
		return -1;
	}
	*ga = s->ga;
	*pitch = s->pitch;
	*rows = s->level_rows[0];
	return 1;
}

void
om_tsc_published(int part)
{
	tsc_add(TSC_PUB);
	if (part) {
		tsc_add(TSC_PUB_PART);
	}
}

int
om_tsc_linearize(struct om_cb *c, id tex, struct om_res *r)
{
	if (!r->tsc_on || tsc_state(r) != OM_TSC_T) {
		return 1;
	}
	if (tsc_untile(c, tex, r)) {
		tsc_add(TSC_UNT_PUB);
		return 1;
	}
	tsc_add(TSC_STALE);
	return 0;
}

/* T -> L in a command buffer of our own, waited for (not published: the panel keeps what it shows) */
static int
tsc_sync_untile(struct om_res *r)
{
	static id q;
	id cur = __atomic_load_n(&q, __ATOMIC_ACQUIRE);
	if (cur == NULL && g_device) {
		id n = msg_id(g_device, "newCommandQueue");    /* +1, kept for the process */
		id want = NULL;
		if (n && !__atomic_compare_exchange_n(&q, &want, n, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
			objc_release(n);
		}
		cur = __atomic_load_n(&q, __ATOMIC_ACQUIRE);
	}
	if (cur == NULL) {
		return 0;
	}
	void *pool = objc_autoreleasePoolPush();
	id cb = msg_id(cur, "commandBuffer");
	struct om_cb *c = ST(cb, K_CB);
	int ok = c != NULL;
	if (ok) {
		c->tsc_nopub = 1;
		ok = tsc_untile(c, NULL, r);
		((void (*)(id, SEL))objc_msgSend)(cb, S("commit"));
		((void (*)(id, SEL))objc_msgSend)(cb, S("waitUntilCompleted"));
		ok = ok && msg_u64(cb, "status") == 4;  /* MTLCommandBufferStatusCompleted */
	}
	objc_autoreleasePoolPop(pool);
	return ok;
}

void
om_tsc_cpu_access(struct om_res *r0, int write)
{
	struct om_res *r = om_root(r0);
	if (r == NULL || !r->tsc_on) {
		return;
	}
	if (tsc_state(r) == OM_TSC_T) {
		int ok = !om_on_completion_thread() && tsc_sync_untile(r);
		tsc_add(ok ? TSC_UNT_SYNC : TSC_STALE);
		static uint32_t nlog;
		if (!ok && __atomic_fetch_add(&nlog, 1, __ATOMIC_RELAXED) < 4) {
			om_log("OCEANMETAL_TILED_SCANOUT: getBytes: / replaceRegion: on the scanout copy could not untile it first "
			       "(on the completion thread, or the untile failed): it sees an older frame (the first 4 logged)", NULL);
		}
	}
	if (write) {
		tsc_set(r, OM_TSC_L);
	}
}

void
om_tsc_cb_failed(struct om_cb *c)
{
	if (!c->tsc_tiled && !c->tsc_untiled) {
		return;
	}
	tsc_add(TSC_FAILED);
	os_unfair_lock_lock(&g_tsc_lock);
	for (uint32_t i = 0; i < c->ntargets; i++) {
		struct om_res *r = om_root(c->targets[i]);
		if (r == NULL || !r->tsc_on) {
			continue;
		}
		if (c->tsc_tiled) {
			r->tsc_state = OM_TSC_L;        /* the retile did not happen: L still has the newer pixels */
		} else if (r->tsc_state == OM_TSC_BOTH) {
			r->tsc_state = OM_TSC_T;        /* the untile did not happen */
		}
	}
	os_unfair_lock_unlock(&g_tsc_lock);
}

void
om_tsc_res_destroy(struct om_res *r)
{
	if (r == NULL || r->tsc_obj == NULL) {
		return;
	}
	os_unfair_lock_lock(&g_tsc_lock);
	id o = r->tsc_obj;
	r->tsc_obj = NULL;
	r->tsc_res = NULL;
	r->tsc_on = 0;
	os_unfair_lock_unlock(&g_tsc_lock);
	objc_release(o);        /* the kernel keeps its memory until the GPU retired */
}

void
om_tsc_put_counters(struct line *l)
{
	if (!__atomic_load_n(&g_tsc_used, __ATOMIC_RELAXED)) {
		return;
	}
	static const char *const name[TSC_N] = { "; tiled (OCEANMETAL_TILED_SCANOUT): passes ", ", retiles ",
		", untiles for CPU steps ", " / getBytes: ", " / CPU publish ", ", GPU blits on it ", ", draws sampling it ",
		", publishes untiled ", " (dirty rectangles ", "), no memory ", ", failed command buffers ",
		", CPU readers of an old frame ", ", refused " };
	for (int i = 0; i < TSC_N; i++) {
		put_s(l, name[i]);
		put_u(l, __atomic_load_n(&g_tsc_ctr[i], __ATOMIC_RELAXED));
	}
}

/* ------------------------------------------------------------ private methods (mtl-probe "tiled scanout") */

static void
dev_oceanSetTiledScanout(id self, SEL _cmd, int on)
{
	NOTE(self, _cmd);
	__atomic_store_n(&g_tsc_force, on < 0 ? -1 : on ? 1 : 0, __ATOMIC_RELAXED);
}

static uint32_t
dev_oceanTiledScanoutCounters(id self, SEL _cmd, uint64_t *out, uint32_t n)
{
	NOTE(self, _cmd);
	uint32_t k = n < TSC_N ? n : TSC_N;
	for (uint32_t i = 0; out && i < k; i++) {
		out[i] = __atomic_load_n(&g_tsc_ctr[i], __ATOMIC_RELAXED);
	}
	return k;
}

int
om_tsc_init(Class dev)
{
	return om_add(dev, "oceanSetTiledScanout:", (void *)dev_oceanSetTiledScanout, "v20@0:8i16") &
	       om_add(dev, "oceanTiledScanoutCounters:count:", (void *)dev_oceanTiledScanoutCounters, "I28@0:8^Q16I24");
}
