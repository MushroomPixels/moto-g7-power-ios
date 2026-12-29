/*
 * Internal interface between the OceanMetal object files (all hidden):
 *   objects.c  classes, GPU access, buffers, textures, render encoder, pipeline
 *   cmdbuf.c   command queue and command buffer (commit, handlers, timing,
 *              the asynchronous submit path and its completion thread)
 *   blit.c     blit command encoder (CPU copies run in order, see cmdbuf.c)
 *   surface.c  IOSurface textures, texture views, image upload paths,
 *              depth-stencil state, device queries CoreAnimation needs
 *   compute.c  compute pipelines and the compute command encoder (M11)
 * SPDX-License-Identifier: MIT
 */
#ifndef OM_OBJ_H
#define OM_OBJ_H
#include "runtime.h"
#include "om.h"
#include "oceangpu.h"
#include "om_pm4.h"
#include "m10core.h"
#include "om_hlist.h"
#include "om_tl.h"

/* Metal enums (MTLPixelFormat, MTLTextureType, ...) */
#define MTL_PF_A8UNORM          1
#define MTL_PF_R8UNORM          10
#define MTL_PF_RG8UNORM         30
#define MTL_PF_RGBA8UNORM       70
#define MTL_PF_RGBA8UNORM_SRGB  71
#define MTL_PF_BGRA8UNORM       80
#define MTL_PF_BGRA8UNORM_SRGB  81
#define MTL_PF_RGBA16FLOAT      115
#define MTL_TEX_1D              0
#define MTL_TEX_1DARRAY         1
#define MTL_TEX_2D              2
#define MTL_TEX_2DARRAY         3
#define MTL_TEX_CUBE            5
#define MTL_TEX_3D              7
#define MTL_LOAD_CLEAR          2
#define MTL_PRIM_TRIANGLE       3
enum { CB_NOT_ENQUEUED, CB_ENQUEUED, CB_COMMITTED, CB_SCHEDULED, CB_COMPLETED, CB_ERROR };

/* GPU memory layout */
#define CTL_SCR         0x0000u         /* CCU flush timestamps */
#define CTL_VS          0x1000u         /* M5 vertex shader */
#define CTL_FS          0x2000u         /* M5 fragment shader (orange) */
#define CTL_SIZE        0x3000u
#define RING_IB         0x10000u        /* g_ring: the synchronous path's IB (one submit at a time) */
#define RING_SIZE       0x40000u
#define IB_MAX_DW       ((RING_SIZE - RING_IB) / 4u)
#define CB_MAXCLEARS    16u             /* clear colours (fragment shader slots) per command buffer */
#define FS_SLOTS        256u            /* g_fsbuf: clear-colour fragment shaders, FS_SLOT_SIZE apart */
#define FS_SLOT_SIZE    256u
#define IBRING_SIZE     (1ull << 20)    /* g_ib: IBs of asynchronous submits (om_ibring) */
#define SUBMIT_TIMEOUT_MS 2000u        /* default per-command-buffer GPU time limit (OCEANMETAL_GPU_TIMEOUT_MS) */
#define OD_MAXSIZE_GUESS (16ull << 20)  /* the kernel's per-buffer limit (OD_MAXSIZE; 32 MB in API 2) */

/* ------------------------------------------------------------ helpers */

static inline void
om_memcpy(void *dst, const void *src, uint64_t n)
{
	uint8_t *d = dst;
	const uint8_t *s = src;
	if ((((uintptr_t)d | (uintptr_t)s) & 7) == 0) {
		for (; n >= 8; n -= 8, d += 8, s += 8) {
			*(uint64_t *)(void *)d = *(const uint64_t *)(const void *)s;
		}
	}
	while (n--) {
		*d++ = *s++;
	}
}

static inline void
om_memset(void *dst, uint8_t v, uint64_t n)
{
	uint8_t *d = dst;
	while (n--) {
		*d++ = v;
	}
}

static inline SEL S(const char *n) { return sel_registerName(n); }
static inline id msg_id(id o, const char *s) { return ((id (*)(id, SEL))objc_msgSend)(o, S(s)); }
static inline uint64_t msg_u64(id o, const char *s) { return ((uint64_t (*)(id, SEL))objc_msgSend)(o, S(s)); }
static inline id msg_id_u64(id o, const char *s, uint64_t a) { return ((id (*)(id, SEL, uint64_t))objc_msgSend)(o, S(s), a); }

struct mtl_clear_color {
	double r, g, b, a;
};
struct mtl_origin {
	uint64_t x, y, z;
};
struct mtl_size {
	uint64_t w, h, d;
};
struct mtl_region {
	struct mtl_origin o;
	struct mtl_size s;
};
struct ns_range {
	uint64_t loc, len;
};

/* "a" [b v1] [c v2] as one log line */
void logf2(const char *a, const char *b, uint64_t v1, const char *c, uint64_t v2);

/* ------------------------------------------------------------ classes */

enum { K_QUEUE, K_CB, K_RENC, K_BUF, K_TEX, K_PIPE, K_BLIT, K_DSS, K_CENC, K_CPIPE, K_N };
extern Class g_cls[K_N];
extern long g_ivoff[K_N];
extern id g_device;             /* the one OceanMTLDevice (not retained) */

/* the C state of an object of class K, NULL for nil or another class */
static inline void *
ST(id o, int k)
{
	if (o == NULL || object_getClass(o) != g_cls[k]) {
		return NULL;
	}
	return *(void **)((char *)o + g_ivoff[k]);
}

id om_create(int k, void *state);       /* +1 object owning STATE (freed on failure) */
void super_dealloc(id self);
void set_obj(id *slot, id v);           /* retain v, release the old value */
int om_add(Class c, const char *sel, void *imp, const char *types);
void om_adopt(Class c, const char *proto);

#define NOTE(self, cmd) om_note(ORIG_IMPL, (self), (cmd), NULL, NULL)

/* ------------------------------------------------------------ GPU */

extern os_unfair_lock g_gpu_lock;
extern int g_fd;
extern uint32_t g_api;          /* OGPU_VERSION: 1 (no MAP/IMPORT/SUBMIT_ASYNC), 2, or 3 (OGPU_SUBMIT2) */
extern int g_legacy;            /* -oceanSetLegacyCommits:YES: the M6-M9 copy-and-block path */
extern struct ogpu_alloc g_ctl, g_ring, g_ib;
extern uint8_t *g_ib_cpu;       /* g_ib's write-combined mapping (NULL: OGPU_WRITE it) */
int gpu_alloc(uint64_t size, uint32_t *h, uint64_t *ga);
int gpu_xfer(unsigned long req, uint32_t h, uint64_t off, const void *p, uint64_t len);
void gpu_free(uint32_t h);
/* OGPU_MAP: the process address of the whole buffer, NULL if it cannot be mapped */
void *gpu_map(uint32_t h, int cached);
int gpu_sync(uint32_t h, uint64_t off, uint64_t len, uint32_t op);
extern uint64_t g_gpu_ioctls;   /* gpu_sync / gpu_xfer calls (om_perf deltas) */
int om_gpu_open(unsigned timeout_s);
/* transport.c (docs/metal-apps.md): /dev/oceangpu or the IOAcceleratorES user client behind one
 * interface. Every ioctl(g_fd, ...) of the driver goes through om_tx_ioctl (the macro below), so
 * g_fd may be the user client's pseudo descriptor. */
int om_tx_open(void);                   /* g_fd, or -1 with errno */
int om_tx_close(int fd);
int om_tx_ioctl(int fd, unsigned long req, void *arg);
#ifndef OM_TX_SELF
#define ioctl(fd, req, arg) om_tx_ioctl((fd), (req), (arg))
#endif
/* a CPU reader of an IOSurface waits for another client's last GPU write to it (OGPU_SURF_WAIT,
 * API 4; nothing on older kernels) */
void om_tx_surf_wait(void *surf);
/* /dev/oceangpu died (EBADF): forget it and open a new client (gpu lock taken; nothing may be in
 * flight). Every handle of the old client is gone: g_gpu_gen counts the opens, res_stale. */
int om_gpu_reopen(void);
extern uint32_t g_gpu_gen;
/* errno of the last failed OGPU_ALLOC / OGPU_IMPORT (gpu lock); om_alloc_exhausted() says nil */
extern int g_gpu_errno;
void om_log_exhausted(const char *what, uint64_t bytes);   /* gpu lock held, after such a failure */
/* the kernel's handle limit: OGPU_INFO's pad (patch 2105: per client, G_KERNEL_HANDLES_OWN set),
 * else 256 for every client together */
extern uint32_t g_kernel_handles;
extern int g_kernel_handles_own;
/* this process' live resource memory (objects.c census): -currentAllocatedSize */
uint64_t om_res_bytes(void);
uint64_t om_now_ms(void);               /* cmdbuf.c: monotonic milliseconds */
uint32_t om_gpu_timeout_ms(void);       /* cmdbuf.c: OCEANMETAL_GPU_TIMEOUT_MS or SUBMIT_TIMEOUT_MS */
/* new resources get GPU memory mapped into the process (API 2, not legacy) */
static inline int om_map_ok(void) { return g_api >= 2 && !g_legacy; }
/* commits go through SUBMIT_ASYNC and the completion thread */
static inline int om_async_ok(void) { return g_fd >= 0 && g_api >= 2 && !g_legacy && g_ib.handle; }
/* GPU address of a clear-colour fragment shader (pinned until om_clear_fs_unpin), 0 if none is free */
uint64_t om_clear_fs(const uint32_t fs[32], uint32_t *slot);
void om_clear_fs_unpin(uint32_t slot);

/* ------------------------------------------------------------ resources */

#define OM_MAXLEVELS 15

struct om_res {
	int is_tex;
	/* 3: a TILE5_3 render target (mtl-probe's tiled-target timing, -oceanSetTiledTarget:): the
	 * draws write it tiled, only the 2D engine (-oceanUntileTexture:toTexture:) reads it linear */
	uint8_t rt_tile;
	uint32_t h;             /* OGPU handle, 0 until the GPU allocation exists */
	uint64_t ga, gsize;
	uint8_t *cpu;           /* the GPU memory (mapped), the shadow, or the IOSurface plane (surf) */
	uint64_t len;
	uint64_t options;
	uint32_t w, ht, pitch, swap;    /* level 0 */
	uint64_t fmt, usage;
	int dirty;              /* the CPU changed it: shadow newer than the GPU copy, or (cached) lines to clean */
	int gpu_stale;          /* textures (root): the GPU wrote it and the CPU caches over it were not invalidated
				 * yet (res_after_gpu); every CPU access goes through res_cpu_view first */
	int mapped;             /* r->cpu is the GPU memory itself (OGPU_MAP): no copies */
	int cached;             /* mapped write-back: OGPU_SYNC clean before GPU reads, invalidate after GPU writes */
	int busy;               /* unfinished command buffers whose GPU work writes this copied resource */
	uint32_t gen;           /* g_gpu_gen when h was made (a re-open invalidates every handle) */
	id label;
	/* textures (surface.c fills these through om_tex_layout) */
	uint32_t bpp;           /* bytes per pixel; 0 means 4 (old code paths) */
	uint32_t type, depth, layers, levels;   /* MTLTextureType, 3D depth, array length (x6 for cubes), mips */
	uint64_t level_off[OM_MAXLEVELS];       /* byte offset of each level's first image */
	uint32_t level_pitch[OM_MAXLEVELS];     /* bytes per row of each level */
	uint32_t level_rows[OM_MAXLEVELS];      /* rows per image of each level (height padded) */
	int rt_ok;              /* can be a colour attachment (surface.c set_rt: format, type, 64-byte pitch) */
	uint64_t purgeable;     /* MTLPurgeableState last set (1 KeepCurrent never stored) */
	uint64_t protection;    /* protectionOptions */
	/* texture views share the parent's memory */
	struct om_res *base;    /* the parent's state (views only) */
	id parent;              /* retained parent texture (views only) */
	/* IOSurface-backed textures (surface.c) */
	void *surf;             /* retained IOSurfaceRef, NULL otherwise */
	uint64_t plane;
	int import;             /* h is an OGPU_IMPORT of the surface: zero copy, cache maintenance only */
	uint64_t hoff;          /* offset of the plane inside the import */
	uint32_t gpitch;        /* GPU copy's pitch when it differs from pitch (repacked rows, om_surfplan.h); 0: pitch */
	uint8_t *stage;         /* repack: the GPU copy's rows in CPU memory (gpitch * ht bytes) */
	int surf_mode;          /* enum om_surf_mode of the last om_surf_gpu */
	/* imports (cmdbuf.c seed_skip): the IOSurface seed read before the last kernel clean, and
	 * g_gpu_gen + 1 of that clean (0: never cleaned) */
	uint32_t cl_seed, cl_gen;
	/* OCEANMETAL_SEED_SKIP: a sampled hash of the CPU view at that seed read, and 1 once the
	 * contents changed without a seed bump (a writer that does not lock: never skipped again) */
	uint64_t cl_hash;
	int seed_bad;
	/* imports (cmdbuf.c gpu_only_*, API 5): a SUBMIT2 listed handle GO_H (of open GO_GEN) as
	 * written and no CPU write of the driver came since (om_surf_cpu_wrote clears it): the next
	 * listings carry OGPU_RES_GPU_ONLY */
	int gpu_only;
	uint32_t go_h, go_gen;
	/* the display's own memory (OM_SURF_SCANOUT, surface.c om_scanout_id): the GPU draws into a
	 * private copy (r->cpu is its cached mapping), published into the plane when the command
	 * buffer is done (om_surf_publish) instead of half-drawn frames reaching the panel */
	uint8_t *scan_plane;    /* the plane's own CPU address */
	int scan_written;       /* the GPU wrote the private copy since the last publish */
	/* the private copy's memory: an IOSurface of our own (SCAN_SHADOW, h is its OGPU_IMPORT: pages
	 * outside the kernel's 128 MB OGPU_ALLOC pool, nothing contiguous) or, failing that, an
	 * OGPU_ALLOC (SCAN_SHADOW NULL) */
	void *scan_shadow;      /* retained IOSurfaceRef */
	/* GPU publish (om_scan_gpu): the display surface's own OGPU_IMPORT (blit destination only, never
	 * a render target), its plane's GPU address and the open it belongs to; SCAN_H 0: CPU publish */
	uint32_t scan_h, scan_gen;
	uint64_t scan_ga;
	uint64_t view_off;      /* views: byte offset into the parent's memory */
	/* where res_backing put the memory (objects.c, docs/60fps-plan.md section 7 "GPU memory"):
	 * SLAB (index + 1) and SOFF: a range of a shared 1 MB slab (om_slab.h; h is the slab's
	 * handle, OGPU_SYNC at SOFF); OWN_SURF: a retained IOSurface of our own whose OGPU_IMPORT
	 * is h (pages through the SMMU: no contiguous memory, outside the kernel's OGPU_ALLOC
	 * pool); neither: an OGPU_ALLOC of its own */
	uint32_t slab;
	uint64_t soff;
	void *own_surf;
	uint32_t census;        /* objects.c census bucket + 1 while counted */
	void (*on_destroy)(struct om_res *r);   /* surface.c: IOSurface release, NoCopy deallocator */
	void *nocopy_block;     /* newTextureWithBytesNoCopy: deallocator (copied block) */
	void *nocopy_ptr;
	uint64_t nocopy_len;
	/* tiled.c (om_tl.h): a texture's TILE5_3 copy for fragment sampling, roots only (tiled.c's lock):
	 * its bookkeeping, the copy (a texture object of the driver's own, retained; its state), and
	 * TL_SHADOW on the copy itself */
	struct om_tl tl;
	id tl_obj;
	struct om_res *tl_res;
	int tl_shadow;
	uint32_t tl_open;       /* uncommitted command buffers whose draws sampled the copy */
	/* tscan.c (OCEANMETAL_TILED_SCANOUT): the scanout private copy (OM_SURF_SCANOUT, roots only) has a
	 * TILE5_3 form the render passes draw into (TSC_OBJ, a texture of the driver's own; its state);
	 * TSC_STATE (OM_TSC_*, in encode order, tscan.c's lock) says which form holds the newest pixels */
	uint8_t tsc_on;
	uint8_t tsc_state;
	id tsc_obj;
	struct om_res *tsc_res;
};

/* views resolve to the resource that owns the memory */
static inline struct om_res *om_root(struct om_res *r) { return r && r->base ? r->base : r; }
/* R's handle belongs to a /dev/oceangpu open that is gone (IOSurfaces re-import, the rest is lost) */
static inline int res_stale(struct om_res *r) { r = om_root(r); return r && r->h && r->gen != g_gpu_gen && !r->surf; }

/* new memory for R (len set): mapped GPU memory when om_map_ok(), else a shadow plus a lazy GPU
 * copy; INIT (len bytes) or zeroes; CACHED picks the mapping's cache mode; 0 on failure */
int res_backing(struct om_res *r, const void *init, int cached);
int res_gpu(struct om_res *r);          /* make sure the resource has GPU memory */
/* the resource is copied (shadow or IOSurface copy), not shared with the GPU */
static inline int res_copied(const struct om_res *r) { return r->h && !r->mapped && !r->import; }
int res_flush(struct om_res *r);        /* CPU -> GPU: copy, or clean the cache */
int res_invalidate(struct om_res *r);   /* GPU -> CPU: copy back, or invalidate the cache */
/* after GPU work wrote R: res_invalidate, or for a texture only the driver's own code reads by CPU
 * (not an IOSurface someone else can map, not a buffer's memory) only marked gpu_stale: the
 * invalidate runs at the next CPU access (res_cpu_view), usually never (OCEANMETAL_LAZY_INVAL=0: off) */
int res_after_gpu(struct om_res *r);
/* before the CPU reads or writes R's memory (getBytes:, replaceRegion:, CPU blit steps, the dump,
 * the CPU publish): the invalidate res_after_gpu left out, if any; 0 if it failed */
int res_cpu_view(struct om_res *r);
uint64_t om_lazy_inval_skipped(void);   /* invalidates left out (frames2 line), bytes */
void res_destroy(struct om_res *r);
void res_dealloc(id self, SEL _cmd);   /* -dealloc of buffers and textures */
/* omperf.c: timing wrappers on the allocating / compiling methods (after every class is set up);
 * the frame line's "frame CPU:" line for a window of N frames (encode ENC ticks on average), then
 * the next window's start (N 0: only that; cmdbuf.c's frame-line lock held) */
int om_perf_hooks(Class dev);
void om_perf_window(uint64_t n, uint64_t enc);
/* IOSurface textures (surface.c) */
int om_surf_gpu(struct om_res *r);      /* import, or allocate the copy */
/* an IOSurface of our own (W x HT, BPE bytes per pixel, PITCH, pixel format FMT, at least MINLEN bytes) */
IOSurfaceRef om_priv_surface(uint32_t w, uint32_t ht, uint32_t pitch, uint32_t bpe, uint32_t fmt, uint64_t minlen);
int om_surf_sync(struct om_res *r, int to_gpu); /* gpu lock held */
/* the driver's CPU wrote IOSurface texture R's memory (replaceRegion:, a CPU blit step): a write
 * lock and unlock bump the surface's seed, as any IOSurface writer does (cmdbuf.c seed_skip) */
void om_surf_cpu_wrote(struct om_res *r);
int om_seed_skip_on(void);           /* cmdbuf.c: OCEANMETAL_SEED_SKIP=1 */
/* cmdbuf.c: the API 5 GPU-only hints (OCEANMETAL_GPU_ONLY, default on with an API 5 kernel):
 * SUBMIT2's OGPU_RES_GPU_ONLY for IOSurface render targets only the GPU wrote, OGPU_SYNC_SWAP on
 * their post-GPU invalidate (docs/60fps-plan.md section 12) */
int om_gpu_only_on(void);
/* a command buffer that wrote R is done (retired, or the synchronous commit ran): the display's
 * scanout surface gets the private copy's pixels (OM_SURF_SCANOUT; nothing for any other R) */
void om_surf_publish(struct om_res *r);
struct om_cb;
/* GPU publish (OCEANMETAL_SCANOUT_PUBLISH, default gpu): at commit, C wrote R, the display's scanout
 * surface: append a full-surface 2D-engine blit of the private copy into the surface's memory after
 * all of C's other GPU work; 1 appended (*SLOT: its timestamp slot), 0: publish on the CPU at
 * retirement (om_surf_publish) */
int om_surf_publish_emit(struct om_cb *c, struct om_res *r, uint32_t *slot);
/* C (that appended R's blit) is done: statistics, CPU caches of the surface invalidated (OK: it ran) */
void om_surf_published(struct om_res *r, uint32_t slot, int ok);
/* the display surface's import handle R's GPU publish writes (0: none), for the SUBMIT2 list */
static inline uint32_t om_surf_scan_handle(const struct om_res *r) { return r->scan_h && r->scan_gen == g_gpu_gen ? r->scan_h : 0; }
/* a SUBMIT2 list left that import out: clean it the driver's way (sched lock held) */
void om_surf_scan_clean(struct om_res *r);
/* the IOSurface id of the display's scanout memory (looked up once; 0: none), and mtl-probe's override */
uint32_t om_scanout_id(void);
void om_scanout_set(uint32_t id);
/* OCEANMETAL_DUMP: "WxH fmt F pitch P ga A" plus "surface S plane P import|copy|repack" */
void om_res_describe(struct line *l, struct om_res *r);
uint32_t om_dump_limit(void);           /* objects.c: OCEANMETAL_DUMP frames, 0 off */

/* texture layout and formats (surface.c) */
uint32_t om_format_bpp(uint64_t fmt);   /* 0: not supported */
/* fill bpp/pitch/level tables/len from w, ht, depth, layers, levels, fmt; 0 if too big */
int om_tex_layout(struct om_res *r, uint32_t pitch0);
static inline uint32_t om_lvl(uint32_t v, uint32_t l) { v >>= l; return v ? v : 1; }
static inline uint32_t om_bpp(const struct om_res *r) { return r->bpp ? r->bpp : 4; }
/* images (array layers / cube faces / 3D slices) in LEVEL */
static inline uint32_t om_images(const struct om_res *r, uint32_t level)
{
	return r->type == MTL_TEX_3D ? om_lvl(r->depth, level) : (r->layers ? r->layers : 1);
}
/* address of (level, slice, x, y) in the CPU copy; NULL when out of range */
uint8_t *om_tex_ptr(struct om_res *r, uint32_t level, uint32_t slice, uint64_t x, uint64_t y);

/* ------------------------------------------------------------ queue, command buffer */

struct om_queue {
	id label;
	uint32_t ncb;
	uint64_t gpu_priority, bg_priority;
	dispatch_queue_t completion;    /* retained, NULL: the driver's own serial queue */
	dispatch_queue_t submission;    /* retained, unused (cmdbuf.c's own order is the submission order) */
};

/* resources a command buffer lists (those that need sync: IOSurfaces, cached buffers); more than
 * OGPU_MAXRES imports are split between the SUBMIT2 list and the driver's own cleaning
 * (om_reslist_split) */
#define CB_MAXTARGETS 512
#define CB_MAXCHUNKS 64     /* stream chunks per command buffer (cb_stream_chain) */
#define CB_INLINE_SEGS 3

/* A command buffer is a list of steps run in order: GPU work (a range of the
 * IB) and CPU work (blit ops); cmdbuf.c turns them into om_sched segments. */
struct om_step {
	struct om_step *next;
	uint32_t dw_end;        /* the GPU range before this step ends here (c->s.n at record time) */
	void (*run)(struct om_step *st);        /* earlier GPU work finished and read back */
	void (*drop)(struct om_step *st);       /* releases what the step holds */
	id obj[2];              /* retained */
	uint64_t a[16];
	int tl_dst;             /* tiled.c: obj[1]'s pending write is counted (om_tl_step_*) */
};

#define OM_GT_PASSES 48u     /* render passes timed per command buffer */
/* gputime.c: what a timed pass drew (for the "GPU passes" line) */
struct om_gt_pass {
	const char *fs;         /* its longest fragment shader (cache name), NULL: no M8 draw */
	uint32_t fs_instrs;     /* that shader's length (instructions, the cache's INSTRLEN) */
	uint16_t w, h, draws, fallback;
	uint16_t gm_bins;       /* run in GMEM (gmem.c): its bins; 0: in memory */
	uint8_t load;           /* MTLLoadAction of colour attachment 0 */
	uint8_t surf;           /* its texture is an IOSurface (CoreAnimation's swap surfaces), else offscreen */
	uint32_t tex_kb;        /* the draws' fragment textures, KB summed per draw (OCEANMETAL_PASSLOG) */
	uint32_t blend;         /* draws with blending on (OCEANMETAL_PASSLOG) */
	uint32_t tiled;         /* draws that sampled a TILE5_3 copy (tiled.c, OCEANMETAL_PASSLOG) */
	uint32_t aniso;         /* draws with an anisotropic fragment sampler (OCEANMETAL_PASSLOG) */
};
struct om_cb {
	int status;
	id queue;               /* retained */
	uint32_t *dw;
	struct om_pm4 s;
	int bad;
	uint32_t ndraws;
	uint32_t fs_slot[CB_MAXCLEARS];         /* pinned clear shaders (om_clear_fs) */
	uint32_t nfs;
	struct om_res *targets[CB_MAXTARGETS];  /* every resource the GPU work uses that needs sync */
	id target_objs[CB_MAXTARGETS];  /* retained */
	uint8_t target_written[CB_MAXTARGETS];  /* GPU writes it: read back after GPU work */
	uint32_t ntargets;
	struct om_hlist done, sched;    /* completed / scheduled handlers (copied blocks), any number, in order */
	id label;
	uint32_t seq, rbbm, nsubmit;
	uint32_t nsubmit2;      /* of the nsubmit: OGPU_SUBMIT2 (kernel cache maintenance + surface fence) */
	/* cmdbuf.c */
	struct om_step *steps, **steps_tail;
	uint32_t nsteps;
	id error;               /* retained NSError, nil while fine */
	uint64_t protection;
	uint64_t t_kernel_start, t_kernel_end, t_gpu_start, t_gpu_end;  /* mach_absolute_time */
	dispatch_group_t group; /* entered at commit, left at completion */
	dispatch_group_t sgroup;        /* entered at commit, left when scheduled */
	os_unfair_lock hlock;   /* done/sched lists, fired */
	int fired_sched, fired; /* scheduled / completion reached: those handlers are dispatched as they come */
	uint8_t target_counted[CB_MAXTARGETS];  /* IOSurfaceIncrementUseCount done */
	uint8_t target_busy[CB_MAXTARGETS];     /* counted in the resource's busy */
	struct om_job job;      /* the asynchronous path's scheduler entry */
	id self;                /* the command buffer object (not retained here) */
	int prepared;           /* first GPU range of this commit: IOSurfaces re-read */
	const char *why;        /* the failure reason (job.failed) */
	int bad_fail;           /* enum om_fail of an encode-time failure (bad), 0: Internal */
	char bad_why[128];      /* the first encode-time failure's reason (cb_fail), for the commit line and -error */
	int fail;               /* enum om_fail the command buffer ended with (-error's code) */
	struct om_seg seg_inline[CB_INLINE_SEGS];       /* job.seg when it fits (build_segs) */
	/* the stream's memory (cb_stream): an OGPU_ALLOC mapped write-combined (DW_H, its GPU address and
	 * open generation; submits reference it, nothing is copied) or malloc'ed (DW_H 0: copied into
	 * the IB ring at submit) */
	uint32_t dw_h, dw_gen;
	uint64_t dw_ga;
	/* growable stream (docs/metal-m10.md "Growable command streams"): c->dw / c->s are the chunk
	 * being written, at stream position DW_BASE; the full chunks before it (malloc'ed array) */
	uint32_t dw_base;
	struct om_chunk *chunks;
	uint32_t nchunks, chunks_cap;
	int unfenced;           /* a written import was left out of a SUBMIT2 list (om_reslist_split) */
	/* objects the GPU work uses that need no sync (write-combined buffers: arenas, code heap):
	 * retained until the command buffer retired (cb_hold) */
	id keep_inline[16];
	id *keep;
	uint32_t nkeep, keep_cap;
	/* frame statistics (cmdbuf.c frame line): first render encoder, submit ioctl time */
	uint64_t t_enc0, t_ioctl;
	/* gputime.c (OCEANMETAL_GPU_TIME): the passes' timestamp slots, open pass, a pass that could
	 * not be timed, the slot buffer's open generation, target pixels, GPU ticks (19.2 MHz) */
	uint16_t gt_slot[OM_GT_PASSES];
	uint32_t ngt, gt_gen;
	int gt_open, gt_lost;
	uint64_t gt_px, gt_exec;
	struct om_gt_pass gt_pass[OM_GT_PASSES];
	/* the frames2 line (cmdbuf.c): this command buffer's post-GPU sync and CPU steps (ticks) */
	uint64_t t_post, t_steps;
	/* the frames4 line (cmdbuf.c, docs/60fps-plan.md section 14): host ticks around the first
	 * submit ioctl, when the completion thread entered / left the OGPU_WAIT that saw it finish,
	 * the command buffers in flight at its first submit (it included), and (gputime.c) its first
	 * pass's start and last pass's end on the GPU's always-on counter (19.2 MHz; 0: not timed) */
	uint64_t t_ioc0, t_ioc1, t_kwe, t_kw;
	uint32_t inflight;
	uint64_t gt_first, gt_last;
	/* surface.c's GPU publish of the display's scanout surface: the target (index + 1; 0: none)
	 * whose finished frame the last GPU work of this command buffer blits into the panel's memory,
	 * and that blit's timestamp slot */
	uint32_t scan_pub, scan_slot;
	/* surface.c OCEANMETAL_SCANOUT_DIRTY: what this command buffer's GPU work writes of the scanout
	 * private copy: the union [sd_x0, sd_x1) x [sd_y0, sd_y1) of its draws' viewport-and-scissor
	 * rectangles (sd_any), or all of it (sd_full: a clear, a GMEM pass, a blit or compute write) */
	uint32_t sd_x0, sd_y0, sd_x1, sd_y1;
	uint8_t sd_any, sd_full;
	uint32_t gm_passes;     /* render passes run in GMEM (objects.c gm_finish) */
	/* tiled.c: targets whose pending GPU write is counted (om_tl_cb_write), this command buffer's
	 * id for om_tl.h, the tiled copies its stream builds (roots, kept alive by the list) */
	uint8_t target_tl[CB_MAXTARGETS];
	uint64_t tl_id;
	struct om_res *tl_bld[8];
	uint32_t ntl_bld;
	struct om_res *tl_use[8];       /* roots whose copy its draws sampled (tl_open counted) */
	uint32_t ntl_use;
	uint32_t ntl_w;         /* target_tl entries set */
	int tl_ended;           /* om_tl_cb_end ran */
	/* tscan.c: this stream retiles the scanout copy's linear form (L -> T) / untiles it (T -> L): a
	 * failure puts the state back (om_tsc_cb_failed); NOPUB: an untile for a CPU reader (no publish) */
	uint8_t tsc_tiled, tsc_untiled, tsc_nopub;
};
/* OBJ (resource R) stays alive until C retired and is synced as cb_use_read says; 0: the list is full */
int cb_hold(struct om_cb *c, id obj, struct om_res *r);

/* gputime.c: GPU-side render pass timing (OCEANMETAL_GPU_TIME=1) */
int om_gt_enabled(void);
void om_gt_pass_begin(struct om_cb *c, uint32_t w, uint32_t h);
void om_gt_pass_end(struct om_cb *c);
void om_gt_pass_load(struct om_cb *c, uint32_t load, int surf);        /* the open pass's loadAction, target */
void om_gt_pass_gmem(struct om_cb *c, uint32_t bins);   /* the open pass runs in GMEM */
/* objects.c: GMEM passes (gmem.c); OGPU_INFO's GMEM size; a command buffer with one failed */
extern uint32_t g_gmem_bytes;
void om_gm_cb_failed(struct om_cb *c);
void om_gt_finish(struct om_cb *c, int ok);
void om_gt_window_emit(void);   /* the "GPU passes" line of the frame-line window, then a new window */
int om_gt_init(Class cb, Class dev);

/* objects.c's encoder and other users */
void cb_fail(struct om_cb *c, const char *why);
int cb_add_target(struct om_cb *c, id tex, struct om_res *r);  /* a render target: GPU writes it */
int cb_use(struct om_cb *c, id obj, struct om_res *r, int gpu_writes);  /* any resource the CB uses */
/* a resource the GPU work reads: listed (retained, synced before the GPU) unless it needs no sync */
int cb_use_read(struct om_cb *c, id obj, struct om_res *r);
int cb_emit(struct om_cb *c, const struct om_draw *d);
/* the command buffer's stream (c->dw, c->s), from a pool (cmdbuf.c); 0: out of memory */
int cb_stream(struct om_cb *c);
/* the stream's length so far (every chunk) */
static inline uint32_t cb_dw_pos(const struct om_cb *c) { return c->dw_base + c->s.n; }
/* the chunk being written is full: end it (a complete draw is its last) and start another;
 * 0: out of memory, the chunk is empty, or CB_MAXCHUNKS reached */
int cb_stream_chain(struct om_cb *c);
/* at least NEED dwords free in the chunk being written (a new chunk when not); 0: none */
int cb_stream_room(struct om_cb *c, uint32_t need);
/* append a CPU step (blit.c); takes ownership of ST (malloc'd), 0 if the CB is not open */
int cb_add_step(struct om_cb *c, struct om_step *st);

struct om_block {
	void *isa;
	int flags, reserved;
	void (*invoke)(void *, ...);
	void *descriptor;
};

/* ------------------------------------------------------------ hot encoder selectors */

/*
 * CoreAnimation caches the IMPs of these render encoder selectors with
 * methodForSelector: (docs/metal-ca-usage.md section 2), so they are real
 * methods of OceanMTLRenderCommandEncoder (surface.c). Each IMP calls
 * through this table; a NULL entry logs the call once and does nothing.
 * The draw/state code fills the table (or adds its own methods to the
 * class before om_surface_init runs, which then keeps them).
 */
struct om_enc_hot {
	void (*setFragmentTexture)(id enc, id tex, uint64_t index);
	void (*setFragmentSamplerState)(id enc, id sampler, uint64_t index);
	void (*setVertexBuffer)(id enc, id buf, uint64_t offset, uint64_t index);
	void (*setVertexBufferOffset)(id enc, uint64_t offset, uint64_t index);
	void (*setFragmentBuffer)(id enc, id buf, uint64_t offset, uint64_t index);
	void (*setFragmentBufferOffset)(id enc, uint64_t offset, uint64_t index);
	void (*drawIndexed)(id enc, uint64_t prim, uint64_t count, uint64_t type, id ibuf, uint64_t ioff);
	void (*setDepthStencilState)(id enc, id dss);
};
extern struct om_enc_hot om_enc_hot;

/* ------------------------------------------------------------ events, drawables (events.c, drawable.c) */

/* docs/metal-cametallayer.md: MTLEvent / MTLSharedEvent signalled and waited for on the CPU, and
 * presentDrawable: run when the command buffer completed. cmdbuf.c calls these hooks. */
int om_events_init(Class dev, Class cb);
int om_ev_commit_hook(id self, struct om_cb *c);        /* 1: commit held (encodeWaitForEvent:) */
void om_ev_cb_done(struct om_cb *c, dispatch_queue_t dq);       /* Completed/Error: signals, presents on DQ */
void om_ev_cb_dealloc(struct om_cb *c);
void om_cb_commit_now(id self);         /* cmdbuf.c: the rest of a held -commit (GPU submit) */

/* ------------------------------------------------------------ init */

int om_cmdbuf_init(Class dev);
int om_blit_init(Class dev);
/* blit.c, for surface.c's GPU publish: the whole W x H image (BPP bytes a texel, PITCH bytes a row)
 * at GPU address SRC copied to DST on the 2D engine at the end of C's stream, between two GPU
 * timestamps (RB_DONE_TS) at TS and TS + 8; 1 emitted, 0 nothing (no room, no GPU, unaddressable) */
void om_cb_scan_rect(struct om_cb *c, struct om_res *rt, const uint32_t rect[4]);   /* a draw into RT wrote RECT */
/* RECT ([x0, x1) x [y0, y1)), when not NULL: only that rectangle, the same place on both sides */
int om_blit_publish(struct om_cb *c, uint32_t bpp, uint64_t src, uint64_t dst, uint32_t pitch, uint32_t w, uint32_t h,
    const uint32_t *rect,
    uint64_t ts);
int om_compute_init(Class dev);       /* compute.c (M11) */
int om_tile_init(Class dev);          /* tile.c: tile shaders unsupported (docs/metal-tile-shaders.md) */
struct om_cb *om_enc_cb(id enc);      /* objects.c: a render encoder's command buffer state, NULL if none */
int om_surface_init(Class dev);

/* tiled.c: TILE5_3 copies of large static textures for fragment sampling (om_tl.h,
 * OCEANMETAL_TILED=1). blit.c's 2D copy into such a copy: */
int om_blit_tile(struct om_cb *c, uint32_t bpp, uint64_t sga, uint32_t spitch, uint64_t dga, uint32_t dpitch, uint32_t drows,
    uint32_t w, uint32_t h);
int om_tl_init(Class dev);
/* cmdbuf.c cb_use: C lists R (target index I) as written by its GPU work */
void om_tl_cb_write(struct om_cb *c, uint32_t i, struct om_res *r);
/* C committed (OK 1) or went away uncommitted (OK 0): its writes counted, its builds settled */
void om_tl_cb_end(struct om_cb *c, int ok);
/* cb_finish: C's GPU work failed: the copies its stream built may hold anything */
void om_tl_cb_failed(struct om_cb *c);
/* a CPU step writing ST->obj[1] is recorded / ran or was dropped */
void om_tl_step_begin(struct om_cb *c, struct om_step *st);
void om_tl_step_end(struct om_step *st);
/* the driver's CPU wrote texture R (replaceRegion:, a CPU blit step) */
void om_tl_cpu_wrote(struct om_res *r);
/* objects.c: a render pass of C starts (nothing of it in the stream yet): queued copies are built */
void om_tl_pass_start(struct om_cb *c);
/* render.c: a draw of command buffer CB samples TEX, whose descriptor *T texture_view filled; 1: *T now
 * describes the tiled copy, which *SOBJ is (the caller keeps it with the command buffer) */
struct oa5_texture;
int om_tl_sample(id cb, id tex, struct oa5_texture *t, id *sobj);
/* res_destroy: R's copy goes with it */
void om_tl_res_destroy(struct om_res *r);

/*
 * tscan.c: the scanout private copy drawn in the TILE5_3 layout (OCEANMETAL_TILED_SCANOUT=1,
 * docs/60fps-plan.md section 10.4). Two forms of one image: L, the linear private copy (r->ga,
 * r->cpu: what every CPU reader and the CPU publish see) and T (tsc_res: render passes, sampling, GPU
 * blits). OM_TSC_L: L is newer, OM_TSC_T: T is newer, OM_TSC_BOTH: equal.
 */
enum { OM_TSC_L, OM_TSC_T, OM_TSC_BOTH };
static inline int om_tsc(const struct om_res *r) { r = om_root((struct om_res *)r); return r && r->tsc_on; }
/* OCEANMETAL_TILED_SCANOUT (or mtl-probe's -oceanSetTiledScanout:) for scanout copies made from now on */
int om_tsc_mode(void);
/* surface.c scan_alloc: R's private copy (fresh, or again after a re-open) takes part; L holds the pixels */
void om_tsc_init_res(struct om_res *r);
/* objects.c: a render pass of C into level LEVEL / slice SLICE of R (TEX) starts: 1 = it draws into
 * T at *GA, *PITCH (TILE5_3; T made, retiled from L first if L is newer); 0 = linear (not a tiled
 * scanout copy); -1 = the command buffer fails (why logged) */
int om_tsc_pass_begin(struct om_cb *c, id tex, struct om_res *r, uint32_t level, uint32_t slice, uint64_t *ga,
    uint32_t *pitch);
/* render.c texture_view: a draw samples TEX: 1 = *T now describes T (TILE5_3), *SOBJ to keep */
int om_tsc_sample(id cb, id tex, struct oa5_texture *t, id *sobj);
/* blit.c gpu_tex_region: the 2D-engine surface of R's LEVEL for a copy reading (WRITE 0) or writing
 * it; EMIT 1: the copy is emitted now (state follows). 1 = *S is T and *TILE 3; 0 = leave *S (linear,
 * or not a tiled scanout copy); -1 = the 2D engine cannot do it (CPU path) */
struct om_b2d_surf;
int om_tsc_blit_surf(struct om_cb *c, struct om_res *r, uint32_t level, int write, int emit, struct om_b2d_surf *s,
    uint32_t *tile);
/* cmdbuf.c cb_add_step, before the step's place in the stream: a CPU step reading or writing the tiled
 * scanout copy gets L untiled first (in the GPU range before it); a write leaves L the newer form */
void om_tsc_step(struct om_cb *c, struct om_step *st);
/* surface.c publish: 1 = publish from T (*GA, *PITCH, *ROWS; listed with C), 0 = from L */
int om_tsc_publish_src(struct om_cb *c, struct om_res *r, uint64_t *ga, uint32_t *pitch, uint32_t *rows);
/* the GPU publish was not emitted: untile T into L at the end of C's stream for the CPU publish; 1 done */
int om_tsc_linearize(struct om_cb *c, id tex, struct om_res *r);
/* a GPU publish from T was emitted (PART: a dirty rectangle) */
void om_tsc_published(int part);
/* cmdbuf.c: the caller is the completion thread (it must not wait for a command buffer) */
int om_on_completion_thread(void);
/* surface.c tex_copy (getBytes:, replaceRegion:): L made current first (a command buffer of its own,
 * waited for) if T is newer; WRITE: L is the newer form afterwards */
void om_tsc_cpu_access(struct om_res *r, int write);
/* cmdbuf.c cb_finish / commit of a bad command buffer: what its stream did to the forms did not happen */
void om_tsc_cb_failed(struct om_cb *c);
void om_tsc_res_destroy(struct om_res *r);
/* surface.c's publish line: the tiled scanout counters */
void om_tsc_put_counters(struct line *l);
int om_tsc_init(Class dev);
/* blit.c: T (SGA, SPITCH, SROWS) -> linear DGA (DPITCH), RECT or the whole W x H; TS timestamps (0: none) */
int om_blit_untile(struct om_cb *c, uint32_t bpp, uint64_t sga, uint32_t spitch, uint32_t srows, uint64_t dga, uint32_t dpitch,
    uint32_t w, uint32_t h, const uint32_t *rect, uint64_t ts);

#endif
