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
 * SPDX-License-Identifier: MIT
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "m8core.h"
#include "ocean_shader_cache.h"

int om_fc_add(const struct om_mlib_fn *fn, const char *name, uint32_t index, uint32_t type, const void *data,
              struct osc_fc *rec, unsigned cap, unsigned *nrec, const char **why);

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

int
main(int argc, char **argv)
{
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
	if (bad || !lines || refused != 3 || fixed == 0) {
		printf("fc-host: FAILED\n");
		return 1;
	}
	printf("fc-host: digest check passed\n");
	return 0;
}
