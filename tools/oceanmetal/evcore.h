/*
 * Event core: the parts of OceanMetal's MTLEvent / MTLSharedEvent support
 * (events.c, docs/metal-cametallayer.md) that do not touch the Objective-C
 * runtime, so that they build both into the bundle (freestanding, sysinc/)
 * and into the host check ev-host.c:
 *   - om_ev: an event's 64-bit value and the waiters that are not reached
 *     yet (notifyListener:atValue:block:, a command buffer's
 *     encodeWaitForEvent:value:). A waiter is reached when value >= its
 *     target. Setting the value detaches the reached waiters; the caller runs
 *     them after dropping its lock (om_ev_run).
 *   - om_dcl: the command buffers whose commit is held back by
 *     encodeWaitForEvent:value: (CPU-side waits: the GPU work is submitted
 *     once every wait is met). Per command queue, commits leave in commit
 *     order: a command buffer committed behind a held one on the same queue
 *     is held too, even with nothing to wait for, as on the GPU.
 * Every function expects the caller's lock to be held, except om_ev_run.
 * SPDX-License-Identifier: MIT
 */
#ifndef OM_EVCORE_H
#define OM_EVCORE_H

#include <stdint.h>

struct om_evw {
	struct om_evw *next;
	uint64_t target;
	void (*fn)(void *ctx, uint64_t value);  /* reached: VALUE is the event's value then */
	void (*drop)(void *ctx);                /* never reached (the event went away); may be NULL */
	void *ctx;
	uint64_t value;                         /* set when detached */
};

struct om_ev {
	uint64_t value;
	struct om_evw *waiters;                 /* in the order added */
	uint32_t nwaiters;
};

/* Add W. Returns 1 (W not queued: the caller runs it now) when the value is already >= target. */
int om_ev_wait(struct om_ev *e, struct om_evw *w);
/* Set the value (any value: Metal does not make it monotonic); returns the reached waiters, in the
 * order they were added, for om_ev_run. */
struct om_evw *om_ev_set(struct om_ev *e, uint64_t v);
/* Detach every waiter (the event goes away): run their drop functions later with om_ev_drop. */
struct om_evw *om_ev_take_all(struct om_ev *e);
/* Without the lock: call fn (run) or drop (drop) of each waiter of LIST and FREE each node. */
void om_ev_run(struct om_evw *list, void (*free_fn)(void *));
void om_ev_drop(struct om_evw *list, void (*free_fn)(void *));

/* a held commit */
struct om_dc {
	struct om_dc *next;
	void *queue;            /* the command queue: order is kept per queue */
	void *cb;               /* opaque to the core */
	uint32_t unmet;         /* waits not met yet */
};

struct om_dcl {
	struct om_dc *head, **tail;     /* in commit order, all queues */
	uint32_t n;
};

void om_dcl_init(struct om_dcl *l);
/* a commit on QUEUE must be held (another one on QUEUE is held) */
int om_dcl_blocked(const struct om_dcl *l, const void *queue);
void om_dcl_add(struct om_dcl *l, struct om_dc *d);
/* one wait of D is met */
static inline void om_dc_met(struct om_dc *d) { if (d->unmet) { d->unmet--; } }
/* Remove and return (in commit order) every held commit that may go now: no unmet wait, and no
 * earlier held commit on its queue. */
struct om_dc *om_dcl_release(struct om_dcl *l);

#endif
