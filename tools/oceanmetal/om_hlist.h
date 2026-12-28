/*
 * A command buffer's scheduled / completed handler list (cmdbuf.c): any
 * number of blocks, in the order added (Metal has no limit; boot 115 dropped
 * 130 handlers at the old fixed 16). The first OM_HLIST_INLINE live in the
 * command buffer itself, so the usual one or two handlers cost no malloc;
 * past that the list moves to a malloc'ed array that doubles. The caller
 * holds its lock around push and take; malloc / free come from the includer
 * (runtime.h in the bundle, <stdlib.h> in hlist-host.c, which checks this).
 * SPDX-License-Identifier: MIT
 */
#ifndef OM_HLIST_H
#define OM_HLIST_H
#include <stdint.h>
#include <stddef.h>

#define OM_HLIST_INLINE 4u

struct om_hlist {
	void **v;               /* inl, or malloc'ed (cap > OM_HLIST_INLINE) */
	uint32_t n, cap;
	void *inl[OM_HLIST_INLINE];
};

static inline void
om_hlist_init(struct om_hlist *l)
{
	l->v = l->inl;
	l->n = 0;
	l->cap = OM_HLIST_INLINE;
}

/* a zeroed (calloc'ed) list is an empty one too */
static inline void **om_hlist_items(struct om_hlist *l) { return l->v ? l->v : l->inl; }

/* append P; 0 only when the array cannot grow (out of memory) */
static inline int
om_hlist_push(struct om_hlist *l, void *p)
{
	if (l->v == NULL) {
		om_hlist_init(l);
	}
	if (l->n == l->cap) {
		uint32_t cap = l->cap * 2u;
		void **nv = malloc((size_t)cap * sizeof(void *));
		if (nv == NULL) {
			return 0;
		}
		for (uint32_t i = 0; i < l->n; i++) {
			nv[i] = l->v[i];
		}
		if (l->v != l->inl) {
			free(l->v);
		}
		l->v = nv;
		l->cap = cap;
	}
	l->v[l->n++] = p;
	return 1;
}

/* move everything in L to OUT (uninitialised), in order; L is empty afterwards (and keeps no
 * array: a list taken once per command buffer needs none again). om_hlist_free(OUT) after use. */
static inline void
om_hlist_take(struct om_hlist *l, struct om_hlist *out)
{
	if (l->v == NULL || l->v == l->inl) {
		om_hlist_init(out);
		out->n = l->v ? l->n : 0;
		for (uint32_t i = 0; i < out->n; i++) {
			out->inl[i] = l->inl[i];
		}
	} else {
		out->v = l->v;
		out->n = l->n;
		out->cap = l->cap;
	}
	om_hlist_init(l);
}

static inline void
om_hlist_free(struct om_hlist *l)
{
	if (l->v && l->v != l->inl) {
		free(l->v);
	}
	om_hlist_init(l);
}

#endif
