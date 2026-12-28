/*
 * Resource lifetime for a long-running compositor (omlife.h, docs/metal-m10.md
 * section 5): the IOSurface import cache, this process' handle usage, the
 * injected-hang schedule. No Objective-C, no ioctls; checked by life-host.c.
 *
 * Import cache rules:
 *   1. One entry per IOSurface id. The entry retains the surface, so the id
 *      (global, reused by IOSurfaceRoot once a surface is gone) cannot name
 *      another surface while the entry lives: the id alone is a safe key. The
 *      seed is recorded, not matched: the import maps the surface's memory,
 *      not its contents, and the CPU-side cache clean of every listed import
 *      happens at each commit anyway (OGPU_SUBMIT2), so a changed seed needs
 *      no new import.
 *   2. Textures share their surface's entry (refs). The handle is freed only
 *      when no texture holds the entry and it leaves the idle set; the kernel
 *      itself keeps the memory and the VA range until the GPU retired every
 *      submit queued before the free, and a command buffer retains the
 *      textures it uses until it completes, so GPU work never outlives its
 *      import.
 *   3. Idle entries (refs 0) form an LRU. They go: at the next tick when the
 *      cache holds the only reference to the surface (orphan: CoreAnimation
 *      dropped it, nothing can wrap it again); after idle_ticks commits or
 *      idle_ms; oldest first while the idle set is over idle_max entries or
 *      idle_bytes_max; all of them on a memory warning or when an import fails
 *      with a pressure errno (then the import is retried once).
 *   4. A re-open of /dev/oceangpu (new gen) loses every handle: entries of the
 *      old gen are forgotten without OGPU_FREE (idle ones at once, referenced
 *      ones when their last texture goes), and the next acquire imports anew.
 * SPDX-License-Identifier: MIT
 */
#include "omlife.h"
#include "m10core.h"

/* ------------------------------------------------------------ import cache */

static uint32_t hslot(uint32_t sid) { return (sid * 2654435761u) >> 26; }    /* 64 buckets */

void
om_impc_init(struct om_impc *c, const struct om_impc_ops *ops, void *ctx, uint32_t gen)
{
	uint8_t *p = (uint8_t *)c;
	for (size_t i = 0; i < sizeof(*c); i++) {
		p[i] = 0;
	}
	c->ops = ops;
	c->ctx = ctx;
	c->gen = gen;
	for (uint32_t i = OM_IMPC_MAX; i-- > 0;) {
		c->ent[i].hnext = c->freelist;
		c->freelist = &c->ent[i];
	}
	om_impc_limits(c, OM_IMPC_IDLE_MAX, (uint64_t)OM_IMPC_IDLE_MB << 20, OM_IMPC_IDLE_COMMITS, OM_IMPC_IDLE_MS);
}

void
om_impc_limits(struct om_impc *c, uint32_t idle_max, uint64_t idle_bytes_max, uint64_t idle_ticks, uint64_t idle_ms)
{
	c->idle_max = idle_max;
	c->idle_bytes_max = idle_bytes_max;
	c->idle_ticks = idle_ticks;
	c->idle_ms = idle_ms;
}

int
om_impc_pressure_errno(int e)
{
	return e == OM_ENOSPC || e == OM_ENOMEM || e == OM_EMFILE || e == OM_ENFILE;
}

static void
lru_unlink(struct om_impc *c, struct om_imp *e)
{
	if (!e->idle) {
		return;
	}
	if (e->lnewer) {
		e->lnewer->lolder = e->lolder;
	} else {
		c->lru_new = e->lolder;
	}
	if (e->lolder) {
		e->lolder->lnewer = e->lnewer;
	} else {
		c->lru_old = e->lnewer;
	}
	e->lnewer = e->lolder = NULL;
	e->idle = 0;
	c->nidle--;
	c->idle_bytes -= e->size;
}

static void
hash_unlink(struct om_impc *c, struct om_imp *e)
{
	for (struct om_imp **pp = &c->hash[hslot(e->sid)]; *pp; pp = &(*pp)->hnext) {
		if (*pp == e) {
			*pp = e->hnext;
			e->hnext = NULL;
			return;
		}
	}
}

/* the entry goes: OGPU_FREE (unless its open is gone), the surface released, back to the free list */
static void
ent_drop(struct om_impc *c, struct om_imp *e, int why)
{
	lru_unlink(c, e);
	if (!e->dead) {
		hash_unlink(c, e);
	}
	if (e->gen == c->gen && e->handle) {
		c->ops->free(c->ctx, e->handle);
	}
	if (e->handle) {
		c->nlive--;
		c->live_bytes -= e->size;
	}
	if (why >= 0 && why < OM_EVICT_N) {
		c->nevict[why]++;
	}
	void *surf = e->surf;
	uint8_t *p = (uint8_t *)e;
	for (size_t i = 0; i < sizeof(*e); i++) {
		p[i] = 0;
	}
	e->hnext = c->freelist;
	c->freelist = e;
	if (surf) {     /* last: the entry is gone already when the surface may go */
		c->ops->release(c->ctx, surf);
	}
}

static int
over_caps(const struct om_impc *c)
{
	return c->nidle > c->idle_max || (c->nidle && c->idle_bytes > c->idle_bytes_max);
}

uint32_t
om_impc_trim(struct om_impc *c, int all, int why)
{
	uint32_t n = 0;
	while (c->lru_old && (all || over_caps(c))) {
		ent_drop(c, c->lru_old, why);
		n++;
	}
	return n;
}

void
om_impc_new_gen(struct om_impc *c, uint32_t gen)
{
	if (gen == c->gen) {
		return;
	}
	c->gen = gen;           /* from here on ent_drop frees no handle of the old open */
	for (uint32_t b = 0; b < OM_IMPC_HASH; b++) {
		for (struct om_imp *e = c->hash[b], *nx; e; e = nx) {
			nx = e->hnext;
			if (e->idle || e->refs == 0) {
				ent_drop(c, e, OM_EVICT_STALE);
			} else {
				hash_unlink(c, e);
				e->dead = 1;
			}
		}
	}
}

int
om_impc_acquire(struct om_impc *c, uint32_t sid, void *surf, uint32_t seed, uint32_t gen, struct om_imp **out)
{
	*out = NULL;
	om_impc_new_gen(c, gen);
	c->nacquire++;
	for (struct om_imp *e = c->hash[hslot(sid)]; e; e = e->hnext) {
		if (e->sid == sid) {
			lru_unlink(c, e);
			e->refs++;
			e->used = 1;
			c->nreused++;
			if (e->seed != seed) {
				c->nreused_seed++;
				e->seed = seed;
			}
			*out = e;
			return 0;
		}
	}
	if (c->freelist == NULL) {      /* 256 entries in use: only idle ones can make room */
		if (om_impc_trim(c, 1, OM_EVICT_PRESSURE) == 0) {
			c->nfull++;
			c->nfailed++;
			return OM_ENOSPC;
		}
		c->npressure++;
	}
	uint32_t h = 0;
	uint64_t ga = 0, sz = 0;
	int r = c->ops->import(c->ctx, sid, &h, &ga, &sz);
	if (r != 0 && om_impc_pressure_errno(r) && c->lru_old) {
		/* the handles go at once; the VA and memory once the GPU retired what was queued before */
		c->npressure++;
		(void)om_impc_trim(c, 1, OM_EVICT_PRESSURE);
		r = c->ops->import(c->ctx, sid, &h, &ga, &sz);
		if (r == 0) {
			c->nretry_ok++;
		}
	}
	if (r != 0) {
		c->nfailed++;
		return r;
	}
	struct om_imp *e = c->freelist;
	c->freelist = e->hnext;
	e->hnext = c->hash[hslot(sid)];
	c->hash[hslot(sid)] = e;
	e->sid = sid;
	e->seed = seed;
	e->surf = surf;
	if (surf) {
		c->ops->retain(c->ctx, surf);
	}
	e->handle = h;
	e->gen = gen;
	e->gpu_addr = ga;
	e->size = sz;
	e->refs = 1;
	e->used = 1;
	c->ncreated++;
	c->nlive++;
	c->live_bytes += sz;
	if (c->nlive > c->peak_live) {
		c->peak_live = c->nlive;
	}
	if (c->live_bytes > c->peak_bytes) {
		c->peak_bytes = c->live_bytes;
	}
	*out = e;
	return 0;
}

void
om_impc_release(struct om_impc *c, struct om_imp *e)
{
	if (e == NULL || e->refs == 0) {
		return;
	}
	c->nreleased++;
	if (--e->refs) {
		return;
	}
	if (e->dead || e->gen != c->gen || c->idle_max == 0) {
		ent_drop(c, e, e->dead || e->gen != c->gen ? OM_EVICT_STALE : OM_EVICT_CAP);
		return;
	}
	e->idle = 1;
	e->idle_tick = c->tick;
	e->idle_ms = c->now_ms;
	e->lolder = c->lru_new;
	e->lnewer = NULL;
	if (c->lru_new) {
		c->lru_new->lnewer = e;
	} else {
		c->lru_old = e;
	}
	c->lru_new = e;
	c->nidle++;
	c->idle_bytes += e->size;
	(void)om_impc_trim(c, 0, OM_EVICT_CAP);
}

void
om_impc_tick(struct om_impc *c, uint64_t now_ms)
{
	c->tick++;
	c->now_ms = now_ms;
	for (struct om_imp *e = c->lru_old, *nx; e; e = nx) {
		nx = e->lnewer;
		if (c->ops->orphan && e->surf && c->ops->orphan(c->ctx, e->surf)) {
			ent_drop(c, e, OM_EVICT_ORPHAN);
		} else if (c->tick - e->idle_tick > c->idle_ticks || now_ms - e->idle_ms > c->idle_ms) {
			ent_drop(c, e, OM_EVICT_AGE);
		}
	}
	(void)om_impc_trim(c, 0, OM_EVICT_CAP);
}

/* ------------------------------------------------------------ usage */

static uint32_t uslot(uint32_t h) { return (h * 2654435761u) & (OM_USAGE_SLOTS - 1); }

void
om_usage_add(struct om_usage *u, uint32_t handle, uint32_t kind, uint64_t bytes)
{
	if (handle == 0 || kind < 1 || kind > 2) {
		return;
	}
	uint32_t i = uslot(handle);
	for (uint32_t k = 0; k < OM_USAGE_SLOTS; k++, i = (i + 1) & (OM_USAGE_SLOTS - 1)) {
		if (u->slot[i].handle == 0 || u->slot[i].handle == handle) {
			if (u->slot[i].handle == handle) {      /* not freed through us (cannot happen): replace */
				u->n[u->slot[i].kind]--;
				u->bytes[u->slot[i].kind] -= u->slot[i].bytes;
			}
			u->slot[i].handle = handle;
			u->slot[i].kind = kind;
			u->slot[i].bytes = bytes;
			u->n[kind]++;
			u->bytes[kind] += bytes;
			u->nadd[kind]++;
			uint32_t nh = om_usage_handles(u);
			uint64_t b = u->bytes[1] + u->bytes[2];
			if (nh > u->peak_handles) {
				u->peak_handles = nh;
			}
			if (b > u->peak_bytes) {
				u->peak_bytes = b;
			}
			return;
		}
	}
}

void
om_usage_free(struct om_usage *u, uint32_t handle)
{
	if (handle == 0) {
		return;
	}
	uint32_t i = uslot(handle);
	for (uint32_t k = 0; k < OM_USAGE_SLOTS && u->slot[i].handle; k++, i = (i + 1) & (OM_USAGE_SLOTS - 1)) {
		if (u->slot[i].handle == handle) {
			uint32_t kind = u->slot[i].kind;
			u->n[kind]--;
			u->bytes[kind] -= u->slot[i].bytes;
			u->nfree++;
			/* backward-shift deletion keeps every probe chain intact */
			uint32_t j = i;
			for (;;) {
				u->slot[i].handle = 0;
				for (;;) {
					j = (j + 1) & (OM_USAGE_SLOTS - 1);
					if (u->slot[j].handle == 0) {
						return;
					}
					uint32_t home = uslot(u->slot[j].handle);
					/* move j to i unless its home lies cyclically in (i, j] */
					if (i <= j ? (home <= i || home > j) : (home <= i && home > j)) {
						break;
					}
				}
				u->slot[i] = u->slot[j];
				i = j;
			}
		}
	}
	u->nunknown++;          /* a handle made before accounting (the control buffers) */
}

void
om_usage_reset(struct om_usage *u)
{
	for (uint32_t i = 0; i < OM_USAGE_SLOTS; i++) {
		u->slot[i].handle = 0;
	}
	u->n[1] = u->n[2] = 0;
	u->bytes[1] = u->bytes[2] = 0;
}

/* ------------------------------------------------------------ injected hangs */

static int
parse_u(const char **p, uint64_t *v)
{
	const char *s = *p;
	uint64_t x = 0;
	if (*s < '0' || *s > '9') {
		return 0;
	}
	for (; *s >= '0' && *s <= '9'; s++) {
		if (x > 1000000000000ull) {
			return 0;
		}
		x = x * 10 + (uint64_t)(*s - '0');
	}
	*p = s;
	*v = x;
	return 1;
}

int
om_hang_parse(struct om_hang_spec *h, const char *s)
{
	h->at = h->every = 0;
	if (s == NULL) {
		return 0;
	}
	uint64_t at = 0, every = 0;
	if (!parse_u(&s, &at)) {
		return 0;
	}
	if (*s == ',' && (s++, !parse_u(&s, &every))) {
		return 0;
	}
	if (*s != 0 || at == 0) {
		return 0;
	}
	h->at = at;
	h->every = every;
	return 1;
}

int
om_hang_due(const struct om_hang_spec *h, uint64_t k)
{
	if (h->at == 0 || k < h->at) {
		return 0;
	}
	return k == h->at || (h->every && (k - h->at) % h->every == 0);
}
