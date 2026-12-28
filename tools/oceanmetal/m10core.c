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
 *   6. Abort classification: the first job seen aborted after a recovery
 *      held the oldest unfinished submit (Timeout); jobs whose first submit
 *      was queued before that recovery are its victims. A job whose earlier
 *      submit was aborted fails even when its last one ran (a recovery
 *      between its ranges).
 *   7. Watchdog: a head job that waited on one fence for the limit gives up
 *      (expired); later jobs order behind its fence as if it had passed.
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
	s->abort_hi = s->expired_hi = 0;
	s->abort_valid = s->expired_valid = 0;
	s->wd_job = 0;
	s->wd_seq = 0;
	s->wd_since = 0;
	s->naborted = s->nvictims = s->nexpired = 0;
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

/* SEQ no longer holds up later jobs: finished, aborted, or given up on by the watchdog */
static int
seq_passed(const struct om_sched *s, uint32_t seq)
{
	return om_sched_seq_done(s, seq) || (s->expired_valid && om_seq_ge(s->expired_hi, seq));
}

/* the kernel aborted (some of) J's GPU work; DONE: what OGPU_WAIT reported with it (rule 6) */
static void
job_aborted(struct om_sched *s, struct om_job *j, uint32_t done)
{
	if (!j->aborted) {
		int victim = s->abort_valid && om_seq_ge(s->abort_hi, j->first_seq);
		if (!j->fail || j->fail == OM_FAIL_INTERNAL) {
			j->fail = victim ? OM_FAIL_VICTIM : OM_FAIL_TIMEOUT;
		}
		s->naborted++;
		s->nvictims += (uint32_t)victim;
	}
	j->failed = j->aborted = 1;
	if (!s->abort_valid || om_seq_ge(done, s->abort_hi)) {
		s->abort_hi = done;
		s->abort_valid = 1;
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
		job_aborted(s, j, done);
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
				j->seg[j->cur].sent = 0;
				int e = s->ops->submit(s->ctx, j, sg, &seq);
				if (e) {
					j->failed = 1;
					j->err = e;
				} else {
					if (!j->has_gpu) {
						j->first_seq = seq;
					}
					j->nsub++;
					j->seg[j->cur].seq = seq;
					j->seg[j->cur].sent = 1;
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
	j->aborted = j->expired = 0;
	j->first_seq = 0;
	j->nsub = 0;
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
	if (j->full && j->has_seq && !seq_passed(s, j->seq)) {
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
			job_aborted(s, j, done);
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
		if (j->has_gpu && j->nsub > 1 && !j->aborted && !j->expired) {
			/* rule 6: its last submit ran, but an earlier one may have been aborted by a
			 * recovery while the later ones were being queued (the GPU runs meanwhile) */
			for (uint32_t i = 0; i < j->nseg; i++) {
				const struct om_seg *g = &j->seg[i];
				uint32_t res = OM_WAIT_BUSY, done = 0;
				if (g->kind == OM_SEG_GPU && g->sent && g->seq != j->last_seq &&
				    s->ops->wait(s->ctx, g->seq, 0, &res, &done) == 0 && res == OM_WAIT_ABORTED) {
					job_aborted(s, j, done);
					break;
				}
			}
		}
		if (!j->has_gpu && j->has_seq && !seq_passed(s, j->seq)) {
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
		if (s->wd_job == j) {
			s->wd_job = 0;
		}
		s->njobs--;
		j->next = 0;
		*ot = j;
		ot = &j->next;
	}
	return out;
}

int
om_sched_watchdog(struct om_sched *s, uint64_t now_ms, uint64_t limit_ms)
{
	uint32_t seq = 0;
	struct om_job *j = s->head;
	if (om_sched_wait_target(s, &seq) != 1) {
		s->wd_job = 0;
		return 0;
	}
	if (s->wd_job != j || s->wd_seq != seq) {
		s->wd_job = j;
		s->wd_seq = seq;
		s->wd_since = now_ms;
		if (limit_ms) {
			return 0;
		}
	}
	if (now_ms - s->wd_since < limit_ms) {
		return 0;
	}
	if (j->unchecked && j->last_seq == seq) {
		j->failed = j->expired = 1;
		j->fail = OM_FAIL_EXPIRED;
		j->unchecked = 0;
		j->need_post = 1;       /* what it wrote so far, as after an abort */
	}
	if (!s->expired_valid || om_seq_ge(seq, s->expired_hi)) {
		s->expired_hi = seq;
		s->expired_valid = 1;
	}
	s->nexpired++;
	s->wd_job = 0;
	return 1;
}

int
om_job_fail(const struct om_job *j, int bad_kind)
{
	if (!j->failed) {
		return OM_FAIL_NONE;
	}
	if (j->fail) {
		return j->fail;
	}
	if (j->err == 1 && j->nsub == 0) {
		return bad_kind ? bad_kind : OM_FAIL_INTERNAL;
	}
	return om_fail_from_errno(j->err);
}

/* ------------------------------------------------------------ failures as Metal errors */

static const struct {
	long code;
	const char *desc;
} k_fail[OM_FAIL_N] = {
	[OM_FAIL_NONE] = { 0, "No Error (00000000:kIOAccelCommandBufferCallbackErrorNone)" },
	[OM_FAIL_INTERNAL] = { OM_MTLERR_INTERNAL, "Internal Error (00000001:kIOAccelCommandBufferCallbackErrorInternal)" },
	[OM_FAIL_TIMEOUT] = { OM_MTLERR_TIMEOUT, "Caused GPU Timeout Error (00000002:kIOAccelCommandBufferCallbackErrorTimeout)" },
	[OM_FAIL_VICTIM] = { OM_MTLERR_INTERNAL,
	    "Discarded (victim of GPU error/recovery) (00000005:kIOAccelCommandBufferCallbackErrorInnocentVictim)" },
	[OM_FAIL_EXPIRED] = { OM_MTLERR_TIMEOUT, "Caused GPU Timeout Error (00000002:kIOAccelCommandBufferCallbackErrorTimeout)" },
	[OM_FAIL_DEVLOST] = { OM_MTLERR_ACCESSREVOKED,
	    "Ignored (GPU hung, not ready or lost) (00000004:kIOAccelCommandBufferCallbackErrorSubmissionsIgnored)" },
	[OM_FAIL_NOMEM] = { OM_MTLERR_OUTOFMEMORY, "Insufficient Memory (00000008:kIOAccelCommandBufferCallbackErrorOutOfMemory)" },
	[OM_FAIL_INVALID] = { OM_MTLERR_INVALIDRESOURCE,
	    "Invalid Resource (00000009:kIOAccelCommandBufferCallbackErrorInvalidResource)" },
};

long
om_fail_code(int fail)
{
	return fail >= 0 && fail < OM_FAIL_N ? k_fail[fail].code : OM_MTLERR_INTERNAL;
}

const char *
om_fail_desc(int fail)
{
	return fail >= 0 && fail < OM_FAIL_N ? k_fail[fail].desc : k_fail[OM_FAIL_INTERNAL].desc;
}

int
om_fail_from_errno(int e)
{
	switch (e) {
	case 0:
		return OM_FAIL_NONE;
	case OM_ETIMEDOUT:
		return OM_FAIL_TIMEOUT;
	case OM_EIO:
	case OM_ENXIO:
	case OM_EBADF:
		return OM_FAIL_DEVLOST;
	case OM_ENOMEM:
	case OM_ENOSPC:
		return OM_FAIL_NOMEM;
	case OM_EINVAL:
		return OM_FAIL_INVALID;
	default:
		return OM_FAIL_INTERNAL;
	}
}

int
om_alloc_exhausted(int e)
{
	return e == OM_ENOMEM || e == OM_ENOSPC || e == OM_EMFILE || e == OM_ENFILE || e == OM_EFBIG;
}

/* ------------------------------------------------------------ device health */

int
om_errno_lost(int e)
{
	return e == OM_EIO ? OM_LOST_HUNG : e == OM_ENXIO ? OM_LOST_NOTREADY : e == OM_EBADF ? OM_LOST_FD : OM_LOST_NONE;
}

const char *
om_lost_desc(int why)
{
	switch (why) {
	case OM_LOST_HUNG:
		return "the GPU is hung (EIO, or OGPU_INFO ready 0 after an abort; boot-arg oceanrecover=1 recovers instead)";
	case OM_LOST_NOTREADY:
		return "the GPU is not ready (ENXIO)";
	case OM_LOST_FD:
		return "/dev/oceangpu is gone (EBADF)";
	case OM_LOST_STUCK:
		return "the kernel did not end a submit within the watchdog limit";
	default:
		return "usable";
	}
}

int
om_health_lose(struct om_health *h, int why, uint32_t seq, uint64_t now_ms)
{
	if (why == OM_LOST_NONE) {
		return 0;
	}
	int fresh = !h->lost;
	if (fresh) {
		h->lost = 1;
		h->since_ms = now_ms;
		h->nlost++;
		h->has_stuck = 0;
	}
	if (fresh || why == OM_LOST_FD || (why == OM_LOST_HUNG && h->why != OM_LOST_FD)) {
		h->why = (uint8_t)why;  /* the worse reason wins: a dead fd needs a re-open */
	}
	if (why == OM_LOST_STUCK && (!h->has_stuck || om_seq_ge(seq, h->stuck_seq))) {
		h->has_stuck = 1;
		h->stuck_seq = seq;
	}
	h->probe_at_ms = now_ms + OM_PROBE_MS;
	return fresh;
}

int
om_health_check(struct om_health *h, uint64_t now_ms, int (*probe)(void *ctx, const struct om_health *h), void *ctx,
                int *back)
{
	*back = 0;
	if (!h->lost) {
		return 0;
	}
	if ((int64_t)(now_ms - h->probe_at_ms) >= 0) {
		h->probe_at_ms = now_ms + OM_PROBE_MS;
		h->nprobe++;
		if (probe(ctx, h)) {
			h->lost = 0;
			h->has_stuck = 0;
			h->why = OM_LOST_NONE;
			h->nback++;
			*back = 1;
			return 0;
		}
	}
	h->nfast++;
	return 1;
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

static int
res_listed(const struct om_resent *out, int k, uint32_t h)
{
	for (int e = 0; e < k; e++) {
		if (out[e].handle == h) {
			return e;
		}
	}
	return -1;
}

int
om_reslist_split(const struct om_resin *in, uint32_t n, struct om_resent *out, uint32_t max, uint8_t *drv,
                 int *unfenced)
{
	int k = 0;
	*unfenced = 0;
	/* pass 0: the written imports, pass 1: the read ones */
	for (int pass = 0; pass < 2; pass++) {
		for (uint32_t i = 0; i < n; i++) {
			if (!in[i].import || in[i].handle == 0 || (pass == 0) != (in[i].written != 0)) {
				continue;
			}
			uint32_t f = OM_RES_READ | (in[i].written ? OM_RES_WRITE : 0u);
			int e = res_listed(out, k, in[i].handle);
			if (e >= 0) {
				out[e].flags |= f;
			} else if ((uint32_t)k < max) {
				out[k].handle = in[i].handle;
				out[k].flags = f;
				k++;
			}
		}
	}
	for (uint32_t i = 0; i < n; i++) {
		drv[i] = (uint8_t)(in[i].import && in[i].handle && res_listed(out, k, in[i].handle) < 0);
		if (drv[i] && in[i].written) {
			*unfenced = 1;
		}
	}
	return k;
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

/* ------------------------------------------------------------ growable command streams */

uint32_t
om_stream_cut(const struct om_chunk *old, uint32_t nold, uint32_t from, uint32_t to, struct om_seg *out)
{
	uint32_t k = 0;
	for (uint32_t i = 0; i <= nold && from < to; i++) {
		uint32_t end = i < nold ? old[i].base + old[i].n : to;
		if (from >= end) {
			continue;
		}
		uint32_t e = to < end ? to : end;
		out[k++] = (struct om_seg){ OM_SEG_GPU, from, e, 0, 0, 0 };
		from = e;
	}
	return k;
}

int
om_stream_find(const struct om_chunk *old, uint32_t nold, uint32_t from, uint32_t to)
{
	if (from >= to) {
		return -1;
	}
	/* binary search: the first chunk whose end is past FROM */
	uint32_t lo = 0, hi = nold;
	while (lo < hi) {
		uint32_t mid = lo + (hi - lo) / 2;
		if (old[mid].base + old[mid].n <= from) {
			lo = mid + 1;
		} else {
			hi = mid;
		}
	}
	if (lo == nold) {
		return (int)nold;
	}
	return from >= old[lo].base && to <= old[lo].base + old[lo].n ? (int)lo : -1;
}

void
om_place_draw(uint32_t n, uint32_t cap, uint32_t epoch, int may_cont, uint32_t cont_end, uint32_t cont_epoch,
              uint32_t fini, uint32_t maxdw, struct om_place *p)
{
	p->cont = may_cont && cont_end == n && cont_epoch == epoch && n >= fini;
	p->start = p->cont ? n - fini : n;
	uint32_t room = cap > p->start ? cap - p->start : 0;
	p->room = room < maxdw + fini ? room : maxdw + fini;
}

int
om_place_retry(const struct om_place *p, uint32_t n, uint32_t fini, uint32_t maxdw)
{
	return p->room < maxdw + fini && n > 0;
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
