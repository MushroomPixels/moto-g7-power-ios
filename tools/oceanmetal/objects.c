/*
 * OceanMetal objects: the classes, GPU access, buffers, the render command
 * encoder and the render pipeline state, on /dev/oceangpu
 * (tools/oceangpu/oceangpu.h). See docs/metal-m6.md. The command queue and
 * command buffer are in cmdbuf.c, the blit encoder in blit.c, textures
 * (IOSurface ones too), depth-stencil states and CoreAnimation's device
 * queries in surface.c; om_obj.h is the interface between them.
 *
 * All classes are plain NSObject subclasses made at load time (no SDK),
 * each with one ivar "_om" pointing to a calloc'd C state struct; they
 * adopt the matching Metal protocols so conformsToProtocol: holds (Metal's
 * -[MTLRenderPassColorAttachmentDescriptorInternal setTexture:] checks
 * MTLTextureImplementation when validation is on). A selector they do not
 * implement is logged once and forwarded to the null sink (returns 0/nil).
 *
 * Memory (M10, docs/metal-m10.md): with /dev/oceangpu API 2 every buffer and
 * non-IOSurface texture is an OGPU_ALLOC mapped into the process with
 * OGPU_MAP, and -contents / the texture's CPU view is that GPU memory: no
 * copies. Buffers created with MTLCPUCacheModeWriteCombined are mapped
 * write-combined (CPU writes reach memory without maintenance; the submit
 * ioctl orders them), the others and all textures write-back (cached), with
 * OGPU_SYNC clean before GPU work that reads what the CPU changed and
 * invalidate after GPU work that wrote it. Without API 2 (or with
 * -oceanSetLegacyCommits:YES, or when the GPU was not open yet) a resource
 * has a CPU shadow (calloc) plus a lazily made GPU allocation, and the GPU
 * work copies what the command buffer references with OGPU_WRITE / OGPU_READ.
 *
 * Execution: cmdbuf.c (asynchronous submits and a completion thread on API
 * 2, the old synchronous path otherwise).
 *
 * Rendering: each draw is the full M5 sequence (om_pm4.h). loadAction
 * Clear is a draw of the M5 triangle scaled to cover the target with the
 * M5 fragment shader's immediates set to the clear color; the only
 * pipeline is the built-in M5 triangle (newRenderPipelineStateWithDescriptor:
 * with no vertex function), drawn by drawPrimitives:Triangle 0 3.
 *
 * SPDX-License-Identifier: MIT
 */
#include "om_obj.h"
#include "m8.h"
#include "ocean_a5xx_emit.h"
#include "omlife.h"
#include "om_slab.h"
#include "gmem.h"
#include "om_surfplan.h"

void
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

static const char *const k_name[K_N] = {
	"OceanMTLCommandQueue", "OceanMTLCommandBuffer", "OceanMTLRenderCommandEncoder",
	"OceanMTLBuffer", "OceanMTLTexture", "OceanMTLRenderPipelineState",
	"OceanMTLBlitCommandEncoder", "OceanMTLDepthStencilState",
	"OceanMTLComputeCommandEncoder", "OceanMTLComputePipelineState",       /* compute.c */
};
Class g_cls[K_N];
long g_ivoff[K_N];
id g_device;                    /* the one OceanMTLDevice (not retained) */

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

id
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

void
super_dealloc(id self)
{
	struct objc_super sup = { self, objc_getClass("NSObject") };
	((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, S("dealloc"));
}

void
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

/* ------------------------------------------------------------ GPU */

os_unfair_lock g_gpu_lock;
int g_fd = -1;
uint32_t g_api = 1;
int g_legacy;
uint32_t g_gpu_gen = 1;
int g_gpu_errno;
static int g_open_logged, g_map_fail_logged;
static uint32_t g_notready_logged, g_exhausted_logged;
static uint64_t g_open_retry_ms;        /* after a refused or not-ready open, the next try */
struct ogpu_alloc g_ctl, g_ring, g_ib;
uint8_t *g_ib_cpu;
static struct ogpu_alloc g_fsbuf;
static uint8_t *g_fs_cpu;

uint64_t g_gpu_ioctls;          /* OGPU_SYNC / WRITE / READ issued (perf counters; not atomic) */
uint32_t g_kernel_handles = 256;
int g_kernel_handles_own;

/*
 * ENOMEM from OGPU_ALLOC is mostly "no contiguous memory", not the 128 MB pool: boot 125 failed
 * 4.5-9.3 MB allocations with 37-52 MB in use, and each failure was two vm_page_find_contiguous
 * scans of all 91693 pages with a zone_gc between them (tens of ms in the ioctl). For 500 ms after
 * such a failure an allocation at least that large fails at once (ENOMEM, no ioctl); res_backing
 * then backs it with an IOSurface instead.
 */
static uint64_t g_nomem_size, g_nomem_ms;
static uint64_t g_nomem_kernel, g_nomem_fast;   /* census: ENOMEMs from the kernel, fast-failed ones */

int
gpu_alloc(uint64_t size, uint32_t *h, uint64_t *ga)
{
	struct ogpu_alloc a = { size, 0, 0, 0 };
	if (g_nomem_size && size >= g_nomem_size && g_fd >= 0) {
		if (om_now_ms() - g_nomem_ms < 500) {
			g_nomem_fast++;
			g_gpu_errno = OM_ENOMEM;
			return 0;
		}
		g_nomem_size = 0;
	}
	if (g_fd < 0 || ioctl(g_fd, OGPU_ALLOC, &a) != 0) {
		g_gpu_errno = g_fd < 0 ? OM_ENXIO : *__error();
		if (g_gpu_errno == OM_ENOMEM) {
			g_nomem_kernel++;
			if (g_nomem_size == 0 || size < g_nomem_size) {
				g_nomem_size = size;
			}
			g_nomem_ms = om_now_ms();
			return 0;       /* idle imports do not make memory contiguous: no reclaim round */
		}
		/* out of handles or memory: idle IOSurface imports (life.c) go first, then once more */
		if (g_fd < 0 || !om_impc_pressure_errno(g_gpu_errno) || om_life_reclaim() == 0) {
			return 0;
		}
		a.size = size;
		a.handle = 0;
		if (ioctl(g_fd, OGPU_ALLOC, &a) != 0) {
			g_gpu_errno = *__error();
			return 0;
		}
	}
	*h = a.handle;
	*ga = a.gpu_addr;
	om_life_note(a.handle, OM_USE_ALLOC, size);
	return 1;
}

int
gpu_xfer(unsigned long req, uint32_t h, uint64_t off, const void *p, uint64_t len)
{
	struct ogpu_xfer x = { h, 0, off, (uint64_t)(uintptr_t)p, len };
	g_gpu_ioctls++;
	return g_fd >= 0 && len && ioctl(g_fd, req, &x) == 0;
}

void
gpu_free(uint32_t h)
{
	if (g_fd >= 0 && h) {
		(void)ioctl(g_fd, OGPU_FREE, &h);
		om_life_note_free(h);
	}
}

void *
gpu_map(uint32_t h, int cached)
{
	struct ogpu_map m = { h, cached ? OGPU_MAP_CACHED : 0u, 0, 0 };
	if (g_fd < 0 || g_api < 2 || ioctl(g_fd, OGPU_MAP, &m) != 0 || m.addr == 0) {
		return NULL;
	}
	return (void *)(uintptr_t)m.addr;
}

int
gpu_sync(uint32_t h, uint64_t off, uint64_t len, uint32_t op)
{
	struct ogpu_sync sy = { h, op, off, len };
	g_gpu_ioctls += len != 0;
	return g_fd >= 0 && (len == 0 || ioctl(g_fd, OGPU_SYNC, &sy) == 0);
}

/* the asynchronous path's IB ring (API 2): mapped write-combined if possible */
static void
gpu_open_ibring(void)
{
	for (uint64_t sz = IBRING_SIZE; sz >= (256u << 10); sz >>= 1) {
		if (gpu_alloc(sz, &g_ib.handle, &g_ib.gpu_addr)) {
			g_ib.size = sz;
			g_ib_cpu = gpu_map(g_ib.handle, 0);
			return;
		}
	}
	g_ib.handle = 0;
	om_log("/dev/oceangpu: no memory for the IB ring: synchronous submits", NULL);
}

/* Lock held. */
static int
gpu_try_open(void)
{
	if (g_fd >= 0) {
		return 1;
	}
	/* a hung or missing GPU: try again at most every 500 ms (each open is a kernel log line) */
	uint64_t now = om_now_ms();
	if (g_open_retry_ms && (int64_t)(now - g_open_retry_ms) < 0) {
		return 0;
	}
	g_open_retry_ms = now + 500;
	int fd = om_tx_open();      /* transport.c: /dev/oceangpu or the IOAcceleratorES user client */
	if (fd < 0) {
		if (!g_open_logged) {
			g_open_logged = 1;
			om_log("cannot open the GPU (/dev/oceangpu: root, com.ocean.gpu or the allowlist; boot-arg oceangpu=5): ",
			    "no GPU yet");
		}
		return 0;
	}
	struct ogpu_info info = { 0, 0, 0, 0 };
	if (ioctl(fd, OGPU_INFO, &info) != 0 || !info.ready) {
		if (g_notready_logged++ < 4) {
			logf2("/dev/oceangpu: INFO failed or GPU not ready (retried every 500 ms, logged 4 times)", ": chip ",
			    info.chip_id, ", ready ", info.ready);
		}
		(void)om_tx_close(fd);
		return 0;
	}
	g_open_retry_ms = 0;
	g_fd = fd;
	g_gmem_bytes = info.gmem_bytes;
	/* patch 2105: OGPU_INFO's pad is the handles one client may hold (0 before: 256 for all) */
	g_kernel_handles = info.pad >= 64 && info.pad <= 65536 ? info.pad : 256;
	g_kernel_handles_own = info.pad >= 64 && info.pad <= 65536;
	g_nomem_size = 0;
	uint32_t ver = 0;
	g_api = ioctl(fd, OGPU_VERSION, &ver) == 0 && ver >= 2 ? ver : 1;      /* ENOTTY before API 2 */
	if (!gpu_alloc(CTL_SIZE, &g_ctl.handle, &g_ctl.gpu_addr) ||
	    !gpu_alloc(RING_SIZE, &g_ring.handle, &g_ring.gpu_addr) ||
	    !gpu_alloc(FS_SLOTS * FS_SLOT_SIZE, &g_fsbuf.handle, &g_fsbuf.gpu_addr) ||
	    !gpu_xfer(OGPU_WRITE, g_ctl.handle, CTL_VS, om_tri_vs, sizeof(om_tri_vs)) ||
	    !gpu_xfer(OGPU_WRITE, g_ctl.handle, CTL_FS, om_tri_fs, sizeof(om_tri_fs))) {
		om_log("/dev/oceangpu: allocating the control buffers failed", NULL);
		(void)om_tx_close(fd);        /* the kernel frees what was allocated */
		g_fd = -1;
		g_api = 1;
		g_ctl.handle = g_ring.handle = g_fsbuf.handle = 0;
		return 0;
	}
	if (g_api >= 2) {
		g_fs_cpu = gpu_map(g_fsbuf.handle, 0);
		gpu_open_ibring();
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
	put_s(&l, ", API ");
	put_u(&l, g_api);
	if (g_api >= 2) {
		put_s(&l, g_ib.handle ? ": asynchronous submits, IB ring " : ": synchronous submits (no IB ring)");
		if (g_ib.handle) {
			put_u(&l, g_ib.size >> 10);
			put_s(&l, g_ib_cpu ? " KB mapped" : " KB (not mapped: OGPU_WRITE)");
		}
		put_s(&l, ", resources mapped into the process");
	} else {
		put_s(&l, ": synchronous submits, resources copied (shadow + OGPU_WRITE/READ)");
	}
	line_emit(&l);
	return 1;
}

int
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

/* ---- clear-colour fragment shaders
 *
 * loadAction Clear draws the M5 triangle with om_tri_fs whose immediates are
 * the clear colour. The command stream embeds the shader's GPU address at
 * encode time, so each colour gets a slot of g_fsbuf that never changes while
 * a command buffer that uses it is alive: slots are keyed by the colour,
 * pinned by every live command buffer that uses them (cmdbuf.c unpins at
 * dealloc, which comes after the GPU finished: in-flight command buffers are
 * retained), and only an unpinned slot is rewritten for another colour.
 */
static os_unfair_lock g_fs_lock;
static struct {
	uint32_t key[4];
	uint32_t pins, lru;
	int valid;
} g_fs[FS_SLOTS];
static uint32_t g_fs_clock;

uint64_t
om_clear_fs(const uint32_t fs[32], uint32_t *slot)
{
	uint32_t key[4] = { fs[0], fs[2], fs[4], fs[6] };
	uint64_t ga = 0;
	if (g_fd < 0 || !g_fsbuf.handle) {
		return 0;
	}
	os_unfair_lock_lock(&g_fs_lock);
	int pick = -1;
	for (uint32_t i = 0; i < FS_SLOTS && pick < 0; i++) {
		if (g_fs[i].valid && g_fs[i].key[0] == key[0] && g_fs[i].key[1] == key[1] && g_fs[i].key[2] == key[2] &&
		    g_fs[i].key[3] == key[3]) {
			pick = (int)i;
		}
	}
	if (pick < 0) {
		for (uint32_t i = 0; i < FS_SLOTS; i++) {
			if (!g_fs[i].valid) {
				pick = (int)i;
				break;
			}
			if (g_fs[i].pins == 0 && (pick < 0 || (int32_t)(g_fs[i].lru - g_fs[pick].lru) < 0)) {
				pick = (int)i;
			}
		}
		int ok = pick >= 0;
		if (ok) {
			uint64_t off = (uint64_t)pick * FS_SLOT_SIZE;
			if (g_fs_cpu) {
				om_memcpy(g_fs_cpu + off, fs, 32 * 4);
			} else {
				ok = gpu_xfer(OGPU_WRITE, g_fsbuf.handle, off, fs, 32 * 4);
			}
		}
		if (ok) {
			g_fs[pick].valid = 1;
			g_fs[pick].pins = 0;
			for (int k = 0; k < 4; k++) {
				g_fs[pick].key[k] = key[k];
			}
		} else {
			if (pick >= 0) {
				g_fs[pick].valid = 0;
			}
			pick = -1;
		}
	}
	if (pick >= 0) {
		g_fs[pick].pins++;
		g_fs[pick].lru = ++g_fs_clock;
		*slot = (uint32_t)pick;
		ga = g_fsbuf.gpu_addr + (uint64_t)pick * FS_SLOT_SIZE;
	}
	os_unfair_lock_unlock(&g_fs_lock);
	return ga;
}

void
om_clear_fs_unpin(uint32_t slot)
{
	os_unfair_lock_lock(&g_fs_lock);
	if (slot < FS_SLOTS && g_fs[slot].pins) {
		g_fs[slot].pins--;
	}
	os_unfair_lock_unlock(&g_fs_lock);
}

int
om_gpu_reopen(void)
{
	os_unfair_lock_lock(&g_gpu_lock);
	/* not closed: the number may already be someone else's open */
	g_fd = -1;
	g_api = 1;
	g_ctl.handle = g_ring.handle = g_fsbuf.handle = g_ib.handle = 0;
	g_ctl.gpu_addr = g_ring.gpu_addr = g_fsbuf.gpu_addr = g_ib.gpu_addr = 0;
	g_ib.size = 0;
	g_ib_cpu = g_fs_cpu = NULL;
	os_unfair_lock_lock(&g_fs_lock);
	for (uint32_t i = 0; i < FS_SLOTS; i++) {
		g_fs[i].valid = 0;      /* their memory went with the old client (pinned slots stay pinned) */
	}
	os_unfair_lock_unlock(&g_fs_lock);
	g_gpu_gen++;
	g_open_retry_ms = 0;
	int ok = gpu_try_open();
	os_unfair_lock_unlock(&g_gpu_lock);
	om_log(ok ? "/dev/oceangpu re-opened: resources made before it are refused (recreate them), IOSurfaces re-imported"
		  : "/dev/oceangpu re-open failed: retried at the next commit", NULL);
	return ok;
}

/* OGPU_ALLOC / OGPU_IMPORT hit the kernel's limits (gpu lock held, g_gpu_errno set): log why
 * (the first 16 times, then every 256th) */
void
om_log_exhausted(const char *what, uint64_t bytes)
{
	uint32_t n = g_exhausted_logged++;
	if (n >= 16 && (n & 255) != 0) {
		return;
	}
	int e = g_gpu_errno;
	struct line l;
	line_begin(&l);
	put_s(&l, what);
	put_s(&l, ": ");
	put_s(&l, e == OM_ENOSPC ? "ENOSPC: out of /dev/oceangpu handles (256 for every client together; 768 per client with patch 2105)"
		 : e == OM_ENOMEM ? "ENOMEM: no physically contiguous memory that large (or the kernel's OGPU_ALLOC pool used up)"
		 : e == OM_EFBIG ? "EFBIG: larger than the kernel allows for one buffer / import"
				 : "EMFILE / ENFILE: no descriptor");
	put_s(&l, ", bytes ");
	put_u(&l, bytes);
	put_s(&l, ": nil (free resources and retry; times so far ");
	put_u(&l, n + 1);
	put_s(&l, ")");
	line_emit(&l);
}

/* ------------------------------------------------------------ where resources live (GPU memory)
 *
 * Boot 125 (first boot with the lock-screen wallpaper, docs/60fps-plan.md section 7 "GPU memory"):
 * GPU handles 18 -> 166 -> 256 (the kernel's limit), "allocs 251 26.2 MB, imports 5 21.7 MB": the
 * handles ran out with only ~50 MB in use, almost all of them small buffers and textures (8-64 KB
 * each), while 4.5-9.3 MB textures failed with ENOMEM because the kernel found no physically
 * contiguous run (vm_page_find_contiguous, 570 pages), not because its 128 MB were used. So a
 * mapped resource (API 2) gets its memory from, in this order:
 *   - a texture of OCEANMETAL_SURF_BACKING bytes or more (default 1 MB; 0: never): an IOSurface
 *     of our own, imported (its pages through the SMMU: no contiguous memory, outside the pool);
 *   - OM_SLAB_MAXALLOC (64 KB) or less: a range of a shared 1 MB slab (om_slab.h; one handle for
 *     many; OCEANMETAL_SUBALLOC=0: off);
 *   - else, or when those fail: an OGPU_ALLOC of its own, and on ENOMEM an IOSurface after all.
 * Out of handles (ENOSPC): om_life_relief frees the pools and waits for in-flight work (at most
 * once a second), then nil.
 * A census line (om_res_census) says what lives where; the usage line (life.c) is followed by it.
 */
#define BK_ALLOC 0
#define BK_SLAB  1
#define BK_SURF  2
#define RK_BUF   0
#define RK_TEX   1
#define RK_RT    2
static struct om_slabpool g_slabs[2];   /* [cached]; gpu lock */
static uint32_t g_slabs_gen;
static int g_suballoc = -1;
static uint64_t g_surf_min;
static uint64_t g_cn_n[3][3], g_cn_bytes[3][3];         /* census: [kind][backing] live */
static uint64_t g_cn_hist[4];                           /* OGPU_ALLOC-backed by size: <=64K <=1M <=4M >4M */
static uint64_t g_cn_surf_fallback, g_cn_surf_fail, g_cn_slab_fail;
static uint32_t g_big_logged;

static uint64_t
env_bytes(const char *name, uint64_t def)
{
	const char *e = getenv(name);
	if (e == NULL || *e < '0' || *e > '9') {
		return def;
	}
	uint64_t v = 0;
	for (; *e >= '0' && *e <= '9' && v < (1ull << 40); e++) {
		v = v * 10 + (uint64_t)(*e - '0');
	}
	return v;
}

static void
res_cfg(void)
{
	if (__atomic_load_n(&g_suballoc, __ATOMIC_ACQUIRE) >= 0) {
		return;
	}
	g_surf_min = env_bytes("OCEANMETAL_SURF_BACKING", 1u << 20);
	__atomic_store_n(&g_suballoc, env_bytes("OCEANMETAL_SUBALLOC", 1) != 0, __ATOMIC_RELEASE);
	struct line l;
	line_begin(&l);
	put_s(&l, "resource memory: textures of ");
	if (g_surf_min) {
		put_u(&l, g_surf_min >> 10);
		put_s(&l, " KB and more in IOSurfaces of our own (no contiguous memory; OCEANMETAL_SURF_BACKING=BYTES, 0 off), ");
	} else {
		put_s(&l, "any size in OGPU_ALLOCs (OCEANMETAL_SURF_BACKING=0), ");
	}
	put_s(&l, g_suballoc ? "resources of 64 KB or less in shared 1 MB slabs (OCEANMETAL_SUBALLOC=0 off), "
			     : "no slabs (OCEANMETAL_SUBALLOC=0), ");
	put_s(&l, "the rest OGPU_ALLOC (an IOSurface when that finds no contiguous memory)");
	line_emit(&l);
}

static uint32_t
res_kind(const struct om_res *r)
{
	return !r->is_tex ? RK_BUF : (r->usage & 4) ? RK_RT : RK_TEX;
}

static void
census_add(struct om_res *r, uint32_t bk)
{
	uint32_t k = res_kind(r);
	r->census = 1 + k * 3 + bk;
	__atomic_fetch_add(&g_cn_n[k][bk], 1, __ATOMIC_RELAXED);
	__atomic_fetch_add(&g_cn_bytes[k][bk], r->gsize, __ATOMIC_RELAXED);
	if (bk == BK_ALLOC) {
		uint64_t s = r->gsize;
		__atomic_fetch_add(&g_cn_hist[s <= (64u << 10) ? 0 : s <= (1u << 20) ? 1 : s <= (4u << 20) ? 2 : 3], 1,
		    __ATOMIC_RELAXED);
	}
}

static void
census_sub(struct om_res *r)
{
	if (r->census == 0) {
		return;
	}
	uint32_t c = r->census - 1, k = c / 3, bk = c % 3;
	r->census = 0;
	__atomic_fetch_sub(&g_cn_n[k][bk], 1, __ATOMIC_RELAXED);
	__atomic_fetch_sub(&g_cn_bytes[k][bk], r->gsize, __ATOMIC_RELAXED);
	if (bk == BK_ALLOC) {
		uint64_t s = r->gsize;
		__atomic_fetch_sub(&g_cn_hist[s <= (64u << 10) ? 0 : s <= (1u << 20) ? 1 : s <= (4u << 20) ? 2 : 3], 1,
		    __ATOMIC_RELAXED);
	}
}

uint64_t
om_res_bytes(void)
{
	uint64_t b = 0;
	for (int k = 0; k < 3; k++) {
		for (int bk = 0; bk < 3; bk++) {
			b += __atomic_load_n(&g_cn_bytes[k][bk], __ATOMIC_RELAXED);
		}
	}
	return b;
}

static void
put_kb(struct line *l, uint64_t bytes)
{
	if (bytes >= (10u << 20)) {
		put_u(l, (bytes + (1u << 19)) >> 20);
		put_s(l, " MB");
	} else {
		put_u(l, (bytes + 512) >> 10);
		put_s(l, " KB");
	}
}

/* No lock taken (life.c calls it with or without the gpu lock): the counters are read racily. */
void
om_res_census(const char *why)
{
	static const char *const kn[3] = { "buffers ", "textures ", "render-target textures " };
	struct line l;
	line_begin(&l);
	put_s(&l, "census");
	put_s(&l, why);
	put_s(&l, ": ");
	for (int k = 0; k < 3; k++) {
		uint64_t n = 0, b = 0;
		for (int bk = 0; bk < 3; bk++) {
			n += __atomic_load_n(&g_cn_n[k][bk], __ATOMIC_RELAXED);
			b += __atomic_load_n(&g_cn_bytes[k][bk], __ATOMIC_RELAXED);
		}
		put_s(&l, kn[k]);
		put_u(&l, n);
		put_s(&l, " ");
		put_kb(&l, b);
		put_s(&l, " (OGPU_ALLOC ");
		put_u(&l, g_cn_n[k][BK_ALLOC]);
		put_s(&l, ", slab ");
		put_u(&l, g_cn_n[k][BK_SLAB]);
		put_s(&l, ", IOSurface ");
		put_u(&l, g_cn_n[k][BK_SURF]);
		put_s(&l, "); ");
	}
	put_s(&l, "OGPU_ALLOC resources by size <=64K/<=1M/<=4M/>4M ");
	for (int i = 0; i < 4; i++) {
		put_u(&l, g_cn_hist[i]);
		put_s(&l, i < 3 ? "/" : "");
	}
	put_s(&l, "; slabs ");
	put_u(&l, g_slabs[0].nslabs + g_slabs[1].nslabs);
	put_s(&l, " (");
	put_kb(&l, om_slab_used_bytes(&g_slabs[0]) + om_slab_used_bytes(&g_slabs[1]));
	put_s(&l, " used of ");
	put_u(&l, g_slabs[0].nslabs + g_slabs[1].nslabs);
	put_s(&l, " MB, made ");
	put_u(&l, g_slabs[0].nslab_made + g_slabs[1].nslab_made);
	put_s(&l, ", freed ");
	put_u(&l, g_slabs[0].nslab_freed + g_slabs[1].nslab_freed);
	put_s(&l, "); kernel ENOMEM ");
	put_u(&l, g_nomem_kernel);
	put_s(&l, " (failed fast after one: ");
	put_u(&l, g_nomem_fast);
	put_s(&l, "), IOSurface fallbacks ");
	put_u(&l, g_cn_surf_fallback);
	put_s(&l, ", IOSurface backing failed ");
	put_u(&l, g_cn_surf_fail);
	put_s(&l, ", slab failed ");
	put_u(&l, g_cn_slab_fail);
	uint32_t peak = 0, h = om_life_handles(&peak);
	uint64_t res_h = g_cn_n[0][0] + g_cn_n[1][0] + g_cn_n[2][0] + g_cn_n[0][2] + g_cn_n[1][2] + g_cn_n[2][2] +
	    g_slabs[0].nslabs + g_slabs[1].nslabs;
	put_s(&l, "; handles ");
	put_u(&l, h);
	put_s(&l, " = resources ");
	put_u(&l, res_h);
	put_s(&l, " + others (IOSurface textures' imports, command streams, rings, timestamps) ");
	put_u(&l, h > res_h ? h - res_h : 0);
	line_emit(&l);
}

/* gpu lock held: a slab range for R (SZ bytes); 1 or 0 */
static int
back_slab(struct om_res *r, uint64_t sz, int cached)
{
	struct om_slabpool *p = &g_slabs[cached ? 1 : 0];
	if (g_slabs_gen != g_gpu_gen) {
		om_slab_new_gen(&g_slabs[0], g_gpu_gen);
		om_slab_new_gen(&g_slabs[1], g_gpu_gen);
		g_slabs_gen = g_gpu_gen;
	}
	uint32_t idx = 0;
	uint64_t off = 0;
	if (!om_slab_take(p, sz, g_gpu_gen, &idx, &off)) {
		uint32_t h = 0;
		uint64_t ga = 0;
		if (!gpu_alloc(OM_SLAB_SIZE, &h, &ga)) {
			return 0;
		}
		uint8_t *cpu = gpu_map(h, cached);
		if (cpu == NULL || om_slab_add(p, h, ga, cpu, g_gpu_gen) < 0) {
			gpu_free(h);
			return 0;
		}
		if (!om_slab_take(p, sz, g_gpu_gen, &idx, &off)) {
			return 0;       /* cannot happen: a fresh slab holds any OM_SLAB_MAXALLOC */
		}
	}
	struct om_slab *s = &p->s[idx];
	r->h = s->h;
	r->ga = s->ga + off;
	r->cpu = s->cpu + off;
	r->slab = idx + 1;
	r->soff = off;
	r->gsize = sz;
	r->cached = cached;
	om_memset(r->cpu, 0, sz);       /* a range used before: zeroes, as a fresh OGPU_ALLOC */
	r->dirty = cached;              /* cached: those lines are cleaned before the GPU's first use */
	return 1;
}

/* gpu lock NOT held: an IOSurface of our own for R (SZ bytes), imported; 1 or 0 (g_gpu_errno) */
static int
back_surf(struct om_res *r, uint64_t sz)
{
	uint32_t rows = (uint32_t)((sz + 16383) / 16384);
	IOSurfaceRef s = om_priv_surface(4096, rows, 16384, 4, 0x42475241u /* 'BGRA' */, sz);
	if (s == NULL) {
		g_cn_surf_fail++;
		return 0;
	}
	uint32_t h = 0;
	uint64_t ga = 0, isz = 0;
	os_unfair_lock_lock(&g_gpu_lock);
	int e = g_fd >= 0 && g_api >= 2 ? om_life_import_private(s, &h, &ga, &isz) : OM_ENXIO;
	int ok = e == 0 && isz >= sz && (ga & 4095) == 0;
	if (e == 0 && !ok) {
		gpu_free(h);
	} else if (e != 0) {
		g_gpu_errno = e;
	}
	os_unfair_lock_unlock(&g_gpu_lock);
	if (!ok) {
		CFRelease(s);
		g_cn_surf_fail++;
		return 0;
	}
	r->own_surf = s;
	r->h = h;
	r->ga = ga;
	r->cpu = IOSurfaceGetBaseAddress(s);    /* write-back (SweetSurface maps surfaces cached) */
	r->gsize = isz;
	r->cached = 1;                          /* OGPU_SYNC on the import, also for "write-combined" buffers */
	/*
	 * Zeroed, but only in the CPU caches: SweetSurface zeroes a new surface through its cached
	 * kernel mapping (bzero), and nothing cleans it (OGPU_ALLOC does, ocean_gpudev.c od_alloc
	 * "the zeroes, for the GPU"; this import is not in SUBMIT2's list, r->import is 0). Until the
	 * lines are cleaned, memory still holds whatever the recycled pages held before (other
	 * surfaces' pixels: earlier frames' wallpaper tiles), which is what the GPU reads; and a dirty
	 * zero line written back later (eviction, or the OGPU_SYNC_INVAL after the GPU wrote the
	 * texture: clean + invalidate) lands over what the GPU drew. Boot 131: CA's offscreen render
	 * targets of the lock-screen wallpaper (681x718, 720x724, 828x828: 2-2.7 MB, so IOSurface
	 * backed, new ones every frame) came out with black blocks and blocks of other content. So
	 * dirty: res_flush cleans the range before the GPU's first use (after CPU uploads too: one
	 * clean for both), as back_slab does for its memset.
	 */
	r->dirty = 1;
	return 1;
}

static void
log_big(const struct om_res *r, uint64_t sz, const char *how)
{
	if (sz < (1u << 20) || __atomic_fetch_add(&g_big_logged, 1, __ATOMIC_RELAXED) >= 48) {
		return;
	}
	struct line l;
	line_begin(&l);
	put_s(&l, "resource of 1 MB or more (the first 48 logged): ");
	if (r->is_tex) {
		put_s(&l, "texture ");
		put_u(&l, r->w);
		put_s(&l, "x");
		put_u(&l, r->ht);
		put_s(&l, " format ");
		put_u(&l, r->fmt);
		put_s(&l, " levels ");
		put_u(&l, r->levels);
		put_s(&l, " slices ");
		put_u(&l, r->layers * r->depth);
		put_s(&l, " usage ");
		put_x(&l, r->usage);
	} else {
		put_s(&l, "buffer options ");
		put_x(&l, r->options);
	}
	put_s(&l, ", bytes ");
	put_u(&l, sz);
	put_s(&l, ": ");
	put_s(&l, how);
	line_emit(&l);
}

/* empty slabs go back to the kernel (memory warning, handle pressure; no lock held) */
uint32_t
om_res_trim(void)
{
	uint32_t hs[2 * OM_SLAB_MAX], n = 0;
	os_unfair_lock_lock(&g_gpu_lock);
	n += om_slab_trim(&g_slabs[0], g_gpu_gen, hs);
	n += om_slab_trim(&g_slabs[1], g_gpu_gen, hs + n);
	for (uint32_t i = 0; i < n; i++) {
		gpu_free(hs[i]);
	}
	os_unfair_lock_unlock(&g_gpu_lock);
	return n;
}

int
res_backing(struct om_res *r, const void *init, int cached)
{
	uint64_t sz = (r->len + 4095) & ~4095ull;
	if (om_gpu_open(0) && om_map_ok()) {
		res_cfg();
		uint32_t h = 0;
		uint64_t ga = 0;
		void *p = NULL;
		int exhausted = 0;
		/* a large texture: an IOSurface first */
		if (r->is_tex && g_surf_min && sz >= g_surf_min && back_surf(r, sz)) {
			log_big(r, sz, "IOSurface of our own");
			census_add(r, BK_SURF);
			goto done;
		}
		/* out of handles: free the pools, then let in-flight work retire, and retry (boot 115:
		 * 14 ENOSPC failed frames), before nil; out of contiguous memory: an IOSurface */
		for (int round = 0;; round++) {
			exhausted = 0;
			os_unfair_lock_lock(&g_gpu_lock);
			if (g_suballoc && sz <= OM_SLAB_MAXALLOC) {
				if (back_slab(r, sz, cached)) {
					os_unfair_lock_unlock(&g_gpu_lock);
					census_add(r, BK_SLAB);
					goto done;
				}
				g_cn_slab_fail++;
			}
			if (gpu_alloc(sz, &h, &ga)) {
				p = gpu_map(h, cached);
				if (p == NULL) {
					gpu_free(h);
				}
			} else if (om_alloc_exhausted(g_gpu_errno)) {
				exhausted = 1;  /* a shadow would only fail later, at the first commit that uses it */
			}
			int nomem = exhausted && g_gpu_errno == OM_ENOMEM;
			os_unfair_lock_unlock(&g_gpu_lock);
			if (nomem && back_surf(r, sz)) {
				g_cn_surf_fallback++;
				log_big(r, sz, "no contiguous memory for an OGPU_ALLOC: IOSurface of our own");
				census_add(r, BK_SURF);
				goto done;
			}
			if (!exhausted || round >= 2 || om_life_relief(round) == 0) {
				break;
			}
		}
		if (exhausted) {
			os_unfair_lock_lock(&g_gpu_lock);
			om_log_exhausted("OGPU_ALLOC failed for a buffer / texture", sz);
			os_unfair_lock_unlock(&g_gpu_lock);
			log_big(r, sz, "failed (nil)");
		}
		if (exhausted) {
			return 0;
		}
		if (p) {
			r->h = h;
			r->ga = ga;
			r->gsize = sz;
			r->cpu = p;
			r->cached = cached;
			r->dirty = 0;           /* fresh kernel memory is zeroed and clean */
			log_big(r, sz, "OGPU_ALLOC");
			census_add(r, BK_ALLOC);
done:
			r->gen = g_gpu_gen;
			r->mapped = 1;
			if (init) {
				om_memcpy(r->cpu, init, r->len);
				r->dirty |= r->cached;
			}
			return 1;
		}
		if (!g_map_fail_logged) {
			g_map_fail_logged = 1;
			logf2("OGPU_ALLOC/OGPU_MAP failed: this resource (and others like it) uses a shadow copy",
			    ", bytes ", sz, NULL, 0);
		}
	}
	r->cpu = calloc(1, (r->len + 15) & ~15ull);
	if (r->cpu == NULL) {
		return 0;
	}
	if (init) {
		om_memcpy(r->cpu, init, r->len);
	}
	(void)res_gpu(r);       /* lazily again at gpuAddress / encode time if the GPU is not open yet */
	return 1;
}

/* Make sure the resource has GPU memory. */
int
res_gpu(struct om_res *r)
{
	if (r->base) {          /* a view: the parent's memory */
		if (!res_gpu(r->base)) {
			return 0;
		}
		r->ga = r->base->ga + r->view_off;
		return 1;
	}
	if (r->surf) {
		return om_surf_gpu(r);  /* re-imports a stale one */
	}
	if (r->h) {
		return r->gen == g_gpu_gen;     /* stale: the memory went with the old /dev/oceangpu open */
	}
	if (!om_gpu_open(0)) {
		return 0;
	}
	uint64_t sz = (r->len + 4095) & ~4095ull;
	int ok = 0;
	for (int round = 0;; round++) {         /* as res_backing: relieve the pressure, retry */
		os_unfair_lock_lock(&g_gpu_lock);
		ok = gpu_alloc(sz, &r->h, &r->ga);
		int ex = !ok && om_alloc_exhausted(g_gpu_errno);
		os_unfair_lock_unlock(&g_gpu_lock);
		if (!ex || round >= 2 || om_life_relief(round) == 0) {
			break;
		}
	}
	os_unfair_lock_lock(&g_gpu_lock);
	if (!ok && om_alloc_exhausted(g_gpu_errno)) {
		om_log_exhausted("OGPU_ALLOC failed for a resource's GPU copy", sz);
	} else if (!ok) {
		logf2("OGPU_ALLOC failed", " for bytes ", sz, ", errno ", (uint64_t)g_gpu_errno);
	}
	os_unfair_lock_unlock(&g_gpu_lock);
	if (!ok) {
		r->h = 0;
		r->ga = 0;
		return 0;
	}
	r->gen = g_gpu_gen;
	r->gsize = sz;
	r->dirty = 1;
	return 1;
}

void
res_destroy(struct om_res *r)
{
	if (r == NULL) {
		return;
	}
	if (r->on_destroy) {    /* surface.c: IOSurface release, NoCopy deallocator */
		r->on_destroy(r);
	}
	om_tl_res_destroy(r);   /* tiled.c: its TILE5_3 copy */
	om_tsc_res_destroy(r);  /* tscan.c: the scanout copy's TILE5_3 form */
	if (r->base || r->surf) {       /* a view or an IOSurface texture: no memory of its own */
		set_obj(&r->parent, NULL);
		set_obj(&r->label, NULL);
		free(r);
		return;
	}
	census_sub(r);
	if (r->slab) {
		/* a slab range: back to the pool at once (every command buffer that used R retained it
		 * until it retired: no GPU work can still touch the range); an emptied slab may go */
		int stale = 0;
		os_unfair_lock_lock(&g_gpu_lock);
		uint32_t h = om_slab_put(&g_slabs[r->cached ? 1 : 0], r->slab - 1, r->soff, r->gsize, g_gpu_gen, &stale);
		if (h && !stale) {
			gpu_free(h);
		}
		os_unfair_lock_unlock(&g_gpu_lock);
	} else if (r->h && r->gen == g_gpu_gen) {       /* also removes the mapping; the kernel keeps the memory
							 * until the GPU is done (a stale handle may be the new client's) */
		os_unfair_lock_lock(&g_gpu_lock);
		gpu_free(r->h);
		os_unfair_lock_unlock(&g_gpu_lock);
	}
	if (r->own_surf) {
		CFRelease(r->own_surf);         /* after the import's free: the kernel holds it until the GPU retired */
		r->own_surf = NULL;
	}
	set_obj(&r->label, NULL);
	if (!r->mapped) {
		free(r->cpu);
	}
	free(r);
}

/*
 * The only two places that move resource data between the CPU and the GPU.
 * Mapped: nothing (write-combined) or cache maintenance (cached: clean the
 * lines the CPU wrote before the GPU reads, invalidate after the GPU wrote).
 * Shadow: OGPU_WRITE / OGPU_READ of the whole copy. IOSurfaces: surface.c.
 * -contents, replaceRegion: and getBytes: only ever touch r->cpu. cmdbuf.c
 * calls these only for resources a command buffer references (cb_use).
 */
int
res_flush(struct om_res *r)
{
	r = om_root(r);
	if (r->surf) {
		return om_surf_sync(r, 1);
	}
	if (!r->h) {
		return 1;
	}
	if (r->mapped) {
		/* textures: only after CPU writes (dirty); cached buffers: -contents writes are not tracked */
		if (!r->cached || (r->is_tex && !r->dirty)) {
			return 1;
		}
		r->dirty = 0;
		return gpu_sync(r->h, r->soff, r->len, OGPU_SYNC_CLEAN);
	}
	r->dirty = 0;
	return gpu_xfer(OGPU_WRITE, r->h, 0, r->cpu, r->len);
}

int
res_invalidate(struct om_res *r)
{
	r = om_root(r);
	if (r->surf) {
		return om_surf_sync(r, 0);
	}
	if (!r->h) {
		return 1;
	}
	if (r->mapped) {
		return !r->cached || gpu_sync(r->h, r->soff, r->len, OGPU_SYNC_INVAL);
	}
	return gpu_xfer(OGPU_READ, r->h, 0, r->cpu, r->len);
}

/*
 * Deferred invalidates (docs/60fps-plan.md section 8). post_targets used to invalidate every
 * render target a command buffer wrote at retirement: 4-12 ms per backboardd frame on the
 * completion thread in boot 144 (frames2 "post-GPU sync"), almost all of it CA's offscreen
 * targets (IOSurfaces of our own, 2-4.7 MB each) and the scanout surface's private copy, which no
 * CPU reads. A cached line over memory the GPU wrote can only be stale (clean: flush_targets /
 * res_flush clean every line the CPU dirtied before the GPU runs), so leaving it costs nothing
 * until a CPU access reads it, or writes part of it (the line is then merged with stale bytes and
 * cleaned over the GPU's). Every CPU access to a texture's memory in this driver goes through
 * res_cpu_view first: tex_copy (getBytes: / replaceRegion:), the CPU blit steps (cmdbuf.c
 * run_step, both objects), dump_targets and the CPU publish (surface.c om_surf_publish). Not
 * deferred: buffers and textures over a buffer (-contents is read unannounced), IOSurface
 * textures other than the scanout private copy (other processes and IOSurface base-address
 * readers), shadow copies, and everything while OCEANMETAL_DUMP is on.
 */
static int
lazy_inval_on(void)
{
	static int v = -1;
	int o = __atomic_load_n(&v, __ATOMIC_RELAXED);
	if (o < 0) {
		const char *e = getenv("OCEANMETAL_LAZY_INVAL");
		o = !(e && e[0] == '0' && e[1] == 0);
		__atomic_store_n(&v, o, __ATOMIC_RELAXED);
	}
	return o;
}

static uint64_t g_lazy_skipped;

uint64_t
om_lazy_inval_skipped(void)
{
	return __atomic_load_n(&g_lazy_skipped, __ATOMIC_RELAXED);
}

static int
lazy_ok(const struct om_res *o)
{
	return o->is_tex && o->h && o->mapped && o->cached && o->gen == g_gpu_gen &&
	       (o->surf == NULL || o->surf_mode == OM_SURF_SCANOUT) && lazy_inval_on() && om_dump_limit() == 0;
}

int
res_after_gpu(struct om_res *r)
{
	struct om_res *o = om_root(r);
	if (o && lazy_ok(o)) {
		__atomic_store_n(&o->gpu_stale, 1, __ATOMIC_RELEASE);
		if (o->surf_mode == OM_SURF_SCANOUT) {
			o->scan_written = 1;    /* what om_surf_sync(r, 0) notes for the CPU publish */
		}
		__atomic_add_fetch(&g_lazy_skipped, o->len, __ATOMIC_RELAXED);
		return 1;
	}
	return res_invalidate(r);
}

int
res_cpu_view(struct om_res *r)
{
	struct om_res *o = om_root(r);
	if (o == NULL || !__atomic_load_n(&o->gpu_stale, __ATOMIC_ACQUIRE) ||
	    !__atomic_exchange_n(&o->gpu_stale, 0, __ATOMIC_ACQ_REL)) {
		return 1;
	}
	if (!o->h || o->gen != g_gpu_gen) {
		return 1;               /* an old open's memory: nothing to invalidate any more */
	}
	/* an import's plane is at hoff (om_surf_sync, OGPU_SYNC_SWAP left its invalidate out) */
	return gpu_sync(o->h, o->surf ? (o->import ? o->hoff : 0) : o->soff, o->len, OGPU_SYNC_INVAL);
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
	r->len = len;
	r->options = options;
	/* MTLCPUCacheModeWriteCombined (1): the CPU only writes it: write-combined mapping */
	if (!res_backing(r, bytes, (options & 0xf) != 1)) {
		free(r);
		return NULL;
	}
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
static void buf_didModifyRange(id self, SEL _cmd, struct ns_range rg) { (void)rg; NOTE(self, _cmd); /* synced whenever a command buffer uses it */ }
static uint64_t
buf_setPurgeableState(id self, SEL _cmd, uint64_t st)
{
	NOTE(self, _cmd);
	struct om_res *r = ST(self, K_BUF);
	uint64_t old = r && r->purgeable ? r->purgeable : 2;    /* NonVolatile; never really purged */
	if (r && st >= 2 && st <= 4) {  /* 1 KeepCurrent only asks */
		r->purgeable = st;
	}
	return old;
}

void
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

/* ------------------------------------------------------------ render encoder */

#define ENC_MAXDRAWS 32

struct om_enc {
	id cb;                  /* retained */
	id tex;                 /* retained */
	struct om_res *rt;
	/* the image the pass draws into: colour attachment 0's level and slice (or depth plane) */
	uint32_t level, slice;
	uint64_t rt_off;        /* its byte offset in the texture's memory */
	uint32_t rt_w, rt_h, rt_pitch;
	const char *rt_why;     /* why it cannot be drawn into, NULL if it can */
	uint64_t load, store;
	struct mtl_clear_color cc;
	id pipe;                /* retained */
	int started;
	int ended;
	void *m8;               /* render.c's state (buffers, textures, samplers, viewport, ...) */
	id label;
	/* GMEM (gmem.c, docs/metal-gmem.md): the pass's M8 draws recorded into stream segments the
	 * CP skips (a CP_NOP each), run per bin out of GMEM (or once, in memory) at endEncoding */
	int gm;                 /* 1: recording */
	int gm_off;             /* recording ended early (the rest of the pass draws in memory) */
	int gm_open;            /* a segment is open: its CP_NOP at position gm_hdr of chunk gm_chunk */
	uint32_t gm_hdr, gm_chunk;
	struct om_gm_seg gm_seg[OM_GM_MAXSEG];
	uint32_t gm_nseg, gm_draws, gm_fetch;
	uint32_t gm_x0, gm_y0, gm_x1, gm_y1;    /* what the draws can touch (scissor and viewport) */
	/* the pass draws into another image than the texture's memory (tscan.c: the tiled form of the
	 * scanout copy, RT_TGA 0: none; rt_pitch is then its pitch) in tile mode RT_TILE (0 linear,
	 * 3 TILE5_3: that form, or mtl-probe's tiled target) */
	uint64_t rt_tga;
	uint32_t rt_tile;
};

/* The image of E->rt that the pass draws into: LEVEL, and SLICE (array layer,
 * cube face, or the depth plane of a 3D texture). CoreAnimation renders into
 * the levels of its mipmapped RGBA16Float blur textures (warmup_shaders). */
static void
enc_target(struct om_enc *e, uint64_t level, uint64_t slice)
{
	struct om_res *r = e->rt;
	struct oa5_color_fmt cf;
	e->level = (uint32_t)level;
	e->slice = (uint32_t)slice;
	if (!r->rt_ok || oa5_color_format((uint32_t)r->fmt, &cf) != 0) {
		e->rt_why = "render target format/type/pitch not supported (colour formats of the A5xx emitter: "
			    "RGBA8/BGRA8 (sRGB), RGBA16F, RGBA32F, R8, A8, RG8, R16F, RG16F, R32F, B5G6R5, BGR5A1, "
			    "RGB10A2/BGR10A2; 2D/array/cube/3D; 64-byte rows)";
		return;
	}
	uint32_t levels = r->levels ? r->levels : 1;
	if (level >= levels || slice >= om_images(r, (uint32_t)level)) {
		e->rt_why = "render pass: colour attachment 0 level/slice outside the texture";
		return;
	}
	uint32_t l = (uint32_t)level;
	e->rt_w = om_lvl(r->w, l);
	e->rt_h = om_lvl(r->ht, l);
	e->rt_pitch = r->level_pitch[l] ? r->level_pitch[l] : r->pitch;
	e->rt_off = r->level_off[l] + slice * (uint64_t)e->rt_pitch * (r->level_rows[l] ? r->level_rows[l] : e->rt_h);
	if ((e->rt_pitch & 63) != 0 || e->rt_pitch < e->rt_w * cf.cpp || e->rt_w > 4096 || e->rt_h > 4096) {
		e->rt_why = "render target level: rows not a multiple of 64 bytes, or larger than 4096";
		return;
	}
	e->rt_why = NULL;
}

static id
cb_renderCommandEncoderWithDescriptor(id self, SEL _cmd, id rpd)
{
	uint64_t t0 = mach_absolute_time();
	NOTE(self, _cmd);
	struct om_cb *c = ST(self, K_CB);
	struct om_enc *e = calloc(1, sizeof(*e));
	if (c == NULL || e == NULL) {
		free(e);
		return NULL;
	}
	if (c->t_enc0 == 0) {
		c->t_enc0 = t0;         /* the frame line's encode time starts here */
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
	if (tex == NULL) {
		/* CoreAnimation's warmup_shaders sets the textures it got, nil for the formats we
		 * refuse (550, the XR10 render targets): the pass draws nothing, the command buffer's
		 * other passes still run */
		static int logged;
		if (!logged) {
			logged = 1;
			om_log("render pass without a colour attachment 0 texture: its draws are dropped (logged once)", NULL);
		}
	} else if (r == NULL) {
		cb_fail(c, "render pass: color attachment 0 is not an OceanMTLTexture");
	} else {
		e->tex = objc_retain(tex);
		e->rt = r;
		enc_target(e, msg_u64(ca, "level"), r->type == MTL_TEX_3D ? msg_u64(ca, "depthPlane") : msg_u64(ca, "slice"));
	}
	id ca1 = rpd ? msg_id_u64(msg_id(rpd, "colorAttachments"), "objectAtIndexedSubscript:", 1) : NULL;
	if (ca1 && msg_id(ca1, "texture")) {
		om_log("render pass: color attachments 1..7 are ignored", NULL);
	}
	id da = rpd ? msg_id(rpd, "depthAttachment") : NULL;
	if (da && msg_id(da, "texture")) {
		om_log("render pass: the depth attachment is ignored", NULL);
	}
	id o = objc_autorelease(om_create(K_RENC, e));
	OM_PERF_ADD(renc_new, 1);
	OM_PERF_ADD(renc_new_ticks, mach_absolute_time() - t0);
	return o;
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
enc_draw_params(const struct om_enc *e, int viewport, uint64_t fs)
{
	struct om_draw d;
	struct oa5_color_fmt cf;
	memset(&d, 0, sizeof(d));
	if (oa5_color_format((uint32_t)e->rt->fmt, &cf) == 0) {
		d.color_fmt = cf.rb;
		d.cpp = cf.cpp;
		d.srgb = cf.srgb;
		d.swap = cf.swap;
	}
	d.rt = e->rt_tga ? e->rt_tga : e->rt->ga + e->rt_off;
	d.tile = e->rt_tile;
	d.w = e->rt_w;
	d.h = e->rt_h;
	d.pitch = e->rt_pitch;
	d.vs = g_ctl.gpu_addr + CTL_VS;
	d.fs = fs;
	d.scratch = g_ctl.gpu_addr + CTL_SCR;
	d.viewport = viewport;
	return d;
}

/* the loadAction Clear in memory: the M5 triangle over the target, the colour as its FS immediates */
static int
enc_emit_clear(struct om_enc *e, struct om_cb *c)
{
	uint32_t fs[32];
	for (int i = 0; i < 32; i++) {
		fs[i] = om_tri_fs[i];
	}
	/* UNORM targets: clamped to [0, 1]; float targets (RGBA16F, ...) take the value */
	struct oa5_color_fmt cf;
	int flt = oa5_color_format((uint32_t)e->rt->fmt, &cf) == 0 && cf.is_float;
	fs[0] = flt ? om_f32((float)e->cc.r) : f32_unorm_clamped(e->cc.r);
	fs[2] = flt ? om_f32((float)e->cc.g) : f32_unorm_clamped(e->cc.g);
	fs[4] = flt ? om_f32((float)e->cc.b) : f32_unorm_clamped(e->cc.b);
	fs[6] = flt ? om_f32((float)e->cc.a) : f32_unorm_clamped(e->cc.a);
	uint32_t slot = 0;
	uint64_t fga = c->nfs < CB_MAXCLEARS ? om_clear_fs(fs, &slot) : 0;
	if (fga == 0) {
		cb_fail(c, c->nfs < CB_MAXCLEARS ? "all 256 clear colour slots are in use"
					       : "more than 16 clear colours in one command buffer");
		return 0;
	}
	int seen = 0;
	for (uint32_t i = 0; i < c->nfs; i++) {
		seen |= c->fs_slot[i] == slot;
	}
	if (seen) {
		om_clear_fs_unpin(slot);        /* one pin per command buffer */
	} else {
		c->fs_slot[c->nfs++] = slot;
	}
	struct om_draw d = enc_draw_params(e, OM_VP_COVER, fga);
	if (!cb_emit(c, &d)) {
		cb_fail(c, "command stream full");
		return 0;
	}
	return 1;
}

static int gm_eligible(struct om_enc *e, struct om_cb *c);

/* First draw of the pass: the clear (loadAction Clear), emitted lazily so that it comes before
 * the pass's draws. GM (an M8 draw, om_enc_gm): the pass may record its draws for GMEM instead
 * (gm_eligible); its clear then comes with the pass at endEncoding (gm_finish). */
static int
enc_begin_ex(struct om_enc *e, struct om_cb *c, int gm)
{
	if (e->rt == NULL || c->bad) {
		return 0;
	}
	if (!e->started) {
		uint64_t tpb = mach_absolute_time();    /* om_perf pass_begin_ticks (60fps-plan section 15.6) */
		if (e->rt_why) {
			cb_fail(c, e->rt_why);
			return 0;
		}
		if (!res_gpu(e->rt) || g_fd < 0) {
			/* before /dev/oceangpu exists (backboardd starts before the GPU is up): the command
			 * buffer completes with an error, the next pass tries the open again (every 500 ms) */
			cb_fail(c, "no GPU memory for the render target (/dev/oceangpu not open yet?)");
			return 0;
		}
		om_tl_pass_start(c);    /* tiled.c: queued TILE5_3 copies, before anything of this pass */
		/* tscan.c: the scanout copy's TILE5_3 form (retiled from its linear one first if that is newer) */
		e->rt_tga = 0;
		e->rt_tile = om_root(e->rt)->rt_tile;
		int tsc = om_tsc_pass_begin(c, e->tex, e->rt, e->level, e->slice, &e->rt_tga, &e->rt_pitch);
		if (tsc < 0) {
			return 0;
		}
		if (tsc > 0) {
			e->rt_tile = 3;
		}
		uint64_t tat = mach_absolute_time();
		if (!cb_add_target(c, e->tex, e->rt)) {
			cb_fail(c, "more than 512 resources that need sync in one command buffer");
			return 0;
		}
		OM_PERF_ADD(pass_target_ticks, mach_absolute_time() - tat);
		om_gt_pass_begin(c, e->rt_w, e->rt_h);  /* OCEANMETAL_GPU_TIME: the pass's start timestamp */
		om_gt_pass_load(c, (uint32_t)e->load, om_root(e->rt)->surf != NULL);
		if (gm && gm_eligible(e, c)) {
			e->gm = 1;
			e->gm_x0 = e->gm_y0 = ~0u;
			e->gm_x1 = e->gm_y1 = 0;
		} else if (e->load == MTL_LOAD_CLEAR) {
			uint64_t tcl = mach_absolute_time();
			if (!enc_emit_clear(e, c)) {
				return 0;
			}
			OM_PERF_ADD(pass_clear_ticks, mach_absolute_time() - tcl);
		}
		if ((e->gm || e->load == MTL_LOAD_CLEAR) && om_root(e->rt)->surf_mode == OM_SURF_SCANOUT) {
			c->sd_full = 1; /* the clear writes all of it; a GMEM pass resolves whole bins */
		}
		e->started = 1;
		OM_PERF_ADD(pass_begins, 1);
		OM_PERF_ADD(pass_begin_ticks, mach_absolute_time() - tpb);
	}
	return 1;
}

static int
enc_begin(struct om_enc *e, struct om_cb *c)
{
	return enc_begin_ex(e, c, 0);
}

/* ------------------------------------------------------------ GMEM passes (gmem.c) */

/*
 * OCEANMETAL_GMEM (docs/metal-gmem.md): 0 or unset, every render pass in memory (sysmem, bypass)
 * as before, the streams unchanged; 1: a pass into a target of at least OM_GM_MIN_PX pixels
 * records its M8 draws (CP_NOP-skipped segments of the stream) and runs them per bin out of
 * GMEM at endEncoding only when GMEM pays without a binning pass: no draw reads the render
 * target (framebuffer fetch: a resolve of every bin per such draw), no Load (a restore), at
 * most OCEANMETAL_GMEM_DRAWBINS draws x bins (gm_drawbins); the other recordings run once, in
 * memory; 2: every pass that can (mtl-probe's GMEM cases). After a command buffer with a GMEM
 * pass fails on the GPU, every pass is in memory for the rest of the process. -[MTLDevice
 * oceanSetGMEM:] sets the mode at run time, -oceanGMEMCounters:count: reads g_gm_ctr.
 */
#define OM_GM_MIN_PX (256u * 256u)
static int g_gm_mode = -1;
static int g_gm_dead;
static uint32_t g_gm_fetch_test;        /* mtl-probe: every Nth recorded draw starts a fetch segment */
uint32_t g_gmem_bytes;          /* OGPU_INFO's gmem_bytes (0: no GMEM passes) */
/* passes run in GMEM, recorded but run in memory, bins, fetch resolves, recordings ended early,
 * restores (loadAction Load), fast clears, passes whose draws touch no pixel */
static uint64_t g_gm_ctr[8];
enum { GMC_GMEM, GMC_SYSMEM, GMC_BINS, GMC_FETCH, GMC_EARLY, GMC_LOAD, GMC_CLEAR, GMC_SKIPPED };

static int
gm_mode(void)
{
	int m = __atomic_load_n(&g_gm_mode, __ATOMIC_RELAXED);
	if (m < 0) {
		const char *v = getenv("OCEANMETAL_GMEM");
		m = v && v[0] >= '1' && v[0] <= '2' && v[1] == 0 ? v[0] - '0' : 0;
		__atomic_store_n(&g_gm_mode, m, __ATOMIC_RELAXED);
		if (m) {
			logf2("OCEANMETAL_GMEM: render passes run per bin out of GMEM (docs/metal-gmem.md)", ", mode ",
			    (uint64_t)m, ", GMEM bytes ", g_gmem_bytes);
		}
	}
	return m && !__atomic_load_n(&g_gm_dead, __ATOMIC_RELAXED) ? m : 0;
}

/* OCEANMETAL_GMEM_DRAWBINS: mode 1's limit of recorded draws x bins for a pass (default 96: a
 * 720x1520 Clear pass of 2 draws, or a small target) */
static uint64_t
gm_drawbins(void)
{
	static uint64_t v;
	if (v == 0) {
		const char *s = getenv("OCEANMETAL_GMEM_DRAWBINS");
		uint64_t k = 0;
		for (; s && *s >= '0' && *s <= '9' && k < 100000000; s++) {
			k = k * 10 + (uint64_t)(*s - '0');
		}
		v = k ? k : 96;
	}
	return v;
}

/*
 * OCEANMETAL_GMEM_SMALL=N (1..8; default 0 off; -[MTLDevice oceanSetGMEMSmall:] at run time), any
 * OCEANMETAL_GMEM mode: a pass into an offscreen texture (not an IOSurface: no swap surface, no scanout
 * copy) whose draws' area needs at most N bins runs in GMEM. Boot 142's losses (docs/metal-gmem.md §8)
 * were all per bin (every draw replayed in 36 bins, a resolve of 36 bins per fetch draw, a restore of the
 * whole swap surface): a target that fits in GMEM has none of that. CoreAnimation's material passes
 * (Control Center, dock, keyboard, the app switcher's blur chain: the downsampled backdrop copies, the
 * blur steps, the small groups) draw a few layers into such targets; in GMEM their blending stays on
 * chip and each pixel goes to memory once, in the resolve's burst. So: Load allowed (one restore), and
 * in a single bin framebuffer fetch too (one resolve of the small target per fetch draw); no draws x
 * bins limit (N bounds the replay). Counted apart (-oceanGMEMCounters:count: entries 8
 * and 9: passes, bins).
 */
static int g_gm_small = -1;
static uint64_t g_gm_small_ctr[2];
/* DontCare passes over part of the target run as Load in GMEM (gm_finish); OCEANMETAL_GMEM_DONTCARE_LOAD=1:
 * every DontCare pass (also one whose viewport covers the target but whose draws may not) */
static uint64_t g_gm_dc_load;
static int
gm_dontcare_load(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("OCEANMETAL_GMEM_DONTCARE_LOAD");
		v = e && e[0] == '1' && e[1] == 0;
	}
	return v;
}

static int
gm_small(void)
{
	int v = __atomic_load_n(&g_gm_small, __ATOMIC_RELAXED);
	if (v < 0) {
		const char *s = getenv("OCEANMETAL_GMEM_SMALL");
		v = s && s[0] >= '1' && s[0] <= '8' && s[1] == 0 ? s[0] - '0' : 0;
		__atomic_store_n(&g_gm_small, v, __ATOMIC_RELAXED);
		if (v) {
			logf2("OCEANMETAL_GMEM_SMALL: offscreen passes that fit in GMEM run there (Load allowed; framebuffer "
			      "fetch in one bin; docs/metal-gmem.md section 9)", ", bins at most ", (uint64_t)v, ", GMEM bytes ",
			    g_gmem_bytes);
		}
	}
	return v && !__atomic_load_n(&g_gm_dead, __ATOMIC_RELAXED) ? v : 0;
}

/* E's target is one the small rule may take: offscreen, and small enough that the whole of it fits in
 * gm_small() bins' worth of GMEM (the exact bins come from om_gm_layout at gm_finish) */
static int
gm_small_target(const struct om_enc *e, uint32_t cpp)
{
	int n = gm_small();
	struct om_res *r = om_root(e->rt);
	return n && r->surf == NULL && !e->rt_tga && (uint64_t)e->rt_w * e->rt_h * cpp <= (uint64_t)n * g_gmem_bytes;
}

/* cmdbuf.c cb_finish: a command buffer that ran a GMEM pass failed (not at encode time) */
void
om_gm_cb_failed(struct om_cb *c)
{
	if (c->gm_passes && !c->bad && !__atomic_exchange_n(&g_gm_dead, 1, __ATOMIC_RELAXED)) {
		om_log("OCEANMETAL_GMEM: a command buffer with a GMEM pass failed on the GPU: every pass in memory from now on: ",
		    c->why ? c->why : "(no reason)");
	}
}

/* the stream chunk being written is GPU memory of this open: IB2s can point into it */
static int
gm_chunk_ok(struct om_cb *c)
{
	return c->dw && c->dw_h && c->dw_gen == g_gpu_gen && c->dw_ga;
}

static int
gm_eligible(struct om_enc *e, struct om_cb *c)
{
	int m = gm_mode();
	struct oa5_color_fmt cf;
	if (e->gm_off || e->rt_tile || e->rt_tga || g_gmem_bytes < 64u * 1024u || oa5_color_format((uint32_t)e->rt->fmt, &cf) != 0 ||
	    cf.cpp > 8) {
		return 0;
	}
	int big = m && (m == 2 || (uint64_t)e->rt_w * e->rt_h >= OM_GM_MIN_PX);
	return (big || gm_small_target(e, cf.cpp)) && cb_stream(c) && gm_chunk_ok(c);
}

/* the open segment ends: its CP_NOP holds its length (an empty one is taken back) */
static void
gm_close(struct om_enc *e, struct om_cb *c)
{
	if (!e->gm_open) {
		return;
	}
	e->gm_open = 0;
	if (e->gm_chunk != c->nchunks) {
		return;         /* its chunk ended: complete since its last draw (om_enc_gm_put) */
	}
	uint32_t n = c->s.n - e->gm_hdr - 1;
	if (n == 0) {
		c->s.n = e->gm_hdr;
		e->gm_nseg--;
		return;
	}
	c->dw[e->gm_hdr] = om_gm_nop(n);
	e->gm_seg[e->gm_nseg - 1].ndw = n;
}

static void gm_finish(struct om_enc *e, struct om_cb *c);

/* render.c: the encoder's pass records its M8 draws (1) or draws them now (0); the pass's first
 * draw decides (enc_begin_ex); 0 also when the pass cannot draw (om_enc_pass then says so) */
int
om_enc_gm(id enc)
{
	struct om_enc *e = ST(enc, K_RENC);
	struct om_cb *c = e ? ST(e->cb, K_CB) : NULL;
	if (c == NULL || e->ended || !enc_begin_ex(e, c, 1)) {
		return 0;
	}
	return e->gm;
}

/* the recording ends now: what it holds runs (gm_finish), the rest of the pass draws in memory */
static void
gm_end_early(struct om_enc *e, struct om_cb *c, const char *why)
{
	static uint32_t nlog;
	if (__atomic_fetch_add(&nlog, 1, __ATOMIC_RELAXED) < 8) {
		om_log("GMEM: a pass's recording ends early, the rest of it draws in memory (logged 8 times): ", why);
	}
	g_gm_ctr[GMC_EARLY]++;
	gm_finish(e, c);
	e->gm_off = 1;
}

/* where the next recorded draw goes (FETCH: its FS reads the render target: a segment of its
 * own) and how many dwords it may take; NULL: the recording ended, draw in memory */
uint32_t *
om_enc_gm_space(id enc, int fetch, uint32_t *room)
{
	struct om_enc *e = ST(enc, K_RENC);
	struct om_cb *c = e ? ST(e->cb, K_CB) : NULL;
	if (c == NULL || !e->gm || c->bad) {
		return NULL;
	}
	if (!cb_stream(c) || !gm_chunk_ok(c)) {
		gm_end_early(e, c, "the stream chunk is not GPU memory");
		return NULL;
	}
	uint32_t every = __atomic_load_n(&g_gm_fetch_test, __ATOMIC_RELAXED);
	fetch = fetch || (every && e->gm_draws % every == every - 1);  /* -oceanSetGMEMFetchTest: */
	if (e->gm_open && (fetch || e->gm_chunk != c->nchunks)) {
		gm_close(e, c);
	}
	if (!e->gm_open) {
		if (e->gm_nseg >= OM_GM_MAXSEG) {
			gm_end_early(e, c, "more draw segments than OM_GM_MAXSEG");
			return NULL;
		}
		if (c->s.cap - c->s.n < 256u && (!cb_stream_chain(c) || !gm_chunk_ok(c))) {
			gm_end_early(e, c, "no new GPU stream chunk");
			return NULL;
		}
		e->gm_open = 1;
		e->gm_hdr = c->s.n;
		e->gm_chunk = c->nchunks;
		c->dw[c->s.n++] = om_gm_nop(0);
		e->gm_seg[e->gm_nseg++] = (struct om_gm_seg){ c->dw_ga + 4ull * c->s.n, 0, (uint32_t)(fetch != 0) };
	}
	uint32_t used = c->s.n - e->gm_hdr - 1, chunk = c->s.cap - c->s.n, nop = OM_GM_NOP_MAX - used;
	*room = chunk < nop ? chunk : nop;
	return c->dw + c->s.n;
}

/* the draw put N dwords where om_enc_gm_space said; RECT: the pixels it can touch,
 * [x0, x1) x [y0, y1); FETCH as there */
void
om_enc_gm_put(id enc, uint32_t n, const uint32_t rect[4], int fetch)
{
	struct om_enc *e = ST(enc, K_RENC);
	struct om_cb *c = e ? ST(e->cb, K_CB) : NULL;
	if (c == NULL || !e->gm_open) {
		return;
	}
	c->s.n += n;
	c->ndraws++;
	uint32_t len = c->s.n - e->gm_hdr - 1;
	c->dw[e->gm_hdr] = om_gm_nop(len);
	e->gm_seg[e->gm_nseg - 1].ndw = len;
	e->gm_draws++;
	e->gm_fetch += fetch != 0;
	if (rect[0] < rect[2] && rect[1] < rect[3]) {
		e->gm_x0 = rect[0] < e->gm_x0 ? rect[0] : e->gm_x0;
		e->gm_y0 = rect[1] < e->gm_y0 ? rect[1] : e->gm_y0;
		e->gm_x1 = rect[2] > e->gm_x1 ? rect[2] : e->gm_x1;
		e->gm_y1 = rect[3] > e->gm_y1 ? rect[3] : e->gm_y1;
	}
}

/* the draw did not fit where om_enc_gm_space said: the segment ends, the next one starts in a
 * new chunk when this one was the limit; 0: the recording ended, draw in memory */
int
om_enc_gm_next(id enc)
{
	struct om_enc *e = ST(enc, K_RENC);
	struct om_cb *c = e ? ST(e->cb, K_CB) : NULL;
	if (c == NULL || !e->gm || !e->gm_open) {
		return 0;
	}
	uint32_t used = c->s.n - e->gm_hdr - 1, chunk = c->s.cap - c->s.n;
	int chunk_limit = chunk <= OM_GM_NOP_MAX - used;
	int first = e->gm_hdr == 0;     /* the segment started its chunk: a bigger chunk cannot help */
	gm_close(e, c);
	if (used == 0 && (!chunk_limit || first)) {
		gm_end_early(e, c, "a draw larger than a segment / stream chunk");
		return 0;
	}
	if (chunk_limit && (!cb_stream_chain(c) || !gm_chunk_ok(c))) {
		gm_end_early(e, c, "no new GPU stream chunk");
		return 0;
	}
	return 1;
}

/* the recorded pass runs: in GMEM, or in memory (the M5 clear before it when it clears) */
static void
gm_finish(struct om_enc *e, struct om_cb *c)
{
	if (!e->gm) {
		return;
	}
	e->gm = 0;
	gm_close(e, c);
	if (c->bad) {
		return;
	}
	struct om_gm_pass p;
	memset(&p, 0, sizeof(p));
	struct oa5_color_fmt cf;
	if (oa5_color_format((uint32_t)e->rt->fmt, &cf) != 0) {
		cb_fail(c, "GMEM pass: render target format");
		return;
	}
	p.fb.width = e->rt_w;
	p.fb.height = e->rt_h;
	p.fb.nr_cbufs = 1;
	p.fb.cbuf[0] = (struct oa5_surface){ (uint32_t)e->rt->fmt, e->rt_w, e->rt_h, e->rt_pitch, e->rt_pitch * e->rt_h,
		{ 0, 0, e->rt->ga + e->rt_off }, 0 };
	p.seg = e->gm_seg;
	p.nseg = e->gm_nseg;
	p.scratch = (struct oa5_addr){ 0, 0, om_gpu_scratch() };
	p.load = e->load == MTL_LOAD_CLEAR ? OM_GM_CLEAR : e->load == 1 ? OM_GM_LOAD : OM_GM_DONTCARE;
	if (p.load == OM_GM_CLEAR) {
		double cc[4] = { e->cc.r, e->cc.g, e->cc.b, e->cc.a };
		if (om_gm_clear_value((uint32_t)e->rt->fmt, cc, p.clear) != 0 || p.nseg == 0) {
			/* no fast clear for the format here (or nothing recorded): cleared in memory, loaded */
			if (!enc_emit_clear(e, c)) {
				return;
			}
			p.load = OM_GM_LOAD;
		}
	}
	/* the area: a clear covers the target, else what the draws can touch */
	uint32_t x0 = 0, y0 = 0, x1 = e->rt_w, y1 = e->rt_h;
	if (p.load != OM_GM_CLEAR) {
		x0 = e->gm_x0;
		y0 = e->gm_y0;
		x1 = e->gm_x1 < e->rt_w ? e->gm_x1 : e->rt_w;
		y1 = e->gm_y1 < e->rt_h ? e->gm_y1 : e->rt_h;
		if (p.nseg == 0 || x0 >= x1 || y0 >= y1) {
			g_gm_ctr[GMC_SKIPPED]++;        /* no recorded draw touches a pixel (any clear is done) */
			return;
		}
		/* boot 168 (OCEANMETAL_GMEM_SMALL=2, Control Center's modules clipped, a stale strip): a
		 * DontCare pass whose draws cover part of the target. In memory the pixels the draws leave
		 * alone keep what the target held; in GMEM the bins cover the draws' area aligned down to
		 * 64 x 32 and the resolve writes all of it, so the pixels of that area no draw covers became
		 * whatever GMEM held. Such a pass restores first (Load), as memory would keep them. */
		if (p.load == OM_GM_DONTCARE && (x0 || y0 || x1 != e->rt_w || y1 != e->rt_h || gm_dontcare_load())) {
			p.load = OM_GM_LOAD;
			g_gm_dc_load++;
		}
	}
	/* the restore (mem2gmem) reads in 32 x 32 blocks (fd5_layout.c pads a level's last rows for
	 * it): a loading pass whose target memory ends before the next 32-row boundary (CA's 720x1520
	 * surfaces: 3072 x 1520 bytes, no spare row) runs its last rows in memory (the tail) */
	uint32_t gy1 = y1, ty0 = 0, ty1 = 0;
	uint64_t rows32 = ((uint64_t)e->rt_h + 31u) & ~31ull;
	if (p.load == OM_GM_LOAD && e->rt_off + rows32 * e->rt_pitch > e->rt->len && y1 > (e->rt_h & ~31u)) {
		gy1 = e->rt_h & ~31u;
		ty0 = y0 > gy1 ? y0 : gy1;
		ty1 = y1;
	}
	struct om_gm_layout l;
	int m = gm_mode(), small = gm_small_target(e, cf.cpp), by_small = 0;
	int gmem = (m || small) && gy1 > y0 && om_gm_layout(x0, y0, x1, gy1, cf.cpp, g_gmem_bytes, &l) == 0;
	if (gmem) {
		uint64_t bins = (uint64_t)l.nbins_x * l.nbins_y, db = (uint64_t)e->gm_draws * bins;
		/* OCEANMETAL_GMEM_SMALL: an offscreen target in at most N bins (fetch only in one); no
		 * draws x bins limit: N bounds the replay to N times the pass's draw packets */
		by_small = small && bins <= (uint64_t)gm_small() && (e->gm_fetch == 0 || bins == 1);
		/* mode 1, after boot 142 (docs/metal-gmem.md §8): without a visibility (binning) pass every
		 * draw runs in every bin, about 2 us per draw and bin, and each fetch draw resolves every bin;
		 * CA's Load passes of 3-70 draws got 25-60 % slower. Only passes with no fetch draw, no
		 * restore and few draw-bins stay in GMEM. */
		if (by_small) {
		} else if (m == 1) {
			gmem = e->gm_fetch == 0 && p.load != OM_GM_LOAD && db <= gm_drawbins() &&
			       (uint64_t)e->rt_w * e->rt_h >= OM_GM_MIN_PX;
		} else {
			gmem = m == 2;
		}
	}
	if (!gmem && p.load == OM_GM_CLEAR && !enc_emit_clear(e, c)) {
		return;
	}
	uint32_t need = om_gm_emit_size(&p, gmem ? &l : NULL) + (gmem && ty1 ? om_gm_emit_size(&p, NULL) : 0);
	if (!cb_stream_room(c, need)) {
		cb_fail(c, "command stream full (GMEM pass)");
		return;
	}
	struct oa5_ring r;
	oa5_ring_init(&r, c->dw + c->s.n, c->s.cap - c->s.n, NULL, 0);
	if ((gmem ? om_gm_emit(&r, &p, &l) != 0 || (ty1 && om_gm_emit_sysmem_rows(&r, &p, ty0, ty1) != 0)
		  : om_gm_emit_sysmem(&r, &p) != 0)) {
		om_log("GMEM pass: the emitter failed: ", r.msg);
		cb_fail(c, "GMEM pass: the emitter failed (see the log)");
		return;
	}
	c->s.n += r.n;          /* (c->ndraws: the recorded draws counted themselves) */
	if (gmem) {
		uint32_t bins = l.nbins_x * l.nbins_y, fs = 0;
		for (uint32_t i = 0; i < p.nseg; i++) {
			fs += p.seg[i].fetch != 0;
		}
		c->gm_passes++;
		g_gm_ctr[GMC_GMEM]++;
		g_gm_ctr[GMC_BINS] += bins;
		g_gm_ctr[GMC_FETCH] += (uint64_t)bins * fs;
		g_gm_ctr[GMC_LOAD] += p.load == OM_GM_LOAD;
		g_gm_ctr[GMC_CLEAR] += p.load == OM_GM_CLEAR;
		if (by_small) {
			g_gm_small_ctr[0]++;
			g_gm_small_ctr[1] += bins;
		}
		om_gt_pass_gmem(c, bins);
	} else {
		g_gm_ctr[GMC_SYSMEM]++;
	}
}

/* -[MTLDevice oceanSetGMEM:(int)mode] (mtl-probe): OCEANMETAL_GMEM at run time (0, 1, 2); also
 * clears the "failed on the GPU" latch */
static void
dev_oceanSetGMEM(id self, SEL _cmd, int mode)
{
	NOTE(self, _cmd);
	__atomic_store_n(&g_gm_mode, mode < 0 ? 0 : mode > 2 ? 2 : mode, __ATOMIC_RELAXED);
	__atomic_store_n(&g_gm_dead, 0, __ATOMIC_RELAXED);
}

/* -[MTLDevice oceanSetGMEMFetchTest:(uint32_t)n] (mtl-probe): every Nth recorded draw of a pass
 * starts a segment as a framebuffer-fetch draw does (a resolve of the bin before it in GMEM),
 * though it reads nothing: the pixels must not change; 0 off */
static void
dev_oceanSetGMEMFetchTest(id self, SEL _cmd, uint32_t n)
{
	NOTE(self, _cmd);
	__atomic_store_n(&g_gm_fetch_test, n, __ATOMIC_RELAXED);
}

/* -[MTLDevice oceanGMEMCounters:(uint64_t *)out count:(uint32_t)n]: g_gm_ctr in GMC_* order */
static uint32_t
dev_oceanGMEMCounters(id self, SEL _cmd, uint64_t *out, uint32_t n)
{
	NOTE(self, _cmd);
	uint32_t k = n < 11 ? n : 11;
	for (uint32_t i = 0; out && i < k; i++) {
		out[i] = i < 8 ? g_gm_ctr[i] : i < 10 ? g_gm_small_ctr[i - 8] : g_gm_dc_load;
	}
	return k;
}

/* -[MTLDevice oceanSetGMEMSmall:(int)n] (mtl-probe): OCEANMETAL_GMEM_SMALL at run time (0 off, 1..8) */
static void
dev_oceanSetGMEMSmall(id self, SEL _cmd, int n)
{
	NOTE(self, _cmd);
	(void)gm_small();       /* the environment read (and logged) first */
	__atomic_store_n(&g_gm_small, n < 0 ? 0 : n > 8 ? 8 : n, __ATOMIC_RELAXED);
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
	if (e->gm) {
		gm_end_early(e, c, "a built-in M5 triangle draw");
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
	struct om_draw d = enc_draw_params(e, OM_VP_NORMAL, g_ctl.gpu_addr + CTL_FS);
	if (!cb_emit(c, &d)) {
		cb_fail(c, "command stream full");
	}
	if (om_root(e->rt)->surf_mode == OM_SURF_SCANOUT) {
		c->sd_full = 1; /* the publish's dirty rectangle tracks M8 draws only */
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
	gm_finish(e, c);        /* a pass recorded for GMEM runs now */
	if (e->started) {
		om_gt_pass_end(c);      /* OCEANMETAL_GPU_TIME: its end timestamp */
	}
	e->ended = 1;
}

/* ---- M8 hooks (m8.h): what library.c / render.c use */

void
om_dump_tex(struct line *l, id tex)
{
	om_res_describe(l, ST(tex, K_TEX));
}

/* OCEANMETAL_DUMP=N: log the first 8 x N draws (render.c) and read back the first N frames'
 * render targets (cmdbuf.c commitAndWaitUntilSubmitted, which then waits for completion);
 * 1 or anything else non-zero: 16 */
uint32_t
om_dump_limit(void)
{
	static uint32_t n = ~0u;
	uint32_t v = __atomic_load_n(&n, __ATOMIC_RELAXED);
	if (v != ~0u) {
		return v;
	}
	const char *e = getenv("OCEANMETAL_DUMP");
	uint64_t k = 0;
	for (const char *p = e; p && *p >= '0' && *p <= '9' && k < 100000; p++) {
		k = k * 10 + (uint64_t)(*p - '0');
	}
	v = e == NULL || *e == 0 || (e[0] == '0' && e[1] == 0) ? 0 : k > 1 ? (uint32_t)k : 16;
	__atomic_store_n(&n, v, __ATOMIC_RELAXED);
	if (v) {
		logf2("OCEANMETAL_DUMP: per-draw state and render target readback", ": frames ", v, ", draws ", 8ull * v);
	}
	return v;
}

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
	v->pitch = r->gpitch ? r->gpitch : r->pitch;   /* the GPU's pitch (a repacked IOSurface plane: its copy's) */
	v->fmt = r->fmt;
	v->is_tex = r->is_tex;
	v->tile = om_root(r)->rt_tile;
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
	if (!om_res_view(e->tex, rt) || !rt->ga) {
		return 0;
	}
	/* the pass's image (level, slice) */
	if (e->rt_tga) {        /* tscan.c: the tiled form (no CPU view: the GPU's only) */
		rt->ga = e->rt_tga;
		rt->cpu = NULL;
		rt->len = (uint64_t)e->rt_pitch * ((e->rt_h + 31u) & ~31u);
	} else {
		rt->ga += e->rt_off;
		rt->cpu = rt->cpu ? rt->cpu + e->rt_off : NULL;
		rt->len = rt->len > e->rt_off ? rt->len - e->rt_off : 0;
	}
	rt->tile = e->rt_tile;
	rt->w = e->rt_w;
	rt->h = e->rt_h;
	rt->pitch = e->rt_pitch;
	return 1;
}

/* render.c, after a draw: it wrote RECT ([x0, x1) x [y0, y1)) of the pass's target */
void
om_enc_scan_rect(id enc, const uint32_t rect[4])
{
	struct om_enc *e = ST(enc, K_RENC);
	struct om_cb *c = e ? ST(e->cb, K_CB) : NULL;
	if (c && e->rt) {
		om_cb_scan_rect(c, e->rt, rect);
	}
}

struct om_cb *
om_enc_cb(id enc)
{
	struct om_enc *e = ST(enc, K_RENC);
	return e ? ST(e->cb, K_CB) : NULL;
}

int
om_cb_append(id cb, const uint32_t *dw, uint32_t n)
{
	struct om_cb *c = ST(cb, K_CB);
	if (c == NULL || !cb_stream_room(c, n)) {
		return 0;
	}
	om_memcpy(c->dw + c->s.n, dw, (uint64_t)n * 4u);
	c->s.n += n;
	c->ndraws++;
	return 1;
}

uint32_t *
om_cb_stream(id cb, uint32_t *n, uint32_t *cap, uint32_t *nsteps)
{
	struct om_cb *c = ST(cb, K_CB);
	if (c == NULL || !cb_stream(c)) {
		return NULL;
	}
	*n = c->s.n;
	*cap = c->s.cap;
	*nsteps = c->nsteps + (c->nchunks << 16);       /* CPU steps: < 4096 (cb_add_step) */
	return c->dw;
}

int
om_cb_stream_next(id cb)
{
	struct om_cb *c = ST(cb, K_CB);
	return c != NULL && cb_stream_chain(c);
}

void
om_cb_stream_done(id cb, uint32_t n)
{
	struct om_cb *c = ST(cb, K_CB);
	if (c && c->dw && n <= c->s.cap) {
		c->s.n = n;
		c->ndraws++;
	}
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
	/* in the command buffer's resource list: synced before the GPU work
	 * if the CPU changed it (IOSurfaces: always), not read back */
	if (!res_gpu(r) || !cb_use_read(c, tex, r)) {
		cb_fail(c, "more than 512 textures/buffers/render targets that need sync in one command buffer (or no GPU memory)");
		return 0;
	}
	return 1;
}

int
om_cb_use_buffer(id cb, id buf)
{
	struct om_cb *c = ST(cb, K_CB);
	struct om_res *r = ST(buf, K_BUF);
	if (c == NULL || r == NULL) {
		return 0;
	}
	/* write-combined mapped buffers need nothing (the IB references them, render.c retains them);
	 * cached ones are cleaned and shadows copied before each GPU range */
	if (!res_gpu(r) || !cb_use_read(c, buf, r)) {
		cb_fail(c, "more than 512 textures/buffers/render targets that need sync in one command buffer (or no GPU memory)");
		return 0;
	}
	return 1;
}

int
om_cb_hold(id cb, id obj)
{
	struct om_cb *c = ST(cb, K_CB);
	struct om_res *r = ST(obj, K_TEX);
	if (r == NULL) {
		r = ST(obj, K_BUF);
	}
	if (c == NULL || r == NULL) {
		return 0;
	}
	if (!res_gpu(r) || !cb_hold(c, obj, r)) {
		cb_fail(c, "more than 512 textures/buffers/render targets that need sync in one command buffer (or no GPU memory)");
		return 0;
	}
	OM_PERF_ADD(holds, 1);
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
	if (k == g_cls[K_BLIT] || k == g_cls[K_DSS]) {  /* blit.c / surface.c: the label is the first member */
		return ST(self, k == g_cls[K_BLIT] ? K_BLIT : K_DSS);
	}
	if (k == g_cls[K_CENC] || k == g_cls[K_CPIPE]) {        /* compute.c: the label is the first member */
		return ST(self, k == g_cls[K_CENC] ? K_CENC : K_CPIPE);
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

/* -[OceanMTLDevice oceanSetLegacyCommits:(BOOL)] (private, for mtl-probe's
 * timing test): YES sends later command buffers down the M6-M9 path
 * (OGPU_SUBMIT inside -commit, once the asynchronous ones drained) and gives
 * later resources shadow copies; NO (default) the M10 path.
 * -oceanAsyncCommits says whether command buffers go asynchronously now. */
static void dev_oceanSetLegacyCommits(id self, SEL _cmd, BOOL on) { NOTE(self, _cmd); g_legacy = on ? 1 : 0; }
static BOOL dev_oceanAsyncCommits(id self, SEL _cmd) { NOTE(self, _cmd); return om_gpu_open(0) && om_async_ok() ? YES : NO; }
/* -[OceanMTLDevice oceanPerfCounters] (private, for mtl-probe): the live CPU counters (om_perf.h) */
static const void *dev_oceanPerfCounters(id self, SEL _cmd) { NOTE(self, _cmd); return om_perf_counters(); }

/* ------------------------------------------------------------ registration */

int
om_add(Class c, const char *sel, void *imp, const char *types)
{
	if (!class_addMethod(c, sel_registerName(sel), (IMP)imp, types)) {
		om_log("class_addMethod failed: ", sel);
		return 0;
	}
	return 1;
}

/*
 * -formattedDescription:(NSUInteger indent), the Metal objects' description
 * method. Metal's -[MTLRenderPipelineDescriptorInternal
 * formattedDescription:] puts the result for vertexFunction and
 * fragmentFunction into an NSArray literal: nil from the null sink raised
 * NSInvalidArgumentException on CoreAnimation's pipeline queue (boot 98:
 * create_pipeline_state logs [desc description] once global feature flag
 * 0x100000 is set; uncaught, std::terminate, abort). Every class of ours
 * answers with "NAME <Class: 0x...>" (NAME: the function name or label, if any).
 */
id
om_formattedDescription(id self, SEL _cmd, uint64_t indent)
{
	(void)_cmd;
	(void)indent;
	id d = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("description"));
	id pre = NULL;
	if (((BOOL (*)(id, SEL, SEL))objc_msgSend)(self, sel_registerName("respondsToSelector:"), sel_registerName("name"))) {
		pre = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("name"));
	}
	if (pre == NULL &&
	    ((BOOL (*)(id, SEL, SEL))objc_msgSend)(self, sel_registerName("respondsToSelector:"), sel_registerName("label"))) {
		pre = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("label"));
	}
	if (d == NULL) {
		d = OCEAN_CFSTR("<OceanMetal object>");
	}
	if (pre) {
		id sp = ((id (*)(id, SEL, id))objc_msgSend)(pre, sel_registerName("stringByAppendingString:"), OCEAN_CFSTR(" "));
		id r = sp ? ((id (*)(id, SEL, id))objc_msgSend)(sp, sel_registerName("stringByAppendingString:"), d) : NULL;
		if (r) {
			return r;
		}
	}
	return d;
}

void
om_adopt(Class c, const char *proto)
{
	Protocol *p = objc_getProtocol(proto);
	if (p) {
		(void)class_addProtocol(c, p);
	}
}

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
		ok &= om_add(c, "label", (void *)obj_label, "@16@0:8");
		ok &= om_add(c, "setLabel:", (void *)obj_setLabel, "v24@0:8@16");
		ok &= om_add(c, "device", (void *)obj_device, "@16@0:8");
		ok &= om_add(c, "forwardingTargetForSelector:", (void *)obj_forwardingTargetForSelector, "@24@0:8:16");
		ok &= om_add(c, "formattedDescription:", (void *)om_formattedDescription, "@24@0:8Q16");
		g_cls[k] = c;
	}
	Class c;

	c = g_cls[K_CB];         /* the rest of the command buffer: cmdbuf.c */
	ok &= om_add(c, "renderCommandEncoderWithDescriptor:", (void *)cb_renderCommandEncoderWithDescriptor, "@24@0:8@16");

	c = g_cls[K_RENC];
	ok &= om_add(c, "setRenderPipelineState:", (void *)enc_setRenderPipelineState, "v24@0:8@16");
	ok &= om_add(c, "drawPrimitives:vertexStart:vertexCount:", (void *)enc_draw3, "v40@0:8Q16Q24Q32");
	ok &= om_add(c, "drawPrimitives:vertexStart:vertexCount:instanceCount:", (void *)enc_draw4, "v48@0:8Q16Q24Q32Q40");
	ok &= om_add(c, "endEncoding", (void *)enc_endEncoding, "v16@0:8");
	ok &= om_add(c, "pushDebugGroup:", (void *)enc_debug_s, "v24@0:8@16");
	ok &= om_add(c, "insertDebugSignpost:", (void *)enc_debug_s, "v24@0:8@16");
	ok &= om_add(c, "popDebugGroup", (void *)enc_debug, "v16@0:8");
	ok &= om_add(c, "dealloc", (void *)enc_dealloc, "v16@0:8");
	om_adopt(c, "MTLRenderCommandEncoder");

	c = g_cls[K_BUF];
	ok &= om_add(c, "contents", (void *)buf_contents, "^v16@0:8");
	ok &= om_add(c, "length", (void *)buf_length, "Q16@0:8");
	ok &= om_add(c, "gpuAddress", (void *)buf_gpuAddress, "Q16@0:8");
	ok &= om_add(c, "resourceOptions", (void *)buf_options, "Q16@0:8");
	ok &= om_add(c, "storageMode", (void *)buf_storageMode, "Q16@0:8");
	ok &= om_add(c, "cpuCacheMode", (void *)buf_cpuCacheMode, "Q16@0:8");
	ok &= om_add(c, "allocatedSize", (void *)buf_allocatedSize, "Q16@0:8");
	ok &= om_add(c, "didModifyRange:", (void *)buf_didModifyRange, "v32@0:8{_NSRange=QQ}16");
	ok &= om_add(c, "setPurgeableState:", (void *)buf_setPurgeableState, "Q24@0:8Q16");
	ok &= om_add(c, "dealloc", (void *)res_dealloc, "v16@0:8");
	om_adopt(c, "MTLBuffer");

	/* K_TEX: surface.c */

	c = g_cls[K_PIPE];
	ok &= om_add(c, "dealloc", (void *)pipe_dealloc, "v16@0:8");
	om_adopt(c, "MTLRenderPipelineState");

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
	ok &= om_add(dev, "newBufferWithLength:options:", (void *)dev_newBufferWithLength, "@32@0:8Q16Q24");
	ok &= om_add(dev, "newBufferWithBytes:length:options:", (void *)dev_newBufferWithBytes, "@40@0:8r^v16Q24Q32");
	ok &= om_add(dev, "newRenderPipelineStateWithDescriptor:error:", (void *)dev_newRenderPipelineStateWithDescriptor,
	    "@32@0:8@16^@24");
	ok &= om_add(dev, "oceanOpenGPUWithTimeout:", (void *)dev_oceanOpenGPU, "B20@0:8I16");
	ok &= om_add(dev, "oceanSetLegacyCommits:", (void *)dev_oceanSetLegacyCommits, "v20@0:8B16");
	ok &= om_add(dev, "oceanAsyncCommits", (void *)dev_oceanAsyncCommits, "B16@0:8");
	ok &= om_add(dev, "oceanPerfCounters", (void *)dev_oceanPerfCounters, "^v16@0:8");
	ok &= om_add(dev, "oceanSetGMEM:", (void *)dev_oceanSetGMEM, "v20@0:8i16");
	ok &= om_add(dev, "oceanSetGMEMSmall:", (void *)dev_oceanSetGMEMSmall, "v20@0:8i16");
	ok &= om_add(dev, "oceanGMEMCounters:count:", (void *)dev_oceanGMEMCounters, "I28@0:8^Q16I24");
	ok &= om_tl_init(dev);  /* tiled.c: oceanSetTiled:, oceanTiledCounters:count: */
	ok &= om_tsc_init(dev); /* tscan.c: oceanSetTiledScanout:, oceanTiledScanoutCounters:count: */
	ok &= om_add(dev, "oceanSetGMEMFetchTest:", (void *)dev_oceanSetGMEMFetchTest, "v20@0:8I16");
	/* M8: libraries/functions, pipelines from the shader cache, samplers,
	 * render encoder state and draws (library.c, render.c) */
	ok &= om_m8_init(dev, g_cls[K_RENC]);
	/* queue + command buffer, blit encoder, textures (IOSurface ones too),
	 * depth-stencil state, CoreAnimation's device queries; after M8 so that
	 * its encoder methods win over surface.c's om_enc_hot fallbacks */
	ok &= om_cmdbuf_init(dev);
	ok &= om_blit_init(dev);
	ok &= om_compute_init(dev);     /* M11: compute pipelines and encoder (compute.c) */
	ok &= om_tile_init(dev);        /* tile shaders: explicit "not supported" answers (tile.c) */
	ok &= om_surface_init(dev);
	(void)om_perf_hooks(dev);       /* omperf.c: times the allocating / compiling methods above */
	return ok;
}

/* Called from -initWithAcceleratorPort: (not retained: the device lives as
 * long as the process). */
void
om_objects_set_device(id dev)
{
	g_device = dev;
	om_ca_runtime_pipelines();
}

/*
 * CoreAnimation's generic pipelines (CA_FORCE_GENERIC_SHADERS, and its
 * stand-in while a specialised pipeline compiles) come only from the AGX
 * pipeline library: CA::OGL::MetalContext::create_pipeline_state returns nil
 * for a spec with the generic bit (Spec +0xd bit 2, set by
 * Pipeline::Spec::get_generic) when load_pipeline_state finds nothing and the
 * context's feature flags (+0x1e0) lack 0x100000; MetalContext::draw then
 * fails the assertion "pipeline && pipeline->is_complete ()" (get_pipeline,
 * ogl-metal.mm line 6455) and backboardd aborts: boot 94, before any
 * pipeline call reached us. With 0x100000 (the flag that also makes CA log
 * each shader compile) the generic set is compiled from default.metallib
 * like any other (our cache has fixed_frag_lph_cpf generic A1/A2/A3 and
 * fixed_vert_lph_gen). The context ORs CARenderGetGlobalFeatureFlags() into
 * +0x1e0 in new_metal_context and again in EAGLServer::renderer after it,
 * both after our device exists and after its newCommandQueue, so setting the
 * global flag here (and at newCommandQueue, in case something reset it) is
 * in time. Only where QuartzCore is loaded; OCEANMETAL_CA_RUNTIME_PIPELINES=0
 * turns it off.
 */
#define CA_FEATURE_RUNTIME_PIPELINES 0x100000u

void
om_ca_runtime_pipelines(void)
{
	static int logged;
	const char *e = getenv("OCEANMETAL_CA_RUNTIME_PIPELINES");
	if (e && e[0] == '0' && e[1] == 0) {
		return;
	}
	uint32_t (*get)(void) = (uint32_t (*)(void))dlsym(RTLD_DEFAULT, "CARenderGetGlobalFeatureFlags");
	void (*set)(uint32_t) = (void (*)(uint32_t))dlsym(RTLD_DEFAULT, "CARenderSetGlobalFeatureFlags");
	if (get == NULL || set == NULL) {
		return;         /* no QuartzCore in this process */
	}
	uint32_t f = get();
	if (f & CA_FEATURE_RUNTIME_PIPELINES) {
		return;
	}
	set(f | CA_FEATURE_RUNTIME_PIPELINES);
	if (!logged) {
		logged = 1;
		logf2("CoreAnimation: global feature flags ", "", f, " -> ", f | CA_FEATURE_RUNTIME_PIPELINES);
		om_log("CoreAnimation: 0x100000 = compile pipelines at run time (generic sets included; "
		       "no AGX pipelinelib here); OCEANMETAL_CA_RUNTIME_PIPELINES=0 turns it off", NULL);
	}
}
