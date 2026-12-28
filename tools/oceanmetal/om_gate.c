/*
 * The per-process gate (docs/metal-apps.md section 3): which processes get
 * an OceanMTLDevice besides mtl-probe and the global switches
 * (OCEANMETAL_ALLPROCS=1, boot-arg oceanmetal=2, oceanmetal.c).
 *
 * A process is enabled when its main bundle's identifier or its program
 * name (getprogname, for plain executables such as mtl-app) is listed in
 *   - OCEANMETAL_APPS: a list in the environment (entries separated by
 *     spaces, commas or colons), e.g. through a payload caenv line, or
 *   - the apps plist: OCEANMETAL_APPS_PLIST, default
 *     /private/var/ocean/dev/oceanmetal-apps.plist (the dev payload's
 *     root, tools/ocean-devpayload.sh --metal-apps), either an array of
 *     strings or a dictionary whose "Apps" key is one.
 * An entry is an exact name, or a prefix ending in ".*" ("com.example.*"
 * matches com.example.game, not com.example itself). "*" alone is refused:
 * every process is what oceanmetal=2 is for. A process that cannot read the
 * plist (a sandbox that denies the path) stays off: the gate fails closed.
 *
 * The matching (og_*) is plain C, tested on the PC by gate-host.c
 * (#define OM_GATE_CORE_ONLY).
 * SPDX-License-Identifier: MIT
 */
#ifndef OM_GATE_CORE_ONLY
#include "om_obj.h"
#endif

#define OG_APPS_PLIST "/private/var/ocean/dev/oceanmetal-apps.plist"

/* ENTRY (LEN bytes) names NAME */
static int
og_entry_match(const char *entry, size_t len, const char *name)
{
	if (name == NULL || name[0] == 0 || len == 0) {
		return 0;
	}
	if (len >= 3 && entry[len - 2] == '.' && entry[len - 1] == '*') {
		size_t k = 0;
		while (k < len - 1 && name[k] == entry[k]) {        /* the prefix including its dot */
			k++;
		}
		return k == len - 1 && name[k] != 0;
	}
	size_t k = 0;
	while (k < len && name[k] == entry[k]) {
		k++;
	}
	return k == len && name[k] == 0;
}

/* LIST (separators: space, tab, comma, colon) has an entry naming A or B; returns it (NUL-free
 * pointer into LIST, its length in *len), NULL if none */
static const char *
og_list_match(const char *list, const char *a, const char *b, size_t *len)
{
	if (list == NULL) {
		return NULL;
	}
	const char *p = list;
	while (*p) {
		while (*p == ' ' || *p == '\t' || *p == ',' || *p == ':' || *p == '\n') {
			p++;
		}
		const char *s = p;
		while (*p && *p != ' ' && *p != '\t' && *p != ',' && *p != ':' && *p != '\n') {
			p++;
		}
		size_t n = (size_t)(p - s);
		if (n && og_entry_match(s, n, a)) {
			*len = n;
			return s;
		}
		if (n && og_entry_match(s, n, b)) {
			*len = n;
			return s;
		}
	}
	return NULL;
}

static size_t
og_strlen(const char *s)
{
	size_t n = 0;
	while (s && s[n]) {
		n++;
	}
	return n;
}

#ifndef OM_GATE_CORE_ONLY

static id
og_msg(id o, const char *sel)
{
	return o ? ((id (*)(id, SEL))objc_msgSend)(o, sel_registerName(sel)) : NULL;
}

static const char *
og_utf8(id s)
{
	return s ? ((const char *(*)(id, SEL))objc_msgSend)(s, sel_registerName("UTF8String")) : NULL;
}

static int
og_is(id o, const char *cls)
{
	Class c = objc_getClass(cls);
	return o && c && ((BOOL (*)(id, SEL, Class))objc_msgSend)(o, sel_registerName("isKindOfClass:"), c);
}

static void
og_log_enabled(const char *who, const char *name, const char *where)
{
	struct line l;
	line_begin(&l);
	put_s(&l, "gate: enabled in this process: ");
	put_s(&l, who);
	put_s(&l, " ");
	put_s(&l, name);
	put_s(&l, " listed in ");
	put_s(&l, where);
	line_emit(&l);
}

/* the apps plist at PATH lists ID or PROG (1), or not / unreadable (0) */
static int
og_plist(const char *path, const char *bid, const char *prog, const char **hit)
{
	Class nsstr = objc_getClass("NSString"), nsdict = objc_getClass("NSDictionary");
	if (nsstr == NULL || nsdict == NULL) {
		return 0;
	}
	id p = ((id (*)(Class, SEL, const char *))objc_msgSend)(nsstr, sel_registerName("stringWithUTF8String:"), path);
	if (p == NULL) {
		return 0;
	}
	/* a dictionary, or a bare array (NSArray arrayWithContentsOfFile:) */
	id root = ((id (*)(Class, SEL, id))objc_msgSend)(nsdict, sel_registerName("dictionaryWithContentsOfFile:"), p);
	id apps = NULL;
	if (root) {
		apps = ((id (*)(id, SEL, id))objc_msgSend)(root, sel_registerName("objectForKey:"), OCEAN_CFSTR("Apps"));
	} else {
		Class nsarr = objc_getClass("NSArray");
		apps = nsarr ? ((id (*)(Class, SEL, id))objc_msgSend)(nsarr, sel_registerName("arrayWithContentsOfFile:"), p)
			     : NULL;
	}
	if (!og_is(apps, "NSArray")) {
		return 0;
	}
	uint64_t n = ((uint64_t (*)(id, SEL))objc_msgSend)(apps, sel_registerName("count"));
	for (uint64_t i = 0; i < n && i < 256; i++) {
		id e = ((id (*)(id, SEL, uint64_t))objc_msgSend)(apps, sel_registerName("objectAtIndex:"), i);
		const char *s = og_is(e, "NSString") ? og_utf8(e) : NULL;
		size_t len = og_strlen(s);
		if (len == 1 && s[0] == '*') {
			continue;       /* refused: oceanmetal=2 */
		}
		if (og_entry_match(s, len, bid)) {
			*hit = "bundle identifier";
			return 1;
		}
		if (og_entry_match(s, len, prog)) {
			*hit = "program name";
			return 1;
		}
	}
	return 0;
}

int
om_gate_app(void)
{
	const char *prog = getprogname();
	void *pool = objc_autoreleasePoolPush();
	id bundle = ((id (*)(Class, SEL))objc_msgSend)(objc_getClass("NSBundle"), sel_registerName("mainBundle"));
	const char *bid = og_utf8(og_msg(bundle, "bundleIdentifier"));
	int on = 0;
	size_t len = 0;
	const char *e = getenv("OCEANMETAL_APPS");
	const char *m = og_list_match(e, bid, prog, &len);
	if (m && !(len == 1 && m[0] == '*')) {
		og_log_enabled(og_entry_match(m, len, bid) ? "bundle identifier" : "program name",
		    og_entry_match(m, len, bid) ? bid : prog, "OCEANMETAL_APPS");
		on = 1;
	}
	if (!on) {
		const char *path = getenv("OCEANMETAL_APPS_PLIST");
		if (path == NULL || path[0] == 0) {
			path = OG_APPS_PLIST;
		}
		const char *hit = NULL;
		if (og_plist(path, bid, prog, &hit)) {
			og_log_enabled(hit, hit[0] == 'b' ? bid : prog, path);
			on = 1;
		}
	}
	objc_autoreleasePoolPop(pool);
	return on;
}

#endif
