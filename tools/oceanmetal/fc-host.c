/*
 * Host check: the function-constant digest library.c computes for
 * CoreAnimation's constant sets is the key mkcache.py wrote.
 *
 *   fc-host CACHE DEFAULT.METALLIB VARIANTS
 *
 * VARIANTS is tools/metalsh/cavariants.py's output: one set per line,
 * "<function> <name>:<type>=<value>... # label". For each line the
 * constants go through library.c's om_fc_add (built with -DOM_FC_HOST) the
 * way -newFunctionWithDescriptor: feeds it MTLFunctionConstantValues'
 * named array: by name, with the MTLDataType and the value bytes CA passes
 * to setConstantValue:type:withName: (bool and uchar 1 byte, uchar3 3 bytes
 * of a 4-byte slot, uint 4 bytes). The function is the default.metallib one
 * (m8core.c parse, HASH tag), and osc_find(HASH, osc_fc_digest) must give an
 * entry whose stored digest and FC records (id, value) match. Also checked:
 * no constants gives digest 0 and the no-constant entry; an undeclared name
 * and an unkeyable type are refused.
 *
 *   fc-host --miss CACHE DEFAULT.METALLIB VARIANTS MISSLOG
 *
 * The miss path (library.c om_fc_fallback / om_fc_miss_log, docs/
 * metal-ca-variants.md section 8):
 *  - every cached specialised fixed_frag_lph_c{ph,pf} set with
 *    fc_attachment_count 1, treated as a miss, gets the generic A1 entry, and
 *    the pipeline with its fixed_vert_lph_spc (same layout and texcoord
 *    counts) links only with the fallback's unwritten-varying list;
 *  - an uncached image-layer set: the FragmentShaderConfig bytes, the qNaN
 *    buffers, the textures bound to none and the unwritten varyings are the
 *    expected ones;
 *  - refusals: fc_attachment_count 2, fc_framebuffer_fetch 0 (no cached
 *    generic set has it), a vertex shader, a set without one of the
 *    constants, fc_generic 1;
 *  - OCEANMETAL_FC_STRICT;
 *  - the miss line: logged once per set (MISSLOG gets 2 lines for 3 calls),
 *    and it reads back (same parser as above) to the same digest.
 * check.sh then turns MISSLOG into a variants file with
 * tools/metalsh/fc-misses.py and checks it with mkcache.py's own parser.
 * SPDX-License-Identifier: MIT
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "m8core.h"
#include "ocean_shader_cache.h"
#include "probe-imgset.h"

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
	if (!p || fread(p, 1, *len, f) != *len) {
		fclose(f);
		return NULL;
	}
	fclose(f);
	return p;
}

static const struct {
	const char *name;
	uint32_t type, size;
} types[] = {
	{ "bool", 53, 1 }, { "uchar", 49, 1 }, { "char", 45, 1 }, { "uchar2", 50, 2 }, { "uchar3", 51, 3 },
	{ "uchar4", 52, 4 }, { "ushort", 41, 2 }, { "short", 37, 2 }, { "uint", 33, 4 }, { "int", 29, 4 },
	{ "half", 16, 2 }, { "float", 3, 4 },
};

#define MAXFN 256

static void
cpy(char *dst, size_t cap, const char *src)
{
	size_t n = strlen(src);
	if (n >= cap) {
		n = cap - 1;
	}
	memcpy(dst, src, n);
	dst[n] = 0;
}

/* one variants line (comment already cut) -> function and records; 0, or -1 with MSG */
static int
parse_set(char *ln, const struct om_mlib_fn *fns, unsigned nfn, const struct om_mlib_fn **fnp, struct osc_fc *rec,
          unsigned *nrec, char *msg, size_t msglen)
{
	char *save = NULL, *tok = strtok_r(ln, " \t\n", &save);
	*nrec = 0;
	*fnp = NULL;
	if (!tok) {
		snprintf(msg, msglen, "empty");
		return -1;
	}
	for (unsigned i = 0; i < nfn; i++) {
		if (strcmp(fns[i].name, tok) == 0) {
			*fnp = &fns[i];
		}
	}
	if (!*fnp || !(*fnp)->hash) {
		snprintf(msg, msglen, "%s: not in the metallib", tok);
		return -1;
	}
	const char *why = NULL;
	while ((tok = strtok_r(NULL, " \t\n", &save))) {
		char *colon = strchr(tok, ':'), *eq = strchr(tok, '=');
		if (!colon || !eq || eq < colon) {
			snprintf(msg, msglen, "%s: expected name:type=value", tok);
			return -1;
		}
		*colon = *eq = 0;
		unsigned t = 0;
		while (t < sizeof(types) / sizeof(types[0]) && strcmp(types[t].name, colon + 1) != 0) {
			t++;
		}
		if (t == sizeof(types) / sizeof(types[0])) {
			snprintf(msg, msglen, "%s: unknown type %s", tok, colon + 1);
			return -1;
		}
		/* the bytes CA hands to setConstantValue:type:withName: (a 4-byte slot) */
		uint32_t v = (uint32_t)strtoul(eq + 1, NULL, 0);
		uint8_t data[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
		if (om_fc_add(*fnp, tok, 0, types[t].type, data, rec, 64, nrec, &why) != 0) {
			snprintf(msg, msglen, "%s: om_fc_add: %s", tok, why);
			return -1;
		}
	}
	return 0;
}

/* LINE with constant NAME's value replaced by VAL (or the constant removed when VAL is NULL) */
static void
edit_set(char *out, size_t cap, const char *line, const char *name, const char *val)
{
	char key[80];
	snprintf(key, sizeof(key), " %s:", name);
	const char *at = strstr(line, key), *end = at ? strchr(at + 1, ' ') : NULL;
	if (!at) {
		snprintf(out, cap, "%s", line);
		return;
	}
	const char *eq = strchr(at, '=');
	if (!end) {
		end = at + strlen(at);
	}
	if (val) {
		snprintf(out, cap, "%.*s%s%s", (int)(eq + 1 - line), line, val, end);
	} else {
		snprintf(out, cap, "%.*s%s", (int)(at - line), line, end);
	}
}

static int
has_kv(const char *line, const char *kv)
{
	char k[96];
	snprintf(k, sizeof(k), " %s ", kv);
	char l[8192];
	snprintf(l, sizeof(l), "%s ", line);
	return strstr(l, k) != NULL;
}

static int
miss_main(int argc, char **argv)
{
	if (argc != 5) {
		fprintf(stderr, "usage: fc-host --miss CACHE DEFAULT.METALLIB VARIANTS MISSLOG\n");
		return 2;
	}
	size_t clen = 0, mlen = 0;
	void *cbuf = slurp(argv[1], &clen), *mbuf = slurp(argv[2], &mlen);
	struct osc_file f;
	struct om_mlib m;
	if (!cbuf || osc_open(&f, cbuf, clen) != 0 || !mbuf || om_mlib_open(&m, mbuf, mlen) != 0) {
		fprintf(stderr, "fc-host: cannot read %s or %s\n", argv[1], argv[2]);
		return 1;
	}
	static struct om_mlib_fn fns[MAXFN];
	unsigned nfn = 0;
	while (nfn < MAXFN && om_mlib_next(&m, &fns[nfn]) == 1) {
		nfn++;
	}
	FILE *vf = fopen(argv[3], "r");
	if (!vf) {
		fprintf(stderr, "fc-host: cannot read %s\n", argv[3]);
		return 1;
	}
	/* every line: the cache holds a few thousand sets (recorded + predicted + miss logs) */
	char **lines = NULL;
	unsigned nl = 0, cap = 0;
	char ln[8192];
	while (fgets(ln, sizeof(ln), vf)) {
		char *h = strchr(ln, '#');
		if (h) {
			*h = 0;
		}
		size_t n = strlen(ln);
		while (n && (ln[n - 1] == ' ' || ln[n - 1] == '\n')) {
			ln[--n] = 0;
		}
		if (n) {
			if (nl == cap) {
				cap = cap ? 2 * cap : 4096;
				char **nlines = realloc(lines, cap * sizeof(*lines));
				if (!nlines) {
					fprintf(stderr, "fc-host: out of memory\n");
					return 1;
				}
				lines = nlines;
			}
			if (!(lines[nl++] = strdup(ln))) {
				fprintf(stderr, "fc-host: out of memory\n");
				return 1;
			}
		}
	}
	fclose(vf);
	int bad = 0;
	char msg[256], tmp[8192];
	const struct om_mlib_fn *fn = NULL;
	struct osc_fc rec[64];
	unsigned nrec = 0;
	struct om_fc_fallback fb;
	const char *why = NULL;

	/* 1. every cached A1 specialised fragment set, as if it missed */
	unsigned nsets = 0, nfb = 0, nlink = 0, nneed = 0;
	const struct osc_entry *generic = NULL;
	for (unsigned i = 0; i < nl; i++) {
		if ((strncmp(lines[i], "fixed_frag_lph_cph ", 19) && strncmp(lines[i], "fixed_frag_lph_cpf ", 19)) ||
		    !has_kv(lines[i], "fc_attachment_count:uchar=1") || !has_kv(lines[i], "fc_generic:bool=0")) {
			continue;
		}
		nsets++;
		cpy(tmp, sizeof(tmp), lines[i]);
		if (parse_set(tmp, fns, nfn, &fn, rec, &nrec, msg, sizeof(msg)) != 0) {
			printf("set %u: %s\n", i + 1, msg);
			bad++;
			continue;
		}
		if (om_fc_fallback(&f, fns, nfn, fn, rec, nrec, &fb, &why) != 0) {
			printf("set %u: no fallback: %s\n", i + 1, why);
			bad++;
			continue;
		}
		nfb++;
		if (generic && fb.entry != generic) {
			printf("set %u: a different generic entry\n", i + 1);
			bad++;
		}
		generic = fb.entry;
		/* its vertex shader: fixed_vert_lph_spc, the same layout and texcoord counts */
		uint32_t lay = 0, tc0 = 0, tc1 = 0, t, idx;
		for (unsigned k = 0; k < nrec; k++) {
			const char *nm;
			if (om_mlib_fc_name(fn, rec[k].id, &nm, &t) == 0) {
				lay = strcmp(nm, "fc_vertex_layout") ? lay : rec[k].value;
				tc0 = strcmp(nm, "fc_texcoord_count0") ? tc0 : rec[k].value;
				tc1 = strcmp(nm, "fc_texcoord_count1") ? tc1 : rec[k].value;
			}
		}
		(void)idx;
		snprintf(tmp, sizeof(tmp),
		    "fixed_vert_lph_spc fc_generic:bool=0 fc_texcoord_count0:uchar=%u fc_texcoord_count1:uchar=%u "
		    "fc_vertex_layout:uchar=%u", tc0, tc1, lay);
		const struct om_mlib_fn *vfn;
		struct osc_fc vrec[8];
		unsigned nv;
		const struct osc_entry *vs = NULL;
		if (parse_set(tmp, fns, nfn, &vfn, vrec, &nv, msg, sizeof(msg)) == 0) {
			vs = osc_find(&f, vfn->hash, osc_fc_digest(vrec, nv));
		}
		if (!vs) {
			printf("set %u: no cached %s\n", i + 1, tmp);
			bad++;
			continue;
		}
		struct om_m8_color color[8];
		memset(color, 0, sizeof(color));
		color[0].pixel_format = 80;
		color[0].blend.write_mask = 0xf;
		struct oa5_vertex_attr attr[31];
		struct oa5_vertex_layout layout[31];
		memset(attr, 0, sizeof(attr));
		for (int k = 0; k < 31; k++) {
			layout[k] = (struct oa5_vertex_layout){ 0, 1, 1 };
		}
		attr[0] = (struct oa5_vertex_attr){ 31, 0, 0 };  /* position float4 */
		attr[1] = (struct oa5_vertex_attr){ 29, 16, 0 }; /* texcoord0 float2 */
		attr[2] = (struct oa5_vertex_attr){ 29, 24, 0 }; /* texcoord1 float2 */
		attr[3] = (struct oa5_vertex_attr){ 27, 32, 0 }; /* color half4 */
		attr[4] = (struct oa5_vertex_attr){ 28, 40, 0 }; /* point size float */
		layout[0].stride = 44;
		struct oa5_pipeline p;
		char pm[192];
		int with = om_m8_pipeline_init_ex(&p, &f, vs, fb.entry, 8, color, attr, layout, 0, 0, fb.unlinked_ok, pm,
		    sizeof(pm));
		if (with != 0) {
			printf("set %u: fallback pipeline: %s\n", i + 1, pm);
			bad++;
			continue;
		}
		static struct oa5_prebaked pbk;
		p.vs.code = (struct oa5_addr){ 0, 0, 0x100000 };
		p.fs.code = (struct oa5_addr){ 0, 0, 0x200000 };
		if (oa5_prebake(&p, &pbk, NULL, NULL, pm, sizeof(pm)) != 0) {     /* render.c's program packets */
			printf("set %u: fallback pipeline prebake: %s\n", i + 1, pm);
			bad++;
			continue;
		}
		nlink++;
		if (fb.unlinked_ok[0]) {
			nneed++;
			if (om_m8_pipeline_init(&p, &f, vs, fb.entry, 8, color, attr, layout, 0, 0, pm, sizeof(pm)) == 0 ||
			    !strstr(pm, "not written")) {
				printf("set %u: links without the unwritten-varying list (%s)\n", i + 1, pm);
				bad++;
			}
		}
	}
	unsigned gn = 0;
	const struct osc_fc *gf = generic ? osc_fcs(&f, generic, &gn) : NULL;
	printf("fc-host --miss: %u cached A1 specialised fragment sets as misses: %u fall back to generic entry %d "
	       "(%u constants), %u link with their fixed_vert_lph_spc and prebake (%u only with the unwritten-varying list)\n",
	       nsets, nfb, generic ? (int)(generic - f.entries) : -1, gn, nlink, nneed);
	(void)gf;
	if (!nsets || nfb != nsets || nlink != nsets) {
		bad++;
	}

	/* 2. an uncached image layer: TimgA2Xhf_Isrc/A1 with other colour opcodes */
	const char *base = NULL;
	for (unsigned i = 0; i < nl && !base; i++) {
		if (!strncmp(lines[i], "fixed_frag_lph_cph ", 19) && has_kv(lines[i], "fc_attachment_count:uchar=1") &&
		    has_kv(lines[i], "fc_texture_function:uchar=1") && has_kv(lines[i], "fc_image_count:uchar=1") &&
		    has_kv(lines[i], "fc_image_function0:uchar=0") && has_kv(lines[i], "fc_coord_function0:uchar=0") &&
		    has_kv(lines[i], "fc_filter0:uchar=0") && has_kv(lines[i], "fc_has_lut_tex:bool=0") &&
		    has_kv(lines[i], "fc_texcoord_count0:uchar=1") && has_kv(lines[i], "fc_has_lod_bias:bool=1") &&
		    has_kv(lines[i], "fc_has_noise_scale:bool=0") && has_kv(lines[i], "fc_has_ycbcr_matrix:bool=0") &&
		    has_kv(lines[i], "fc_has_color_params:bool=0") && has_kv(lines[i], "fc_has_image_1A:bool=0")) {
			base = lines[i];
		}
	}
	char t1[4096], t2[4096];
	if (!base) {
		printf("fc-host --miss: no TimgA2Xhf_Isrc/A1-like set in %s\n", argv[3]);
		return 1;
	}
	edit_set(t2, sizeof(t2), base, "fc_color_opcodes0", "0x20103");
	edit_set(t1, sizeof(t1), t2, "fc_color_inputs0", "2");
	cpy(tmp, sizeof(tmp), t1);
	if (parse_set(tmp, fns, nfn, &fn, rec, &nrec, msg, sizeof(msg)) != 0) {
		printf("uncached set: %s\n", msg);
		return 1;
	}
	uint64_t d1 = osc_fc_digest(rec, nrec);
	int miss = osc_find(&f, fn->hash, d1) == NULL;
	int fbr = om_fc_fallback(&f, fns, nfn, fn, rec, nrec, &fb, &why);
	const uint8_t *cfg = fb.config;
	uint32_t want_tex = 0x7fffu & ~(1u << 3); /* textures 0..14 except img_tex_0A (3) */
	int cfg_ok = cfg[0] == 0 && cfg[4] == 3 && cfg[5] == 1 && cfg[6] == 2 && cfg[7] == 0 && cfg[8] == 2 &&
	             cfg[10] == 1 && cfg[11] == 1 && cfg[12] == 0xff && cfg[28] == 0xff && cfg[32] == 0 && cfg[33] == 1 &&
	             cfg[34] == 54 && cfg[36] == 1 && cfg[37] == 0 && cfg[40] == 0 && cfg[48] == 0;
	for (unsigned k = 49; k < sizeof(fb.config); k++) {
		cfg_ok &= cfg[k] == 0;
	}

	int bind_ok = fb.config_buffer == 0 && fb.nan_buffers == ((1u << 3) | (1u << 4) | (1u << 5)) &&
	              fb.nan_half == ((1u << 3) | (1u << 5)) && fb.null_textures == want_tex;
	int vary_ok = fb.unlinked_ok[0] && fb.unlinked_ok[1] && fb.unlinked_ok[2] && !fb.unlinked_ok[3] &&
	              !strcmp(fb.unlinked_ok[0], "generated(10texcoord1ADv2_f)") &&
	              !strcmp(fb.unlinked_ok[1], "generated(10texcoord0BDv2_f)") &&
	              !strcmp(fb.unlinked_ok[2], "generated(10texcoord1BDv2_f)");
	printf("fc-host --miss: uncached image-layer set (digest %016llx): miss %d, fallback %d (entry %d, %u extra "
	       "fc_has_*), config %s, bindings %s (qNaN buffers %#x, half %#x, no textures %#x), unwritten "
	       "varyings %s\n",
	       (unsigned long long)d1, miss, fbr == 0, fbr == 0 ? (int)(fb.entry - f.entries) : -1, fb.extra,
	       cfg_ok ? "ok" : "WRONG", bind_ok ? "ok" : "WRONG", fb.nan_buffers, fb.nan_half, fb.null_textures,
	       vary_ok ? "ok" : "WRONG");
	if (!miss || fbr != 0 || fb.entry != generic || !cfg_ok || !bind_ok || !vary_ok) {
		bad++;
	}

	/* 2b. mtl-probe's sets (probe-imgset.h): the image layer is cached, its miss variant
	 * (fc_clamp_color 1) is not and takes the generic fallback with clamp_color in the config;
	 * the old miss variant (fc_noise_width 7, no noise texture / scale) adds NaN: its cached
	 * compile is a constant-0 FS, so it is no test of the fallback */
	{
		int probe_ok = 1;
		for (int variant = 0; variant < 2; variant++) {
			char pl[4096];
			size_t o = (size_t)snprintf(pl, sizeof(pl), "fixed_frag_lph_cph");
			for (unsigned k = 0; k < sizeof(pis_u8v); k++) {
				o += (size_t)snprintf(pl + o, sizeof(pl) - o, " %s:uchar=%u", pis_u8[k], pis_u8v[k]);
			}
			for (unsigned k = 0; k < sizeof(pis_b1v); k++) {
				o += (size_t)snprintf(pl + o, sizeof(pl) - o, " %s:bool=%u", pis_b1[k],
				    variant && k == PIS_MISS_B1 ? 1u : pis_b1v[k]);
			}
			snprintf(pl + o, sizeof(pl) - o, " fc_color_opcodes0:uchar3=0 fc_color_opcodes1:uchar3=0");
			if (parse_set(pl, fns, nfn, &fn, rec, &nrec, msg, sizeof(msg)) != 0) {
				printf("fc-host --miss: mtl-probe set %d: %s\n", variant, msg);
				probe_ok = 0;
				continue;
			}
			uint64_t pd = osc_fc_digest(rec, nrec);
			int cached = osc_find(&f, fn->hash, pd) != NULL;
			int pfb = variant ? om_fc_fallback(&f, fns, nfn, fn, rec, nrec, &fb, &why) : -1;
			int ok = variant ? !cached && pfb == 0 && fb.entry == generic && fb.config[41] == 1 && fb.config[39] == 0
			                 : cached;
			printf("fc-host --miss: mtl-probe %s (digest %016llx): %s%s: %s\n",
			    variant ? "miss variant, fc_clamp_color 1" : "image layer", (unsigned long long)pd,
			    cached ? "cached" : "not cached", variant ? (pfb == 0 ? ", generic fallback" : ", NO fallback") : "",
			    ok ? "ok" : "WRONG");
			probe_ok &= ok;
		}
		if (!probe_ok) {
			bad++;
		}
	}

	/* 3. refusals */
	struct {
		const char *what, *name, *val, *fn;
	} rf[] = {
		{ "fc_attachment_count 2", "fc_attachment_count", "2", NULL },
		{ "framebuffer fetch 0", "fc_framebuffer_fetch", "0", NULL },
		{ "fc_generic 1", "fc_generic", "1", NULL },
		{ "a constant left out", "fc_noise_width", NULL, NULL },
		{ "a vertex shader", NULL, NULL,
		  "fixed_vert_lph_spc fc_generic:bool=0 fc_texcoord_count0:uchar=7 fc_texcoord_count1:uchar=0 "
		  "fc_vertex_layout:uchar=0" },
	};
	unsigned nref = 0;
	for (unsigned k = 0; k < sizeof(rf) / sizeof(rf[0]); k++) {
		if (rf[k].fn) {
			cpy(tmp, sizeof(tmp), rf[k].fn);
		} else {
			edit_set(tmp, sizeof(tmp), t1, rf[k].name, rf[k].val);
		}
		const char *w = NULL;
		if (parse_set(tmp, fns, nfn, &fn, rec, &nrec, msg, sizeof(msg)) == 0 &&
		    osc_find(&f, fn->hash, osc_fc_digest(rec, nrec)) == NULL &&
		    om_fc_fallback(&f, fns, nfn, fn, rec, nrec, &fb, &w) != 0) {
			nref++;
		} else {
			printf("refusal \"%s\" did not happen\n", rf[k].what);
		}
	}
	/* 4. OCEANMETAL_FC_STRICT */
	int strict_ok = 1;
	unsetenv("OCEANMETAL_FC_STRICT");
	strict_ok &= om_fc_strict() == 0;
	setenv("OCEANMETAL_FC_STRICT", "1", 1);
	strict_ok &= om_fc_strict() == 1;
	setenv("OCEANMETAL_FC_STRICT", "0", 1);
	strict_ok &= om_fc_strict() == 0;
	unsetenv("OCEANMETAL_FC_STRICT");
	printf("fc-host --miss: %u/%zu refusals (attachment count 2, no framebuffer fetch, generic, incomplete, vertex), "
	       "OCEANMETAL_FC_STRICT %s\n", nref, sizeof(rf) / sizeof(rf[0]), strict_ok ? "ok" : "WRONG");
	if (nref != sizeof(rf) / sizeof(rf[0]) || !strict_ok) {
		bad++;
	}

	/* 5. the miss log: once per set, and the line reads back to the same digest */
	setenv("OCEANMETAL_FC_MISS_LOG", argv[4], 1);
	remove(argv[4]);
	cpy(tmp, sizeof(tmp), t1);
	(void)parse_set(tmp, fns, nfn, &fn, rec, &nrec, msg, sizeof(msg));
	int l1 = om_fc_miss_log(fn, rec, nrec, d1, "fallback=generic-entry-test");
	int l2 = om_fc_miss_log(fn, rec, nrec, d1, "fallback=generic-entry-test");
	edit_set(t2, sizeof(t2), t1, "fc_vertex_layout", "1");
	cpy(tmp, sizeof(tmp), t2);
	(void)parse_set(tmp, fns, nfn, &fn, rec, &nrec, msg, sizeof(msg));
	uint64_t d2 = osc_fc_digest(rec, nrec);
	int l3 = om_fc_miss_log(fn, rec, nrec, d2, "no fallback: test");
	FILE *lf = fopen(argv[4], "r");
	unsigned nlog = 0, back = 0;
	while (lf && fgets(ln, sizeof(ln), lf)) {
		nlog++;
		char *h = strstr(ln, "  # fc-miss digest=");
		uint64_t want = h ? strtoull(h + 19, NULL, 16) : 0;
		if (h) {
			*h = 0;
		}
		if (parse_set(ln, fns, nfn, &fn, rec, &nrec, msg, sizeof(msg)) == 0 && osc_fc_digest(rec, nrec) == want &&
		    (want == d1 || want == d2) && nrec == 58) {
			back++;
		}
	}
	if (lf) {
		fclose(lf);
	}
	printf("fc-host --miss: miss log %s: calls logged %d %d %d (1 0 1 expected), %u lines, %u read back to "
	       "their digest\n", argv[4], l1, l2, l3, nlog, back);
	if (l1 != 1 || l2 != 0 || l3 != 1 || nlog != 2 || back != 2) {
		bad++;
	}
	if (bad) {
		printf("fc-host --miss: FAILED\n");
		return 1;
	}
	printf("fc-host --miss: miss and fallback checks passed\n");
	return 0;
}

/*
 * The generic pipelines CoreAnimation compiles at run time once the driver
 * sets its global feature flag 0x100000 (objects.c om_ca_runtime_pipelines;
 * boot 94 aborted without it): Pipeline::Spec::get_generic's
 * fixed_frag_lph_cpf (fc_generic 1, one set per attachment count) with
 * fixed_vert_lph_gen (fc_generic 1, fc_base_color 0, layout 0; vertices
 * pulled from a buffer, no vertex descriptor). Each pair must be in the
 * cache and pass the emitter's pipeline check with BGRA8Unorm and
 * RGBA16Float targets, attachment count colour attachments.
 */
static int
generic_check(const struct osc_file *f, const struct om_mlib_fn *fns, unsigned nfn, const char *variants)
{
	FILE *vf = fopen(variants, "r");
	if (!vf) {
		return 1;
	}
	char ln[8192], tmp[8192], msg[256];
	unsigned sets = 0, ok = 0, bad = 0;
	const struct om_mlib_fn *vfn = NULL;
	struct osc_fc vrec[8];
	unsigned nv = 0;
	const struct osc_entry *vs = NULL;
	cpy(tmp, sizeof(tmp), "fixed_vert_lph_gen fc_base_color:bool=0 fc_generic:bool=1 fc_vertex_layout:uchar=0");
	if (parse_set(tmp, fns, nfn, &vfn, vrec, &nv, msg, sizeof(msg)) == 0) {
		vs = osc_find(f, vfn->hash, osc_fc_digest(vrec, nv));
	}
	while (fgets(ln, sizeof(ln), vf)) {
		char *h = strchr(ln, '#');
		if (h) {
			*h = 0;
		}
		if (strncmp(ln, "fixed_frag_lph_cpf ", 19) != 0 || !has_kv(ln, "fc_generic:bool=1")) {
			continue;
		}
		size_t n = strlen(ln);
		while (n && (ln[n - 1] == ' ' || ln[n - 1] == '\n')) {
			ln[--n] = 0;
		}
		unsigned count = has_kv(ln, "fc_attachment_count:uchar=1") ? 1 : has_kv(ln, "fc_attachment_count:uchar=2") ? 2
		    : has_kv(ln, "fc_attachment_count:uchar=3") ? 3 : 0;
		sets++;
		const struct om_mlib_fn *fn;
		struct osc_fc rec[64];
		unsigned nrec;
		cpy(tmp, sizeof(tmp), ln);
		const struct osc_entry *fs = NULL;
		if (parse_set(tmp, fns, nfn, &fn, rec, &nrec, msg, sizeof(msg)) == 0) {
			fs = osc_find(f, fn->hash, osc_fc_digest(rec, nrec));
		}
		if (!vs || !fs || count == 0) {
			printf("fc-host: generic A%u: %s\n", count, !vs ? "no cached fixed_vert_lph_gen (generic, layout 0)"
			       : !fs ? "fragment set not cached" : "attachment count?");
			bad++;
			continue;
		}
		static const uint32_t fmts[2] = { 80, 115 };
		for (int k = 0; k < 2; k++) {
			struct om_m8_color color[8];
			memset(color, 0, sizeof(color));
			for (unsigned a = 0; a < count; a++) {
				color[a].pixel_format = fmts[k];
				color[a].blend.write_mask = 0xf;
			}
			struct oa5_vertex_attr attr[31];
			struct oa5_vertex_layout layout[31];
			memset(attr, 0, sizeof(attr));
			memset(layout, 0, sizeof(layout));
			struct oa5_pipeline p;
			char pm[192];
			if (om_m8_pipeline_init(&p, f, vs, fs, 8, color, attr, layout, 0, 0, pm, sizeof(pm)) != 0) {
				printf("fc-host: generic A%u format %u: entries %u + %u: %s\n", count, fmts[k],
				       (unsigned)(vs - f->entries), (unsigned)(fs - f->entries), pm);
				bad++;
			} else {
				ok++;
			}
		}
	}
	fclose(vf);
	printf("fc-host: generic pipelines (CA_FORCE_GENERIC_SHADERS, compiled at run time): %u fragment sets, "
	       "%u of %u pipelines (BGRA8Unorm, RGBA16Float) link with fixed_vert_lph_gen entry %d\n",
	       sets, ok, 2 * sets, vs ? (int)(vs - f->entries) : -1);
	return bad || sets == 0;
}

/*
 * CA_DISABLE_GENERIC_SHADERS (docs/m9-bringup.md section 11): CoreAnimation compiles only
 * specialised pipelines, fixed_frag_lph_c{ph,pf} with all 58 constants plus
 * fixed_vert_lph_spc with the same vertex layout and texcoord counts. Every
 * cached A1 specialised fragment set must link with its cached vertex set
 * (BGRA8Unorm and RGBA16Float targets, CA's vertex attributes) and have its
 * program packets prebaked (render.c, oa5_prebake: within OA5_PROG_MAXDW); the
 * whole fixed_vert_lph_spc space CA can ask for (layout 0..2, texcoord counts
 * 0..3 each) must be cached, so a vertex set never misses (misses of fragment
 * sets fall back, fc-host --miss). Also prebakes the generic pairs.
 */
static int
specialised_check(const struct osc_file *f, const struct om_mlib_fn *fns, unsigned nfn, const char *variants)
{
	char ln[8192], tmp[8192], msg[256];
	unsigned vspace = 0, vcached = 0, sets = 0, ok = 0, bad = 0, maxprog = 0, nbake = 0;
	const struct om_mlib_fn *vfn;
	struct osc_fc vrec[8];
	unsigned nv;
	for (unsigned lay = 0; lay < 3; lay++) {
		for (unsigned t0 = 0; t0 < 4; t0++) {
			for (unsigned t1 = 0; t1 < 4; t1++) {
				vspace++;
				snprintf(tmp, sizeof(tmp), "fixed_vert_lph_spc fc_generic:bool=0 fc_texcoord_count0:uchar=%u "
				    "fc_texcoord_count1:uchar=%u fc_vertex_layout:uchar=%u", t0, t1, lay);
				if (parse_set(tmp, fns, nfn, &vfn, vrec, &nv, msg, sizeof(msg)) == 0 &&
				    osc_find(f, vfn->hash, osc_fc_digest(vrec, nv))) {
					vcached++;
				} else {
					printf("fc-host: specialised: vertex set layout %u texcoords %u/%u not cached\n", lay, t0, t1);
					bad++;
				}
			}
		}
	}
	FILE *vf = fopen(variants, "r");
	if (!vf) {
		return 1;
	}
	while (fgets(ln, sizeof(ln), vf)) {
		char *h = strchr(ln, '#');
		if (h) {
			*h = 0;
		}
		size_t n = strlen(ln);
		while (n && (ln[n - 1] == ' ' || ln[n - 1] == '\n')) {
			ln[--n] = 0;
		}
		int generic = has_kv(ln, "fc_generic:bool=1");
		if ((strncmp(ln, "fixed_frag_lph_cph ", 19) && strncmp(ln, "fixed_frag_lph_cpf ", 19)) ||
		    !has_kv(ln, "fc_attachment_count:uchar=1")) {
			continue;
		}
		const struct om_mlib_fn *fn;
		struct osc_fc rec[64];
		unsigned nrec;
		cpy(tmp, sizeof(tmp), ln);
		const struct osc_entry *fs = NULL;
		if (parse_set(tmp, fns, nfn, &fn, rec, &nrec, msg, sizeof(msg)) == 0) {
			fs = osc_find(f, fn->hash, osc_fc_digest(rec, nrec));
		}
		uint32_t lay = 0, tc0 = 0, tc1 = 0, t;
		for (unsigned k = 0; fs && k < nrec; k++) {
			const char *nm;
			if (om_mlib_fc_name(fn, rec[k].id, &nm, &t) == 0) {
				lay = strcmp(nm, "fc_vertex_layout") ? lay : rec[k].value;
				tc0 = strcmp(nm, "fc_texcoord_count0") ? tc0 : rec[k].value;
				tc1 = strcmp(nm, "fc_texcoord_count1") ? tc1 : rec[k].value;
			}
		}
		if (generic) {
			snprintf(tmp, sizeof(tmp), "fixed_vert_lph_gen fc_base_color:bool=0 fc_generic:bool=1 fc_vertex_layout:uchar=0");
		} else {
			snprintf(tmp, sizeof(tmp), "fixed_vert_lph_spc fc_generic:bool=0 fc_texcoord_count0:uchar=%u "
			    "fc_texcoord_count1:uchar=%u fc_vertex_layout:uchar=%u", tc0, tc1, lay);
		}
		const struct osc_entry *vs = NULL;
		if (parse_set(tmp, fns, nfn, &vfn, vrec, &nv, msg, sizeof(msg)) == 0) {
			vs = osc_find(f, vfn->hash, osc_fc_digest(vrec, nv));
		}
		sets += !generic;
		if (!fs || !vs) {
			printf("fc-host: specialised: %s: %s\n", ln, !fs ? "fragment set not cached" : "vertex set not cached");
			bad++;
			continue;
		}
		static const uint32_t fmts[2] = { 80, 115 };
		for (int k = 0; k < 2; k++) {
			struct om_m8_color color[8];
			memset(color, 0, sizeof(color));
			color[0].pixel_format = fmts[k];
			color[0].blend = (struct oa5_blend){ 1, 0, 0, 1, 5, 1, 5, 0xf };    /* source-over */
			struct oa5_vertex_attr attr[31];
			struct oa5_vertex_layout layout[31];
			memset(attr, 0, sizeof(attr));
			memset(layout, 0, sizeof(layout));
			if (!generic) {
				for (int a = 0; a < 31; a++) {
					layout[a] = (struct oa5_vertex_layout){ 0, 1, 1 };
				}
				attr[0] = (struct oa5_vertex_attr){ 31, 0, 0 };  /* position float4 */
				attr[1] = (struct oa5_vertex_attr){ 29, 16, 0 }; /* texcoord0 float2 */
				attr[2] = (struct oa5_vertex_attr){ 29, 24, 0 }; /* texcoord1 float2 */
				attr[3] = (struct oa5_vertex_attr){ 27, 32, 0 }; /* color half4 */
				attr[4] = (struct oa5_vertex_attr){ 28, 40, 0 }; /* point size float */
				layout[0].stride = 44;
			}
			struct oa5_pipeline p;
			char pm[192];
			static struct oa5_prebaked pb;
			if (om_m8_pipeline_init(&p, f, vs, fs, 8, color, attr, layout, 0, OA5_COMPAT_VARMASK_WITH_POS, pm,
			        sizeof(pm)) != 0) {
				printf("fc-host: specialised: entries %u + %u format %u: %s\n", (unsigned)(vs - f->entries),
				       (unsigned)(fs - f->entries), fmts[k], pm);
				bad++;
				continue;
			}
			p.vs.code = (struct oa5_addr){ 0, 0, 0x100000 };
			p.fs.code = (struct oa5_addr){ 0, 0, 0x200000 };
			if (oa5_prebake(&p, &pb, NULL, NULL, pm, sizeof(pm)) != 0) {
				printf("fc-host: specialised: entries %u + %u: prebake: %s\n", (unsigned)(vs - f->entries),
				       (unsigned)(fs - f->entries), pm);
				bad++;
				continue;
			}
			nbake++;
			maxprog = pb.n > maxprog ? pb.n : maxprog;
			ok += !generic;
		}
	}
	fclose(vf);
	printf("fc-host: specialised pipelines (CA_DISABLE_GENERIC_SHADERS): %u/%u fixed_vert_lph_spc sets cached; "
	       "%u A1 fragment sets, %u of %u pipelines (BGRA8Unorm, RGBA16Float, source-over) link with their vertex set; "
	       "%u programs (with the generic pairs) prebaked, at most %u of %u dwords\n",
	       vcached, vspace, sets, ok, 2 * sets, nbake, maxprog, OA5_PROG_MAXDW);
	return bad || sets == 0 || ok != 2 * sets || vcached != vspace;
}

int
main(int argc, char **argv)
{
	if (argc > 1 && strcmp(argv[1], "--miss") == 0) {
		return miss_main(argc - 1, argv + 1);
	}
	if (argc != 4) {
		fprintf(stderr, "usage: fc-host CACHE DEFAULT.METALLIB VARIANTS\n");
		return 2;
	}
	size_t clen = 0, mlen = 0;
	void *cbuf = slurp(argv[1], &clen), *mbuf = slurp(argv[2], &mlen);
	struct osc_file f;
	struct om_mlib m;
	if (!cbuf || osc_open(&f, cbuf, clen) != 0 || !mbuf || om_mlib_open(&m, mbuf, mlen) != 0) {
		fprintf(stderr, "fc-host: cannot read %s or %s\n", argv[1], argv[2]);
		return 1;
	}
	static struct om_mlib_fn fns[MAXFN];
	unsigned nfn = 0;
	while (nfn < MAXFN && om_mlib_next(&m, &fns[nfn]) == 1) {
		nfn++;
	}
	FILE *vf = fopen(argv[3], "r");
	if (!vf) {
		fprintf(stderr, "fc-host: cannot read %s\n", argv[3]);
		return 1;
	}
	unsigned lines = 0, found = 0, bad = 0, maxn = 0;
	char ln[8192];
	while (fgets(ln, sizeof(ln), vf)) {
		char *hash = strchr(ln, '#');
		if (hash) {
			*hash = 0;
		}
		char *save = NULL, *tok = strtok_r(ln, " \t\n", &save);
		if (!tok) {
			continue;
		}
		lines++;
		const struct om_mlib_fn *fn = NULL;
		for (unsigned i = 0; i < nfn; i++) {
			if (strcmp(fns[i].name, tok) == 0) {
				fn = &fns[i];
			}
		}
		if (!fn || !fn->hash) {
			printf("line %u: %s: not in the metallib\n", lines, tok);
			bad++;
			continue;
		}
		struct osc_fc rec[64];
		unsigned nrec = 0;
		const char *why = NULL;
		int ok = 1;
		while (ok && (tok = strtok_r(NULL, " \t\n", &save))) {
			char *colon = strchr(tok, ':'), *eq = strchr(tok, '=');
			if (!colon || !eq || eq < colon) {
				printf("line %u: %s: expected name:type=value\n", lines, tok);
				ok = 0;
				break;
			}
			*colon = *eq = 0;
			unsigned t = 0;
			while (t < sizeof(types) / sizeof(types[0]) && strcmp(types[t].name, colon + 1) != 0) {
				t++;
			}
			if (t == sizeof(types) / sizeof(types[0])) {
				printf("line %u: %s: unknown type %s\n", lines, tok, colon + 1);
				ok = 0;
				break;
			}
			/* the bytes CA hands to setConstantValue:type:withName: (a 4-byte slot) */
			uint32_t v = (uint32_t)strtoul(eq + 1, NULL, 0);
			uint8_t data[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
			if (om_fc_add(fn, tok, 0, types[t].type, data, rec, 64, &nrec, &why) != 0) {
				printf("line %u: %s: om_fc_add: %s\n", lines, tok, why);
				ok = 0;
			}
		}
		if (!ok) {
			bad++;
			continue;
		}
		if (nrec > maxn) {
			maxn = nrec;
		}
		uint64_t d = osc_fc_digest(rec, nrec);
		const struct osc_entry *e = osc_find(&f, fn->hash, d);
		if (!e) {
			printf("line %u: %s: %u constants, digest %016llx: no cache entry\n", lines, fn->name, nrec,
			       (unsigned long long)d);
			bad++;
			continue;
		}
		unsigned n = 0;
		const struct osc_fc *ef = osc_fcs(&f, e, &n);
		int same = e->fc_digest == d && n == nrec;
		for (unsigned i = 0; same && i < nrec; i++) {
			unsigned j = 0;
			while (j < n && ef[j].id != rec[i].id) {
				j++;
			}
			same = j < n && ef[j].value == rec[i].value && ef[j].type == rec[i].type && (ef[j].flags & 1);
		}
		if (!same) {
			printf("line %u: %s: entry %u has other function-constant records\n", lines, fn->name,
			       (unsigned)(e - f.entries));
			bad++;
			continue;
		}
		found++;
	}
	fclose(vf);

	/* no constants: digest 0, the newFunctionWithName: entry */
	unsigned fixed = 0;
	for (unsigned i = 0; i < nfn; i++) {
		if (fns[i].hash && fns[i].cnst && osc_fc_digest(NULL, 0) == 0 && osc_find(&f, fns[i].hash, 0)) {
			fixed++;
		}
	}
	/* refusals */
	int refused = 0;
	for (unsigned i = 0; i < nfn; i++) {
		if (strcmp(fns[i].name, "fixed_frag_lph_cpf") == 0) {
			struct osc_fc rec[4];
			unsigned nrec = 0;
			const char *why = NULL;
			uint8_t one[8] = { 1 };
			refused += om_fc_add(&fns[i], "fc_no_such_constant", 0, 53, one, rec, 4, &nrec, &why) != 0;
			refused += om_fc_add(&fns[i], "fc_generic", 0, 30 /* Int2: 64 bits */, one, rec, 4, &nrec, &why) != 0;
			refused += nrec == 0;
		}
	}
	printf("fc-host: %u constant sets, %u found by (HASH, digest) with matching records (up to %u constants), "
	       "%u bad; %u functions with constants also have their no-constant entry; %d/3 refusals\n",
	       lines, found, maxn, bad, fixed, refused);
	if (generic_check(&f, fns, nfn, argv[3]) != 0) {
		bad++;
	}
	if (specialised_check(&f, fns, nfn, argv[3]) != 0) {
		bad++;
	}
	if (bad || !lines || refused != 3 || fixed == 0) {
		printf("fc-host: FAILED\n");
		return 1;
	}
	printf("fc-host: digest check passed\n");
	return 0;
}
