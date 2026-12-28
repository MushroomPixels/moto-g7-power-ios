/*
 * Host check of notecore.h (om_note's bookkeeping, oceanmetal.c) against a
 * transcription of the om_note it replaced (boot 103: linear entry search,
 * dladdr on every return address of every call):
 *   - random calls (selectors x kinds, random frame chains of plumbing and
 *     non-plumbing return addresses) through both: the same decision for
 *     every call (log or not, first call or new caller, the call number, the
 *     two callers a logged line names);
 *   - the classifier (dladdr on the phone) calls per om_note both ways, and
 *     the host time of both.
 * Built and run by check.sh:  cc -O1 -I tools/oceanmetal note-host.c
 * SPDX-License-Identifier: MIT
 */
#define _POSIX_C_SOURCE 200809L
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "notecore.h"

/* ---- the old om_note, transcribed (oceanmetal.c before) */
#define OM_CALLERS 4
#define OM_MAX_ENT 2048
struct ent {
	const void *sel;
	uint8_t orig;
	uint32_t calls;
	uintptr_t callers[OM_CALLERS];
};
static struct ent g_ent[OM_MAX_ENT];
static uint32_t g_nent;

static struct ent *
ent_find(const void *sel, int orig)
{
	for (uint32_t i = 0; i < g_nent; i++) {
		if (g_ent[i].sel == sel && g_ent[i].orig == orig) {
			return &g_ent[i];
		}
	}
	if (g_nent >= OM_MAX_ENT) {
		return NULL;
	}
	struct ent *e = &g_ent[g_nent++];
	memset(e, 0, sizeof(*e));
	e->sel = sel;
	e->orig = (uint8_t)orig;
	return e;
}

/* frames: return addresses, innermost first; plumbing(pc): a pure function of pc */
static uint64_t g_classify_old, g_classify_new;
static int
plumbing_pc(uintptr_t pc)
{
	return ((pc >> 2) * 2654435761u >> 7) % 3 != 0;        /* two in three are plumbing */
}
static int classify_old(uintptr_t pc) { g_classify_old++; return plumbing_pc(pc); }
static int classify_new(uintptr_t pc) { g_classify_new++; return plumbing_pc(pc); }

static int
walk(const uintptr_t *fr, int nfr, uintptr_t *out, int max, int (*pl)(uintptr_t), struct onc_pcache *pc)
{
	int n = 0;
	for (int i = 0; i < nfr && n < max; i++) {
		int p = pc ? onc_plumbing(pc, fr[i], pl) : pl(fr[i]);
		if (!p) {
			out[n++] = fr[i];
		}
	}
	return n;
}

struct dec {
	int log, first, newcaller;
	uint32_t calls;
	int nwho;
	uintptr_t who[2];
};

static struct dec
old_note(const void *sel, int orig, const uintptr_t *fr, int nfr)
{
	struct dec d;
	memset(&d, 0, sizeof(d));
	d.nwho = walk(fr, nfr, d.who, 2, classify_old, NULL);
	struct ent *e = ent_find(sel, orig);
	if (e) {
		d.calls = ++e->calls;
		d.first = d.calls == 1;
		if (d.nwho > 0) {
			int known = 0, slot = -1;
			for (int i = 0; i < OM_CALLERS; i++) {
				if (e->callers[i] == d.who[0]) {
					known = 1;
				} else if (e->callers[i] == 0 && slot < 0) {
					slot = i;
				}
			}
			if (!known && slot >= 0) {
				e->callers[slot] = d.who[0];
				d.newcaller = !d.first;
			}
		}
	} else {
		d.first = 1;
	}
	d.log = d.first || d.newcaller;
	if (!d.log) {
		d.nwho = 0;
	}
	return d;
}

/* ---- the new one (oceanmetal.c om_note, the same steps) */
static struct onc_tab g_tab;
static struct onc_pcache g_pc;

static struct dec
new_note(const void *sel, int orig, const uintptr_t *fr, int nfr)
{
	struct dec d;
	memset(&d, 0, sizeof(d));
	struct onc_ent *e = onc_find(&g_tab, sel, orig, 1);
	if (e && onc_full(e)) {
		e->calls++;
		return d;
	}
	d.nwho = walk(fr, nfr, d.who, 1, classify_new, &g_pc);
	e = onc_find(&g_tab, sel, orig, 1);
	d.calls = onc_count(e, d.nwho > 0 ? d.who[0] : 0, &d.first, &d.newcaller);
	d.log = d.first || d.newcaller;
	if (!d.log) {
		d.nwho = 0;
		d.calls = 0;
		return d;
	}
	d.nwho = walk(fr, nfr, d.who, 2, classify_new, &g_pc);
	return d;
}

static double
now_s(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + t.tv_nsec * 1e-9;
}

int
main(void)
{
	enum { NSEL = 400, NPC = 600, NCALL = 400000 };
	static uintptr_t pcs[NPC];
	srand(1);
	for (int i = 0; i < NPC; i++) {
		pcs[i] = 0x100000000ull + (uintptr_t)(rand() % 0x400000) * 4u;
	}
	/* a call's frames: chosen per (selector, call site) from a small set, so callers repeat as in
	 * a real process (a few sites per selector), with occasional new ones */
	static uintptr_t fr[NCALL][6];
	static int nfr[NCALL], sel[NCALL], orig[NCALL];
	for (int c = 0; c < NCALL; c++) {
		sel[c] = rand() % 64 == 0 ? rand() % NSEL : rand() % 40;        /* a hot set, as the encoder's setters */
		orig[c] = 1 + (rand() % 16 == 0 ? rand() % 6 : 0);
		int site = rand() % (rand() % 8 == 0 ? 12 : 3);
		nfr[c] = 1 + (sel[c] + site) % 6;
		for (int k = 0; k < nfr[c]; k++) {
			fr[c][k] = pcs[(sel[c] * 7 + site * 13 + k * 31) % NPC];
		}
	}
	int bad = 0;
	uint32_t logged = 0;
	for (int c = 0; c < NCALL; c++) {
		const void *s = (const void *)(uintptr_t)(0x7000000000ull + (uint64_t)sel[c] * 24u);
		struct dec a = old_note(s, orig[c], fr[c], nfr[c]);
		struct dec b = new_note(s, orig[c], fr[c], nfr[c]);
		if (!a.log) {
			a.calls = 0;
		}
		if (a.log != b.log || a.first != b.first || a.newcaller != b.newcaller || a.calls != b.calls ||
		    a.nwho != b.nwho || (a.nwho > 0 && a.who[0] != b.who[0]) || (a.nwho > 1 && a.who[1] != b.who[1])) {
			if (bad++ < 5) {
				printf("note-host: call %d differs: old log %d first %d new %d calls %u who %d, new log %d first %d "
				       "new %d calls %u who %d\n", c, a.log, a.first, a.newcaller, a.calls, a.nwho, b.log, b.first,
				    b.newcaller, b.calls, b.nwho);
			}
		}
		logged += a.log;
	}
	uint64_t co = g_classify_old, cn = g_classify_new;
	/* the call counts the table keeps */
	for (int i = 0; i < NSEL && !bad; i++) {
		for (int o = 1; o <= 6; o++) {
			const void *s = (const void *)(uintptr_t)(0x7000000000ull + (uint64_t)i * 24u);
			struct onc_ent *e = onc_find(&g_tab, s, o, 0);
			uint32_t want = 0;
			for (uint32_t k = 0; k < g_nent; k++) {
				if (g_ent[k].sel == s && g_ent[k].orig == o) {
					want = g_ent[k].calls;
				}
			}
			if ((e ? e->calls : 0) != want) {
				printf("note-host: selector %d kind %d: %u calls counted, want %u\n", i, o, e ? e->calls : 0, want);
				bad++;
			}
		}
	}
	/* host time per call, both ways (the phone's dladdr is far dearer than this classifier) */
	double t0 = now_s();
	for (int r = 0; r < 4; r++) {
		g_nent = 0;
		for (int c = 0; c < NCALL; c++) {
			(void)old_note((const void *)(uintptr_t)(0x7000000000ull + (uint64_t)sel[c] * 24u), orig[c], fr[c], nfr[c]);
		}
	}
	double t1 = now_s();
	for (int r = 0; r < 4; r++) {
		memset(&g_tab, 0, sizeof(g_tab));
		for (int c = 0; c < NCALL; c++) {
			(void)new_note((const void *)(uintptr_t)(0x7000000000ull + (uint64_t)sel[c] * 24u), orig[c], fr[c], nfr[c]);
		}
	}
	double t2 = now_s();
	printf("note-host: %d calls, %u logged, decisions %s; classifier (dladdr) calls per om_note: old %.2f, new %.5f; "
	       "host ns per om_note (without dladdr's own cost): old %.0f, new %.0f\n", NCALL, logged,
	    bad ? "DIFFER" : "identical", (double)co / NCALL, (double)cn / NCALL,
	    (t1 - t0) * 1e9 / (4.0 * NCALL), (t2 - t1) * 1e9 / (4.0 * NCALL));
	printf(bad ? "note-host: FAILED\n" : "note-host: ok\n");
	return bad ? 1 : 0;
}
