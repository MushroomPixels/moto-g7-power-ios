/*
 * OceanMetal M6 objects: command queue, command buffer, render command
 * encoder, buffer, texture and render pipeline state, on /dev/oceangpu
 * (tools/oceangpu/oceangpu.h). See docs/metal-m6.md.
 *
 * All classes are plain NSObject subclasses made at load time (no SDK),
 * each with one ivar "_om" pointing to a calloc'd C state struct; they
 * adopt the matching Metal protocols so conformsToProtocol: holds (Metal's
 * -[MTLRenderPassColorAttachmentDescriptorInternal setTexture:] checks
 * MTLTextureImplementation when validation is on). A selector they do not
 * implement is logged once and forwarded to the null sink (returns 0/nil).
 *
 * Memory: /dev/oceangpu has no mmap (d_mmap = eno_mmap), so every buffer
 * and texture has a CPU shadow (calloc) plus a GPU allocation (OGPU_ALLOC,
 * made lazily, physically contiguous); -contents is the shadow. A commit
 * copies the shadows in with OGPU_WRITE (all live buffers; the render
 * targets when the CPU changed them), submits, and copies the render
 * targets back with OGPU_READ. A kernel mmap of the buffers would remove
 * both copies.
 *
 * Execution: OGPU_SUBMIT waits for the GPU, so -commit runs the whole
 * command buffer on the calling thread, sets the status (Completed or
 * Error) and calls the scheduled and completed handlers before it returns;
 * -waitUntilCompleted then has nothing to wait for.
 *
 * Rendering: each draw is the full M5 sequence (om_pm4.h). loadAction
 * Clear is a draw of the M5 triangle scaled to cover the target with the
 * M5 fragment shader's immediates set to the clear color; the only
 * pipeline is the built-in M5 triangle (newRenderPipelineStateWithDescriptor:
 * with no vertex function), drawn by drawPrimitives:Triangle 0 3.
 *
 * SPDX-License-Identifier: MIT
 */
#include "runtime.h"
#include "om.h"
#include "oceangpu.h"
#include "om_pm4.h"
#include "m8.h"

/* Metal enums (MTLPixelFormat, MTLTextureType, ...) */
#define MTL_PF_RGBA8UNORM       70
#define MTL_PF_BGRA8UNORM       80
#define MTL_TEX_2D              2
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
#define OD_MAXSIZE_GUESS (16ull << 20)  /* the kernel's per-buffer limit (OD_MAXSIZE) */

/* ------------------------------------------------------------ helpers */

static void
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

static SEL S(const char *n) { return sel_registerName(n); }
static id msg_id(id o, const char *s) { return ((id (*)(id, SEL))objc_msgSend)(o, S(s)); }
static uint64_t msg_u64(id o, const char *s) { return ((uint64_t (*)(id, SEL))objc_msgSend)(o, S(s)); }
static id msg_id_u64(id o, const char *s, uint64_t a) { return ((id (*)(id, SEL, uint64_t))objc_msgSend)(o, S(s), a); }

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

static void
logf2(const char *a, const char *b, uint64_t v1, const char *c, uint64_t v2)
{
	struct line l;
	line_begin(&l);
	put_s(&l, a);
	if (b) {
		put_s(&l, b);
		put_x(&l, v1);
	}
	if (c) {
		put_s(&l, c);
		put_x(&l, v2);
	}
	line_emit(&l);
}

/* ------------------------------------------------------------ classes */

enum { K_QUEUE, K_CB, K_RENC, K_BUF, K_TEX, K_PIPE, K_N };
static const char *const k_name[K_N] = {
	"OceanMTLCommandQueue", "OceanMTLCommandBuffer", "OceanMTLRenderCommandEncoder",
	"OceanMTLBuffer", "OceanMTLTexture", "OceanMTLRenderPipelineState",
};
static Class g_cls[K_N];
static long g_ivoff[K_N];
static id g_device;             /* the one OceanMTLDevice (not retained) */

int
om_is_own_class(Class c)
{
	for (int k = 0; k < K_N; k++) {
		if (c && c == g_cls[k]) {
			return 1;
		}
	}
	return 0;
}

static void *
ST(id o, int k)
{
	if (o == NULL || object_getClass(o) != g_cls[k]) {
		return NULL;
	}
	return *(void **)((char *)o + g_ivoff[k]);
}

static id
om_create(int k, void *state)
{
	id o = msg_id(msg_id((id)g_cls[k], "alloc"), "init");
	if (o) {
		*(void **)((char *)o + g_ivoff[k]) = state;
	} else {
		free(state);
	}
	return o;
}

static void
super_dealloc(id self)
{
	struct objc_super sup = { self, objc_getClass("NSObject") };
	((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, S("dealloc"));
}

static void
set_obj(id *slot, id v)
{
	if (v) {
		objc_retain(v);
	}
	if (*slot) {
		objc_release(*slot);
	}
	*slot = v;
}

#define NOTE(self, cmd) om_note(ORIG_IMPL, (self), (cmd), NULL, NULL)

/* ------------------------------------------------------------ GPU */

static os_unfair_lock g_gpu_lock;
static int g_fd = -1;
static int g_open_logged;
static struct ogpu_alloc g_ctl, g_ring;

static int
gpu_alloc(uint64_t size, uint32_t *h, uint64_t *ga)
{
	struct ogpu_alloc a = { size, 0, 0, 0 };
	if (g_fd < 0 || ioctl(g_fd, OGPU_ALLOC, &a) != 0) {
		return 0;
	}
	*h = a.handle;
	*ga = a.gpu_addr;
	return 1;
}

static int
gpu_xfer(unsigned long req, uint32_t h, uint64_t off, const void *p, uint64_t len)
{
	struct ogpu_xfer x = { h, 0, off, (uint64_t)(uintptr_t)p, len };
	return g_fd >= 0 && len && ioctl(g_fd, req, &x) == 0;
}

static void
gpu_free(uint32_t h)
{
	if (g_fd >= 0 && h) {
		(void)ioctl(g_fd, OGPU_FREE, &h);
	}
}

/* Lock held. */
static int
gpu_try_open(void)
{
	if (g_fd >= 0) {
		return 1;
	}
	int fd = open("/dev/oceangpu", O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		if (!g_open_logged) {
			g_open_logged = 1;
			om_log("cannot open /dev/oceangpu (root only, boot-arg oceangpu=5, one open at a time): ",
			    "no GPU yet");
		}
		return 0;
	}
	struct ogpu_info info = { 0, 0, 0, 0 };
	if (ioctl(fd, OGPU_INFO, &info) != 0 || !info.ready) {
		logf2("/dev/oceangpu: INFO failed or GPU not ready", ": chip ", info.chip_id, ", ready ", info.ready);
		(void)close(fd);
		return 0;
	}
	g_fd = fd;
	if (!gpu_alloc(CTL_SIZE, &g_ctl.handle, &g_ctl.gpu_addr) ||
	    !gpu_alloc(RING_SIZE, &g_ring.handle, &g_ring.gpu_addr) ||
	    !gpu_xfer(OGPU_WRITE, g_ctl.handle, CTL_VS, om_tri_vs, sizeof(om_tri_vs)) ||
	    !gpu_xfer(OGPU_WRITE, g_ctl.handle, CTL_FS, om_tri_fs, sizeof(om_tri_fs))) {
		om_log("/dev/oceangpu: allocating the control buffers failed", NULL);
		(void)close(fd);        /* the kernel frees what was allocated */
		g_fd = -1;
		g_ctl.handle = g_ring.handle = 0;
		return 0;
	}
	struct line l;
	line_begin(&l);
	put_s(&l, "/dev/oceangpu open: chip ");
	put_x(&l, info.chip_id);
	put_s(&l, ", gmem ");
	put_x(&l, info.gmem_bytes);
	put_s(&l, ", ctl at ");
	put_x(&l, g_ctl.gpu_addr);
	put_s(&l, ", ring at ");
	put_x(&l, g_ring.gpu_addr);
	line_emit(&l);
	return 1;
}

static int
om_gpu_open(unsigned timeout_s)
{
	for (unsigned t = 0;; t++) {
		os_unfair_lock_lock(&g_gpu_lock);
		int ok = gpu_try_open();
		os_unfair_lock_unlock(&g_gpu_lock);
		if (ok || t >= timeout_s) {
			return ok;
		}
		(void)sleep(1);
	}
}

/* ------------------------------------------------------------ resources */

struct om_res {
	int is_tex;
	uint32_t h;             /* OGPU handle, 0 until the GPU allocation exists */
	uint64_t ga, gsize;
	uint8_t *cpu;           /* the shadow */
	uint64_t len;
	uint64_t options;
	uint32_t w, ht, pitch, swap;
	uint64_t fmt, usage;
	int dirty;              /* the shadow is newer than the GPU copy */
	int mapped;             /* r->cpu is the GPU memory itself (future kernel mmap); 0 today */
	id label;
};

#define OM_MAXLIVE 64
static struct om_res *g_live[OM_MAXLIVE];        /* buffers, uploaded at every commit */
static os_unfair_lock g_live_lock;

/* Make sure the resource has GPU memory. */
static int
res_gpu(struct om_res *r)
{
	if (r->h) {
		return 1;
	}
	if (!om_gpu_open(0)) {
		return 0;
	}
	uint64_t sz = (r->len + 4095) & ~4095ull;
	os_unfair_lock_lock(&g_gpu_lock);
	int ok = gpu_alloc(sz, &r->h, &r->ga);
	os_unfair_lock_unlock(&g_gpu_lock);
	if (!ok) {
		logf2("OGPU_ALLOC failed", " for bytes ", sz, NULL, 0);
		r->h = 0;
		r->ga = 0;
		return 0;
	}
	r->gsize = sz;
	r->dirty = 1;
	return 1;
}

static void
res_destroy(struct om_res *r)
{
	if (r == NULL) {
		return;
	}
	if (!r->is_tex) {
		os_unfair_lock_lock(&g_live_lock);
		for (int i = 0; i < OM_MAXLIVE; i++) {
			if (g_live[i] == r) {
				g_live[i] = NULL;
			}
		}
		os_unfair_lock_unlock(&g_live_lock);
	}
	if (r->h) {
		os_unfair_lock_lock(&g_gpu_lock);
		gpu_free(r->h);
		os_unfair_lock_unlock(&g_gpu_lock);
	}
	set_obj(&r->label, NULL);
	free(r->cpu);
	free(r);
}

/*
 * The only two places that move resource data between the CPU and the GPU
 * (gpu lock held). Today r->cpu is a private shadow and these copy it with
 * OGPU_WRITE / OGPU_READ. With a kernel mmap of OGPU buffers, res_gpu()
 * would map the allocation, point r->cpu at the mapping (copying the shadow
 * in once), set r->mapped, and both functions become cache maintenance or
 * nothing; -contents, replaceRegion: and getBytes: already go through
 * r->cpu only.
 */
static int
res_flush(struct om_res *r)
{
	if (r->mapped || !r->h) {
		return 1;
	}
	r->dirty = 0;
	return gpu_xfer(OGPU_WRITE, r->h, 0, r->cpu, r->len);
}

static int
res_invalidate(struct om_res *r)
{
	if (r->mapped || !r->h) {
		return 1;
	}
	return gpu_xfer(OGPU_READ, r->h, 0, r->cpu, r->len);
}

/* ---- MTLBuffer */

static id
new_buffer(uint64_t len, uint64_t options, const void *bytes)
{
	if (len == 0 || len > OD_MAXSIZE_GUESS) {
		return NULL;
	}
	struct om_res *r = calloc(1, sizeof(*r));
	if (r == NULL) {
		return NULL;
	}
	r->cpu = calloc(1, (len + 15) & ~15ull);
	if (r->cpu == NULL) {
		free(r);
		return NULL;
	}
	r->len = len;
	r->options = options;
	if (bytes) {
		om_memcpy(r->cpu, bytes, len);
	}
	os_unfair_lock_lock(&g_live_lock);
	int slot = -1;
	for (int i = 0; i < OM_MAXLIVE && slot < 0; i++) {
		if (g_live[i] == NULL) {
			slot = i;
			g_live[i] = r;
		}
	}
	os_unfair_lock_unlock(&g_live_lock);
	if (slot < 0) {
		om_log("newBuffer: more than 64 live buffers", NULL);
		free(r->cpu);
		free(r);
		return NULL;
	}
	(void)res_gpu(r);       /* lazily again at gpuAddress / commit if the GPU is not open yet */
	return om_create(K_BUF, r);
}

static void *buf_contents(id self, SEL _cmd) { NOTE(self, _cmd); struct om_res *r = ST(self, K_BUF); return r ? r->cpu : NULL; }
static uint64_t buf_length(id self, SEL _cmd) { NOTE(self, _cmd); struct om_res *r = ST(self, K_BUF); return r ? r->len : 0; }
static uint64_t
buf_gpuAddress(id self, SEL _cmd)
{
	NOTE(self, _cmd);
	struct om_res *r = ST(self, K_BUF);
	return r && res_gpu(r) ? r->ga : 0;
}
static uint64_t buf_options(id self, SEL _cmd) { NOTE(self, _cmd); struct om_res *r = ST(self, K_BUF); return r ? r->options : 0; }
static uint64_t buf_storageMode(id self, SEL _cmd) { NOTE(self, _cmd); struct om_res *r = ST(self, K_BUF); return r ? (r->options >> 4) & 0xf : 0; }
static uint64_t buf_cpuCacheMode(id self, SEL _cmd) { NOTE(self, _cmd); struct om_res *r = ST(self, K_BUF); return r ? r->options & 0xf : 0; }
static uint64_t buf_allocatedSize(id self, SEL _cmd) { NOTE(self, _cmd); struct om_res *r = ST(self, K_BUF); return r ? (r->len + 4095) & ~4095ull : 0; }
static void buf_didModifyRange(id self, SEL _cmd, struct ns_range rg) { (void)rg; NOTE(self, _cmd); /* uploaded at every commit */ }
static uint64_t buf_setPurgeableState(id self, SEL _cmd, uint64_t st) { (void)st; NOTE(self, _cmd); return 2; /* NonVolatile */ }

/* ---- MTLTexture */

static id
dev_newTextureWithDescriptor(id self, SEL _cmd, id desc)
{
	NOTE(self, _cmd);
	if (desc == NULL) {
		return NULL;
	}
	uint64_t type = msg_u64(desc, "textureType"), fmt = msg_u64(desc, "pixelFormat");
	uint64_t w = msg_u64(desc, "width"), h = msg_u64(desc, "height"), depth = msg_u64(desc, "depth");
	uint64_t mips = msg_u64(desc, "mipmapLevelCount"), samples = msg_u64(desc, "sampleCount");
	uint64_t layers = msg_u64(desc, "arrayLength"), usage = msg_u64(desc, "usage");
	uint64_t options = msg_u64(desc, "resourceOptions");
	struct line l;
	line_begin(&l);
	put_s(&l, "newTextureWithDescriptor: type ");
	put_u(&l, type);
	put_s(&l, " format ");
	put_u(&l, fmt);
	put_s(&l, " ");
	put_u(&l, w);
	put_s(&l, "x");
	put_u(&l, h);
	put_s(&l, " mips ");
	put_u(&l, mips);
	put_s(&l, " samples ");
	put_u(&l, samples);
	put_s(&l, " usage ");
	put_x(&l, usage);
	int ok = type == MTL_TEX_2D && (fmt == MTL_PF_BGRA8UNORM || fmt == MTL_PF_RGBA8UNORM) && w >= 1 && h >= 1 &&
	    w <= 4096 && h <= 4096 && depth <= 1 && mips <= 1 && samples <= 1 && layers <= 1;
	/* fd5 linear layout (as Mesa's fd5_layout and the M8 texture descriptors):
	 * pitch aligned to 64 pixels, rows padded to 32 (the sampler over-fetches) */
	uint32_t pitch = (uint32_t)(((w + 63) & ~63ull) * 4);
	uint64_t len = (uint64_t)pitch * ((h + 31) & ~31ull);
	if (ok && len > OD_MAXSIZE_GUESS) {
		ok = 0;
	}
	put_s(&l, ok ? "" : ": not supported (2D BGRA8Unorm/RGBA8Unorm, 1 mip, 1 sample, <= 16 MB): nil");
	line_emit(&l);
	if (!ok) {
		return NULL;
	}
	struct om_res *r = calloc(1, sizeof(*r));
	if (r == NULL) {
		return NULL;
	}
	r->is_tex = 1;
	r->w = (uint32_t)w;
	r->ht = (uint32_t)h;
	r->pitch = pitch;
	r->fmt = fmt;
	r->swap = fmt == MTL_PF_BGRA8UNORM ? 1 : 0;
	r->usage = usage;
	r->options = options;
	r->len = len;
	r->cpu = calloc(1, r->len);
	if (r->cpu == NULL) {
		free(r);
		return NULL;
	}
	(void)res_gpu(r);
	return om_create(K_TEX, r);
}

#define TEXGET(name, expr) \
	static uint64_t tex_##name(id self, SEL _cmd) { NOTE(self, _cmd); struct om_res *r = ST(self, K_TEX); return r ? (expr) : 0; }
TEXGET(width, r->w)
TEXGET(height, r->ht)
TEXGET(depth, 1)
TEXGET(pixelFormat, r->fmt)
TEXGET(textureType, MTL_TEX_2D)
TEXGET(usage, r->usage)
TEXGET(storageMode, (r->options >> 4) & 0xf)
TEXGET(cpuCacheMode, r->options & 0xf)
TEXGET(resourceOptions, r->options)
TEXGET(mipmapLevelCount, 1)
TEXGET(sampleCount, 1)
TEXGET(arrayLength, 1)
TEXGET(allocatedSize, (r->len + 4095) & ~4095ull)
TEXGET(gpuAddress, res_gpu(r) ? r->ga : 0)
static BOOL tex_no(id self, SEL _cmd) { NOTE(self, _cmd); return NO; }

/* Rows of REGION between the shadow and user memory. */
static int
tex_rows(struct om_res *r, struct mtl_region rg, uint64_t level, uint64_t slice, uint8_t *user, uint64_t bpr, int to_tex)
{
	if (r == NULL || user == NULL || level != 0 || slice != 0 || rg.o.z != 0 || rg.s.d > 1 ||
	    rg.o.x > r->w || rg.s.w > r->w - rg.o.x || rg.o.y > r->ht || rg.s.h > r->ht - rg.o.y || bpr < rg.s.w * 4) {
		return 0;
	}
	for (uint64_t y = 0; y < rg.s.h; y++) {
		uint8_t *t = r->cpu + (rg.o.y + y) * r->pitch + rg.o.x * 4;
		uint8_t *u = user + y * bpr;
		if (to_tex) {
			om_memcpy(t, u, rg.s.w * 4);
		} else {
			om_memcpy(u, t, rg.s.w * 4);
		}
	}
	if (to_tex) {
		r->dirty = 1;
	}
	return 1;
}

static void
tex_replace(id self, SEL _cmd, struct mtl_region rg, uint64_t level, const void *bytes, uint64_t bpr)
{
	NOTE(self, _cmd);
	if (!tex_rows(ST(self, K_TEX), rg, level, 0, (uint8_t *)(uintptr_t)bytes, bpr, 1)) {
		om_log("replaceRegion: bad region/level/bytesPerRow: ignored", NULL);
	}
}

static void
tex_replace_slice(id self, SEL _cmd, struct mtl_region rg, uint64_t level, uint64_t slice, const void *bytes,
    uint64_t bpr, uint64_t bpi)
{
	(void)bpi;
	NOTE(self, _cmd);
	if (!tex_rows(ST(self, K_TEX), rg, level, slice, (uint8_t *)(uintptr_t)bytes, bpr, 1)) {
		om_log("replaceRegion:..slice: bad region/level/slice/bytesPerRow: ignored", NULL);
	}
}

static void
tex_getbytes(id self, SEL _cmd, void *bytes, uint64_t bpr, struct mtl_region rg, uint64_t level)
{
	NOTE(self, _cmd);
	if (!tex_rows(ST(self, K_TEX), rg, level, 0, bytes, bpr, 0)) {
		om_log("getBytes: bad region/level/bytesPerRow: ignored", NULL);
	}
}

static void
tex_getbytes_slice(id self, SEL _cmd, void *bytes, uint64_t bpr, uint64_t bpi, struct mtl_region rg, uint64_t level,
    uint64_t slice)
{
	(void)bpi;
	NOTE(self, _cmd);
	if (!tex_rows(ST(self, K_TEX), rg, level, slice, bytes, bpr, 0)) {
		om_log("getBytes:..slice: bad region/level/slice/bytesPerRow: ignored", NULL);
	}
}

static void
res_dealloc(id self, SEL _cmd)
{
	(void)_cmd;
	struct om_res *r = ST(self, K_TEX);
	if (r == NULL) {
		r = ST(self, K_BUF);
	}
	res_destroy(r);
	super_dealloc(self);
}

/* ------------------------------------------------------------ pipeline */

enum { PIPE_M5_TRIANGLE = 1, PIPE_M8 = 2 };

struct om_pipe {
	int kind;
	uint64_t fmt;
	void *m8;               /* PIPE_M8: render.c's pipeline */
	id label;
};

static id
dev_newRenderPipelineStateWithDescriptor(id self, SEL _cmd, id desc, id *error)
{
	NOTE(self, _cmd);
	if (error) {
		*error = NULL;
	}
	if (desc == NULL) {
		return NULL;
	}
	id vf = msg_id(desc, "vertexFunction"), ff = msg_id(desc, "fragmentFunction");
	id ca = msg_id_u64(msg_id(desc, "colorAttachments"), "objectAtIndexedSubscript:", 0);
	uint64_t fmt = ca ? msg_u64(ca, "pixelFormat") : 0;
	if (vf || ff) {
		/* M8: shaders from the AOT cache (render.c) */
		void *m8 = om_m8_pipeline_new(self, desc, error);
		struct om_pipe *p = m8 ? calloc(1, sizeof(*p)) : NULL;
		if (p == NULL) {
			om_m8_pipeline_free(m8);
			return NULL;
		}
		p->kind = PIPE_M8;
		p->fmt = fmt;
		p->m8 = m8;
		return om_create(K_PIPE, p);
	}
	logf2("newRenderPipelineStateWithDescriptor: no functions: the built-in M5 triangle pipeline",
	    ", color format ", fmt, NULL, 0);
	struct om_pipe *p = calloc(1, sizeof(*p));
	if (p == NULL) {
		return NULL;
	}
	p->kind = PIPE_M5_TRIANGLE;
	p->fmt = fmt;
	return om_create(K_PIPE, p);
}

static void
pipe_dealloc(id self, SEL _cmd)
{
	(void)_cmd;
	struct om_pipe *p = ST(self, K_PIPE);
	if (p) {
		om_m8_pipeline_free(p->m8);
		set_obj(&p->label, NULL);
		free(p);
	}
	super_dealloc(self);
}

/* ------------------------------------------------------------ queue */

struct om_queue {
	id label;
	uint32_t ncb;
};

static id
new_queue(void)
{
	struct om_queue *q = calloc(1, sizeof(*q));
	return q ? om_create(K_QUEUE, q) : NULL;
}

static id dev_newCommandQueue(id self, SEL _cmd) { NOTE(self, _cmd); return new_queue(); }
static id dev_newCommandQueueWithMax(id self, SEL _cmd, uint64_t n) { (void)n; NOTE(self, _cmd); return new_queue(); }
static id dev_newCommandQueueWithDescriptor(id self, SEL _cmd, id d) { (void)d; NOTE(self, _cmd); return new_queue(); }

static void
queue_dealloc(id self, SEL _cmd)
{
	(void)_cmd;
	struct om_queue *q = ST(self, K_QUEUE);
	if (q) {
		set_obj(&q->label, NULL);
		free(q);
	}
	super_dealloc(self);
}

/* ------------------------------------------------------------ command buffer */

#define CB_MAXTARGETS 16
#define CB_MAXBLOCKS 8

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
	uint32_t ntargets;
	void *done[CB_MAXBLOCKS], *sched[CB_MAXBLOCKS];
	uint32_t ndone, nsched;
	id label;
	uint32_t seq, rbbm;
};

struct om_block {
	void *isa;
	int flags, reserved;
	void (*invoke)(void *, ...);
	void *descriptor;
};

static void
call_block(void *b, id cb)
{
	((void (*)(void *, id))((struct om_block *)b)->invoke)(b, cb);
}

static id
queue_commandBuffer(id self, SEL _cmd)
{
	NOTE(self, _cmd);
	struct om_queue *q = ST(self, K_QUEUE);
	struct om_cb *c = calloc(1, sizeof(*c));
	if (q == NULL || c == NULL) {
		free(c);
		return NULL;
	}
	q->ncb++;
	c->queue = objc_retain(self);
	return objc_autorelease(om_create(K_CB, c));
}

static id queue_commandBufferWithDescriptor(id self, SEL _cmd, id d) { (void)d; return queue_commandBuffer(self, _cmd); }

static void
cb_fail(struct om_cb *c, const char *why)
{
	if (!c->bad) {
		om_log("command buffer will fail: ", why);
	}
	c->bad = 1;
}

static int
cb_add_target(struct om_cb *c, id tex, struct om_res *r)
{
	for (uint32_t i = 0; i < c->ntargets; i++) {
		if (c->targets[i] == r) {
			return 1;
		}
	}
	if (c->ntargets >= CB_MAXTARGETS) {
		return 0;
	}
	c->targets[c->ntargets] = r;
	c->target_objs[c->ntargets++] = objc_retain(tex);
	return 1;
}

static int
cb_emit(struct om_cb *c, const struct om_draw *d)
{
	if (c->dw == NULL) {
		c->dw = malloc(IB_MAX_DW * 4u);
		if (c->dw == NULL) {
			return 0;
		}
		c->s.dw = c->dw;
		c->s.n = 0;
		c->s.cap = IB_MAX_DW;
		c->s.overflow = 0;
	}
	if (om_emit_draw(&c->s, d) != 0 || c->s.overflow) {
		return 0;
	}
	c->ndraws++;
	return 1;
}

static void
cb_handlers(id self, struct om_cb *c)
{
	for (uint32_t i = 0; i < c->nsched; i++) {
		call_block(c->sched[i], self);
		_Block_release(c->sched[i]);
	}
	c->nsched = 0;
	for (uint32_t i = 0; i < c->ndone; i++) {
		call_block(c->done[i], self);
		_Block_release(c->done[i]);
	}
	c->ndone = 0;
}

static uint32_t g_commits;

static void
cb_commit(id self, SEL _cmd)
{
	NOTE(self, _cmd);
	struct om_cb *c = ST(self, K_CB);
	if (c == NULL) {
		return;
	}
	if (c->status >= CB_COMMITTED) {
		om_log("commit: command buffer already committed: ignored", NULL);
		return;
	}
	c->status = CB_COMMITTED;
	int ok = !c->bad, submitted = 0;
	long err = 0;
	if (ok && c->s.n) {
		ok = om_gpu_open(0);
		os_unfair_lock_lock(&g_gpu_lock);
		/* shadows in: render targets the CPU changed, every live buffer */
		for (uint32_t i = 0; ok && i < c->ntargets; i++) {
			struct om_res *r = c->targets[i];
			if (r->dirty) {
				ok = res_flush(r);
			}
		}
		os_unfair_lock_lock(&g_live_lock);
		for (int i = 0; ok && i < OM_MAXLIVE; i++) {
			struct om_res *r = g_live[i];
			if (r && r->h) {
				ok = res_flush(r);
			}
		}
		os_unfair_lock_unlock(&g_live_lock);
		for (uint32_t i = 0; ok && i < c->nfs; i++) {
			ok = gpu_xfer(OGPU_WRITE, g_ring.handle, i * 0x1000u, c->fs[i], sizeof(c->fs[i]));
		}
		if (ok) {
			ok = gpu_xfer(OGPU_WRITE, g_ring.handle, RING_IB, c->dw, c->s.n * 4u);
		}
		if (ok) {
			struct ogpu_submit sb = { g_ring.handle, c->s.n, RING_IB, SUBMIT_TIMEOUT_MS, 0, 0, 0 };
			err = ioctl(g_fd, OGPU_SUBMIT, &sb);
			submitted = 1;
			c->seq = sb.seq;
			c->rbbm = sb.rbbm_status;
			ok = err == 0;
		}
		/* render targets out (also after a failed submit: shows what the GPU did) */
		for (uint32_t i = 0; submitted && i < c->ntargets; i++) {
			struct om_res *r = c->targets[i];
			if (!res_invalidate(r)) {
				ok = 0;
			}
		}
		os_unfair_lock_unlock(&g_gpu_lock);
	}
	c->status = ok ? CB_COMPLETED : CB_ERROR;
	if (g_commits++ < 16 || !ok) {
		struct line l;
		line_begin(&l);
		put_s(&l, "commit: ");
		put_u(&l, c->ndraws);
		put_s(&l, " draws, ");
		put_u(&l, c->s.n);
		put_s(&l, " dwords");
		if (submitted) {
			put_s(&l, ", SUBMIT ");
			put_s(&l, err ? "failed" : "ok");
			put_s(&l, " seq ");
			put_u(&l, c->seq);
			put_s(&l, " rbbm ");
			put_x(&l, c->rbbm);
		}
		put_s(&l, ok ? ": Completed" : ": Error");
		line_emit(&l);
	}
	cb_handlers(self, c);
}

static void
cb_enqueue(id self, SEL _cmd)
{
	NOTE(self, _cmd);
	struct om_cb *c = ST(self, K_CB);
	if (c && c->status == CB_NOT_ENQUEUED) {
		c->status = CB_ENQUEUED;
	}
}

static void cb_wait(id self, SEL _cmd) { NOTE(self, _cmd); /* commit is synchronous */ }
static uint64_t cb_status(id self, SEL _cmd) { NOTE(self, _cmd); struct om_cb *c = ST(self, K_CB); return c ? (uint64_t)c->status : CB_ERROR; }
static id cb_error(id self, SEL _cmd) { NOTE(self, _cmd); return NULL; }
static id cb_commandQueue(id self, SEL _cmd) { NOTE(self, _cmd); struct om_cb *c = ST(self, K_CB); return c ? c->queue : NULL; }
static BOOL cb_retainedReferences(id self, SEL _cmd) { NOTE(self, _cmd); return YES; }

static void
cb_add_handler(id self, SEL _cmd, void *block, int done)
{
	NOTE(self, _cmd);
	struct om_cb *c = ST(self, K_CB);
	if (c == NULL || block == NULL) {
		return;
	}
	if (c->status >= CB_COMPLETED) {        /* already finished: call it now */
		call_block(block, self);
		return;
	}
	uint32_t *n = done ? &c->ndone : &c->nsched;
	if (*n >= CB_MAXBLOCKS) {
		om_log("addCompletedHandler/addScheduledHandler: more than 8: dropped", NULL);
		return;
	}
	(done ? c->done : c->sched)[(*n)++] = _Block_copy(block);
}

static void cb_addCompleted(id self, SEL _cmd, void *b) { cb_add_handler(self, _cmd, b, 1); }
static void cb_addScheduled(id self, SEL _cmd, void *b) { cb_add_handler(self, _cmd, b, 0); }

static void
cb_dealloc(id self, SEL _cmd)
{
	(void)_cmd;
	struct om_cb *c = ST(self, K_CB);
	if (c) {
		for (uint32_t i = 0; i < c->ndone; i++) {
			_Block_release(c->done[i]);
		}
		for (uint32_t i = 0; i < c->nsched; i++) {
			_Block_release(c->sched[i]);
		}
		for (uint32_t i = 0; i < c->ntargets; i++) {
			objc_release(c->target_objs[i]);
		}
		set_obj(&c->queue, NULL);
		set_obj(&c->label, NULL);
		free(c->dw);
		free(c);
	}
	super_dealloc(self);
}

/* ------------------------------------------------------------ render encoder */

#define ENC_MAXDRAWS 32

struct om_enc {
	id cb;                  /* retained */
	id tex;                 /* retained */
	struct om_res *rt;
	uint64_t load, store;
	struct mtl_clear_color cc;
	id pipe;                /* retained */
	int started;
	int ended;
	void *m8;               /* render.c's state (buffers, textures, samplers, viewport, ...) */
	id label;
};

static id
cb_renderCommandEncoderWithDescriptor(id self, SEL _cmd, id rpd)
{
	NOTE(self, _cmd);
	struct om_cb *c = ST(self, K_CB);
	struct om_enc *e = calloc(1, sizeof(*e));
	if (c == NULL || e == NULL) {
		free(e);
		return NULL;
	}
	e->cb = objc_retain(self);
	if (c->status >= CB_COMMITTED) {
		cb_fail(c, "renderCommandEncoderWithDescriptor: after commit");
	}
	id ca = rpd ? msg_id_u64(msg_id(rpd, "colorAttachments"), "objectAtIndexedSubscript:", 0) : NULL;
	id tex = ca ? msg_id(ca, "texture") : NULL;
	if (ca) {
		e->load = msg_u64(ca, "loadAction");
		e->store = msg_u64(ca, "storeAction");
		e->cc = ((struct mtl_clear_color (*)(id, SEL))objc_msgSend)(ca, S("clearColor"));
	}
	struct om_res *r = ST(tex, K_TEX);
	if (r == NULL) {
		cb_fail(c, "render pass: color attachment 0 is not an OceanMTLTexture");
	} else {
		e->tex = objc_retain(tex);
		e->rt = r;
	}
	id ca1 = rpd ? msg_id_u64(msg_id(rpd, "colorAttachments"), "objectAtIndexedSubscript:", 1) : NULL;
	if (ca1 && msg_id(ca1, "texture")) {
		om_log("render pass: color attachments 1..7 are ignored", NULL);
	}
	id da = rpd ? msg_id(rpd, "depthAttachment") : NULL;
	if (da && msg_id(da, "texture")) {
		om_log("render pass: the depth attachment is ignored", NULL);
	}
	return objc_autorelease(om_create(K_RENC, e));
}

static void
enc_setRenderPipelineState(id self, SEL _cmd, id pipe)
{
	NOTE(self, _cmd);
	struct om_enc *e = ST(self, K_RENC);
	if (e) {
		set_obj(&e->pipe, pipe);
	}
}

static uint32_t
f32_unorm_clamped(double v)
{
	float f = (float)v;
	if (!(f >= 0.0f)) {     /* also NaN */
		f = 0.0f;
	}
	if (f > 1.0f) {
		f = 1.0f;
	}
	return om_f32(f);
}

static struct om_draw
enc_draw_params(struct om_res *rt, int viewport, uint64_t fs)
{
	struct om_draw d;
	d.rt = rt->ga;
	d.w = rt->w;
	d.h = rt->ht;
	d.pitch = rt->pitch;
	d.swap = rt->swap;
	d.vs = g_ctl.gpu_addr + CTL_VS;
	d.fs = fs;
	d.scratch = g_ctl.gpu_addr + CTL_SCR;
	d.viewport = viewport;
	return d;
}

/* First draw of the pass: the clear (loadAction Clear), emitted lazily so
 * that it comes before the pass's draws. */
static int
enc_begin(struct om_enc *e, struct om_cb *c)
{
	if (e->rt == NULL || c->bad) {
		return 0;
	}
	if (!e->started) {
		if (!res_gpu(e->rt) || g_fd < 0) {
			cb_fail(c, "no GPU memory for the render target (/dev/oceangpu not open?)");
			return 0;
		}
		if (!cb_add_target(c, e->tex, e->rt)) {
			cb_fail(c, "more than 16 render targets in one command buffer");
			return 0;
		}
		if (e->load == MTL_LOAD_CLEAR) {
			if (c->nfs >= RING_FS_SLOTS) {
				cb_fail(c, "more than 16 clears in one command buffer");
				return 0;
			}
			uint32_t *fs = c->fs[c->nfs];
			for (int i = 0; i < 32; i++) {
				fs[i] = om_tri_fs[i];
			}
			fs[0] = f32_unorm_clamped(e->cc.r);
			fs[2] = f32_unorm_clamped(e->cc.g);
			fs[4] = f32_unorm_clamped(e->cc.b);
			fs[6] = f32_unorm_clamped(e->cc.a);
			struct om_draw d = enc_draw_params(e->rt, OM_VP_COVER, g_ring.gpu_addr + c->nfs * 0x1000u);
			c->nfs++;
			if (!cb_emit(c, &d)) {
				cb_fail(c, "command stream full");
				return 0;
			}
		}
		e->started = 1;
	}
	return 1;
}

static void
enc_draw(id self, SEL _cmd, uint64_t prim, uint64_t start, uint64_t count, uint64_t inst)
{
	NOTE(self, _cmd);
	struct om_enc *e = ST(self, K_RENC);
	struct om_cb *c = e ? ST(e->cb, K_CB) : NULL;
	if (c == NULL || e->ended) {
		return;
	}
	struct om_pipe *p = ST(e->pipe, K_PIPE);
	if (p && p->kind == PIPE_M8) {
		om_m8_draw_primitives(self, p->m8, prim, start, count, inst, 0);
		return;
	}
	if (p == NULL || p->kind != PIPE_M5_TRIANGLE || prim != MTL_PRIM_TRIANGLE || start != 0 || count != 3 || inst != 1) {
		logf2("drawPrimitives: only the built-in M5 triangle pipeline, Triangle, start 0, count 3, 1 instance; got prim ",
		    "", prim, ", count ", count);
		cb_fail(c, "unsupported draw");
		return;
	}
	if (!enc_begin(e, c)) {
		return;
	}
	struct om_draw d = enc_draw_params(e->rt, OM_VP_NORMAL, g_ctl.gpu_addr + CTL_FS);
	if (!cb_emit(c, &d)) {
		cb_fail(c, "command stream full");
	}
}

static void enc_draw3(id self, SEL _cmd, uint64_t prim, uint64_t start, uint64_t count) { enc_draw(self, _cmd, prim, start, count, 1); }
static void enc_draw4(id self, SEL _cmd, uint64_t prim, uint64_t start, uint64_t count, uint64_t inst) { enc_draw(self, _cmd, prim, start, count, inst); }

static void
enc_endEncoding(id self, SEL _cmd)
{
	NOTE(self, _cmd);
	struct om_enc *e = ST(self, K_RENC);
	struct om_cb *c = e ? ST(e->cb, K_CB) : NULL;
	if (c == NULL || e->ended) {
		return;
	}
	(void)enc_begin(e, c);  /* a pass with no draws still clears */
	e->ended = 1;
}

/* ---- M8 hooks (m8.h): what library.c / render.c use */

int
om_res_view(id obj, struct om_res_view *v)
{
	struct om_res *r = ST(obj, K_TEX);
	if (r == NULL) {
		r = ST(obj, K_BUF);
	}
	if (r == NULL) {
		return 0;
	}
	v->ga = res_gpu(r) ? r->ga : 0;
	v->cpu = r->cpu;
	v->len = r->len;
	v->w = r->w;
	v->h = r->ht;
	v->pitch = r->pitch;
	v->fmt = r->fmt;
	v->is_tex = r->is_tex;
	return 1;
}

int
om_enc_pass(id enc, id *cb, struct om_res_view *rt)
{
	struct om_enc *e = ST(enc, K_RENC);
	struct om_cb *c = e ? ST(e->cb, K_CB) : NULL;
	if (c == NULL || e->ended || !enc_begin(e, c)) {
		return 0;
	}
	*cb = e->cb;
	return om_res_view(e->tex, rt) && rt->ga;
}

int
om_cb_append(id cb, const uint32_t *dw, uint32_t n)
{
	struct om_cb *c = ST(cb, K_CB);
	if (c == NULL) {
		return 0;
	}
	if (c->dw == NULL) {
		c->dw = malloc(IB_MAX_DW * 4u);
		if (c->dw == NULL) {
			return 0;
		}
		c->s.dw = c->dw;
		c->s.n = 0;
		c->s.cap = IB_MAX_DW;
		c->s.overflow = 0;
	}
	if (n > c->s.cap - c->s.n) {
		return 0;
	}
	om_memcpy(c->dw + c->s.n, dw, (uint64_t)n * 4u);
	c->s.n += n;
	c->ndraws++;
	return 1;
}

void
om_cb_fail(id cb, const char *why)
{
	struct om_cb *c = ST(cb, K_CB);
	if (c) {
		cb_fail(c, why);
	}
}

int
om_cb_use_texture(id cb, id tex)
{
	struct om_cb *c = ST(cb, K_CB);
	struct om_res *r = ST(tex, K_TEX);
	if (c == NULL || r == NULL) {
		return 0;
	}
	/* in the targets list: uploaded before the submit if the CPU changed it
	 * (and read back after it, which is harmless) */
	if (!cb_add_target(c, tex, r)) {
		cb_fail(c, "more than 16 textures/render targets in one command buffer");
		return 0;
	}
	return 1;
}

void **
om_enc_m8(id enc)
{
	struct om_enc *e = ST(enc, K_RENC);
	return e ? &e->m8 : NULL;
}

void *
om_enc_pipeline_m8(id enc)
{
	struct om_enc *e = ST(enc, K_RENC);
	struct om_pipe *p = e ? ST(e->pipe, K_PIPE) : NULL;
	return p && p->kind == PIPE_M8 ? p->m8 : NULL;
}

uint64_t
om_gpu_scratch(void)
{
	return g_fd >= 0 && g_ctl.gpu_addr ? g_ctl.gpu_addr + CTL_SCR : 0;
}

static void enc_debug_s(id self, SEL _cmd, id s) { (void)s; NOTE(self, _cmd); }
static void enc_debug(id self, SEL _cmd) { NOTE(self, _cmd); }

static void
enc_dealloc(id self, SEL _cmd)
{
	(void)_cmd;
	struct om_enc *e = ST(self, K_RENC);
	if (e) {
		if (!e->ended) {
			om_log("render encoder released without endEncoding", NULL);
		}
		set_obj(&e->cb, NULL);
		set_obj(&e->tex, NULL);
		set_obj(&e->pipe, NULL);
		set_obj(&e->label, NULL);
		om_m8_enc_free(e->m8);
		free(e);
	}
	super_dealloc(self);
}

/* ------------------------------------------------------------ common methods */

static id *
label_slot(id self)
{
	Class k = object_getClass(self);
	if (k == g_cls[K_BUF] || k == g_cls[K_TEX]) {
		struct om_res *r = ST(self, k == g_cls[K_BUF] ? K_BUF : K_TEX);
		return r ? &r->label : NULL;
	}
	if (k == g_cls[K_QUEUE]) {
		struct om_queue *q = ST(self, K_QUEUE);
		return q ? &q->label : NULL;
	}
	if (k == g_cls[K_CB]) {
		struct om_cb *c = ST(self, K_CB);
		return c ? &c->label : NULL;
	}
	if (k == g_cls[K_RENC]) {
		struct om_enc *e = ST(self, K_RENC);
		return e ? &e->label : NULL;
	}
	if (k == g_cls[K_PIPE]) {
		struct om_pipe *p = ST(self, K_PIPE);
		return p ? &p->label : NULL;
	}
	return NULL;
}

static id
obj_label(id self, SEL _cmd)
{
	NOTE(self, _cmd);
	id *p = label_slot(self);
	return p ? *p : NULL;
}

static void
obj_setLabel(id self, SEL _cmd, id label)
{
	NOTE(self, _cmd);
	id *p = label_slot(self);
	if (p) {
		set_obj(p, label);
	}
}

static id obj_device(id self, SEL _cmd) { NOTE(self, _cmd); return g_device; }

static id
obj_forwardingTargetForSelector(id self, SEL _cmd, SEL sel)
{
	(void)_cmd;
	om_note(ORIG_FWD, self, sel, "not implemented: forwarded to the null sink (returns 0/nil)", NULL);
	return g_sink;
}

/* ---- device additions */

static id dev_newBufferWithLength(id self, SEL _cmd, uint64_t len, uint64_t opt) { NOTE(self, _cmd); return new_buffer(len, opt, NULL); }
static id
dev_newBufferWithBytes(id self, SEL _cmd, const void *p, uint64_t len, uint64_t opt)
{
	NOTE(self, _cmd);
	return p ? new_buffer(len, opt, p) : NULL;
}

/* -[OceanMTLDevice oceanOpenGPUWithTimeout:(unsigned seconds)] -> BOOL:
 * opens /dev/oceangpu, retrying once a second (it appears a few minutes
 * after boot, and is single-open). Private, for mtl-probe. */
static BOOL dev_oceanOpenGPU(id self, SEL _cmd, uint32_t seconds) { NOTE(self, _cmd); return om_gpu_open(seconds) ? YES : NO; }

/* ------------------------------------------------------------ registration */

static int
add(Class c, const char *sel, void *imp, const char *types)
{
	if (!class_addMethod(c, sel_registerName(sel), (IMP)imp, types)) {
		om_log("class_addMethod failed: ", sel);
		return 0;
	}
	return 1;
}

static void
adopt(Class c, const char *proto)
{
	Protocol *p = objc_getProtocol(proto);
	if (p) {
		(void)class_addProtocol(c, p);
	}
}

#define REGION "{?={?=QQQ}{?=QQQ}}"

int
om_objects_init(Class dev)
{
	int ok = 1;
	Class nsobject = objc_getClass("NSObject");
	for (int k = 0; k < K_N; k++) {
		Class c = objc_allocateClassPair(nsobject, k_name[k], 0);
		if (c == NULL) {
			om_log("objc_allocateClassPair failed for ", k_name[k]);
			return 0;
		}
		(void)class_addIvar(c, "_om", sizeof(void *), 3, "^v");
		ok &= add(c, "label", (void *)obj_label, "@16@0:8");
		ok &= add(c, "setLabel:", (void *)obj_setLabel, "v24@0:8@16");
		ok &= add(c, "device", (void *)obj_device, "@16@0:8");
		ok &= add(c, "forwardingTargetForSelector:", (void *)obj_forwardingTargetForSelector, "@24@0:8:16");
		g_cls[k] = c;
	}
	Class c;

	c = g_cls[K_QUEUE];
	ok &= add(c, "commandBuffer", (void *)queue_commandBuffer, "@16@0:8");
	ok &= add(c, "commandBufferWithUnretainedReferences", (void *)queue_commandBuffer, "@16@0:8");
	ok &= add(c, "commandBufferWithDescriptor:", (void *)queue_commandBufferWithDescriptor, "@24@0:8@16");
	ok &= add(c, "dealloc", (void *)queue_dealloc, "v16@0:8");
	adopt(c, "MTLCommandQueue");

	c = g_cls[K_CB];
	ok &= add(c, "renderCommandEncoderWithDescriptor:", (void *)cb_renderCommandEncoderWithDescriptor, "@24@0:8@16");
	ok &= add(c, "commit", (void *)cb_commit, "v16@0:8");
	ok &= add(c, "enqueue", (void *)cb_enqueue, "v16@0:8");
	ok &= add(c, "waitUntilCompleted", (void *)cb_wait, "v16@0:8");
	ok &= add(c, "waitUntilScheduled", (void *)cb_wait, "v16@0:8");
	ok &= add(c, "addCompletedHandler:", (void *)cb_addCompleted, "v24@0:8@?16");
	ok &= add(c, "addScheduledHandler:", (void *)cb_addScheduled, "v24@0:8@?16");
	ok &= add(c, "status", (void *)cb_status, "Q16@0:8");
	ok &= add(c, "error", (void *)cb_error, "@16@0:8");
	ok &= add(c, "commandQueue", (void *)cb_commandQueue, "@16@0:8");
	ok &= add(c, "retainedReferences", (void *)cb_retainedReferences, "B16@0:8");
	ok &= add(c, "dealloc", (void *)cb_dealloc, "v16@0:8");
	adopt(c, "MTLCommandBuffer");

	c = g_cls[K_RENC];
	ok &= add(c, "setRenderPipelineState:", (void *)enc_setRenderPipelineState, "v24@0:8@16");
	ok &= add(c, "drawPrimitives:vertexStart:vertexCount:", (void *)enc_draw3, "v40@0:8Q16Q24Q32");
	ok &= add(c, "drawPrimitives:vertexStart:vertexCount:instanceCount:", (void *)enc_draw4, "v48@0:8Q16Q24Q32Q40");
	ok &= add(c, "endEncoding", (void *)enc_endEncoding, "v16@0:8");
	ok &= add(c, "pushDebugGroup:", (void *)enc_debug_s, "v24@0:8@16");
	ok &= add(c, "insertDebugSignpost:", (void *)enc_debug_s, "v24@0:8@16");
	ok &= add(c, "popDebugGroup", (void *)enc_debug, "v16@0:8");
	ok &= add(c, "dealloc", (void *)enc_dealloc, "v16@0:8");
	adopt(c, "MTLRenderCommandEncoder");

	c = g_cls[K_BUF];
	ok &= add(c, "contents", (void *)buf_contents, "^v16@0:8");
	ok &= add(c, "length", (void *)buf_length, "Q16@0:8");
	ok &= add(c, "gpuAddress", (void *)buf_gpuAddress, "Q16@0:8");
	ok &= add(c, "resourceOptions", (void *)buf_options, "Q16@0:8");
	ok &= add(c, "storageMode", (void *)buf_storageMode, "Q16@0:8");
	ok &= add(c, "cpuCacheMode", (void *)buf_cpuCacheMode, "Q16@0:8");
	ok &= add(c, "allocatedSize", (void *)buf_allocatedSize, "Q16@0:8");
	ok &= add(c, "didModifyRange:", (void *)buf_didModifyRange, "v32@0:8{_NSRange=QQ}16");
	ok &= add(c, "setPurgeableState:", (void *)buf_setPurgeableState, "Q24@0:8Q16");
	ok &= add(c, "dealloc", (void *)res_dealloc, "v16@0:8");
	adopt(c, "MTLBuffer");

	c = g_cls[K_TEX];
	ok &= add(c, "width", (void *)tex_width, "Q16@0:8");
	ok &= add(c, "height", (void *)tex_height, "Q16@0:8");
	ok &= add(c, "depth", (void *)tex_depth, "Q16@0:8");
	ok &= add(c, "pixelFormat", (void *)tex_pixelFormat, "Q16@0:8");
	ok &= add(c, "textureType", (void *)tex_textureType, "Q16@0:8");
	ok &= add(c, "usage", (void *)tex_usage, "Q16@0:8");
	ok &= add(c, "storageMode", (void *)tex_storageMode, "Q16@0:8");
	ok &= add(c, "cpuCacheMode", (void *)tex_cpuCacheMode, "Q16@0:8");
	ok &= add(c, "resourceOptions", (void *)tex_resourceOptions, "Q16@0:8");
	ok &= add(c, "mipmapLevelCount", (void *)tex_mipmapLevelCount, "Q16@0:8");
	ok &= add(c, "sampleCount", (void *)tex_sampleCount, "Q16@0:8");
	ok &= add(c, "arrayLength", (void *)tex_arrayLength, "Q16@0:8");
	ok &= add(c, "allocatedSize", (void *)tex_allocatedSize, "Q16@0:8");
	ok &= add(c, "gpuAddress", (void *)tex_gpuAddress, "Q16@0:8");
	ok &= add(c, "isFramebufferOnly", (void *)tex_no, "B16@0:8");
	ok &= add(c, "replaceRegion:mipmapLevel:withBytes:bytesPerRow:", (void *)tex_replace,
	    "v88@0:8" REGION "16Q64r^v72Q80");
	ok &= add(c, "replaceRegion:mipmapLevel:slice:withBytes:bytesPerRow:bytesPerImage:", (void *)tex_replace_slice,
	    "v104@0:8" REGION "16Q64Q72r^v80Q88Q96");
	ok &= add(c, "getBytes:bytesPerRow:fromRegion:mipmapLevel:", (void *)tex_getbytes,
	    "v88@0:8^v16Q24" REGION "32Q80");
	ok &= add(c, "getBytes:bytesPerRow:bytesPerImage:fromRegion:mipmapLevel:slice:", (void *)tex_getbytes_slice,
	    "v104@0:8^v16Q24Q32" REGION "40Q88Q96");
	ok &= add(c, "dealloc", (void *)res_dealloc, "v16@0:8");
	adopt(c, "MTLTexture");
	adopt(c, "MTLTextureImplementation");

	c = g_cls[K_PIPE];
	ok &= add(c, "dealloc", (void *)pipe_dealloc, "v16@0:8");
	adopt(c, "MTLRenderPipelineState");

	for (int k = 0; k < K_N; k++) {
		objc_registerClassPair(g_cls[k]);
		Ivar iv = class_getInstanceVariable(g_cls[k], "_om");
		g_ivoff[k] = iv ? ivar_getOffset(iv) : -1;
		if (g_ivoff[k] <= 0) {
			om_log("no _om ivar on ", k_name[k]);
			ok = 0;
		}
	}

	/* the device's M6 methods (override _MTLDevice's or fill its abstract ones) */
	ok &= add(dev, "newCommandQueue", (void *)dev_newCommandQueue, "@16@0:8");
	ok &= add(dev, "newCommandQueueWithMaxCommandBufferCount:", (void *)dev_newCommandQueueWithMax, "@24@0:8Q16");
	ok &= add(dev, "newCommandQueueWithDescriptor:", (void *)dev_newCommandQueueWithDescriptor, "@24@0:8@16");
	ok &= add(dev, "newBufferWithLength:options:", (void *)dev_newBufferWithLength, "@32@0:8Q16Q24");
	ok &= add(dev, "newBufferWithBytes:length:options:", (void *)dev_newBufferWithBytes, "@40@0:8r^v16Q24Q32");
	ok &= add(dev, "newTextureWithDescriptor:", (void *)dev_newTextureWithDescriptor, "@24@0:8@16");
	ok &= add(dev, "newRenderPipelineStateWithDescriptor:error:", (void *)dev_newRenderPipelineStateWithDescriptor,
	    "@32@0:8@16^@24");
	ok &= add(dev, "oceanOpenGPUWithTimeout:", (void *)dev_oceanOpenGPU, "B20@0:8I16");
	/* M8: libraries/functions, pipelines from the shader cache, samplers,
	 * render encoder state and draws (library.c, render.c) */
	ok &= om_m8_init(dev, g_cls[K_RENC]);
	return ok;
}

/* Called from -initWithAcceleratorPort: (not retained: the device lives as
 * long as the process). */
void
om_objects_set_device(id dev)
{
	g_device = dev;
}
