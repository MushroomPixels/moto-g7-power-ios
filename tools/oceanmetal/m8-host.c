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
 *   m8-host CACHE PIPELINELIB_FUNCTIONS grad|tex [mesa]
 * prints "entry <vs> <fs>", then "dw %08x" and "reloc idx bo hi off orv" lines.
 * SPDX-License-Identifier: MIT
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

int
main(int argc, char **argv)
{
	if (argc < 4) {
		fprintf(stderr, "usage: m8-host CACHE PIPELINELIB_FUNCTIONS grad|tex [mesa]\n");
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
	int tex = !strcmp(argv[3], "tex");
	uint32_t compat = argc > 4 && !strcmp(argv[4], "mesa") ? 0 : OA5_COMPAT_FS_TWO_QUADS | OA5_COMPAT_VARMASK_WITH_POS;
	const struct osc_entry *vs = function(&f, pl, pln, tex ? M8_TEX_VS_LIB : M8_GRAD_VS_LIB, M8_VS_NAME);
	const struct osc_entry *fs = function(&f, pl, pln, tex ? M8_TEX_FS_LIB : M8_GRAD_FS_LIB, M8_FS_NAME);
	if (!vs || !fs) {
		fprintf(stderr, "functions not bound to cache entries\n");
		return 1;
	}
	printf("entry %u %u\n", (unsigned)(vs - f.entries), (unsigned)(fs - f.entries));

	/* MTLRenderPipelineDescriptor: attachment 0 RGBA8Unorm, Metal defaults
	 * (blending off, One/Zero, Add, write mask All); vertex descriptor */
	struct om_m8_color color[8];
	memset(color, 0, sizeof(color));
	for (int i = 0; i < 8; i++) {
		color[i].blend.src_rgb = color[i].blend.src_alpha = 1;
		color[i].blend.write_mask = 0xf;
	}
	color[0].pixel_format = 70;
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
	struct oa5_pipeline p;
	char msg[192];
	if (om_m8_pipeline_init(&p, &f, vs, fs, 8, color, attr, layout, 0, compat, msg, sizeof(msg)) != 0) {
		fprintf(stderr, "pipeline: %s\n", msg);
		return 1;
	}
	p.vs.code = A(B_VS, 0);
	p.fs.code = A(B_FS, 0);
	if (p.nr_cbufs > 1) {
		p.nr_cbufs = 1;
	}

	/* the pass: 64x64 RGBA8Unorm (pitch 64 px aligned) */
	struct oa5_framebuffer fb;
	memset(&fb, 0, sizeof(fb));
	fb.width = M8_W;
	fb.height = M8_H;
	fb.nr_cbufs = 1;
	fb.cbuf[0] = (struct oa5_surface){ 70, M8_W, M8_H, 256, 256 * M8_H, A(B_RT, 0) };

	/* encoder state */
	struct oa5_draw_state ds;
	memset(&ds, 0, sizeof(ds));
	oa5_viewport_from_metal(&ds, 0, 0, M8_W, M8_H, M8_VP_ZNEAR, M8_VP_ZFAR);
	ds.cull_mode = 0;
	ds.front_cw = 0;        /* setFrontFacingWinding: CounterClockwise */
	for (int i = 0; i < 31; i++) {
		ds.vs.buffers[i].gpu = ds.fs.buffers[i].gpu = ds.vertex_buffers[i].gpu = A(OA5_NO_BO, 0);
	}
	uint32_t vsize = tex ? sizeof(m8_tex_vtx) : sizeof(m8_grad_vtx);
	ds.vs.buffers[0] = (struct oa5_buffer){ A(B_VBUF, 0), tex ? (const void *)m8_tex_vtx : (const void *)m8_grad_vtx,
		vsize };
	ds.vs.buffers[2] = (struct oa5_buffer){ A(B_ARENA, 0x100), m8_mvp, sizeof(m8_mvp) };
	static struct oa5_texture t16;
	static struct oa5_sampler smp;
	if (tex) {
		ds.vs.buffers[3] = (struct oa5_buffer){ A(B_ARENA, 0x200), m8_texmat, sizeof(m8_texmat) };
		ds.fs.buffers[2] = (struct oa5_buffer){ A(B_ARENA, 0x300), m8_lodbias, sizeof(m8_lodbias) };
		uint32_t pitch = ((M8_TEX_W + 63) & ~63u) * 4;       /* objects.c's texture layout */
		t16 = (struct oa5_texture){ 70, 2, M8_TEX_W, M8_TEX_H, 1, 1, pitch, om_m8_layer_size(pitch, M8_TEX_H), 0,
			A(B_TEX, 0) };
		ds.fs.textures[3] = &t16;
		/* [[MTLSamplerDescriptor alloc] init] */
		om_m8_sampler_init(&smp, 0, 0, 0, 0, 0, 0, 1, 0, 1, 0, 0.0f, 3.40282347e38f);
		ds.fs.samplers[0] = &smp;
	}
	for (int i = 0; i < 31; i++) {
		ds.vertex_buffers[i] = ds.vs.buffers[i];
	}
	struct oa5_draw d;
	memset(&d, 0, sizeof(d));
	d.primitive = 3;
	d.vertex_count = 3;
	d.instance_count = 1;
	d.index_buffer.bo = OA5_NO_BO;

	static uint32_t dw[24 << 10];
	static struct oa5_reloc rel[1024];
	struct oa5_ring r;
	oa5_ring_init(&r, dw, 24 << 10, rel, 1024);
	r.markers = true;
	if (om_m8_emit(&r, &fb, &p, &ds, &d, A(B_SCRATCH, 0)) != 0) {
		fprintf(stderr, "emit: %s\n", r.msg);
		return 1;
	}
	for (uint32_t i = 0; i < r.n; i++) {
		printf("dw %08x\n", dw[i]);
	}
	for (uint32_t i = 0; i < r.nrelocs; i++) {
		printf("reloc %u %u %u %llx %08x\n", rel[i].idx, rel[i].bo, rel[i].hi, (unsigned long long)rel[i].offset,
		       rel[i].orv);
	}
	return 0;
}
