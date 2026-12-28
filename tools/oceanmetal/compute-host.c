/*
 * compute-host: offline driver of compute_emit.c (run by m11-check.py).
 *
 *   compute-host CACHE SCENE
 *
 * Finds the scene's kernel in the shader cache by (library, name), as the
 * driver binds a function, builds the bindings the M11 probe (or, for the
 * cache's own kernels, a plausible CoreAnimation call) makes, emits one
 * dispatch and prints:
 *   entry N / limits MAX WIDTH / restore N (dwords of oa5_emit_restore at the start)
 *   dw XXXXXXXX ...           the stream (relocated dwords hold 0 + offset | orv)
 *   reloc IDX BO HI OFFSET ORV
 * or "error MSG". Buffer ids: 1 code, 2.. resources (scene order), 9 scratch.
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "compute_emit.h"
#include "m11-scene.h"

static struct oa5_addr
A(uint32_t bo, uint64_t off)
{
	struct oa5_addr a = { bo, 0, off };
	return a;
}

static struct oa5_buffer
buf(uint32_t bo, uint32_t size, const void *cpu)
{
	struct oa5_buffer b = { A(bo, 0), cpu, size };
	return b;
}

static struct oa5_texture
tex2d(uint32_t fmt, uint32_t w, uint32_t h, uint32_t bo)
{
	struct oa5_texture t;
	memset(&t, 0, sizeof(t));
	uint32_t cpp = fmt == 115 ? 8 : fmt == 125 ? 16 : 4;
	t.pixel_format = fmt;
	t.texture_type = 2;
	t.width = w;
	t.height = h;
	t.array_length = 1;
	t.mip_levels = 1;
	t.pitch = ((w + 63) & ~63u) * cpp;      /* fd5 / surface.c: 64-pixel pitch alignment */
	t.layer_size = t.pitch * ((h + 31) & ~31u);
	t.base = A(bo, 0);
	return t;
}

int
main(int argc, char **argv)
{
	if (argc < 3) {
		fprintf(stderr, "usage: compute-host CACHE SCENE\n");
		return 2;
	}
	FILE *fp = fopen(argv[1], "rb");
	if (!fp) {
		perror(argv[1]);
		return 1;
	}
	fseek(fp, 0, SEEK_END);
	long n = ftell(fp);
	fseek(fp, 0, SEEK_SET);
	void *mem = aligned_alloc(64, ((size_t)n + 63) & ~(size_t)63);
	if (!mem || fread(mem, 1, (size_t)n, fp) != (size_t)n) {
		fprintf(stderr, "read failed\n");
		return 1;
	}
	fclose(fp);
	struct osc_file f;
	if (osc_open(&f, mem, (size_t)n) != 0) {
		fprintf(stderr, "not a shader cache\n");
		return 1;
	}
	const char *scene = argv[2], *lib = M11_LIB, *fn = NULL;
	static struct ocs_bindings b;
	static struct oa5_texture t0, t1;
	static struct oa5_sampler s0;
	static uint32_t tex_table[512];
	static uint8_t border[32 * 0x80];
	struct ocs_grid g;
	memset(&g, 0, sizeof(g));
	for (int i = 0; i < 31; i++)
		b.buffers[i].gpu.bo = OA5_NO_BO;
	uint32_t k = M11_PAT_K;
	float dim[4] = { 1.0f / M11_SMP_W, 1.0f / M11_SMP_H, (float)M11_SMP_W, 0.0f };
	uint8_t uniforms[48] = { 0 };
	if (!strcmp(scene, "pattern") || !strcmp(scene, "pattern-threads")) {
		fn = "m11_pattern";
		b.buffers[0] = buf(2, M11_PAT_N * 4, NULL);
		b.buffers[1] = buf(3, 4, &k);               /* setBytes: the arena */
		b.buffers[2] = buf(4, M11_PAT_N * 4, NULL);
		g = (struct ocs_grid){ { M11_PAT_GROUPS, 1, 1 }, { M11_PAT_LOCAL, 1, 1 }, { 0, 0, 0 } };
		if (scene[7]) {
			g.groups[0] = (M11_PAT_THREADS + M11_PAT_LOCAL - 1) / M11_PAT_LOCAL;
			g.threads[0] = M11_PAT_THREADS, g.threads[1] = 1, g.threads[2] = 1;
		}
	} else if (!strcmp(scene, "reduce")) {
		fn = "m11_reduce";
		b.buffers[0] = buf(2, M11_RED_N * 4, NULL);
		b.buffers[1] = buf(3, M11_RED_GROUPS * 4, NULL);
		b.threadgroup_len[0] = M11_RED_TGMEM;
		g = (struct ocs_grid){ { M11_RED_GROUPS, 1, 1 }, { M11_RED_LOCAL, 1, 1 }, { 0, 0, 0 } };
	} else if (!strcmp(scene, "image")) {
		fn = "m11_image";
		t0 = tex2d(70, M11_IMG_W, M11_IMG_H, 2);
		t1 = tex2d(80, M11_IMG_W, M11_IMG_H, 3);
		b.textures[0] = &t0;
		b.textures[1] = &t1;
		g = (struct ocs_grid){ { M11_IMG_W / M11_IMG_LOCAL, M11_IMG_H / M11_IMG_LOCAL, 1 },
				       { M11_IMG_LOCAL, M11_IMG_LOCAL, 1 }, { 0, 0, 0 } };
	} else if (!strcmp(scene, "sample")) {
		fn = "m11_sample";
		t0 = tex2d(70, M11_SMP_W, M11_SMP_H, 2);
		b.textures[0] = &t0;
		memset(&s0, 0, sizeof(s0));     /* MTLSamplerDescriptor defaults: nearest, clamp to edge */
		s0.max_anisotropy = 1;
		s0.lod_max = 3.40282347e38f;
		b.samplers[0] = &s0;
		b.buffers[0] = buf(3, M11_SMP_W * M11_SMP_H * 16, NULL);
		b.buffers[1] = buf(4, 16, dim);
		g = (struct ocs_grid){ { M11_SMP_W / M11_SMP_LOCAL, M11_SMP_H / M11_SMP_LOCAL, 1 },
				       { M11_SMP_LOCAL, M11_SMP_LOCAL, 1 }, { 0, 0, 0 } };
	} else if (!strcmp(scene, "sum_apl")) {
		lib = "QuartzCore-default";
		fn = "sum_apl_and_compute_dimming_factor";
		b.buffers[0] = buf(2, 48, uniforms);
		b.buffers[1] = buf(3, 64 * 16, NULL);
		b.buffers[2] = buf(4, 16 * 3, NULL);
		b.buffers[3] = buf(5, 131072, NULL);
		b.threadgroup_len[0] = 64 * 16;
		g = (struct ocs_grid){ { 1, 1, 1 }, { 64, 1, 1 }, { 0, 0, 0 } };
	} else if (!strcmp(scene, "compute_apl")) {
		lib = "QuartzCore-default";
		fn = "compute_apl";
		t0 = tex2d(80, 720, 1520, 2);
		b.textures[0] = &t0;
		b.buffers[0] = buf(3, 48, uniforms);
		b.buffers[2] = buf(4, 64 * 16, NULL);
		b.buffers[3] = buf(5, 131072, NULL);
		b.threadgroup_len[0] = 64 * 16;
		g = (struct ocs_grid){ { 8, 8, 1 }, { 8, 8, 1 }, { 0, 0, 0 } };
	} else if (!strcmp(scene, "compute_apl_fast")) {
		lib = "QuartzCore-default";
		fn = "compute_apl_fast";
		t0 = tex2d(70, M11_APL_W, M11_APL_H, 2);
		b.textures[0] = &t0;
		b.buffers[0] = buf(3, 48, uniforms);
		b.buffers[2] = buf(4, M11_APL_GROUPS * 16, NULL);
		b.buffers[3] = buf(5, M11_APL_LUT, NULL);
		b.threadgroup_len[0] = M11_APL_TGMEM;
		g = (struct ocs_grid){ { M11_APL_GROUPS, 1, 1 }, { M11_APL_LOCAL, M11_APL_LOCAL, 1 }, { 0, 0, 0 } };
	} else if (!strcmp(scene, "tile_downsample_2")) {
		lib = "QuartzCore-default";
		fn = scene;
		g = (struct ocs_grid){ { 1, 1, 1 }, { 16, 16, 1 }, { 0, 0, 0 } };
	} else {
		fprintf(stderr, "unknown scene %s\n", scene);
		return 2;
	}
	b.tex_table = (struct oa5_mem){ tex_table, A(6, 0), sizeof(tex_table) };
	b.border = (struct oa5_mem){ border, A(7, 0), sizeof(border) };
	const struct osc_entry *e = osc_find_by_name(&f, lib, fn, 0);
	if (!e) {
		printf("error no cache entry %s:%s\n", lib, fn);
		return 0;
	}
	printf("entry %u\n", (unsigned)(e - f.entries));
	char msg[192];
	if (ocs_check_kernel(&f, e, msg, sizeof(msg)) != 0) {
		printf("error %s\n", msg);
		return 0;
	}
	uint32_t max, width;
	ocs_kernel_limits(e, &max, &width);
	printf("limits %u %u\n", max, width);
	struct ocs_kernel kern = { &f, e, A(1, 0) };
	static uint32_t dw[16384], rdw[1024];
	static struct oa5_reloc rel[512], rrel[16];
	struct oa5_ring r;
	oa5_ring_init(&r, rdw, 1024, rrel, 16);
	oa5_emit_restore(&r);
	printf("restore %u\n", r.n);
	oa5_ring_init(&r, dw, 16384, rel, 512);
	if (ocs_emit_dispatch(&r, &kern, &b, &g, A(9, 0)) != 0) {
		printf("error %s\n", r.msg);
		return 0;
	}
	/* memory the emitter filled: the indirect texture / sampler table, the border colours */
	uint32_t tsz = ocs_tex_table_size(&kern), bsz = ocs_border_size(&kern, &b);
	for (uint32_t i = 0; i < tsz / 4; i++)
		printf("table %08x\n", tex_table[i]);
	for (uint32_t i = 0; i < bsz; i += 4) {
		uint32_t v;
		memcpy(&v, border + i, 4);
		printf("border %08x\n", v);
	}
	for (uint32_t i = 0; i < r.n; i++)
		printf("dw %08x\n", dw[i]);
	for (uint32_t i = 0; i < r.nrelocs; i++)
		printf("reloc %u %u %u %llx %x\n", rel[i].idx, rel[i].bo, rel[i].hi, (unsigned long long)rel[i].offset,
		       rel[i].orv);
	return 0;
}
