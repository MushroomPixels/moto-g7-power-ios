/*
 * Host check of evcore.c (run by check.sh): event values and waiters, and
 * the held-commit list events.c drives for encodeWaitForEvent:.
 *   - waiters are reached exactly when value >= target, run once, in the order
 *     added; one already reached is not queued; setting a lower value reaches
 *     nothing; take_all hands every remaining waiter to drop;
 *   - randomised rounds: command buffers on 3 queues, each waiting for 0-3
 *     (event, value) pairs, committed in between random event sets the way
 *     events.c does it (the held commit counts its unmet waits, a reached
 *     waiter decrements and releases). Checked: a commit leaves only when
 *     each of its waits was reached (the value got to it at some point: a
 *     later lower value does not undo that, as on the GPU); per queue, commits leave in commit
 *     order; a commit with no unmet wait and nothing held on its queue is
 *     never held; once every event is at its maximum nothing stays held.
 *   ev-host [ROUNDS]        prints "ev-host: ... ok" lines, exit 1 on a failure
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "evcore.h"

static int g_fail;
#define CHECK(c, ...) do { if (!(c)) { printf("ev-host: FAIL: " __VA_ARGS__); printf("\n"); g_fail = 1; } } while (0)

/* ---- waiters */

static int g_log[64], g_nlog;
static uint64_t g_logv[64];
static void rec_fn(void *ctx, uint64_t v) { g_logv[g_nlog] = v; g_log[g_nlog++] = (int)(intptr_t)ctx; }
static int g_dropped;
static void drop_fn(void *ctx) { (void)ctx; g_dropped++; }

static struct om_evw *
mkw(uint64_t target, int id)
{
	struct om_evw *w = calloc(1, sizeof(*w));
	w->target = target;
	w->fn = rec_fn;
	w->drop = drop_fn;
	w->ctx = (void *)(intptr_t)id;
	return w;
}

static void
test_waiters(void)
{
	struct om_ev e;
	memset(&e, 0, sizeof(e));
	struct om_evw *w0 = mkw(0, 100);
	CHECK(om_ev_wait(&e, w0) == 1, "target 0 on value 0 must be reached at once");
	free(w0);
	CHECK(om_ev_wait(&e, mkw(5, 1)) == 0 && om_ev_wait(&e, mkw(3, 2)) == 0 && om_ev_wait(&e, mkw(5, 3)) == 0 &&
	      om_ev_wait(&e, mkw(9, 4)) == 0, "queued");
	CHECK(e.nwaiters == 4, "4 waiters");
	g_nlog = 0;
	om_ev_run(om_ev_set(&e, 2), free);
	CHECK(g_nlog == 0, "value 2 reaches nothing");
	om_ev_run(om_ev_set(&e, 5), free);
	CHECK(g_nlog == 3 && g_log[0] == 1 && g_log[1] == 2 && g_log[2] == 3 && g_logv[0] == 5, "value 5 reaches 1,2,3 in order");
	CHECK(e.nwaiters == 1, "one left");
	om_ev_run(om_ev_set(&e, 1), free);      /* lower: allowed, reaches nothing */
	CHECK(g_nlog == 3 && e.value == 1, "a lower value reaches nothing");
	struct om_evw *w = mkw(1, 5);
	CHECK(om_ev_wait(&e, w) == 1 && w->value == 1, "reached at once after lowering");
	free(w);
	g_dropped = 0;
	om_ev_drop(om_ev_take_all(&e), free);
	CHECK(g_dropped == 1 && e.nwaiters == 0 && e.waiters == NULL, "take_all drops the rest");
	om_ev_run(om_ev_set(&e, 100), free);
	CHECK(g_nlog == 3, "nothing runs after take_all");
	if (!g_fail) {
		printf("ev-host: waiters (order, reach, lower values, drop): ok\n");
	}
}

/* ---- held commits */

#define NEV 4
#define NQ 3
#define NCB 400

struct cb {
	struct om_dc dc;
	int idx, q, nw;
	int ev[3];
	uint64_t val[3];
	int committed, released, reached;
};

static struct om_ev g_ev[NEV];
static struct om_dcl g_dcl;
static struct cb g_cb[NCB];
static int g_last_rel[NQ];      /* last released cb index per queue */
static int g_nrel;

static void
release_now(void)
{
	for (struct om_dc *d = om_dcl_release(&g_dcl); d; d = d->next) {
		struct cb *c = d->cb;
		CHECK(!c->released, "cb %d released twice", c->idx);
		c->released = 1;
		g_nrel++;
		CHECK(c->reached == c->nw, "cb %d released with %d of its %d waits reached", c->idx, c->reached, c->nw);
		CHECK(c->idx > g_last_rel[c->q], "queue %d: cb %d released after cb %d", c->q, c->idx, g_last_rel[c->q]);
		g_last_rel[c->q] = c->idx;
	}
}

/* the list a set returns runs after the lock is dropped: callbacks take it again (single-threaded here) */
static void
met(void *ctx, uint64_t v)
{
	struct cb *c = ((struct om_dc *)ctx)->cb;
	(void)v;
	c->reached++;
	om_dc_met(ctx);
	release_now();
}

static void
commit(struct cb *c)
{
	c->committed = 1;
	int blocked = om_dcl_blocked(&g_dcl, (void *)(intptr_t)(c->q + 1));
	c->dc.queue = (void *)(intptr_t)(c->q + 1);
	c->dc.cb = c;
	c->dc.unmet = 0;
	for (int i = 0; i < c->nw; i++) {
		struct om_evw *w = calloc(1, sizeof(*w));
		w->target = c->val[i];
		w->fn = met;
		w->ctx = &c->dc;
		c->dc.unmet++;
		if (om_ev_wait(&g_ev[c->ev[i]], w)) {
			c->reached++;
			c->dc.unmet--;
			free(w);
		}
	}
	if (c->dc.unmet == 0 && !blocked) {
		/* goes at once: must be in order with what was released on its queue before */
		CHECK(c->idx > g_last_rel[c->q], "queue %d: cb %d went at once after cb %d", c->q, c->idx, g_last_rel[c->q]);
		g_last_rel[c->q] = c->idx;
		c->released = 1;
		g_nrel++;
		return;
	}
	om_dcl_add(&g_dcl, &c->dc);
}

static void
test_held(unsigned rounds)
{
	unsigned seed = 12345;
#define RND(n) ((seed = seed * 1103515245u + 12345u) >> 8) % (n)
	for (unsigned r = 0; r < rounds; r++) {
		memset(g_ev, 0, sizeof(g_ev));
		memset(g_cb, 0, sizeof(g_cb));
		om_dcl_init(&g_dcl);
		for (int q = 0; q < NQ; q++) {
			g_last_rel[q] = -1;
		}
		g_nrel = 0;
		uint64_t maxv[NEV] = { 0 };
		for (int i = 0; i < NCB; i++) {
			struct cb *c = &g_cb[i];
			c->idx = i;
			c->q = (int)RND(NQ);
			c->nw = RND(4) == 0 ? (int)RND(4) : 0;
			for (int k = 0; k < c->nw; k++) {
				c->ev[k] = (int)RND(NEV);
				c->val[k] = 1 + RND(30);
				if (c->val[k] > maxv[c->ev[k]]) {
					maxv[c->ev[k]] = c->val[k];
				}
			}
			commit(c);
			if (RND(3) == 0) {
				int e = (int)RND(NEV);
				uint64_t v = RND(5) == 0 && g_ev[e].value ? g_ev[e].value - 1 : g_ev[e].value + RND(4);
				om_ev_run(om_ev_set(&g_ev[e], v), free);
			}
		}
		for (int e = 0; e < NEV; e++) {
			om_ev_run(om_ev_set(&g_ev[e], maxv[e] + 1), free);
		}
		CHECK(g_nrel == NCB && g_dcl.n == 0 && g_dcl.head == NULL, "round %u: %d of %d released, %u held", r, g_nrel,
		    NCB, g_dcl.n);
		for (int e = 0; e < NEV; e++) {
			CHECK(g_ev[e].nwaiters == 0, "round %u: event %d has waiters left", r, e);
		}
		if (g_fail) {
			return;
		}
	}
	printf("ev-host: held commits, %u rounds of %d command buffers on %d queues: ok\n", rounds, NCB, NQ);
}

int
main(int argc, char **argv)
{
	unsigned rounds = argc > 1 ? (unsigned)atoi(argv[1]) : 300;
	test_waiters();
	test_held(rounds);
	return g_fail;
}
