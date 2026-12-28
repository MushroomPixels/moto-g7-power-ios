/*
 * OceanMetal M8: MTLLibrary / MTLFunction on the AOT shader cache.
 *
 * There is no compiler in the driver. A library is the metallib's function
 * list (names, TYPE, the HASH tag = SHA-256 of the function's wrapped
 * bitcode, and the per-function CNST table of function-constant names),
 * parsed by m8core.c. A function is bound to the cache entry with key
 * (HASH, function-constant digest) (docs/metal-shader-cache.md 3.4); a
 * function without an entry is still returned (Metal semantics: the
 * function exists), and pipeline creation then fails with the reason.
 *
 * A constant set without an entry (a miss) is logged once per set as a ready
 * mkcache.py --variants line (/dev/console and the miss file, om_fc_miss_log;
 * tools/metalsh/fc-misses.py makes the next variants file from it), and a
 * specialised set of CoreAnimation's fragment uber shader runs on the cached
 * generic set when that is correct (om_fc_fallback: render.c then binds the
 * FragmentShaderConfig as FS buffer 0). OCEANMETAL_FC_STRICT=1 turns the
 * fallback off. docs/metal-ca-variants.md section 8.
 *
 * The cache (build/metalsh/ocean-shaders.cache, made by
 * tools/metalsh/mkcache.py on the PC, never committed) is read once, from
 * $OCEANMETAL_SHADER_CACHE or OceanMetal.bundle/ocean-shaders.cache next to
 * the bundle's executable.
 *
 * Device methods: newDefaultLibrary, newDefaultLibraryWithBundle:error:,
 * newLibraryWithFile:error:, newLibraryWithURL:error:,
 * newLibraryWithData:error: (dispatch_data_t), newLibraryWithSource:...
 * (nil: no runtime compiler).
 * Library: functionNames, newFunctionWithName:,
 * newFunctionWithName:constantValues:error: (+ completionHandler:),
 * newFunctionWithDescriptor:error: (+ completionHandler:), type,
 * installName, label, device.
 * Function: name, functionType, device, label, options, the cache entry.
 *
 * The function-constant part of the cache key (om_fc_add + osc_fc_digest)
 * touches no Objective-C: with -DOM_FC_HOST only that part is compiled, for
 * the host check fc-host.c (the digests CoreAnimation's constant sets give
 * must be the ones mkcache.py wrote, docs/metal-ca-variants.md).
 *
 * SPDX-License-Identifier: MIT
 */
#ifdef OM_FC_HOST
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#define fc_lock_t int
#define fc_lock(l) ((void)(l))
#define fc_unlock(l) ((void)(l))
#define fc_progname() "fc-host"
#else
#include "runtime.h"
#include "om.h"
int64_t lseek(int fd, int64_t off, int whence);    /* as om_objc.h */
#define fc_lock_t os_unfair_lock
#define fc_lock(l) os_unfair_lock_lock(l)
#define fc_unlock(l) os_unfair_lock_unlock(l)
#define fc_progname() getprogname()
#endif
#include "m8core.h"

/* ------------------------------------------------------------ function constants (no ObjC) */

/* the value bits of one constant (docs/metal-shader-cache.md 3.4): the
 * scalars of om_fc_value, and vectors of 8- and 16-bit elements up to 32 bits
 * with element i at bit i * width (CoreAnimation's uchar3 fc_color_opcodes,
 * read as 3 bytes as Metal does) */
static int
fc_value_bits(uint32_t type, const void *data, uint32_t *out)
{
	const uint8_t *b = data;
	unsigned n = 0, w = 0;
	switch (type) {
	case 46: case 47: case 48: /* Char2..4 */
	case 50: case 51: case 52: /* UChar2..4 */
		n = type - (type >= 50 ? 48 : 44);
		w = 1;
		break;
	case 38: case 42: /* Short2, UShort2 */
	case 17:          /* Half2 */
		n = 2;
		w = 2;
		break;
	default:
		return om_fc_value(type, data, out);
	}
	uint32_t v = 0;
	for (unsigned i = 0; i < n * w; i++) {
		v |= (uint32_t)b[i] << (8 * i);
	}
	*out = v;
	return 0;
}

/* one MTLFunctionConstantValues entry of function FN into REC[*NREC]: by
 * NAME (resolved with FN's CNST table) or, when NAME is NULL, by INDEX; TYPE
 * is the MTLDataType the caller gave, DATA its value. A later value for the
 * same index replaces the earlier one. 0, or -1 with *WHY */
int
om_fc_add(const struct om_mlib_fn *fn, const char *name, uint32_t index, uint32_t type, const void *data,
          struct osc_fc *rec, unsigned cap, unsigned *nrec, const char **why)
{
	uint32_t val = 0, dtype = 0;
	if (name && om_mlib_fc_lookup(fn, name, &index, &dtype) != 0) {
		*why = "a named function constant is not declared by the function";
		return -1;
	}
	if (data == NULL || fc_value_bits(type, data, &val) != 0) {
		*why = "function constant of a type the cache cannot key (scalars, 8/16-bit vectors up to 32 bits)";
		return -1;
	}
	unsigned k = 0;
	while (k < *nrec && rec[k].id != index) {
		k++;
	}
	if (k == *nrec) {
		if (*nrec >= cap) {
			*why = "too many function constants";
			return -1;
		}
		(*nrec)++;
	}
	rec[k].id = (uint16_t)index;
	rec[k].type = (uint8_t)type;
	rec[k].flags = 1;
	rec[k].value = val;
	return 0;
}

/* ------------------------------------------------------------ misses: the log (no ObjC) */

/* the MTLDataType names of tools/metalsh/cavariants.py (TYPE_NAMES) */
static const char *
fc_type_name(uint32_t t)
{
	switch (t) {
	case 53: return "bool";
	case 45: return "char";
	case 46: return "char2";
	case 47: return "char3";
	case 48: return "char4";
	case 49: return "uchar";
	case 50: return "uchar2";
	case 51: return "uchar3";
	case 52: return "uchar4";
	case 37: return "short";
	case 38: return "short2";
	case 41: return "ushort";
	case 42: return "ushort2";
	case 29: return "int";
	case 33: return "uint";
	case 16: return "half";
	case 17: return "half2";
	case 3: return "float";
	default: return NULL;
	}
}

static unsigned
ap_s(char *b, unsigned n, unsigned cap, const char *s)
{
	for (; s && *s && n + 1 < cap; s++) {
		b[n++] = *s;
	}
	b[n < cap ? n : cap - 1] = 0;
	return n;
}

static unsigned
ap_u(char *b, unsigned n, unsigned cap, uint64_t v)
{
	char t[24];
	int i = 23;
	t[i] = 0;
	do {
		t[--i] = (char)('0' + v % 10);
		v /= 10;
	} while (v);
	return ap_s(b, n, cap, &t[i]);
}

static unsigned
ap_x(char *b, unsigned n, unsigned cap, uint64_t v, unsigned digits)
{
	char t[20];
	unsigned i = 0;
	int started = 0;
	for (int sh = 60; sh >= 0; sh -= 4) {
		unsigned d = (unsigned)(v >> sh) & 15;
		if (d || started || (unsigned)sh < 4 * digits) {
			t[i++] = "0123456789abcdef"[d];
			started = 1;
		}
	}
	t[i] = 0;
	return ap_s(b, n, cap, t);
}

static int
fc_streq(const char *a, const char *b)
{
	return a && b && strcmp(a, b) == 0;
}

/* One line of a tools/metalsh/mkcache.py --variants file for these records:
 * "<function> <name>:<type>=<value>..." sorted by name, vectors in 0x hex,
 * as cavariants.py format_line writes them (a constant the CNST table does
 * not name is written by its index). Returns the length (cut at CAP). */
unsigned
om_fc_variant_line(const struct om_mlib_fn *fn, const struct osc_fc *rec, unsigned nrec, char *buf, unsigned cap)
{
	const char *nm[64];
	unsigned ord[64], n = nrec < 64 ? nrec : 64;
	for (unsigned i = 0; i < n; i++) {
		uint32_t t;
		nm[i] = NULL;
		(void)om_mlib_fc_name(fn, rec[i].id, &nm[i], &t);
		ord[i] = i;
	}
	/* insertion sort by name (unnamed ones last, by index) */
	for (unsigned i = 1; i < n; i++) {
		unsigned k = ord[i], j = i;
		while (j > 0) {
			unsigned p = ord[j - 1];
			int gt = nm[p] && nm[k] ? strcmp(nm[p], nm[k]) > 0 : nm[k] ? 1 : nm[p] ? 0 : rec[p].id > rec[k].id;
			if (!gt) {
				break;
			}
			ord[j] = p;
			j--;
		}
		ord[j] = k;
	}
	unsigned o = ap_s(buf, 0, cap, fn->name);
	for (unsigned i = 0; i < n; i++) {
		const struct osc_fc *r = &rec[ord[i]];
		const char *tn = fc_type_name(r->type);
		o = ap_s(buf, o, cap, " ");
		o = nm[ord[i]] ? ap_s(buf, o, cap, nm[ord[i]]) : ap_u(buf, o, cap, r->id);
		if (tn) {
			o = ap_s(buf, o, cap, ":");
			o = ap_s(buf, o, cap, tn);
		}
		o = ap_s(buf, o, cap, "=");
		if (tn && tn[strlen(tn) - 1] >= '2' && tn[strlen(tn) - 1] <= '4') {
			o = ap_s(buf, o, cap, "0x");
			o = ap_x(buf, o, cap, r->value, 1);
		} else {
			o = ap_u(buf, o, cap, r->value);
		}
	}
	return o;
}

/* OCEANMETAL_FC_MISS_LOG, or the default: /private/var/tmp (= /tmp) is
 * mode 1777, so both root daemons and mobile processes can create and
 * append to it (the file is made 0666 by whoever creates it); empty: no file */
const char *
om_fc_miss_path(void)
{
	const char *p = getenv("OCEANMETAL_FC_MISS_LOG");
	return p ? p : "/private/var/tmp/oceanmetal-fc-misses.txt";
}

int
om_fc_strict(void)
{
	const char *s = getenv("OCEANMETAL_FC_STRICT");
	return s && s[0] && !(s[0] == '0' && s[1] == 0);
}

#define FC_SEEN 512
#define FC_MISS_FILE_MAX (4ll << 20)    /* the miss file is not appended to past 4 MB */
static fc_lock_t g_fc_seen_lock;
static struct {
	uint64_t fn, digest;
} g_fc_seen[FC_SEEN];
static unsigned g_nfc_seen;

#ifndef OM_FC_HOST
static void
fc_console(const char *line, unsigned n)
{
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);
	char pre[160];
	unsigned k = ap_s(pre, 0, sizeof(pre), "oceanmetal[");
	k = ap_u(pre, k, sizeof(pre), (uint64_t)getpid());
	k = ap_s(pre, k, sizeof(pre), " ");
	k = ap_s(pre, k, sizeof(pre), getprogname());
	k = ap_s(pre, k, sizeof(pre), "]: fc-miss: ");
	if (fd < 0 || write(fd, pre, k) != (ssize_t)k || write(fd, line, n) != (ssize_t)n) {
		/* sandboxed: the short form through os_log (the line can be longer than om_log's buffer) */
		om_log("fc-miss (no /dev/console; full line in the miss file): ", line);
	}
	if (fd >= 0) {
		(void)close(fd);
	}
}
#endif

/* Log one function-constant cache miss: once per (function, digest) in this
 * process. The line is a variants-file line plus a comment
 * "# fc-miss digest=<16 hex> <outcome> proc=<name>"; it goes to the miss file
 * (om_fc_miss_path) and, in the bundle, to /dev/console as
 * "oceanmetal[pid name]: fc-miss: <line>". tools/metalsh/fc-misses.py takes
 * either. Returns 1 when logged, 0 for a repeat. */
int
om_fc_miss_log(const struct om_mlib_fn *fn, const struct osc_fc *rec, unsigned nrec, uint64_t digest,
               const char *outcome)
{
	uint64_t key = 0xcbf29ce484222325ull;
	for (const char *p = fn->name; *p; p++) {
		key = (key ^ (uint8_t)*p) * 0x100000001b3ull;
	}
	for (unsigned i = 0; fn->hash && i < 32; i++) {
		key = (key ^ fn->hash[i]) * 0x100000001b3ull;
	}
	fc_lock(&g_fc_seen_lock);
	for (unsigned i = 0; i < g_nfc_seen && i < FC_SEEN; i++) {
		if (g_fc_seen[i].fn == key && g_fc_seen[i].digest == digest) {
			fc_unlock(&g_fc_seen_lock);
			return 0;
		}
	}
	if (g_nfc_seen >= FC_SEEN) {
		/* bounded: past FC_SEEN distinct misses the table could not deduplicate any more, and every
		 * repeat would be a console line and a miss-file line: stop logging (said once) */
		int first = g_nfc_seen == FC_SEEN;
		g_nfc_seen = FC_SEEN + 1;
		fc_unlock(&g_fc_seen_lock);
#ifndef OM_FC_HOST
		if (first) {
			om_log("fc-miss: more than 512 distinct misses in this process: no more are logged", NULL);
		}
#else
		(void)first;
#endif
		return 0;
	}
	g_fc_seen[g_nfc_seen].fn = key;
	g_fc_seen[g_nfc_seen++].digest = digest;
	fc_unlock(&g_fc_seen_lock);
	static char line[4096];       /* under the lock below */
	static fc_lock_t lock;
	fc_lock(&lock);
	unsigned n = om_fc_variant_line(fn, rec, nrec, line, sizeof(line) - 200);
	n = ap_s(line, n, sizeof(line), "  # fc-miss digest=");
	n = ap_x(line, n, sizeof(line), digest, 16);
	n = ap_s(line, n, sizeof(line), " ");
	n = ap_s(line, n, sizeof(line), outcome);
	n = ap_s(line, n, sizeof(line), " proc=");
	n = ap_s(line, n, sizeof(line), fc_progname());
	n = ap_s(line, n, sizeof(line), "\n");
	const char *path = om_fc_miss_path();
	if (path[0]) {
		int fd = open(path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0666);
		/* bounded: a crash-looping process appends its misses at every start */
		if (fd >= 0 && lseek(fd, 0, 2 /* SEEK_END */) > FC_MISS_FILE_MAX) {
			(void)close(fd);
			fd = -1;
		}
		if (fd >= 0) {
			int r = fchmod(fd, 0666);
			ssize_t w = write(fd, line, n);
			(void)r;
			(void)w;
			(void)close(fd);
		}
	}
#ifndef OM_FC_HOST
	fc_console(line, n);
#endif
	fc_unlock(&lock);
	return 1;
}

/* ------------------------------------------------------------ misses: the generic fallback (no ObjC) */

/*
 * CoreAnimation's fragment uber shader fixed_frag_lph_c{ph,pf} reads its
 * per-draw specification either from the function constants (fc_generic 0:
 * the static initialiser builds the FragmentShaderConfig from them) or, with
 * fc_generic 1, from FS buffer 0 ("config_buffer", 52 bytes): the body only
 * selects between the two pointers (docs/metal-ca-variants.md section 8). A
 * specialised set S that is not cached can therefore run on a cached generic
 * set G of fixed_frag_lph_cpf when the driver binds buffer 0 = the config S
 * would have built, G's remaining constants equal S's (or, for the fc_has_*
 * argument predicates, are a superset), and the arguments G declares but S
 * does not are bound the way S's shader would have seen them.
 */

enum { CF_BYTE, CF_BOOL, CF_VEC3, CF_MINUS1 };
static const struct {
	const char *name;
	uint8_t off, kind;
} fb_cfg[] = {
	/* FragmentShaderConfig::Image images[2] (16 bytes each) */
	{ "fc_image_function0", 0, CF_BYTE }, { "fc_coord_function0", 1, CF_BYTE }, { "fc_filter0", 2, CF_BYTE },
	{ "fc_color_opcodes0", 4, CF_VEC3 }, { "fc_color_inputs0", 8, CF_BYTE }, { "fc_color_opaque0", 9, CF_BOOL },
	{ "fc_plane_count0", 10, CF_BYTE }, { "fc_texcoord_count0", 11, CF_BYTE },
	{ "fc_memoryless_index0", 12, CF_MINUS1 },
	{ "fc_image_function1", 16, CF_BYTE }, { "fc_coord_function1", 17, CF_BYTE }, { "fc_filter1", 18, CF_BYTE },
	{ "fc_color_opcodes1", 20, CF_VEC3 }, { "fc_color_inputs1", 24, CF_BYTE }, { "fc_color_opaque1", 25, CF_BOOL },
	{ "fc_plane_count1", 26, CF_BYTE }, { "fc_texcoord_count1", 27, CF_BYTE },
	{ "fc_memoryless_index1", 28, CF_MINUS1 },
	/* the rest; byte 40 has_vertex_color is 0 in the specialised config */
	{ "fc_vertex_layout", 32, CF_BYTE }, { "fc_texture_function", 33, CF_BYTE },
	{ "fc_blend_function", 34, CF_BYTE }, { "fc_destination_function", 35, CF_BYTE },
	{ "fc_image_count", 36, CF_BYTE }, { "fc_dest_index", 37, CF_BYTE }, { "fc_dest_count", 38, CF_BYTE },
	{ "fc_noise_width", 39, CF_BYTE }, { "fc_clamp_color", 41, CF_BOOL }, { "fc_extended_range", 42, CF_BOOL },
	{ "fc_unbounded_range", 43, CF_BOOL }, { "fc_debug_xr", 44, CF_BOOL }, { "fc_has_premultiply", 45, CF_BOOL },
	{ "fc_has_hdr_scale", 46, CF_BOOL }, { "fc_has_edr_factor", 47, CF_BOOL }, { "fc_has_lut_tex", 48, CF_BOOL },
};
#define FB_NCFG (sizeof(fb_cfg) / sizeof(fb_cfg[0]))

/* the substitute's FS constant-buffer arguments other than config_buffer and
 * uniforms: the fc_has_* that declares them (an undeclared one is a qNaN
 * constant in the specialised shader, unused_* in ogl_metal_uber) */
static const struct {
	const char *arg, *has;
} fb_bufs[] = {
	{ "lod_bias", "fc_has_lod_bias" }, { "noise_scale", "fc_has_noise_scale" },
	{ "ycbcr_matrix", "fc_has_ycbcr_matrix" }, { "colorP", "fc_has_color_params" },
};

/* request value of constant NAME (by the request function's CNST table) */
static int
req_value(const struct om_mlib_fn *req, const struct osc_fc *rec, unsigned nrec, const char *name, uint32_t *v)
{
	uint32_t idx, t;
	if (om_mlib_fc_lookup(req, name, &idx, &t) != 0) {
		return -1;
	}
	for (unsigned i = 0; i < nrec; i++) {
		if (rec[i].id == idx) {
			*v = rec[i].value;
			return 0;
		}
	}
	return -1;
}

static int
starts(const char *s, const char *p)
{
	size_t n = strlen(p);
	return strlen(s) >= n && memcmp(s, p, n) == 0;
}

static int
in_cfg(const char *name)
{
	for (unsigned k = 0; k < FB_NCFG; k++) {
		if (fc_streq(fb_cfg[k].name, name)) {
			return 1;
		}
	}
	return 0;
}

/* Choose the fallback for request REQ (a function of library FNS) with
 * constants REC: 0 and *OUT, or -1 with *WHY (then the miss fails as before).
 * Conditions (all of them; docs/metal-ca-variants.md section 8):
 *  - REQ is fixed_frag_lph_cph or fixed_frag_lph_cpf and the library has
 *    fixed_frag_lph_cpf (the substitute; CA's own get_generic uses it);
 *  - every constant REQ declares is set, fc_generic = 0, and the constants
 *    that only feed the config are the known 34 (fb_cfg);
 *  - fc_attachment_count = 1, fc_dest_index = 0, fc_memoryless_index0/1 = 0
 *    (the generic set writes dest_0..count-1; only count 1 is the same
 *    output set as the specialised one);
 *  - a cached entry of the substitute with fc_generic = 1 whose other
 *    constants equal REQ's, except the fc_has_* that may be 1 where REQ has 0
 *    (fewest such extras wins) and fc_vertex_layout (no effect when generic);
 *  - every argument of that entry is known: config_buffer, uniforms, the
 *    fb_bufs buffers, the two device buffers, textures named by an fc_has_*,
 *    samplers, the four texcoord varyings and color, builtins. */
int
om_fc_fallback(const struct osc_file *c, const struct om_mlib_fn *fns, unsigned nfn, const struct om_mlib_fn *req,
               const struct osc_fc *rec, unsigned nrec, struct om_fc_fallback *out, const char **why)
{
	memset(out, 0, sizeof(*out));
	out->config_buffer = -1;
	if (!fc_streq(req->name, "fixed_frag_lph_cph") && !fc_streq(req->name, "fixed_frag_lph_cpf")) {
		*why = "no fallback: only CoreAnimation's fixed_frag_lph_c{ph,pf} has a generic form";
		return -1;
	}
	const struct om_mlib_fn *sub = NULL;
	for (unsigned i = 0; i < nfn; i++) {
		if (fc_streq(fns[i].name, "fixed_frag_lph_cpf") && fns[i].hash && fns[i].cnst) {
			sub = &fns[i];
		}
	}
	if (sub == NULL) {
		*why = "no fallback: the library has no fixed_frag_lph_cpf";
		return -1;
	}
	/* every declared constant set, by a name we know */
	if (nrec != om_mlib_fc_count(req)) {
		*why = "no fallback: the set does not give every constant the function declares";
		return -1;
	}
	for (unsigned i = 0; i < nrec; i++) {
		const char *nm;
		uint32_t t;
		if (om_mlib_fc_name(req, rec[i].id, &nm, &t) != 0) {
			*why = "no fallback: a constant index the function does not declare";
			return -1;
		}
	}
	uint32_t v;
	static const struct {
		const char *name;
		uint32_t value;
	} need[] = { { "fc_generic", 0 }, { "fc_attachment_count", 1 }, { "fc_dest_index", 0 },
		     { "fc_memoryless_index0", 0 }, { "fc_memoryless_index1", 0 } };
	for (unsigned k = 0; k < sizeof(need) / sizeof(need[0]); k++) {
		if (req_value(req, rec, nrec, need[k].name, &v) != 0 || v != need[k].value) {
			*why = "no fallback: needs fc_generic 0, fc_attachment_count 1, fc_dest_index 0, no memoryless input";
			return -1;
		}
	}
	/* the cached generic sets of the substitute */
	const struct osc_entry *best = NULL;
	unsigned best_extra = ~0u;
	for (uint32_t i = 0; i < c->h->entry_count; i++) {
		const struct osc_entry *e = &c->entries[i];
		if (memcmp(e->func_hash, sub->hash, 32) != 0 || e->fc_digest == 0 || e->stage != OSC_STAGE_FRAGMENT) {
			continue;
		}
		unsigned n = 0, extra = 0, ok = 1, generic = 0;
		const struct osc_fc *f = osc_fcs(c, e, &n);
		for (unsigned k = 0; ok && k < n; k++) {
			const char *nm;
			uint32_t t;
			if (om_mlib_fc_name(sub, f[k].id, &nm, &t) != 0) {
				ok = 0;
			} else if (fc_streq(nm, "fc_generic")) {
				generic = f[k].value == 1;
			} else if (fc_streq(nm, "fc_vertex_layout")) {
				/* with fc_generic 1 it has no effect: it feeds only the specialised
				 * config (the generic shader reads layout from config_buffer) and
				 * has_point_coord, which fc_generic forces on */
				continue;
			} else if (req_value(req, rec, nrec, nm, &v) != 0) {
				ok = 0;
			} else if (starts(nm, "fc_has_")) {
				ok = f[k].value >= v;
				extra += f[k].value > v;
			} else {
				ok = f[k].value == v;
			}
		}
		/* each request constant that does not only feed the config must be in the set */
		for (unsigned k = 0; ok && k < nrec; k++) {
			const char *nm;
			uint32_t t, id;
			if (om_mlib_fc_name(req, rec[k].id, &nm, &t) != 0 || fc_streq(nm, "fc_generic") || in_cfg(nm)) {
				continue;
			}
			unsigned j = 0;
			while (j < n && !(om_mlib_fc_lookup(sub, nm, &id, &t) == 0 && f[j].id == id)) {
				j++;
			}
			ok = j < n;
		}
		if (ok && generic && extra < best_extra) {
			best = e;
			best_extra = extra;
		}
	}
	if (best == NULL) {
		*why = "no fallback: no cached generic fixed_frag_lph_cpf set with the same fixed constants";
		return -1;
	}
	out->entry = best;
	out->extra = best_extra;
	/* buffer 0: the FragmentShaderConfig the specialised static initialiser builds */
	for (unsigned k = 0; k < FB_NCFG; k++) {
		if (req_value(req, rec, nrec, fb_cfg[k].name, &v) != 0) {
			*why = "no fallback: a config constant is missing";
			return -1;
		}
		uint8_t *d = &out->config[fb_cfg[k].off];
		switch (fb_cfg[k].kind) {
		case CF_BOOL:
			d[0] = v != 0;
			break;
		case CF_VEC3:
			d[0] = (uint8_t)v, d[1] = (uint8_t)(v >> 8), d[2] = (uint8_t)(v >> 16);
			break;
		case CF_MINUS1:
			d[0] = (uint8_t)(v - 1);
			break;
		default:
			d[0] = (uint8_t)v;
		}
	}
	/* the substitute's arguments */
	uint32_t tc0 = 0, tc1 = 0;
	(void)req_value(req, rec, nrec, "fc_texcoord_count0", &tc0);
	(void)req_value(req, rec, nrec, "fc_texcoord_count1", &tc1);
	unsigned nb = 0, nun = 0;
	const struct osc_binding *b = osc_bindings(c, best, &nb);
	for (unsigned i = 0; i < nb; i++) {
		const char *an = osc_str(c, b[i].name), *vn = osc_str(c, b[i].varying);
		if (b[i].flags & (OSC_BF_UNUSED | OSC_BF_OUTPUT | OSC_BF_PREDICATED_OFF)) {
			continue;
		}
		switch (b[i].kind) {
		case OSC_B_BUFFER_CONSTANT: {
			if (b[i].index < 0 || b[i].index >= 31) {
				*why = "no fallback: a buffer argument without an index";
				return -1;
			}
			if (fc_streq(an, "config_buffer")) {
				out->config_buffer = (int8_t)b[i].index;
				continue;
			}
			if (fc_streq(an, "uniforms")) {
				continue;
			}
			unsigned k = 0;
			while (k < sizeof(fb_bufs) / sizeof(fb_bufs[0]) && !fc_streq(fb_bufs[k].arg, an)) {
				k++;
			}
			if (k == sizeof(fb_bufs) / sizeof(fb_bufs[0]) || req_value(req, rec, nrec, fb_bufs[k].has, &v) != 0) {
				*why = "no fallback: the generic shader has a constant buffer argument of unknown meaning";
				return -1;
			}
			if (!v) {
				const char *ty = osc_str(c, b[i].type);
				out->nan_buffers |= 1u << b[i].index;
				if (starts(ty, "half")) {
					out->nan_half |= 1u << b[i].index;
				}
			}
			continue;
		}
		case OSC_B_BUFFER_DEVICE:
			/* the specialised shader has a null pointer there and dereferences it only
			 * where the config says the table is used, as the generic one does */
			if (fc_streq(an, "gamma_luts") || fc_streq(an, "asg_77_weights")) {
				continue;
			}
			*why = "no fallback: the generic shader has a device buffer argument of unknown meaning";
			return -1;
		case OSC_B_TEXTURE: {
			char hn[64];
			unsigned o = ap_s(hn, 0, sizeof(hn), "fc_has_");
			(void)ap_s(hn, o, sizeof(hn), starts(an, "img_tex_") ? "image_" : an);
			if (starts(an, "img_tex_")) {
				(void)ap_s(hn, (unsigned)strlen(hn), sizeof(hn), an + 8);
			}
			if (b[i].index < 0 || b[i].index >= 31 || req_value(req, rec, nrec, hn, &v) != 0) {
				*why = "no fallback: the generic shader has a texture argument of unknown meaning";
				return -1;
			}
			if (!v) {
				out->null_textures |= 1u << b[i].index; /* the specialised one has the null texture */
			}
			continue;
		}
		case OSC_B_FRAGMENT_INPUT: {
			static const char *const tc[4] = { "generated(10texcoord0ADv2_f)", "generated(10texcoord1ADv2_f)",
				"generated(10texcoord0BDv2_f)", "generated(10texcoord1BDv2_f)" };
			/* vry_has_texcoord{0,1}{A,B}: count != 0 for A, count > 1 for B */
			int used[4] = { tc0 != 0, tc1 != 0, tc0 > 1, tc1 > 1 };
			if (fc_streq(vn, "generated(5colorDv4_Dh)")) {
				continue;
			}
			unsigned k = 0;
			while (k < 4 && !fc_streq(vn, tc[k])) {
				k++;
			}
			if (k == 4) {
				*why = "no fallback: the generic shader reads a varying of unknown meaning";
				return -1;
			}
			if (!used[k] && nun < 4) {
				out->unlinked_ok[nun++] = vn;
			}
			continue;
		}
		case OSC_B_SAMPLER:
		case OSC_B_POSITION_IN:
		case OSC_B_POINT_COORD:
		case OSC_B_RENDER_TARGET_IN:
		case OSC_B_FRONT_FACING:
			continue;
		default:
			*why = "no fallback: the generic shader has an argument of an unexpected kind";
			return -1;
		}
	}
	out->unlinked_ok[nun] = NULL;
	if (out->config_buffer < 0) {
		*why = "no fallback: the generic entry has no config_buffer argument";
		return -1;
	}
	return 0;
}

#ifndef OM_FC_HOST
#include "m8.h"
#include "om_objc.h"

#define NOTE(self, cmd) om_note(ORIG_IMPL, (self), (cmd), NULL, NULL)

/* ------------------------------------------------------------ helpers */

id
om_nsstring(const char *s)
{
	return ((id (*)(Class, SEL, const char *))objc_msgSend)(objc_getClass("NSString"), S_("stringWithUTF8String:"),
	    s ? s : "");
}

const char *
om_cstring(id s)
{
	return s ? ((const char *(*)(id, SEL))objc_msgSend)(s, S_("UTF8String")) : NULL;
}

/* autoreleased NSError, domain "OceanMetal", localizedDescription "WHAT: DETAIL" */
id
om_nserror(const char *what, const char *detail)
{
	char buf[400];
	unsigned n = 0;
	for (const char *p = what; p && *p && n < sizeof(buf) - 1; p++) {
		buf[n++] = *p;
	}
	for (const char *p = ": "; detail && *p && n < sizeof(buf) - 1; p++) {
		buf[n++] = *p;
	}
	for (const char *p = detail; p && *p && n < sizeof(buf) - 1; p++) {
		buf[n++] = *p;
	}
	buf[n] = 0;
	id info = ((id (*)(Class, SEL, id, id))objc_msgSend)(objc_getClass("NSDictionary"),
	    S_("dictionaryWithObject:forKey:"), om_nsstring(buf), OCEAN_CFSTR("NSLocalizedDescription"));
	return ((id (*)(Class, SEL, id, long, id))objc_msgSend)(objc_getClass("NSError"),
	    S_("errorWithDomain:code:userInfo:"), OCEAN_CFSTR("OceanMetal"), 1L, info);
}

static void
log3(const char *a, const char *b, const char *c)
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

static void
copy_str(char *dst, unsigned cap, const char *a, const char *b)
{
	unsigned n = 0;
	for (; a && *a && n < cap - 1; a++) {
		dst[n++] = *a;
	}
	for (; b && *b && n < cap - 1; b++) {
		dst[n++] = *b;
	}
	dst[n] = 0;
}

/* whole file into a malloc'd buffer (16-byte aligned) */
static uint8_t *
slurp(const char *path, size_t *len)
{
	int fd = open(path, 0 /* O_RDONLY */);
	if (fd < 0) {
		return NULL;
	}
	int64_t sz = lseek(fd, 0, OM_SEEK_END);
	uint8_t *b = NULL;
	if (sz > 0 && sz < (256ll << 20) && lseek(fd, 0, OM_SEEK_SET) == 0) {
		b = malloc((size_t)sz + 1);
	}
	size_t got = 0;
	while (b && got < (size_t)sz) {
		ssize_t r = read(fd, b + got, (size_t)sz - got);
		if (r <= 0) {
			free(b);
			b = NULL;
			break;
		}
		got += (size_t)r;
	}
	(void)close(fd);
	if (b) {
		*len = got;
	}
	return b;
}

/* ------------------------------------------------------------ the cache */

static os_unfair_lock g_cache_lock;
static int g_cache_tried;
static struct osc_file g_cache;
static int g_cache_ok;

const struct osc_file *
om_shader_cache(void)
{
	os_unfair_lock_lock(&g_cache_lock);
	if (!g_cache_tried) {
		g_cache_tried = 1;
		char path[1024];
		const char *env = getenv("OCEANMETAL_SHADER_CACHE");
		if (env && env[0]) {
			copy_str(path, sizeof(path), env, NULL);
		} else {
			Dl_info di;
			path[0] = 0;
			if (dladdr((const void *)om_shader_cache, &di) && di.dli_fname) {
				copy_str(path, sizeof(path), di.dli_fname, NULL);
				unsigned slash = 0;
				for (unsigned i = 0; path[i]; i++) {
					if (path[i] == '/') {
						slash = i;
					}
				}
				path[slash] = 0;
				char dir[1024];
				copy_str(dir, sizeof(dir), path, NULL);
				copy_str(path, sizeof(path), dir, "/ocean-shaders.cache");
			}
		}
		size_t len = 0;
		uint8_t *b = path[0] ? slurp(path, &len) : NULL;
		if (b == NULL) {
			log3("shader cache: cannot read ", path[0] ? path : "(no path)",
			    ": no shaders (every pipeline with functions will fail)");
		} else if (osc_open(&g_cache, b, len) != 0 || g_cache.h->gpu_id != 506) {
			log3("shader cache: ", path, ": not a valid version-1 cache for gpu 506: ignored");
			free(b);
		} else {
			g_cache_ok = 1;
			struct line l;
			line_begin(&l);
			put_s(&l, "shader cache: ");
			put_s(&l, path);
			put_s(&l, ": ");
			put_u(&l, g_cache.h->entry_count);
			put_s(&l, " entries, ");
			put_u(&l, g_cache.h->lib_count);
			put_s(&l, " libraries, ");
			put_u(&l, len);
			put_s(&l, " bytes");
			line_emit(&l);
		}
	}
	os_unfair_lock_unlock(&g_cache_lock);
	return g_cache_ok ? &g_cache : NULL;
}

/* ------------------------------------------------------------ classes */

enum { L_LIB, L_FN, L_N };
static const char *const l_name[L_N] = { "OceanMTLLibrary", "OceanMTLFunction" };
static Class g_lcls[L_N];
static long g_livoff[L_N];
static id g_dev;                /* set at the first library (not retained) */

struct om_lib {
	uint8_t *data;          /* private copy of the metallib */
	size_t size;
	uint32_t nfn;
	struct om_mlib_fn *fn;
	id label, path;
};

struct om_fn {
	id lib;                 /* retained (owns the name/hash/CNST memory) */
	uint32_t index;
	id name;
	uint64_t digest;
	const struct osc_entry *entry;
	const char *why;
	struct om_fc_fallback *fb;      /* the entry is a generic stand-in (malloc'd), or NULL */
	id label;
};

static void *
LST(id o, int k)
{
	if (o == NULL || object_getClass(o) != g_lcls[k]) {
		return NULL;
	}
	return *(void **)((char *)o + g_livoff[k]);
}

static id
l_create(int k, void *state)
{
	id o = m_id(m_id((id)g_lcls[k], "alloc"), "init");
	if (o) {
		*(void **)((char *)o + g_livoff[k]) = state;
	}
	return o;
}

int
om_is_function(id fn)
{
	return LST(fn, L_FN) != NULL;
}

const struct osc_entry *
om_function_entry(id fn, const char **why)
{
	struct om_fn *f = LST(fn, L_FN);
	if (f == NULL) {
		*why = "not an OceanMTLFunction";
		return NULL;
	}
	*why = f->why;
	return f->entry;
}

const struct om_fc_fallback *
om_function_fallback(id fn)
{
	struct om_fn *f = LST(fn, L_FN);
	return f ? f->fb : NULL;
}

/* ------------------------------------------------------------ library */

/* Takes ownership of DATA (malloc'd). +1 library or NULL with *error. */
static id
lib_new(uint8_t *data, size_t size, const char *what, id *error)
{
	if (error) {
		*error = NULL;
	}
	struct om_mlib m;
	if (om_mlib_open(&m, data, size) != 0) {
		log3("newLibrary: ", what, ": not a metallib (MTLB): nil");
		free(data);
		if (error) {
			*error = om_nserror("not a metallib", what);
		}
		return NULL;
	}
	struct om_lib *L = calloc(1, sizeof(*L));
	struct om_mlib_fn *fns = m.count ? calloc(m.count, sizeof(*fns)) : NULL;
	if (L == NULL || (m.count && fns == NULL)) {
		free(L);
		free(fns);
		free(data);
		return NULL;
	}
	uint32_t n = 0, cached = 0;
	int r;
	while (n < m.count && (r = om_mlib_next(&m, &fns[n])) == 1) {
		n++;
	}
	if (n < m.count) {
		log3("newLibrary: ", what, ": malformed function list: nil");
		free(L);
		free(fns);
		free(data);
		if (error) {
			*error = om_nserror("malformed metallib function list", what);
		}
		return NULL;
	}
	const struct osc_file *c = om_shader_cache();
	for (uint32_t i = 0; c && i < n; i++) {
		if (fns[i].hash && osc_find(c, fns[i].hash, 0)) {
			cached++;
		}
	}
	L->data = data;
	L->size = size;
	L->nfn = n;
	L->fn = fns;
	struct line l;
	line_begin(&l);
	put_s(&l, "newLibrary: ");
	put_s(&l, what);
	put_s(&l, ": ");
	put_u(&l, n);
	put_s(&l, " functions, ");
	put_u(&l, cached);
	put_s(&l, " in the shader cache (without function constants)");
	line_emit(&l);
	id o = l_create(L_LIB, L);
	if (o == NULL) {
		free(fns);
		free(data);
		free(L);
	}
	return o;
}

static id
lib_from_path(const char *path, id *error)
{
	size_t len = 0;
	uint8_t *b = path ? slurp(path, &len) : NULL;
	if (b == NULL) {
		log3("newLibrary: cannot read ", path ? path : "(nil path)", ": nil");
		if (error) {
			*error = om_nserror("cannot read the metallib", path ? path : "(nil)");
		}
		return NULL;
	}
	id o = lib_new(b, len, path, error);
	struct om_lib *L = LST(o, L_LIB);
	if (L) {
		m_set(&L->path, om_nsstring(path));
	}
	return o;
}

static id
dev_newLibraryWithFile(id self, SEL _cmd, id path, id *error)
{
	NOTE(self, _cmd);
	g_dev = self;
	return lib_from_path(om_cstring(path), error);
}

static id
dev_newLibraryWithURL(id self, SEL _cmd, id url, id *error)
{
	NOTE(self, _cmd);
	g_dev = self;
	return lib_from_path(om_cstring(m_id(url, "path")), error);
}

static id
dev_newLibraryWithData(id self, SEL _cmd, dispatch_data_t data, id *error)
{
	NOTE(self, _cmd);
	g_dev = self;
	const void *p = NULL;
	size_t n = 0;
	dispatch_data_t map = data ? dispatch_data_create_map(data, &p, &n) : NULL;
	uint8_t *copy = map && n ? malloc(n) : NULL;
	if (copy) {
		memcpy(copy, p, n);
	}
	if (map) {
		dispatch_release(map);
	}
	if (copy == NULL) {
		if (error) {
			*error = om_nserror("newLibraryWithData:", "empty or unreadable dispatch_data");
		}
		return NULL;
	}
	return lib_new(copy, n, "(dispatch_data)", error);
}

static id
lib_default(id bundle, id *error)
{
	id path = bundle ? ((id (*)(id, SEL, id, id))objc_msgSend)(bundle, S_("pathForResource:ofType:"),
	    OCEAN_CFSTR("default"), OCEAN_CFSTR("metallib")) : NULL;
	if (path == NULL) {
		om_log("newDefaultLibrary: the bundle has no default.metallib: ", "nil");
		if (error) {
			*error = om_nserror("no default.metallib in the bundle", NULL);
		}
		return NULL;
	}
	return lib_from_path(om_cstring(path), error);
}

static id
dev_newDefaultLibrary(id self, SEL _cmd)
{
	NOTE(self, _cmd);
	g_dev = self;
	return lib_default(m_id((id)objc_getClass("NSBundle"), "mainBundle"), NULL);
}

static id
dev_newDefaultLibraryWithBundle(id self, SEL _cmd, id bundle, id *error)
{
	NOTE(self, _cmd);
	g_dev = self;
	return lib_default(bundle, error);
}

static id
dev_newLibraryWithSource(id self, SEL _cmd, id src, id opts, id *error)
{
	(void)src;
	(void)opts;
	NOTE(self, _cmd);
	om_log("newLibraryWithSource:options:error: no runtime compiler in OceanMetal: ", "nil");
	if (error) {
		*error = om_nserror("newLibraryWithSource:", "OceanMetal has no runtime compiler (AOT shader cache only)");
	}
	return NULL;
}

static id
lib_functionNames(id self, SEL _cmd)
{
	NOTE(self, _cmd);
	struct om_lib *L = LST(self, L_LIB);
	id arr = m_id((id)objc_getClass("NSMutableArray"), "array");
	for (uint32_t i = 0; L && arr && i < L->nfn; i++) {
		(void)m_id_id(arr, "addObject:", om_nsstring(L->fn[i].name));
	}
	return arr;
}

static uint64_t lib_type(id self, SEL _cmd) { NOTE(self, _cmd); return 0; /* MTLLibraryTypeExecutable */ }
static id lib_installName(id self, SEL _cmd) { NOTE(self, _cmd); return NULL; }

/* function-constant records of CV for function FN; -1 with *why */
static int
fc_records(const struct om_mlib_fn *fn, id cv, struct osc_fc *rec, unsigned cap, unsigned *nrec, const char **why)
{
	*nrec = 0;
	if (cv == NULL) {
		return 0;
	}
	if (!m_responds(cv, "newIndexedConstantArray") || !m_responds(cv, "newNamedConstantArray")) {
		*why = "MTLFunctionConstantValues without newIndexedConstantArray/newNamedConstantArray";
		return -1;
	}
	for (int named = 0; named < 2; named++) {
		id arr = m_id(cv, named ? "newNamedConstantArray" : "newIndexedConstantArray"); /* +1 */
		uint64_t cnt = m_u64(arr, "count");
		for (uint64_t i = 0; i < cnt; i++) {
			id v = m_id_u64(arr, "objectAtIndex:", i);
			uint32_t type = (uint32_t)m_u64(v, "dataType");
			const void *data = ((const void *(*)(id, SEL))objc_msgSend)(v, S_("data"));
			const char *nm = named ? om_cstring(m_id(v, "name")) : NULL;
			uint32_t index = named ? 0 : (uint32_t)m_u64(v, "index");
			if ((named && nm == NULL) || om_fc_add(fn, nm, index, type, data, rec, cap, nrec, why) != 0) {
				if (named && nm == NULL) {
					*why = "a named function constant without a name";
				}
				objc_release(arr);
				return -1;
			}
		}
		if (arr) {
			objc_release(arr);
		}
	}
	return 0;
}

/* a set without a cache entry: the generic stand-in unless OCEANMETAL_FC_STRICT
 * (F->entry, F->fb), and the miss line (once per set and process) */
static void
fc_miss(struct om_fn *F, const struct osc_file *c, const struct om_lib *L, const struct om_mlib_fn *fn,
        const struct osc_fc *rec, unsigned nrec, const char **why)
{
	struct om_fc_fallback fb;
	const char *fwhy = "no fallback: OCEANMETAL_FC_STRICT is set";
	char outcome[160];
	unsigned n;
	if (!om_fc_strict() && om_fc_fallback(c, L->fn, L->nfn, fn, rec, nrec, &fb, &fwhy) == 0 &&
	    (F->fb = malloc(sizeof(fb))) != NULL) {
		memcpy(F->fb, &fb, sizeof(fb));
		F->entry = fb.entry;
		*why = NULL;
		n = ap_s(outcome, 0, sizeof(outcome), "fallback=generic-entry-");
		n = ap_u(outcome, n, sizeof(outcome), (uint64_t)(fb.entry - c->entries));
	} else {
		n = ap_s(outcome, 0, sizeof(outcome), fwhy);
	}
	(void)n;
	(void)om_fc_miss_log(fn, rec, nrec, F->digest, outcome);
}

/* +1 function or NULL (name not in the library) */
static id
fn_new(id libobj, id name, id cv, id *error)
{
	if (error) {
		*error = NULL;
	}
	struct om_lib *L = LST(libobj, L_LIB);
	const char *nm = om_cstring(name);
	if (L == NULL || nm == NULL) {
		return NULL;
	}
	uint32_t i = 0;
	while (i < L->nfn && strcmp(L->fn[i].name, nm) != 0) {
		i++;
	}
	if (i == L->nfn) {
		log3("newFunctionWithName: ", nm, ": not in the library: nil");
		if (error) {
			*error = om_nserror("function not found in the library", nm);
		}
		return NULL;
	}
	struct om_fn *F = calloc(1, sizeof(*F));
	if (F == NULL) {
		return NULL;
	}
	const struct om_mlib_fn *fn = &L->fn[i];
	struct osc_fc rec[64];
	unsigned nrec = 0;
	const char *why = NULL;
	if (fc_records(fn, cv, rec, 64, &nrec, &why) == 0) {
		F->digest = osc_fc_digest(rec, nrec);
		const struct osc_file *c = om_shader_cache();
		if (c == NULL) {
			why = "no shader cache";
		} else if (fn->hash == NULL) {
			why = "the metallib function has no HASH tag";
		} else {
			F->entry = osc_find(c, fn->hash, F->digest);
			if (F->entry == NULL) {
				why = nrec ? "no cache entry for this function-constant set (mkcache.py --variants)"
				           : "not in the shader cache (not compiled by mkcache.py)";
			}
			if (F->entry == NULL && nrec) {
				fc_miss(F, c, L, fn, rec, nrec, &why);
			}
		}
	}
	F->why = why;
	F->index = i;
	F->lib = objc_retain(libobj);
	m_set(&F->name, name);
	struct line l;
	line_begin(&l);
	put_s(&l, "newFunction: ");
	put_s(&l, nm);
	put_s(&l, " type ");
	put_u(&l, fn->type);
	put_s(&l, ", ");
	put_u(&l, nrec);
	put_s(&l, " constants, digest ");
	put_x(&l, F->digest);
	if (F->entry) {
		put_s(&l, F->fb ? ": NO cache entry, generic fallback: cache entry " : ": cache entry ");
		put_u(&l, (uint64_t)(F->entry - om_shader_cache()->entries));
		put_s(&l, " (");
		put_u(&l, F->entry->instrs_count);
		put_s(&l, " instructions)");
	} else {
		put_s(&l, ": NO cache entry: ");
		put_s(&l, why);
	}
	line_emit(&l);
	return l_create(L_FN, F);
}

static id lib_newFunctionWithName(id self, SEL _cmd, id name) { NOTE(self, _cmd); return fn_new(self, name, NULL, NULL); }

static id
lib_newFunctionWithNameCV(id self, SEL _cmd, id name, id cv, id *error)
{
	NOTE(self, _cmd);
	return fn_new(self, name, cv, error);
}

static void
call_fn_handler(void *block, id fn, id err)
{
	if (block) {
		((void (*)(void *, id, id))((struct om_block_lit *)block)->invoke)(block, fn, err);
	}
	if (fn) {
		objc_release(fn);
	}
}

static void
lib_newFunctionWithNameCVHandler(id self, SEL _cmd, id name, id cv, void *block)
{
	NOTE(self, _cmd);
	id err = NULL;
	id fn = fn_new(self, name, cv, &err);
	call_fn_handler(block, fn, err);
}

static id
lib_newFunctionWithDescriptor(id self, SEL _cmd, id desc, id *error)
{
	NOTE(self, _cmd);
	return fn_new(self, m_id(desc, "name"), m_id(desc, "constantValues"), error);
}

static void
lib_newFunctionWithDescriptorHandler(id self, SEL _cmd, id desc, void *block)
{
	NOTE(self, _cmd);
	id err = NULL;
	id fn = fn_new(self, m_id(desc, "name"), m_id(desc, "constantValues"), &err);
	call_fn_handler(block, fn, err);
}

static void
lib_dealloc(id self, SEL _cmd)
{
	(void)_cmd;
	struct om_lib *L = LST(self, L_LIB);
	if (L) {
		m_set(&L->label, NULL);
		m_set(&L->path, NULL);
		free(L->fn);
		free(L->data);
		free(L);
	}
	struct objc_super sup = { self, objc_getClass("NSObject") };
	((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, S_("dealloc"));
}

/* ------------------------------------------------------------ function */

static id fn_name(id self, SEL _cmd) { NOTE(self, _cmd); struct om_fn *F = LST(self, L_FN); return F ? F->name : NULL; }

static uint64_t
fn_functionType(id self, SEL _cmd)
{
	NOTE(self, _cmd);
	struct om_fn *F = LST(self, L_FN);
	struct om_lib *L = F ? LST(F->lib, L_LIB) : NULL;
	/* metallib TYPE 0 vertex, 1 fragment, 2 kernel -> MTLFunctionType 1, 2, 3 */
	return L && F->index < L->nfn && L->fn[F->index].type < 3 ? L->fn[F->index].type + 1u : 0;
}

static uint64_t fn_options(id self, SEL _cmd) { NOTE(self, _cmd); return 0; }

static void
fn_dealloc(id self, SEL _cmd)
{
	(void)_cmd;
	struct om_fn *F = LST(self, L_FN);
	if (F) {
		m_set(&F->name, NULL);
		m_set(&F->label, NULL);
		m_set(&F->lib, NULL);
		free(F->fb);
		free(F);
	}
	struct objc_super sup = { self, objc_getClass("NSObject") };
	((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, S_("dealloc"));
}

/* ------------------------------------------------------------ common */

static id *
l_label_slot(id self)
{
	struct om_lib *L = LST(self, L_LIB);
	if (L) {
		return &L->label;
	}
	struct om_fn *F = LST(self, L_FN);
	return F ? &F->label : NULL;
}

static id l_label(id self, SEL _cmd) { NOTE(self, _cmd); id *p = l_label_slot(self); return p ? *p : NULL; }
static void l_setLabel(id self, SEL _cmd, id v) { NOTE(self, _cmd); id *p = l_label_slot(self); if (p) m_set(p, v); }
static id l_device(id self, SEL _cmd) { NOTE(self, _cmd); return g_dev; }

static id
l_forwardingTargetForSelector(id self, SEL _cmd, SEL sel)
{
	(void)_cmd;
	om_note(ORIG_FWD, self, sel, "not implemented: forwarded to the null sink (returns 0/nil)", NULL);
	return g_sink;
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

int
om_library_init(Class dev)
{
	int ok = 1;
	Class nsobject = objc_getClass("NSObject");
	for (int k = 0; k < L_N; k++) {
		Class c = objc_allocateClassPair(nsobject, l_name[k], 0);
		if (c == NULL) {
			om_log("objc_allocateClassPair failed for ", l_name[k]);
			return 0;
		}
		(void)class_addIvar(c, "_om", sizeof(void *), 3, "^v");
		ok &= add(c, "label", (void *)l_label, "@16@0:8");
		ok &= add(c, "setLabel:", (void *)l_setLabel, "v24@0:8@16");
		ok &= add(c, "device", (void *)l_device, "@16@0:8");
		ok &= add(c, "forwardingTargetForSelector:", (void *)l_forwardingTargetForSelector, "@24@0:8:16");
		ok &= add(c, "formattedDescription:", (void *)om_formattedDescription, "@24@0:8Q16");
		g_lcls[k] = c;
	}
	Class c = g_lcls[L_LIB];
	ok &= add(c, "functionNames", (void *)lib_functionNames, "@16@0:8");
	ok &= add(c, "newFunctionWithName:", (void *)lib_newFunctionWithName, "@24@0:8@16");
	ok &= add(c, "newFunctionWithName:constantValues:error:", (void *)lib_newFunctionWithNameCV, "@40@0:8@16@24^@32");
	ok &= add(c, "newFunctionWithName:constantValues:completionHandler:", (void *)lib_newFunctionWithNameCVHandler,
	    "v40@0:8@16@24@?32");
	ok &= add(c, "newFunctionWithDescriptor:error:", (void *)lib_newFunctionWithDescriptor, "@32@0:8@16^@24");
	ok &= add(c, "newFunctionWithDescriptor:completionHandler:", (void *)lib_newFunctionWithDescriptorHandler,
	    "v32@0:8@16@?24");
	ok &= add(c, "type", (void *)lib_type, "q16@0:8");
	ok &= add(c, "installName", (void *)lib_installName, "@16@0:8");
	ok &= add(c, "dealloc", (void *)lib_dealloc, "v16@0:8");
	Protocol *p = objc_getProtocol("MTLLibrary");
	if (p) {
		(void)class_addProtocol(c, p);
	}
	c = g_lcls[L_FN];
	ok &= add(c, "name", (void *)fn_name, "@16@0:8");
	ok &= add(c, "functionType", (void *)fn_functionType, "Q16@0:8");
	ok &= add(c, "options", (void *)fn_options, "Q16@0:8");
	ok &= add(c, "dealloc", (void *)fn_dealloc, "v16@0:8");
	p = objc_getProtocol("MTLFunction");
	if (p) {
		(void)class_addProtocol(c, p);
	}
	for (int k = 0; k < L_N; k++) {
		objc_registerClassPair(g_lcls[k]);
		Ivar iv = class_getInstanceVariable(g_lcls[k], "_om");
		g_livoff[k] = iv ? ivar_getOffset(iv) : -1;
		if (g_livoff[k] <= 0) {
			om_log("no _om ivar on ", l_name[k]);
			ok = 0;
		}
	}
	ok &= add(dev, "newDefaultLibrary", (void *)dev_newDefaultLibrary, "@16@0:8");
	ok &= add(dev, "newDefaultLibraryWithBundle:error:", (void *)dev_newDefaultLibraryWithBundle, "@32@0:8@16^@24");
	ok &= add(dev, "newLibraryWithFile:error:", (void *)dev_newLibraryWithFile, "@32@0:8@16^@24");
	ok &= add(dev, "newLibraryWithURL:error:", (void *)dev_newLibraryWithURL, "@32@0:8@16^@24");
	ok &= add(dev, "newLibraryWithData:error:", (void *)dev_newLibraryWithData, "@32@0:8@16^@24");
	ok &= add(dev, "newLibraryWithSource:options:error:", (void *)dev_newLibraryWithSource, "@40@0:8@16@24^@32");
	return ok;
}

#endif /* OM_FC_HOST */
