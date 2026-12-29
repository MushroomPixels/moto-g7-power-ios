/*
 * OceanMetal textures as CoreAnimation uses them (docs/metal-ca-compositing.md
 * sections 1.2, 1.4, 1.7 and checklist items 1, 5, 7):
 *   - newTextureWithDescriptor: for 1D/2D/2D-array/cube/3D textures, most
 *     uncompressed formats and mipmaps (CPU copy laid out by om_tex_layout);
 *   - newTextureWithDescriptor:iosurface:plane: (display surfaces and layer
 *     contents): the texture's CPU copy IS the IOSurface plane;
 *   - newTextureWithBytesNoCopy:length:descriptor:deallocator: (copies, and
 *     calls the deallocator when the texture goes away);
 *   - replaceRegion:/getBytes: with levels, slices and bytesPerImage;
 *   - texture views (newTextureViewWithPixelFormat:...), setPurgeableState:,
 *     setOwnerWithIdentity:, iosurface/iosurfacePlane/parentTexture/...;
 *   - depth-stencil state objects (accepted, no depth buffer is ever used);
 *   - the device queries CoreAnimation reads (registryID is oceanmetal.c's);
 *   - the render encoder selectors CoreAnimation caches with
 *     methodForSelector: (om_enc_hot, see om_obj.h).
 *
 * IOSurface memory. With /dev/oceangpu API 2 the surface is imported
 * (OGPU_IMPORT by IOSurface id): the GPU renders into and samples the
 * surface's own pages, and a commit only does cache maintenance (OGPU_SYNC
 * clean before the GPU work, invalidate after GPU writes). API 3 with
 * oceansmmu=1 imports scattered surfaces too (through the SMMU VA window),
 * and cmdbuf.c lists the import in OGPU_SUBMIT2 so that the kernel does the
 * clean before the GPU work (only the invalidate after it stays here). An
 * API 2 kernel only imports physically contiguous surfaces (ENOTSUP
 * otherwise, EBUSY for a second import of the same memory). Then, and on
 * API 1 kernels, the
 * texture gets an ordinary GPU buffer and each commit copies the plane in
 * (OGPU_WRITE from the surface's CPU mapping, under IOSurfaceLock) before
 * the GPU work and back out (OGPU_READ) after the GPU wrote it. That copy
 * goes away once the kernel maps scattered surfaces (docs/gpu-uapi.md,
 * "Design for CoreAnimation presentation"; K1 in metal-ca-compositing.md);
 * nothing outside om_surf_gpu/om_surf_sync changes then.
 *
 * Planes (docs/metal-ca-compositing.md "IOSurface planes and formats"): one
 * texture per plane, at the plane's offset inside the import (the kernel maps
 * the whole surface), with the plane's width, height and bytesPerRow. A plane
 * whose bytesPerRow is not a multiple of 64 is repacked into a GPU copy with
 * a 64-byte-multiple pitch (om_res.gpitch; sampling only), one whose base is
 * not 64-byte aligned inside the import is copied with its own pitch
 * (om_surfplan.h).
 *
 * Other textures (M10): the texture's CPU view is its GPU memory, mapped
 * write-back (res_backing in objects.c); a shadow copy on API 1 kernels.
 *
 * Layout of a texture's CPU copy (and GPU copy): level 0 first, then level
 * 1, ...; inside a level its images (array layers, cube faces, 3D slices) one
 * after another, each level_pitch[level] * level_rows[level] bytes. Each
 * level is in fd5's linear layout, as objects.c used for 2D textures and
 * render.c's texture descriptors expect: the pitch is the width aligned to
 * 64 pixels, the rows are padded to a multiple of 32 (the sampler
 * over-fetches). An IOSurface plane keeps its own bytesPerRow and height
 * (its GPU copy is padded instead). A render pass draws into the image
 * (level, slice / depth plane) its colour attachment names (objects.c).
 *
 * SPDX-License-Identifier: MIT
 */
#include "om_obj.h"
#include "om_surfplan.h"
#include "omlife.h"
#include "om_calimits.h"
#include "ocean_a5xx_emit.h"

/* ------------------------------------------------------------ formats, layout */

uint32_t
om_format_bpp(uint64_t f)
{
	if (f == 1 || (f >= 10 && f <= 14) || f == 253) {
		return 1;       /* A8, R8*, Stencil8 */
	}
	if ((f >= 20 && f <= 25) || (f >= 30 && f <= 34) || (f >= 40 && f <= 43) || f == 250) {
		return 2;       /* R16*, RG8*, 16-bit packed, Depth16 */
	}
	if ((f >= 53 && f <= 55) || (f >= 60 && f <= 65) || (f >= 70 && f <= 75) || f == 80 || f == 81 ||
	    (f >= 90 && f <= 94) || f == 252 || f == 255 || f == 554 || f == 555) {
		return 4;       /* R32*, RG16*, RGBA8*, BGRA8*, 10-bit and shared-exponent, Depth32F, D24S8, BGR10_XR */
	}
	if ((f >= 103 && f <= 105) || (f >= 110 && f <= 115) || f == 260 || f == 552 || f == 553) {
		return 8;       /* RG32*, RGBA16*, D32S8, BGRA10_XR */
	}
	if (f >= 123 && f <= 125) {
		return 16;      /* RGBA32* */
	}
	return 0;               /* compressed, YCbCr, unknown */
}

/* Colour attachments: every format of the emitter's table (tools/metalsh
 * oa5_color_format: RGBA8/BGRA8 and their sRGB forms, RGBA16Float,
 * RGBA32Float, R8, A8, RG8, R16Float, RG16Float, R32Float, B5G6R5, BGR5A1,
 * RGB10A2, BGR10A2), any level and slice of a 2D, 2D array, cube or 3D
 * texture whose rows are a multiple of 64 bytes (objects.c checks the
 * level the render pass picks). Not: the XR formats (550-555), YCbCr,
 * depth/stencil, MSAA. */
static void
set_rt(struct om_res *r)
{
	struct oa5_color_fmt cf;
	int fmt_ok = oa5_color_format((uint32_t)r->fmt, &cf) == 0 && !cf.is_int;
	r->swap = fmt_ok ? cf.swap : 0;
	r->rt_ok = fmt_ok && cf.cpp == om_bpp(r) &&
	    (r->type == MTL_TEX_2D || r->type == MTL_TEX_2DARRAY || r->type == MTL_TEX_CUBE || r->type == MTL_TEX_3D) &&
	    (r->pitch & 63) == 0 && r->pitch >= r->w * cf.cpp;
}

int
om_tex_layout(struct om_res *r, uint32_t pitch0)
{
	uint32_t bpp = om_format_bpp(r->fmt);
	uint32_t levels = r->levels ? r->levels : 1;
	if (bpp == 0 || levels > OM_MAXLEVELS || r->w == 0 || r->ht == 0) {
		return 0;
	}
	r->bpp = bpp;
	r->levels = levels;
	uint64_t off = 0;
	for (uint32_t l = 0; l < levels; l++) {
		uint64_t w = om_lvl(r->w, l), h = om_lvl(r->ht, l);
		int own = l == 0 && pitch0;     /* IOSurface plane: its bytesPerRow and height */
		uint64_t pitch = own ? pitch0 : ((w + 63) & ~63ull) * bpp;
		uint64_t rows = own ? h : (h + 31) & ~31ull;
		r->level_pitch[l] = (uint32_t)pitch;
		r->level_rows[l] = (uint32_t)rows;
		r->level_off[l] = off;
		off += pitch * rows * om_images(r, l);
		if (off > OD_MAXSIZE_GUESS) {
			return 0;
		}
	}
	r->pitch = r->level_pitch[0];
	r->len = off;
	set_rt(r);
	return 1;
}

uint8_t *
om_tex_ptr(struct om_res *r, uint32_t level, uint32_t slice, uint64_t x, uint64_t y)
{
	if (r == NULL || r->cpu == NULL || level >= r->levels || slice >= om_images(r, level) ||
	    x >= om_lvl(r->w, level) || y >= om_lvl(r->ht, level)) {
		return NULL;
	}
	return r->cpu + r->level_off[level] + ((uint64_t)slice * r->level_rows[level] + y) * r->level_pitch[level] +
	    x * om_bpp(r);
}

/* ------------------------------------------------------------ newTextureWithDescriptor: */

struct tdesc {
	uint64_t type, fmt, w, h, depth, mips, samples, layers, usage, options;
};

static void
read_desc(id desc, struct tdesc *d)
{
	d->type = msg_u64(desc, "textureType");
	d->fmt = msg_u64(desc, "pixelFormat");
	d->w = msg_u64(desc, "width");
	d->h = msg_u64(desc, "height");
	d->depth = msg_u64(desc, "depth");
	d->mips = msg_u64(desc, "mipmapLevelCount");
	d->samples = msg_u64(desc, "sampleCount");
	d->layers = msg_u64(desc, "arrayLength");
	d->usage = msg_u64(desc, "usage");
	d->options = msg_u64(desc, "resourceOptions");
}

static void
put_desc(struct line *l, const char *what, const struct tdesc *d)
{
	put_s(l, what);
	put_s(l, " type ");
	put_u(l, d->type);
	put_s(l, " format ");
	put_u(l, d->fmt);
	put_s(l, " ");
	put_u(l, d->w);
	put_s(l, "x");
	put_u(l, d->h);
	if (d->depth > 1 || d->layers > 1) {
		put_s(l, "x");
		put_u(l, d->depth > 1 ? d->depth : d->layers);
	}
	put_s(l, " mips ");
	put_u(l, d->mips);
	put_s(l, " usage ");
	put_x(l, d->usage);
}

static uint32_t g_ntexlog;

/* A texture state from a descriptor, without memory; NULL (logged) when not supported. */
static struct om_res *
tex_state(const struct tdesc *d, const char *what)
{
	uint64_t maxdim = d->w > d->h ? d->w : d->h;
	if (d->type == MTL_TEX_3D && d->depth > maxdim) {
		maxdim = d->depth;
	}
	uint32_t maxmips = 1;
	while ((maxdim >> maxmips) != 0) {
		maxmips++;
	}
	int ok = (d->type == MTL_TEX_1D || d->type == MTL_TEX_1DARRAY || d->type == MTL_TEX_2D || d->type == MTL_TEX_2DARRAY ||
		     d->type == MTL_TEX_CUBE || d->type == MTL_TEX_3D) &&
	    om_format_bpp(d->fmt) && d->w >= 1 && d->h >= 1 && d->w <= 16384 && d->h <= 16384 && d->samples <= 1 &&
	    d->mips <= maxmips && (d->type == MTL_TEX_3D || d->depth <= 1) &&
	    ((d->type != MTL_TEX_1D && d->type != MTL_TEX_1DARRAY) || d->h == 1) && d->layers <= 2048;
	/* the XR10 formats (552-555) cannot be colour attachments (no A5xx RB format): nil for a
	 * MTLTextureUsageRenderTarget texture, as for 550, so that CoreAnimation's warmup skips them
	 * instead of failing its whole command buffer */
	int xr_rt = d->fmt >= 552 && d->fmt <= 555 && (d->usage & 4);
	ok = ok && !xr_rt;
	struct om_res *r = ok ? calloc(1, sizeof(*r)) : NULL;
	if (r) {
		r->is_tex = 1;
		r->w = (uint32_t)d->w;
		r->ht = (uint32_t)d->h;
		r->fmt = d->fmt;
		r->type = (uint32_t)d->type;
		r->depth = d->type == MTL_TEX_3D ? (uint32_t)(d->depth ? d->depth : 1) : 1;
		uint64_t n = d->layers ? d->layers : 1;
		r->layers = (uint32_t)(d->type == MTL_TEX_CUBE ? 6 * n : (d->type == MTL_TEX_1DARRAY || d->type == MTL_TEX_2DARRAY) ? n : 1);
		r->levels = (uint32_t)(d->mips ? d->mips : 1);
		r->usage = d->usage;
		r->options = d->options;
		r->purgeable = 2;
		if (!om_tex_layout(r, 0)) {
			free(r);
			r = NULL;
		}
	}
	if (g_ntexlog < 64 || r == NULL) {
		g_ntexlog++;
		struct line l;
		line_begin(&l);
		put_desc(&l, what, d);
		if (r == NULL && (d->fmt == 550 || d->fmt == 551)) {
			/* RGB10A8_2P_XR10(_sRGB): two planes (RGB10 XR + A8), CoreAnimation's CIF10 format.
			 * warmup_shaders asks for it when CADeviceUseCIF10 (a device-model gate, not a
			 * Metal query) and skips a nil texture; create_surface checks
			 * supportsExtendedXR10Formats (NO) first. */
			put_s(&l, ": not supported (two-plane XR10 format; CoreAnimation's warmup skips it): nil");
		} else if (r == NULL && xr_rt) {
			put_s(&l, ": not supported as a render target (XR10 format, no A5xx colour format): nil");
		} else if (r == NULL) {
			put_s(&l, ": not supported (uncompressed formats, 1 sample, <= 16 MB with all levels): nil");
		} else {
			put_s(&l, " pitch ");
			put_u(&l, r->pitch);
			put_s(&l, " bytes ");
			put_u(&l, r->len);
		}
		line_emit(&l);
	}
	return r;
}

static id
dev_newTextureWithDescriptor(id self, SEL _cmd, id desc)
{
	NOTE(self, _cmd);
	if (desc == NULL) {
		return NULL;
	}
	struct tdesc d;
	read_desc(desc, &d);
	struct om_res *r = tex_state(&d, "newTextureWithDescriptor:");
	if (r == NULL) {
		return NULL;
	}
	/* M10: GPU memory mapped write-back (getBytes:, CPU blits and mipmaps read it), synced
	 * by cmdbuf.c around the GPU work; a shadow copy without API 2 */
	if (!res_backing(r, NULL, 1)) {
		free(r);
		return NULL;
	}
	return om_create(K_TEX, r);
}

/* ------------------------------------------------------------ IOSurface textures */

static uint32_t g_nsurflog, g_import_fail_logged, g_base_fail_logged;

/*
 * Swap-surface lifetime check (boot 108, docs/m9-bringup.md section 13): with backboardd on the
 * GPU, CoreAnimation renders into a new 720x1520 IOSurface nearly every frame and the kernel's
 * wired memory grew by one surface (5.5 MB) per frame until the phone had 30 MB left and CA
 * stalled. For each render-target IOSurface texture the driver drops, this records whether
 * anyone else in the process still retains the IOSurface (CFGetRetainCount > 1: CA's pool keeps
 * it), and looks the id up again 16 render-target imports (frames) later, when CA's own free
 * list (5 frames) has let go: a lookup that still finds it is a leak. A looked-up object only our
 * lookup retains points at the kernel (display hold, GPU import, a user count); more retains, at
 * CA's swap-buffer pool. One IOSurfaceLookup per released swap surface; OCEANMETAL_SURFLEAK=0
 * turns it off.
 */
typedef long CFIndex;
CFIndex CFGetRetainCount(CFTypeRef cf);
IOSurfaceRef IOSurfaceLookup(uint32_t csid);
#define SURFLEAK_RING 32
#define SURFLEAK_DELAY 16       /* render-target imports between the release and the lookup */
static struct {
	int on;                 /* -1 unread */
	uint32_t ids[SURFLEAK_RING], due[SURFLEAK_RING], n;
	uint64_t imports, released, held_by_process, checked, leaked, kernel_only;
	uint32_t logged;
} g_sl = { -1, { 0 }, { 0 }, 0, 0, 0, 0, 0, 0, 0, 0 };
static os_unfair_lock g_sl_lock;       /* zero: unlocked */

static int
surfleak_on(void)
{
	if (g_sl.on < 0) {
		const char *e = getenv("OCEANMETAL_SURFLEAK");
		g_sl.on = !(e && e[0] == '0');
	}
	return g_sl.on;
}

static int
surfleak_tracked(const struct om_res *r)
{
	return (r->usage & 4) && (uint64_t)r->pitch * r->ht >= (1u << 20);  /* render target, >= 1 MB */
}

static void
surfleak_summary(void)
{
	logf2("swap surfaces: render-target IOSurface textures imported / released", " ", g_sl.imports, " / ",
	    g_sl.released);
	logf2("swap surfaces: at the texture's release still retained elsewhere in this process", " ",
	    g_sl.held_by_process, ", looked up again 16 frames later: ", g_sl.checked);
	logf2("swap surfaces: still alive 16 frames after the texture's release (leaked)", " ", g_sl.leaked,
	    ", of them retained by nobody but our lookup (kernel side): ", g_sl.kernel_only);
}

/* at a texture's release, before its CFRelease */
static void
surfleak_release(const struct om_res *r)
{
	if (!surfleak_on() || !surfleak_tracked(r)) {
		return;
	}
	CFIndex rc = CFGetRetainCount(r->surf) - om_life_holds(r->surf);       /* not the import cache's own */
	os_unfair_lock_lock(&g_sl_lock);
	g_sl.released++;
	g_sl.held_by_process += rc > 1;
	uint32_t i = g_sl.n++ % SURFLEAK_RING;
	g_sl.ids[i] = IOSurfaceGetID(r->surf);
	g_sl.due[i] = (uint32_t)g_sl.imports + SURFLEAK_DELAY;
	int sum = (g_sl.released & 63) == 0;
	os_unfair_lock_unlock(&g_sl_lock);
	if (sum) {
		surfleak_summary();
	}
}

/* at each render-target IOSurface import: look up ids released SURFLEAK_DELAY imports ago */
static void
surfleak_import(const struct om_res *r)
{
	if (!surfleak_on() || !surfleak_tracked(r)) {
		return;
	}
	uint32_t check[SURFLEAK_RING], nc = 0;
	os_unfair_lock_lock(&g_sl_lock);
	g_sl.imports++;
	for (uint32_t i = 0; i < SURFLEAK_RING; i++) {
		if (g_sl.ids[i] && (int32_t)((uint32_t)g_sl.imports - g_sl.due[i]) >= 0) {
			check[nc++] = g_sl.ids[i];
			g_sl.ids[i] = 0;
		}
	}
	os_unfair_lock_unlock(&g_sl_lock);
	for (uint32_t i = 0; i < nc; i++) {
		IOSurfaceRef s = IOSurfaceLookup(check[i]);
		os_unfair_lock_lock(&g_sl_lock);
		g_sl.checked++;
		int log = 0;
		CFIndex rc = s ? CFGetRetainCount(s) : 0;
		if (s) {
			g_sl.leaked++;
			g_sl.kernel_only += rc <= 1;
			log = g_sl.logged < 4;
			g_sl.logged += log;
		}
		os_unfair_lock_unlock(&g_sl_lock);
		if (s) {
			if (log) {
				logf2("swap surfaces: IOSurface still alive 16 frames after its texture was released (its memory "
				      "stays wired)", "; id ", check[i], ", retain count of the looked-up object ", (uint64_t)rc);
			}
			CFRelease(s);   /* our lookup's reference */
		}
	}
}

static void scan_release(struct om_res *r, int all);

static void
surf_destroy(struct om_res *r)
{
	if (r->scan_h || r->scan_shadow) {
		os_unfair_lock_lock(&g_gpu_lock);
		scan_release(r, 1);     /* the display surface's import, the shadow's (r->h) */
		os_unfair_lock_unlock(&g_gpu_lock);
	}
	if (r->scan_shadow) {
		CFRelease(r->scan_shadow);
		r->scan_shadow = NULL;
	}
	if (r->h && (r->import || r->gen == g_gpu_gen)) {     /* prompt: the import's handle is one of 256 for everyone */
		os_unfair_lock_lock(&g_gpu_lock);
		if (r->import) {
			om_life_unimport(r->surf, r->h, r->gen);        /* life.c: idle in the import cache, or freed */
		} else {
			gpu_free(r->h);
		}
		os_unfair_lock_unlock(&g_gpu_lock);
		r->h = 0;
	}
	if (r->surf) {
		surfleak_release(r);
		CFRelease(r->surf);
	}
	free(r->stage);
	r->stage = NULL;
	/* r->surf stays set: res_destroy then frees only the state, not the plane */
}

/*
 * Bytes from the plane's start the GPU may touch in a zero-copy import
 * (docs/metal-m10.md "Imported surfaces: nothing written past the last row"): the last row ends at (ht - 1) * pitch +
 * w * bpp, rounded up to the 64-byte line the CCU / UCHE move. Both PM4
 * emitters (om_pm4.h, tools/metalsh/ocean_a5xx_emit.c) render in sysmem
 * BYPASS mode (CP_SET_RENDER_MODE BYPASS, RB_CNTL BYPASS): no GMEM bins and
 * no resolve blits, the RB writes covered pixels straight to the MRT, and
 * the window scissor and RB_RESOLVE_CNTL_1/2 are (0,0)-(w-1,h-1) of the
 * render target, with screen and viewport scissors clamped inside it. So no
 * whole-tile write past row h-1 exists on this path (the 64 spare rows
 * SweetSurface gives gpu=1 surfaces are for the GMEM resolve of other
 * drivers). This check keeps it that way if w/ht/pitch and the surface ever
 * disagree: an import too small for the footprint takes the copy path (its
 * GPU buffer is padded to a multiple of 32 rows).
 */
static uint64_t
surf_footprint(const struct om_res *r)
{
	uint64_t last = (uint64_t)r->pitch * (r->ht - 1) + (((uint64_t)r->w * om_bpp(r) + 63) & ~63ull);
	return last > r->len ? last : r->len;
}

/* ------------------------------------------------------------ the display's scanout memory */

/*
 * Boot 119 (Control Center with two full-width black bands in the screenshot):
 * backboardd's swap chain alternates IOSurface 7 and IOSurface 1 ("OCEAN GPU:
 * swap: surface 1 ..."), and IOSurface 1 is the IOMobileFramebuffer layer-0
 * default surface, which AppleCLCD made over the boot framebuffer ("SWEET FB:
 * AppleCLCD 720x1520 stride 2880 at 0x90001000, default surface 1"): the
 * memory the panel scans (no MDP: LK's video-mode pipe reads it) and the one
 * the USB screenshot reads. A frame rendered into it in place is on the panel
 * while the GPU draws it: the clear, the layers one after another, the blurred
 * backdrop and the modules last. Home screen frames (~12 ms on the GPU) hid
 * that; Control Center frames take ~70 ms, so every other frame showed the
 * half-drawn surface for most of its time (the screenshot, read row by row over
 * 0.8 s, caught it twice: black wallpaper rows, then rows of the frame half
 * composited, then the finished frame). The kernel's copies of surface 7's
 * frames into the same memory also raced the GPU drawing the next frame there.
 *
 * So that surface is never a render target: its textures render into a
 * private copy (cached mapping; CPU readers such as the backdrop's
 * copyFromTexture: and getBytes: see it after the usual invalidate), and only
 * finished frames go into the surface ("publish"). Which surface that is: the
 * default surface of IOMobileFramebufferGetMainDisplay, looked up once through
 * dlsym (only in a process that has IOMobileFramebuffer loaded: backboardd),
 * or OCEANMETAL_SCANOUT=N (that IOSurface id), OCEANMETAL_SCANOUT=0: off
 * (render in place as before, for comparison).
 *
 * The private copy is an IOSurface of our own, imported (its pages mapped
 * through the SMMU: outside the kernel's 128 MB OGPU_ALLOC pool, nothing
 * contiguous needed); an OGPU_ALLOC only if that fails. Boot 123 had it as a
 * 4.7 MB OGPU_ALLOC, and Control Center's 4.7 MB backdrop textures then failed
 * with ENOMEM 16 times, each after up to 100 ms of om_life_relief waiting.
 *
 * Publishing, OCEANMETAL_SCANOUT_PUBLISH=gpu (the default) or =cpu:
 * - gpu: the surface is imported too, but only ever written by one 2D-engine
 *   blit (blit.c om_blit_publish, om_blit2d.h) of the whole private copy, which
 *   -commit appends after all other GPU work of the command buffer that drew
 *   the frame (cmdbuf.c). The import is in that command buffer's SUBMIT2 list
 *   as written: the kernel's surface fence makes SwapEnd wait for the blit,
 *   and -commitAndWaitUntilSubmitted may return once queued again (as before
 *   boot 119). Cost: the blit's GPU time (timed: two timestamps), no CPU copy;
 *   at retirement an OGPU_SYNC invalidate of the surface for CPU readers of the
 *   IOSurface itself (timed).
 * - cpu (boot 123's way, for comparison; also the fallback when the surface
 *   cannot be imported or the blit not emitted): the command buffer's
 *   retirement copies the finished frame into the plane (om_surf_publish, a
 *   4.4 MB memcpy plus a cache clean; boot 123: avg 12.6 ms, max 60 ms, on the
 *   completion thread under the scheduler lock), before -waitUntilCompleted
 *   returns and CoreAnimation's SwapEnd.
 */
static uint32_t g_scanout_id = ~0u;     /* ~0u: not looked up yet; 0: none */
static int g_scan_gpu = -1;             /* OCEANMETAL_SCANOUT_PUBLISH: 1 gpu, 0 cpu, -1 not read yet */
/* publish statistics: CPU copies (host ticks); GPU blits (GPU ticks at 19.2 MHz, host ticks of the
 * emit at commit and of the invalidate at retirement, blits without timestamps); blits not emitted
 * (CPU copy instead); failed command buffers */
static uint32_t g_scan_ncpu, g_scan_ngpu, g_scan_nfall, g_scan_nfailed, g_scan_logged, g_scan_nbad_ts;
/* OCEANMETAL_SCANOUT_DIRTY: GPU publishes of a rectangle only, and the pixels all GPU publishes copied */
static uint32_t g_scan_npart;
static uint64_t g_scan_px;
static uint64_t g_scan_ticks, g_scan_max_ticks;
static uint64_t g_scan_gpu_ticks, g_scan_gpu_max, g_scan_emit_ticks, g_scan_inval_ticks, g_scan_inval_max;

/* OCEANMETAL_SCANOUT_PUBLISH: 1 gpu (default), 0 cpu */
static int
om_scan_gpu(void)
{
	int v = __atomic_load_n(&g_scan_gpu, __ATOMIC_RELAXED);
	if (v < 0) {
		const char *e = getenv("OCEANMETAL_SCANOUT_PUBLISH");
		v = !(e && e[0] == 'c' && e[1] == 'p' && e[2] == 'u' && e[3] == 0);
		__atomic_store_n(&g_scan_gpu, v, __ATOMIC_RELAXED);
	}
	return v;
}

/*
 * OCEANMETAL_SCANOUT_DIRTY (default 1; 0: always the whole frame): the GPU publish copies only the
 * rectangle the command buffer wrote of the private copy (cmdbuf.c: the union of its draws'
 * viewport-and-scissor rectangles; all of it for a clear, a GMEM pass, any blit or compute write,
 * CPU writes since the last clean, a fresh private copy). Why the panel is right outside it: the
 * panel's memory holds the last frame CA showed, ours (published) or another swap surface's (the
 * kernel's present copy); CA redraws in a surface everything that changed since that surface was
 * last drawn (its damage), so outside the rectangle the private copy, the last frame shown and the
 * new frame are the same. Without CA's dirty regions (M9_DIRTY_REGIONS) its draws cover the whole
 * surface and nothing changes; with them typing, the clock and small animations publish a few
 * kilopixels instead of 1094.
 */
static int g_scan_dirty = -1;
static int
om_scan_dirty_on(void)
{
	int v = __atomic_load_n(&g_scan_dirty, __ATOMIC_RELAXED);
	if (v < 0) {
		const char *e = getenv("OCEANMETAL_SCANOUT_DIRTY");
		v = !(e && e[0] == '0' && e[1] == 0);
		__atomic_store_n(&g_scan_dirty, v, __ATOMIC_RELAXED);
	}
	return v;
}

typedef int (*iomfb_main_fn)(void **fb);
typedef int (*iomfb_default_fn)(void *fb, int layer, IOSurfaceRef *surface);

uint32_t
om_scanout_id(void)
{
	uint32_t id = __atomic_load_n(&g_scanout_id, __ATOMIC_ACQUIRE);
	if (id != ~0u) {
		return id;
	}
	const char *e = getenv("OCEANMETAL_SCANOUT"), *how;
	uint64_t v = 0;
	id = 0;
	if (e && e[0] == '0' && e[1] == 0) {
		how = "off (OCEANMETAL_SCANOUT=0): rendered in place";
	} else if (e && e[0] >= '1' && e[0] <= '9') {
		for (; *e >= '0' && *e <= '9' && v < 0xffffffffull; e++) {
			v = v * 10 + (uint64_t)(*e - '0');
		}
		id = v < 0xffffffffull ? (uint32_t)v : 0;
		how = "OCEANMETAL_SCANOUT";
	} else {
		iomfb_main_fn gm = (iomfb_main_fn)dlsym(RTLD_DEFAULT, "IOMobileFramebufferGetMainDisplay");
		iomfb_default_fn gd = (iomfb_default_fn)dlsym(RTLD_DEFAULT, "IOMobileFramebufferGetLayerDefaultSurface");
		void *fb = NULL;
		IOSurfaceRef s = NULL;  /* not released: the framework's (one reference at most) */
		if (gm == NULL || gd == NULL) {
			how = "none (IOMobileFramebuffer not loaded in this process)";
		} else if (gm(&fb) != 0 || fb == NULL) {
			how = "none (IOMobileFramebufferGetMainDisplay failed)";
		} else if (gd(fb, 0, &s) != 0 || s == NULL) {
			how = "none (no layer-0 default surface)";
		} else {
			id = IOSurfaceGetID(s);
			how = "IOMobileFramebuffer main display, layer-0 default surface";
		}
	}
	uint32_t want = ~0u;
	if (__atomic_compare_exchange_n(&g_scanout_id, &want, id, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		struct line l;
		line_begin(&l);
		put_s(&l, "display scanout surface: ");
		put_s(&l, how);
		if (id) {
			put_s(&l, ": IOSurface ");
			put_u(&l, id);
			put_s(&l, om_scan_gpu() ? " (drawn into a private copy, published by a GPU blit at the end of the command "
						  "buffer that drew it; OCEANMETAL_SCANOUT_PUBLISH=cpu: by CPU copy)"
						: " (drawn into a private copy, published by CPU copy when the command buffer is "
						  "done: OCEANMETAL_SCANOUT_PUBLISH=cpu)");
		}
		line_emit(&l);
		return id;
	}
	return want;            /* another thread looked it up first */
}

/* private (mtl-probe): IOSurface ID is the scanout surface for textures made from now on (0: none) */
void
om_scanout_set(uint32_t id)
{
	__atomic_store_n(&g_scanout_id, id, __ATOMIC_RELEASE);
}

/* host ticks -> us */
static uint64_t
scan_us(uint64_t ticks)
{
	struct mach_timebase_info tb;
	(void)mach_timebase_info(&tb);
	if (tb.denom == 0) {
		tb.numer = tb.denom = 1;
	}
	return ticks * tb.numer / tb.denom / 1000;
}

/* the publish line, after the 1st, 16th, 128th and then every 512th publish (64 lines at most) */
static void
scan_log(uint32_t n, uint32_t sid)
{
	if (!(n == 1 || n == 16 || n == 128 || n % 512 == 0) || __atomic_fetch_add(&g_scan_logged, 1, __ATOMIC_RELAXED) >= 64) {
		return;
	}
	uint32_t ng = __atomic_load_n(&g_scan_ngpu, __ATOMIC_RELAXED), nc = __atomic_load_n(&g_scan_ncpu, __ATOMIC_RELAXED);
	struct line l;
	line_begin(&l);
	put_s(&l, "display scanout surface: published ");
	put_u(&l, n);
	put_s(&l, " finished frame(s) into IOSurface ");
	put_u(&l, sid);
	put_s(&l, ": GPU blit ");
	put_u(&l, ng);
	if (ng) {
		/* GPU ticks at 19.2 MHz: us = ticks * 10 / 192 */
		put_s(&l, " (GPU avg ");
		put_u(&l, __atomic_load_n(&g_scan_gpu_ticks, __ATOMIC_RELAXED) / ng * 10 / 192);
		put_s(&l, " us, max ");
		put_u(&l, __atomic_load_n(&g_scan_gpu_max, __ATOMIC_RELAXED) * 10 / 192);
		put_s(&l, " us; CPU: emit avg ");
		put_u(&l, scan_us(__atomic_load_n(&g_scan_emit_ticks, __ATOMIC_RELAXED) / ng));
		put_s(&l, " us, invalidate avg ");
		put_u(&l, scan_us(__atomic_load_n(&g_scan_inval_ticks, __ATOMIC_RELAXED) / ng));
		put_s(&l, " us, max ");
		put_u(&l, scan_us(__atomic_load_n(&g_scan_inval_max, __ATOMIC_RELAXED)));
		put_s(&l, " us; untimed ");
		put_u(&l, __atomic_load_n(&g_scan_nbad_ts, __ATOMIC_RELAXED));
		put_s(&l, ")");
	}
	put_s(&l, ", CPU copy ");
	put_u(&l, nc);
	if (nc) {
		put_s(&l, " (copy avg ");
		put_u(&l, scan_us(__atomic_load_n(&g_scan_ticks, __ATOMIC_RELAXED) / nc));
		put_s(&l, " us, max ");
		put_u(&l, scan_us(__atomic_load_n(&g_scan_max_ticks, __ATOMIC_RELAXED)));
		put_s(&l, " us)");
	}
	if (ng) {
		put_s(&l, "; dirty rectangles ");
		put_u(&l, __atomic_load_n(&g_scan_npart, __ATOMIC_RELAXED));
		put_s(&l, " of ");
		put_u(&l, ng);
		put_s(&l, ", avg ");
		put_u(&l, __atomic_load_n(&g_scan_px, __ATOMIC_RELAXED) / ng / 1000u);
		put_s(&l, om_scan_dirty_on() ? " kpx a publish (OCEANMETAL_SCANOUT_DIRTY=0: whole frames)"
					     : " kpx a publish (OCEANMETAL_SCANOUT_DIRTY=0)");
	}
	put_s(&l, "; blits not emitted (CPU copy instead) ");
	put_u(&l, __atomic_load_n(&g_scan_nfall, __ATOMIC_RELAXED));
	put_s(&l, ", failed command buffers ");
	put_u(&l, __atomic_load_n(&g_scan_nfailed, __ATOMIC_RELAXED));
	put_s(&l, om_scan_gpu() ? " (OCEANMETAL_SCANOUT_PUBLISH=gpu)" : " (OCEANMETAL_SCANOUT_PUBLISH=cpu)");
	om_tsc_put_counters(&l);
	line_emit(&l);
}

static void
scan_max(uint64_t *m, uint64_t v)
{
	uint64_t cur = __atomic_load_n(m, __ATOMIC_RELAXED);
	while (v > cur && !__atomic_compare_exchange_n(m, &cur, v, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
	}
}

/* an NSString (STR) or NSNumber (V) through the runtime: alloc / INIT, released by the caller */
static id
scan_obj(const char *cls, const char *init, uint32_t v, const char *str)
{
	Class c = objc_getClass(cls);
	id o = c ? ((id (*)(id, SEL))objc_msgSend)((id)c, S("alloc")) : NULL;
	if (o == NULL) {
		return NULL;
	}
	return str ? ((id (*)(id, SEL, const char *))objc_msgSend)(o, S(init), str)
		   : ((id (*)(id, SEL, uint32_t))objc_msgSend)(o, S(init), v);
}

/* an IOSurface of our own: W x HT pixels of BPE bytes, rows PITCH bytes apart, pixel format FMT; NULL
 * if Foundation is not there or IOSurface does not give that layout or at least MINLEN bytes. Its
 * pages are ordinary (scattered) ones: OGPU_IMPORT maps them through the SMMU, so it needs no
 * contiguous memory and does not count against the kernel's OGPU_ALLOC pool. */
IOSurfaceRef
om_priv_surface(uint32_t w, uint32_t ht, uint32_t pitch, uint32_t bpe, uint32_t fmt, uint64_t minlen)
{
	Class dc = objc_getClass("NSMutableDictionary");
	id d = dc ? ((id (*)(id, SEL))objc_msgSend)((id)dc, S("alloc")) : NULL;
	d = d ? ((id (*)(id, SEL))objc_msgSend)(d, S("init")) : NULL;
	if (d == NULL) {
		return NULL;
	}
	static const char *const keys[] = { "IOSurfaceWidth", "IOSurfaceHeight", "IOSurfaceBytesPerRow",
		"IOSurfaceBytesPerElement", "IOSurfacePixelFormat" };
	uint32_t vals[] = { w, ht, pitch, bpe, fmt };
	int ok = 1;
	for (uint32_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
		id k = scan_obj("NSString", "initWithUTF8String:", 0, keys[i]);
		id v = scan_obj("NSNumber", "initWithUnsignedInt:", vals[i], NULL);
		if (k && v) {
			((void (*)(id, SEL, id, id))objc_msgSend)(d, S("setObject:forKey:"), v, k);
		} else {
			ok = 0;
		}
		if (k) {
			objc_release(k);
		}
		if (v) {
			objc_release(v);
		}
	}
	IOSurfaceRef s = ok ? IOSurfaceCreate((CFTypeRef)d) : NULL;
	objc_release(d);
	if (s && (IOSurfaceGetBytesPerRow(s) != pitch || IOSurfaceGetBaseAddress(s) == NULL ||
	          IOSurfaceGetAllocSize(s) < minlen)) {
		CFRelease(s);
		s = NULL;
	}
	return s;
}

/* an IOSurface of our own for R's private copy: W x HT, the plane's bytesPerRow and pixel format */
static IOSurfaceRef
scan_shadow_create(struct om_res *r)
{
	return om_priv_surface(r->w, r->ht, r->pitch, om_bpp(r), IOSurfaceGetPixelFormat(r->surf), r->len);
}

static uint32_t g_scan_alloc_logged;

/* the private copy of a scanout texture (gpu lock not held): 1, or 0 to fall back to the import */
static int
scan_alloc(struct om_res *r)
{
	uint64_t sz = ((uint64_t)r->pitch * ((r->ht + 31) & ~31u) + 4095) & ~4095ull;
	int fresh = r->scan_shadow == NULL;
	if (fresh) {
		r->scan_shadow = scan_shadow_create(r);
	}
	uint32_t h = 0;
	uint64_t ga = 0, isz = 0;
	uint8_t *p = NULL;
	int shadow = 0;
	os_unfair_lock_lock(&g_gpu_lock);
	if (r->scan_shadow && g_api >= 2 && om_life_import(r->scan_shadow, &h, &ga, &isz) == 0) {
		if (isz >= surf_footprint(r) && om_surf_base_ok(ga, 0)) {
			p = IOSurfaceGetBaseAddress(r->scan_shadow);
			shadow = 1;
			sz = isz;
		} else {
			om_life_unimport(r->scan_shadow, h, g_gpu_gen);
		}
	}
	if (!shadow && om_map_ok() && gpu_alloc(sz, &h, &ga)) {
		p = gpu_map(h, 1);
		if (p == NULL) {
			gpu_free(h);
		}
	}
	os_unfair_lock_unlock(&g_gpu_lock);
	if (!shadow && r->scan_shadow) {
		CFRelease(r->scan_shadow);      /* not importable: the OGPU_ALLOC (or nothing) instead */
		r->scan_shadow = NULL;
	}
	if (p == NULL) {
		logf2("display scanout surface: no private copy (IOSurface import and OGPU_ALLOC/OGPU_MAP failed): drawn in place",
		    "; IOSurface id ", IOSurfaceGetID(r->surf), ", bytes ", sz);
		return 0;
	}
	if (!shadow || fresh) {
		om_memcpy(p, r->scan_plane, r->len);    /* what the panel shows now: the starting contents */
	}                                               /* (after a re-open the shadow keeps its own pixels) */
	if (__atomic_fetch_add(&g_scan_alloc_logged, 1, __ATOMIC_RELAXED) < 8) {
		logf2(shadow ? "display scanout surface: the private copy is an IOSurface of our own, imported (outside the "
			       "kernel's 128 MB OGPU_ALLOC pool)"
			     : "display scanout surface: the private copy is an OGPU_ALLOC (the IOSurface import failed: it counts "
			       "against the kernel's 128 MB pool)",
		    "; IOSurface id ", shadow ? IOSurfaceGetID(r->scan_shadow) : IOSurfaceGetID(r->surf), ", bytes ", sz);
	}
	r->h = h;
	r->ga = ga;
	r->gsize = sz;
	r->cpu = p;
	r->mapped = 1;
	r->cached = 1;
	r->import = 0;
	r->surf_mode = OM_SURF_SCANOUT;
	r->scan_written = 0;
	r->gen = g_gpu_gen;
	r->dirty = 1;           /* cleaned before the first GPU use */
	if (om_scan_gpu()) {
		om_tsc_init_res(r);     /* tscan.c: OCEANMETAL_TILED_SCANOUT, the private copy drawn in TILE5_3 */
	}
	return 1;
}

/* R's scanout handles of an old /dev/oceangpu open (ALL: every one, R goes) are let go (gpu lock held) */
static void
scan_release(struct om_res *r, int all)
{
	if (r->scan_h && (all || r->scan_gen != g_gpu_gen)) {
		om_life_unimport(r->surf, r->scan_h, r->scan_gen);
		r->scan_h = 0;
		r->scan_gen = 0;
	}
	if (r->scan_shadow && r->h && (all || r->gen != g_gpu_gen)) {
		om_life_unimport(r->scan_shadow, r->h, r->gen);
		r->h = 0;
	}
}

/* GPU publish: the display surface's own import, the blit's destination (no lock held); 1 if there.
 * One try per /dev/oceangpu open. */
static int
scan_import(struct om_res *r)
{
	if (om_surf_scan_handle(r)) {
		return 1;
	}
	if (r->scan_gen == g_gpu_gen) {
		return 0;               /* tried with this open and failed: CPU publish */
	}
	uint32_t h = 0;
	uint64_t ga = 0, isz = 0;
	int ok = 0, ir = -1;
	os_unfair_lock_lock(&g_gpu_lock);
	if (r->scan_h) {        /* an old open's */
		om_life_unimport(r->surf, r->scan_h, r->scan_gen);
	}
	if (g_api >= 2) {
		ir = om_life_import(r->surf, &h, &ga, &isz);
		if (ir == 0 && r->hoff + surf_footprint(r) <= isz && om_surf_base_ok(ga, r->hoff)) {
			ok = 1;
		} else if (ir == 0) {
			om_life_unimport(r->surf, h, g_gpu_gen);
		}
	}
	r->scan_gen = g_gpu_gen;
	r->scan_h = ok ? h : 0;
	r->scan_ga = ok ? ga + r->hoff : 0;
	os_unfair_lock_unlock(&g_gpu_lock);
	if (ok) {
		/* written back and dropped from the CPU caches once (nothing of ours writes it by CPU from
		 * now on; SUBMIT2 does it again for each frame) */
		(void)gpu_sync(h, r->hoff, r->len, OGPU_SYNC_CLEAN);
		(void)gpu_sync(h, r->hoff, r->len, OGPU_SYNC_INVAL);
	}
	logf2(ok ? "display scanout surface: imported as the GPU publish's destination (a 2D blit target only, never a "
		   "render target)"
		 : "display scanout surface: OGPU_IMPORT of the surface failed or too small: published by CPU copy",
	    "; IOSurface id ", IOSurfaceGetID(r->surf), ok ? ", GPU address " : ", import result ",
	    ok ? r->scan_ga : (uint64_t)(uint32_t)ir);
	return ok;
}

/* the blits' timestamps: SCAN_TS_SLOTS pairs in a write-combined GPU buffer (read after retirement
 * without cache maintenance, as gputime.c's) */
#define SCAN_TS_SLOTS 64u
static os_unfair_lock g_scan_ts_lock;
static uint32_t g_scan_ts_gen, g_scan_ts_next;
static uint64_t g_scan_ts_ga;
static volatile uint64_t *g_scan_ts_cpu;

static int
scan_ts_slot(uint32_t *slot, uint64_t *ga)
{
	os_unfair_lock_lock(&g_scan_ts_lock);
	if (g_scan_ts_cpu == NULL || g_scan_ts_gen != g_gpu_gen) {
		uint32_t h = 0;
		uint64_t a = 0;
		void *p = NULL;
		os_unfair_lock_lock(&g_gpu_lock);
		if (gpu_alloc(SCAN_TS_SLOTS * 16u, &h, &a)) {
			p = gpu_map(h, 0);
			if (p == NULL) {
				gpu_free(h);
			}
		}
		os_unfair_lock_unlock(&g_gpu_lock);
		g_scan_ts_cpu = p;      /* NULL: an old open's memory went with it, and none now */
		g_scan_ts_ga = a;
		g_scan_ts_gen = g_gpu_gen;
	}
	int ok = g_scan_ts_cpu != NULL;
	if (ok) {
		*slot = g_scan_ts_next++ % SCAN_TS_SLOTS;
		*ga = g_scan_ts_ga + 16ull * *slot;
		g_scan_ts_cpu[2 * *slot] = 0;
		g_scan_ts_cpu[2 * *slot + 1] = 0;
	}
	os_unfair_lock_unlock(&g_scan_ts_lock);
	return ok;
}

static uint32_t g_scan_fall_logged;

int
om_surf_publish_emit(struct om_cb *c, struct om_res *r, uint32_t *slot)
{
	r = om_root(r);
	if (r == NULL || r->surf_mode != OM_SURF_SCANOUT || r->gen != g_gpu_gen || !r->ga || !om_scan_gpu()) {
		return 0;
	}
	uint64_t t0 = mach_absolute_time(), ts = 0;
	const char *why = NULL;
	if (!scan_import(r)) {
		(void)om_tsc_linearize(c, NULL, r);     /* tscan.c: the CPU publish reads the linear form */
		return 0;               /* logged once by scan_import */
	} else if (!scan_ts_slot(slot, &ts)) {
		why = "no GPU buffer for its timestamps; IOSurface id ";
	}
	/* the rectangle: whole when anything but tracked draws wrote it (or nothing was tracked) */
	uint32_t rect[4] = { 0, 0, r->w, r->ht };
	int part = !why && om_scan_dirty_on() && c->sd_any && !c->sd_full && !r->dirty;
	if (part) {
		rect[0] = c->sd_x0 < r->w ? c->sd_x0 : r->w;
		rect[1] = c->sd_y0 < r->ht ? c->sd_y0 : r->ht;
		rect[2] = c->sd_x1 < r->w ? c->sd_x1 : r->w;
		rect[3] = c->sd_y1 < r->ht ? c->sd_y1 : r->ht;
		if (rect[2] <= rect[0] || rect[3] <= rect[1]) {
			rect[0] = rect[1] = 0, rect[2] = r->w, rect[3] = r->ht;
		}
		part = rect[0] || rect[1] || rect[2] != r->w || rect[3] != r->ht;
	}
	/* tscan.c: the frame is in the copy's TILE5_3 form: untiled into the panel's memory */
	uint64_t tga = 0;
	uint32_t tpitch = 0, trows = 0;
	int tsc = why ? 0 : om_tsc_publish_src(c, r, &tga, &tpitch, &trows);
	if (why) {
	} else if (tsc < 0) {
		why = "more than 512 resources in the command buffer (the tiled form); IOSurface id ";
	} else if (tsc ? !om_blit_untile(c, om_bpp(r), tga, tpitch, trows, r->scan_ga, r->pitch, r->w, r->ht, part ? rect : NULL, ts)
		       : !om_blit_publish(c, om_bpp(r), r->ga, r->scan_ga, r->pitch, r->w, r->ht, part ? rect : NULL, ts)) {
		why = "the 2D engine cannot address it, or no room in the command stream; IOSurface id ";
	}
	if (why && !om_tsc_linearize(c, NULL, r)) {
		why = "the 2D engine cannot address it, or no room in the command stream (and the tiled form could not be "
		      "untiled for the CPU copy: it publishes an older frame); IOSurface id ";
	}
	if (why) {
		__atomic_add_fetch(&g_scan_nfall, 1, __ATOMIC_RELAXED);
		if (__atomic_fetch_add(&g_scan_fall_logged, 1, __ATOMIC_RELAXED) < 8) {
			logf2("display scanout surface: GPU publish not emitted, CPU copy at retirement instead: ", why,
			    IOSurfaceGetID(r->surf), ", pitch ", r->pitch);
		}
		return 0;
	}
	__atomic_add_fetch(&g_scan_emit_ticks, mach_absolute_time() - t0, __ATOMIC_RELAXED);
	__atomic_add_fetch(&g_scan_px, (uint64_t)(rect[2] - rect[0]) * (rect[3] - rect[1]), __ATOMIC_RELAXED);
	if (part) {
		__atomic_add_fetch(&g_scan_npart, 1, __ATOMIC_RELAXED);
	}
	if (tsc) {
		om_tsc_published(part);
	}
	return 1;
}

void
om_surf_published(struct om_res *r, uint32_t slot, int ok)
{
	r = om_root(r);
	if (r == NULL || r->surf_mode != OM_SURF_SCANOUT) {
		return;
	}
	r->scan_written = 0;
	if (!ok) {
		__atomic_add_fetch(&g_scan_nfailed, 1, __ATOMIC_RELAXED);
		return;
	}
	/* CPU readers of the IOSurface itself: a line fetched (speculatively) while the GPU wrote it */
	uint64_t t0 = mach_absolute_time();
	uint32_t h = om_surf_scan_handle(r);
	if (h) {
		(void)gpu_sync(h, r->hoff, r->len, OGPU_SYNC_INVAL);
	}
	uint64_t ti = mach_absolute_time() - t0, gt = 0;
	os_unfair_lock_lock(&g_scan_ts_lock);
	if (g_scan_ts_cpu && g_scan_ts_gen == g_gpu_gen && slot < SCAN_TS_SLOTS) {
		uint64_t a = g_scan_ts_cpu[2 * slot], b = g_scan_ts_cpu[2 * slot + 1];
		gt = a && b >= a && b - a < 19200000ull ? b - a : 0;    /* 0: not written, or nonsense (> 1 s) */
	}
	os_unfair_lock_unlock(&g_scan_ts_lock);
	__atomic_add_fetch(&g_scan_inval_ticks, ti, __ATOMIC_RELAXED);
	scan_max(&g_scan_inval_max, ti);
	if (gt) {
		__atomic_add_fetch(&g_scan_gpu_ticks, gt, __ATOMIC_RELAXED);
		scan_max(&g_scan_gpu_max, gt);
	} else {
		__atomic_add_fetch(&g_scan_nbad_ts, 1, __ATOMIC_RELAXED);
	}
	uint32_t n = __atomic_add_fetch(&g_scan_ngpu, 1, __ATOMIC_RELAXED) + __atomic_load_n(&g_scan_ncpu, __ATOMIC_RELAXED);
	scan_log(n, IOSurfaceGetID(r->surf));
}

void
om_surf_scan_clean(struct om_res *r)
{
	r = om_root(r);
	uint32_t h = r ? om_surf_scan_handle(r) : 0;
	if (h) {
		(void)gpu_sync(h, r->hoff, r->len, OGPU_SYNC_CLEAN);
	}
}

void
om_surf_publish(struct om_res *r)
{
	r = om_root(r);
	if (r == NULL || r->surf_mode != OM_SURF_SCANOUT || !r->scan_written || r->gen != g_gpu_gen) {
		return;
	}
	r->scan_written = 0;
	uint64_t t0 = mach_absolute_time();
	(void)res_cpu_view(r);  /* the private copy's invalidate, if res_after_gpu left it out */
	(void)IOSurfaceLock(r->surf, 0, NULL);
	om_memcpy(r->scan_plane, r->cpu, r->len);
	sys_dcache_flush(r->scan_plane, r->len);       /* to memory: the panel and the kernel's copies read it there */
	(void)IOSurfaceUnlock(r->surf, 0, NULL);
	uint64_t t = mach_absolute_time() - t0;
	__atomic_add_fetch(&g_scan_ticks, t, __ATOMIC_RELAXED);
	scan_max(&g_scan_max_ticks, t);
	uint32_t n = __atomic_add_fetch(&g_scan_ncpu, 1, __ATOMIC_RELAXED) + __atomic_load_n(&g_scan_ngpu, __ATOMIC_RELAXED);
	scan_log(n, IOSurfaceGetID(r->surf));
}

int
om_surf_gpu(struct om_res *r)
{
	if (r->h && r->gen == g_gpu_gen) {
		return 1;
	}
	if (r->h && r->import) {        /* the import cache's entry of the old open: let it go */
		os_unfair_lock_lock(&g_gpu_lock);
		om_life_unimport(r->surf, r->h, r->gen);
		os_unfair_lock_unlock(&g_gpu_lock);
	}
	if (r->scan_plane) {    /* the shadow's import and the display surface's of the old open */
		os_unfair_lock_lock(&g_gpu_lock);
		scan_release(r, 0);
		os_unfair_lock_unlock(&g_gpu_lock);
	}
	r->h = 0;       /* none, or one of a /dev/oceangpu open that is gone: import again */
	r->import = 0;
	r->surf_mode = OM_SURF_NONE;
	if (r->scan_plane) {    /* the display's own memory: a private copy (an old one went with the open) */
		r->cpu = r->scan_plane;
		r->mapped = r->cached = 0;
	}
	if (!om_gpu_open(0)) {
		return 0;
	}
	if (r->scan_plane) {
		if (scan_alloc(r)) {
			return 1;
		}
		r->scan_plane = NULL;   /* in place, as any other surface */
	}
	int ok = 0, misaligned = 0;
	os_unfair_lock_lock(&g_gpu_lock);
	/* zero copy only for a 64-byte-multiple bytesPerRow (else the copy repacks the rows) at a
	 * 64-byte-aligned plane base: the import maps the whole surface, the plane is at hoff */
	if (g_api >= 2 && !r->gpitch && r->hoff % OM_SURF_ALIGN == 0) {
		/* through the import cache (life.c): one import per IOSurface, shared by its textures */
		struct ogpu_import im = { OGPU_IMPORT_SURFACE, IOSurfaceGetID(r->surf), 0, 0, 0, 0 };
		int ir = om_life_import(r->surf, &im.handle, &im.gpu_addr, &im.size);
		g_gpu_errno = ir;
		if (ir == 0) {
			misaligned = !om_surf_base_ok(im.gpu_addr, r->hoff);
			if (r->hoff + surf_footprint(r) <= im.size && !misaligned) {
				r->h = im.handle;
				r->ga = im.gpu_addr + r->hoff;
				r->gsize = im.size;
				r->import = 1;
				r->surf_mode = OM_SURF_IMPORT;
				ok = 1;
			} else {
				om_life_unimport(r->surf, im.handle, g_gpu_gen);
			}
		}
		if (misaligned && !g_base_fail_logged) {
			g_base_fail_logged = 1;
			logf2("OGPU_IMPORT of IOSurface: plane base not 64-byte aligned in the import: copying it at each commit",
			    "; surface id ", IOSurfaceGetID(r->surf), ", plane offset ", r->hoff);
		} else if (!ok && !misaligned && !g_import_fail_logged) {
			g_import_fail_logged = 1;
			logf2("OGPU_IMPORT of IOSurface failed or too small for the GPU's footprint (API 2: not contiguous or imported "
			      "twice; API 3: no oceansmmu=1, wrapped memory): copying it at each commit",
			    "; surface id ", IOSurfaceGetID(r->surf), NULL, 0);
		}
	}
	if (!ok) {
		uint32_t gp = r->gpitch ? r->gpitch : r->pitch;
		uint64_t sz = ((uint64_t)gp * ((r->ht + 31) & ~31u) + 4095) & ~4095ull;
		ok = gpu_alloc(sz, &r->h, &r->ga);
		if (ok) {
			r->gsize = sz;
			r->import = 0;
			r->surf_mode = r->gpitch ? OM_SURF_REPACK : OM_SURF_COPY;
		} else {
			r->h = 0;
			r->ga = 0;
			if (om_alloc_exhausted(g_gpu_errno)) {
				om_log_exhausted("OGPU_IMPORT and OGPU_ALLOC failed for an IOSurface texture", sz);
			} else {
				logf2("OGPU_ALLOC failed for an IOSurface copy", ", bytes ", sz, ", errno ", (uint64_t)g_gpu_errno);
			}
		}
	}
	if (ok) {
		r->gen = g_gpu_gen;
	}
	os_unfair_lock_unlock(&g_gpu_lock);
	r->dirty = 1;
	return ok;
}

int
om_surf_sync(struct om_res *r, int to_gpu)
{
	if (!r->h) {
		return 1;
	}
	if (r->surf_mode == OM_SURF_SCANOUT) {
		/* the private copy: clean what the CPU wrote (a blit, replaceRegion:) before the GPU reads it,
		 * invalidate after the GPU wrote it (CPU readers, and om_surf_publish's copy) */
		int ok = gpu_sync(r->h, 0, r->len, to_gpu ? OGPU_SYNC_CLEAN : OGPU_SYNC_INVAL);
		if (to_gpu && ok) {
			r->dirty = 0;
		}
		if (!to_gpu) {
			r->scan_written = 1;
		}
		return ok;
	}
	if (to_gpu && !r->import) {
		om_tx_surf_wait(r->surf);       /* the CPU copy reads it: another client's GPU write first (metal-apps.md) */
	}
	int ok;
	if (r->import) {
		struct ogpu_sync sy = { r->h, to_gpu ? OGPU_SYNC_CLEAN : OGPU_SYNC_INVAL, r->hoff, r->len };
		/* API 5 (docs/60fps-plan.md section 12): after the GPU wrote it, the kernel leaves the
		 * invalidate out for a display swap surface (its swap path invalidates before it reads);
		 * our own CPU readers invalidate at their access (gpu_stale, res_cpu_view) */
		int swap = !to_gpu && om_gpu_only_on();
		if (swap) {
			sy.op |= OGPU_SYNC_SWAP;
			__atomic_store_n(&r->gpu_stale, 1, __ATOMIC_RELEASE);
			OM_PERF_ADD(go_swap_invals, 1);
			OM_PERF_ADD(go_swap_bytes, r->len);
		}
		ok = ioctl(g_fd, OGPU_SYNC, &sy) == 0;
	} else if (r->gpitch) {
		/* repack: the plane's rows (pitch bytesPerRow) <-> the GPU copy's (pitch gpitch) */
		uint64_t n = (uint64_t)r->gpitch * r->ht;
		uint32_t row = r->w * om_bpp(r);
		if (r->stage == NULL) {
			r->stage = calloc(1, n);
		}
		ok = r->stage != NULL;
		(void)IOSurfaceLock(r->surf, to_gpu ? kIOSurfaceLockReadOnly : 0, NULL);
		if (ok && to_gpu) {
			om_surf_rows(r->stage, r->gpitch, r->cpu, r->pitch, row, r->ht, om_memcpy);
			ok = gpu_xfer(OGPU_WRITE, r->h, 0, r->stage, n);
		} else if (ok) {
			ok = gpu_xfer(OGPU_READ, r->h, 0, r->stage, n);
			if (ok) {
				om_surf_rows(r->cpu, r->pitch, r->stage, r->gpitch, row, r->ht, om_memcpy);
			}
		}
		(void)IOSurfaceUnlock(r->surf, to_gpu ? kIOSurfaceLockReadOnly : 0, NULL);
	} else {
		(void)IOSurfaceLock(r->surf, to_gpu ? kIOSurfaceLockReadOnly : 0, NULL);
		ok = gpu_xfer(to_gpu ? OGPU_WRITE : OGPU_READ, r->h, 0, r->cpu, r->len);
		(void)IOSurfaceUnlock(r->surf, to_gpu ? kIOSurfaceLockReadOnly : 0, NULL);
	}
	if (to_gpu && ok) {
		r->dirty = 0;
	}
	return ok;
}

/*
 * Which refusals of newTextureWithDescriptor:iosurface:plane: to log: the first 4 of each
 * (surface, format, plane), then every 1024th, with the count. CoreAnimation asks again every
 * frame it draws the layer: boot 137 logged one refused '420f' wallpaper surface 2081 times, and
 * those lines used up the 64 lines meant for the first IOSurface textures, so the app switcher's
 * snapshot surfaces (made later) never showed in the log. Successes keep their own 64.
 */
#define SURF_FAIL_KEYS 32
static struct {
	uint32_t sid, plane;
	uint64_t fmt, n;
} g_sfail[SURF_FAIL_KEYS];
static uint32_t g_sfail_next;
static os_unfair_lock g_sfail_lock;

static int
surf_fail_logged(uint32_t sid, uint64_t fmt, uint64_t plane)
{
	os_unfair_lock_lock(&g_sfail_lock);
	uint32_t i;
	for (i = 0; i < SURF_FAIL_KEYS; i++) {
		if (g_sfail[i].n && g_sfail[i].sid == sid && g_sfail[i].fmt == fmt && g_sfail[i].plane == plane) {
			break;
		}
	}
	if (i == SURF_FAIL_KEYS) {      /* a new one: the oldest slot */
		i = g_sfail_next++ % SURF_FAIL_KEYS;
		g_sfail[i].sid = sid;
		g_sfail[i].fmt = fmt;
		g_sfail[i].plane = (uint32_t)plane;
		g_sfail[i].n = 0;
	}
	uint64_t n = ++g_sfail[i].n;
	os_unfair_lock_unlock(&g_sfail_lock);
	if (n == 5) {
		logf2("newTextureWithDescriptor:iosurface:plane: refused again (logged: the first 4 and every 1024th)",
		    ": surface ", sid, ", format ", fmt);
	}
	return n <= 4 || n % 1024 == 0;
}

static id
dev_newTextureWithIOSurface(id self, SEL _cmd, id desc, IOSurfaceRef s, uint64_t plane)
{
	NOTE(self, _cmd);
	if (desc == NULL || s == NULL) {
		return NULL;
	}
	struct tdesc d;
	read_desc(desc, &d);
	size_t planes = IOSurfaceGetPlaneCount(s);
	size_t pw = planes ? IOSurfaceGetWidthOfPlane(s, plane) : IOSurfaceGetWidth(s);
	size_t ph = planes ? IOSurfaceGetHeightOfPlane(s, plane) : IOSurfaceGetHeight(s);
	size_t bpr = planes ? IOSurfaceGetBytesPerRowOfPlane(s, plane) : IOSurfaceGetBytesPerRow(s);
	uint8_t *base = planes ? IOSurfaceGetBaseAddressOfPlane(s, plane) : IOSurfaceGetBaseAddress(s);
	uint8_t *sbase = IOSurfaceGetBaseAddress(s);
	uint32_t bpp = om_format_bpp(d.fmt);
	const char *why = NULL;
	if ((planes == 0 && plane != 0) || (planes && plane >= planes)) {
		why = "no such plane";
	} else if (d.type != MTL_TEX_2D || d.mips > 1 || d.samples > 1 || d.layers > 1 || d.depth > 1) {
		why = "only plain 2D textures (1 level, 1 sample)";
	} else if (bpp == 0) {
		why = "pixel format not supported";
	} else if (d.w == 0 || d.h == 0 || d.w > pw || d.h > ph || bpr < d.w * bpp || base == NULL || base < sbase) {
		why = "descriptor larger than the plane, or no CPU mapping";
	} else if (bpr * d.h > OD_MAXSIZE_GUESS) {
		why = "larger than 16 MB";
	}
	struct om_res *r = why ? NULL : calloc(1, sizeof(*r));
	if (r) {
		r->is_tex = 1;
		r->w = (uint32_t)d.w;
		r->ht = (uint32_t)d.h;
		r->fmt = d.fmt;
		r->type = MTL_TEX_2D;
		r->depth = r->layers = r->levels = 1;
		r->usage = d.usage;
		r->options = d.options;
		r->purgeable = 2;
		if (!om_tex_layout(r, (uint32_t)bpr)) {
			free(r);
			r = NULL;
			why = "layout failed";
		}
	}
	struct om_surf_plan plan = { 0, 0, 0, 0, NULL };
	if (r) {
		om_surf_plan(r->w, bpp, (uint32_t)bpr, (uint64_t)(base - sbase), &plan);
		r->gpitch = plan.repack ? plan.gpu_pitch : 0;   /* repacked rows: never a colour attachment (set_rt) */
	}
	if (r ? g_nsurflog < 64 && ++g_nsurflog : surf_fail_logged(IOSurfaceGetID(s), d.fmt, plane)) {
		struct line l;
		line_begin(&l);
		put_desc(&l, "newTextureWithDescriptor:iosurface:plane:", &d);
		put_s(&l, " surface ");
		put_u(&l, IOSurfaceGetID(s));
		put_s(&l, " '");
		uint32_t fourcc = IOSurfaceGetPixelFormat(s);
		char fc[5] = { (char)(fourcc >> 24), (char)(fourcc >> 16), (char)(fourcc >> 8), (char)fourcc, 0 };
		for (int i = 0; i < 4; i++) {
			if (fc[i] < 32 || fc[i] > 126) {
				fc[i] = '?';
			}
		}
		put_s(&l, fc);
		put_s(&l, "' plane ");
		put_u(&l, plane);
		put_s(&l, " ");
		put_u(&l, pw);
		put_s(&l, "x");
		put_u(&l, ph);
		put_s(&l, " bytesPerRow ");
		put_u(&l, bpr);
		if (base && base >= sbase) {
			put_s(&l, " offset ");
			put_u(&l, (uint64_t)(base - sbase));
		}
		if (plan.why) {
			put_s(&l, " (");
			put_s(&l, plan.why);
			put_s(&l, ")");
		}
		if (why) {
			put_s(&l, ": ");
			put_s(&l, why);
			put_s(&l, ": nil");
		}
		line_emit(&l);
	}
	if (r == NULL) {
		return NULL;
	}
	r->cpu = base;
	r->hoff = (uint64_t)(base - sbase);
	r->plane = plane;
	r->surf = (void *)CFRetain(s);
	r->on_destroy = surf_destroy;
	if (r->rt_ok && plane == 0 && om_scanout_id() != 0 && IOSurfaceGetID(s) == om_scanout_id()) {
		r->scan_plane = base;   /* the panel's memory: drawn into a private copy (om_scanout_id) */
	}
	surfleak_import(r);
	/* import or allocate; lazily again at the first commit if the GPU is not open yet. Out of
	 * handles / GPU memory: nil, as Metal (logged by om_surf_gpu) */
	if (!res_gpu(r) && g_fd >= 0 && om_alloc_exhausted(g_gpu_errno)) {
		res_destroy(r);
		return NULL;
	}
	return om_create(K_TEX, r);
}

/* ------------------------------------------------------------ NoCopy */

static void
nocopy_destroy(struct om_res *r)
{
	if (r->nocopy_block) {
		((void (*)(void *, void *, uint64_t))((struct om_block *)r->nocopy_block)->invoke)(r->nocopy_block,
		    r->nocopy_ptr, r->nocopy_len);
		_Block_release(r->nocopy_block);
		r->nocopy_block = NULL;
	}
}

static int tex_copy(struct om_res *r, struct mtl_region rg, uint64_t level, uint64_t slice, uint8_t *user,
    uint64_t bpr, uint64_t bpi, int to_tex);

/* The bytes are copied (the GPU cannot use the caller's pages); the
 * deallocator runs when the texture goes away, as the caller expects. */
static id
dev_newTextureWithBytesNoCopy(id self, SEL _cmd, void *bytes, uint64_t len, id desc, void *dealloc)
{
	NOTE(self, _cmd);
	id t = bytes && desc ? ((id (*)(id, SEL, id))objc_msgSend)(self, S("newTextureWithDescriptor:"), desc) : NULL;
	struct om_res *r = ST(t, K_TEX);
	if (r == NULL) {
		return t;       /* nil (the caller keeps its bytes: no deallocator call) */
	}
	uint64_t rows = (uint64_t)r->ht * om_images(r, 0), row = (uint64_t)r->w * om_bpp(r);
	uint64_t bpr = rows && len % rows == 0 && len / rows >= row ? len / rows : row;
	for (uint32_t sl = 0; sl < om_images(r, 0) && bpr * r->ht * (sl + 1) <= len; sl++) {
		struct mtl_region rg = { { 0, 0, 0 }, { r->w, r->ht, 1 } };
		if (r->type == MTL_TEX_3D) {
			rg.o.z = sl;
		}
		(void)tex_copy(r, rg, 0, r->type == MTL_TEX_3D ? 0 : sl, (uint8_t *)bytes + bpr * r->ht * sl, bpr, 0, 1);
	}
	if (dealloc) {
		r->nocopy_block = _Block_copy(dealloc);
		r->nocopy_ptr = bytes;
		r->nocopy_len = len;
		r->on_destroy = nocopy_destroy;
	}
	return t;
}

/* ------------------------------------------------------------ texture methods */

#define TEXGET(name, expr) \
	static uint64_t tex_##name(id self, SEL _cmd) { NOTE(self, _cmd); struct om_res *r = ST(self, K_TEX); return r ? (expr) : 0; }
TEXGET(width, r->w)
TEXGET(height, r->ht)
TEXGET(depth, r->type == MTL_TEX_3D ? r->depth : 1)
TEXGET(pixelFormat, r->fmt)
TEXGET(textureType, r->type)
TEXGET(usage, r->usage)
TEXGET(storageMode, (r->options >> 4) & 0xf)
TEXGET(cpuCacheMode, r->options & 0xf)
TEXGET(resourceOptions, r->options)
TEXGET(mipmapLevelCount, r->levels)
TEXGET(sampleCount, 1)
TEXGET(arrayLength, r->type == MTL_TEX_CUBE ? r->layers / 6 : r->layers)
TEXGET(allocatedSize, (r->len + 4095) & ~4095ull)
TEXGET(gpuAddress, res_gpu(r) ? r->ga : 0)
TEXGET(iosurfacePlane, r->plane)
TEXGET(protectionOptions, r->protection)
/* private (mtl-probe SURF): enum om_surf_mode of an IOSurface texture: 'i' zero-copy import, 'c' copy,
 * 'r' repacked copy, 0 none yet or not an IOSurface texture */
TEXGET(oceanIOSurfaceMode, (uint64_t)om_root(r)->surf_mode)
/* private (mtl-probe BIGTEX): where a texture's memory lives (objects.c res_backing): 'a' an OGPU_ALLOC of its
 * own, 's' a range of a shared slab, 'o' an IOSurface of our own; 0 not counted (IOSurface textures, shadows) */
TEXGET(oceanResourceBacking, om_root(r)->census ? (uint64_t)"aso"[(om_root(r)->census - 1) % 3] : 0)
TEXGET(zero, 0)
static BOOL tex_no(id self, SEL _cmd) { NOTE(self, _cmd); return NO; }
static BOOL tex_yes(id self, SEL _cmd) { NOTE(self, _cmd); return YES; }
/* -waitUntilComplete (resource SPI): CoreAnimation's finish_image calls it after the command
 * buffer's waitUntilCompleted when CA_FORCE_RESOURCE_SYNC is set; nothing left to wait for then.
 * Counted for the frames3 line (docs/60fps-plan.md section 12). */
static void tex_wait_complete(id self, SEL _cmd) { NOTE(self, _cmd); OM_PERF_ADD(tex_wait_calls, 1); }
static void *tex_iosurface(id self, SEL _cmd) { NOTE(self, _cmd); struct om_res *r = ST(self, K_TEX); return r ? om_root(r)->surf : NULL; }
static id tex_parentTexture(id self, SEL _cmd) { NOTE(self, _cmd); struct om_res *r = ST(self, K_TEX); return r ? r->parent : NULL; }
static uint32_t tex_swizzle(id self, SEL _cmd) { NOTE(self, _cmd); return 0x05040302u; /* R G B A */ }
static int32_t tex_setOwnerWithIdentity(id self, SEL _cmd, uint32_t task) { (void)task; NOTE(self, _cmd); return 0; /* KERN_SUCCESS */ }

static uint64_t
tex_setPurgeableState(id self, SEL _cmd, uint64_t st)
{
	NOTE(self, _cmd);
	struct om_res *r = ST(self, K_TEX);
	uint64_t old = r && r->purgeable ? r->purgeable : 2;    /* never really purged */
	if (r && st >= 2 && st <= 4) {
		r->purgeable = st;
	}
	return old;
}

/* REGION of (LEVEL, SLICE) between the CPU copy and user memory. 3D: the
 * region's z range are the slices (SLICE must be 0); bpi 0: tightly packed. */
static int
tex_copy(struct om_res *r, struct mtl_region rg, uint64_t level, uint64_t slice, uint8_t *user, uint64_t bpr,
    uint64_t bpi, int to_tex)
{
	if (r == NULL || user == NULL || level >= r->levels || rg.s.w == 0 || rg.s.h == 0) {
		return 0;
	}
	om_tsc_cpu_access(r, to_tex);   /* tscan.c: the tiled scanout copy untiled into its linear form first */
	(void)res_cpu_view(r);  /* the GPU's last write, if its invalidate was left out (res_after_gpu) */
	uint32_t lv = (uint32_t)level, bpp = om_bpp(r);
	uint64_t lw = om_lvl(r->w, lv), lh = om_lvl(r->ht, lv);
	uint64_t nz = rg.s.d ? rg.s.d : 1, row = rg.s.w * bpp;
	int is3d = r->type == MTL_TEX_3D;
	if (rg.o.x > lw || rg.s.w > lw - rg.o.x || rg.o.y > lh || rg.s.h > lh - rg.o.y ||
	    (is3d ? (slice != 0 || rg.o.z + nz > om_lvl(r->depth, lv)) : (rg.o.z != 0 || nz != 1 || slice >= om_images(r, lv)))) {
		return 0;
	}
	if (bpr == 0) {
		bpr = row;      /* 1D textures may pass 0 */
	}
	if (bpr < row) {
		return 0;
	}
	if (bpi == 0) {
		bpi = bpr * rg.s.h;
	}
	for (uint64_t z = 0; z < nz; z++) {
		uint32_t img = (uint32_t)(is3d ? rg.o.z + z : slice);
		for (uint64_t y = 0; y < rg.s.h; y++) {
			uint8_t *t = om_tex_ptr(r, lv, img, rg.o.x, rg.o.y + y);
			uint8_t *u = user + z * bpi + y * bpr;
			if (t == NULL) {
				return 0;
			}
			if (to_tex) {
				om_memcpy(t, u, row);
			} else {
				om_memcpy(u, t, row);
			}
		}
	}
	if (to_tex) {
		om_root(r)->dirty = 1;
		om_surf_cpu_wrote(r);
	}
	return 1;
}

void
om_surf_cpu_wrote(struct om_res *r)
{
	om_tl_cpu_wrote(r);     /* tiled.c: a TILE5_3 copy of it is out of date */
	r = om_root(r);
	if (r) {
		r->gpu_only = 0;        /* the CPU wrote it: the next SUBMIT2 lists it without OGPU_RES_GPU_ONLY */
	}
	/* the seed bump also tells the kernel (patch 2170 compares the seed of its last clean) */
	if (r && r->surf && r->surf_mode != OM_SURF_SCANOUT && (om_seed_skip_on() || om_gpu_only_on())) {
		(void)IOSurfaceLock(r->surf, 0, NULL);
		(void)IOSurfaceUnlock(r->surf, 0, NULL);
	}
}

static void
tex_replace(id self, SEL _cmd, struct mtl_region rg, uint64_t level, const void *bytes, uint64_t bpr)
{
	NOTE(self, _cmd);
	if (!tex_copy(ST(self, K_TEX), rg, level, 0, (uint8_t *)(uintptr_t)bytes, bpr, 0, 1)) {
		om_log("replaceRegion: bad region/level/bytesPerRow: ignored", NULL);
	}
}

static void
tex_replace_slice(id self, SEL _cmd, struct mtl_region rg, uint64_t level, uint64_t slice, const void *bytes,
    uint64_t bpr, uint64_t bpi)
{
	NOTE(self, _cmd);
	if (!tex_copy(ST(self, K_TEX), rg, level, slice, (uint8_t *)(uintptr_t)bytes, bpr, bpi, 1)) {
		om_log("replaceRegion:..slice: bad region/level/slice/bytesPerRow: ignored", NULL);
	}
}

static void
tex_getbytes(id self, SEL _cmd, void *bytes, uint64_t bpr, struct mtl_region rg, uint64_t level)
{
	NOTE(self, _cmd);
	if (!tex_copy(ST(self, K_TEX), rg, level, 0, bytes, bpr, 0, 0)) {
		om_log("getBytes: bad region/level/bytesPerRow: ignored", NULL);
	}
}

static void
tex_getbytes_slice(id self, SEL _cmd, void *bytes, uint64_t bpr, uint64_t bpi, struct mtl_region rg, uint64_t level,
    uint64_t slice)
{
	NOTE(self, _cmd);
	if (!tex_copy(ST(self, K_TEX), rg, level, slice, bytes, bpr, bpi, 0)) {
		om_log("getBytes:..slice: bad region/level/slice/bytesPerRow: ignored", NULL);
	}
}

/* ------------------------------------------------------------ texture views */

/* A view of LEVELS/SLICES of PARENT as FMT (same bytes per pixel). The
 * view's state is a copy of the parent's with its own format, type and
 * level table; memory, dirtiness and GPU copies stay the parent's (om_root). */
static id
make_view(id self, uint64_t fmt, uint64_t type, struct ns_range lv, struct ns_range sl)
{
	struct om_res *p = ST(self, K_TEX);
	struct om_res *root = om_root(p);
	if (p == NULL) {
		return NULL;
	}
	const char *why = NULL;
	if (om_format_bpp(fmt) != om_bpp(p)) {
		why = "different bytes per pixel";
	} else if (lv.len == 0 || lv.loc + lv.len > p->levels || sl.len == 0 || sl.loc + sl.len > om_images(p, 0)) {
		why = "level/slice range outside the texture";
	} else if (lv.len > 1 && sl.len < om_images(p, 0)) {
		why = "a slice subset with several levels (not expressible in the layout)";
	} else if ((type == MTL_TEX_3D) != (p->type == MTL_TEX_3D) && !(sl.len == 1 && lv.len == 1)) {
		why = "3D <-> 2D views of more than one image";
	}
	struct om_res *v = why ? NULL : calloc(1, sizeof(*v));
	if (v == NULL) {
		if (why) {
			logf2("newTextureViewWithPixelFormat: ", why, fmt, ": nil; format ", fmt);
		}
		return NULL;
	}
	om_memcpy(v, p, sizeof(*v));
	v->fmt = fmt;
	v->type = (uint32_t)type;
	v->label = NULL;
	v->on_destroy = NULL;
	v->nocopy_block = NULL;
	v->surf = NULL;
	v->stage = NULL;
	v->import = 0;
	v->h = 0;
	v->dirty = 0;
	v->base = root;
	v->parent = objc_retain(self);
	uint32_t l0 = (uint32_t)lv.loc;
	uint64_t off = p->level_off[l0] + sl.loc * (uint64_t)p->level_pitch[l0] * p->level_rows[l0];
	v->view_off = p->view_off + off;
	v->cpu = p->cpu + off;
	v->w = om_lvl(p->w, l0);
	v->ht = om_lvl(p->ht, l0);
	v->levels = (uint32_t)lv.len;
	for (uint32_t i = 0; i < v->levels; i++) {
		v->level_off[i] = p->level_off[l0 + i] - p->level_off[l0];
		v->level_pitch[i] = p->level_pitch[l0 + i];
		v->level_rows[i] = p->level_rows[l0 + i];
	}
	if (type == MTL_TEX_3D) {
		v->depth = om_lvl(p->depth, l0);
		v->layers = 1;
	} else {
		v->depth = 1;
		v->layers = p->type == MTL_TEX_3D ? 1 : (uint32_t)sl.len;
	}
	v->pitch = v->level_pitch[0];
	set_rt(v);
	if (root->h) {
		v->ga = root->ga + v->view_off;
	}
	return om_create(K_TEX, v);
}

static id
tex_view(id self, SEL _cmd, uint64_t fmt)
{
	NOTE(self, _cmd);
	struct om_res *p = ST(self, K_TEX);
	if (p == NULL) {
		return NULL;
	}
	struct ns_range lv = { 0, p->levels }, sl = { 0, om_images(p, 0) };
	return make_view(self, fmt, p->type, lv, sl);
}

static id
tex_view4(id self, SEL _cmd, uint64_t fmt, uint64_t type, struct ns_range lv, struct ns_range sl)
{
	NOTE(self, _cmd);
	return make_view(self, fmt, type, lv, sl);
}

static id
tex_view5(id self, SEL _cmd, uint64_t fmt, uint64_t type, struct ns_range lv, struct ns_range sl, uint32_t swz)
{
	(void)swz;      /* swizzles are not supported: ignored */
	NOTE(self, _cmd);
	return make_view(self, fmt, type, lv, sl);
}

/* ------------------------------------------------------------ depth-stencil state */

struct om_dss {
	id label;               /* first member (label_slot) */
	uint64_t compare;
	BOOL write;
};

static id
dev_newDepthStencilState(id self, SEL _cmd, id desc)
{
	NOTE(self, _cmd);
	struct om_dss *d = calloc(1, sizeof(*d));
	if (d == NULL) {
		return NULL;
	}
	if (desc) {
		d->compare = msg_u64(desc, "depthCompareFunction");
		d->write = ((BOOL (*)(id, SEL))objc_msgSend)(desc, S("isDepthWriteEnabled"));
		id label = msg_id(desc, "label");
		if (label) {
			d->label = objc_retain(label);
		}
	}
	return om_create(K_DSS, d);
}

static BOOL dss_no(id self, SEL _cmd) { NOTE(self, _cmd); return NO; }

static void
dss_dealloc(id self, SEL _cmd)
{
	(void)_cmd;
	struct om_dss *d = ST(self, K_DSS);
	if (d) {
		set_obj(&d->label, NULL);
		free(d);
	}
	super_dealloc(self);
}

/* ------------------------------------------------------------ device queries */

static BOOL dev_no(id self, SEL _cmd) { NOTE(self, _cmd); return NO; }

/*
 * -supportsTileShaders: NO, and CoreAnimation's limits word corrected (om_calimits.h): called
 * from new_metal_context, the caller's x21 is its MetalContext. The trampoline hands x21 and the
 * return address (x30) to the C function before anything can clobber them (objc_msgSend leaves
 * both alone). OCEANMETAL_CA_LIMITS=0: leave the word as CA made it (comparison only).
 */
BOOL om_supportsTileShaders_c(id self, SEL _cmd, uintptr_t x21, uintptr_t lr);
BOOL om_supportsTileShaders_tramp(id self, SEL _cmd);
__asm__(".text\n"
	".p2align 2\n"
	".private_extern _om_supportsTileShaders_tramp\n"
	"_om_supportsTileShaders_tramp:\n"
	"\tmov x2, x21\n"
	"\tmov x3, x30\n"
	"\tb _om_supportsTileShaders_c\n");

__attribute__((visibility("hidden"))) BOOL
om_supportsTileShaders_c(id self, SEL _cmd, uintptr_t x21, uintptr_t lr)
{
	NOTE(self, _cmd);
	static int on = -1;
	if (on < 0) {
		const char *e = getenv("OCEANMETAL_CA_LIMITS");
		on = !(e && e[0] == '0' && e[1] == 0);
	}
	uint32_t old = 0, clr = 0;
	if (on) {
		clr = om_ca_limits_fix((const uint32_t *)lr, (uint8_t *)x21, self, &old);
	}
	if (old) {
		logf2("CoreAnimation limits word (om_calimits.h): cleared PVRTC / native YCbCr bits", " ", clr,
		    ", was ", old);
	}
	return NO;
}

/* private (mtl-probe SURF scanout): -oceanSetScanoutSurfaceID: IOSurface ID is the display's scanout
 * surface for textures made from now on (0: none) */
static void dev_oceanSetScanoutSurfaceID(id self, SEL _cmd, uint32_t sid) { NOTE(self, _cmd); om_scanout_set(sid); }
/* private (mtl-probe SURF scanout): -oceanSetScanoutPublishGPU: YES gpu / NO cpu (OCEANMETAL_SCANOUT_PUBLISH), and
 * -oceanScanoutPublishes: GPU blits << 32 | CPU copies so far */
static void
dev_oceanSetScanoutPublishGPU(id self, SEL _cmd, BOOL on)
{
	NOTE(self, _cmd);
	__atomic_store_n(&g_scan_gpu, on ? 1 : 0, __ATOMIC_RELAXED);
}
static uint64_t
dev_oceanScanoutPublishes(id self, SEL _cmd)
{
	NOTE(self, _cmd);
	return (uint64_t)__atomic_load_n(&g_scan_ngpu, __ATOMIC_RELAXED) << 32 | __atomic_load_n(&g_scan_ncpu, __ATOMIC_RELAXED);
}
static uint64_t dev_zero(id self, SEL _cmd) { NOTE(self, _cmd); return 0; }
static uint64_t dev_64(id self, SEL _cmd) { NOTE(self, _cmd); return 64; }
static uint64_t dev_64_fmt(id self, SEL _cmd, uint64_t fmt) { (void)fmt; NOTE(self, _cmd); return 64; }

/* ------------------------------------------------------------ hot encoder selectors */

struct om_enc_hot om_enc_hot;

static void
hot_missing(id self, SEL _cmd)
{
	om_note(ORIG_IMPL, self, _cmd, "hot encoder selector: no implementation yet (om_enc_hot): ignored", NULL);
}

static void
hot_setFragmentTexture(id self, SEL _cmd, id t, uint64_t i)
{
	if (om_enc_hot.setFragmentTexture) {
		om_enc_hot.setFragmentTexture(self, t, i);
	} else {
		hot_missing(self, _cmd);
	}
}

static void
hot_setFragmentSamplerState(id self, SEL _cmd, id s, uint64_t i)
{
	if (om_enc_hot.setFragmentSamplerState) {
		om_enc_hot.setFragmentSamplerState(self, s, i);
	} else {
		hot_missing(self, _cmd);
	}
}

static void
hot_setVertexBuffer(id self, SEL _cmd, id b, uint64_t off, uint64_t i)
{
	if (om_enc_hot.setVertexBuffer) {
		om_enc_hot.setVertexBuffer(self, b, off, i);
	} else {
		hot_missing(self, _cmd);
	}
}

static void
hot_setVertexBufferOffset(id self, SEL _cmd, uint64_t off, uint64_t i)
{
	if (om_enc_hot.setVertexBufferOffset) {
		om_enc_hot.setVertexBufferOffset(self, off, i);
	} else {
		hot_missing(self, _cmd);
	}
}

static void
hot_setFragmentBuffer(id self, SEL _cmd, id b, uint64_t off, uint64_t i)
{
	if (om_enc_hot.setFragmentBuffer) {
		om_enc_hot.setFragmentBuffer(self, b, off, i);
	} else {
		hot_missing(self, _cmd);
	}
}

static void
hot_setFragmentBufferOffset(id self, SEL _cmd, uint64_t off, uint64_t i)
{
	if (om_enc_hot.setFragmentBufferOffset) {
		om_enc_hot.setFragmentBufferOffset(self, off, i);
	} else {
		hot_missing(self, _cmd);
	}
}

static void
hot_drawIndexed(id self, SEL _cmd, uint64_t prim, uint64_t count, uint64_t type, id ib, uint64_t ioff)
{
	if (om_enc_hot.drawIndexed) {
		om_enc_hot.drawIndexed(self, prim, count, type, ib, ioff);
	} else {
		hot_missing(self, _cmd);
	}
}

static void
hot_setDepthStencilState(id self, SEL _cmd, id dss)
{
	if (om_enc_hot.setDepthStencilState) {
		om_enc_hot.setDepthStencilState(self, dss);
	} else {
		NOTE(self, _cmd);       /* accepted: no depth/stencil attachment is ever used */
	}
}

/* class_addMethod that leaves an existing method alone (the draw code may add its own first) */
static void
add_soft(Class c, const char *sel, void *imp, const char *types)
{
	(void)class_addMethod(c, sel_registerName(sel), (IMP)imp, types);
}

/* ------------------------------------------------------------ registration */

#define REGION "{?={?=QQQ}{?=QQQ}}"

int
om_surface_init(Class dev)
{
	int ok = 1;
	Class c = g_cls[K_TEX];
	ok &= om_add(c, "width", (void *)tex_width, "Q16@0:8");
	ok &= om_add(c, "height", (void *)tex_height, "Q16@0:8");
	ok &= om_add(c, "depth", (void *)tex_depth, "Q16@0:8");
	ok &= om_add(c, "pixelFormat", (void *)tex_pixelFormat, "Q16@0:8");
	ok &= om_add(c, "textureType", (void *)tex_textureType, "Q16@0:8");
	ok &= om_add(c, "usage", (void *)tex_usage, "Q16@0:8");
	ok &= om_add(c, "storageMode", (void *)tex_storageMode, "Q16@0:8");
	ok &= om_add(c, "cpuCacheMode", (void *)tex_cpuCacheMode, "Q16@0:8");
	ok &= om_add(c, "resourceOptions", (void *)tex_resourceOptions, "Q16@0:8");
	ok &= om_add(c, "mipmapLevelCount", (void *)tex_mipmapLevelCount, "Q16@0:8");
	ok &= om_add(c, "sampleCount", (void *)tex_sampleCount, "Q16@0:8");
	ok &= om_add(c, "arrayLength", (void *)tex_arrayLength, "Q16@0:8");
	ok &= om_add(c, "allocatedSize", (void *)tex_allocatedSize, "Q16@0:8");
	ok &= om_add(c, "gpuAddress", (void *)tex_gpuAddress, "Q16@0:8");
	ok &= om_add(c, "isFramebufferOnly", (void *)tex_no, "B16@0:8");
	ok &= om_add(c, "iosurface", (void *)tex_iosurface, "^{__IOSurface=}16@0:8");
	ok &= om_add(c, "iosurfacePlane", (void *)tex_iosurfacePlane, "Q16@0:8");
	ok &= om_add(c, "parentTexture", (void *)tex_parentTexture, "@16@0:8");
	ok &= om_add(c, "parentRelativeLevel", (void *)tex_zero, "Q16@0:8");
	ok &= om_add(c, "parentRelativeSlice", (void *)tex_zero, "Q16@0:8");
	ok &= om_add(c, "rotation", (void *)tex_zero, "Q16@0:8");
	ok &= om_add(c, "protectionOptions", (void *)tex_protectionOptions, "Q16@0:8");
	ok &= om_add(c, "oceanIOSurfaceMode", (void *)tex_oceanIOSurfaceMode, "Q16@0:8");
	ok &= om_add(c, "oceanResourceBacking", (void *)tex_oceanResourceBacking, "Q16@0:8");
	ok &= om_add(c, "swizzle", (void *)tex_swizzle, "{?=CCCC}16@0:8");
	ok &= om_add(c, "isDrawable", (void *)tex_no, "B16@0:8");
	ok &= om_add(c, "isCompressed", (void *)tex_no, "B16@0:8");
	ok &= om_add(c, "isPurgeable", (void *)tex_no, "B16@0:8");
	ok &= om_add(c, "isComplete", (void *)tex_yes, "B16@0:8");
	ok &= om_add(c, "waitUntilComplete", (void *)tex_wait_complete, "v16@0:8");
	ok &= om_add(c, "allowGPUOptimizedContents", (void *)tex_no, "B16@0:8");
	ok &= om_add(c, "setPurgeableState:", (void *)tex_setPurgeableState, "Q24@0:8Q16");
	ok &= om_add(c, "setOwnerWithIdentity:", (void *)tex_setOwnerWithIdentity, "i20@0:8I16");
	ok &= om_add(c, "replaceRegion:mipmapLevel:withBytes:bytesPerRow:", (void *)tex_replace,
	    "v88@0:8" REGION "16Q64r^v72Q80");
	ok &= om_add(c, "replaceRegion:mipmapLevel:slice:withBytes:bytesPerRow:bytesPerImage:", (void *)tex_replace_slice,
	    "v104@0:8" REGION "16Q64Q72r^v80Q88Q96");
	ok &= om_add(c, "getBytes:bytesPerRow:fromRegion:mipmapLevel:", (void *)tex_getbytes,
	    "v88@0:8^v16Q24" REGION "32Q80");
	ok &= om_add(c, "getBytes:bytesPerRow:bytesPerImage:fromRegion:mipmapLevel:slice:", (void *)tex_getbytes_slice,
	    "v104@0:8^v16Q24Q32" REGION "40Q88Q96");
	ok &= om_add(c, "newTextureViewWithPixelFormat:", (void *)tex_view, "@24@0:8Q16");
	ok &= om_add(c, "newTextureViewWithPixelFormat:textureType:levels:slices:", (void *)tex_view4,
	    "@64@0:8Q16Q24{_NSRange=QQ}32{_NSRange=QQ}48");
	ok &= om_add(c, "newTextureViewWithPixelFormat:textureType:levels:slices:swizzle:", (void *)tex_view5,
	    "@68@0:8Q16Q24{_NSRange=QQ}32{_NSRange=QQ}48{?=CCCC}64");
	ok &= om_add(c, "dealloc", (void *)res_dealloc, "v16@0:8");
	om_adopt(c, "MTLTexture");
	om_adopt(c, "MTLTextureImplementation");

	/* buffers: the purgeable/owner SPI CoreAnimation's pools use */
	ok &= om_add(g_cls[K_BUF], "setOwnerWithIdentity:", (void *)tex_setOwnerWithIdentity, "i20@0:8I16");
	ok &= om_add(g_cls[K_BUF], "protectionOptions", (void *)tex_zero, "Q16@0:8");
	ok &= om_add(g_cls[K_BUF], "isPurgeable", (void *)tex_no, "B16@0:8");

	c = g_cls[K_DSS];
	ok &= om_add(c, "readsDepth", (void *)dss_no, "B16@0:8");
	ok &= om_add(c, "writesDepth", (void *)dss_no, "B16@0:8");
	ok &= om_add(c, "readsStencil", (void *)dss_no, "B16@0:8");
	ok &= om_add(c, "writesStencil", (void *)dss_no, "B16@0:8");
	ok &= om_add(c, "dealloc", (void *)dss_dealloc, "v16@0:8");
	om_adopt(c, "MTLDepthStencilState");

	c = g_cls[K_RENC];
	add_soft(c, "setFragmentTexture:atIndex:", (void *)hot_setFragmentTexture, "v32@0:8@16Q24");
	add_soft(c, "setFragmentSamplerState:atIndex:", (void *)hot_setFragmentSamplerState, "v32@0:8@16Q24");
	add_soft(c, "setVertexBuffer:offset:atIndex:", (void *)hot_setVertexBuffer, "v40@0:8@16Q24Q32");
	add_soft(c, "setVertexBufferOffset:atIndex:", (void *)hot_setVertexBufferOffset, "v32@0:8Q16Q24");
	add_soft(c, "setFragmentBuffer:offset:atIndex:", (void *)hot_setFragmentBuffer, "v40@0:8@16Q24Q32");
	add_soft(c, "setFragmentBufferOffset:atIndex:", (void *)hot_setFragmentBufferOffset, "v32@0:8Q16Q24");
	add_soft(c, "drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:", (void *)hot_drawIndexed,
	    "v56@0:8Q16Q24Q32@40Q48");
	add_soft(c, "setDepthStencilState:", (void *)hot_setDepthStencilState, "v24@0:8@16");

	ok &= om_add(dev, "newTextureWithDescriptor:", (void *)dev_newTextureWithDescriptor, "@24@0:8@16");
	ok &= om_add(dev, "newTextureWithDescriptor:iosurface:plane:", (void *)dev_newTextureWithIOSurface,
	    "@40@0:8@16^{__IOSurface=}24Q32");
	ok &= om_add(dev, "newTextureWithBytesNoCopy:length:descriptor:deallocator:", (void *)dev_newTextureWithBytesNoCopy,
	    "@48@0:8^v16Q24@32@?40");
	ok &= om_add(dev, "newDepthStencilStateWithDescriptor:", (void *)dev_newDepthStencilState, "@24@0:8@16");
	ok &= om_add(dev, "oceanSetScanoutSurfaceID:", (void *)dev_oceanSetScanoutSurfaceID, "v20@0:8I16");
	ok &= om_add(dev, "oceanSetScanoutPublishGPU:", (void *)dev_oceanSetScanoutPublishGPU, "v20@0:8B16");
	ok &= om_add(dev, "oceanScanoutPublishes", (void *)dev_oceanScanoutPublishes, "Q16@0:8");
	/* respondsToSelector:-checked by CoreAnimation; NO: no 12-bit packed YCbCr */
	ok &= om_add(dev, "supportsYCBCRPackedFormats12", (void *)dev_no, "B16@0:8");
	ok &= om_add(dev, "supportsYCBCRFormats", (void *)dev_no, "B16@0:8");
	ok &= om_add(dev, "supportsYCBCRFormats12", (void *)dev_no, "B16@0:8");
	ok &= om_add(dev, "supportsYCBCRFormatsPQ", (void *)dev_no, "B16@0:8");
	ok &= om_add(dev, "supportsYCBCRFormatsXR", (void *)dev_no, "B16@0:8");
	ok &= om_add(dev, "supportsYCBCRPackedFormatsPQ", (void *)dev_no, "B16@0:8");
	ok &= om_add(dev, "supportsYCBCRPackedFormatsXR", (void *)dev_no, "B16@0:8");
	ok &= om_add(dev, "supportsExtendedXR10Formats", (void *)dev_no, "B16@0:8");
	ok &= om_add(dev, "supportsTileShaders", (void *)om_supportsTileShaders_tramp, "B16@0:8");
	ok &= om_add(dev, "supportsMemorylessRenderTargets", (void *)dev_no, "B16@0:8");
	/* 0 keeps CoreAnimation's zero-copy linear texture path (copy_image_to_texture) off */
	ok &= om_add(dev, "deviceLinearReadOnlyTextureAlignmentBytes", (void *)dev_zero, "Q16@0:8");
	/* is_viable_texture_from_iosurface: the kernel's 64-byte surface row alignment */
	ok &= om_add(dev, "iosurfaceReadOnlyTextureAlignmentBytes", (void *)dev_64, "Q16@0:8");
	ok &= om_add(dev, "minimumLinearTextureAlignmentForPixelFormat:", (void *)dev_64_fmt, "Q24@0:8Q16");
	ok &= om_add(dev, "minimumTextureBufferAlignmentForPixelFormat:", (void *)dev_64_fmt, "Q24@0:8Q16");
	return ok;
}

/* OCEANMETAL_DUMP (render.c draws, cmdbuf.c readback): what a texture is */
void
om_res_describe(struct line *l, struct om_res *r)
{
	if (r == NULL) {
		put_s(l, "none");
		return;
	}
	struct om_res *o = om_root(r);
	put_u(l, r->w);
	put_s(l, "x");
	put_u(l, r->ht);
	put_s(l, " fmt ");
	put_u(l, r->fmt);
	put_s(l, " pitch ");
	put_u(l, r->pitch);
	if (o->gpitch) {
		put_s(l, " (GPU ");
		put_u(l, o->gpitch);
		put_s(l, ")");
	}
	put_s(l, " ga ");
	put_x(l, o->ga + r->view_off);
	if (o->surf) {
		put_s(l, " surface ");
		put_u(l, IOSurfaceGetID(o->surf));
		put_s(l, " plane ");
		put_u(l, o->plane);
		put_s(l, o->surf_mode == OM_SURF_IMPORT ? " import" : o->surf_mode == OM_SURF_COPY ? " copy" :
			 o->surf_mode == OM_SURF_REPACK ? " repack" : o->surf_mode == OM_SURF_SCANOUT ? (o->scan_shadow ? " scanout (private copy: IOSurface)" : " scanout (private copy: OGPU_ALLOC)") :
			 " (not on the GPU yet)");
	}
}
