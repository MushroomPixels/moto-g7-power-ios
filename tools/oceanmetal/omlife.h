/*
 * Resource lifetime for a long-running compositor (docs/metal-m10.md section 5):
 * the parts that do not touch the Objective-C runtime, IOSurface or the kernel,
 * so that they build both into the bundle (freestanding, sysinc/) and into the
 * host stress test life-host.c (which drives them, with m10core's scheduler,
 * against a mock kernel that enforces /dev/oceangpu's limits):
 *   - om_impc: the cache of OGPU_IMPORTs of IOSurfaces. One import per
 *     IOSurface id, shared by every texture on that surface (planes, re-wraps
 *     of the same surface by a new MTLTexture); when the last texture goes
 *     the import becomes idle and stays in an LRU for a while, so a surface
 *     wrapped again soon reuses it instead of a new import (a handle of the
 *     256 the kernel has for every client, a range of its 768 MB VA window).
 *     Idle imports go when nobody else holds the surface (orphan), when they
 *     are older than a number of commits or milliseconds, when the idle set
 *     is over its count or byte cap, on a memory warning, and all at once when
 *     an import or allocation fails for want of handles or memory (pressure,
 *     then one retry).
 *   - om_usage: this process' GPU handles and bytes (allocations and imports)
 *     with peaks, for the periodic usage line.
 *   - om_hang_spec: OCEANMETAL_TEST_HANG_AT=N[,M] (a GPU hang injected into
 *     the Nth commit with GPU work, then every Mth).
 * Locking is the caller's: every function expects its lock held, and the ops
 * run with it held.
 * SPDX-License-Identifier: MIT
 */
#ifndef OM_LIFE_H
#define OM_LIFE_H
#include <stddef.h>
#include <stdint.h>

/* ------------------------------------------------------------ import cache */

#define OM_IMPC_MAX     256u    /* the kernel's handle limit (OD_MAXBUF): never more imports than that */
#define OM_IMPC_HASH    64u

/* defaults (the bundle reads OCEANMETAL_IMPORT_CACHE=COUNT[,MB] once; 0 turns idle caching off) */
#define OM_IMPC_IDLE_MAX        8u
#define OM_IMPC_IDLE_MB         48u
#define OM_IMPC_IDLE_COMMITS    240u    /* about 4 s of 60 Hz frames */
#define OM_IMPC_IDLE_MS         3000u

struct om_imp {
	struct om_imp *hnext;           /* hash chain by sid (live entries only) */
	struct om_imp *lnewer, *lolder; /* idle LRU (refs == 0) */
	void *surf;                     /* the IOSurfaceRef the cache retained: its id cannot be reused while held */
	uint32_t sid, seed;             /* IOSurface id; seed at the last acquire (content changes, statistics only) */
	uint32_t handle, gen;           /* OGPU handle, the /dev/oceangpu open it belongs to */
	uint64_t gpu_addr, size;
	uint32_t refs;                  /* textures using it */
	uint64_t idle_tick, idle_ms;    /* when refs went to 0 */
	uint8_t used, idle, dead;       /* dead: from an earlier open (unhashed), dropped when refs reach 0 */
};

struct om_impc_ops {
	/* OGPU_IMPORT_SURFACE of SID: 0 and *handle / *gpu_addr / *size, or the errno */
	int (*import)(void *ctx, uint32_t sid, uint32_t *handle, uint64_t *gpu_addr, uint64_t *size);
	void (*free)(void *ctx, uint32_t handle);       /* OGPU_FREE (the kernel defers the memory until the GPU retired) */
	void (*retain)(void *ctx, void *surf);
	void (*release)(void *ctx, void *surf);
	/* 1 when nobody but the cache holds SURF (it can never be wrapped again): drop it at once */
	int (*orphan)(void *ctx, void *surf);
};

enum { OM_EVICT_ORPHAN, OM_EVICT_AGE, OM_EVICT_CAP, OM_EVICT_PRESSURE, OM_EVICT_TRIM, OM_EVICT_STALE, OM_EVICT_N };

struct om_impc {
	const struct om_impc_ops *ops;
	void *ctx;
	struct om_imp ent[OM_IMPC_MAX];
	struct om_imp *freelist;
	struct om_imp *hash[OM_IMPC_HASH];
	struct om_imp *lru_new, *lru_old;
	uint32_t gen;                   /* the current open (om_impc_acquire's GEN) */
	/* limits */
	uint32_t idle_max;
	uint64_t idle_bytes_max, idle_ticks, idle_ms;
	/* clock: commits and milliseconds (om_impc_tick) */
	uint64_t tick, now_ms;
	/* state */
	uint32_t nlive, nidle, peak_live;       /* entries holding a handle (idle included) */
	uint64_t live_bytes, idle_bytes, peak_bytes;
	/* counters */
	uint64_t nacquire, ncreated, nreused, nreused_seed, nreleased, nfailed, npressure, nretry_ok, nfull;
	uint64_t nevict[OM_EVICT_N];
};

void om_impc_init(struct om_impc *c, const struct om_impc_ops *ops, void *ctx, uint32_t gen);
/* IDLE_MAX 0: no idle caching (an import goes when its last texture does, as before) */
void om_impc_limits(struct om_impc *c, uint32_t idle_max, uint64_t idle_bytes_max, uint64_t idle_ticks,
                    uint64_t idle_ms);
/* An import of SID (SURF, its SEED now) for a texture of open GEN: an entry of this open reused, or a
 * new import (SURF retained). An import failing with a pressure errno (ENOSPC, ENOMEM, EMFILE, ENFILE)
 * evicts every idle import and is retried once. 0 and *out, or the errno (OM_ENOSPC when the cache
 * itself is full). */
int om_impc_acquire(struct om_impc *c, uint32_t sid, void *surf, uint32_t seed, uint32_t gen, struct om_imp **out);
/* the texture holding E (from acquire) is gone: E is idle (or freed, without idle caching) */
void om_impc_release(struct om_impc *c, struct om_imp *e);
/* the clock: once per commit (NOW_MS monotonic); applies the age / orphan / cap rules */
void om_impc_tick(struct om_impc *c, uint64_t now_ms);
/* free idle imports: ALL (memory warning, pressure) or only those over the limits; returns how many */
uint32_t om_impc_trim(struct om_impc *c, int all, int why);
/* the open changed (re-open: every handle of GEN's predecessor is gone): forget them without OGPU_FREE */
void om_impc_new_gen(struct om_impc *c, uint32_t gen);
/* an errno that more free handles or memory could cure */
int om_impc_pressure_errno(int e);

/* ------------------------------------------------------------ usage of this process */

#define OM_USAGE_SLOTS 512u     /* open addressing over handles; the kernel has 256 for everyone */
enum { OM_USE_ALLOC = 1, OM_USE_IMPORT = 2 };
struct om_usage {
	struct {
		uint32_t handle;        /* 0: empty */
		uint32_t kind;
		uint64_t bytes;
	} slot[OM_USAGE_SLOTS];
	uint32_t n[3], peak_n, peak_handles;
	uint64_t bytes[3], peak_bytes;
	uint64_t nadd[3], nfree, nunknown;
};
void om_usage_add(struct om_usage *u, uint32_t handle, uint32_t kind, uint64_t bytes);
void om_usage_free(struct om_usage *u, uint32_t handle);
void om_usage_reset(struct om_usage *u);        /* re-open: every handle is gone */
static inline uint32_t om_usage_handles(const struct om_usage *u) { return u->n[OM_USE_ALLOC] + u->n[OM_USE_IMPORT]; }

/* ------------------------------------------------------------ injected hangs */

struct om_hang_spec {
	uint64_t at, every;     /* at 0: off */
};
/* "N" or "N,M" (decimal; anything else: off). 1 when on. */
int om_hang_parse(struct om_hang_spec *h, const char *s);
/* does commit number K (1-based, commits with GPU work) get the hang */
int om_hang_due(const struct om_hang_spec *h, uint64_t k);

/* ------------------------------------------------------------ the completion queue */

/* Metal's default maxCommandBufferCount: commit waits (bounded) while this many are queued */
#define OM_MAX_QUEUED 64u

/* ------------------------------------------------------------ the bundle's side (life.c) */

struct om_cb;
void om_life_init(void);                        /* once, at device init: the memory warning source */
/* surface.c, gpu lock held: an import of SURF through the cache (0 or the errno), and its release */
int om_life_import(void *surf, uint32_t *handle, uint64_t *gpu_addr, uint64_t *size);
void om_life_unimport(void *surf, uint32_t handle, uint32_t gen);
int om_life_holds(void *surf);                  /* 1: the import cache retains SURF (surface.c's leak diagnostic) */
uint32_t om_life_reclaim(void);                 /* objects.c gpu_alloc under pressure: idle imports freed */
uint32_t om_life_handles(uint32_t *peak);       /* this process' OGPU handles now (and the peak) */
/* out of handles / memory, no lock held: round 0 frees idle imports and the pools, round 1 waits
 * (bounded) for in-flight command buffers to retire; what went (0: do not retry) */
uint32_t om_life_relief(int round);
uint32_t om_wait_retire(uint32_t ms);           /* cmdbuf.c: command buffers retired within MS (not on its thread) */
void om_life_note(uint32_t handle, int kind, uint64_t bytes);  /* objects.c gpu_alloc, the imports */
void om_life_note_free(uint32_t handle);                       /* objects.c gpu_free */
void om_life_commit(struct om_cb *c, uint32_t queued);         /* cmdbuf.c cb_commit, before Committed */
void om_life_cb_done(struct om_cb *c, int ok);                 /* cmdbuf.c cb_finish */
void om_life_memory_warning(unsigned long level);              /* 0: simulated (-oceanSimulateMemoryWarning) */
uint32_t om_life_counters(uint64_t *out, uint32_t n);          /* -oceanUsageCounters:count: */
void om_life_log_usage(const char *why);
int om_cb_encode_hang(struct om_cb *c);        /* cmdbuf.c: the CP_WAIT_REG_MEM of -oceanEncodeGPUHang: */
uint32_t om_cmdbuf_trim(void);                 /* cmdbuf.c: pooled command streams freed */
uint32_t om_render_trim(void);                 /* render.c: pooled set*Bytes arenas released */
/* gpu lock held: an OGPU_IMPORT of SURF outside the import cache (a driver-owned IOSurface backing a
 * resource, objects.c): 0 or the errno; freed with gpu_free like an OGPU_ALLOC */
int om_life_import_private(void *surf, uint32_t *handle, uint64_t *gpu_addr, uint64_t *size);
uint32_t om_res_trim(void);                    /* objects.c: empty small-resource slabs freed */
void om_res_census(const char *why);           /* objects.c: the "census:" line */

#endif
