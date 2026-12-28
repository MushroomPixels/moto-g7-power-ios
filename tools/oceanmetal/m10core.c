/*
 * M10 core: in-order scheduling of command buffers over asynchronous GPU
 * submits, and the indirect buffer ring (m10core.h, docs/metal-m10.md).
 *
 * Rules (each job = one committed command buffer, segments in encode order):
 *   1. Jobs start in commit order: job N+1 starts nothing before every
 *      segment of job N has started (pump_at).
 *   2. A GPU segment starts (is submitted) as soon as rule 1 allows and
 *      can_start agrees; the GPU runs submits in order, so it needs no wait.
 *   3. A CPU segment starts only when its job is the oldest unfinished job
 *      (every earlier job retired: their GPU work is done and post-processed)
 *      and the job's own GPU work so far has finished; post_gpu runs first.
 *      Until then the pump stops there, and so do all later jobs (rule 1).
 *   4. A job retires when fully started and its fence (its last submit, or
 *      the device's last submit before it when it has none) has passed, in
 *      commit order; post_gpu runs before retired.
 *   5. After a failure (submit error, or the kernel aborted a submit) the
 *      job's remaining segments are skipped; it still retires in order.
 * SPDX-License-Identifier: MIT
 */
#include "m10core.h"

void
om_sched_init(struct om_sched *s, const struct om_sched_ops *ops, void *ctx)
{
	s->ops = ops;
	s->ctx = ctx;
	s->head = 0;
	s->tail = &s->head;
	s->pump_at = 0;
	s->last_seq = s->done = 0;
	s->any = s->done_valid = 0;
	s->njobs = 0;
}

int
om_sched_seq_done(const struct om_sched *s, uint32_t seq)
{
	return s->done_valid && om_seq_ge(s->done, seq);
}

static void
note_done(struct om_sched *s, uint32_t done)
{
	if (!s->done_valid || om_seq_ge(done, s->done)) {
		s->done = done;
		s->done_valid = 1;
	}
}

/* the outcome of J's latest submit: 1 known (and recorded), 0 still running */
static int
check_job(struct om_sched *s, struct om_job *j)
{
	uint32_t res = OM_WAIT_BUSY, done = 0;
	if (s->ops->wait(s->ctx, j->last_seq, 0, &res, &done) != 0) {
		j->failed = 1;  /* the fence is unknown to the kernel: give up on it */
		if (!j->err) {
			j->err = 1;
		}
		j->unchecked = 0;
		j->need_post = 1;
		return 1;
	}
	note_done(s, done);
	if (res == OM_WAIT_BUSY) {
		return 0;
	}
	if (res == OM_WAIT_ABORTED) {
		j->failed = j->aborted = 1;
	}
	j->unchecked = 0;
	j->need_post = 1;
	return 1;
}

void
om_sched_pump(struct om_sched *s)
{
	for (struct om_job *j = s->pump_at; j; j = j->next) {
		while (j->cur < j->nseg) {
			const struct om_seg *sg = &j->seg[j->cur];
			if (j->failed) {
				j->cur = j->nseg;       /* rule 5 */
				break;
			}
			if (sg->kind == OM_SEG_GPU) {
				if (sg->to <= sg->from) {
					j->cur++;
					continue;
				}
				/* checked before the job's first submit only: later jobs cannot start
				 * before this one, so nothing can take its resources afterwards */
				if (!j->has_gpu && s->ops->can_start && !s->ops->can_start(s->ctx, j)) {
					return;
				}
				uint32_t seq = 0;
				int e = s->ops->submit(s->ctx, j, sg, &seq);
				if (e) {
					j->failed = 1;
					j->err = e;
				} else {
					j->last_seq = seq;
					j->has_gpu = 1;
					j->unchecked = 1;
					s->last_seq = seq;
					s->any = 1;
				}
				j->cur++;
				continue;
			}
			/* CPU segment: rule 3 */
			if (j != s->head) {
				return;
			}
			if (j->unchecked && !check_job(s, j)) {
				return;
			}
			if (j->need_post) {
				s->ops->post_gpu(s->ctx, j);
				j->need_post = 0;
			}
			if (!j->failed) {
				s->ops->cpu(s->ctx, j, sg);
			}
			j->cur++;
		}
		if (!j->full) {
			j->full = 1;
			j->has_seq = s->any;
			j->seq = j->has_gpu ? j->last_seq : s->last_seq;
			if (s->ops->scheduled) {
				s->ops->scheduled(s->ctx, j);
			}
		}
		s->pump_at = j->next;
	}
}

void
om_sched_add(struct om_sched *s, struct om_job *j)
{
	j->next = 0;
	j->cur = 0;
	j->full = 0;
	j->has_gpu = j->has_seq = j->unchecked = j->need_post = 0;
	*s->tail = j;
	s->tail = &j->next;
	s->njobs++;
	if (s->pump_at == 0) {
		s->pump_at = j;
	}
	om_sched_pump(s);
}

int
om_sched_wait_target(const struct om_sched *s, uint32_t *seq)
{
	const struct om_job *j = s->head;
	if (j == 0) {
		return -1;
	}
	if (j->unchecked) {
		*seq = j->last_seq;     /* its own GPU work (a CPU step or its retirement waits for it) */
		return 1;
	}
	if (j->full && j->has_seq && !om_sched_seq_done(s, j->seq)) {
		*seq = j->seq;
		return 1;
	}
	return 0;
}

void
om_sched_waited(struct om_sched *s, uint32_t seq, int r, uint32_t result, uint32_t done)
{
	struct om_job *j = s->head;
	int mine = j && j->unchecked && j->last_seq == seq;
	if (r != 0) {
		if (mine) {
			j->failed = 1;
			if (!j->err) {
				j->err = 1;
			}
			j->unchecked = 0;
			j->need_post = 1;
		} else {
			note_done(s, seq);      /* not ours to fail: do not wait on it again */
		}
		return;
	}
	note_done(s, done);
	if (mine && result != OM_WAIT_BUSY) {
		if (result == OM_WAIT_ABORTED) {
			j->failed = j->aborted = 1;
		}
		j->unchecked = 0;
		j->need_post = 1;
	}
}

struct om_job *
om_sched_collect(struct om_sched *s)
{
	struct om_job *out = 0, **ot = &out;
	struct om_job *j;
	while ((j = s->head) != 0 && j->full) {
		if (j->unchecked && !check_job(s, j)) {
			break;
		}
		if (!j->has_gpu && j->has_seq && !om_sched_seq_done(s, j->seq)) {
			uint32_t res = OM_WAIT_BUSY, done = 0;
			if (s->ops->wait(s->ctx, j->seq, 0, &res, &done) != 0) {
				note_done(s, j->seq);
			} else {
				note_done(s, done);
				if (res == OM_WAIT_BUSY) {
					break;
				}
				if (!om_sched_seq_done(s, j->seq)) {
					note_done(s, j->seq);   /* aborted: finished as far as ordering goes */
				}
			}
		}
		if (j->need_post) {
			s->ops->post_gpu(s->ctx, j);
			j->need_post = 0;
		}
		s->ops->retired(s->ctx, j);
		s->head = j->next;
		if (s->head == 0) {
			s->tail = &s->head;
		}
		if (s->pump_at == j) {
			s->pump_at = j->next;
		}
		s->njobs--;
		j->next = 0;
		*ot = j;
		ot = &j->next;
	}
	return out;
}

/* ------------------------------------------------------------ SUBMIT2 resource lists */

int
om_reslist_build(const struct om_resin *in, uint32_t n, struct om_resent *out, uint32_t max)
{
	uint32_t k = 0;
	for (uint32_t i = 0; i < n; i++) {
		if (!in[i].import || in[i].handle == 0) {
			continue;
		}
		uint32_t f = OM_RES_READ | (in[i].written ? OM_RES_WRITE : 0u);
		uint32_t e = 0;
		while (e < k && out[e].handle != in[i].handle) {
			e++;
		}
		if (e < k) {
			out[e].flags |= f;
			continue;
		}
		if (k >= max) {
			return -1;
		}
		out[k].handle = in[i].handle;
		out[k].flags = f;
		k++;
	}
	return (int)k;
}

int
om_submit_return_early(uint32_t api, uint32_t nsubmit, uint32_t nsubmit2, int failed, const struct om_resin *in,
                       uint32_t n)
{
	if (api < 3 || nsubmit2 != nsubmit || failed) {
		return 0;
	}
	for (uint32_t i = 0; i < n; i++) {
		if (in[i].surf && in[i].written && !in[i].import) {
			return 0;
		}
	}
	return 1;
}

/* ------------------------------------------------------------ indirect buffer ring */

void
om_ibring_init(struct om_ibring *r, uint64_t size)
{
	r->size = size & ~63ull;
	r->head = 0;
	r->first = r->n = 0;
}

static void
ibr_pop(struct om_ibring *r)
{
	r->first = (r->first + 1) % OM_IBR_MAXREC;
	r->n--;
}

int64_t
om_ibring_alloc(struct om_ibring *r, uint64_t len, om_ibr_wait_fn wait, void *ctx)
{
	len = (len + 63) & ~63ull;
	if (len == 0 || len > r->size) {
		return -1;
	}
	while (r->n && wait(ctx, r->rec[r->first].seq, 0) == 1) {
		ibr_pop(r);
	}
	for (;;) {
		if (r->n == 0) {
			r->head = 0;
			return 0;
		}
		if (r->n < OM_IBR_MAXREC) {
			uint64_t tail = r->rec[r->first].start;
			if (r->head > tail) {           /* live: [tail, head); free: [head, size) and [0, tail) */
				if (r->head + len <= r->size) {
					return (int64_t)r->head;
				}
				if (len <= tail) {
					return 0;
				}
			} else if (r->head + len <= tail) {     /* wrapped: free [head, tail) */
				return (int64_t)r->head;
			}
		}
		if (wait(ctx, r->rec[r->first].seq, 1) < 0) {
			return -1;
		}
		ibr_pop(r);
	}
}

void
om_ibring_push(struct om_ibring *r, uint64_t off, uint64_t len, uint32_t seq)
{
	len = (len + 63) & ~63ull;
	uint32_t i = (r->first + r->n) % OM_IBR_MAXREC;
	r->rec[i].start = off;
	r->rec[i].end = off + len;
	r->rec[i].seq = seq;
	r->n++;
	r->head = off + len;
}
