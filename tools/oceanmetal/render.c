/*
 * OceanMetal M8: render pipelines from the AOT shader cache, sampler
 * states, and the render command encoder's state and draws, emitted with
 * tools/metalsh/ocean_a5xx_emit (Mesa freedreno a5xx port) through
 * m8core.c.
 *
 * Pipeline: newRenderPipelineStateWithDescriptor:error: (objects.c calls
 * om_m8_pipeline_new when the descriptor has functions) reads the vertex and
 * fragment OceanMTLFunctions' cache entries, the vertex descriptor and the
 * colour attachments (format, blending, write mask), checks them with
 * oa5_check_pipeline (varying linkage by name, vertex attributes, formats)
 * and uploads both shaders' code into a shared code heap (OceanMTLBuffers of
 * 512 KB, one copy per cache entry). The options/reflection and
 * completionHandler variants go through the same path (reflection nil).
 *
 * Encoder: the vertex / fragment buffer, bytes, texture and sampler slots,
 * viewport, scissor, cull mode, winding and blend colour are kept per
 * encoder. Draws are written straight into the command buffer's stream
 * (m8core.c om_m8_emit_ex, no relocation table). The first draw of a render
 * pass emits the complete sequence (restore, sysmem prep, state, draw, CCU
 * flush), as the M6 draws do; a draw that directly follows another M8 draw
 * of the same encoder in the stream takes that draw's CCU flush back off and
 * continues the pass: no restore / sysmem prep, and no program packets when
 * the pipeline is the same (each pipeline's program state is prebaked once,
 * oa5_prebake), as Mesa's batches do. Resources are kept and listed in the
 * command buffer once per encoder, not once per draw.
 * OCEANMETAL_DRAW_FULL=1 restores the complete sequence for every draw.
 * Constant-buffer ranges the shaders push (ubo_push) are copied into the
 * stream when the draw is encoded (so a buffer written after the draw is
 * encoded but before commit is not seen there: differs from Metal); vertex
 * buffers, index buffers, ldc/SSBO buffers and textures are read by the GPU
 * at execution. set*Bytes: data lives in an arena buffer shared by every
 * encoder of the process (bump allocated, see arena_alloc_aligned), kept
 * alive by each command buffer that uses it.
 *
 * Default state is Mesa-faithful except one choice of tools/oceangpu/
 * gen-pipe.py (M7: VPC_VAR_DISABLE with the position locations). The FS
 * thread size is the cache entry's (FOUR_QUADS for OSC_F_DOUBLE_THREADSIZE,
 * mkcache.py's A506 occupancy policy, docs/metal-shader-perf.md section 4:
 * twice the fibres for the hot CoreAnimation shaders); OCEANMETAL_FS_TWO_QUADS=1
 * forces TWO_QUADS for every FS as M7 did, which makes the M8 test's stream
 * equal M7's dword for dword (m8-check.py checks both). OCEANMETAL_MESA_STATE=1
 * drops the VPC_VAR_DISABLE choice too.
 *
 * SPDX-License-Identifier: MIT
 */
#include "runtime.h"
#include "om.h"
#include "m8.h"
#include "om_objc.h"
#include "m8core.h"
#include "m10core.h"    /* om_place_draw: a draw's place in the growable stream */
#include "omlife.h"     /* om_wait_retire: recycling arenas under handle pressure */
uint64_t om_now_ms(void);      /* cmdbuf.c */

#define NOTE(self, cmd) om_note(ORIG_IMPL, (self), (cmd), NULL, NULL)

static uint32_t g_compat = OA5_COMPAT_VARMASK_WITH_POS;

static void
logm(const char *a, const char *b, const char *c)
{
	struct line l;
	line_begin(&l);
	put_s(&l, a);
	if (b) {
		put_s(&l, b);
	}
	if (c) {
		put_s(&l, c);
	}
	line_emit(&l);
}

static int
add(Class c, const char *sel, void *imp, const char *types)
{
	if (!class_addMethod(c, sel_registerName(sel), (IMP)imp, types)) {
		om_log("class_addMethod failed: ", sel);
		return 0;
	}
	return 1;
}

static struct oa5_addr
ga_addr(uint64_t ga)
{
	struct oa5_addr a = { ga ? 0u : OA5_NO_BO, 0, ga };
	return a;
}

/* ------------------------------------------------------------ code heap */

#define HEAP_CHUNK      (512u << 10)
#define HEAP_MAXCHUNKS  8
#define HEAP_MAXENT     1024

static os_unfair_lock g_heap_lock;
static id g_heap[HEAP_MAXCHUNKS];
static uint32_t g_heap_used[HEAP_MAXCHUNKS], g_nheap;
static struct {
	const struct osc_entry *e;
	uint32_t chunk, off;
} g_heap_ent[HEAP_MAXENT];
static uint32_t g_nheap_ent;

/* the code of cache entry E in the heap: chunk and offset; -1 on failure */
static int
heap_code(id dev, const struct osc_file *f, const struct osc_entry *e, uint32_t *chunk, uint32_t *off)
{
	int ok = -1;
	os_unfair_lock_lock(&g_heap_lock);
	for (uint32_t i = 0; i < g_nheap_ent; i++) {
		if (g_heap_ent[i].e == e) {
			*chunk = g_heap_ent[i].chunk;
			*off = g_heap_ent[i].off;
			ok = 0;
			goto out;
		}
	}
	uint32_t bytes = e->code_dwords * 4u;
	if (bytes > HEAP_CHUNK || g_nheap_ent >= HEAP_MAXENT) {
		goto out;
	}
	if (g_nheap == 0 || g_heap_used[g_nheap - 1] + bytes > HEAP_CHUNK) {
		if (g_nheap >= HEAP_MAXCHUNKS) {
			goto out;
		}
		/* MTLResourceCPUCacheModeWriteCombined: the CPU only writes the code (M10: a
		 * write-combined mapping the GPU reads directly) */
		id b = ((id (*)(id, SEL, uint64_t, uint64_t))objc_msgSend)(dev, S_("newBufferWithLength:options:"),
		    HEAP_CHUNK, 1);
		if (b == NULL) {
			goto out;
		}
		(void)m_id_id(b, "setLabel:", OCEAN_CFSTR("com.ocean.metal.shader-code"));
		g_heap[g_nheap] = b;
		g_heap_used[g_nheap++] = 0;
	}
	uint32_t c = g_nheap - 1, o = g_heap_used[c];
	uint8_t *cpu = ((uint8_t *(*)(id, SEL))objc_msgSend)(g_heap[c], S_("contents"));
	if (cpu == NULL) {
		goto out;
	}
	memcpy(cpu + o, osc_code(f, e), bytes);
	g_heap_used[c] = (o + bytes + 63u) & ~63u;
	g_heap_ent[g_nheap_ent].e = e;
	g_heap_ent[g_nheap_ent].chunk = c;
	g_heap_ent[g_nheap_ent++].off = o;
	*chunk = c;
	*off = o;
	ok = 0;
out:
	os_unfair_lock_unlock(&g_heap_lock);
	return ok;
}

int
om_code_heap(id dev, const struct osc_file *f, const struct osc_entry *e, id *buf, uint32_t *off)
{
	uint32_t chunk;
	if (heap_code(dev, f, e, &chunk, off) != 0) {
		return -1;
	}
	*buf = g_heap[chunk];
	return 0;
}

/* ------------------------------------------------------------ pipeline */

struct m8_pipe {
	struct oa5_pipeline p;
	uint32_t vs_chunk, vs_off, fs_chunk, fs_off;
	int has_fb;                     /* FS is a generic stand-in (library.c om_fc_fallback) */
	struct om_fc_fallback fb;
	/* the program packets (oa5_prebake), made at the first draw for these code addresses */
	int baked;
	uint64_t baked_vs, baked_fs;
	struct oa5_prebaked pb;
	uint64_t serial;                /* unique per pipeline (a freed one's address may come back) */
	int luma;                       /* the FS is CoreAnimation's luma_boost_* (luma_skip) */
};
static uint64_t g_pipe_serial;

static void
pipe_error(id *error, const char *msg)
{
	logm("newRenderPipelineStateWithDescriptor: ", msg, ": nil");
	if (error) {
		*error = om_nserror("newRenderPipelineStateWithDescriptor", msg);
	}
}

void *
om_m8_pipeline_new(id dev, id desc, id *error)
{
	if (error) {
		*error = NULL;
	}
	const struct osc_file *f = om_shader_cache();
	id vf = m_id(desc, "vertexFunction"), ff = m_id(desc, "fragmentFunction");
	if (f == NULL) {
		pipe_error(error, "no shader cache (OCEANMETAL_SHADER_CACHE or OceanMetal.bundle/ocean-shaders.cache)");
		return NULL;
	}
	if (!om_is_function(vf) || !om_is_function(ff)) {
		pipe_error(error, "needs a vertex and a fragment function from an OceanMTLLibrary");
		return NULL;
	}
	const char *why = NULL;
	const struct osc_entry *vs = om_function_entry(vf, &why);
	if (vs == NULL) {
		pipe_error(error, why ? why : "vertex function has no cache entry");
		return NULL;
	}
	const struct osc_entry *fs = om_function_entry(ff, &why);
	if (fs == NULL) {
		pipe_error(error, why ? why : "fragment function has no cache entry");
		return NULL;
	}
	struct om_m8_color color[8];
	memset(color, 0, sizeof(color));
	id cas = m_id(desc, "colorAttachments");
	for (unsigned i = 0; i < 8; i++) {
		id ca = m_at(cas, i);
		color[i].pixel_format = (uint32_t)m_u64(ca, "pixelFormat");
		color[i].blend.enable = m_bool(ca, "isBlendingEnabled");
		color[i].blend.rgb_op = (uint8_t)m_u64(ca, "rgbBlendOperation");
		color[i].blend.alpha_op = (uint8_t)m_u64(ca, "alphaBlendOperation");
		color[i].blend.src_rgb = (uint8_t)m_u64(ca, "sourceRGBBlendFactor");
		color[i].blend.dst_rgb = (uint8_t)m_u64(ca, "destinationRGBBlendFactor");
		color[i].blend.src_alpha = (uint8_t)m_u64(ca, "sourceAlphaBlendFactor");
		color[i].blend.dst_alpha = (uint8_t)m_u64(ca, "destinationAlphaBlendFactor");
		color[i].blend.write_mask = (uint8_t)m_u64(ca, "writeMask");
	}
	struct oa5_vertex_attr attr[31];
	struct oa5_vertex_layout layout[31];
	memset(attr, 0, sizeof(attr));
	memset(layout, 0, sizeof(layout));
	id vd = m_id(desc, "vertexDescriptor");
	if (vd) {
		id as = m_id(vd, "attributes"), ls = m_id(vd, "layouts");
		for (unsigned i = 0; i < 31; i++) {
			id a = m_at(as, i), lo = m_at(ls, i);
			attr[i].format = (uint32_t)m_u64(a, "format");
			attr[i].offset = (uint32_t)m_u64(a, "offset");
			attr[i].buffer = (uint32_t)m_u64(a, "bufferIndex");
			layout[i].stride = (uint32_t)m_u64(lo, "stride");
			layout[i].step_function = (uint32_t)m_u64(lo, "stepFunction");
			layout[i].step_rate = (uint32_t)m_u64(lo, "stepRate");
			if (attr[i].format && attr[i].buffer >= 31) {
				pipe_error(error, "vertex attribute buffer index >= 31");
				return NULL;
			}
		}
	}
	uint64_t samples = m_u64(desc, "rasterSampleCount");
	if (samples > 1) {
		pipe_error(error, "MSAA (rasterSampleCount > 1) is not supported");
		return NULL;
	}
	if (m_u64(desc, "depthAttachmentPixelFormat") || m_u64(desc, "stencilAttachmentPixelFormat")) {
		om_log("newRenderPipelineStateWithDescriptor: depth/stencil attachment formats are ignored ",
		    "(no depth/stencil rendering yet)");
	}
	struct m8_pipe *P = calloc(1, sizeof(*P));
	if (P == NULL) {
		return NULL;
	}
	P->serial = __atomic_add_fetch(&g_pipe_serial, 1, __ATOMIC_RELAXED);
	char msg[192];
	const struct om_fc_fallback *fb = om_function_fallback(ff);
	if (fb) {
		P->has_fb = 1;
		P->fb = *fb;
	}
	{
		const char *fn = osc_str(f, fs->name), *pre = "luma_boost_";
		unsigned k = 0;
		while (fn && pre[k] && fn[k] == pre[k]) {
			k++;
		}
		P->luma = fn && pre[k] == 0;
	}
	if (om_m8_pipeline_init_ex(&P->p, f, vs, fs, 8, color, attr, layout, m_bool(desc, "isAlphaToCoverageEnabled"),
	        g_compat, P->has_fb ? P->fb.unlinked_ok : NULL, msg, sizeof(msg)) != 0) {
		pipe_error(error, msg);
		free(P);
		return NULL;
	}
	if (heap_code(dev, f, vs, &P->vs_chunk, &P->vs_off) != 0 || heap_code(dev, f, fs, &P->fs_chunk, &P->fs_off) != 0) {
		pipe_error(error, "shader code heap full or no buffer");
		free(P);
		return NULL;
	}
	struct line l;
	line_begin(&l);
	put_s(&l, "newRenderPipelineStateWithDescriptor: ");
	put_s(&l, osc_str(f, vs->name));
	put_s(&l, " (entry ");
	put_u(&l, (uint64_t)(vs - f->entries));
	put_s(&l, ") + ");
	put_s(&l, osc_str(f, fs->name));
	put_s(&l, " (entry ");
	put_u(&l, (uint64_t)(fs - f->entries));
	put_s(&l, "), ");
	put_u(&l, P->p.nr_cbufs);
	put_s(&l, " colour attachment(s), format ");
	put_u(&l, P->p.color_format[0]);
	put_s(&l, P->p.blend[0].enable ? ", blending" : "");
	put_s(&l, P->has_fb ? ", FS is the generic fallback (config buffer bound by the driver)" : "");
	put_s(&l, ": ok");
	line_emit(&l);
	return P;
}

void
om_m8_pipeline_free(void *p)
{
	free(p);        /* the code stays in the heap (shared, one copy per cache entry) */
}

/* -[device newRenderPipelineStateWithDescriptor:options:reflection:error:] */
static id
dev_newRPSOptions(id self, SEL _cmd, id desc, uint64_t options, id *reflection, id *error)
{
	(void)options;
	NOTE(self, _cmd);
	if (reflection) {
		*reflection = NULL;
	}
	return ((id (*)(id, SEL, id, id *))objc_msgSend)(self, S_("newRenderPipelineStateWithDescriptor:error:"), desc,
	    error);
}

/* completionHandler variants: synchronous, then the block (pipeline, error) */
static void
dev_newRPSHandler(id self, SEL _cmd, id desc, void *block)
{
	NOTE(self, _cmd);
	id err = NULL;
	id ps = ((id (*)(id, SEL, id, id *))objc_msgSend)(self, S_("newRenderPipelineStateWithDescriptor:error:"), desc,
	    &err);
	if (block) {
		((void (*)(void *, id, id))((struct om_block_lit *)block)->invoke)(block, ps, err);
	}
	if (ps) {
		objc_release(ps);
	}
}

static void
dev_newRPSOptionsHandler(id self, SEL _cmd, id desc, uint64_t options, void *block)
{
	(void)options;
	NOTE(self, _cmd);
	id err = NULL;
	id ps = ((id (*)(id, SEL, id, id *))objc_msgSend)(self, S_("newRenderPipelineStateWithDescriptor:error:"), desc,
	    &err);
	if (block) {
		((void (*)(void *, id, id, id))((struct om_block_lit *)block)->invoke)(block, ps, NULL, err);
	}
	if (ps) {
		objc_release(ps);
	}
}

/* ------------------------------------------------------------ sampler */

static Class g_samp_cls;
static id g_device_any;          /* the device that made the samplers (not retained) */
static long g_samp_ivoff;

struct m8_samp {
	struct oa5_sampler s;
	id label;
};

static struct m8_samp *
SAMP(id o)
{
	if (o == NULL || object_getClass(o) != g_samp_cls) {
		return NULL;
	}
	return *(struct m8_samp **)((char *)o + g_samp_ivoff);
}

/*
 * Anisotropic samplers (docs/60fps-plan.md section 9): CoreAnimation sets maxAnisotropy on some
 * sampler states. texture_view binds level 0 only, so an anisotropic sampler is up to that many
 * bilinear taps at level 0 along the footprint's long axis for a minified texture. The first
 * few are logged; OCEANMETAL_ANISO_MAX=N (1..16, default 16: as asked) caps them (1: plain
 * bilinear, cheaper and less sharp for a texture squeezed more one way than the other).
 */
static void
aniso_cap(struct oa5_sampler *s)
{
	static int cap = -1;
	static uint32_t nlog;
	if (cap < 0) {
		const char *e = getenv("OCEANMETAL_ANISO_MAX");
		int v = 0;
		for (; e && *e >= '0' && *e <= '9' && v < 100; e++) {
			v = v * 10 + (*e - '0');
		}
		cap = v >= 1 && v <= 16 ? v : 16;
	}
	if (s->max_anisotropy <= 1) {
		return;
	}
	if (__atomic_fetch_add(&nlog, 1, __ATOMIC_RELAXED) < 8) {
		struct line l;
		line_begin(&l);
		put_s(&l, "sampler with maxAnisotropy ");
		put_u(&l, s->max_anisotropy);
		put_s(&l, " (min / mag / mip filter ");
		put_u(&l, s->min_filter);
		put_s(&l, " / ");
		put_u(&l, s->mag_filter);
		put_s(&l, " / ");
		put_u(&l, s->mip_filter);
		put_s(&l, "; the first 8 logged)");
		put_s(&l, cap < s->max_anisotropy ? ": capped by OCEANMETAL_ANISO_MAX" : "");
		line_emit(&l);
	}
	if (cap < s->max_anisotropy) {
		s->max_anisotropy = (uint8_t)cap;
	}
}

static id
dev_newSamplerStateWithDescriptor(id self, SEL _cmd, id d)
{
	NOTE(self, _cmd);
	g_device_any = self;
	struct m8_samp *S = calloc(1, sizeof(*S));
	if (S == NULL) {
		return NULL;
	}
	if (d) {
		om_m8_sampler_init(&S->s, (uint32_t)m_u64(d, "minFilter"), (uint32_t)m_u64(d, "magFilter"),
		    (uint32_t)m_u64(d, "mipFilter"), (uint32_t)m_u64(d, "sAddressMode"), (uint32_t)m_u64(d, "tAddressMode"),
		    (uint32_t)m_u64(d, "rAddressMode"), (uint32_t)m_u64(d, "maxAnisotropy"),
		    (uint32_t)m_u64(d, "compareFunction"), m_bool(d, "normalizedCoordinates"),
		    (uint32_t)m_u64(d, "borderColor"), m_float(d, "lodMinClamp"), m_float(d, "lodMaxClamp"));
		m_set(&S->label, m_id(d, "label"));
		aniso_cap(&S->s);
	} else {
		/* MTLSamplerDescriptor defaults */
		om_m8_sampler_init(&S->s, 0, 0, 0, 0, 0, 0, 1, 0, 1, 0, 0.0f, 3.40282347e38f);
	}
	id o = m_id(m_id((id)g_samp_cls, "alloc"), "init");
	if (o == NULL) {
		free(S);
		return NULL;
	}
	*(struct m8_samp **)((char *)o + g_samp_ivoff) = S;
	return o;
}

const struct oa5_sampler *
om_sampler_state(id s)
{
	struct m8_samp *S = SAMP(s);
	return S ? &S->s : NULL;
}

static id samp_label(id self, SEL _cmd) { NOTE(self, _cmd); struct m8_samp *S = SAMP(self); return S ? S->label : NULL; }

static id samp_device(id self, SEL _cmd) { NOTE(self, _cmd); return g_device_any; }

static void
samp_dealloc(id self, SEL _cmd)
{
	(void)_cmd;
	struct m8_samp *S = SAMP(self);
	if (S) {
		m_set(&S->label, NULL);
		free(S);
	}
	struct objc_super sup = { self, objc_getClass("NSObject") };
	((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, S_("dealloc"));
}

static id
samp_forward(id self, SEL _cmd, SEL sel)
{
	(void)_cmd;
	om_note(ORIG_FWD, self, sel, "not implemented: forwarded to the null sink (returns 0/nil)", NULL);
	return g_sink;
}

/* ------------------------------------------------------------ encoder state */

#define ARENA_SIZE      OM_ARENA_SIZE
#define DRAW_MAXDW      (24u << 10)     /* stream room one draw may need */
#define KEEP_MAX        64u

/*
 * A cached copy of an arena's set*Bytes data (malloc'ed, reference counted: the current arena
 * holds one reference, each slot whose bytes are in it one). The arena is write-combined, and the
 * emitter copies a draw's pushed constant ranges out of its buffers 4 bytes at a time
 * (ocean_a5xx_emit.c emit_consts): from the arena each of those was an uncached load, for every
 * draw. The draw now reads this copy, and so does bind_bytes' unchanged-bytes test.
 */
struct arena_sh {
	uint32_t refs;
	uint8_t b[OM_ARENA_SIZE];
};

static void
sh_unref(struct arena_sh *sh)
{
	if (sh && __atomic_sub_fetch(&sh->refs, 1, __ATOMIC_ACQ_REL) == 0) {
		free(sh);
	}
}

struct m8_bind {
	id obj;                 /* retained */
	uint64_t off;
	uint64_t len;           /* 0: to the end of the buffer (set*Buffer); set*Bytes: the length */
	const uint8_t *cpu;     /* set*Bytes: the bytes' cached copy (in SH), NULL otherwise */
	struct arena_sh *sh;    /* set*Bytes: the copy's block, one reference */
};

struct m8_enc {
	struct m8_bind buf[2][31];      /* [0] vertex stage (also vertex fetch), [1] fragment */
	id tex[2][31];
	id samp[2][16];
	double vp[6];
	int vp_set;
	uint64_t sc[4];
	int sc_set;
	uint8_t cull;
	uint64_t winding;               /* MTLWinding: 0 clockwise, 1 counter-clockwise */
	float blend[4];
	uint32_t ndraws;
	int fill_logged;
	/* bound slots (bit i: buf / tex / samp [stage][i] is not nil): a draw visits only those */
	uint32_t bufm[2], texm[2], sampm[2];
	/* the render pass so far: the stream length and CPU step count after this encoder's last M8
	 * draw, and its pipeline (a draw continues the pass when nothing came in between) */
	uint32_t cont_end, cont_steps;
	uint64_t cont_pipe;             /* its m8_pipe serial, 0: none */
	float gm_vp[6];                 /* a GMEM recording: the previous recorded draw's viewport */
	float sys_vp[6];                /* in memory: the previous draw's viewport (sys_vp_ok), OCEANMETAL_VP_CACHE */
	int sys_vp_ok;
	/* the rectangles this encoder's continued pass drew since the last colour flush (the pass's
	 * first draw in the stream or the last framebuffer-fetch barrier): om_fbw_need decides */
	struct om_fbw fbw;
	/* objects this encoder's command buffer already keeps (m_keep) and lists (om_cb_use_*) */
	id kept[KEEP_MAX];
	uint32_t nkept;
};

/*
 * Arena buffers (set*Bytes data, border colours, texture tables) are reused:
 * the full arena goes back to this pool, and is handed out again once the
 * pool holds its only reference (every command buffer that used it has been
 * released, which is after its GPU work finished: cmdbuf.c retains command
 * buffers while they are in flight). One arena is current for the whole
 * process (g_cur_arena): every encoder bump-allocates from it, so a frame of
 * CoreAnimation's (several render passes, an encoder each) fills one 64 KB
 * arena after the other instead of taking one per encoder (boot 115: up to
 * 248 of the kernel's 256 handles in use, most of them 64 KB buffers, and an
 * OGPU_ALLOC + OGPU_MAP + OGPU_FREE per encoder and frame once the 8-entry
 * pool overflowed). Bytes handed out are never written again: an arena
 * restarts at 0 only when nothing but the pool holds it.
 */
#define ARENA_POOL 32
static os_unfair_lock g_arena_lock;
static id g_arena_pool[ARENA_POOL];
static uint32_t g_narena;
static uint32_t g_arena_waits;

/* a pooled arena nothing but the pool holds, or NULL */
static id
arena_pooled(void)
{
	static SEL rc;
	if (rc == NULL) {
		rc = S_("retainCount");
	}
	id b = NULL;
	os_unfair_lock_lock(&g_arena_lock);
	for (uint32_t i = 0; i < g_narena && b == NULL; i++) {
		if (((uint64_t (*)(id, SEL))objc_msgSend)(g_arena_pool[i], rc) == 1) {
			b = g_arena_pool[i];
			g_arena_pool[i] = g_arena_pool[--g_narena];
		}
	}
	os_unfair_lock_unlock(&g_arena_lock);
	return b;
}

/* An arena: a pooled one that is free, else a new buffer. When no buffer can be made (the
 * kernel's 256 handles or its memory used up even after objects.c's relief: boot 119, "no memory
 * for the texture table", and the frame failed), recycle instead: wait for in-flight command
 * buffers to retire until one of the pool's arenas is free again (at most 2 s), so a frame does
 * not fail for its border colours, texture tables or set*Bytes data. */
static id
arena_get(id dev)
{
	id b = arena_pooled();
	if (b) {
		return b;
	}
	OM_PERF_ADD(arena_new, 1);
	/* write-combined: the CPU only writes it (and the emitter reads a few constants back) */
	b = ((id (*)(id, SEL, uint64_t, uint64_t))objc_msgSend)(dev, S_("newBufferWithLength:options:"), ARENA_SIZE, 1);
	if (b) {
		(void)m_id_id(b, "setLabel:", OCEAN_CFSTR("com.ocean.metal.bytes-arena"));
		return b;
	}
	uint64_t t0 = om_now_ms();
	while (b == NULL && om_now_ms() - t0 < 2000) {
		uint32_t n = om_wait_retire(50);
		b = arena_pooled();
		if (b == NULL && n == 0) {
			(void)usleep(1000);     /* nothing in flight retired: the pool's arenas are held elsewhere */
		}
	}
	uint32_t k = g_arena_waits++;
	if (k < 8 || (k & 63) == 0) {
		logm("arena: no new buffer (GPU handles / memory used up): ",
		    b ? "recycled a pooled arena after in-flight work retired" : "none came free within 2 s", NULL);
	}
	return b;
}

/* takes the caller's reference */
static void
arena_put(id b)
{
	if (b == NULL) {
		return;
	}
	os_unfair_lock_lock(&g_arena_lock);
	if (g_narena < ARENA_POOL) {
		g_arena_pool[g_narena++] = b;
		b = NULL;
	}
	os_unfair_lock_unlock(&g_arena_lock);
	if (b) {
		objc_release(b);
	}
}

id om_arena_get(id dev) { return arena_get(dev); }
void om_arena_put(id b) { arena_put(b); }

/* memory warning (life.c): the pool lets go of its arenas (one GPU handle each; an arena an
 * in-flight command buffer still holds goes when that one is released) */
uint32_t om_render_trim(void);
uint32_t
om_render_trim(void)
{
	id spare[ARENA_POOL];
	os_unfair_lock_lock(&g_arena_lock);
	uint32_t n = g_narena;
	for (uint32_t i = 0; i < n; i++) {
		spare[i] = g_arena_pool[i];
	}
	g_narena = 0;
	os_unfair_lock_unlock(&g_arena_lock);
	for (uint32_t i = 0; i < n; i++) {
		objc_release(spare[i]);
	}
	return n;
}

static struct m8_enc *
enc_state(id enc)
{
	void **slot = om_enc_m8(enc);
	if (slot == NULL) {
		return NULL;
	}
	if (*slot == NULL) {
		*slot = calloc(1, sizeof(struct m8_enc));
	}
	return *slot;
}

void
om_m8_enc_free(void *p)
{
	struct m8_enc *st = p;
	if (st == NULL) {
		return;
	}
	for (int s = 0; s < 2; s++) {
		for (int i = 0; i < 31; i++) {
			m_set(&st->buf[s][i].obj, NULL);
			sh_unref(st->buf[s][i].sh);
			m_set(&st->tex[s][i], NULL);
		}
		for (int i = 0; i < 16; i++) {
			m_set(&st->samp[s][i], NULL);
		}
	}
	free(st);
}

static int g_draw_full;         /* OCEANMETAL_DRAW_FULL=1: the complete sequence for every draw */
/* OCEANMETAL_FB_OVERLAP (default 1; 0: off): a continued draw whose FS reads the render target
 * gets the framebuffer-fetch barrier only when its rectangle (viewport x scissor) overlaps one
 * drawn since the last colour flush (m8core.h om_fbw_need); off, every such draw drains the GPU
 * as before. OCEANMETAL_FB_BARRIER=all: also every FS that only declares [[color(n)]] (boot 115) */
static int g_fb_overlap = 1;

/*
 * OCEANMETAL_EMIT_SCRATCH (default 1; 0: the old way). The command stream and the arena (set*Bytes
 * data, border colours, indirect texture tables) are GPU memory mapped write-combined (cmdbuf.c
 * stream_get, render.c arena_get). The emitter writes them one dword at a time with computation in
 * between, and the texture-table code reads back from them (d[5] |= the address high bits: an
 * uncached load per texture). On the Cortex-A73 such stores leave the store buffer as many small
 * non-cacheable writes: boot 147's emitter took 28 us per CoreAnimation draw (15.6 in mtl-probe)
 * against 0.44 us on the PC for the same kind of stream (m8-host bench), i.e. memory-bound. With
 * this on, each draw is emitted into cached scratch memory (its dwords, its texture tables, its
 * border colours) and copied once with memcpy (16-byte stores, whole lines) into the stream and
 * the arena: the same bytes at the same places (r.n dwords at the ring's start).
 */
static int g_emit_scratch = 1;

/*
 * OCEANMETAL_VP_CACHE (default 0 for now; 1 on; docs/60fps-plan.md section 15): a draw continuing
 * the pass in memory whose viewport equals the previous draw's leaves out the WFI and the viewport
 * registers (ds.vp_cached, 11 dwords), as Mesa's fd5_emit_state does (it writes them, after a WFI,
 * only when FD_DIRTY_VIEWPORT) and as the GMEM recordings already do. The registers still hold the
 * previous draw's values: a continued draw follows it in the stream with nothing in between (its
 * fini is overwritten, om_place_draw). Every other continued draw drained the GPU once (the WFI).
 */
static int g_vp_cache;

/* OCEANMETAL_DRAW_PHASES (default 1; 0 off): the om_perf v4 phase timers of a draw (about 8 more
 * mach_absolute_time per draw); off, the "frame CPU (us per draw)" phases read 0 and the draw time
 * is the one without them (the timer's own cost: that line's "timer N ns") */
static int g_phases = 1;
#define PH_NOW() (g_phases ? mach_absolute_time() : 0)
#define PH_ADD_LOCKED(f, a, b) \
	do { \
		if (g_phases) { \
			OM_PERF_ADD_LOCKED(f, (b) - (a)); \
		} \
	} while (0)
#define PH_ADD(f, a, b) \
	do { \
		if (g_phases) { \
			OM_PERF_ADD(f, (b) - (a)); \
		} \
	} while (0)
#define SCRATCH_TT 8192u        /* one stage's indirect texture table (31 x 64 + 16 x 16 bytes fits) */
#define SCRATCH_BORDER 8192u    /* border colours: 64 entries of OA5_BORDER_COLOR_SIZE */
#define SCRATCH_DW (DRAW_MAXDW + 256u)
/* used under m8_draw_body's lock (one draw at a time) */
static uint32_t g_scr_dw[SCRATCH_DW];
static uint64_t g_scr_tt[2][SCRATCH_TT / 8], g_scr_border[SCRATCH_BORDER / 8];

/* OCEANMETAL_EMIT_SCRATCH: a draw emitted into cached memory goes out: its R->n dwords to DST (the
 * stream position the ring would have had), the texture tables and border colours to the arena */
static void
emit_scratch_out(uint32_t *dst, const struct oa5_ring *r, uint8_t *const wc_tt[2], const uint32_t n_tt[2],
    uint8_t *wc_border, uint32_t n_border)
{
	uint64_t t0 = PH_NOW();
	uint64_t bytes = (uint64_t)r->n * 4u;
	memcpy(dst, r->dw, (size_t)r->n * 4u);
	for (int s = 0; s < 2; s++) {
		if (wc_tt[s]) {
			memcpy(wc_tt[s], g_scr_tt[s], n_tt[s]);
			bytes += n_tt[s];
		}
	}
	if (wc_border) {
		memcpy(wc_border, g_scr_border, n_border);
		bytes += n_border;
	}
	PH_ADD_LOCKED(emit_copy_ticks, t0, mach_absolute_time());
	OM_PERF_ADD_LOCKED(emit_copy_bytes, bytes);
}

/* private, for mtl-probe's CA frame diagnostics: OCEANMETAL_DRAW_FULL at run time */
static void
dev_oceanSetDrawFull(id self, SEL _cmd, BOOL on)
{
	NOTE(self, _cmd);
	g_draw_full = on ? 1 : 0;
}

/* private, for mtl-probe's fb-fetch overlap test: OCEANMETAL_FB_OVERLAP at run time (an A/B of the pixels) */
static void
dev_oceanSetFbOverlap(id self, SEL _cmd, BOOL on)
{
	NOTE(self, _cmd);
	g_fb_overlap = on ? 1 : 0;
}

/* private, for mtl-probe's viewport-cache test: OCEANMETAL_VP_CACHE at run time (an A/B of the pixels) */
static void
dev_oceanSetVpCache(id self, SEL _cmd, BOOL on)
{
	NOTE(self, _cmd);
	g_vp_cache = on ? 1 : 0;
}

/* private, for mtl-probe's CA frame timing: OCEANMETAL_EMIT_SCRATCH at run time (an A/B of the emitter) */
static void
dev_oceanSetEmitScratch(id self, SEL _cmd, BOOL on)
{
	NOTE(self, _cmd);
	g_emit_scratch = on ? 1 : 0;
}

/* OBJ (a buffer, or a texture when TEX) stays alive with CB until it retired and is in its
 * resource list if it needs sync (om_cb_hold): once per encoder (the encoder belongs to one
 * command buffer); 0 if the list is full */
static int
keep(id cb, struct m8_enc *st, id obj, int tex)
{
	OM_PERF_ADD(keep_calls, 1);
	for (uint32_t i = 0; i < st->nkept; i++) {
		if (st->kept[i] == obj) {
			return 1;
		}
	}
	(void)tex;
	OM_PERF_ADD(keep_new, 1);
	if (!om_cb_hold(cb, obj)) {     /* retained until the command buffer retired, listed if it needs sync */
		return 0;
	}
	if (st->nkept < KEEP_MAX) {
		st->kept[st->nkept++] = obj;    /* not retained: the command buffer keeps it */
	}
	return 1;
}

/* the process' current arena (g_arena_lock): arena_get's +1, its mapping, the bytes handed out,
 * and its cached copy (one reference; NULL if malloc failed: the bytes are then read from the
 * arena itself, as before) */
static id g_cur_arena;
static uint8_t *g_cur_cpu;
static uint32_t g_cur_used;
static struct arena_sh *g_cur_sh;
static int g_cur_sh_tried;      /* the copy is made at the arena's first set*Bytes (not at the switch) */

/* LEN bytes of the current arena (ALIGN: a power of two >= 16): buffer object, offset and CPU
 * address; with SH also the cached copy's block (+1 reference, or NULL: none). The caller has the
 * command buffer keep OBJ (a slot's retain, then keep()), so the arena fails the pool's reuse
 * test until that command buffer is gone (before that retain, only another thread filling the
 * whole 64 KB arena and taking it again could reuse it: CoreAnimation encodes on one thread). */
static int
arena_alloc_sh(id enc, uint32_t len, uint32_t align, id *obj, uint64_t *off, uint8_t **cpu, struct arena_sh **sh)
{
	if (len == 0 || len > ARENA_SIZE) {
		return 0;
	}
	for (int tries = 0; tries < 2; tries++) {
		os_unfair_lock_lock(&g_arena_lock);
		uint32_t at = (g_cur_used + align - 1) & ~(align - 1);
		if (g_cur_arena && at + len <= ARENA_SIZE) {
			*obj = g_cur_arena;
			*off = at;
			*cpu = g_cur_cpu + at;
			g_cur_used = (at + len + 15u) & ~15u;
			if (sh && g_cur_sh == NULL && !g_cur_sh_tried) {
				/* the first set*Bytes of this arena: its cached copy from now on (the bytes
				 * handed out before it have none and are read from the arena, as when malloc
				 * fails). Before, every arena switch malloc'ed it, also for frames without any
				 * set*Bytes (boot 167's backboardd: none) */
				g_cur_sh_tried = 1;
				g_cur_sh = malloc(sizeof(*g_cur_sh));
				if (g_cur_sh) {
					g_cur_sh->refs = 1;
					OM_PERF_ADD(arena_sh_new, 1);
				}
			}
			if (sh) {
				*sh = g_cur_sh;
				if (g_cur_sh) {
					__atomic_add_fetch(&g_cur_sh->refs, 1, __ATOMIC_RELAXED);
				}
			}
			os_unfair_lock_unlock(&g_arena_lock);
			return 1;
		}
		id full = g_cur_arena;  /* none yet, or full: reused once its command buffers are gone */
		struct arena_sh *old = g_cur_sh;
		g_cur_arena = NULL;
		g_cur_cpu = NULL;
		g_cur_used = 0;
		g_cur_sh = NULL;
		os_unfair_lock_unlock(&g_arena_lock);
		uint64_t ts = mach_absolute_time();
		arena_put(full);
		sh_unref(old);
		id b = arena_get(m_id(enc, "device"));  /* +1 */
		uint8_t *p = b ? ((uint8_t *(*)(id, SEL))objc_msgSend)(b, S_("contents")) : NULL;
		if (p == NULL) {
			arena_put(b);
			return 0;
		}
		os_unfair_lock_lock(&g_arena_lock);
		if (g_cur_arena == NULL) {
			g_cur_arena = b;
			g_cur_cpu = p;
			g_cur_used = 0;
			g_cur_sh = NULL;
			g_cur_sh_tried = 0;
			b = NULL;
		}
		os_unfair_lock_unlock(&g_arena_lock);
		arena_put(b);   /* another thread installed one meanwhile: ours goes to the pool */
		OM_PERF_ADD(arena_switches, 1);
		OM_PERF_ADD(arena_switch_ticks, mach_absolute_time() - ts);
	}
	return 0;
}

static int
arena_alloc_aligned(id enc, struct m8_enc *st, uint32_t len, uint32_t align, id *obj, uint64_t *off, uint8_t **cpu)
{
	(void)st;
	return arena_alloc_sh(enc, len, align, obj, off, cpu, NULL);
}

/* descriptor tables and border colours: the texture unit reads them at a 64-byte stride from a base
 * that must be aligned (boot 111: an image layer's table at a 16-byte aligned arena offset sampled
 * as transparent black); 256 covers both */
#define TABLE_ALIGN 256u

static int
arena_alloc(id enc, struct m8_enc *st, uint32_t len, id *obj, uint64_t *off, uint8_t **cpu)
{
	return arena_alloc_aligned(enc, st, len, 16, obj, off, cpu);
}

static void
bind_buffer(id enc, int stage, id buf, uint64_t off, uint64_t idx)
{
	uint64_t t0 = mach_absolute_time();
	struct m8_enc *st = enc_state(enc);
	if (st == NULL || idx >= 31) {
		return;
	}
	OM_PERF_ADD(set_calls, 1);
	if (st->buf[stage][idx].obj == buf) {
		OM_PERF_ADD(set_same, 1);       /* the same buffer: no retain / release */
	} else {
		m_set(&st->buf[stage][idx].obj, buf);
	}
	st->buf[stage][idx].off = off;
	st->buf[stage][idx].len = 0;
	st->buf[stage][idx].cpu = NULL;
	sh_unref(st->buf[stage][idx].sh);
	st->buf[stage][idx].sh = NULL;
	st->bufm[stage] = buf ? st->bufm[stage] | 1u << idx : st->bufm[stage] & ~(1u << idx);
	OM_PERF_ADD(set_ticks, mach_absolute_time() - t0);
}

/* set*Bytes: copied into the arena, unless the slot already holds the same bytes from an earlier
 * set*Bytes (CoreAnimation sets its per-layer constants before every draw, many unchanged): the
 * slot then keeps that copy (arena bytes are never rewritten while anything holds the arena) */
static void
bind_bytes(id enc, int stage, const void *bytes, uint64_t len, uint64_t idx)
{
	uint64_t t0 = mach_absolute_time();
	struct m8_enc *st = enc_state(enc);
	if (st == NULL || idx >= 31) {
		return;
	}
	OM_PERF_ADD(bytes_calls, 1);
	OM_PERF_ADD(bytes_bytes, len);
	struct m8_bind *sb = &st->buf[stage][idx];
	if (bytes && sb->cpu && sb->obj && sb->len == len && len <= 4096 && memcmp(sb->cpu, bytes, len) == 0) {
		OM_PERF_ADD(set_calls, 1);
		OM_PERF_ADD(bytes_same, 1);
		OM_PERF_ADD(set_ticks, mach_absolute_time() - t0);
		return;
	}
	id obj = NULL;
	uint64_t off = 0;
	uint8_t *cpu = NULL;
	struct arena_sh *sh = NULL;
	if (bytes == NULL ||
	    !arena_alloc_sh(enc, (uint32_t)(len > ARENA_SIZE ? 0 : len), 16, &obj, &off, &cpu, &sh)) {
		om_log("set*Bytes:length:atIndex: no arena memory (length 0 or > 64 KB): ", "slot cleared");
		m_set(&sb->obj, NULL);
		sb->cpu = NULL;
		sh_unref(sb->sh);
		sb->sh = NULL;
		st->bufm[stage] &= ~(1u << idx);
		return;
	}
	OM_PERF_ADD(set_calls, 1);
	memcpy(cpu, bytes, len);        /* the GPU's (write-combined) */
	if (sh) {
		memcpy(sh->b + off, bytes, len);        /* the CPU's: pushed constants, the unchanged test */
	}
	if (sb->obj != obj) {
		m_set(&sb->obj, obj);
	}
	st->bufm[stage] |= 1u << idx;
	sb->off = off;
	sb->len = len;
	sh_unref(sb->sh);       /* the new reference replaces the old one (often the same block) */
	sb->sh = sh;
	sb->cpu = sh ? sh->b + off : NULL;
	OM_PERF_ADD(set_ticks, mach_absolute_time() - t0);
}

static void enc_setVertexBuffer(id self, SEL _cmd, id b, uint64_t off, uint64_t i) { NOTE(self, _cmd); bind_buffer(self, 0, b, off, i); }
static void enc_setFragmentBuffer(id self, SEL _cmd, id b, uint64_t off, uint64_t i) { NOTE(self, _cmd); bind_buffer(self, 1, b, off, i); }
static void enc_setVertexBytes(id self, SEL _cmd, const void *p, uint64_t n, uint64_t i) { NOTE(self, _cmd); bind_bytes(self, 0, p, n, i); }
static void enc_setFragmentBytes(id self, SEL _cmd, const void *p, uint64_t n, uint64_t i) { NOTE(self, _cmd); bind_bytes(self, 1, p, n, i); }

static void
buffer_offset(id enc, int stage, uint64_t off, uint64_t idx)
{
	struct m8_enc *st = enc_state(enc);
	if (st && idx < 31 && st->buf[stage][idx].len == 0) {
		st->buf[stage][idx].off = off;  /* a set*Buffer slot (set*Bytes slots keep their offset, as before) */
	}
}

static void enc_setVertexBufferOffset(id self, SEL _cmd, uint64_t off, uint64_t i) { NOTE(self, _cmd); buffer_offset(self, 0, off, i); }
static void enc_setFragmentBufferOffset(id self, SEL _cmd, uint64_t off, uint64_t i) { NOTE(self, _cmd); buffer_offset(self, 1, off, i); }

struct ns_range {
	uint64_t loc, len;
};

static void
buffers_range(id enc, int stage, const id *bufs, const uint64_t *offs, struct ns_range r)
{
	for (uint64_t k = 0; bufs && k < r.len; k++) {
		bind_buffer(enc, stage, bufs[k], offs ? offs[k] : 0, r.loc + k);
	}
}

static void enc_setVertexBuffers(id self, SEL _cmd, const id *b, const uint64_t *o, struct ns_range r) { NOTE(self, _cmd); buffers_range(self, 0, b, o, r); }
static void enc_setFragmentBuffers(id self, SEL _cmd, const id *b, const uint64_t *o, struct ns_range r) { NOTE(self, _cmd); buffers_range(self, 1, b, o, r); }

static void
bind_texture(id enc, int stage, id tex, uint64_t idx)
{
	uint64_t t0 = mach_absolute_time();
	struct m8_enc *st = enc_state(enc);
	if (st && idx < 31) {
		OM_PERF_ADD(set_calls, 1);
		if (st->tex[stage][idx] == tex) {
			OM_PERF_ADD(set_same, 1);
		} else {
			m_set(&st->tex[stage][idx], tex);
			st->texm[stage] = tex ? st->texm[stage] | 1u << idx : st->texm[stage] & ~(1u << idx);
		}
		OM_PERF_ADD(set_ticks, mach_absolute_time() - t0);
	}
}

static void
bind_sampler(id enc, int stage, id s, uint64_t idx)
{
	uint64_t t0 = mach_absolute_time();
	struct m8_enc *st = enc_state(enc);
	if (st && idx < 16) {
		if (s && SAMP(s) == NULL) {
			om_log("set*SamplerState:atIndex: not an OceanMTLSamplerState: ", "ignored");
			s = NULL;
		}
		OM_PERF_ADD(set_calls, 1);
		if (st->samp[stage][idx] == s) {
			OM_PERF_ADD(set_same, 1);
		} else {
			m_set(&st->samp[stage][idx], s);
			st->sampm[stage] = s ? st->sampm[stage] | 1u << idx : st->sampm[stage] & ~(1u << idx);
		}
		OM_PERF_ADD(set_ticks, mach_absolute_time() - t0);
	}
}

static void enc_setVertexTexture(id self, SEL _cmd, id t, uint64_t i) { NOTE(self, _cmd); bind_texture(self, 0, t, i); }
static void enc_setFragmentTexture(id self, SEL _cmd, id t, uint64_t i) { NOTE(self, _cmd); bind_texture(self, 1, t, i); }
static void enc_setVertexSamplerState(id self, SEL _cmd, id s, uint64_t i) { NOTE(self, _cmd); bind_sampler(self, 0, s, i); }
static void enc_setFragmentSamplerState(id self, SEL _cmd, id s, uint64_t i) { NOTE(self, _cmd); bind_sampler(self, 1, s, i); }

static void
enc_setFragmentTextureSampler(id self, SEL _cmd, id t, uint64_t ti, id s, uint64_t si)
{
	NOTE(self, _cmd);
	bind_texture(self, 1, t, ti);
	bind_sampler(self, 1, s, si);
}

static void
enc_setFragmentTextures(id self, SEL _cmd, const id *t, struct ns_range r)
{
	NOTE(self, _cmd);
	for (uint64_t k = 0; t && k < r.len; k++) {
		bind_texture(self, 1, t[k], r.loc + k);
	}
}

static void
enc_setFragmentSamplerStates(id self, SEL _cmd, const id *s, struct ns_range r)
{
	NOTE(self, _cmd);
	for (uint64_t k = 0; s && k < r.len; k++) {
		bind_sampler(self, 1, s[k], r.loc + k);
	}
}

struct mtl_viewport {
	double x, y, w, h, znear, zfar;
};
struct mtl_scissor {
	uint64_t x, y, w, h;
};

static void
enc_setViewport(id self, SEL _cmd, struct mtl_viewport v)
{
	NOTE(self, _cmd);
	struct m8_enc *st = enc_state(self);
	if (st) {
		st->vp[0] = v.x, st->vp[1] = v.y, st->vp[2] = v.w, st->vp[3] = v.h, st->vp[4] = v.znear, st->vp[5] = v.zfar;
		st->vp_set = 1;
	}
}

static void
enc_setScissorRect(id self, SEL _cmd, struct mtl_scissor s)
{
	NOTE(self, _cmd);
	struct m8_enc *st = enc_state(self);
	if (st) {
		st->sc[0] = s.x, st->sc[1] = s.y, st->sc[2] = s.w, st->sc[3] = s.h;
		st->sc_set = 1;
	}
}

static void
enc_setCullMode(id self, SEL _cmd, uint64_t m)
{
	NOTE(self, _cmd);
	struct m8_enc *st = enc_state(self);
	if (st) {
		st->cull = (uint8_t)(m <= 2 ? m : 0);
	}
}

static void
enc_setFrontFacingWinding(id self, SEL _cmd, uint64_t w)
{
	NOTE(self, _cmd);
	struct m8_enc *st = enc_state(self);
	if (st) {
		st->winding = w;
	}
}

static void
enc_setTriangleFillMode(id self, SEL _cmd, uint64_t m)
{
	NOTE(self, _cmd);
	struct m8_enc *st = enc_state(self);
	if (st && m != 0 && !st->fill_logged) {
		st->fill_logged = 1;
		om_log("setTriangleFillMode: Lines (wireframe) is not implemented: ", "triangles are filled");
	}
}

static void
enc_setBlendColor(id self, SEL _cmd, float r, float g, float b, float a)
{
	NOTE(self, _cmd);
	struct m8_enc *st = enc_state(self);
	if (st) {
		st->blend[0] = r, st->blend[1] = g, st->blend[2] = b, st->blend[3] = a;
	}
}

static void enc_setDepthBias(id self, SEL _cmd, float b, float s, float c) { (void)b; (void)s; (void)c; NOTE(self, _cmd); /* no depth buffer */ }

/* ------------------------------------------------------------ draws */

static int
buffer_view(id cb, struct m8_enc *st, const struct m8_bind *b, struct oa5_buffer *out)
{
	struct om_res_view v;
	if (b->obj == NULL || !om_res_view(b->obj, &v) || v.is_tex || !v.ga || b->off >= v.len) {
		return 0;
	}
	out->gpu = ga_addr(v.ga + b->off);
	out->cpu = b->cpu ? b->cpu : v.cpu + b->off;   /* set*Bytes: the cached copy (struct arena_sh) */
	uint64_t n = b->len ? b->len : v.len - b->off;
	out->size = (uint32_t)(n > 0xffffffffu ? 0xffffffffu : n);
	return keep(cb, st, b->obj, 0);
}

static int
texture_view(id cb, struct m8_enc *st, id tex, struct oa5_texture *t)
{
	struct om_res_view v;
	if (tex == NULL || !om_res_view(tex, &v) || !v.is_tex || !v.ga) {
		return 0;
	}
	memset(t, 0, sizeof(*t));
	t->pixel_format = (uint32_t)v.fmt;
	t->texture_type = 2;
	t->width = v.w;
	t->height = v.h;
	t->array_length = 1;
	t->mip_levels = 1;
	t->pitch = v.pitch;
	t->layer_size = om_m8_layer_size(v.pitch, v.h);
	t->base = ga_addr(v.ga);
	if (v.tile == 3) {      /* mtl-probe's TILE5_3 target (-oceanSetTiledTarget:) sampled: its own layout */
		t->tile_mode = 3;
		t->layer_size = (uint32_t)v.len;
	}
	id sobj = NULL;
	if (om_tsc_sample(cb, tex, t, &sobj)) {        /* tscan.c: the scanout copy's TILE5_3 form */
		if (!keep(cb, st, sobj, 1)) {
			return 0;
		}
	} else if (om_tl_sample(cb, tex, t, &sobj) && !keep(cb, st, sobj, 1)) {      /* tiled.c: its TILE5_3 copy */
		return 0;
	}
	return keep(cb, st, tex, 1);
}

/* the FS bindings of a generic stand-in (om_fc_fallback): buffer config_buffer =
 * the requested set's FragmentShaderConfig, the constant buffers the set does
 * not declare = qNaN (the specialised shader's unused_* values), the textures
 * it does not declare = none; NULL or why it failed */
static const char *
fc_fallback_bind(id enc, struct m8_enc *st, id cb, const struct om_fc_fallback *fb, struct oa5_stage_bindings *b)
{
	for (int i = -1; i < 31; i++) {
		if (i >= 0 && !(fb->nan_buffers >> i & 1)) {
			continue;
		}
		id obj = NULL;
		uint64_t off = 0;
		uint8_t *cpu = NULL;
		struct om_res_view v;
		if (!arena_alloc(enc, st, 256, &obj, &off, &cpu) || !om_res_view(obj, &v) || !v.ga) {
			return "no memory for the generic fallback's buffers";
		}
		if (i < 0) {
			memset(cpu, 0, 256);
			memcpy(cpu, fb->config, sizeof(fb->config));
		} else {
			uint32_t w = (fb->nan_half >> i & 1) ? 0x7e007e00u : 0x7fc00000u;
			for (unsigned k = 0; k < 256; k += 4) {
				memcpy(cpu + k, &w, 4);
			}
		}
		struct oa5_buffer *ob = &b->buffers[i < 0 ? fb->config_buffer : i];
		ob->gpu = ga_addr(v.ga + off);
		ob->cpu = cpu;
		ob->size = 256;
		if (!keep(cb, st, obj, 0)) {
			return "too many resources in the command buffer (generic fallback)";
		}
	}
	for (int i = 0; i < 31; i++) {
		if (fb->null_textures >> i & 1) {
			b->textures[i] = NULL;
		}
	}
	return NULL;
}

static void
put_i(struct line *l, double v)
{
	if (v < 0) {
		put_s(l, "-");
		v = -v;
	}
	put_u(l, (uint64_t)(v + 0.5));
}

/*
 * The PC's frame grab (xnu 2150, tools/ocean-screenshot.py --grab) counts its requests in
 * kern.ocean_grab_seq. OCEANMETAL_GRABDUMP=N (default 400, 0 off): once that count changed, the
 * next N draws are dumped as OCEANMETAL_DUMP's are ("dump draw" lines, with their textures and
 * samplers, numbered from 1000000 on): the draw lists of the frames the grab copies, e.g. the app
 * switcher's settled frame. Polled at most every 25 ms; a kernel without the sysctl: never. Unlike
 * OCEANMETAL_DUMP it changes nothing else (no readback, no waits).
 */
static uint32_t
grab_dump_take(void)
{
	static uint32_t lim = ~0u, seq, budget, numbered;
	static int have = -1;
	static uint64_t next;
	if (lim == ~0u) {
		const char *e = getenv("OCEANMETAL_GRABDUMP");
		uint64_t k = 0;
		for (const char *q = e; q && *q >= '0' && *q <= '9' && k < 100000; q++) {
			k = k * 10 + (uint64_t)(*q - '0');
		}
		lim = e && *e ? (uint32_t)k : 400;
	}
	if (lim == 0 || have == 0) {
		return 0;
	}
	uint64_t now = mach_absolute_time();
	if (budget == 0 && now >= next) {
		static struct mach_timebase_info tb;
		if (tb.denom == 0) {
			(void)mach_timebase_info(&tb);
			if (tb.denom == 0) {
				tb.numer = tb.denom = 1;
			}
		}
		next = now + 25000000ull * tb.denom / tb.numer;
		uint32_t v = 0;
		size_t len = sizeof(v);
		if (sysctlbyname("kern.ocean_grab_seq", &v, &len, NULL, 0) != 0 || len != sizeof(v)) {
			have = 0;
			return 0;
		}
		if (have < 0) {
			have = 1;
			seq = v;
		} else if (v != seq) {
			seq = v;
			budget = lim;
			om_log("frame grab seen (kern.ocean_grab_seq): dumping the next draws (OCEANMETAL_GRABDUMP)", "");
		}
	}
	if (budget == 0) {
		return 0;
	}
	budget--;
	return 1000000u + numbered++;
}

/* OCEANMETAL_DUMP: one line per draw (the first 8 x N), what decides what it writes; also the
 * draws after a frame grab (grab_dump_take) */
static void
m8_dump(const struct m8_enc *st, const struct m8_pipe *P, const struct oa5_pipeline *p,
        const struct om_res_view *rt, const struct oa5_draw *d, uint32_t dw)
{
	static uint32_t g_ndump;
	uint32_t lim = om_dump_limit();
	uint32_t n = lim ? __atomic_fetch_add(&g_ndump, 1, __ATOMIC_RELAXED) : 0;
	if (lim == 0 || n >= 8u * lim) {
		n = grab_dump_take();
		if (n == 0) {
			return;
		}
	}
	uint64_t td = mach_absolute_time();
	struct line l;
	line_begin(&l);
	put_s(&l, "dump draw ");
	put_u(&l, n);
	put_s(&l, ": ");
	put_s(&l, p->vs.e ? osc_str(p->vs.f, p->vs.e->name) : "?");
	put_s(&l, " + ");
	put_s(&l, p->fs.e ? osc_str(p->fs.f, p->fs.e->name) : "?");
	put_s(&l, " (entry ");
	put_u(&l, p->fs.e ? (uint64_t)(p->fs.e - p->fs.f->entries) : 0);
	put_s(&l, om_m8_fb_barrier(p) ? ", fb fetch (barrier)"
		  : p->fs.e && (p->fs.e->flags & OSC_F_FB_FETCH) ? ", [[color(0)]] never read (no barrier)" : "");
	put_s(&l, P->has_fb ? ", generic fallback" : "");
	put_s(&l, ") prim ");
	put_u(&l, d->primitive);
	put_s(&l, " n ");
	put_u(&l, d->vertex_count);
	put_s(&l, d->index_type ? " idx" : " vtx");
	put_s(&l, "; rt ");
	put_u(&l, rt->w);
	put_s(&l, "x");
	put_u(&l, rt->h);
	put_s(&l, " fmt ");
	put_u(&l, rt->fmt);
	put_s(&l, " pitch ");
	put_u(&l, rt->pitch);
	put_s(&l, " ga ");
	put_x(&l, rt->ga);
	put_s(&l, "; vp ");
	if (st->vp_set) {
		for (int i = 0; i < 4; i++) {
			put_i(&l, st->vp[i]);
			put_s(&l, i < 3 ? "," : "");
		}
	} else {
		put_s(&l, "unset");
	}
	put_s(&l, " sc ");
	if (st->sc_set) {
		for (int i = 0; i < 4; i++) {
			put_u(&l, st->sc[i]);
			put_s(&l, i < 3 ? "," : "");
		}
	} else {
		put_s(&l, "unset");
	}
	const struct oa5_blend *b = &p->blend[0];
	put_s(&l, "; blend ");
	if (b->enable) {
		put_u(&l, b->src_rgb);
		put_s(&l, "/");
		put_u(&l, b->dst_rgb);
		put_s(&l, ",");
		put_u(&l, b->src_alpha);
		put_s(&l, "/");
		put_u(&l, b->dst_alpha);
		put_s(&l, " op ");
		put_u(&l, b->rgb_op);
		put_s(&l, ",");
		put_u(&l, b->alpha_op);
	} else {
		put_s(&l, "off");
	}
	put_s(&l, " mask ");
	put_x(&l, b->write_mask);
	put_s(&l, " cull ");
	put_u(&l, st->cull);
	put_s(&l, "; fs buffers");
	for (int i = 0; i < 31; i++) {
		if (st->buf[1][i].obj) {
			put_s(&l, " ");
			put_u(&l, (uint64_t)i);
			put_s(&l, "+");
			put_u(&l, st->buf[1][i].off);
		}
	}
	put_s(&l, "; ");
	put_u(&l, dw);
	put_s(&l, " dwords");
	line_emit_bg(&l);      /* written by the background queue */
	OM_PERF_ADD(dump_lines, 1);
	for (int i = 0; i < 31; i++) {
		if (st->tex[1][i]) {
			line_begin(&l);
			put_s(&l, "dump draw ");
			put_u(&l, n);
			put_s(&l, ": fs texture ");
			put_u(&l, (uint64_t)i);
			put_s(&l, ": ");
			om_dump_tex(&l, st->tex[1][i]);
			line_emit_bg(&l);      /* written by the background queue */
			OM_PERF_ADD(dump_lines, 1);
		}
	}
	/* the samplers the app bound (MTLSamplerMinMagFilter 0 nearest 1 linear; mip 0 none 1 nearest
	 * 2 linear; address 0 clamp 2 repeat 4 zero); constexpr ones are in the cache */
	for (int i = 0; i < 16; i++) {
		struct m8_samp *S = SAMP(st->samp[1][i]);
		if (S == NULL) {
			continue;
		}
		line_begin(&l);
		put_s(&l, "dump draw ");
		put_u(&l, n);
		put_s(&l, ": fs sampler ");
		put_u(&l, (uint64_t)i);
		put_s(&l, ": min ");
		put_u(&l, S->s.min_filter);
		put_s(&l, " mag ");
		put_u(&l, S->s.mag_filter);
		put_s(&l, " mip ");
		put_u(&l, S->s.mip_filter);
		put_s(&l, " s ");
		put_u(&l, S->s.s);
		put_s(&l, " t ");
		put_u(&l, S->s.t);
		put_s(&l, " aniso ");
		put_u(&l, S->s.max_anisotropy);
		put_s(&l, " lod x100 ");
		put_u(&l, S->s.lod_min > 0 ? (uint64_t)(S->s.lod_min * 100.0f) : 0);
		put_s(&l, "..");
		put_u(&l, S->s.lod_max > 1000.0f ? 100000 : S->s.lod_max > 0 ? (uint64_t)(S->s.lod_max * 100.0f) : 0);
		line_emit_bg(&l);      /* written by the background queue */
		OM_PERF_ADD(dump_lines, 1);
	}
	OM_PERF_ADD(dump_ticks, mach_absolute_time() - td);
}

/* a draw state with nothing bound (every buffer address "no buffer"): copied, not rebuilt, per draw */
static struct oa5_draw_state g_ds0;
static int g_ds0_ok;

static void m8_draw_body(id enc, struct m8_pipe *P, const struct oa5_draw *d, id ibuf);

/* the pixels a draw with state DS can touch in a W x H target, [x0, x1) x [y0, y1): its scissor
 * and its viewport's bounds as the emitter clamps them (emit_draw_state), rounded outwards */
static void
gm_draw_rect(const struct oa5_draw_state *ds, uint32_t w, uint32_t h, uint32_t r[4])
{
	uint32_t sx0 = ds->scissor[0], sy0 = ds->scissor[1];
	uint32_t sx1 = ds->scissor[2] ? ds->scissor[0] + ds->scissor[2] : w;
	uint32_t sy1 = ds->scissor[3] ? ds->scissor[1] + ds->scissor[3] : h;
	sx1 = sx1 > w ? w : sx1;
	sy1 = sy1 > h ? h : sy1;
	double ax = ds->vp_scale[0] < 0 ? -ds->vp_scale[0] : ds->vp_scale[0];
	double ay = ds->vp_scale[1] < 0 ? -ds->vp_scale[1] : ds->vp_scale[1];
	double fx0 = ds->vp_translate[0] - ax, fx1 = ds->vp_translate[0] + ax;
	double fy0 = ds->vp_translate[1] - ay, fy1 = ds->vp_translate[1] + ay;
	uint32_t vx0 = fx0 <= 0 ? 0 : fx0 >= w ? w : (uint32_t)fx0;
	uint32_t vy0 = fy0 <= 0 ? 0 : fy0 >= h ? h : (uint32_t)fy0;
	uint32_t vx1 = fx1 <= 0 ? 0 : fx1 >= w ? w : (uint32_t)fx1 + ((double)(uint32_t)fx1 < fx1);
	uint32_t vy1 = fy1 <= 0 ? 0 : fy1 >= h ? h : (uint32_t)fy1 + ((double)(uint32_t)fy1 < fy1);
	vx1 = vx1 > w ? w : vx1;
	vy1 = vy1 > h ? h : vy1;
	r[0] = sx0 > vx0 ? sx0 : vx0;
	r[1] = sy0 > vy0 ? sy0 : vy0;
	r[2] = sx1 < vx1 ? sx1 : vx1;
	r[3] = sy1 < vy1 ? sy1 : vy1;
}

/* the fragment textures a draw with state DS samples, in KB (level 0, every bound slot); *TILED of
 * them from a TILE5_3 copy */
static uint32_t
gt_tex_kb(const struct oa5_draw_state *ds, uint32_t *tiled)
{
	uint64_t b = 0;
	*tiled = 0;
	for (int i = 0; i < 31; i++) {
		const struct oa5_texture *t = ds->fs.textures[i];
		if (t) {
			b += (uint64_t)t->layer_size;
			*tiled += t->tile_mode != 0;
		}
	}
	return (uint32_t)(b >> 10);
}

/*
 * CoreAnimation's luma boost (docs/60fps-plan.md section 10): on the devices CADeviceNeedsLumaBoost
 * lists (OLED iPhones; this phone passes as one) CA ends a frame with a full-screen
 * framebuffer-fetch draw of luma_boost_lph: rgb += u.x * u.z * lut(luma(rgb) * u.y), a 128-texel
 * curve; u.x is the display's luma_boost_scale (1 at low panel brightness, 0 from a threshold up,
 * CA skips the draw itself at 0). Boot 147: 2.3-4 ms of GPU per frame, every frame. Here:
 *  - u.x * u.z == 0 (in half precision): the draw is the identity, left out;
 *  - by default every luma boost draw is left out (not the identity: dark tones are not lifted;
 *    the boost compensates an OLED panel at low brightness, this one is an LCD; boot 173: GPU exec
 *    16.7 -> 13.9 ms; the user chose off 2026-12-29). OCEANMETAL_LUMA_BOOST=1 draws it again;
 *  - the uniforms are logged: the first 4 draws and every change (40 lines at most).
 */
static float
half_f(uint16_t h)
{
	uint32_t e = h >> 10 & 31u, m = h & 1023u;
	float v = e == 0 ? (float)m / 16777216.0f : e == 31 ? 65504.0f : (float)(1024u + m) / 1024.0f;
	for (; e > 15 && e < 31; e--) {
		v *= 2.0f;
	}
	for (; e > 0 && e < 15; e++) {
		v *= 0.5f;
	}
	return h & 0x8000u ? -v : v;
}

static int
luma_mode(void)
{
	static int v = -1;
	int o = __atomic_load_n(&v, __ATOMIC_RELAXED);
	if (o < 0) {
		const char *e = getenv("OCEANMETAL_LUMA_BOOST");
		o = e && e[0] == '1' && e[1] == 0;     /* default 0: left out */
		__atomic_store_n(&v, o, __ATOMIC_RELAXED);
	}
	return o;
}

/* 1: leave this luma boost draw out */
static int
luma_skip(id enc, const struct oa5_draw *d)
{
	static uint32_t nlog, ndraws, nskip;
	static uint16_t last[3] = { 0xffffu, 0xffffu, 0xffffu };
	struct m8_enc *st = enc_state(enc);
	if (st == NULL) {
		return 0;
	}
	const struct m8_bind *b = &st->buf[1][1];      /* FS buffer 1: LumaBoostUniforms (3 halves) */
	const uint8_t *u = b->cpu;
	struct om_res_view v;
	if (u == NULL && b->obj && om_res_view(b->obj, &v) && !v.is_tex && v.cpu && b->off + 6u <= v.len) {
		u = v.cpu + b->off;
	}
	uint16_t h[3] = { 0, 0, 0 };
	int known = u != NULL && (st->bufm[1] >> 1 & 1u);
	if (known) {
		memcpy(h, u, 6);
	}
	float a = half_f(h[0]), bb = half_f(h[1]), c = half_f(h[2]);
	int identity = known && (a * c == 0.0f);
	int skip = identity || !luma_mode();
	uint32_t nd = __atomic_add_fetch(&ndraws, 1, __ATOMIC_RELAXED);
	uint32_t ns = skip ? __atomic_add_fetch(&nskip, 1, __ATOMIC_RELAXED) : __atomic_load_n(&nskip, __ATOMIC_RELAXED);
	int changed = h[0] != last[0] || h[1] != last[1] || h[2] != last[2];
	if ((nd <= 4 || changed) && __atomic_fetch_add(&nlog, 1, __ATOMIC_RELAXED) < 40) {
		last[0] = h[0], last[1] = h[1], last[2] = h[2];
		struct line l;
		line_begin(&l);
		put_s(&l, "luma boost: u ");
		if (known) {
			put_s(&l, "(");
			put_i(&l, a * 1000.0f);
			put_s(&l, ", ");
			put_i(&l, bb * 1000.0f);
			put_s(&l, ", ");
			put_i(&l, c * 1000.0f);
			put_s(&l, ") / 1000, boost x.z ");
			put_i(&l, a * c * 1000.0f);
			put_s(&l, " / 1000");
		} else {
			put_s(&l, "not readable (no FS buffer 1 with a CPU view)");
		}
		put_s(&l, skip ? (identity ? ": identity, left out" : ": left out (default; OCEANMETAL_LUMA_BOOST=1 draws it)")
			      : ": drawn (OCEANMETAL_LUMA_BOOST=1)");
		put_s(&l, "; ");
		put_u(&l, d->vertex_count);
		put_s(&l, " vertices, viewport ");
		put_i(&l, st->vp_set ? st->vp[2] : 0);
		put_s(&l, "x");
		put_i(&l, st->vp_set ? st->vp[3] : 0);
		put_s(&l, ", scissor ");
		if (st->sc_set) {
			put_u(&l, st->sc[0]);
			put_s(&l, ",");
			put_u(&l, st->sc[1]);
			put_s(&l, " ");
			put_u(&l, st->sc[2]);
			put_s(&l, "x");
			put_u(&l, st->sc[3]);
		} else {
			put_s(&l, "none");
		}
		put_s(&l, "; left out ");
		put_u(&l, ns);
		put_s(&l, " of ");
		put_u(&l, nd);
		line_emit(&l);
	}
	return skip;
}

static void
m8_draw(id enc, struct m8_pipe *P, const struct oa5_draw *d, id ibuf)
{
	uint64_t tc = PH_NOW();
	OM_PERF_ADD(draw_calls, 1);
	if (P->luma && luma_skip(enc, d)) {
		PH_ADD(draw_call_ticks, tc, mach_absolute_time());
		return;
	}
	uint64_t t0 = mach_absolute_time();
	m8_draw_body(enc, P, d, ibuf);
	uint64_t t1 = mach_absolute_time();
	OM_PERF_ADD(draws, 1);
	OM_PERF_ADD(draw_ticks, t1 - t0);
	PH_ADD(draw_call_ticks, tc, t1);
	if (P->has_fb) {
		OM_PERF_ADD(fallback_draws, 1);
	}
	/* a shader cache from before air2ir3 reserved function-constant [[sampler(n)]] slots (ocean_a5xx_emit.c
	 * oa5_stage_samplers): said once; the bound sampler is used there */
	static int g_csamp_said;
	if (oa5_csamp_collisions != 0 && !__atomic_exchange_n(&g_csamp_said, 1, __ATOMIC_RELAXED)) {
		om_log("sampler slots: stale shader cache: constexpr samplers in a [[sampler(n)]] argument's slot "
		       "(fixed_frag img_samp_0/1); the bound sampler is used there (CA's filter wins); rebuild the "
		       "cache (tools/metalsh/build.sh, tools/oceanmetal/mkcache-m11.sh)", "");
	}
}

static void
m8_draw_body(id enc, struct m8_pipe *P, const struct oa5_draw *d, id ibuf)
{
	uint64_t tp0 = PH_NOW();       /* om_perf v4 phases (docs/60fps-plan.md section 15) */
	id cb = NULL;
	struct om_res_view rt;
	int gm = om_enc_gm(enc);        /* the pass records its draws for GMEM (objects.c, gmem.c) */
	if (!om_enc_pass(enc, &cb, &rt)) {
		return;
	}
	struct m8_enc *st = enc_state(enc);
	if (st == NULL) {
		om_cb_fail(cb, "out of memory (encoder state)");
		return;
	}
	const char *fail = NULL;
	struct oa5_framebuffer fb;
	memset(&fb, 0, sizeof(fb));
	fb.width = rt.w;
	fb.height = rt.h;
	fb.nr_cbufs = 1;
	fb.cbuf[0].pixel_format = (uint32_t)rt.fmt;
	fb.cbuf[0].width = rt.w;
	fb.cbuf[0].height = rt.h;
	fb.cbuf[0].pitch = rt.pitch;
	fb.cbuf[0].layer_size = rt.pitch * rt.h;
	fb.cbuf[0].base = ga_addr(rt.ga);
	fb.cbuf[0].tile_mode = rt.tile;
	if (P->p.color_format[0] != rt.fmt) {
		fail = "the pipeline's colour attachment 0 format differs from the render pass texture";
	}
	struct oa5_pipeline p = P->p;
	if (p.nr_cbufs > 1) {
		p.nr_cbufs = 1;         /* only attachment 0 exists in the pass (objects.c) */
	}
	struct om_res_view hv, hf;
	if (!om_res_view(g_heap[P->vs_chunk], &hv) || !om_res_view(g_heap[P->fs_chunk], &hf) || !hv.ga || !hf.ga) {
		fail = "no GPU memory for the shader code";
	}
	p.vs.code = ga_addr(hv.ga + P->vs_off);
	p.fs.code = ga_addr(hf.ga + P->fs_off);
	if (!fail && (!keep(cb, st, g_heap[P->vs_chunk], 0) || !keep(cb, st, g_heap[P->fs_chunk], 0))) {
		fail = "too many resources in the command buffer (shader code)";
	}

	static struct oa5_draw_state ds;        /* large: one draw at a time (lock) */
	static uint32_t g_draw_aniso;           /* this draw's anisotropic FS samplers (lock) */
	static struct oa5_texture texs[2][31];
	/* OCEANMETAL_EMIT_SCRATCH: the write-combined destinations of the scratch copies */
	uint8_t *wc_tt[2] = { NULL, NULL }, *wc_border = NULL;
	uint32_t n_tt[2] = { 0, 0 }, n_border = 0;
	static os_unfair_lock lock;
	uint64_t tl0 = PH_NOW();
	os_unfair_lock_lock(&lock);
	uint64_t tl1 = PH_NOW();
	PH_ADD_LOCKED(draw_pre_ticks, tp0, tl0);
	PH_ADD_LOCKED(draw_lock_ticks, tl0, tl1);
	if (!g_ds0_ok) {
		memset(&g_ds0, 0, sizeof(g_ds0));
		for (int i = 0; i < 31; i++) {
			g_ds0.vs.buffers[i].gpu = g_ds0.fs.buffers[i].gpu = g_ds0.vertex_buffers[i].gpu = ga_addr(0);
		}
		g_ds0_ok = 1;
	}
	memcpy(&ds, &g_ds0, sizeof(ds));
	g_draw_aniso = 0;
	if (st->vp_set) {
		oa5_viewport_from_metal(&ds, st->vp[0], st->vp[1], st->vp[2], st->vp[3], st->vp[4], st->vp[5]);
	} else {
		oa5_viewport_from_metal(&ds, 0, 0, rt.w, rt.h, 0, 1);
	}
	if (st->sc_set) {
		for (int i = 0; i < 4; i++) {
			uint64_t v = st->sc[i];
			ds.scissor[i] = (uint32_t)(v > 0xffffu ? 0xffffu : v);
		}
		if (st->sc[2] == 0 || st->sc[3] == 0) {
			ds.scissor[0] = rt.w;   /* empty: clamped to an empty rectangle by the emitter */
			ds.scissor[2] = 1;
		}
	}
	uint64_t tb0 = mach_absolute_time();
	PH_ADD_LOCKED(draw_state_ticks, tl1, tb0);
	ds.cull_mode = st->cull;
	ds.front_cw = st->winding == 0;
	for (int i = 0; i < 4; i++) {
		ds.blend_color[i] = st->blend[i];
	}
	for (int s = 0; s < 2; s++) {
		struct oa5_stage_bindings *b = s ? &ds.fs : &ds.vs;
		/* the bound slots only (the rest stays as g_ds0 has it), in slot order as before */
		for (uint32_t m = st->bufm[s] | st->texm[s]; m; m &= m - 1u) {
			int i = __builtin_ctz(m);
			if (st->buf[s][i].obj && !buffer_view(cb, st, &st->buf[s][i], &b->buffers[i])) {
				fail = "a bound buffer has no GPU memory or the offset is past its end";
			}
			if (s == 0) {
				ds.vertex_buffers[i] = b->buffers[i];
			}
			if (st->tex[s][i]) {
				if (texture_view(cb, st, st->tex[s][i], &texs[s][i])) {
					b->textures[i] = &texs[s][i];
				} else {
					fail = "a bound texture has no GPU memory";
				}
			}
		}
		for (uint32_t m = st->sampm[s]; m; m &= m - 1u) {
			int i = __builtin_ctz(m);
			struct m8_samp *S = SAMP(st->samp[s][i]);
			if (S) {
				b->samplers[i] = &S->s;
				g_draw_aniso += s == 1 && S->s.max_anisotropy > 1;     /* the pass log (ds lock held) */
			}
		}
	}
	if (P->has_fb && !fail) {
		fail = fc_fallback_bind(enc, st, cb, &P->fb, &ds.fs);
	}
	uint64_t tb1 = mach_absolute_time();
	OM_PERF_ADD_LOCKED(draw_bind_ticks, tb1 - tb0);
	/* border colours, indirect texture tables: arena memory */
	id aobj = NULL;
	uint64_t aoff = 0;
	uint8_t *acpu = NULL;
	struct om_res_view av;
	/* bound and constexpr samplers; the emitter writes the colours */
	uint32_t bsz = fail ? 0 : oa5_border_size(&p, &ds);
	if (bsz) {
		if (arena_alloc_aligned(enc, st, bsz, TABLE_ALIGN, &aobj, &aoff, &acpu) && om_res_view(aobj, &av) && av.ga) {
			if (g_emit_scratch && bsz <= SCRATCH_BORDER) {
				wc_border = acpu;       /* copied after the emit */
				n_border = bsz;
				acpu = (uint8_t *)g_scr_border;
			}
			memset(acpu, 0, bsz);
			ds.border = (struct oa5_mem){ acpu, ga_addr(av.ga + aoff), bsz };
			if (!keep(cb, st, aobj, 0)) {
				fail = "too many resources in the command buffer (border colours)";
			}
		} else {
			fail = "no memory for the border colours";
		}
	}
	for (int s = 0; s < 2 && !fail; s++) {
		uint32_t n = oa5_tex_table_size(s ? &p.fs : &p.vs);
		if (n) {
			if (arena_alloc_aligned(enc, st, n, TABLE_ALIGN, &aobj, &aoff, &acpu) && om_res_view(aobj, &av) && av.ga) {
				if (g_emit_scratch && n <= SCRATCH_TT) {
					wc_tt[s] = acpu;        /* copied after the emit */
					n_tt[s] = n;
					acpu = (uint8_t *)g_scr_tt[s];
				}
				(s ? &ds.fs : &ds.vs)->tex_table = (struct oa5_mem){ acpu, ga_addr(av.ga + aoff), n };
				if (!keep(cb, st, aobj, 0)) {
					fail = "too many resources in the command buffer (texture table)";
				}
			} else {
				fail = "no memory for the texture table";
			}
		}
	}
	uint64_t tt1 = mach_absolute_time();
	int prep_done = 0;
	OM_PERF_ADD_LOCKED(draw_table_ticks, tt1 - tb1);
	struct oa5_draw dd = *d;
	if (ibuf) {
		struct m8_bind ib = { ibuf, d->index_buffer.offset, 0, NULL, NULL };
		struct oa5_buffer v;
		if (!buffer_view(cb, st, &ib, &v)) {
			fail = "the index buffer has no GPU memory or the offset is past its end";
		} else {
			dd.index_buffer = v.gpu;
			dd.index_buffer_size = v.size;
		}
	}
	uint64_t scratch = om_gpu_scratch();
	if (!scratch) {
		fail = "the GPU is not open";
	}
	/* the program packets, once per pipeline (the code addresses are the heap's, fixed) */
	if (!fail && !g_draw_full && (!P->baked || P->baked_vs != p.vs.code.offset || P->baked_fs != p.fs.code.offset)) {
		char msg[192];
		P->baked = 0;
		uint64_t k0 = mach_absolute_time();
		int pbr = oa5_prebake(&p, &P->pb, NULL, NULL, msg, sizeof(msg));
		OM_PERF_ADD_LOCKED(prebakes, 1);
		OM_PERF_ADD_LOCKED(prebake_ticks, mach_absolute_time() - k0);   /* rare: always timed */
		if (pbr == 0) {
			P->baked = 1;
			P->baked_vs = p.vs.code.offset;
			P->baked_fs = p.fs.code.offset;
		} else {
			logm("draw: prebaking the program failed: ", msg, ": emitted per draw");
		}
	}
	/* a pass recording for GMEM: the draw state and draw without sysmem prep and fini, into the
	 * recording's segment (objects.c om_enc_gm_space); its first draw has the program */
	if (!fail && gm) {
		PH_ADD_LOCKED(draw_prep_ticks, tt1, mach_absolute_time());
		prep_done = 1;
		int fetch = om_m8_fb_barrier(&p);
		uint32_t rect[4];
		gm_draw_rect(&ds, rt.w, rt.h, rect);
		struct oa5_ring gr;
		int placed = 0;
		/* the previous recorded draw had this viewport: no WFI before it (emit_draw_state) */
		float vp[6] = { ds.vp_translate[0], ds.vp_translate[1], ds.vp_translate[2], ds.vp_scale[0], ds.vp_scale[1],
			ds.vp_scale[2] };
		ds.vp_cached = st->cont_pipe != 0 && !memcmp(vp, st->gm_vp, sizeof(vp));
		for (int tries = 0; tries < 3 && !placed; tries++) {
			uint32_t room = 0;
			uint32_t *w = om_enc_gm_space(enc, fetch, &room);
			if (w == NULL) {
				break;
			}
			int scr = g_emit_scratch;
			oa5_ring_init(&gr, scr ? g_scr_dw : w, scr && room > SCRATCH_DW ? SCRATCH_DW : room, NULL, 0);
			gr.markers = true;
			uint64_t e0 = mach_absolute_time();
			int bad = om_m8_emit_body(&gr, &fb, &p, P->baked && !g_draw_full ? &P->pb : NULL,
			    st->cont_pipe != 0 && st->cont_pipe == P->serial, &ds, &dd, ga_addr(scratch));
			if (!bad && scr) {
				emit_scratch_out(w, &gr, wc_tt, n_tt, wc_border, n_border);
			}
			OM_PERF_ADD_LOCKED(emit_ticks, mach_absolute_time() - e0);
			if (!bad) {
				om_enc_gm_put(enc, gr.n, rect, fetch);
				placed = 1;
			} else if (!om_enc_gm_next(enc)) {
				break;
			}
		}
		if (placed) {
			uint64_t tq0 = PH_NOW();
			om_enc_scan_rect(enc, rect);
			uint32_t ttl, an = g_draw_aniso;
			uint32_t tkb = gt_tex_kb(&ds, &ttl);
			os_unfair_lock_unlock(&lock);
			if (p.fs.e) {
				om_gt_draw(cb, osc_str(p.fs.f, p.fs.e->name), (uint32_t)p.fs.e->instrlen * 16u, P->has_fb);
				om_gt_draw_mem(cb, tkb, p.blend[0].enable, ttl, an);
			}
			if (fetch) {
				OM_PERF_ADD(fb_barriers, 1);
			}
			st->cont_pipe = P->serial;
			st->cont_end = ~0u;     /* nothing in memory to continue */
			memcpy(st->gm_vp, vp, sizeof(vp));
			m8_dump(st, P, &p, &rt, &dd, gr.n);
			st->ndraws++;
			PH_ADD(draw_post_ticks, tq0, mach_absolute_time());
			return;
		}
		st->cont_pipe = 0;      /* the recording ended: this draw starts a pass in memory */
		ds.vp_cached = false;
	}
	/* straight into the command buffer's stream; continuing the pass when this encoder's
	 * previous M8 draw is the last thing in it (no other draw, clear or CPU step since) */
	static uint32_t fini;
	if (fini == 0) {
		fini = om_m8_fini_dwords(1);
	}
	uint32_t n = 0, cap = 0, nsteps = 0;
	uint32_t *dw = fail ? NULL : om_cb_stream(cb, &n, &cap, &nsteps);
	if (!fail && dw == NULL) {
		fail = "out of memory (command stream)";
	}
	/* the draw continues the pass if it can (om_place_draw); a chunk too full for it ends with
	 * the previous draw, and the draw goes, complete, into a new chunk (one more GPU range) */
	struct om_place pl = { 0, 0, 0 };
	uint32_t start = 0;
	struct oa5_ring r;
	uint32_t wr[4];
	gm_draw_rect(&ds, rt.w, rt.h, wr);     /* viewport and scissor: all the draw can write (or read) */
	int fetch = om_m8_fb_barrier(&p), barrier = 0;
	float svp[6] = { ds.vp_translate[0], ds.vp_translate[1], ds.vp_translate[2], ds.vp_scale[0], ds.vp_scale[1],
		ds.vp_scale[2] };
	int vp_same = g_vp_cache && st->sys_vp_ok && !memcmp(svp, st->sys_vp, sizeof(svp));
	if (!prep_done) {
		PH_ADD_LOCKED(draw_prep_ticks, tt1, mach_absolute_time());
	}
	for (int again = !fail; again;) {
		again = 0;
		om_place_draw(n, cap, nsteps, !g_draw_full && P->baked && st->cont_pipe != 0, st->cont_end, st->cont_steps,
		    fini, DRAW_MAXDW, &pl);
		ds.vp_cached = vp_same && pl.cont;      /* the previous draw is right before this one */
		start = pl.start;
		int scr = g_emit_scratch && pl.room <= SCRATCH_DW;
		oa5_ring_init(&r, scr ? g_scr_dw : dw + start, pl.room, NULL, 0);
		r.markers = true;
		uint64_t e0 = mach_absolute_time();
		barrier = om_fbw_need(&st->fbw, fetch, pl.cont, g_fb_overlap, wr);
		int bad = om_m8_emit_fb(&r, &fb, &p, P->baked && !g_draw_full ? &P->pb : NULL, pl.cont,
		    st->cont_pipe == P->serial, barrier, &ds, &dd, ga_addr(scratch));
		if (!bad && scr) {
			emit_scratch_out(dw + start, &r, wc_tt, n_tt, wc_border, n_border);
		}
		if (bad) {
			if (om_place_retry(&pl, n, fini, DRAW_MAXDW) &&
			    (!pl.cont || om_m8_write_fini(dw + start, 1, ga_addr(scratch)) == fini) && om_cb_stream_next(cb) &&
			    (dw = om_cb_stream(cb, &n, &cap, &nsteps)) != NULL) {
				again = 1;
			} else {
				fail = r.msg;
			}
		}
		OM_PERF_ADD_LOCKED(emit_ticks, mach_absolute_time() - e0);
	}
	uint64_t tq0 = PH_NOW();
	uint32_t ttl = 0, an = g_draw_aniso;
	uint32_t tkb = fail ? 0 : gt_tex_kb(&ds, &ttl);
	os_unfair_lock_unlock(&lock);
	if (fail) {
		logm("draw: ", fail, ": the command buffer will fail");
		om_cb_fail(cb, fail);
		st->cont_pipe = 0;
		st->sys_vp_ok = 0;
		return;
	}
	if (ds.vp_cached) {
		OM_PERF_ADD(vp_skips, 1);
	}
	memcpy(st->sys_vp, svp, sizeof(svp));
	st->sys_vp_ok = 1;
	om_cb_stream_done(cb, start + r.n);
	om_enc_scan_rect(enc, wr);
	om_fbw_note(&st->fbw, pl.cont, barrier, wr);
	if (p.fs.e) {   /* gputime.c: the pass's draws and its longest FS (OCEANMETAL_GPU_TIME only) */
		om_gt_draw(cb, osc_str(p.fs.f, p.fs.e->name), (uint32_t)p.fs.e->instrlen * 16u, P->has_fb);
		om_gt_draw_mem(cb, tkb, p.blend[0].enable, ttl, an);
	}
	if (barrier) {
		OM_PERF_ADD(fb_barriers, 1);    /* this draw drains the GPU first (the frames2 line) */
	} else if (fetch) {
		OM_PERF_ADD(fb_skipped, 1);     /* reads the render target, overlaps nothing unflushed */
	}
	st->cont_end = start + r.n;
	st->cont_steps = nsteps;
	st->cont_pipe = P->serial;
	m8_dump(st, P, &p, &rt, &dd, r.n);
	static uint32_t g_nfirst;
	if (st->ndraws++ == 0 && __atomic_fetch_add(&g_nfirst, 1, __ATOMIC_RELAXED) < 16) {
		struct line l;
		line_begin(&l);
		put_s(&l, "draw: first M8 draw of the encoder (the first 16 encoders are logged): prim ");
		put_u(&l, d->primitive);
		put_s(&l, ", ");
		put_u(&l, d->vertex_count);
		put_s(&l, d->index_type ? " indices, " : " vertices, ");
		put_u(&l, d->instance_count);
		put_s(&l, " instance(s): ");
		put_u(&l, r.n);
		put_s(&l, " dwords");
		line_emit(&l);
	}
	PH_ADD(draw_post_ticks, tq0, mach_absolute_time());
}

void
om_m8_draw_primitives(id enc, void *pipe, uint64_t prim, uint64_t start, uint64_t count, uint64_t inst,
                      uint64_t base_inst)
{
	struct oa5_draw d;
	memset(&d, 0, sizeof(d));
	d.primitive = (uint32_t)prim;
	d.vertex_start = (uint32_t)start;
	d.vertex_count = (uint32_t)count;
	d.instance_count = (uint32_t)inst;
	d.base_instance = (uint32_t)base_inst;
	d.index_buffer.bo = OA5_NO_BO;
	if (count == 0 || inst == 0) {
		return;
	}
	m8_draw(enc, pipe, &d, NULL);
}

static void
draw_indexed(id enc, uint64_t prim, uint64_t count, uint64_t type, id ib, uint64_t ib_off, uint64_t inst,
             int64_t base_vertex, uint64_t base_inst)
{
	void *pipe = om_enc_pipeline_m8(enc);
	id cb = NULL;
	struct om_res_view rt;
	if (pipe == NULL) {
		if (om_enc_pass(enc, &cb, &rt)) {
			om_cb_fail(cb, "drawIndexedPrimitives: needs a pipeline with shader functions");
		}
		return;
	}
	if (count == 0 || inst == 0) {
		return;
	}
	struct oa5_draw d;
	memset(&d, 0, sizeof(d));
	d.primitive = (uint32_t)prim;
	d.vertex_count = (uint32_t)count;
	d.instance_count = (uint32_t)inst;
	d.base_instance = (uint32_t)base_inst;
	d.index_type = type == 0 ? 1 : 2;       /* MTLIndexTypeUInt16 / UInt32 */
	d.index_buffer.offset = ib_off;
	d.base_vertex = (int32_t)base_vertex;
	m8_draw(enc, pipe, &d, ib);
}

static void
enc_drawIndexed5(id self, SEL _cmd, uint64_t prim, uint64_t count, uint64_t type, id ib, uint64_t off)
{
	NOTE(self, _cmd);
	draw_indexed(self, prim, count, type, ib, off, 1, 0, 0);
}

static void
enc_drawIndexed6(id self, SEL _cmd, uint64_t prim, uint64_t count, uint64_t type, id ib, uint64_t off, uint64_t inst)
{
	NOTE(self, _cmd);
	draw_indexed(self, prim, count, type, ib, off, inst, 0, 0);
}

static void
enc_drawIndexed8(id self, SEL _cmd, uint64_t prim, uint64_t count, uint64_t type, id ib, uint64_t off, uint64_t inst,
                 int64_t bv, uint64_t bi)
{
	NOTE(self, _cmd);
	draw_indexed(self, prim, count, type, ib, off, inst, bv, bi);
}

static void
enc_drawPrimitives5(id self, SEL _cmd, uint64_t prim, uint64_t start, uint64_t count, uint64_t inst, uint64_t bi)
{
	NOTE(self, _cmd);
	void *pipe = om_enc_pipeline_m8(self);
	if (pipe) {
		om_m8_draw_primitives(self, pipe, prim, start, count, inst, bi);
		return;
	}
	if (bi == 0) {      /* the built-in M6 triangle path (objects.c) */
		((void (*)(id, SEL, uint64_t, uint64_t, uint64_t, uint64_t))objc_msgSend)(self,
		    S_("drawPrimitives:vertexStart:vertexCount:instanceCount:"), prim, start, count, inst);
		return;
	}
	id cb = NULL;
	struct om_res_view rt;
	if (om_enc_pass(self, &cb, &rt)) {
		om_cb_fail(cb, "drawPrimitives:...baseInstance: needs a pipeline with shader functions");
	}
}

/* ------------------------------------------------------------ registration */

#define VP "{?=dddddd}"
#define SC "{?=QQQQ}"
#define RANGE "{_NSRange=QQ}"

int
om_m8_init(Class dev, Class renc)
{
	int ok = 1;
	const char *e = getenv("OCEANMETAL_MESA_STATE");
	if (e && e[0] == '1') {
		g_compat = 0;
	}
	e = getenv("OCEANMETAL_DRAW_FULL");
	if (e && e[0] == '1') {
		g_draw_full = 1;
		om_log("OCEANMETAL_DRAW_FULL=1: ", "every draw emits the complete sequence (restore, prep, program)");
	}
	e = getenv("OCEANMETAL_FB_OVERLAP");
	if (e && e[0] == '0' && e[1] == 0) {
		g_fb_overlap = 0;
		om_log("OCEANMETAL_FB_OVERLAP=0: ", "every draw whose FS reads the render target gets the framebuffer-fetch barrier");
	}
	e = getenv("OCEANMETAL_FB_BARRIER");
	if (e && !strcmp(e, "all")) {
		g_om_fb_all = 1;
		g_fb_overlap = 0;
		om_log("OCEANMETAL_FB_BARRIER=all: ", "every draw whose FS declares [[color(n)]] gets the framebuffer-fetch barrier (boot 115)");
	}
	e = getenv("OCEANMETAL_EMIT_SCRATCH");
	if (e && e[0] == '0' && e[1] == 0) {
		g_emit_scratch = 0;
		om_log("OCEANMETAL_EMIT_SCRATCH=0: ", "draws are emitted straight into the write-combined stream and arena");
	}
	e = getenv("OCEANMETAL_DRAW_PHASES");
	if (e && e[0] == '0' && e[1] == 0) {
		g_phases = 0;
		om_log("OCEANMETAL_DRAW_PHASES=0: ", "no phase timers in the draw path (the per-draw phases read 0)");
	}
	e = getenv("OCEANMETAL_VP_CACHE");
	if (e && e[0] == '1' && e[1] == 0) {
		g_vp_cache = 1;
		om_log("OCEANMETAL_VP_CACHE=1: ", "a continued draw with the previous draw's viewport leaves out the WFI and the "
		       "viewport registers");
	}
	e = getenv("OCEANMETAL_FS_TWO_QUADS");
	if (e && e[0] == '1') {
		g_compat |= OA5_COMPAT_FS_TWO_QUADS;
		om_log("OCEANMETAL_FS_TWO_QUADS=1: ", "every fragment shader runs at TWO_QUADS (M7's thread size)");
	}
	ok &= om_library_init(dev);

	g_samp_cls = objc_allocateClassPair(objc_getClass("NSObject"), "OceanMTLSamplerState", 0);
	if (g_samp_cls == NULL) {
		om_log("objc_allocateClassPair failed for ", "OceanMTLSamplerState");
		return 0;
	}
	(void)class_addIvar(g_samp_cls, "_om", sizeof(void *), 3, "^v");
	ok &= add(g_samp_cls, "label", (void *)samp_label, "@16@0:8");
	ok &= add(g_samp_cls, "device", (void *)samp_device, "@16@0:8");
	ok &= add(g_samp_cls, "dealloc", (void *)samp_dealloc, "v16@0:8");
	ok &= add(g_samp_cls, "forwardingTargetForSelector:", (void *)samp_forward, "@24@0:8:16");
	ok &= add(g_samp_cls, "formattedDescription:", (void *)om_formattedDescription, "@24@0:8Q16");
	Protocol *pr = objc_getProtocol("MTLSamplerState");
	if (pr) {
		(void)class_addProtocol(g_samp_cls, pr);
	}
	objc_registerClassPair(g_samp_cls);
	Ivar iv = class_getInstanceVariable(g_samp_cls, "_om");
	g_samp_ivoff = iv ? ivar_getOffset(iv) : -1;
	if (g_samp_ivoff <= 0) {
		om_log("no _om ivar on ", "OceanMTLSamplerState");
		ok = 0;
	}

	ok &= add(dev, "newSamplerStateWithDescriptor:", (void *)dev_newSamplerStateWithDescriptor, "@24@0:8@16");
	ok &= add(dev, "oceanSetDrawFull:", (void *)dev_oceanSetDrawFull, "v20@0:8B16");
	ok &= add(dev, "oceanSetFbOverlap:", (void *)dev_oceanSetFbOverlap, "v20@0:8B16");
	ok &= add(dev, "oceanSetEmitScratch:", (void *)dev_oceanSetEmitScratch, "v20@0:8B16");
	ok &= add(dev, "oceanSetVpCache:", (void *)dev_oceanSetVpCache, "v20@0:8B16");
	ok &= add(dev, "newRenderPipelineStateWithDescriptor:options:reflection:error:", (void *)dev_newRPSOptions,
	    "@48@0:8@16Q24^@32^@40");
	ok &= add(dev, "newRenderPipelineStateWithDescriptor:completionHandler:", (void *)dev_newRPSHandler,
	    "v32@0:8@16@?24");
	ok &= add(dev, "newRenderPipelineStateWithDescriptor:options:completionHandler:",
	    (void *)dev_newRPSOptionsHandler, "v40@0:8@16Q24@?32");

	Class c = renc;
	ok &= add(c, "setVertexBuffer:offset:atIndex:", (void *)enc_setVertexBuffer, "v40@0:8@16Q24Q32");
	ok &= add(c, "setFragmentBuffer:offset:atIndex:", (void *)enc_setFragmentBuffer, "v40@0:8@16Q24Q32");
	ok &= add(c, "setVertexBytes:length:atIndex:", (void *)enc_setVertexBytes, "v40@0:8r^v16Q24Q32");
	ok &= add(c, "setFragmentBytes:length:atIndex:", (void *)enc_setFragmentBytes, "v40@0:8r^v16Q24Q32");
	ok &= add(c, "setVertexBufferOffset:atIndex:", (void *)enc_setVertexBufferOffset, "v32@0:8Q16Q24");
	ok &= add(c, "setFragmentBufferOffset:atIndex:", (void *)enc_setFragmentBufferOffset, "v32@0:8Q16Q24");
	ok &= add(c, "setVertexBuffers:offsets:withRange:", (void *)enc_setVertexBuffers, "v48@0:8r^@16r^Q24" RANGE "32");
	ok &= add(c, "setFragmentBuffers:offsets:withRange:", (void *)enc_setFragmentBuffers,
	    "v48@0:8r^@16r^Q24" RANGE "32");
	ok &= add(c, "setVertexTexture:atIndex:", (void *)enc_setVertexTexture, "v32@0:8@16Q24");
	ok &= add(c, "setFragmentTexture:atIndex:", (void *)enc_setFragmentTexture, "v32@0:8@16Q24");
	ok &= add(c, "setFragmentTextures:withRange:", (void *)enc_setFragmentTextures, "v40@0:8r^@16" RANGE "24");
	ok &= add(c, "setVertexSamplerState:atIndex:", (void *)enc_setVertexSamplerState, "v32@0:8@16Q24");
	ok &= add(c, "setFragmentSamplerState:atIndex:", (void *)enc_setFragmentSamplerState, "v32@0:8@16Q24");
	ok &= add(c, "setFragmentSamplerStates:withRange:", (void *)enc_setFragmentSamplerStates, "v40@0:8r^@16" RANGE "24");
	ok &= add(c, "setFragmentTexture:atTextureIndex:samplerState:atSamplerIndex:", (void *)enc_setFragmentTextureSampler,
	    "v48@0:8@16Q24@32Q40");
	ok &= add(c, "setViewport:", (void *)enc_setViewport, "v64@0:8" VP "16");
	ok &= add(c, "setScissorRect:", (void *)enc_setScissorRect, "v48@0:8" SC "16");
	ok &= add(c, "setCullMode:", (void *)enc_setCullMode, "v24@0:8Q16");
	ok &= add(c, "setFrontFacingWinding:", (void *)enc_setFrontFacingWinding, "v24@0:8Q16");
	ok &= add(c, "setTriangleFillMode:", (void *)enc_setTriangleFillMode, "v24@0:8Q16");
	ok &= add(c, "setBlendColorRed:green:blue:alpha:", (void *)enc_setBlendColor, "v32@0:8f16f20f24f28");
	ok &= add(c, "setDepthBias:slopeScale:clamp:", (void *)enc_setDepthBias, "v28@0:8f16f20f24");
	ok &= add(c, "drawPrimitives:vertexStart:vertexCount:instanceCount:baseInstance:", (void *)enc_drawPrimitives5,
	    "v56@0:8Q16Q24Q32Q40Q48");
	ok &= add(c, "drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:", (void *)enc_drawIndexed5,
	    "v56@0:8Q16Q24Q32@40Q48");
	ok &= add(c, "drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:instanceCount:",
	    (void *)enc_drawIndexed6, "v64@0:8Q16Q24Q32@40Q48Q56");
	ok &= add(c, "drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:instanceCount:baseVertex:"
	             "baseInstance:", (void *)enc_drawIndexed8, "v80@0:8Q16Q24Q32@40Q48Q56q64Q72");
	return ok;
}
