/*
 * GPU-side render pass timing (OCEANMETAL_GPU_TIME=1, off by default: the
 * command streams are then unchanged). docs/metal-ca-gpu-cost.md section 2.
 *
 * The frame line's "GPU" time is host time from the first submit to
 * retirement: it includes the submit ioctl's IOSurface cache maintenance, the
 * fence interrupt and the completion thread's post-GPU invalidate (about
 * 3 ms per 720x1520 target). With this switch every render pass gets two
 * CP_EVENT_WRITE RB_DONE_TS | TIMESTAMP packets (as Mesa's fd5 time-elapsed
 * query, fd5_query.c timestamp_resume / time_elapsed_pause): one before the
 * pass's first packet (the RB is done with everything before it) and one
 * after its last draw (the RB is done with the pass). Each writes the GPU's
 * 19.2 MHz always-on counter (64 bits) into a slot of a write-combined
 * (uncached) GPU buffer, so the CPU reads it after retirement without cache
 * maintenance. The sum over a command buffer's passes is its GPU execution
 * time; with it the pass count and the pixels of their targets.
 *
 * The frame line then ends in "; GPU exec avg A max M ms, passes/frame P
 * (target Mpx/frame X)"; -[MTLCommandBuffer oceanGPUExecTime] returns the
 * seconds (0 when unknown) and -[MTLDevice oceanSetGPUTime:] switches it, for
 * mtl-probe's timing cases.
 *
 * SPDX-License-Identifier: MIT
 */
#include "om_obj.h"

#define GT_SLOTS        2048u   /* 16 bytes each: start, end */
#define GT_EVENT_RB_DONE_TS 0x16u
#define GT_TIMESTAMP    (1u << 30)
#define GT_CP_EVENT_WRITE 0x46u

static os_unfair_lock g_gt_lock;
static int g_gt_on = -1;        /* -1: OCEANMETAL_GPU_TIME not read yet */
static uint32_t g_gt_gen, g_gt_next;
static uint64_t g_gt_ga;
static volatile uint64_t *g_gt_cpu;

int
om_gt_enabled(void)
{
	if (g_gt_on < 0) {
		const char *e = getenv("OCEANMETAL_GPU_TIME");
		g_gt_on = e && e[0] == '1';
	}
	return g_gt_on;
}

/* the slot buffer for the current /dev/oceangpu open; 0 if there is none */
static int
gt_buffer(void)
{
	if (g_gt_cpu && g_gt_gen == g_gpu_gen) {
		return 1;
	}
	g_gt_cpu = NULL;        /* an old open's memory went with it */
	uint32_t h = 0;
	uint64_t ga = 0;
	void *p = NULL;
	os_unfair_lock_lock(&g_gpu_lock);
	if (gpu_alloc(GT_SLOTS * 16u, &h, &ga)) {
		p = gpu_map(h, 0);
		if (p == NULL) {
			gpu_free(h);
		}
	}
	os_unfair_lock_unlock(&g_gpu_lock);
	if (p == NULL) {
		g_gt_on = 0;
		om_log("OCEANMETAL_GPU_TIME: no mapped GPU buffer for the timestamps: off", NULL);
		return 0;
	}
	g_gt_ga = ga;
	g_gt_gen = g_gpu_gen;
	g_gt_cpu = p;
	return 1;
}

static int
gt_put(struct om_cb *c, uint64_t ga)
{
	/* fd5_query.c: OUT_PKT7(CP_EVENT_WRITE, 4), event | TIMESTAMP, address, 0 */
	uint32_t dw[5] = { ogpu_pkt7(GT_CP_EVENT_WRITE, 4), GT_EVENT_RB_DONE_TS | GT_TIMESTAMP, (uint32_t)ga,
		(uint32_t)(ga >> 32), 0 };
	if (!cb_stream_room(c, 5)) {    /* a new stream chunk when this one is full */
		return 0;
	}
	om_memcpy(c->dw + c->s.n, dw, sizeof(dw));
	c->s.n += 5;
	return 1;
}

void
om_gt_pass_begin(struct om_cb *c, uint32_t w, uint32_t h)
{
	if (!om_gt_enabled() || c->gt_open || c->ngt >= OM_GT_PASSES) {
		c->gt_lost |= c->ngt >= OM_GT_PASSES;
		return;
	}
	os_unfair_lock_lock(&g_gt_lock);
	int ok = gt_buffer();
	uint32_t s = g_gt_next++ % GT_SLOTS;
	os_unfair_lock_unlock(&g_gt_lock);
	if (!ok) {
		return;
	}
	g_gt_cpu[2 * s] = 0;
	g_gt_cpu[2 * s + 1] = 0;
	if (!gt_put(c, g_gt_ga + 16ull * s)) {
		c->gt_lost = 1;
		return;
	}
	c->gt_slot[c->ngt++] = (uint16_t)s;
	c->gt_gen = g_gt_gen;
	c->gt_px += (uint64_t)w * h;
	c->gt_open = 1;
}

void
om_gt_pass_end(struct om_cb *c)
{
	if (!c->gt_open) {
		return;
	}
	c->gt_open = 0;
	if (!gt_put(c, g_gt_ga + 16ull * c->gt_slot[c->ngt - 1] + 8)) {
		c->gt_lost = 1;
	}
}

/* at retirement: c->gt_exec = the sum of the passes' GPU ticks (19.2 MHz), 0 if any is missing */
void
om_gt_finish(struct om_cb *c, int ok)
{
	uint64_t sum = 0;
	int good = ok && c->ngt && !c->gt_lost && c->gt_gen == g_gt_gen && g_gt_cpu;
	for (uint32_t i = 0; good && i < c->ngt; i++) {
		uint64_t a = g_gt_cpu[2 * c->gt_slot[i]], b = g_gt_cpu[2 * c->gt_slot[i] + 1];
		if (a == 0 || b < a || b - a > 19200000ull) {
			good = 0;       /* not written (a pass without its end), or nonsense (> 1 s) */
		}
		sum += b - a;
	}
	c->gt_exec = good ? sum : 0;
}

static double
cb_oceanGPUExecTime(id self, SEL _cmd)
{
	NOTE(self, _cmd);
	struct om_cb *c = ST(self, K_CB);
	return c ? (double)c->gt_exec / 19.2e6 : 0.0;
}

/* -[device oceanSetGPUTime:YES/NO]: mtl-probe's timing cases switch it for their own passes */
static void
dev_oceanSetGPUTime(id self, SEL _cmd, BOOL on)
{
	NOTE(self, _cmd);
	g_gt_on = on ? 1 : 0;
}

int
om_gt_init(Class cb, Class dev)
{
	return om_add(cb, "oceanGPUExecTime", (void *)cb_oceanGPUExecTime, "d16@0:8") &
	       om_add(dev, "oceanSetGPUTime:", (void *)dev_oceanSetGPUTime, "v20@0:8B16");
}
