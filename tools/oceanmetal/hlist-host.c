/*
 * Host check of om_hlist.h, the command buffer's handler lists (cmdbuf.c
 * cb_add_handler / run_handlers): any number of handlers, run in the order
 * added, none lost or run twice across takes (scheduled, then completed, then
 * handlers added after the point was reached), no malloc for the first
 * OM_HLIST_INLINE, every array freed, and an allocation failure reported
 * instead of a lost or corrupted list. Boot 115 dropped 130 handlers at the
 * old limit of 16 per command buffer.
 *   cc -O1 -Wall -Wextra -Werror -I tools/oceanmetal tools/oceanmetal/hlist-host.c && ./a.out
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>

static long g_live, g_mallocs;
static int g_fail_next;

static void *
t_malloc(size_t n)
{
	if (g_fail_next) {
		g_fail_next = 0;
		return NULL;
	}
	g_live++;
	g_mallocs++;
	return malloc(n);
}

static void
t_free(void *p)
{
	if (p) {
		g_live--;
	}
	free(p);
}

#define malloc t_malloc
#define free t_free
#include "om_hlist.h"
#undef malloc
#undef free

static int g_bad;

static void
check(int ok, const char *what)
{
	if (!ok) {
		printf("  WRONG: %s\n", what);
		g_bad = 1;
	}
}

/* the "blocks" are tagged integers: run() checks they come in order */
static uint32_t g_next_run;

static void
run(struct om_hlist *l)
{
	struct om_hlist t;
	om_hlist_take(l, &t);
	void **v = om_hlist_items(&t);
	for (uint32_t i = 0; i < t.n; i++) {
		uintptr_t tag = (uintptr_t)v[i];
		if (tag != g_next_run) {
			printf("  WRONG: handler %lu ran where %u was due\n", (unsigned long)tag, g_next_run);
			g_bad = 1;
		}
		g_next_run = (uint32_t)tag + 1;
	}
	om_hlist_free(&t);
}

int
main(void)
{
	/* a calloc'ed command buffer: zeroed lists */
	struct om_hlist *done = calloc(1, sizeof(*done));
	check(done && om_hlist_items(done) == done->inl && done->n == 0, "a zeroed list is empty");
	run(done);
	check(g_next_run == 0, "an empty zeroed list runs nothing");

	/* the usual frame: one or two handlers, no malloc */
	for (uintptr_t i = 0; i < OM_HLIST_INLINE; i++) {
		check(om_hlist_push(done, (void *)i), "push (inline)");
	}
	check(g_mallocs == 0, "the first OM_HLIST_INLINE handlers need no malloc");
	run(done);
	check(g_next_run == OM_HLIST_INLINE, "inline handlers all ran");

	/* CoreAnimation's busy frames: far more than the old 16 */
	uint32_t base = g_next_run;
	for (uint32_t i = 0; i < 1000; i++) {
		check(om_hlist_push(done, (void *)(uintptr_t)(base + i)), "push (grown)");
	}
	check(done->n == 1000, "1000 handlers kept (the old list dropped all past 16)");
	run(done);
	check(g_next_run == base + 1000, "1000 handlers ran once each, in order");
	check(g_live == 0, "the grown array is freed after the take");

	/* added after the point was reached: each dispatch takes what is there */
	base = g_next_run;
	for (uint32_t k = 0; k < 40; k++) {
		for (uint32_t i = 0; i <= k % 7; i++) {
			check(om_hlist_push(done, (void *)(uintptr_t)base++), "push (late)");
		}
		if (k % 3 == 2) {
			run(done);
		}
	}
	run(done);
	check(g_next_run == base, "late handlers: every one ran, in order, across takes");

	/* allocation failure while growing: reported, nothing lost or reordered */
	base = g_next_run;
	for (uint32_t i = 0; i < OM_HLIST_INLINE; i++) {
		(void)om_hlist_push(done, (void *)(uintptr_t)(base + i));
	}
	g_fail_next = 1;
	check(!om_hlist_push(done, (void *)(uintptr_t)0xdead), "a failed grow returns 0");
	check(om_hlist_push(done, (void *)(uintptr_t)(base + OM_HLIST_INLINE)), "the next push grows");
	run(done);
	check(g_next_run == base + OM_HLIST_INLINE + 1, "after a failed grow the list is intact");

	/* dealloc of a command buffer that never fired: the array goes */
	for (uintptr_t i = 0; i < 100; i++) {
		(void)om_hlist_push(done, (void *)i);
	}
	om_hlist_free(done);
	check(done->n == 0 && g_live == 0, "free empties the list and frees the array");
	free(done);
	printf("handler lists (om_hlist.h): any number, in order, no malloc for <= %u, failures reported: %s\n",
	    OM_HLIST_INLINE, g_bad ? "FAILED" : "ok");
	return g_bad;
}
