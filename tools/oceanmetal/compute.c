/*
 * OceanMetal M11: compute pipelines and the compute command encoder
 * (docs/metal-m11.md), emitted with compute_emit.c (a port of Mesa's
 * freedreno a5xx fd5_compute.c).
 *
 * Pipeline: newComputePipelineStateWithFunction:error: (and the
 * options/reflection, descriptor and completionHandler forms) takes the
 * kernel's shader cache entry (library.c binds OceanMTLFunctions to it),
 * checks it with ocs_check_kernel and uploads its code into render.c's shared
 * code heap. maxTotalThreadsPerThreadgroup / threadExecutionWidth follow
 * fd5_get_compute_state_info (waves limited by the register footprint).
 *
 * Encoder: buffers (setBuffer / setBytes / offsets / ranges), textures (read,
 * sampled and written), samplers and threadgroup memory lengths are kept per
 * encoder. Each dispatch appends the complete sequence to the command
 * buffer's IB (restore, CS program, state, constants, CP_EXEC_CS, cache flush
 * + WFI), like the M8 draws, so dispatches and draws of one command buffer run
 * in encoding order and each sees what the earlier ones wrote. Device buffers
 * the kernel may write (read_write) and written textures are listed as GPU
 * written (cb_use): invalidated / copied back after the GPU work; everything
 * else the kernel reads is listed as read. Constant ranges the kernel pushes
 * are read by the CP when the dispatch runs if the bound buffer covers them,
 * else (setBytes of a scalar) copied when the dispatch is encoded.
 *
 * Not supported (the command buffer fails, with the reason in the log):
 * indirect dispatches, tile dispatches (dispatchThreadsPerTile: tile shaders
 * stay unsupported, surface.c's supportsTileShaders says NO), imageblocks,
 * stage-in regions, private / global memory, mip levels other than 0 and
 * texture types other than 2D. dispatchThreads: with a partial last
 * threadgroup programs the exact grid size into HLSQ_CS_NDRANGE (GLOBALSIZE)
 * and rounds the group count up; whether the A506 masks the extra threads is
 * what mtl-probe's M11 non-uniform line reports.
 *
 * SPDX-License-Identifier: MIT
 */
#include "om_obj.h"
#include "m8.h"
#include "om_objc.h"
#include "compute_emit.h"

#define CS_MAXDW        (8u << 10)
#define CS_MAXRELOCS    256u

/* ------------------------------------------------------------ pipeline state */

struct om_cpipe {
	id label;               /* first member (objects.c label_slot) */
	id fn;                  /* retained OceanMTLFunction */
	const struct osc_file *f;
	const struct osc_entry *e;
	id code;                /* the code heap chunk (render.c keeps it alive) */
	uint32_t code_off;
	uint32_t max_threads, width;
};

static void
logc(const char *a, const char *b, const char *c)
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

static id
cpipe_new(id dev, id fn, id *error)
{
	if (error) {
		*error = NULL;
	}
	const char *why = NULL;
	const struct osc_file *f = om_shader_cache();
	const struct osc_entry *e = NULL;
	char msg[192];
	if (f == NULL) {
		why = "no shader cache (OCEANMETAL_SHADER_CACHE or OceanMetal.bundle/ocean-shaders.cache)";
	} else if (!om_is_function(fn)) {
		why = "needs a kernel function from an OceanMTLLibrary";
	} else if ((e = om_function_entry(fn, &why)) == NULL) {
		why = why ? why : "the function has no shader cache entry";
	} else if (ocs_check_kernel(f, e, msg, sizeof(msg)) != 0) {
		why = msg;
	}
	struct om_cpipe *p = NULL;
	if (why == NULL) {
		p = calloc(1, sizeof(*p));
		if (p == NULL || om_code_heap(dev, f, e, &p->code, &p->code_off) != 0) {
			why = "shader code heap full or no buffer";
		}
	}
	if (why) {
		logc("newComputePipelineStateWithFunction: ", why, ": nil");
		if (error) {
			*error = om_nserror("newComputePipelineStateWithFunction", why);
		}
		free(p);
		return NULL;
	}
	p->f = f;
	p->e = e;
	p->fn = objc_retain(fn);
	ocs_kernel_limits(e, &p->max_threads, &p->width);
	struct line l;
	line_begin(&l);
	put_s(&l, "newComputePipelineStateWithFunction: ");
	put_s(&l, osc_str(f, e->name));
	put_s(&l, " (entry ");
	put_u(&l, (uint64_t)(e - f->entries));
	put_s(&l, ", ");
	put_u(&l, e->instrs_count);
	put_s(&l, " instructions), maxTotalThreadsPerThreadgroup ");
	put_u(&l, p->max_threads);
	put_s(&l, ", threadExecutionWidth ");
	put_u(&l, p->width);
	put_s(&l, ": ok");
	line_emit(&l);
	return om_create(K_CPIPE, p);
}

static id
dev_newCPSFunction(id self, SEL _cmd, id fn, id *error)
{
	NOTE(self, _cmd);
	return cpipe_new(self, fn, error);
}

static id
dev_newCPSFunctionOptions(id self, SEL _cmd, id fn, uint64_t options, id *reflection, id *error)
{
	(void)options;
	NOTE(self, _cmd);
	if (reflection) {
		*reflection = NULL;     /* no reflection objects (as M8) */
	}
	return cpipe_new(self, fn, error);
}

static id
dev_newCPSDescriptor(id self, SEL _cmd, id desc, uint64_t options, id *reflection, id *error)
{
	(void)options;
	NOTE(self, _cmd);
	if (reflection) {
		*reflection = NULL;
	}
	return cpipe_new(self, desc ? msg_id(desc, "computeFunction") : NULL, error);
}

/* completionHandler forms: synchronous, then the block */
static void
call_handler(void *block, id ps, id err, int with_reflection)
{
	if (block) {
		if (with_reflection) {
			((void (*)(void *, id, id, id))((struct om_block *)block)->invoke)(block, ps, NULL, err);
		} else {
			((void (*)(void *, id, id))((struct om_block *)block)->invoke)(block, ps, err);
		}
	}
	if (ps) {
		objc_release(ps);
	}
}

static void
dev_newCPSFunctionHandler(id self, SEL _cmd, id fn, void *block)
{
	NOTE(self, _cmd);
	id err = NULL;
	id ps = cpipe_new(self, fn, &err);
	call_handler(block, ps, err, 0);
}

static void
dev_newCPSFunctionOptionsHandler(id self, SEL _cmd, id fn, uint64_t options, void *block)
{
	(void)options;
	NOTE(self, _cmd);
	id err = NULL;
	id ps = cpipe_new(self, fn, &err);
	call_handler(block, ps, err, 1);
}

static void
dev_newCPSDescriptorHandler(id self, SEL _cmd, id desc, uint64_t options, void *block)
{
	(void)options;
	NOTE(self, _cmd);
	id err = NULL;
	id ps = cpipe_new(self, desc ? msg_id(desc, "computeFunction") : NULL, &err);
	call_handler(block, ps, err, 1);
}

static uint64_t dev_maxThreadgroupMemoryLength(id self, SEL _cmd) { NOTE(self, _cmd); return OCS_SHARED_MEM_SIZE; }

static uint64_t
cpipe_maxTotal(id self, SEL _cmd)
{
	NOTE(self, _cmd);
	struct om_cpipe *p = ST(self, K_CPIPE);
	return p ? p->max_threads : 0;
}

static uint64_t
cpipe_width(id self, SEL _cmd)
{
	NOTE(self, _cmd);
	struct om_cpipe *p = ST(self, K_CPIPE);
	return p ? p->width : 0;
}

static uint64_t
cpipe_staticTG(id self, SEL _cmd)
{
	NOTE(self, _cmd);
	struct om_cpipe *p = ST(self, K_CPIPE);
	return p ? p->e->shared_size : 0;
}

static BOOL cpipe_no(id self, SEL _cmd) { NOTE(self, _cmd); return NO; }

static uint64_t
cpipe_imageblockLength(id self, SEL _cmd, struct mtl_size s)
{
	(void)s;
	NOTE(self, _cmd);
	return 0;
}

static void
cpipe_dealloc(id self, SEL _cmd)
{
	(void)_cmd;
	struct om_cpipe *p = ST(self, K_CPIPE);
	if (p) {
		set_obj(&p->fn, NULL);
		set_obj(&p->label, NULL);
		free(p);
	}
	super_dealloc(self);
}

/* ------------------------------------------------------------ encoder */

struct om_bind {
	id obj;                 /* retained */
	uint64_t off;
	uint64_t len;           /* setBytes: the length; 0: to the end of the buffer */
};

struct om_cenc {
	id label;               /* first member (label_slot) */
	id cb;                  /* retained */
	int ended;
	uint64_t dispatch_type;
	id pipe;                /* retained OceanMTLComputePipelineState */
	struct om_bind buf[31];
	id tex[31];
	id samp[16];
	uint32_t tglen[31];
	id arena;               /* setBytes / border / texture-table memory, +1 */
	uint8_t *arena_cpu;
	uint32_t arena_used;
	uint32_t *dw;
	struct oa5_reloc *rel;
	uint32_t ndispatch;
};

static struct om_cenc *
cenc(id self)
{
	struct om_cenc *e = ST(self, K_CENC);
	return e && !e->ended ? e : NULL;
}

static id
new_encoder(id self, uint64_t type)
{
	struct om_cb *c = ST(self, K_CB);
	struct om_cenc *e = calloc(1, sizeof(*e));
	if (c == NULL || e == NULL) {
		free(e);
		return NULL;
	}
	if (c->status >= CB_COMMITTED) {
		cb_fail(c, "computeCommandEncoder after commit");
	}
	e->cb = objc_retain(self);
	e->dispatch_type = type;
	return objc_autorelease(om_create(K_CENC, e));
}

static id cb_computeCommandEncoder(id self, SEL _cmd) { NOTE(self, _cmd); return new_encoder(self, 0); }

/* MTLDispatchTypeConcurrent runs serially here (a WFI after every dispatch) */
static id cb_computeCommandEncoderWithDispatchType(id self, SEL _cmd, uint64_t t) { NOTE(self, _cmd); return new_encoder(self, t); }

static id
cb_computeCommandEncoderWithDescriptor(id self, SEL _cmd, id desc)
{
	NOTE(self, _cmd);
	return new_encoder(self, desc ? msg_u64(desc, "dispatchType") : 0);
}

static uint64_t
cenc_dispatchType(id self, SEL _cmd)
{
	NOTE(self, _cmd);
	struct om_cenc *e = ST(self, K_CENC);
	return e ? e->dispatch_type : 0;
}

static void
cenc_setPipeline(id self, SEL _cmd, id pipe)
{
	NOTE(self, _cmd);
	struct om_cenc *e = cenc(self);
	if (e) {
		if (pipe && ST(pipe, K_CPIPE) == NULL) {
			om_log("setComputePipelineState: not an OceanMTLComputePipelineState: ", "ignored");
			return;
		}
		set_obj(&e->pipe, pipe);
	}
}

/* LEN bytes of the encoder's arena, 16-byte aligned */
static int
arena_alloc_aligned(struct om_cenc *e, uint32_t len, uint32_t align, id *obj, uint64_t *off, uint8_t **cpu)
{
	if (len == 0 || len > OM_ARENA_SIZE) {
		return 0;
	}
	e->arena_used = (e->arena_used + align - 1) & ~(align - 1);    /* align: a power of two >= 16 */
	if (e->arena == NULL || e->arena_used + len > OM_ARENA_SIZE) {
		id b = om_arena_get(g_device);
		if (b == NULL) {
			return 0;
		}
		om_arena_put(e->arena);  /* the full one: reused once its command buffers are gone */
		e->arena = b;
		e->arena_cpu = ((uint8_t *(*)(id, SEL))objc_msgSend)(b, S("contents"));
		e->arena_used = 0;
		if (e->arena_cpu == NULL) {
			om_arena_put(e->arena);
			e->arena = NULL;
			return 0;
		}
	}
	*obj = e->arena;
	*off = e->arena_used;
	*cpu = e->arena_cpu + e->arena_used;
	e->arena_used = (e->arena_used + len + 15u) & ~15u;
	return 1;
}

#define TABLE_ALIGN 256u        /* as render.c: texture descriptor tables and border colours */

static int
arena_alloc(struct om_cenc *e, uint32_t len, id *obj, uint64_t *off, uint8_t **cpu)
{
	return arena_alloc_aligned(e, len, 16, obj, off, cpu);
}

static void
bind_buffer(id self, id buf, uint64_t off, uint64_t idx)
{
	struct om_cenc *e = cenc(self);
	if (e && idx < 31) {
		set_obj(&e->buf[idx].obj, buf);
		e->buf[idx].off = off;
		e->buf[idx].len = 0;
	}
}

static void cenc_setBuffer(id self, SEL _cmd, id b, uint64_t off, uint64_t i) { NOTE(self, _cmd); bind_buffer(self, b, off, i); }

static void
cenc_setBufferOffset(id self, SEL _cmd, uint64_t off, uint64_t i)
{
	NOTE(self, _cmd);
	struct om_cenc *e = cenc(self);
	if (e && i < 31 && e->buf[i].len == 0) {
		e->buf[i].off = off;
	}
}

static void
cenc_setBuffers(id self, SEL _cmd, const id *b, const uint64_t *o, struct ns_range r)
{
	NOTE(self, _cmd);
	for (uint64_t k = 0; b && k < r.len; k++) {
		bind_buffer(self, b[k], o ? o[k] : 0, r.loc + k);
	}
}

static void
cenc_setBytes(id self, SEL _cmd, const void *p, uint64_t n, uint64_t i)
{
	NOTE(self, _cmd);
	struct om_cenc *e = cenc(self);
	if (e == NULL || i >= 31) {
		return;
	}
	id obj = NULL;
	uint64_t off = 0;
	uint8_t *cpu = NULL;
	if (p == NULL || n > OM_ARENA_SIZE || !arena_alloc(e, (uint32_t)n, &obj, &off, &cpu)) {
		om_log("setBytes:length:atIndex: no arena memory (length 0 or > 64 KB): ", "slot cleared");
		set_obj(&e->buf[i].obj, NULL);
		return;
	}
	om_memcpy(cpu, p, n);
	set_obj(&e->buf[i].obj, obj);
	e->buf[i].off = off;
	e->buf[i].len = n;
}

static void
cenc_setTexture(id self, SEL _cmd, id t, uint64_t i)
{
	NOTE(self, _cmd);
	struct om_cenc *e = cenc(self);
	if (e && i < 31) {
		set_obj(&e->tex[i], t);
	}
}

static void
cenc_setTextures(id self, SEL _cmd, const id *t, struct ns_range r)
{
	NOTE(self, _cmd);
	struct om_cenc *e = cenc(self);
	for (uint64_t k = 0; e && t && k < r.len && r.loc + k < 31; k++) {
		set_obj(&e->tex[r.loc + k], t[k]);
	}
}

static void
bind_sampler(id self, id s, uint64_t i)
{
	struct om_cenc *e = cenc(self);
	if (e && i < 16) {
		if (s && om_sampler_state(s) == NULL) {
			om_log("setSamplerState:atIndex: not an OceanMTLSamplerState: ", "ignored");
			s = NULL;
		}
		set_obj(&e->samp[i], s);
	}
}

static void cenc_setSampler(id self, SEL _cmd, id s, uint64_t i) { NOTE(self, _cmd); bind_sampler(self, s, i); }

static void
cenc_setSamplerClamp(id self, SEL _cmd, id s, float lo, float hi, uint64_t i)
{
	(void)lo;
	(void)hi;
	NOTE(self, _cmd);      /* the clamps are the sampler's own here */
	bind_sampler(self, s, i);
}

static void
cenc_setSamplers(id self, SEL _cmd, const id *s, struct ns_range r)
{
	NOTE(self, _cmd);
	for (uint64_t k = 0; s && k < r.len; k++) {
		bind_sampler(self, s[k], r.loc + k);
	}
}

static void
cenc_setThreadgroupMemoryLength(id self, SEL _cmd, uint64_t len, uint64_t i)
{
	NOTE(self, _cmd);
	struct om_cenc *e = cenc(self);
	if (e && i < 31) {
		e->tglen[i] = (uint32_t)(len > 0xffffffffu ? 0xffffffffu : len);
	}
}

static struct oa5_addr
ga_addr(uint64_t ga)
{
	struct oa5_addr a = { ga ? 0u : OA5_NO_BO, 0, ga };
	return a;
}

/* the bound buffer at I as the emitter sees it; WRITES: the GPU may write it */
static const char *
use_buffer(struct om_cenc *e, struct om_cb *c, unsigned i, int writes, struct oa5_buffer *out)
{
	struct om_bind *b = &e->buf[i];
	struct om_res *r = ST(b->obj, K_BUF);
	if (r == NULL) {
		return "a buffer the kernel uses is not bound (or not an OceanMTLBuffer)";
	}
	if (!res_gpu(r) || b->off >= r->len) {
		return "a bound buffer has no GPU memory or the offset is past its end";
	}
	out->gpu = ga_addr(r->ga + b->off);
	out->cpu = r->cpu + b->off;
	uint64_t n = b->len ? b->len : r->len - b->off;
	out->size = (uint32_t)(n > 0xffffffffu ? 0xffffffffu : n);
	if (!(writes ? cb_use(c, b->obj, r, 1) : cb_use_read(c, b->obj, r))) {
		return "more than 64 resources in one command buffer";
	}
	m_keep(e->cb, b->obj);
	return NULL;
}

static const char *
use_texture(struct om_cenc *e, struct om_cb *c, unsigned i, int writes, struct oa5_texture *t)
{
	id obj = e->tex[i];
	struct om_res *r = ST(obj, K_TEX);
	struct om_res_view v;
	if (r == NULL || !om_res_view(obj, &v)) {
		return "a texture the kernel uses is not bound (or not an OceanMTLTexture)";
	}
	if (!v.ga) {
		return "a bound texture has no GPU memory";
	}
	if (r->type != MTL_TEX_2D) {
		return "compute textures: 2D only";
	}
	if (om_tsc(r)) {
		return "compute on the scanout copy drawn in TILE5_3 (OCEANMETAL_TILED_SCANOUT=0 draws it linear)";
	}
	if (!ocs_format_ok((uint32_t)v.fmt, writes)) {
		return writes ? "writable texture: pixel format not supported" : "texture: pixel format not supported";
	}
	memset(t, 0, sizeof(*t));
	t->pixel_format = (uint32_t)v.fmt;
	t->texture_type = 2;
	t->width = v.w;
	t->height = v.h;
	t->array_length = 1;
	t->mip_levels = 1;
	t->pitch = v.pitch;
	t->layer_size = v.pitch * ((v.h + 31u) & ~31u);
	t->base = ga_addr(v.ga);
	if (!(writes ? cb_use(c, obj, r, 1) : cb_use_read(c, obj, r))) {
		return "more than 64 resources in one command buffer";
	}
	m_keep(e->cb, obj);
	return NULL;
}

static void
dispatch(id self, struct mtl_size groups, struct mtl_size local, struct mtl_size threads)
{
	struct om_cenc *e = cenc(self);
	struct om_cb *c = e ? ST(e->cb, K_CB) : NULL;
	if (c == NULL) {
		return;
	}
	struct om_cpipe *P = ST(e->pipe, K_CPIPE);
	if (P == NULL) {
		cb_fail(c, "dispatch without a compute pipeline state");
		return;
	}
	if (groups.w == 0 || groups.h == 0 || groups.d == 0) {
		return;         /* nothing to run */
	}
	if (c->bad) {
		return;
	}
	if (e->dw == NULL) {
		e->dw = malloc(CS_MAXDW * 4u);
		e->rel = malloc(CS_MAXRELOCS * sizeof(*e->rel));
		if (e->dw == NULL || e->rel == NULL) {
			cb_fail(c, "out of memory (dispatch buffer)");
			return;
		}
	}
	struct ocs_kernel k = { P->f, P->e, ga_addr(0) };
	const char *fail = NULL;
	static struct ocs_bindings b;          /* large: one dispatch at a time (lock) */
	static struct oa5_texture texs[31];
	static os_unfair_lock lock;
	os_unfair_lock_lock(&lock);
	memset(&b, 0, sizeof(b));
	for (int i = 0; i < 31; i++) {
		b.buffers[i].gpu = ga_addr(0);
		b.threadgroup_len[i] = e->tglen[i];
	}
	struct om_res *code = ST(P->code, K_BUF);
	if (code == NULL || !res_gpu(code)) {
		fail = "no GPU memory for the shader code";
	} else {
		k.code = ga_addr(code->ga + P->code_off);
		m_keep(e->cb, P->code);
		if (!cb_use_read(c, P->code, code)) {
			fail = "more than 64 resources in one command buffer";
		}
	}
	/* device buffers: written unless every argument at the index is read-only */
	uint32_t dev = ocs_device_buffer_mask(&k), ro = 0;
	unsigned nb;
	const struct osc_binding *bind = osc_bindings(P->f, P->e, &nb);
	for (unsigned i = 0; i < nb; i++) {
		if (bind[i].kind == OSC_B_BUFFER_DEVICE && bind[i].index >= 0 && bind[i].index < 31 &&
		    !(bind[i].flags & OSC_BF_READ_WRITE)) {
			ro |= 1u << bind[i].index;
		}
	}
	for (unsigned i = 0; i < nb; i++) {
		if (bind[i].kind == OSC_B_BUFFER_DEVICE && bind[i].index >= 0 && bind[i].index < 31 &&
		    (bind[i].flags & OSC_BF_READ_WRITE)) {
			ro &= ~(1u << bind[i].index);
		}
	}
	uint32_t cbm = ocs_constant_buffer_mask(&k);
	for (unsigned i = 0; i < 31 && !fail; i++) {
		if ((dev | cbm) >> i & 1) {
			fail = use_buffer(e, c, i, (dev >> i & 1) && !(ro >> i & 1), &b.buffers[i]);
		}
	}
	uint32_t tm = ocs_texture_mask(&k) | P->e->tex_mask, im = ocs_image_mask(&k);
	for (unsigned i = 0; i < 31 && !fail; i++) {
		if (((tm | im) >> i & 1) && (e->tex[i] || (im >> i & 1) || ocs_texture_mask(&k) >> i & 1)) {
			fail = use_texture(e, c, i, im >> i & 1, &texs[i]);
			b.textures[i] = &texs[i];
		}
	}
	for (unsigned i = 0; i < 16; i++) {
		b.samplers[i] = om_sampler_state(e->samp[i]);
	}
	id aobj = NULL;
	uint64_t aoff = 0;
	uint8_t *acpu = NULL;
	struct om_res *ar;
	uint32_t tsz = ocs_tex_table_size(&k);
	if (!fail && tsz) {
		if (arena_alloc_aligned(e, tsz, TABLE_ALIGN, &aobj, &aoff, &acpu) && (ar = ST(aobj, K_BUF)) && res_gpu(ar)) {
			b.tex_table = (struct oa5_mem){ acpu, ga_addr(ar->ga + aoff), tsz };
		} else {
			fail = "no memory for the texture table";
		}
	}
	uint32_t bsz = fail ? 0 : ocs_border_size(&k, &b);   /* bound and constexpr samplers */
	if (bsz) {
		if (arena_alloc_aligned(e, bsz, TABLE_ALIGN, &aobj, &aoff, &acpu) && (ar = ST(aobj, K_BUF)) && res_gpu(ar)) {
			b.border = (struct oa5_mem){ acpu, ga_addr(ar->ga + aoff), bsz };
		} else {
			fail = "no memory for the border colours";
		}
	}
	if (e->arena) {         /* setBytes data, tables: the arena lives as long as the command buffer */
		m_keep(e->cb, e->arena);
		if (!fail && !om_cb_use_buffer(e->cb, e->arena)) {
			fail = "more than 64 resources in one command buffer";
		}
	}
	uint64_t scratch = om_gpu_scratch();
	if (!fail && !scratch) {
		fail = "the GPU is not open";
	}
	struct ocs_grid g;
	memset(&g, 0, sizeof(g));
	uint64_t gv[3] = { groups.w, groups.h, groups.d }, lv[3] = { local.w, local.h, local.d };
	for (int i = 0; i < 3 && !fail; i++) {
		if (gv[i] > 0xffffffffu || lv[i] > 0xffffffffu) {
			fail = "grid too large";
			break;
		}
		g.groups[i] = (uint32_t)gv[i];
		g.local[i] = (uint32_t)lv[i];
	}
	if (threads.w) {
		g.threads[0] = (uint32_t)threads.w;
		g.threads[1] = (uint32_t)threads.h;
		g.threads[2] = (uint32_t)threads.d;
	}
	struct oa5_ring r;
	oa5_ring_init(&r, e->dw, CS_MAXDW, e->rel, CS_MAXRELOCS);
	if (!fail && ocs_emit_dispatch(&r, &k, &b, &g, ga_addr(scratch)) != 0) {
		fail = r.msg;
	}
	if (fail) {
		logc("dispatch: ", fail, ": the command buffer will fail");
		cb_fail(c, fail);
		os_unfair_lock_unlock(&lock);
		return;
	}
	os_unfair_lock_unlock(&lock);
	if (!om_cb_append(e->cb, e->dw, r.n)) {
		cb_fail(c, "command stream full");
		return;
	}
	if (e->ndispatch++ == 0) {
		struct line l;
		line_begin(&l);
		put_s(&l, "dispatch: first of the encoder: ");
		put_s(&l, osc_str(P->f, P->e->name));
		put_s(&l, ", ");
		put_u(&l, g.groups[0]);
		put_s(&l, "x");
		put_u(&l, g.groups[1]);
		put_s(&l, "x");
		put_u(&l, g.groups[2]);
		put_s(&l, " groups of ");
		put_u(&l, g.local[0]);
		put_s(&l, "x");
		put_u(&l, g.local[1]);
		put_s(&l, "x");
		put_u(&l, g.local[2]);
		put_s(&l, ": ");
		put_u(&l, r.n);
		put_s(&l, " dwords");
		line_emit(&l);
	}
}

static void
cenc_dispatchThreadgroups(id self, SEL _cmd, struct mtl_size groups, struct mtl_size local)
{
	NOTE(self, _cmd);
	struct mtl_size none = { 0, 0, 0 };
	dispatch(self, groups, local, none);
}

static void
cenc_dispatchThreads(id self, SEL _cmd, struct mtl_size threads, struct mtl_size local)
{
	NOTE(self, _cmd);
	if (local.w == 0 || local.h == 0 || local.d == 0) {
		struct om_cenc *e = cenc(self);
		struct om_cb *c = e ? ST(e->cb, K_CB) : NULL;
		if (c) {
			cb_fail(c, "dispatchThreads: empty threadgroup size");
		}
		return;
	}
	struct mtl_size groups = { (threads.w + local.w - 1) / local.w, (threads.h + local.h - 1) / local.h,
				   (threads.d + local.d - 1) / local.d };
	static int logged;
	if (!logged && (threads.w % local.w || threads.h % local.h || threads.d % local.d)) {
		logged = 1;
		om_log("dispatchThreads: partial threadgroups: the exact grid goes to HLSQ_CS_NDRANGE (GLOBALSIZE); ",
		    "masking of the extra threads by the A506 is unverified (mtl-probe M11 non-uniform)");
	}
	dispatch(self, groups, local, threads);
}

static void
cenc_unsupported(id self, SEL _cmd)
{
	NOTE(self, _cmd);
	struct om_cenc *e = cenc(self);
	struct om_cb *c = e ? ST(e->cb, K_CB) : NULL;
	if (c) {
		logc("compute encoder: ", sel_getName(_cmd), " is not implemented: the command buffer will fail");
		cb_fail(c, "unsupported compute encoder call (indirect / tile dispatch, stage-in)");
	}
}

static void cenc_dispatchIndirect(id self, SEL _cmd, id b, uint64_t off, struct mtl_size l) { (void)b; (void)off; (void)l; cenc_unsupported(self, _cmd); }
static void cenc_setStageInRegion(id self, SEL _cmd, struct mtl_region r) { (void)r; cenc_unsupported(self, _cmd); }

static void
cenc_setImageblock(id self, SEL _cmd, uint64_t w, uint64_t h)
{
	(void)w;
	(void)h;
	NOTE(self, _cmd);       /* no imageblocks (a kernel using one is refused at pipeline creation) */
}

static void cenc_nop(id self, SEL _cmd) { NOTE(self, _cmd); }
static void cenc_nop_id(id self, SEL _cmd, id a) { (void)a; NOTE(self, _cmd); }
static void cenc_nop_q(id self, SEL _cmd, uint64_t a) { (void)a; NOTE(self, _cmd); }
static void cenc_nop_id_q(id self, SEL _cmd, id a, uint64_t q) { (void)a; (void)q; NOTE(self, _cmd); }
static void cenc_nop_p_q(id self, SEL _cmd, const id *a, uint64_t n) { (void)a; (void)n; NOTE(self, _cmd); }
static void cenc_nop_p_q_q(id self, SEL _cmd, const id *a, uint64_t n, uint64_t q) { (void)a; (void)n; (void)q; NOTE(self, _cmd); }

static void
cenc_endEncoding(id self, SEL _cmd)
{
	NOTE(self, _cmd);
	struct om_cenc *e = ST(self, K_CENC);
	if (e) {
		e->ended = 1;
	}
}

static void
cenc_dealloc(id self, SEL _cmd)
{
	(void)_cmd;
	struct om_cenc *e = ST(self, K_CENC);
	if (e) {
		if (!e->ended) {
			om_log("compute encoder released without endEncoding", NULL);
		}
		for (int i = 0; i < 31; i++) {
			set_obj(&e->buf[i].obj, NULL);
			set_obj(&e->tex[i], NULL);
		}
		for (int i = 0; i < 16; i++) {
			set_obj(&e->samp[i], NULL);
		}
		set_obj(&e->pipe, NULL);
		set_obj(&e->cb, NULL);
		set_obj(&e->label, NULL);
		om_arena_put(e->arena);
		free(e->dw);
		free(e->rel);
		free(e);
	}
	super_dealloc(self);
}

/* ------------------------------------------------------------ registration */

#define SZ "{MTLSize=QQQ}"
#define RANGE "{_NSRange=QQ}"
#define REGION "{MTLRegion={MTLOrigin=QQQ}{MTLSize=QQQ}}"

int
om_compute_init(Class dev)
{
	int ok = 1;
	ok &= om_add(dev, "newComputePipelineStateWithFunction:error:", (void *)dev_newCPSFunction, "@32@0:8@16^@24");
	ok &= om_add(dev, "newComputePipelineStateWithFunction:options:reflection:error:",
	    (void *)dev_newCPSFunctionOptions, "@48@0:8@16Q24^@32^@40");
	ok &= om_add(dev, "newComputePipelineStateWithDescriptor:options:reflection:error:",
	    (void *)dev_newCPSDescriptor, "@48@0:8@16Q24^@32^@40");
	ok &= om_add(dev, "newComputePipelineStateWithFunction:completionHandler:", (void *)dev_newCPSFunctionHandler,
	    "v32@0:8@16@?24");
	ok &= om_add(dev, "newComputePipelineStateWithFunction:options:completionHandler:",
	    (void *)dev_newCPSFunctionOptionsHandler, "v40@0:8@16Q24@?32");
	ok &= om_add(dev, "newComputePipelineStateWithDescriptor:options:completionHandler:",
	    (void *)dev_newCPSDescriptorHandler, "v40@0:8@16Q24@?32");
	ok &= om_add(dev, "maxThreadgroupMemoryLength", (void *)dev_maxThreadgroupMemoryLength, "Q16@0:8");

	Class c = g_cls[K_CB];
	ok &= om_add(c, "computeCommandEncoder", (void *)cb_computeCommandEncoder, "@16@0:8");
	ok &= om_add(c, "computeCommandEncoderWithDispatchType:", (void *)cb_computeCommandEncoderWithDispatchType,
	    "@24@0:8Q16");
	ok &= om_add(c, "computeCommandEncoderWithDescriptor:", (void *)cb_computeCommandEncoderWithDescriptor,
	    "@24@0:8@16");

	c = g_cls[K_CPIPE];
	ok &= om_add(c, "maxTotalThreadsPerThreadgroup", (void *)cpipe_maxTotal, "Q16@0:8");
	ok &= om_add(c, "threadExecutionWidth", (void *)cpipe_width, "Q16@0:8");
	ok &= om_add(c, "staticThreadgroupMemoryLength", (void *)cpipe_staticTG, "Q16@0:8");
	ok &= om_add(c, "supportIndirectCommandBuffers", (void *)cpipe_no, "B16@0:8");
	ok &= om_add(c, "imageblockMemoryLengthForDimensions:", (void *)cpipe_imageblockLength, "Q40@0:8" SZ "16");
	ok &= om_add(c, "dealloc", (void *)cpipe_dealloc, "v16@0:8");
	om_adopt(c, "MTLComputePipelineState");

	c = g_cls[K_CENC];
	ok &= om_add(c, "dispatchType", (void *)cenc_dispatchType, "Q16@0:8");
	ok &= om_add(c, "setComputePipelineState:", (void *)cenc_setPipeline, "v24@0:8@16");
	ok &= om_add(c, "setBuffer:offset:atIndex:", (void *)cenc_setBuffer, "v40@0:8@16Q24Q32");
	ok &= om_add(c, "setBufferOffset:atIndex:", (void *)cenc_setBufferOffset, "v32@0:8Q16Q24");
	ok &= om_add(c, "setBuffers:offsets:withRange:", (void *)cenc_setBuffers, "v48@0:8r^@16r^Q24" RANGE "32");
	ok &= om_add(c, "setBytes:length:atIndex:", (void *)cenc_setBytes, "v40@0:8r^v16Q24Q32");
	ok &= om_add(c, "setTexture:atIndex:", (void *)cenc_setTexture, "v32@0:8@16Q24");
	ok &= om_add(c, "setTextures:withRange:", (void *)cenc_setTextures, "v40@0:8r^@16" RANGE "24");
	ok &= om_add(c, "setSamplerState:atIndex:", (void *)cenc_setSampler, "v32@0:8@16Q24");
	ok &= om_add(c, "setSamplerState:lodMinClamp:lodMaxClamp:atIndex:", (void *)cenc_setSamplerClamp,
	    "v40@0:8@16f24f28Q32");
	ok &= om_add(c, "setSamplerStates:withRange:", (void *)cenc_setSamplers, "v40@0:8r^@16" RANGE "24");
	ok &= om_add(c, "setThreadgroupMemoryLength:atIndex:", (void *)cenc_setThreadgroupMemoryLength,
	    "v32@0:8Q16Q24");
	ok &= om_add(c, "dispatchThreadgroups:threadsPerThreadgroup:", (void *)cenc_dispatchThreadgroups,
	    "v64@0:8" SZ "16" SZ "40");
	ok &= om_add(c, "dispatchThreads:threadsPerThreadgroup:", (void *)cenc_dispatchThreads, "v64@0:8" SZ "16" SZ "40");
	ok &= om_add(c, "dispatchThreadgroupsWithIndirectBuffer:indirectBufferOffset:threadsPerThreadgroup:",
	    (void *)cenc_dispatchIndirect, "v56@0:8@16Q24" SZ "32");
	ok &= om_add(c, "setStageInRegion:", (void *)cenc_setStageInRegion, "v64@0:8" REGION "16");
	ok &= om_add(c, "setImageblockWidth:height:", (void *)cenc_setImageblock, "v32@0:8Q16Q24");
	/* ordering: every dispatch ends with a cache flush and a WFI, so these have nothing to add */
	ok &= om_add(c, "memoryBarrierWithScope:", (void *)cenc_nop_q, "v24@0:8Q16");
	ok &= om_add(c, "memoryBarrierWithResources:count:", (void *)cenc_nop_p_q, "v32@0:8r^@16Q24");
	ok &= om_add(c, "useResource:usage:", (void *)cenc_nop_id_q, "v32@0:8@16Q24");
	ok &= om_add(c, "useResources:count:usage:", (void *)cenc_nop_p_q_q, "v40@0:8r^@16Q24Q32");
	ok &= om_add(c, "useHeap:", (void *)cenc_nop_id, "v24@0:8@16");
	ok &= om_add(c, "updateFence:", (void *)cenc_nop_id, "v24@0:8@16");
	ok &= om_add(c, "waitForFence:", (void *)cenc_nop_id, "v24@0:8@16");
	ok &= om_add(c, "pushDebugGroup:", (void *)cenc_nop_id, "v24@0:8@16");
	ok &= om_add(c, "insertDebugSignpost:", (void *)cenc_nop_id, "v24@0:8@16");
	ok &= om_add(c, "popDebugGroup", (void *)cenc_nop, "v16@0:8");
	ok &= om_add(c, "endEncoding", (void *)cenc_endEncoding, "v16@0:8");
	ok &= om_add(c, "dealloc", (void *)cenc_dealloc, "v16@0:8");
	om_adopt(c, "MTLComputeCommandEncoder");
	return ok;
}
