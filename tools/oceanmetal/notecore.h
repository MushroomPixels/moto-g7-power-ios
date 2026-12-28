/*
 * The bookkeeping behind om_note (oceanmetal.c): which calls of our methods
 * to log (the first call of a selector, and each new caller, up to four
 * callers per selector), kept cheap because every method of every OceanMetal
 * object notes its call, the render encoder's setters and draws included.
 *
 * Before (boot 103): a linear search of up to 2048 entries under the table
 * lock, and for every call a frame walk that called dladdr() on each return
 * address to skip the "plumbing" images (libobjc, CoreFoundation, OceanMetal)
 * - dladdr takes dyld's loader lock and looks up the nearest symbol, several
 * times per Metal call.
 *
 * Now:
 *   - entries are found through an open-addressing hash of (selector, kind);
 *   - an entry whose four caller slots are full can log nothing more, so its
 *     calls only count (no frame walk at all);
 *   - the plumbing test of a return address is cached by address (lock-free,
 *     classified once), and the decision needs only the first non-plumbing
 *     caller; the second one is looked up only for a line that is logged.
 * The logging decisions are the old ones exactly (note-host.c checks them
 * against a transcription of the old code).
 *
 * Header-only, no libc: included by oceanmetal.c (freestanding, runtime.h
 * types) and note-host.c (host cc, <stdint.h>).
 * SPDX-License-Identifier: MIT
 */
#ifndef OM_NOTECORE_H
#define OM_NOTECORE_H

#define ONC_CALLERS 4
#define ONC_MAX_ENT 2048
#define ONC_HASH 4096u          /* power of two, > ONC_MAX_ENT */
#define ONC_PCS 2048u           /* cached return addresses (power of two) */
#define ONC_PROBE 16u

struct onc_ent {
	const void *sel;
	uint8_t orig;
	uint8_t kind;
	uint32_t size;
	uint32_t calls;
	uintptr_t callers[ONC_CALLERS];
};

/* the table (caller's lock around onc_find / onc_count) */
struct onc_tab {
	struct onc_ent ent[ONC_MAX_ENT];
	uint32_t n;
	uint16_t idx[ONC_HASH];         /* 0 empty, else entry index + 1 */
};

static inline uint32_t
onc_hash(const void *sel, int orig)
{
	uint64_t k = (uint64_t)(uintptr_t)sel ^ ((uint64_t)(unsigned)orig << 56);
	k ^= k >> 29;
	k *= 0xbf58476d1ce4e5b9ull;
	k ^= k >> 32;
	return (uint32_t)k & (ONC_HASH - 1u);
}

/* the entry of (SEL, ORIG), made when CREATE; NULL when absent (or the table is full) */
static inline struct onc_ent *
onc_find(struct onc_tab *t, const void *sel, int orig, int create)
{
	uint32_t h = onc_hash(sel, orig);
	for (uint32_t i = 0; i < ONC_HASH; i++, h = (h + 1u) & (ONC_HASH - 1u)) {
		uint32_t v = t->idx[h];
		if (v == 0) {
			if (!create || t->n >= ONC_MAX_ENT) {
				return (struct onc_ent *)0;
			}
			struct onc_ent *e = &t->ent[t->n++];
			e->sel = sel;
			e->orig = (uint8_t)orig;
			e->kind = 0;
			e->size = 0;
			e->calls = 0;
			for (int k = 0; k < ONC_CALLERS; k++) {
				e->callers[k] = 0;
			}
			t->idx[h] = (uint16_t)t->n;
			return e;
		}
		struct onc_ent *e = &t->ent[v - 1u];
		if (e->sel == sel && e->orig == (uint8_t)orig) {
			return e;
		}
	}
	return (struct onc_ent *)0;
}

/* nothing about this entry can be logged any more: every caller slot is taken */
static inline int
onc_full(const struct onc_ent *e)
{
	for (int k = 0; k < ONC_CALLERS; k++) {
		if (e->callers[k] == 0) {
			return 0;
		}
	}
	return e->calls != 0;
}

/* count a call from WHO (0: no non-plumbing caller found); *FIRST / *NEWCALLER as the old om_note.
 * E NULL (table full): log everything, as before */
static inline uint32_t
onc_count(struct onc_ent *e, uintptr_t who, int *first, int *newcaller)
{
	*first = 0;
	*newcaller = 0;
	if (e == (struct onc_ent *)0) {
		*first = 1;
		return 0;
	}
	uint32_t calls = ++e->calls;
	*first = calls == 1;
	if (who) {
		int known = 0, slot = -1;
		for (int i = 0; i < ONC_CALLERS; i++) {
			if (e->callers[i] == who) {
				known = 1;
			} else if (e->callers[i] == 0 && slot < 0) {
				slot = i;
			}
		}
		if (!known && slot >= 0) {
			e->callers[slot] = who;
			*newcaller = !*first;
		}
	}
	return calls;
}

/* return address -> plumbing image or not, classified once (lock-free: a slot holds pc | 1 for
 * plumbing, pc | 2 for not; return addresses are 4-byte aligned) */
struct onc_pcache {
	uintptr_t slot[ONC_PCS];
	uint32_t classified;    /* calls of the classifier (dladdr), for the perf counters */
};

static inline int
onc_plumbing(struct onc_pcache *c, uintptr_t pc, int (*classify)(uintptr_t pc))
{
	uint64_t k = (uint64_t)pc * 0x9e3779b97f4a7c15ull;
	uint32_t h = (uint32_t)(k >> 40) & (ONC_PCS - 1u);
	for (uint32_t i = 0; i < ONC_PROBE; i++, h = (h + 1u) & (ONC_PCS - 1u)) {
		uintptr_t v = __atomic_load_n(&c->slot[h], __ATOMIC_RELAXED);
		if (v == 0) {
			int p = classify(pc) != 0;
			__atomic_fetch_add(&c->classified, 1u, __ATOMIC_RELAXED);
			uintptr_t want = (pc & ~(uintptr_t)3) | (p ? 1u : 2u), zero = 0;
			if (!__atomic_compare_exchange_n(&c->slot[h], &zero, want, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED) &&
			    (zero & ~(uintptr_t)3) != (pc & ~(uintptr_t)3)) {
				/* another address took the slot meanwhile: uncached this time */
			}
			return p;
		}
		if ((v & ~(uintptr_t)3) == (pc & ~(uintptr_t)3)) {
			return (v & 1u) != 0;
		}
	}
	__atomic_fetch_add(&c->classified, 1u, __ATOMIC_RELAXED);
	return classify(pc) != 0;       /* the probe run is full: not cached */
}

#endif
