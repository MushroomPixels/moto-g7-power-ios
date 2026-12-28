/*
 * Sub-allocation of small buffers and textures (objects.c res_backing): the
 * handle-count gap of 93b8351. Every OGPU_ALLOC is one of the kernel's
 * /dev/oceangpu handles (256 for every client together before patch 2105);
 * boot 125 reached 256 with "allocs 251 26.2 MB", about 100 KB each, and
 * frames then waited 2 s for an arena. Resources of at most OM_SLAB_MAXALLOC
 * bytes instead take 4 KB units of a 1 MB slab (one OGPU_ALLOC, mapped once),
 * first fit; a slab nobody uses any more goes back to the kernel, except one
 * spare per pool. Units keep every alignment rule of a lone OGPU_ALLOC (4 KB
 * base, offsets multiples of 4 KB).
 *
 * Reuse of a freed range is immediate: the driver frees a resource at its
 * -dealloc, and every command buffer that references a resource retains it
 * until it retired (cmdbuf.c cb_use / cb_keep), so no GPU work can still
 * read or write the range (the same rule the arena pool and the pooled
 * command streams already rely on).
 *
 * This file is the bookkeeping only (no ioctls, no locks): the caller makes
 * and frees the slabs' OGPU_ALLOCs and holds its lock (objects.c: the gpu
 * lock). slab-host.c checks it with a random workload.
 * SPDX-License-Identifier: MIT
 */
#ifndef OM_SLAB_H
#define OM_SLAB_H
#include <stdint.h>

#define OM_SLAB_SIZE     (1u << 20)                     /* one OGPU_ALLOC: 64 of the kernel's 16 KB pages */
#define OM_SLAB_UNIT     4096u
#define OM_SLAB_UNITS    (OM_SLAB_SIZE / OM_SLAB_UNIT)  /* 256 */
#define OM_SLAB_MAXALLOC (64u << 10)                    /* larger: an OGPU_ALLOC (or an IOSurface) of its own */
#define OM_SLAB_MAX      96u                            /* slabs per pool (96 MB: more than the kernel's pool) */

struct om_slab {
	uint32_t h, gen;        /* OGPU handle (0: slot empty) and the /dev/oceangpu open it belongs to */
	uint64_t ga;
	uint8_t *cpu;
	uint64_t bits[OM_SLAB_UNITS / 64];      /* 1: unit in use */
	uint32_t used;          /* units in use */
	uint32_t nres;          /* resources in it */
};

struct om_slabpool {
	struct om_slab s[OM_SLAB_MAX];
	uint32_t nslabs;        /* slots with h != 0 */
	uint64_t nalloc, nfree, nfail, nslab_made, nslab_freed;
};

static inline int
om_slab_bit(const struct om_slab *s, uint32_t u)
{
	return (int)((s->bits[u >> 6] >> (u & 63)) & 1u);
}

static inline void
om_slab_mark(struct om_slab *s, uint32_t u0, uint32_t n, int on)
{
	for (uint32_t u = u0; u < u0 + n; u++) {
		if (on) {
			s->bits[u >> 6] |= 1ull << (u & 63);
		} else {
			s->bits[u >> 6] &= ~(1ull << (u & 63));
		}
	}
}

/* first fit of N units in slab S: the first unit, or -1 */
static inline int
om_slab_fit(const struct om_slab *s, uint32_t n)
{
	if (s->h == 0 || OM_SLAB_UNITS - s->used < n) {
		return -1;
	}
	uint32_t run = 0;
	for (uint32_t u = 0; u < OM_SLAB_UNITS; u++) {
		if (om_slab_bit(s, u)) {
			run = 0;
			continue;
		}
		if (++run == n) {
			return (int)(u + 1 - n);
		}
	}
	return -1;
}

/* units for BYTES (> 0) */
static inline uint32_t om_slab_units(uint64_t bytes) { return (uint32_t)((bytes + OM_SLAB_UNIT - 1) / OM_SLAB_UNIT); }

/*
 * A range of BYTES (<= OM_SLAB_MAXALLOC) in a slab of open GEN: the slab index
 * and byte offset, 1; 0 when no slab has room (the caller makes one with
 * om_slab_add and tries again). Fullest slabs first, so that empty ones can go.
 */
static inline int
om_slab_take(struct om_slabpool *p, uint64_t bytes, uint32_t gen, uint32_t *idx, uint64_t *off)
{
	uint32_t n = om_slab_units(bytes);
	if (bytes == 0 || bytes > OM_SLAB_MAXALLOC) {
		return 0;
	}
	int best = -1, bu = -1;
	for (uint32_t i = 0; i < OM_SLAB_MAX; i++) {
		struct om_slab *s = &p->s[i];
		if (s->h == 0 || s->gen != gen || (best >= 0 && s->used <= p->s[best].used)) {
			continue;
		}
		int u = om_slab_fit(s, n);
		if (u >= 0) {
			best = (int)i;
			bu = u;
		}
	}
	if (best < 0) {
		return 0;
	}
	struct om_slab *s = &p->s[best];
	om_slab_mark(s, (uint32_t)bu, n, 1);
	s->used += n;
	s->nres++;
	p->nalloc++;
	*idx = (uint32_t)best;
	*off = (uint64_t)bu * OM_SLAB_UNIT;
	return 1;
}

/* a new slab (H, GA, CPU of open GEN): its index, or -1 when the pool is full */
static inline int
om_slab_add(struct om_slabpool *p, uint32_t h, uint64_t ga, uint8_t *cpu, uint32_t gen)
{
	for (uint32_t i = 0; i < OM_SLAB_MAX; i++) {
		struct om_slab *s = &p->s[i];
		if (s->h == 0) {
			for (uint32_t k = 0; k < OM_SLAB_UNITS / 64; k++) {
				s->bits[k] = 0;
			}
			s->h = h;
			s->gen = gen;
			s->ga = ga;
			s->cpu = cpu;
			s->used = s->nres = 0;
			p->nslabs++;
			p->nslab_made++;
			return (int)i;
		}
	}
	return -1;
}

/*
 * Give back BYTES at OFF of slab IDX (open GEN). Returns the slab's handle when
 * the caller should OGPU_FREE it now (it became empty and another empty slab of
 * this open is spare, or it belongs to an old open: then the handle is only
 * forgotten, *STALE set), else 0.
 */
static inline uint32_t
om_slab_put(struct om_slabpool *p, uint32_t idx, uint64_t off, uint64_t bytes, uint32_t gen, int *stale)
{
	*stale = 0;
	if (idx >= OM_SLAB_MAX || p->s[idx].h == 0 || bytes == 0) {
		return 0;
	}
	struct om_slab *s = &p->s[idx];
	uint32_t n = om_slab_units(bytes), u0 = (uint32_t)(off / OM_SLAB_UNIT);
	if (u0 + n > OM_SLAB_UNITS || s->used < n || s->nres == 0) {
		return 0;       /* not ours (cannot happen) */
	}
	om_slab_mark(s, u0, n, 0);
	s->used -= n;
	s->nres--;
	p->nfree++;
	if (s->nres != 0) {
		return 0;
	}
	int old = s->gen != gen;
	int spare = 0;
	for (uint32_t i = 0; i < OM_SLAB_MAX && !old; i++) {
		spare |= i != idx && p->s[i].h != 0 && p->s[i].gen == gen && p->s[i].nres == 0;
	}
	if (!old && !spare) {
		return 0;       /* the pool's one empty slab, kept for the next small resource */
	}
	uint32_t h = s->h;
	s->h = 0;
	s->cpu = 0;
	p->nslabs--;
	p->nslab_freed++;
	*stale = old;
	return h;
}

/* memory pressure: empty slabs of GEN are taken out; their handles go to OUT (room for OM_SLAB_MAX), how many */
static inline uint32_t
om_slab_trim(struct om_slabpool *p, uint32_t gen, uint32_t *out)
{
	uint32_t n = 0;
	for (uint32_t i = 0; i < OM_SLAB_MAX; i++) {
		struct om_slab *s = &p->s[i];
		if (s->h != 0 && s->nres == 0) {
			if (s->gen == gen) {
				out[n++] = s->h;
			}
			s->h = 0;
			s->cpu = 0;
			p->nslabs--;
			p->nslab_freed++;
		}
	}
	return n;
}

/* a re-open: the old open's slabs are gone with it; those still holding resources stay listed (as
 * stale) until their last resource is put back */
static inline void
om_slab_new_gen(struct om_slabpool *p, uint32_t gen)
{
	for (uint32_t i = 0; i < OM_SLAB_MAX; i++) {
		struct om_slab *s = &p->s[i];
		if (s->h != 0 && s->gen != gen && s->nres == 0) {
			s->h = 0;
			s->cpu = 0;
			p->nslabs--;
		}
	}
}

/* units in use over every slab, and the slabs */
static inline uint64_t
om_slab_used_bytes(const struct om_slabpool *p)
{
	uint64_t u = 0;
	for (uint32_t i = 0; i < OM_SLAB_MAX; i++) {
		u += p->s[i].h ? p->s[i].used : 0;
	}
	return u * OM_SLAB_UNIT;
}

#endif
