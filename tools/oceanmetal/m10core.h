/*
 * M10 core: the parts of OceanMetal's asynchronous command buffer path that
 * do not touch the Objective-C runtime or the kernel directly, so that they
 * build both into the bundle (freestanding, sysinc/) and into the host check
 * m10-host.c (which drives them against a mock of OGPU_SUBMIT_ASYNC /
 * OGPU_SUBMIT2 / OGPU_WAIT):
 *   - om_sched: the device-wide, in-order queue of committed command buffers
 *     ("jobs"), each a list of segments (a GPU range of its indirect buffer,
 *     or a CPU step such as a blit), and the rules that decide when a segment
 *     may start and when a job is finished (docs/metal-m10.md section 2);
 *   - om_ibring: the ring allocator for the indirect buffers of in-flight
 *     submits (space is reused once the submit that used it has retired);
 *   - the OGPU_SUBMIT2 resource list of a command buffer and the rule for
 *     when -commitAndWaitUntilSubmitted may return before completion;
 *   - the growable command stream: GPU ranges cut at chunk ends, and where a
 *     draw goes (continuing the pass, or again in a new chunk); cs-host.c.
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

/* Darwin errno values (the host check builds this on Linux, whose numbers differ) */
#define OM_EIO          5
#define OM_ENXIO        6
#define OM_EBADF        9
#define OM_ENOMEM       12
#define OM_EINVAL       22
#define OM_ENFILE       23
#define OM_EMFILE       24
#define OM_ENOTTY       25
#define OM_EFBIG        27
#define OM_ENOSPC       28
#define OM_ETIMEDOUT    60

/* ---- how a command buffer failed (docs/metal-m10.md "Robustness") */
enum om_fail {
	OM_FAIL_NONE,
	OM_FAIL_INTERNAL,       /* encode / driver / ioctl error */
	OM_FAIL_TIMEOUT,        /* aborted by the kernel, and it held the oldest unfinished submit: it hung,
	                         * faulted or ran past its time limit */
	OM_FAIL_VICTIM,         /* aborted by the kernel's recovery from an earlier submit's hang */
	OM_FAIL_EXPIRED,        /* the driver's watchdog: the kernel did not end its GPU work in time */
	OM_FAIL_DEVLOST,        /* refused at once: the GPU is hung, not ready, or /dev/oceangpu is gone */
	OM_FAIL_NOMEM,          /* out of GPU memory, handles or ring space */
	OM_FAIL_INVALID,        /* a resource the kernel does not know (stale handle, EINVAL list) */
	OM_FAIL_N
};

/* MTLCommandBufferError values, from Metal.framework in the 20H392 dyld cache:
 * -[NSError(MTLIOAccelErrors) initWithIOAccelError:] maps kIOAccelCommandBufferCallbackError
 * 0..17 through a table to 0 1 2 2 4 1 7 7 8 9 1 3 10 10 1 1 16 12 (Timeout and Hang -> 2,
 * SubmissionsIgnored -> 4, InnocentVictim -> 1, PageFault -> 3, OutOfMemory -> 8,
 * InvalidResource -> 9, DeviceRemoved -> 1) in MTLCommandBufferErrorDomain, with
 * NSLocalizedDescription "<text> (<code %08x>:<kIOAccel name>)". */
#define OM_MTLERR_INTERNAL      1
#define OM_MTLERR_TIMEOUT       2
#define OM_MTLERR_PAGEFAULT     3       /* not used: OGPU_WAIT does not say why the kernel aborted */
#define OM_MTLERR_ACCESSREVOKED 4       /* = Blacklisted */
#define OM_MTLERR_NOTPERMITTED  7
#define OM_MTLERR_OUTOFMEMORY   8
#define OM_MTLERR_INVALIDRESOURCE 9

long om_fail_code(int fail);            /* the MTLCommandBufferError code */
const char *om_fail_desc(int fail);     /* "<text> (<code>:<kIOAccel name>)", as Metal words it */
int om_fail_from_errno(int e);          /* a failed submit / ioctl's errno (OM_E*); 1 and unknown: Internal */
int om_alloc_exhausted(int e);          /* ENOMEM ENOSPC EMFILE ENFILE EFBIG: the kernel's limits, nil */

/* ---- device health: fail new command buffers fast while the GPU cannot run them */
enum { OM_LOST_NONE, OM_LOST_HUNG, OM_LOST_NOTREADY, OM_LOST_FD, OM_LOST_STUCK };
#define OM_PROBE_MS 500u        /* at most one OGPU_INFO probe per this while lost */

struct om_health {
	uint8_t lost, why;
	uint8_t has_stuck;      /* OM_LOST_STUCK: stuck_seq is the submit the kernel did not end */
	uint32_t stuck_seq;
	uint64_t since_ms, probe_at_ms;
	uint32_t nlost, nback, nfast, nprobe;
};
int om_errno_lost(int e);               /* EIO: hung, ENXIO: not ready, EBADF: fd gone; else 0 */
const char *om_lost_desc(int why);
/* the device is unusable (WHY, SEQ for OM_LOST_STUCK); 1 when it was usable until now (log it) */
int om_health_lose(struct om_health *h, int why, uint32_t seq, uint64_t now_ms);
/* Before a commit: 0 go ahead, 1 fail it fast. While lost, at most every OM_PROBE_MS, PROBE
 * says whether the GPU is usable again (1); then the state clears and *BACK is set (log it). */
int om_health_check(struct om_health *h, uint64_t now_ms, int (*probe)(void *ctx, const struct om_health *h),
                    void *ctx, int *back);

enum { OM_SEG_GPU, OM_SEG_CPU };

struct om_seg {
	uint32_t kind;          /* OM_SEG_GPU: dwords [from, to) of the IB; OM_SEG_CPU: step */
	uint32_t from, to;
	void *step;
	uint32_t seq;           /* OM_SEG_GPU, sent: its submit */
	uint32_t sent;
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
	uint8_t expired;        /* the watchdog gave up on its GPU work (failed, fail OM_FAIL_EXPIRED) */
	uint8_t fail;           /* enum om_fail: set here for aborts and expiry, by the caller before om_sched_add
	                         * for a job that fails at once (OM_FAIL_DEVLOST); else om_job_fail derives it */
	int err;                /* first submit error (failed && !aborted) */
	uint32_t first_seq;     /* the job's first GPU submit (has_gpu) */
	uint32_t nsub;          /* GPU submits so far */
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
	/* aborts: the `done` OGPU_WAIT reported with the latest abort seen. The kernel aborts every
	 * unfinished submit at once, so a job whose first submit is at or below it was queued before
	 * that recovery: a victim; the first aborted job beyond it held the oldest submit: the culprit */
	uint32_t abort_hi;
	uint8_t abort_valid, expired_valid;
	uint32_t expired_hi;            /* the watchdog gave up on everything up to here (ordering only) */
	struct om_job *wd_job;          /* watchdog: the head job waited on since wd_since */
	uint32_t wd_seq;
	uint64_t wd_since;
	uint32_t naborted, nvictims, nexpired;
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
/* Watchdog, once per completion-thread iteration (NOW_MS any monotonic clock): when the head job
 * has waited on the same fence for LIMIT_MS (0: at once), give up on it: a job with its own GPU
 * work fails (expired, OM_FAIL_EXPIRED), and its fence counts as passed for the ordering of later
 * jobs (not for om_sched_seq_done: the GPU may still use the memory). Returns the jobs given up
 * on (0 or 1); the caller then treats the GPU as lost (OM_LOST_STUCK, s->expired_hi). */
int om_sched_watchdog(struct om_sched *s, uint64_t now_ms, uint64_t limit_ms);
/* how J failed (enum om_fail): J->fail, else from J->err, BAD_KIND for a job that failed
 * while encoding (err 1, no submit error), OM_FAIL_NONE when it did not fail */
int om_job_fail(const struct om_job *j, int bad_kind);

/* ---- OGPU_SUBMIT2 resource lists (API 3, docs/metal-m10.md "API 3: OGPU_SUBMIT2") */

/* struct ogpu_res and its flags (tools/oceangpu/oceangpu.h; cmdbuf.c checks they match) */
struct om_resent {
	uint32_t handle;
	uint32_t flags;
};
#define OM_RES_READ     1u
#define OM_RES_WRITE    2u
#define OM_MAXRES       64u     /* OGPU_MAXRES */

/* one resource a command buffer uses (a view and its parent are two entries with one handle) */
struct om_resin {
	uint32_t handle;        /* OGPU handle, 0: no GPU memory */
	uint8_t import;         /* an OGPU_IMPORT (IOSurface): the kernel cleans / invalidates it */
	uint8_t surf;           /* an IOSurface (imported or copied) */
	uint8_t written;        /* the GPU writes it */
};

/* The SUBMIT2 list for IN[0..N): every imported resource once (by handle, flags ORed),
 * OM_RES_READ always, OM_RES_WRITE as well when the GPU writes it (a render target may also
 * be read: load action, blending). Other buffers are not listed (the kernel does nothing for
 * them). Returns the number of entries written to OUT, or -1 when more than MAX distinct
 * imports are used (om_reslist_split handles that case). */
int om_reslist_build(const struct om_resin *in, uint32_t n, struct om_resent *out, uint32_t max);

/* The list for any number of imports (what the submit path uses): at most MAX entries, the
 * written imports first (they need the kernel's clean + invalidate and its surface fence),
 * then the read ones in order. DRV[i] is set to 1 for each import IN[i] whose handle is left
 * out (else 0): the caller cleans those itself before the submit (OGPU_SYNC_CLEAN, as API 2
 * did). *UNFENCED is set when a written import is left out: no surface fence for it, so
 * -commitAndWaitUntilSubmitted must wait for completion. Returns the entries in OUT. */
int om_reslist_split(const struct om_resin *in, uint32_t n, struct om_resent *out, uint32_t max, uint8_t *drv,
                     int *unfenced);

/* -commitAndWaitUntilSubmitted may return once the command buffer is scheduled (every GPU
 * segment queued) instead of completed: API 3, every one of its submits was a SUBMIT2 (so the
 * kernel's surface fence makes SwapEnd wait), it has not failed, and every IOSurface its GPU
 * work writes is imported (a copied surface only reaches its IOSurface at retirement). */
int om_submit_return_early(uint32_t api, uint32_t nsubmit, uint32_t nsubmit2, int failed,
                           const struct om_resin *in, uint32_t n);

/* ---- growable command streams (docs/metal-m10.md "Growable command streams")
 *
 * A command buffer's stream is a list of chunks (GPU buffers, or malloc'ed ones copied into the
 * IB ring). Positions count over the whole stream: a chunk holds [base, base + n), the next one
 * starts at base + n. The command buffer writes into its last chunk; when that is full it
 * starts another (cmdbuf.c cb_stream_chain). Each GPU range is submitted from one chunk, so the
 * segment list cuts the ranges between CPU steps at chunk ends: a full chunk costs one more
 * submit, in order, with the same resource list. Every chunk ends after a complete draw. */
struct om_chunk {
	uint32_t *dw;
	uint64_t ga;            /* GPU address (h != 0) */
	uint32_t h, gen;        /* OGPU handle and the /dev/oceangpu open it belongs to; h 0: malloc'ed */
	uint32_t cap;           /* dwords */
	uint32_t base, n;       /* stream position of dw[0], dwords used */
};

/* GPU segments for stream positions [FROM, TO) cut at the ends of the full chunks
 * OLD[0..NOLD) (in stream order; the chunk being written comes after them), appended to OUT
 * (room for NOLD + 1). Returns how many. */
uint32_t om_stream_cut(const struct om_chunk *old, uint32_t nold, uint32_t from, uint32_t to, struct om_seg *out);
/* which chunk holds [FROM, TO): K < NOLD for OLD[K], NOLD for the chunk being written (from
 * the end of OLD on), -1 when the range is empty or crosses a chunk end */
int om_stream_find(const struct om_chunk *old, uint32_t nold, uint32_t from, uint32_t to);

/* Where a draw goes in the chunk being written (render.c's M8 draws): N dwords used of CAP,
 * EPOCH a count that changes with every CPU step and every new chunk. The draw continues the
 * render pass (CONT) when MAY_CONT and the encoder's previous draw is the last thing in this
 * chunk (it ended at CONT_END in CONT_EPOCH) and its fini (FINI dwords) can be taken back:
 * it is then written over that fini. ROOM is what the emitter may use from START: the rest
 * of the chunk, at most MAXDW + FINI. */
struct om_place {
	uint32_t start, room;
	int cont;
};
void om_place_draw(uint32_t n, uint32_t cap, uint32_t epoch, int may_cont, uint32_t cont_end, uint32_t cont_epoch,
                   uint32_t fini, uint32_t maxdw, struct om_place *p);
/* The emission at P failed: 1 when that may be for want of room in a chunk that holds earlier
 * work (N used): the draw is then emitted again, complete, into a new chunk (om_place_draw
 * there). With P->cont the failed emission overwrote the previous draw's fini at P->start:
 * the caller writes it back first, so the old chunk ends after a complete draw. */
int om_place_retry(const struct om_place *p, uint32_t n, uint32_t fini, uint32_t maxdw);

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
