/*
 * Host program for m8-check.py: the PM4 stream OceanMetal's M8 path emits
 * for mtl-probe's M8 test (mtl-probe-m8.c, scene data m8-scene.h), built
 * the way library.c / render.c do it for those Metal calls:
 *   - the pipelinelib metallib is cut out of default.pipelinelib/functions
 *     (LPPM) as the probe does, its function list parsed by m8core.c, the
 *     function found by name and bound to the cache entry by HASH
 *     (osc_find(hash, digest 0)) as -newFunctionWithName: does;
 *   - the pipeline from the descriptor values the probe sets plus Metal's
 *     defaults for the rest (om_m8_pipeline_init, the driver's compat
 *     flags, or none with "mesa");
 *   - the draw state as render.c's m8_draw fills it (viewport from
 *     setViewport:, winding/cull from the probe, default sampler descriptor,
 *     bound buffers with GPU addresses) and om_m8_emit.
 * Buffer ids follow gen-pipe.py's regions (0 RT, 1 VS, 2 FS, 3 SCRATCH,
 * 4 VBUF, 5 TEX; 6 = the set*Bytes arena, which must not appear).
 *
 *   m8-host CACHE PIPELINELIB_FUNCTIONS grad|tex [mesa|driver]
 * prints "entry <vs> <fs>", then "dw %08x" and "reloc idx bo hi off orv" lines.
 *
 *   m8-host CACHE PIPELINELIB_FUNCTIONS pass
 * checks render.c's multi-draw path (om_m8_emit_ex: prebaked program, draws
 * that continue the render pass) against om_m8_emit's one-draw streams, for
 * the pairs grad+grad (same pipeline: no program packets), grad+tex,
 * tex+grad, grad+fetch and fetch+fetch ("fetch": grad with its FS entry
 * flagged OSC_F_FB_FETCH: the continued draw gets the fb read barrier and the
 * texture cache invalidate), with the driver's compat flags: the prebaked first draw must be
 * om_m8_emit's stream (dwords and relocations), the pass the first draw up to
 * its draw packet (marker 7), then the second draw's stream from its state
 * (after marker 3), the program packets left out for the same pipeline.
 * Prints one line per pair and "pass: ok" or "pass: FAILED".
 *
 *   m8-host CACHE PIPELINELIB_FUNCTIONS bench [N]
 * times N draws of the tex pipeline (blending on: an image layer) into one
 * render pass both ways (om_m8_emit per draw as before; om_m8_emit_ex with
 * the prebaked program, continuing the pass, same pipeline), host CPU.
 * SPDX-License-Identifier: MIT
 */
#define _POSIX_C_SOURCE 200809L
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#define DRAW_RELOCS_BENCH 1024

#include "m8core.h"
#include "m8-scene.h"

enum { B_RT, B_VS, B_FS, B_SCRATCH, B_VBUF, B_TEX, B_ARENA };

static struct oa5_addr
A(uint32_t bo, uint64_t off)
{
	struct oa5_addr a = { bo, 0, off };
	return a;
}

static void *
slurp(const char *path, size_t *len)
{
	FILE *f = fopen(path, "rb");
	if (!f) {
		return NULL;
	}
	fseek(f, 0, SEEK_END);
	*len = (size_t)ftell(f);
	fseek(f, 0, SEEK_SET);
	void *p = aligned_alloc(64, (*len + 63) & ~(size_t)63);
	if (fread(p, 1, *len, f) != *len) {
		return NULL;
	}
	fclose(f);
	return p;
}

static uint64_t
rd64(const uint8_t *p)
{
	uint64_t v = 0;
	for (int i = 7; i >= 0; i--) {
		v = v << 8 | p[i];
	}
	return v;
}

/* as mtl-probe-m8.c lppm_lib */
static int
lppm_lib(const uint8_t *b, size_t n, unsigned index, const uint8_t **lib, size_t *size)
{
	if (n < 0x30 || memcmp(b, "LPPM", 4) != 0) {
		return 0;
	}
	uint64_t o = rd64(b + 0x20);
	for (unsigned i = 0;; i++) {
		if (o + 0x58 > n || memcmp(b + o, "MTLB", 4) != 0) {
			return 0;
		}
		uint64_t sz = rd64(b + o + 0x10);
		if (sz < 0x58 || sz > n - o) {
			return 0;
		}
		if (i == index) {
			*lib = b + o;
			*size = (size_t)sz;
			return 1;
		}
		o += sz;
	}
}

/* as library.c: newLibraryWithData: + newFunctionWithName: (no constants) */
static const struct osc_entry *
function(const struct osc_file *f, const uint8_t *pl, size_t pln, unsigned index, const char *name)
{
	const uint8_t *lb;
	size_t ln;
	struct om_mlib m;
	struct om_mlib_fn fn;
	if (!lppm_lib(pl, pln, index, &lb, &ln) || om_mlib_open(&m, lb, ln) != 0) {
		fprintf(stderr, "pipelinelib %u: not found / not a metallib\n", index);
		return NULL;
	}
	int r;
	while ((r = om_mlib_next(&m, &fn)) == 1) {
		if (strcmp(fn.name, name) == 0) {
			if (fn.hash == NULL) {
				return NULL;
			}
			return osc_find(f, fn.hash, osc_fc_digest(NULL, 0));
		}
	}
	fprintf(stderr, "pipelinelib %u: no function %s (%d)\n", index, name, r);
	return NULL;
}

#include "ocean_a5xx_regs.h"

struct scene {
	struct oa5_pipeline p;
	struct oa5_framebuffer fb;
	struct oa5_draw_state ds;
	struct oa5_draw d;
	struct oa5_texture t16;
	struct oa5_sampler smp;
	const struct osc_entry *vs, *fs;
};

/* the probe's M8 test (grad or tex) as render.c builds it; 0 or -1 */
static int
build(struct scene *S, const struct osc_file *f, const uint8_t *pl, size_t pln, int tex, uint32_t compat, int blend)
{
	memset(S, 0, sizeof(*S));
	S->vs = function(f, pl, pln, tex ? M8_TEX_VS_LIB : M8_GRAD_VS_LIB, M8_VS_NAME);
	S->fs = function(f, pl, pln, tex ? M8_TEX_FS_LIB : M8_GRAD_FS_LIB, M8_FS_NAME);
	if (!S->vs || !S->fs) {
		fprintf(stderr, "functions not bound to cache entries\n");
		return -1;
	}

	/* MTLRenderPipelineDescriptor: attachment 0 RGBA8Unorm, Metal defaults
	 * (blending off, One/Zero, Add, write mask All); vertex descriptor */
	struct om_m8_color color[8];
	memset(color, 0, sizeof(color));
	for (int i = 0; i < 8; i++) {
		color[i].blend.src_rgb = color[i].blend.src_alpha = 1;
		color[i].blend.write_mask = 0xf;
	}
	color[0].pixel_format = 70;
	if (blend) {            /* premultiplied source-over, as CoreAnimation's layers */
		color[0].blend.enable = 1;
		color[0].blend.dst_rgb = color[0].blend.dst_alpha = 5;  /* OneMinusSourceAlpha */
	}
	struct oa5_vertex_attr attr[31];
	struct oa5_vertex_layout layout[31];
	memset(attr, 0, sizeof(attr));
	for (int i = 0; i < 31; i++) {
		layout[i] = (struct oa5_vertex_layout){ 0, 1, 1 };     /* Metal's defaults */
	}
	attr[0] = (struct oa5_vertex_attr){ 31, 0, 0 };
	if (tex) {
		attr[1] = (struct oa5_vertex_attr){ 29, 16, 0 };
	}
	attr[3] = (struct oa5_vertex_attr){ 9, tex ? 24 : 16, 0 };
	layout[0].stride = tex ? sizeof(struct m8_vtx_tex) : sizeof(struct m8_vtx_grad);
	char msg[192];
	if (om_m8_pipeline_init(&S->p, f, S->vs, S->fs, 8, color, attr, layout, 0, compat, msg, sizeof(msg)) != 0) {
		fprintf(stderr, "pipeline: %s\n", msg);
		return -1;
	}
	S->p.vs.code = A(B_VS, tex ? 0x1000 : 0);
	S->p.fs.code = A(B_FS, tex ? 0x1000 : 0);
	if (S->p.nr_cbufs > 1) {
		S->p.nr_cbufs = 1;
	}

	/* the pass: 64x64 RGBA8Unorm (pitch 64 px aligned) */
	struct oa5_framebuffer *fb = &S->fb;
	fb->width = M8_W;
	fb->height = M8_H;
	fb->nr_cbufs = 1;
	fb->cbuf[0] = (struct oa5_surface){ 70, M8_W, M8_H, 256, 256 * M8_H, A(B_RT, 0), 0 };

	/* encoder state */
	struct oa5_draw_state *ds = &S->ds;
	oa5_viewport_from_metal(ds, 0, 0, M8_W, M8_H, M8_VP_ZNEAR, M8_VP_ZFAR);
	ds->cull_mode = 0;
	ds->front_cw = 0;        /* setFrontFacingWinding: CounterClockwise */
	for (int i = 0; i < 31; i++) {
		ds->vs.buffers[i].gpu = ds->fs.buffers[i].gpu = ds->vertex_buffers[i].gpu = A(OA5_NO_BO, 0);
	}
	uint32_t vsize = tex ? sizeof(m8_tex_vtx) : sizeof(m8_grad_vtx);
	ds->vs.buffers[0] = (struct oa5_buffer){ A(B_VBUF, 0), tex ? (const void *)m8_tex_vtx : (const void *)m8_grad_vtx,
		vsize };
	ds->vs.buffers[2] = (struct oa5_buffer){ A(B_ARENA, 0x100), m8_mvp, sizeof(m8_mvp) };
	if (tex) {
		ds->vs.buffers[3] = (struct oa5_buffer){ A(B_ARENA, 0x200), m8_texmat, sizeof(m8_texmat) };
		ds->fs.buffers[2] = (struct oa5_buffer){ A(B_ARENA, 0x300), m8_lodbias, sizeof(m8_lodbias) };
		uint32_t pitch = ((M8_TEX_W + 63) & ~63u) * 4;       /* objects.c's texture layout */
		S->t16 = (struct oa5_texture){ 70, 2, M8_TEX_W, M8_TEX_H, 1, 1, pitch, om_m8_layer_size(pitch, M8_TEX_H), 0,
			A(B_TEX, 0), 0 };
		ds->fs.textures[3] = &S->t16;
		/* [[MTLSamplerDescriptor alloc] init] */
		om_m8_sampler_init(&S->smp, 0, 0, 0, 0, 0, 0, 1, 0, 1, 0, 0.0f, 3.40282347e38f);
		ds->fs.samplers[0] = &S->smp;
	}
	for (int i = 0; i < 31; i++) {
		ds->vertex_buffers[i] = ds->vs.buffers[i];
	}
	S->d.primitive = 3;
	S->d.vertex_count = 3;
	S->d.instance_count = 1;
	S->d.index_buffer.bo = OA5_NO_BO;
	return 0;
}

#define MAXDW (24u << 10)
static uint32_t g_dw[7][MAXDW];
static struct oa5_reloc g_rel[7][4096];

struct stream {
	uint32_t *dw;
	struct oa5_reloc *rel;
	uint32_t n, nrel;
};

/* as ocean_a5xx_emit.c */
static uint32_t
parity(uint32_t v)
{
	v ^= v >> 16;
	v ^= v >> 8;
	v ^= v >> 4;
	return (0x9669u >> (v & 0xf)) & 1u;
}

/* the index just past marker K's value dword (CP_SCRATCH_REG(6) = K), from FROM; 0 if none */
static uint32_t
after_mark(const struct stream *s, uint32_t k, uint32_t from)
{
	uint32_t reg = REG5_CP_SCRATCH_REG(6) & 0x3ffff;
	uint32_t h = 0x40000000u | 1u | parity(1) << 7 | reg << 8 | parity(reg) << 27;    /* pkt4(reg, 1) */
	for (uint32_t i = from; i + 1 < s->n; i++) {
		if (s->dw[i] == h && s->dw[i + 1] == k) {
			return i + 2;
		}
	}
	return 0;
}

/* the first pkt4 to REG at or after FROM, before TO; TO if none */
static uint32_t
find_pkt4(const struct stream *s, uint32_t reg, uint32_t from, uint32_t to)
{
	for (uint32_t i = from; i < to;) {
		uint32_t h = s->dw[i];
		if (h >> 28 == 4) {
			if (((h >> 8) & 0x3ffff) == reg) {
				return i;
			}
			i += 1 + (h & 0x7f);
		} else if (h >> 28 == 7) {
			i += 1 + (h & 0x3fff);
		} else {
			return to;
		}
	}
	return to;
}

/* append S[from, to) to E (relocations re-based) */
static void
splice(struct stream *e, const struct stream *s, uint32_t from, uint32_t to)
{
	for (uint32_t i = 0; i < s->nrel; i++) {
		if (s->rel[i].idx >= from && s->rel[i].idx < to) {
			e->rel[e->nrel] = s->rel[i];
			e->rel[e->nrel++].idx = s->rel[i].idx - from + e->n;
		}
	}
	memcpy(e->dw + e->n, s->dw + from, (to - from) * 4u);
	e->n += to - from;
}

static int
same_stream(const struct stream *a, const struct stream *b)
{
	if (a->n != b->n || a->nrel != b->nrel || memcmp(a->dw, b->dw, a->n * 4u)) {
		return 0;
	}
	for (uint32_t i = 0; i < a->nrel; i++) {
		const struct oa5_reloc *x = &a->rel[i], *y = &b->rel[i];
		if (x->idx != y->idx || x->bo != y->bo || x->hi != y->hi || x->orv != y->orv || x->offset != y->offset) {
			return 0;
		}
	}
	return 1;
}

static int
emit_one(struct stream *s, struct scene *S, int slot)
{
	struct oa5_ring r;
	oa5_ring_init(&r, g_dw[slot], MAXDW, g_rel[slot], 4096);
	r.markers = true;
	if (om_m8_emit(&r, &S->fb, &S->p, &S->ds, &S->d, A(B_SCRATCH, 0)) != 0) {
		fprintf(stderr, "emit: %s\n", r.msg);
		return -1;
	}
	*s = (struct stream){ g_dw[slot], g_rel[slot], r.n, r.nrelocs };
	return 0;
}

/*
 * om_fbw_need / om_fbw_note (render.c, OCEANMETAL_FB_OVERLAP) against a brute-force model: a
 * per-pixel "written since the last colour flush" map of a small target. Random passes of draws
 * (random rectangles, some reading the render target, some passes cut by a non-continued draw):
 * a reading draw must get the barrier whenever a pixel of its rectangle was written since the
 * last flush (never a missed overlap); it may get one otherwise only after the list overflowed
 * into a bounding box. Then CoreAnimation's shape (a full-screen layer, a grid of scissored
 * reading cells, the grid again shifted by half a cell): 2 barriers, the rest left out.
 */
#define FBW_W 64
#define FBW_H 48
static int
fbw_check(void)
{
	static uint8_t dirty[FBW_H][FBW_W];
	struct om_fbw w = { 0 };
	uint64_t seed = 0x9e3779b97f4a7c15ull, reads = 0, need = 0, extra = 0, missed = 0;
	for (int it = 0; it < 200000; it++) {
		seed = seed * 6364136223846793005ull + 1442695040888963407ull;
		uint32_t x = (uint32_t)(seed >> 33) % FBW_W, y = (uint32_t)(seed >> 40) % FBW_H;
		uint32_t rw = 1 + (uint32_t)(seed >> 20) % (it % 7 == 0 ? FBW_W : 12);
		uint32_t rh = 1 + (uint32_t)(seed >> 26) % (it % 5 == 0 ? FBW_H : 10);
		uint32_t rect[4] = { x, y, x + rw > FBW_W ? FBW_W : x + rw, y + rh > FBW_H ? FBW_H : y + rh };
		if ((seed >> 60) == 0) {
			rect[2] = rect[0];      /* an empty rectangle (scissor 0 wide): writes nothing */
		}
		int cont = it != 0 && (seed >> 12) % 23 != 0, fetch = (seed >> 8) % 3 == 0;
		int bar = om_fbw_need(&w, fetch, cont, 1, rect);
		int hit = 0;
		for (uint32_t j = rect[1]; j < rect[3]; j++) {
			for (uint32_t i = rect[0]; i < rect[2]; i++) {
				hit |= dirty[j][i];
			}
		}
		if (fetch && cont) {
			reads++;
			need += hit;
			missed += hit && !bar;
			extra += bar && !hit;
		}
		if (fetch && !cont && !bar) {
			missed++;       /* a pass's first draw keeps its barrier (after the prep: cheap) */
		}
		if (om_fbw_need(&w, fetch, cont, 0, rect) != fetch) {
			missed++;       /* OCEANMETAL_FB_OVERLAP=0: every reading draw */
		}
		om_fbw_note(&w, cont, bar, rect);
		if (!cont || bar) {
			memset(dirty, 0, sizeof(dirty));
		}
		for (uint32_t j = rect[1]; j < rect[3]; j++) {
			for (uint32_t i = rect[0]; i < rect[2]; i++) {
				dirty[j][i] = 1;
			}
		}
	}
	/* CoreAnimation's shape: wallpaper, then 40 reading cells 128x128 in a 5x8 grid, then the grid
	 * shifted by (64, 64), every cell scissored to itself */
	struct om_fbw g = { 0 };
	uint32_t full[4] = { 0, 0, 720, 1520 }, bars = 0, left = 0;
	om_fbw_note(&g, 0, 0, full);
	for (int layer = 0; layer < 2; layer++) {
		for (uint32_t k = 0; k < 40; k++) {
			uint32_t x0 = 16 + (k % 5) * 136 + (uint32_t)layer * 64, y0 = 16 + (k / 5) * 148 + (uint32_t)layer * 64;
			uint32_t r[4] = { x0, y0, x0 + 128, y0 + 128 };
			int b = om_fbw_need(&g, 1, 1, 1, r);
			om_fbw_note(&g, 1, b, r);
			bars += (uint32_t)b;
			left += (uint32_t)!b;
		}
	}
	int ok = missed == 0 && bars == 2 && left == 78;
	printf("pass fbw: %llu continued reading draws, %llu overlapped an unflushed rectangle (all got the barrier: "
	       "%s), %llu more after list overflow; CoreAnimation grid: %u barriers, %u left out of 80: %s\n",
	    (unsigned long long)reads, (unsigned long long)need, missed ? "NO" : "yes", (unsigned long long)extra, bars,
	    left, ok ? "ok" : "WRONG");
	return !ok;
}

static int
pass_check(const struct osc_file *f, const uint8_t *pl, size_t pln)
{
	static struct scene sc[4];
	static struct oa5_prebaked pb[4];
	static struct osc_entry fetch_fs[2];
	char msg[192];
	for (int t = 0; t < 4; t++) {
		if (build(&sc[t], f, pl, pln, t == 1, OA5_COMPAT_VARMASK_WITH_POS, 0) != 0) {
			return 1;
		}
		/* 2: grad with an FS that reads the render target ([[color(0)]] read through the texture
		 * table, as every CoreAnimation shader that reads it: isam.s2en of slot 30); 3: one that
		 * declares [[color(0)]] but never reads it (plain t# only, as the specialised image layer
		 * TimgA2Xhf_Isrc): no barrier (oa5_fs_reads_fb) */
		if (t >= 2) {
			struct osc_entry *ff = &fetch_fs[t - 2];
			*ff = *sc[t].fs;
			ff->flags |= OSC_F_FB_FETCH | (t == 2 ? OSC_F_USES_INDIRECT_TEX : 0u);
			ff->tex_mask &= (1u << 16) - 1u;
			sc[t].fs = sc[t].p.fs.e = ff;
			sc[t].p.fs.code = A(B_FS, 0x2000);
			static uint8_t table[4096];
			uint32_t n = oa5_tex_table_size(&sc[t].p.fs);  /* the fb read goes through the texture table */
			sc[t].ds.fs.tex_table = (struct oa5_mem){ table, A(B_ARENA, 0x1000), n < sizeof(table) ? n : 0 };
		}
		if (oa5_prebake(&sc[t].p, &pb[t], NULL, NULL, msg, sizeof(msg)) != 0) {
			fprintf(stderr, "pass: %s\n", msg);
			return 1;
		}
	}
	/* what a continued draw with framebuffer fetch adds after the barrier */
	uint32_t inval_dw[32];
	struct oa5_ring ir;
	oa5_ring_init(&ir, inval_dw, 32, NULL, 0);
	oa5_emit_tex_invalidate(&ir);
	struct stream inval = { inval_dw, NULL, ir.n, 0 };
	uint32_t bar_dw[32];
	oa5_ring_init(&ir, bar_dw, 32, NULL, 0);
	oa5_emit_fb_read_barrier(&ir, A(B_SCRATCH, 0));
	uint32_t nbar = ir.n;
	static const int pairs[8][2] = { { 0, 0 }, { 0, 1 }, { 1, 0 }, { 0, 2 }, { 2, 2 }, { 0, 3 }, { 3, 3 }, { 3, 2 } };
	static const char *const nm[4] = { "grad", "tex", "fetch", "unread" };
	if (!oa5_fs_reads_fb(sc[2].fs) || oa5_fs_reads_fb(sc[3].fs) || oa5_fs_reads_fb(sc[0].fs)) {
		fprintf(stderr, "pass: oa5_fs_reads_fb WRONG for fetch / unread / grad\n");
		return 1;
	}
	uint32_t fini = om_m8_fini_dwords(1);
	int bad = 0;
	for (int k = 0; k < 8; k++) {
		int a = pairs[k][0], b = pairs[k][1], same = a == b;
		struct stream fa, fb_, c, e = { g_dw[3], g_rel[3], 0, 0 };
		if (emit_one(&fa, &sc[a], 0) || emit_one(&fb_, &sc[b], 1)) {
			return 1;
		}
		/* render.c's way: prebaked first draw; its fini taken off; the second continues the pass */
		struct oa5_ring r;
		oa5_ring_init(&r, g_dw[2], MAXDW, g_rel[2], 4096);
		r.markers = true;
		if (om_m8_emit_ex(&r, &sc[a].fb, &sc[a].p, &pb[a], 0, 0, &sc[a].ds, &sc[a].d, A(B_SCRATCH, 0)) != 0) {
			fprintf(stderr, "emit_ex: %s\n", r.msg);
			return 1;
		}
		struct stream first = { g_dw[2], g_rel[2], r.n, r.nrelocs };
		int first_ok = same_stream(&first, &fa);
		r.n -= fini;
		while (r.nrelocs && r.relocs[r.nrelocs - 1].idx >= r.n) {
			r.nrelocs--;
		}
		if (om_m8_emit_ex(&r, &sc[b].fb, &sc[b].p, &pb[b], 1, same, &sc[b].ds, &sc[b].d, A(B_SCRATCH, 0)) != 0) {
			fprintf(stderr, "emit_ex: %s\n", r.msg);
			return 1;
		}
		c = (struct stream){ g_dw[2], g_rel[2], r.n, r.nrelocs };
		/* expected: draw A up to its draw packet, draw B from its state; same pipeline: B's program left out */
		uint32_t a7 = after_mark(&fa, 7, 0), b3 = after_mark(&fb_, 3, 0), b4 = after_mark(&fb_, 4, b3);
		uint32_t prog = find_pkt4(&fb_, REG5_HLSQ_VS_CONFIG & 0x3ffff, b3, b4);
		int fetch = oa5_fs_reads_fb(sc[b].fs);
		/* the one-draw streams: the barrier right after the sysmem prep (marker 3) exactly when the
		 * FS reads the render target */
		uint32_t a3 = after_mark(&fa, 3, 0);
		int bar_a = a3 && fa.n >= a3 + nbar && !memcmp(fa.dw + a3, bar_dw, nbar * 4u);
		int bar_b = b3 && fb_.n >= b3 + nbar && !memcmp(fb_.dw + b3, bar_dw, nbar * 4u);
		if (bar_a != oa5_fs_reads_fb(sc[a].fs) || bar_b != fetch) {
			fprintf(stderr, "pass %s+%s: fb read barrier %s\n", nm[a], nm[b],
			    bar_a || bar_b ? "emitted for an FS that never reads the render target" : "missing");
			return 1;
		}
		if (!a7 || !b3 || !b4 || prog >= b4) {
			fprintf(stderr, "pass: markers / program / fb read barrier not found\n");
			return 1;
		}
		splice(&e, &fa, 0, a7);
		if (fetch) {    /* barrier, then the texture cache invalidate the restore did */
			splice(&e, &fb_, b3, b3 + nbar);
			splice(&e, &inval, 0, inval.n);
			b3 += nbar;
		}
		if (same) {
			splice(&e, &fb_, b3, prog);
			splice(&e, &fb_, b4 - 2, fb_.n);       /* marker 4 itself stays */
		} else {
			splice(&e, &fb_, b3, fb_.n);
		}
		int ok = first_ok && same_stream(&c, &e) && fa.n - a7 == fini;
		/* OCEANMETAL_FB_OVERLAP: a continued reading draw that overlaps nothing unflushed
		 * (om_fbw_need 0) is the same continued draw without the barrier and the invalidate, i.e.
		 * what an FS that never reads the render target gets */
		if (fetch) {
			struct oa5_ring rn;
			oa5_ring_init(&rn, g_dw[4], MAXDW, g_rel[4], 4096);
			rn.markers = true;
			int nb_ok = om_m8_emit_fb(&rn, &sc[a].fb, &sc[a].p, &pb[a], 0, 0, oa5_fs_reads_fb(sc[a].fs), &sc[a].ds,
			                &sc[a].d, A(B_SCRATCH, 0)) == 0;
			rn.n -= fini;
			while (rn.nrelocs && rn.relocs[rn.nrelocs - 1].idx >= rn.n) {
				rn.nrelocs--;
			}
			nb_ok &= om_m8_emit_fb(&rn, &sc[b].fb, &sc[b].p, &pb[b], 1, same, 0, &sc[b].ds, &sc[b].d,
			             A(B_SCRATCH, 0)) == 0;
			struct stream cn = { g_dw[4], g_rel[4], rn.n, rn.nrelocs }, en = { g_dw[5], g_rel[5], 0, 0 };
			splice(&en, &fa, 0, a7);
			if (same) {
				splice(&en, &fb_, b3, prog);   /* b3: past the one-draw stream's barrier */
				splice(&en, &fb_, b4 - 2, fb_.n);
			} else {
				splice(&en, &fb_, b3, fb_.n);
			}
			nb_ok &= same_stream(&cn, &en) && cn.n + nbar + inval.n == c.n;
			if (!nb_ok) {
				printf("pass %s+%s: continued draw without the barrier (no overlap) is not the barrier-free stream: WRONG\n",
				    nm[a], nm[b]);
			}
			ok &= nb_ok;
		}
		/* a GMEM recording's draw (om_m8_emit_body): B as it continues the pass, without the fini */
		{
			struct oa5_ring rx, rb;
			oa5_ring_init(&rx, g_dw[0], MAXDW, g_rel[0], 4096);
			oa5_ring_init(&rb, g_dw[1], MAXDW, g_rel[1], 4096);
			rx.markers = rb.markers = true;
			int body_ok = om_m8_emit_ex(&rx, &sc[b].fb, &sc[b].p, &pb[b], 1, same, &sc[b].ds, &sc[b].d,
			                  A(B_SCRATCH, 0)) == 0 &&
			              om_m8_emit_body(&rb, &sc[b].fb, &sc[b].p, &pb[b], same, &sc[b].ds, &sc[b].d,
			                  A(B_SCRATCH, 0)) == 0 &&
			              rx.n == rb.n + fini && rx.nrelocs >= rb.nrelocs && !memcmp(g_dw[0], g_dw[1], rb.n * 4u);
			/* the same viewport as the draw before (vp_cached): only the WFI (1), the viewport (7)
			 * and the viewport scissor (3) left out */
			static struct oa5_draw_state dsc;
			dsc = sc[b].ds;
			dsc.vp_cached = true;
			struct oa5_ring rc;
			oa5_ring_init(&rc, g_dw[0], MAXDW, g_rel[0], 4096);
			rc.markers = true;
			body_ok &= om_m8_emit_body(&rc, &sc[b].fb, &sc[b].p, &pb[b], same, &dsc, &sc[b].d, A(B_SCRATCH, 0)) == 0 &&
			           rc.n + 11 == rb.n;
			if (!body_ok) {
				printf("pass %s+%s: GMEM recording (om_m8_emit_body) is not the continued draw without its fini: WRONG\n",
				    nm[a], nm[b]);
			}
			ok &= body_ok;
		}
		/* render.c OCEANMETAL_VP_CACHE: the continued draw in memory with the previous draw's viewport
		 * (vp_cached) is the continued stream C with exactly one 11-dword block left out: the WFI, the
		 * viewport (pkt4 GRAS_CL_VPORT_XOFFSET_0, 6) and the viewport scissor (3); relocations the
		 * same, shifted past it */
		{
			static struct oa5_draw_state dsv;
			dsv = sc[b].ds;
			dsv.vp_cached = true;
			struct oa5_ring rv;
			oa5_ring_init(&rv, g_dw[6], MAXDW, g_rel[6], 4096);
			rv.markers = true;
			int vp_ok = om_m8_emit_ex(&rv, &sc[a].fb, &sc[a].p, &pb[a], 0, 0, &sc[a].ds, &sc[a].d, A(B_SCRATCH, 0)) == 0;
			rv.n -= fini;
			while (rv.nrelocs && rv.relocs[rv.nrelocs - 1].idx >= rv.n) {
				rv.nrelocs--;
			}
			vp_ok &= om_m8_emit_ex(&rv, &sc[b].fb, &sc[b].p, &pb[b], 1, same, &dsv, &sc[b].d, A(B_SCRATCH, 0)) == 0;
			uint32_t at = 0;
			while (vp_ok && at < rv.n && rv.dw[at] == c.dw[at]) {
				at++;
			}
			vp_ok &= rv.n + 11 == c.n && rv.nrelocs == c.nrel && at < rv.n &&
			         find_pkt4(&c, REG5_GRAS_CL_VPORT_XOFFSET_0 & 0x3ffff, at, at + 2) == at + 1 &&
			         (c.dw[at + 1] & 0x7f) == 6 && !memcmp(rv.dw + at, c.dw + at + 11, (rv.n - at) * 4u);
			for (uint32_t i = 0; vp_ok && i < rv.nrelocs; i++) {
				const struct oa5_reloc *x = &rv.relocs[i], *y = &c.rel[i];
				vp_ok &= x->idx + (x->idx >= at ? 11u : 0u) == y->idx && x->bo == y->bo && x->hi == y->hi &&
				         x->orv == y->orv && x->offset == y->offset;
			}
			if (!vp_ok) {
				printf("pass %s+%s: continued draw with the same viewport (OCEANMETAL_VP_CACHE) is not the continued "
				       "draw without the WFI and the viewport registers: WRONG\n", nm[a], nm[b]);
			}
			ok &= vp_ok;
		}
		bad |= !ok;
		printf("pass %s+%s: prebaked first draw %s (%u dwords / %u relocs); pass %u dwords / %u relocs against "
		       "two draws %u + %u (%s): %s\n", nm[a], nm[b], first_ok ? "identical" : "DIFFERENT", fa.n, fa.nrel, c.n,
		       c.nrel, fa.n, fb_.n, same ? "no restore, prep or program in the second" : "no restore or prep in the second",
		       ok ? (fetch ? "ok (fb read barrier + texture cache invalidate; neither when nothing overlaps)" : "ok") : "WRONG");
	}
	bad |= fbw_check();
	printf(bad ? "pass: FAILED\n" : "pass: ok\n");
	return bad;
}

static double
now_us(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}

static int
bench(const struct osc_file *f, const uint8_t *pl, size_t pln, unsigned n)
{
	static struct scene S;
	static struct oa5_prebaked pb;
	char msg[192];
	if (build(&S, f, pl, pln, 1, OA5_COMPAT_VARMASK_WITH_POS, 1) != 0 ||
	    oa5_prebake(&S.p, &pb, NULL, NULL, msg, sizeof(msg)) != 0) {
		return 1;
	}
	static uint32_t big[1u << 20], ref[1u << 20], scr[24u << 10];
	static struct oa5_reloc rel[DRAW_RELOCS_BENCH];
	uint32_t fini = om_m8_fini_dwords(1), refn = 0;
	for (int mode = 0; mode < 3; mode++) {
		double best = 1e30;
		uint32_t total = 0;
		for (int rep = 0; rep < 50; rep++) {
			double t0 = now_us();
			uint32_t pos = 0;
			for (unsigned i = 0; i < n; i++) {
				struct oa5_ring r;
				if (mode == 0) {        /* before: a ring per draw (render.c's st->dw), appended */
					static uint32_t dw[24u << 10];
					oa5_ring_init(&r, dw, 24u << 10, rel, DRAW_RELOCS_BENCH);
					r.markers = true;
					if (om_m8_emit(&r, &S.fb, &S.p, &S.ds, &S.d, A(B_SCRATCH, 0)) != 0) {
						return 1;
					}
					memcpy(big + pos, dw, r.n * 4u);
					pos += r.n;
				} else if (mode == 1) { /* after: straight into the stream, no relocation table */
					oa5_ring_init(&r, big + pos, (1u << 20) - pos, NULL, 0);
					r.markers = true;
					if (i) {
						r.dw -= fini;
						r.cap += fini;
					}
					if (om_m8_emit_ex(&r, &S.fb, &S.p, &pb, i != 0, 1, &S.ds, &S.d, A(B_SCRATCH, 0)) != 0) {
						fprintf(stderr, "%s\n", r.msg);
						return 1;
					}
					pos = (uint32_t)(r.dw - big) + r.n;
				} else {                /* render.c OCEANMETAL_EMIT_SCRATCH: into cached scratch, one memcpy */
					uint32_t start = i ? pos - fini : pos;
					oa5_ring_init(&r, scr, 24u << 10, NULL, 0);
					r.markers = true;
					if (om_m8_emit_ex(&r, &S.fb, &S.p, &pb, i != 0, 1, &S.ds, &S.d, A(B_SCRATCH, 0)) != 0) {
						fprintf(stderr, "%s\n", r.msg);
						return 1;
					}
					memcpy(big + start, scr, r.n * 4u);
					pos = start + r.n;
				}
			}
			double t = now_us() - t0;
			if (t < best) {
				best = t;
			}
			total = pos;
		}
		if (mode == 1) {
			memcpy(ref, big, (size_t)total * 4u);
			refn = total;
		} else if (mode == 2 && (total != refn || memcmp(ref, big, (size_t)total * 4u) != 0)) {
			printf("bench: the scratch-and-copy stream differs from the direct one: FAILED\n");
			return 1;
		}
		printf("bench %s: %u draws: %u dwords (%u per draw), %.2f us per draw (host)\n",
		       mode == 2 ? "scratch + memcpy (OCEANMETAL_EMIT_SCRATCH; the same stream: checked)"
		       : mode ? "after (prebaked program, one pass)" : "before (full sequence per draw)", n, total, total / n,
		       best / n);
	}
	return 0;
}

int
main(int argc, char **argv)
{
	if (argc < 4) {
		fprintf(stderr, "usage: m8-host CACHE PIPELINELIB_FUNCTIONS grad|tex [mesa|driver] | pass | bench [N]\n");
		return 2;
	}
	size_t clen, pln;
	void *cbuf = slurp(argv[1], &clen);
	uint8_t *pl = slurp(argv[2], &pln);
	struct osc_file f;
	if (!cbuf || osc_open(&f, cbuf, clen) != 0 || !pl) {
		fprintf(stderr, "cannot read the cache or the pipelinelib\n");
		return 1;
	}
	if (!strcmp(argv[3], "pass")) {
		return pass_check(&f, pl, pln);
	}
	if (!strcmp(argv[3], "bench")) {
		unsigned n = argc > 4 ? (unsigned)atoi(argv[4]) : 50;
		return bench(&f, pl, pln, n < 1 ? 1 : n > 1000 ? 1000 : n);     /* 1000 x 739 dwords fit the stream */
	}
	int tex = !strcmp(argv[3], "tex");
	/* default: gen-pipe's M7 choices (TWO_QUADS + VARMASK_WITH_POS); "driver": what render.c
	 * emits by default (FS thread size from the cache entry); "mesa": OCEANMETAL_MESA_STATE=1 */
	uint32_t compat = OA5_COMPAT_FS_TWO_QUADS | OA5_COMPAT_VARMASK_WITH_POS;
	if (argc > 4 && !strcmp(argv[4], "mesa")) {
		compat = 0;
	} else if (argc > 4 && !strcmp(argv[4], "driver")) {
		compat = OA5_COMPAT_VARMASK_WITH_POS;
	}
	static struct scene S;
	if (build(&S, &f, pl, pln, tex, compat, 0) != 0) {
		return 1;
	}
	S.p.vs.code = A(B_VS, 0);
	S.p.fs.code = A(B_FS, 0);
	printf("entry %u %u\n", (unsigned)(S.vs - f.entries), (unsigned)(S.fs - f.entries));
	struct stream st;
	if (emit_one(&st, &S, 0) != 0) {
		return 1;
	}
	for (uint32_t i = 0; i < st.n; i++) {
		printf("dw %08x\n", st.dw[i]);
	}
	for (uint32_t i = 0; i < st.nrel; i++) {
		printf("reloc %u %u %u %llx %08x\n", st.rel[i].idx, st.rel[i].bo, st.rel[i].hi,
		       (unsigned long long)st.rel[i].offset, st.rel[i].orv);
	}
	return 0;
}
