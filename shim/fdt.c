#include "fdt.h"

#define FDT_MAGIC	0xd00dfeed
#define TOK_BEGIN	1
#define TOK_END		2
#define TOK_PROP	3
#define TOK_NOP		4
#define TOK_DONE	9

/* byte-wise loads: the DTB may be read with the MMU off (Device memory) */
uint32_t fdt_be32(const void *p)
{
	const volatile uint8_t *b = p;
	return (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3];
}

static uint32_t hdr(uintptr_t dtb, int i) { return fdt_be32((const void *)(dtb + 4 * i)); }

int fdt_ok(uintptr_t dtb) { return dtb && hdr(dtb, 0) == FDT_MAGIC; }
uint32_t fdt_size(uintptr_t dtb) { return hdr(dtb, 1); }

static int streq(const char *a, const char *b)
{
	while (*a && *a == *b) a++, b++;
	return *a == *b;
}

/* does node name `n` match path component [c, c+len)? "memory" matches "memory@80000000" */
static int name_match(const char *n, const char *c, int len)
{
	int i = 0;
	for (; i < len; i++)
		if (n[i] != c[i]) return 0;
	return n[i] == 0 || n[i] == '@';
}

static uint32_t slen(const char *s) { uint32_t n = 0; while (s[n]) n++; return n; }

const void *fdt_prop(uintptr_t dtb, const char *path, const char *prop, uint32_t *len)
{
	if (!fdt_ok(dtb)) return 0;
	uintptr_t st = dtb + hdr(dtb, 2), strs = dtb + hdr(dtb, 3);
	uintptr_t p = st;

	/* split path into components */
	const char *comp[8]; int clen[8], nc = 0;
	for (const char *s = path; *s && nc < 8; ) {
		while (*s == '/') s++;
		if (!*s) break;
		comp[nc] = s;
		while (*s && *s != '/') s++;
		clen[nc] = (int)(s - comp[nc]);
		nc++;
	}

	int depth = -1, matched = -1;	/* matched = deepest depth whose name matches */
	for (;;) {
		uint32_t tok = fdt_be32((const void *)p); p += 4;
		if (tok == TOK_BEGIN) {
			const char *name = (const char *)p;
			p += (slen(name) + 4) & ~3u;
			depth++;
			if (depth == 0) matched = 0;
			else if (matched == depth - 1 && depth <= nc &&
				 name_match(name, comp[depth - 1], clen[depth - 1]))
				matched = depth;
		} else if (tok == TOK_END) {
			if (matched == depth) matched = depth - 1;
			depth--;
			if (depth < 0) return 0;
		} else if (tok == TOK_PROP) {
			uint32_t l = fdt_be32((const void *)p), no = fdt_be32((const void *)(p + 4));
			const void *val = (const void *)(p + 8);
			p += 8 + ((l + 3) & ~3u);
			if (matched == depth && depth == nc &&
			    streq((const char *)(strs + no), prop)) {
				if (len) *len = l;
				return val;
			}
		} else if (tok == TOK_NOP) {
			continue;
		} else {
			return 0;
		}
	}
}

/* Call cb(base, size, nomap) for each child of /reserved-memory that has a
 * static "reg" (2 address + 2 size cells, as on ocean). Returns the count. */
int fdt_reserved(uintptr_t dtb, void (*cb)(uint64_t base, uint64_t size, int nomap, void *ctx), void *ctx)
{
	if (!fdt_ok(dtb)) return -1;
	uintptr_t p = dtb + hdr(dtb, 2), strs = dtb + hdr(dtb, 3);
	int depth = -1, in_rm = 0, n = 0;
	const uint8_t *reg = 0; uint32_t reglen = 0; int nomap = 0;
	for (;;) {
		uint32_t tok = fdt_be32((const void *)p); p += 4;
		if (tok == TOK_BEGIN) {
			const char *name = (const char *)p;
			p += (slen(name) + 4) & ~3u;
			depth++;
			if (depth == 1)
				in_rm = name_match(name, "reserved-memory", 15);
			if (depth == 2 && in_rm) { reg = 0; reglen = 0; nomap = 0; }
		} else if (tok == TOK_END) {
			if (depth == 2 && in_rm && reg) {
				for (uint32_t i = 0; i + 16 <= reglen; i += 16) {
					uint64_t b = (uint64_t)fdt_be32(reg + i) << 32 | fdt_be32(reg + i + 4);
					uint64_t s = (uint64_t)fdt_be32(reg + i + 8) << 32 | fdt_be32(reg + i + 12);
					cb(b, s, nomap, ctx);
					n++;
				}
			}
			if (depth == 1) in_rm = 0;
			depth--;
			if (depth < 0) return n;
		} else if (tok == TOK_PROP) {
			uint32_t l = fdt_be32((const void *)p), no = fdt_be32((const void *)(p + 4));
			const uint8_t *val = (const uint8_t *)(p + 8);
			p += 8 + ((l + 3) & ~3u);
			if (depth == 2 && in_rm) {
				const char *pn = (const char *)(strs + no);
				if (streq(pn, "reg")) { reg = val; reglen = l; }
				else if (streq(pn, "no-map")) nomap = 1;
			}
		} else if (tok == TOK_NOP) {
			continue;
		} else {
			return n;
		}
	}
}
