/*
 * Between events.c and drawable.c (hidden): what a command buffer recorded
 * for the CPU side of events and presents (docs/metal-cametallayer.md).
 * SPDX-License-Identifier: MIT
 */
#ifndef OM_EV_H
#define OM_EV_H
#include "om_obj.h"

enum { EVOP_SIGNAL, EVOP_WAIT, EVOP_PRESENT };
enum { PRESENT_NOW, PRESENT_AT_TIME, PRESENT_AFTER_MIN, PRESENT_OPTIONS };

/* one recorded operation, in encode order; obj and opts are retained */
struct om_evop {
	struct om_evop *next;
	int kind;
	id obj;                 /* the event, or the drawable */
	uint64_t value;         /* SIGNAL / WAIT */
	int how;                /* PRESENT: PRESENT_* */
	double t;               /* PRESENT_AT_TIME / PRESENT_AFTER_MIN */
	id opts;                /* PRESENT_OPTIONS: the options dictionary */
};

/* Record OP on C (takes ownership: freed, and its objects released, on failure). 0 when C is
 * already committed (Metal reports that as a failure; it is logged and ignored here). */
int om_ev_cb_add(struct om_cb *c, struct om_evop *op);
void om_evop_free(struct om_evop *op);

/* drawable.c's present at Scheduled (docs/metal-apps.md section 5): 1 the first time for C (add the
 * scheduled handler once); the drawables C presents, retained into OUT (-1: no record, or more than
 * MAX); every present op of C taken out of its record (NULL: none left, completion has them) */
int om_ev_cb_first_hook(struct om_cb *c);
int om_ev_cb_drawables(struct om_cb *c, id *out, int max);
struct om_evop *om_ev_cb_take_presents(struct om_cb *c);

/* drawable.c */
int om_drawable_init(Class cb);
/* the command buffer of OP completed (OK) or failed: present the drawable (on its completion queue) */
void om_drawable_present(struct om_evop *op, int ok);

#endif
