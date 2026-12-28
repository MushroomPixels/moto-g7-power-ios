/*
 * Host check of m10core.c (run by check.sh): the command buffer scheduler and
 * the indirect buffer ring against a mock of the kernel's OGPU_SUBMIT_ASYNC /
 * OGPU_WAIT (docs/gpu-uapi.md): submits run in order, one at a time, the
 * fence counter wraps (it starts just below 2^32), WAIT with a timeout lets
 * the mock GPU make progress, and an injected hang aborts every unfinished
 * submit as the kernel's recovery does.
 *
 * Randomised rounds of jobs (GPU ranges and CPU steps in any order, submit
 * errors and hangs injected) are committed interleaved with iterations of the
 * completion thread's loop and spontaneous GPU progress. Checked:
 *   - segments start in program order (commit order, then encode order) and
 *     at most once; nothing after a known failure starts;
 *   - a CPU step runs only after every earlier GPU submit has finished, every
 *     earlier job has retired and post_gpu ran for its own GPU work;
 *   - jobs retire once each, in commit order, after their GPU work finished,
 *     with failed set exactly when a submit failed or one of theirs was aborted;
 *   - no livelock: every round ends with all jobs retired;
 *   - the ring never hands out bytes an unfinished submit still uses.
 *
 *   m10-host [ROUNDS]       prints "m10-host: ... ok" lines, exit 1 on a failure
 * SPDX-License-Identifier: MIT
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "m10core.h"

static int g_bad;
#define CHECK(c, ...) do { if (!(c)) { if (g_bad++ < 20) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } } while (0)

static uint64_t g_rng = 0x9e3779b97f4a7c15ull;
static uint32_t
rnd(uint32_t n)
{
	g_rng ^= g_rng << 13;
	g_rng ^= g_rng >> 7;
	g_rng ^= g_rng << 17;
	return n ? (uint32_t)(g_rng % n) : 0;
}

/* ------------------------------------------------------------ mock kernel */

#define MAXSUB 4096
static uint32_t k_base;         /* seq of sub[0] */
static uint32_t k_nsub;         /* submits so far */
static uint32_t k_done;         /* submits finished or aborted */
static uint8_t k_abort_at[MAXSUB];      /* injected: the GPU hangs on this submit */
static uint8_t k_aborted[MAXSUB];
static int k_owner[MAXSUB];     /* job index */

static uint32_t seq_of(uint32_t i) { return k_base + i; }

/* the GPU finishes (or hangs on) the oldest unfinished submit */
static void
gpu_step(void)
{
	if (k_done >= k_nsub) {
		return;
	}
	if (k_abort_at[k_done]) {       /* hang: recovery aborts everything queued */
		for (uint32_t i = k_done; i < k_nsub; i++) {
			k_aborted[i] = 1;
		}
		k_done = k_nsub;
		return;
	}
	k_done++;
}

static int
k_wait(uint32_t seq, uint32_t timeout, uint32_t *result, uint32_t *done)
{
	uint32_t i = seq - k_base;
	if (k_nsub == 0 || i >= k_nsub) {
		return -1;      /* never queued: EINVAL */
	}
	if (timeout && i >= k_done) {
		uint32_t n = 1 + rnd(3);
		while (n-- && i >= k_done) {
			gpu_step();
		}
	}
	*done = k_done ? seq_of(k_done - 1) : k_base - 1;
	*result = i < k_done ? (k_aborted[i] ? OM_WAIT_ABORTED : OM_WAIT_DONE) : OM_WAIT_BUSY;
	return 0;
}

/* ------------------------------------------------------------ jobs */

#define MAXJOBS 16
#define MAXSEGS 8

struct tjob {
	struct om_job j;
	struct om_seg seg[MAXSEGS];
	int idx;
	uint8_t started[MAXSEGS];
	uint8_t submit_fail[MAXSEGS];   /* injected submit error */
	uint8_t abort_seg[MAXSEGS];     /* injected hang on this GPU segment */
	int any_fail_injected, saw_abort;
	int posted;                     /* post_gpu after the latest submit */
	int retired, committed;
	int last_started;               /* highest segment index started */
};

static struct tjob g_jobs[MAXJOBS];
static int g_njobs, g_ncommitted, g_nretired;
static struct om_sched g_s;

static struct tjob *T(struct om_job *j) { return (struct tjob *)j->owner; }

static int g_last_job = -1, g_last_seg = -1;

static void
started(struct tjob *t, const struct om_seg *s)
{
	int si = (int)(s - t->seg);
	CHECK(!t->started[si], "job %d seg %d started twice", t->idx, si);
	CHECK(t->idx > g_last_job || (t->idx == g_last_job && si > g_last_seg),
	    "job %d seg %d started after job %d seg %d", t->idx, si, g_last_job, g_last_seg);
	CHECK(!t->j.failed, "job %d seg %d started after its failure", t->idx, si);
	t->started[si] = 1;
	g_last_job = t->idx;
	g_last_seg = si;
	t->last_started = si;
}

static int
op_submit(void *ctx, struct om_job *j, const struct om_seg *s, uint32_t *seq)
{
	(void)ctx;
	struct tjob *t = T(j);
	started(t, s);
	CHECK(s->kind == OM_SEG_GPU, "submit of a CPU segment");
	int si = (int)(s - t->seg);
	if (t->submit_fail[si]) {
		return 5;
	}
	if (k_nsub >= MAXSUB) {
		CHECK(0, "mock: too many submits");
		return 1;
	}
	uint32_t i = k_nsub++;
	k_owner[i] = t->idx;
	k_abort_at[i] = t->abort_seg[si];
	k_aborted[i] = 0;
	*seq = seq_of(i);
	t->posted = 0;
	return 0;
}

static int
op_wait(void *ctx, uint32_t seq, uint32_t timeout, uint32_t *result, uint32_t *done)
{
	(void)ctx;
	int r = k_wait(seq, timeout, result, done);
	if (r == 0 && *result == OM_WAIT_ABORTED) {
		/* remember which jobs lost work */
	}
	return r;
}

static void
op_post(void *ctx, struct om_job *j)
{
	(void)ctx;
	struct tjob *t = T(j);
	CHECK(!j->has_gpu || k_done > j->last_seq - k_base, "post_gpu of job %d before its GPU work finished", t->idx);
	t->posted = 1;
}

static void
op_cpu(void *ctx, struct om_job *j, const struct om_seg *s)
{
	(void)ctx;
	struct tjob *t = T(j);
	started(t, s);
	CHECK(s->kind == OM_SEG_CPU, "cpu() of a GPU segment");
	CHECK(k_done == k_nsub, "job %d CPU step with GPU work in flight (%u of %u done)", t->idx, k_done, k_nsub);
	CHECK(g_nretired == t->idx, "job %d CPU step before earlier jobs retired (%d retired)", t->idx, g_nretired);
	CHECK(!j->has_gpu || t->posted, "job %d CPU step before post_gpu", t->idx);
}

static int
op_can_start(void *ctx, struct om_job *j)
{
	(void)ctx;
	/* sometimes refuse unless the job is the oldest (like a busy copy resource) */
	return j == g_s.head || rnd(4) != 0;
}

static void
op_scheduled(void *ctx, struct om_job *j)
{
	(void)ctx;
	CHECK(j->cur == j->nseg, "scheduled before every segment started");
}

static void
op_retired(void *ctx, struct om_job *j)
{
	(void)ctx;
	struct tjob *t = T(j);
	CHECK(!t->retired, "job %d retired twice", t->idx);
	CHECK(g_nretired == t->idx, "job %d retired out of order (%d retired)", t->idx, g_nretired);
	CHECK(j->full, "job %d retired before it was fully started", t->idx);
	CHECK(!j->has_gpu || k_done > j->last_seq - k_base, "job %d retired with GPU work in flight", t->idx);
	CHECK(!j->has_gpu || t->posted, "job %d retired without post_gpu", t->idx);
	int aborted = 0;
	for (uint32_t i = 0; i < k_nsub; i++) {
		aborted |= k_owner[i] == t->idx && k_aborted[i];
	}
	int want = t->any_fail_injected || aborted;
	CHECK(!!j->failed == want, "job %d failed %d, expected %d (injected %d, aborted %d)", t->idx, j->failed, want,
	    t->any_fail_injected, aborted);
	if (!j->failed) {
		for (uint32_t i = 0; i < j->nseg; i++) {
			CHECK(t->started[i] || (t->seg[i].kind == OM_SEG_GPU && t->seg[i].to <= t->seg[i].from),
			    "job %d completed without running segment %u", t->idx, i);
		}
	}
	t->retired = 1;
	g_nretired++;
}

static const struct om_sched_ops g_ops = {
	op_submit, op_wait, op_post, op_cpu, op_can_start, op_scheduled, op_retired,
};

static void
make_jobs(void)
{
	g_njobs = 1 + (int)rnd(MAXJOBS);
	memset(g_jobs, 0, sizeof(g_jobs));
	for (int n = 0; n < g_njobs; n++) {
		struct tjob *t = &g_jobs[n];
		t->idx = n;
		t->j.owner = t;
		t->j.seg = t->seg;
		t->j.nseg = rnd(MAXSEGS + 1);
		uint32_t pos = 0;
		for (uint32_t i = 0; i < t->j.nseg; i++) {
			if (rnd(2)) {
				t->seg[i].kind = OM_SEG_GPU;
				t->seg[i].from = pos;
				pos += rnd(8) ? 1 + rnd(100) : 0;     /* sometimes an empty range */
				t->seg[i].to = pos;
				if (t->seg[i].to > t->seg[i].from) {
					if (rnd(25) == 0) {
						t->submit_fail[i] = 1;
						t->any_fail_injected = 1;
					} else if (rnd(25) == 0) {
						t->abort_seg[i] = 1;
					}
				}
			} else {
				t->seg[i].kind = OM_SEG_CPU;
			}
		}
		t->last_started = -1;
		if (rnd(30) == 0) {     /* a command buffer that failed while encoding */
			t->j.failed = 1;
			t->j.err = 1;
			t->any_fail_injected = 1;
		}
	}
}

/* a submit error is only "injected" if the segment is reached: everything before it must not fail */
static void
fix_expectations(void)
{
	for (int n = 0; n < g_njobs; n++) {
		struct tjob *t = &g_jobs[n];
		if (t->j.failed) {
			continue;
		}
		int any = 0;
		for (uint32_t i = 0; i < t->j.nseg; i++) {
			any |= t->submit_fail[i];
		}
		t->any_fail_injected = any;
	}
}

static void
completion_iteration(void)
{
	uint32_t seq = 0;
	int t = om_sched_wait_target(&g_s, &seq);
	if (t < 0) {
		return;
	}
	if (t > 0) {
		uint32_t res = 0, done = 0;
		int r = k_wait(seq, 1000, &res, &done);
		om_sched_waited(&g_s, seq, r, res, done);
	}
	struct om_job *out = om_sched_collect(&g_s);
	int prev = -1;
	for (struct om_job *j = out; j; j = j->next) {
		CHECK(T(j)->idx > prev, "collect list out of order");
		prev = T(j)->idx;
	}
	om_sched_pump(&g_s);
}

static void
sched_rounds(int rounds)
{
	uint32_t submits = 0, cpus = 0, fails = 0;
	for (int r = 0; r < rounds && g_bad == 0; r++) {
		k_base = 0xffffff00u + (uint32_t)rnd(0x200);    /* wraps inside many rounds */
		k_nsub = k_done = 0;
		make_jobs();
		fix_expectations();
		g_ncommitted = g_nretired = 0;
		g_last_job = g_last_seg = -1;
		om_sched_init(&g_s, &g_ops, NULL);
		int it = 0;
		while (g_nretired < g_njobs && it++ < 100000) {
			uint32_t a = rnd(10);
			if (a < 4 && g_ncommitted < g_njobs) {
				om_sched_add(&g_s, &g_jobs[g_ncommitted++].j);
			} else if (a < 8) {
				completion_iteration();
			} else {
				gpu_step();
			}
			if (g_ncommitted == g_njobs && om_sched_wait_target(&g_s, &(uint32_t){ 0 }) < 0) {
				CHECK(g_nretired == g_njobs, "queue empty with %d of %d jobs retired", g_nretired, g_njobs);
				break;
			}
		}
		CHECK(g_nretired == g_njobs, "round %d: livelock, %d of %d jobs retired", r, g_nretired, g_njobs);
		CHECK(g_s.njobs == 0 && g_s.head == NULL, "round %d: queue not empty", r);
		submits += k_nsub;
		for (int n = 0; n < g_njobs; n++) {
			fails += g_jobs[n].j.failed;
			for (uint32_t i = 0; i < g_jobs[n].j.nseg; i++) {
				cpus += g_jobs[n].started[i] && g_jobs[n].seg[i].kind == OM_SEG_CPU;
			}
		}
	}
	printf("m10-host: scheduler: %d rounds, %u submits, %u CPU steps, %u failed jobs: %s\n", rounds, submits, cpus,
	    fails, g_bad ? "FAIL" : "ok");
}

/* ------------------------------------------------------------ ring */

static int
ring_wait(void *ctx, uint32_t seq, int block)
{
	(void)ctx;
	uint32_t i = seq - k_base;
	if (i >= k_nsub) {
		return -1;
	}
	while (block && i >= k_done) {
		gpu_step();
	}
	return i < k_done;
}

static void
ring_test(int rounds)
{
	static struct om_ibring r;
	static struct {
		uint64_t start, end;
	} use[MAXSUB];
	uint64_t total = 0;
	for (int round = 0; round < rounds && g_bad == 0; round++) {
		k_base = 0xfffff000u + (uint32_t)rnd(0x2000);
		k_nsub = k_done = 0;
		memset(k_abort_at, 0, sizeof(k_abort_at));
		uint64_t size = 4096 + 64 * (uint64_t)rnd(1024);
		om_ibring_init(&r, size);
		CHECK(om_ibring_alloc(&r, size + 64, ring_wait, NULL) == -1, "oversized allocation succeeded");
		for (int n = 0; n < 1500 && k_nsub < MAXSUB; n++) {
			uint64_t len = rnd(8) ? 4 + rnd(2048) : 1 + rnd((uint32_t)r.size);
			int64_t off = om_ibring_alloc(&r, len, ring_wait, NULL);
			CHECK(off >= 0 && (off & 63) == 0 && (uint64_t)off + len <= r.size, "alloc %llu: %lld (size %llu)",
			    (unsigned long long)len, (long long)off, (unsigned long long)r.size);
			if (off < 0) {
				break;
			}
			uint64_t end = (uint64_t)off + ((len + 63) & ~63ull);
			for (uint32_t i = k_done; i < k_nsub; i++) {
				CHECK(end <= use[i].start || (uint64_t)off >= use[i].end,
				    "ring: [%llx,%llx) overlaps unfinished submit %u [%llx,%llx)", (unsigned long long)off,
				    (unsigned long long)end, i, (unsigned long long)use[i].start, (unsigned long long)use[i].end);
			}
			uint32_t i = k_nsub++;
			k_aborted[i] = 0;
			use[i].start = (uint64_t)off;
			use[i].end = end;
			om_ibring_push(&r, (uint64_t)off, len, seq_of(i));
			total += len;
			for (uint32_t s = rnd(3); s; s--) {
				gpu_step();
			}
		}
	}
	printf("m10-host: IB ring: %d rounds, %llu bytes allocated: %s\n", rounds, (unsigned long long)total,
	    g_bad ? "FAIL" : "ok");
}

int
main(int argc, char **argv)
{
	int rounds = argc > 1 ? atoi(argv[1]) : 3000;
	sched_rounds(rounds);
	ring_test(rounds / 30 + 1);
	return g_bad ? 1 : 0;
}
