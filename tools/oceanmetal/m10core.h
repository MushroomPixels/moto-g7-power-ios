/*
 * M10 core: the parts of OceanMetal's asynchronous command buffer path that
 * do not touch the Objective-C runtime or the kernel directly, so that they
 * build both into the bundle (freestanding, sysinc/) and into the host check
 * m10-host.c (which drives them against a mock of OGPU_SUBMIT_ASYNC /
 * OGPU_WAIT):
 *   - om_sched: the device-wide, in-order queue of committed command buffers
 *     ("jobs"), each a list of segments (a GPU range of its indirect buffer,
 *     or a CPU step such as a blit), and the rules that decide when a segment
 *     may start and when a job is finished (docs/metal-m10.md section 2);
 *   - om_ibring: the ring allocator for the indirect buffers of in-flight
 *     submits (space is reused once the submit that used it has retired).
 * Every function expects the caller's lock to be held; the callbacks run
 * with it held.
 * SPDX-License-Identifier: MIT
 */
#ifndef OM_M10CORE_H
#define OM_M10CORE_H

#include <stdint.h>

/* kernel fence numbers are 32-bit and wrap (docs/gpu-uapi.md) */
static inline int om_seq_ge(uint32_t a, uint32_t b) { return (int32_t)(a - b) >= 0; }

/* OGPU_WAIT results (tools/oceangpu/oceangpu.h) */
#define OM_WAIT_DONE    0u
#define OM_WAIT_BUSY    1u
#define OM_WAIT_ABORTED 2u

enum { OM_SEG_GPU, OM_SEG_CPU };

struct om_seg {
	uint32_t kind;          /* OM_SEG_GPU: dwords [from, to) of the IB; OM_SEG_CPU: step */
	uint32_t from, to;
	void *step;
};

struct om_job {
	struct om_job *next;
	void *owner;            /* the caller's command buffer */
	struct om_seg *seg;
	uint32_t nseg, cur;     /* cur: the next segment to start */
	uint32_t last_seq;      /* the job's latest GPU submit (has_gpu) */
	uint32_t seq;           /* completion fence (has_seq): last_seq, or with no GPU work of its own the
	                         * device's last submit when the job was fully started */
	uint8_t has_gpu, has_seq;
	uint8_t unchecked;      /* GPU work submitted whose outcome (done / aborted) is not known yet */
	uint8_t need_post;      /* GPU work finished since the last post_gpu */
	uint8_t full;           /* every segment started (Scheduled) */
	uint8_t failed, aborted;
	int err;                /* first submit error (failed && !aborted) */
};

struct om_sched_ops {
	/* queue GPU segment S of J: 0 and *seq, or a nonzero error (the job fails) */
	int (*submit)(void *ctx, struct om_job *j, const struct om_seg *s, uint32_t *seq);
	/* OGPU_WAIT: 0 with *result (OM_WAIT_*) and *done, -1 on an ioctl error */
	int (*wait)(void *ctx, uint32_t seq, uint32_t timeout_ms, uint32_t *result, uint32_t *done);
	/* J's GPU work so far has finished: make what it wrote visible to the CPU */
	void (*post_gpu)(void *ctx, struct om_job *j);
	/* run CPU segment S of J (all GPU work before it is finished and post-processed) */
	void (*cpu)(void *ctx, struct om_job *j, const struct om_seg *s);
	/* may J start its next GPU segment (0: an earlier job still owns a resource J must copy) */
	int (*can_start)(void *ctx, struct om_job *j);
	/* every segment of J has started (or was skipped after a failure) */
	void (*scheduled)(void *ctx, struct om_job *j);
	/* J is finished (J->failed says how), in commit order; it leaves the queue after this */
	void (*retired)(void *ctx, struct om_job *j);
};

struct om_sched {
	const struct om_sched_ops *ops;
	void *ctx;
	struct om_job *head, **tail;
	struct om_job *pump_at;         /* the first job not fully started */
	uint32_t last_seq;              /* the latest submit (any) */
	uint32_t done;                  /* highest finished fence seen (done_valid) */
	uint8_t any, done_valid;
	uint32_t njobs;
};

void om_sched_init(struct om_sched *s, const struct om_sched_ops *ops, void *ctx);
/* append a committed job (nseg may be 0) and start what can start */
void om_sched_add(struct om_sched *s, struct om_job *j);
/* start every segment that may start now, in order; stops at the first that may not */
void om_sched_pump(struct om_sched *s);
/* for the completion thread: -1 nothing queued (sleep until a commit), 0 progress is possible
 * now (collect + pump), 1 OGPU_WAIT on *seq first */
int om_sched_wait_target(const struct om_sched *s, uint32_t *seq);
/* the completion thread's OGPU_WAIT on SEQ returned RESULT / DONE (r != 0: the ioctl failed) */
void om_sched_waited(struct om_sched *s, uint32_t seq, int r, uint32_t result, uint32_t done);
/* remove the finished jobs at the head (ops->retired for each, in order); returns them
 * linked through next, or NULL */
struct om_job *om_sched_collect(struct om_sched *s);
int om_sched_seq_done(const struct om_sched *s, uint32_t seq);

/* ---- indirect buffer ring */

#define OM_IBR_MAXREC 512u

struct om_ibring {
	uint64_t size, head;
	uint32_t first, n;
	struct {
		uint64_t start, end;
		uint32_t seq;
	} rec[OM_IBR_MAXREC];
};

/* 1 when SEQ has finished (or was aborted); BLOCK 0 only looks; -1 on an error */
typedef int (*om_ibr_wait_fn)(void *ctx, uint32_t seq, int block);
void om_ibring_init(struct om_ibring *r, uint64_t size);
/* offset of LEN contiguous bytes (64-byte aligned) no unfinished submit uses; waits for the
 * oldest submits when the ring is full; -1 if LEN does not fit at all or a wait failed */
int64_t om_ibring_alloc(struct om_ibring *r, uint64_t len, om_ibr_wait_fn wait, void *ctx);
/* the bytes at OFF (from om_ibring_alloc) are in use until SEQ finishes */
void om_ibring_push(struct om_ibring *r, uint64_t off, uint64_t len, uint32_t seq);

#endif
