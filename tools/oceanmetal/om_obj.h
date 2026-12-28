/*
 * Internal interface between the OceanMetal object files (all hidden):
 *   objects.c  classes, GPU access, buffers, textures, render encoder, pipeline
 *   cmdbuf.c   command queue and command buffer (commit, handlers, timing)
 *   blit.c     blit command encoder (CPU copies run in order at commit)
 *   surface.c  IOSurface textures, texture views, image upload paths,
 *              depth-stencil state, device queries CoreAnimation needs
 * SPDX-License-Identifier: MIT
 */
#ifndef OM_OBJ_H
#define OM_OBJ_H
#include "runtime.h"
#include "om.h"
#include "oceangpu.h"
#include "om_pm4.h"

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
#define RING_FS_SLOTS   16u             /* clear-color fragment shaders, one page each */
#define RING_IB         0x10000u
#define RING_SIZE       0x40000u
#define IB_MAX_DW       ((RING_SIZE - RING_IB) / 4u)
#define SUBMIT_TIMEOUT_MS 2000u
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

enum { K_QUEUE, K_CB, K_RENC, K_BUF, K_TEX, K_PIPE, K_BLIT, K_DSS, K_N };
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
extern uint32_t g_api;          /* OGPU_VERSION: 1 (no MAP/IMPORT) or 2 */
extern struct ogpu_alloc g_ctl, g_ring;
int gpu_alloc(uint64_t size, uint32_t *h, uint64_t *ga);
int gpu_xfer(unsigned long req, uint32_t h, uint64_t off, const void *p, uint64_t len);
void gpu_free(uint32_t h);
int om_gpu_open(unsigned timeout_s);

/* ------------------------------------------------------------ resources */

#define OM_MAXLEVELS 15

struct om_res {
	int is_tex;
	uint32_t h;             /* OGPU handle, 0 until the GPU allocation exists */
	uint64_t ga, gsize;
	uint8_t *cpu;           /* the shadow (or the IOSurface plane, see surf) */
	uint64_t len;
	uint64_t options;
	uint32_t w, ht, pitch, swap;    /* level 0 */
	uint64_t fmt, usage;
	int dirty;              /* the shadow is newer than the GPU copy */
	int mapped;             /* r->cpu is the GPU memory itself (future kernel mmap); 0 today */
	id label;
	/* textures (surface.c fills these through om_tex_layout) */
	uint32_t bpp;           /* bytes per pixel; 0 means 4 (old code paths) */
	uint32_t type, depth, layers, levels;   /* MTLTextureType, 3D depth, array length (x6 for cubes), mips */
	uint64_t level_off[OM_MAXLEVELS];       /* byte offset of each level's first image */
	uint32_t level_pitch[OM_MAXLEVELS];     /* bytes per row of each level */
	uint32_t level_rows[OM_MAXLEVELS];      /* rows per image of each level (height padded) */
	int rt_ok;              /* the PM4 path can render into it (RGBA8/BGRA8, 64-byte pitch) */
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
	uint64_t view_off;      /* views: byte offset into the parent's memory */
	void (*on_destroy)(struct om_res *r);   /* surface.c: IOSurface release, NoCopy deallocator */
	void *nocopy_block;     /* newTextureWithBytesNoCopy: deallocator (copied block) */
	void *nocopy_ptr;
	uint64_t nocopy_len;
};

/* views resolve to the resource that owns the memory */
static inline struct om_res *om_root(struct om_res *r) { return r && r->base ? r->base : r; }

#define OM_MAXLIVE 256
extern struct om_res *g_live[OM_MAXLIVE];        /* buffers, uploaded at every commit */
extern os_unfair_lock g_live_lock;
int res_gpu(struct om_res *r);          /* make sure the resource has GPU memory */
int res_flush(struct om_res *r);        /* CPU copy -> GPU (gpu lock held) */
int res_invalidate(struct om_res *r);   /* GPU -> CPU copy (gpu lock held) */
void res_destroy(struct om_res *r);
void res_dealloc(id self, SEL _cmd);   /* -dealloc of buffers and textures */
/* IOSurface textures (surface.c) */
int om_surf_gpu(struct om_res *r);      /* import, or allocate the copy */
int om_surf_sync(struct om_res *r, int to_gpu); /* gpu lock held */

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
	dispatch_queue_t submission;    /* retained, unused (commit is synchronous) */
};

#define CB_MAXTARGETS 32
#define CB_MAXBLOCKS 16

/* A command buffer is a list of steps run in order at commit: GPU work (a
 * range of the IB) and CPU work (blit ops). */
struct om_step {
	struct om_step *next;
	uint32_t dw_end;        /* the GPU range before this step ends here (c->s.n at record time) */
	void (*run)(struct om_step *st);        /* gpu lock held */
	void (*drop)(struct om_step *st);       /* releases what the step holds */
	id obj[2];              /* retained */
	uint64_t a[16];
};

struct om_cb {
	int status;
	id queue;               /* retained */
	uint32_t *dw;
	struct om_pm4 s;
	int bad;
	uint32_t ndraws;
	uint32_t fs[RING_FS_SLOTS][32];
	uint32_t nfs;
	struct om_res *targets[CB_MAXTARGETS];
	id target_objs[CB_MAXTARGETS];  /* retained */
	uint8_t target_written[CB_MAXTARGETS];  /* GPU writes it: read back after GPU work */
	uint32_t ntargets;
	void *done[CB_MAXBLOCKS], *sched[CB_MAXBLOCKS];
	uint32_t ndone, nsched;
	id label;
	uint32_t seq, rbbm;
	/* cmdbuf.c */
	struct om_step *steps, **steps_tail;
	uint32_t nsteps;
	id error;               /* retained NSError, nil while fine */
	uint64_t protection;
	uint64_t t_kernel_start, t_kernel_end, t_gpu_start, t_gpu_end;  /* mach_absolute_time */
	dispatch_group_t group; /* entered at commit, left at completion */
	os_unfair_lock hlock;   /* done/sched lists, fired */
	int fired;              /* completion reached: handlers are dispatched as they come */
	uint8_t target_counted[CB_MAXTARGETS];  /* IOSurfaceIncrementUseCount done */
};

/* objects.c's encoder and other users */
void cb_fail(struct om_cb *c, const char *why);
int cb_add_target(struct om_cb *c, id tex, struct om_res *r);  /* a render target: GPU writes it */
int cb_use(struct om_cb *c, id obj, struct om_res *r, int gpu_writes);  /* any resource the CB uses */
int cb_emit(struct om_cb *c, const struct om_draw *d);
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

/* ------------------------------------------------------------ init */

int om_cmdbuf_init(Class dev);
int om_blit_init(Class dev);
int om_surface_init(Class dev);

#endif
