/*
 * Event core (evcore.h): event values with waiters, and the per-queue
 * in-order list of commits held back by CPU-side event waits.
 * SPDX-License-Identifier: MIT
 */
#include "evcore.h"

#ifndef NULL
#define NULL ((void *)0)
#endif

int
om_ev_wait(struct om_ev *e, struct om_evw *w)
{
	if (e->value >= w->target) {
		w->value = e->value;
		return 1;
	}
	w->next = NULL;
	struct om_evw **p = &e->waiters;
	while (*p) {
		p = &(*p)->next;
	}
	*p = w;
	e->nwaiters++;
	return 0;
}

struct om_evw *
om_ev_set(struct om_ev *e, uint64_t v)
{
	e->value = v;
	struct om_evw *out = NULL, **ot = &out;
	for (struct om_evw **p = &e->waiters; *p;) {
		struct om_evw *w = *p;
		if (v >= w->target) {
			*p = w->next;
			e->nwaiters--;
			w->next = NULL;
			w->value = v;
			*ot = w;
			ot = &w->next;
		} else {
			p = &w->next;
		}
	}
	return out;
}

struct om_evw *
om_ev_take_all(struct om_ev *e)
{
	struct om_evw *out = e->waiters;
	e->waiters = NULL;
	e->nwaiters = 0;
	return out;
}

void
om_ev_run(struct om_evw *list, void (*free_fn)(void *))
{
	while (list) {
		struct om_evw *n = list->next;
		list->fn(list->ctx, list->value);
		free_fn(list);
		list = n;
	}
}

void
om_ev_drop(struct om_evw *list, void (*free_fn)(void *))
{
	while (list) {
		struct om_evw *n = list->next;
		if (list->drop) {
			list->drop(list->ctx);
		}
		free_fn(list);
		list = n;
	}
}

void
om_dcl_init(struct om_dcl *l)
{
	l->head = NULL;
	l->tail = &l->head;
	l->n = 0;
}

int
om_dcl_blocked(const struct om_dcl *l, const void *queue)
{
	for (const struct om_dc *d = l->head; d; d = d->next) {
		if (d->queue == queue) {
			return 1;
		}
	}
	return 0;
}

void
om_dcl_add(struct om_dcl *l, struct om_dc *d)
{
	d->next = NULL;
	*l->tail = d;
	l->tail = &d->next;
	l->n++;
}

/* an earlier entry than STOP on D's queue is still in the list */
static int
earlier_on_queue(const struct om_dcl *l, const struct om_dc *stop)
{
	for (const struct om_dc *e = l->head; e && e != stop; e = e->next) {
		if (e->queue == stop->queue) {
			return 1;
		}
	}
	return 0;
}

struct om_dc *
om_dcl_release(struct om_dcl *l)
{
	struct om_dc *out = NULL, **ot = &out;
	for (struct om_dc **p = &l->head; *p;) {
		struct om_dc *d = *p;
		/* entries before d that stay are exactly the held ones: an earlier one on d's queue blocks d */
		if (d->unmet == 0 && !earlier_on_queue(l, d)) {
			*p = d->next;
			l->n--;
			d->next = NULL;
			*ot = d;
			ot = &d->next;
		} else {
			p = &d->next;
		}
	}
	l->tail = &l->head;
	while (*l->tail) {
		l->tail = &(*l->tail)->next;
	}
	return out;
}
