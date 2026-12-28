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

int om_fc_add(const struct om_mlib_fn *fn, const char *name, uint32_t index, uint32_t type, const void *data,
              struct osc_fc *rec, unsigned cap, unsigned *nrec, const char **why);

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

#ifndef OM_FC_HOST
#include "runtime.h"
#include "om.h"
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
		put_s(&l, ": cache entry ");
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
