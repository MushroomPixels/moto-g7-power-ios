/*
 * OceanMetal.bundle: the Metal driver for the Adreno 506 (milestone M6).
 * This file: discovery, the device class, logging and the zero-stub
 * machinery (M6 step 1). objects.c: queue, command buffer, render encoder,
 * buffer, texture and pipeline objects on /dev/oceangpu (M6 step 2,
 * docs/metal-m6.md).
 *
 * Metal's MTLRegisterDevices() finds the IOAcceleratorES service, reads its
 * MetalPluginName property, loads /System/Library/Extensions/<name>.bundle,
 * takes the bundle's principal class (NSPrincipalClass = OceanMTLDevice;
 * see the note on MetalPluginClassName below), checks that it is a subclass
 * of _MTLDevice, and calls [[cls alloc] initWithAcceleratorPort:service].
 * MTLAddDevice() then asserts conformance to MTLDevice and MTLDeviceSPI and
 * calls -initLimits and -initFeatureQueries (both in _MTLDevice; they read
 * -featureProfile and -maxBufferLength).
 *
 * There is no iOS SDK here, so the class is built at load time with the
 * Objective-C runtime API from plain C:
 *
 *   OceanMTLDevice : _MTLDevice <MTLDevice, MTLDeviceSPI>
 *     implemented: initWithAcceleratorPort:, name, vendorName, familyName,
 *       productName, featureProfile, registryID, acceleratorPort,
 *       maxBufferLength, hasUnifiedMemory, maxThreadsPerThreadgroup
 *     everything else is learned at run time:
 *     +resolveInstanceMethod:  a selector that is a *required* method of
 *       MTLDeviceSPI (or of MTLDevice/NSObject through it) gets a zero stub
 *       with the protocol's type encoding: it returns 0/nil/NO (and zero
 *       fills a returned struct, also one returned in memory through x8).
 *       Optional or unknown selectors are not resolved, so respondsToSelector:
 *       still says NO for them;
 *     -forwardingTargetForSelector: (and the + variant): a message that is
 *       still not understood is forwarded to a null-sink object whose own
 *       resolver answers every selector with the same zero stub;
 *     -doesNotRecognizeSelector:  _MTLDevice's abstract methods call it
 *       (for example -[_MTLDevice initWithAcceleratorPort:]); it only logs,
 *       so the abstract method returns its 0 instead of raising.
 *   Every first call of a selector, and every new caller of it (up to four),
 *   is logged with the caller's image and offset, so a boot log lists the
 *   surface Metal and its clients need.
 *
 * Logging goes to /dev/console (mode 0622, so also from mobile processes)
 * and falls back to os_log when that cannot be opened (sandboxed clients).
 * Which processes get the device: once the kernel publishes MetalPluginName,
 * every Metal client loads this bundle, backboardd included, and a stub
 * device would make CoreAnimation's new_metal_context abort (default.metallib
 * cannot load). So by default the class is only registered in mtl-probe;
 * elsewhere the bundle logs one line and registers nothing, Metal finds no
 * principal class, returns no device, and CoreAnimation keeps its software
 * renderer. Boot-arg oceanmetal=2 (read from kern.bootargs) or
 * OCEANMETAL_ALLPROCS=1 in the environment registers it in every process;
 * om_gate.c enables single apps by bundle identifier or program name
 * (OCEANMETAL_APPS, the payload's oceanmetal-apps.plist; docs/metal-apps.md);
 * OCEANMETAL_DISABLE=1 registers nothing even in mtl-probe. The crash guard
 * (om_guard.c) registers nothing after two failed starts of a process on the
 * same boot (backboardd crash loop, docs/m9-bringup.md).
 *
 * Note on MetalPluginClassName: -[NSBundle classNamed:] only returns a class
 * when +[NSBundle bundleForClass:] of it is that bundle, which is not the
 * case for a class created with objc_allocateClassPair (it lives on the heap,
 * not in our image). The principal-class path (NSPrincipalClass, looked up
 * with NSClassFromString) has no such check, so the kernel should publish
 * MetalPluginName only (or a MetalPluginClassName that Metal will ignore).
 *
 * SPDX-License-Identifier: MIT
 */
#include "runtime.h"
#include "om.h"
#include "notecore.h"

#define OM_CLASS        "OceanMTLDevice"
#define OM_SINK         "OceanMTLNullSink"
#define OM_PORT_IVAR    "_oceanAcceleratorPort"

/* 0 = Apple1 + Common1 (A7 class): the lowest profile Metal's initLimits and
 * initGPUFamilySupport know (they handle 0, 1, 4..9; 2 and 3 fall through to
 * release assertions). It gives the smallest limits and the fewest feature
 * bits, so nothing is promised that an Adreno 506 cannot do. */
#define OM_FEATURE_PROFILE 0ull

/* Linked so that Metal is loaded (and initialised) before this bundle. */
extern char om_linked_mtldevice __asm__("_OBJC_CLASS_$__MTLDevice");

static Class g_dev;             /* OceanMTLDevice */
static Class g_super;           /* _MTLDevice */
static Class g_sink_cls;        /* OceanMTLNullSink */
id g_sink;                      /* its one instance */
static Protocol *g_spi;         /* MTLDeviceSPI (adopts MTLDevice, which adopts NSObject) */
static long g_port_off = -1;

/* ------------------------------------------------------------------ logging */

static os_unfair_lock g_log_lock;
static int g_con = -2;          /* -2 not tried yet, -1 unavailable */

__attribute__((section("__TEXT,__oslogstring,cstring_literals")))
static const char om_oslog_fmt[] = "%{public}s";

int
om_streq(const char *a, const char *b)
{
	while (*a && *a == *b) {
		a++;
		b++;
	}
	return *a == *b;
}

void
put_s(struct line *l, const char *s)
{
	if (s == NULL) {
		s = "(null)";
	}
	while (*s && l->n < sizeof(l->b) - 2) {
		l->b[l->n++] = *s++;
	}
}

void
put_x(struct line *l, uint64_t v)
{
	char t[19];
	int i = 0;
	t[i++] = '0';
	t[i++] = 'x';
	int started = 0;
	for (int sh = 60; sh >= 0; sh -= 4) {
		unsigned d = (unsigned)(v >> sh) & 0xfu;
		if (d || started || sh == 0) {
			t[i++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
			started = 1;
		}
	}
	t[i] = 0;
	put_s(l, t);
}

void
put_u(struct line *l, uint64_t v)
{
	char t[21];
	int i = 20;
	t[i] = 0;
	do {
		t[--i] = (char)('0' + v % 10);
		v /= 10;
	} while (v);
	put_s(l, &t[i]);
}

void
line_begin(struct line *l)
{
	l->n = 0;
	put_s(l, "oceanmetal[");
	put_u(l, (uint64_t)getpid());
	put_s(l, " ");
	put_s(l, getprogname());
	put_s(l, "]: ");
}

void
line_emit(struct line *l)
{
	uint64_t t0 = mach_absolute_time();     /* om_perf log_ticks: what the frame paths' lines cost */
	l->b[l->n++] = '\n';
	l->b[l->n] = 0;
	os_unfair_lock_lock(&g_log_lock);
	if (g_con == -2) {
		int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);
		g_con = fd >= 0 ? fd : -1;
	}
	int ok = g_con >= 0 && write(g_con, l->b, l->n) == (ssize_t)l->n;
	os_unfair_lock_unlock(&g_log_lock);
	if (!ok) {
		/* os_log("%{public}s", l->b) by hand: summary flags 0x02 (has a
		 * non-scalar argument), one argument, descriptor 0x22 (public
		 * string), 8 bytes: the pointer. */
		uint8_t buf[12];
		uintptr_t p = (uintptr_t)l->b;
		buf[0] = 0x02;
		buf[1] = 1;
		buf[2] = 0x22;
		buf[3] = 8;
		for (int i = 0; i < 8; i++) {
			buf[4 + i] = (uint8_t)(p >> (8 * i));
		}
		l->b[l->n - 1] = 0;
		_os_log_impl(__dso_handle, (os_log_t)&_os_log_default, 0, om_oslog_fmt, buf, sizeof(buf));
	}
	OM_PERF_ADD(log_lines, 1);
	OM_PERF_ADD(log_ticks, mach_absolute_time() - t0);
}

/*
 * Lines written by a background queue (docs/60fps-plan.md section 15.6): the draw dump (a frame
 * grab's 400 draws, OCEANMETAL_DUMP) wrote each line to /dev/console on the render thread, ~24 us
 * a write (boot 167: 0.25 ms a frame, boot 176: post 11-39 us a draw in grab windows). The line is
 * copied into a 64 KB buffer; one write a batch, on a serial queue. In order among themselves; other
 * lines may come between them. Without /dev/console, or with the buffer full, line_emit as before.
 */
#define BG_LOG_SIZE (64u << 10)
static os_unfair_lock g_bg_lock;
static char g_bg_buf[2][BG_LOG_SIZE];
static uint32_t g_bg_n, g_bg_cur;
static int g_bg_queued;
static dispatch_queue_t g_bg_q;

static void
bg_flush(void *ctx)
{
	(void)ctx;
	os_unfair_lock_lock(&g_bg_lock);
	uint32_t n = g_bg_n, k = g_bg_cur;
	g_bg_cur ^= 1u;
	g_bg_n = 0;
	g_bg_queued = 0;
	os_unfair_lock_unlock(&g_bg_lock);
	if (n) {
		os_unfair_lock_lock(&g_log_lock);
		if (g_con >= 0) {
			(void)write(g_con, g_bg_buf[k], n);
		}
		os_unfair_lock_unlock(&g_log_lock);
	}
}

void
line_emit_bg(struct line *l)
{
	os_unfair_lock_lock(&g_log_lock);
	if (g_con == -2) {
		int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);
		g_con = fd >= 0 ? fd : -1;
	}
	int con = g_con >= 0;
	os_unfair_lock_unlock(&g_log_lock);
	if (!con) {
		line_emit(l);
		return;
	}
	if (g_bg_q == NULL) {
		dispatch_queue_t q = dispatch_queue_create("com.ocean.metal.log", NULL);
		dispatch_queue_t none = NULL;
		if (q == NULL || !__atomic_compare_exchange_n(&g_bg_q, &none, q, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
			if (q) {
				dispatch_release((id)q);
			}
			if (g_bg_q == NULL) {
				line_emit(l);
				return;
			}
		}
	}
	l->b[l->n] = '\n';
	uint32_t len = l->n + 1;
	os_unfair_lock_lock(&g_bg_lock);
	/* the flush swaps buffers under the lock and writes the other one: a full current buffer
	 * waits for that write only by falling back to line_emit */
	if (g_bg_n + len > BG_LOG_SIZE) {
		os_unfair_lock_unlock(&g_bg_lock);
		line_emit(l);
		return;
	}
	__builtin_memcpy(g_bg_buf[g_bg_cur] + g_bg_n, l->b, len);
	g_bg_n += len;
	int queue = !g_bg_queued;
	g_bg_queued = 1;
	os_unfair_lock_unlock(&g_bg_lock);
	OM_PERF_ADD(log_lines, 1);
	if (queue) {
		dispatch_async_f(g_bg_q, NULL, bg_flush);
	}
}

void
om_log(const char *a, const char *b)
{
	struct line l;
	line_begin(&l);
	put_s(&l, a);
	if (b) {
		put_s(&l, b);
	}
	line_emit(&l);
}

/* ------------------------------------------------------------ caller info */

static const char *
om_basename(const char *p)
{
	const char *b = p;
	for (; *p; p++) {
		if (*p == '/') {
			b = p + 1;
		}
	}
	return b;
}

/* Frames in these images are plumbing (msgSend, forwarding, ourselves). */
static int
om_plumbing_dladdr(uintptr_t pc)
{
	Dl_info di;
	OM_PERF_ADD(note_dladdr, 1);
	if (!dladdr((const void *)pc, &di) || di.dli_fname == NULL) {
		return 0;
	}
	const char *b = om_basename(di.dli_fname);
	return om_streq(b, "libobjc.A.dylib") || om_streq(b, "CoreFoundation") || om_streq(b, "OceanMetal");
}

/* the answer per return address, cached (notecore.h): dladdr once per address */
static struct onc_pcache g_pcache;

static int
om_plumbing(uintptr_t pc)
{
	return onc_plumbing(&g_pcache, pc, om_plumbing_dladdr);
}

/* Return addresses of the first MAX frames outside the plumbing images,
 * found by walking the frame-pointer chain (always kept on Darwin arm64)
 * from frame FP (om_note's own). */
static int
om_callers(uintptr_t fp, uintptr_t *out, int max)
{
	int n = 0;
	for (int depth = 0; depth < 32 && n < max; depth++) {
		if (fp == 0 || (fp & 7)) {
			break;
		}
		uintptr_t next = ((const uintptr_t *)fp)[0];
		uintptr_t lr = ((const uintptr_t *)fp)[1];
		if (lr == 0) {
			break;
		}
		if (!om_plumbing(lr)) {
			out[n++] = lr;
		}
		if (next <= fp || next - fp > (1u << 20)) {
			break;
		}
		fp = next;
	}
	return n;
}

/* "Metal+0x1a2b3 (MTLFoo+0x40)": image-relative, so it maps straight onto the
 * unslid dyld-cache address (image base from build/glre/dsc.py + offset). */
static void
put_pc(struct line *l, uintptr_t pc)
{
	Dl_info di;
	if (dladdr((const void *)pc, &di) && di.dli_fname) {
		put_s(l, om_basename(di.dli_fname));
		put_s(l, "+");
		put_x(l, pc - (uintptr_t)di.dli_fbase);
		if (di.dli_sname && di.dli_saddr) {
			put_s(l, " (");
			put_s(l, di.dli_sname);
			put_s(l, "+");
			put_x(l, pc - (uintptr_t)di.dli_saddr);
			put_s(l, ")");
		}
	} else {
		put_x(l, pc);
	}
}

/* ------------------------------------------------- return-type classification */

enum { RET_REGS = 0, RET_MEMORY = 1 };

struct ty {
	uint64_t size, align;
	int hfa;                /* 0 none yet, 'f'/'d' homogeneous float, -1 not an HFA */
	int hfa_n;
	int bits;               /* pending bit-field bits (structs only) */
};

static const char *
skip_quals(const char *t)
{
	while (*t == 'r' || *t == 'n' || *t == 'N' || *t == 'o' || *t == 'O' || *t == 'R' || *t == 'V' || *t == 'A' || *t == 'j' || *t == '+') {
		t++;
	}
	return t;
}

static const char *parse_type(const char *t, struct ty *out, int depth);

static void
member_add(struct ty *agg, const struct ty *m, int is_union)
{
	if (is_union) {
		if (m->size > agg->size) {
			agg->size = m->size;
		}
	} else {
		uint64_t a = m->align ? m->align : 1;
		agg->size = (agg->size + a - 1) / a * a + m->size;
	}
	if (m->align > agg->align) {
		agg->align = m->align;
	}
	if (m->hfa == -1 || (agg->hfa && m->hfa && agg->hfa != m->hfa)) {
		agg->hfa = -1;
	} else if (agg->hfa != -1 && m->hfa) {
		agg->hfa = m->hfa;
		agg->hfa_n += m->hfa_n;
	}
}

static void
flush_bits(struct ty *agg)
{
	if (agg->bits) {
		struct ty m = { (uint64_t)(agg->bits + 7) / 8, 1, -1, 0, 0 };
		agg->bits = 0;
		member_add(agg, &m, 0);
		if (agg->align < 4) {
			agg->align = 4;
		}
	}
}

static const char *
parse_type(const char *t, struct ty *out, int depth)
{
	struct ty z = { 0, 1, 0, 0, 0 };
	*out = z;
	if (depth > 8 || t == NULL) {
		return NULL;
	}
	t = skip_quals(t);
	char c = *t++;
	switch (c) {
	case 'c': case 'C': case 'B':
		out->size = out->align = 1;
		out->hfa = -1;
		return t;
	case 's': case 'S':
		out->size = out->align = 2;
		out->hfa = -1;
		return t;
	case 'i': case 'I': case 'l': case 'L':
		out->size = out->align = 4;
		out->hfa = -1;
		return t;
	case 'f':
		out->size = out->align = 4;
		out->hfa = 'f';
		out->hfa_n = 1;
		return t;
	case 'q': case 'Q':
		out->size = out->align = 8;
		out->hfa = -1;
		return t;
	case 'd':
		out->size = out->align = 8;
		out->hfa = 'd';
		out->hfa_n = 1;
		return t;
	case 'v':
		out->hfa = -1;
		return t;
	case '*': case '#': case ':': case '?':
		out->size = out->align = 8;
		out->hfa = -1;
		return t;
	case '@':
		out->size = out->align = 8;
		out->hfa = -1;
		if (*t == '?') {                /* block */
			t++;
			if (*t == '<') {        /* extended block signature */
				int d = 1;
				for (t++; *t && d; t++) {
					d += (*t == '<') - (*t == '>');
				}
			}
		} else if (*t == '"') {         /* class name */
			for (t++; *t && *t != '"'; t++) {
			}
			if (*t) {
				t++;
			}
		}
		return t;
	case '^': {
		struct ty p;
		out->size = out->align = 8;
		out->hfa = -1;
		if (*t == '?') {
			return t + 1;
		}
		return parse_type(t, &p, depth + 1);
	}
	case 'b':
		/* only meaningful inside a struct, handled there */
		return NULL;
	case '[': {
		uint64_t n = 0;
		while (*t >= '0' && *t <= '9') {
			n = n * 10 + (uint64_t)(*t++ - '0');
		}
		struct ty e;
		t = parse_type(t, &e, depth + 1);
		if (t == NULL || *t != ']') {
			return NULL;
		}
		out->size = e.size * n;
		out->align = e.align;
		out->hfa = e.hfa;
		out->hfa_n = e.hfa_n * (int)n;
		return t + 1;
	}
	case '{': case '(': {
		int is_union = c == '(';
		char close = is_union ? ')' : '}';
		while (*t && *t != '=' && *t != close) {
			t++;
		}
		if (*t == '=') {
			t++;
		}
		while (*t && *t != close) {
			if (*t == '"') {        /* member name */
				for (t++; *t && *t != '"'; t++) {
				}
				if (*t) {
					t++;
				}
				continue;
			}
			if (*t == 'b') {
				int w = 0;
				for (t++; *t >= '0' && *t <= '9'; t++) {
					w = w * 10 + (*t - '0');
				}
				out->bits += w;
				continue;
			}
			flush_bits(out);
			struct ty m;
			t = parse_type(t, &m, depth + 1);
			if (t == NULL) {
				return NULL;
			}
			member_add(out, &m, is_union);
		}
		if (*t != close) {
			return NULL;
		}
		flush_bits(out);
		if (out->align) {
			out->size = (out->size + out->align - 1) / out->align * out->align;
		}
		return t + 1;
	}
	default:
		return NULL;
	}
}

/* AAPCS64 / Darwin: aggregates over 16 bytes come back in memory through
 * x8, unless they are homogeneous float aggregates of at most four members
 * (then v0-v3). Everything else comes back in x0/x1 or v0. An encoding we
 * cannot parse is treated as a register return. */
static int
classify(const char *types, uint32_t *size)
{
	struct ty r;
	*size = 0;
	if (types == NULL || (types = skip_quals(types), *types != '{' && *types != '(' && *types != '[')) {
		return RET_REGS;
	}
	if (parse_type(types, &r, 0) == NULL) {
		return RET_REGS;
	}
	if (r.hfa > 0 && r.hfa_n >= 1 && r.hfa_n <= 4) {
		return RET_REGS;
	}
	if (r.size > 16) {
		*size = (uint32_t)r.size;
		return RET_MEMORY;
	}
	return RET_REGS;
}

/* --------------------------------------------------------- selector table */

static const char *const orig_name[] = {
	"?", "impl", "STUB", "FORWARDED", "ABSTRACT", "resolve", "class-resolve",
};

/* the entries (notecore.h: hashed by selector and kind; g_tab_lock) */
static struct onc_tab g_tab;
static os_unfair_lock g_tab_lock;

/*
 * Entries that can log nothing more (onc_full: every caller slot taken), by onc_hash, read without
 * the table lock: such a call only counts (docs/60fps-plan.md section 15; boot 167: 262 om_note
 * calls per backboardd frame, 0.17 ms, almost all of them this case). A slot is written once
 * (under the lock, release) with a pointer into g_tab.ent, which never moves; a lookup that finds
 * another selector's entry there takes the locked path as before, so the logging decisions are
 * unchanged (notecore.h, note-host.c).
 */
static struct onc_ent *g_full[ONC_HASH];

/*
 * Boot 176: only 28 of 264 om_note calls a frame found a full entry: most selectors have fewer than
 * four callers, so their slots never fill. A call whose first non-plumbing caller WHO (om_callers,
 * lock-free: the plumbing test is cached per address) is already one of its entry's callers can
 * log nothing either (onc_count: not the first call, not a new caller), and neither can a call
 * with no caller (WHO 0) after the first. Such (selector, kind, WHO) are published here, written
 * once (the entry, then the key with release); a lookup that finds them counts and returns.
 */
#define NOTE_KNOWN 4096u
#define NOTE_KNOWN_PROBE 8u
static struct {
	uintptr_t key;                  /* WHO | 1 (return addresses are 4-byte aligned), 0 empty */
	struct onc_ent *e;
} g_known[NOTE_KNOWN];

static uint32_t
known_hash(const void *sel, int orig, uintptr_t who)
{
	uint64_t k = (uint64_t)(uintptr_t)sel * 0x9e3779b97f4a7c15ull ^ (uint64_t)who * 0xbf58476d1ce4e5b9ull ^
	    (uint64_t)(unsigned)orig;
	k ^= k >> 31;
	return (uint32_t)(k >> 20) & (NOTE_KNOWN - 1u);
}

static struct onc_ent *
known_find(const void *sel, int orig, uintptr_t who)
{
	uint32_t h = known_hash(sel, orig, who);
	for (uint32_t i = 0; i < NOTE_KNOWN_PROBE; i++, h = (h + 1u) & (NOTE_KNOWN - 1u)) {
		uintptr_t k = __atomic_load_n(&g_known[h].key, __ATOMIC_ACQUIRE);
		if (k == 0) {
			return NULL;
		}
		if (k == (who | 1u)) {
			struct onc_ent *e = g_known[h].e;
			if (e->sel == sel && e->orig == (uint8_t)orig) {
				return e;
			}
		}
	}
	return NULL;
}

/* under g_tab_lock */
static void
known_publish(struct onc_ent *e, uintptr_t who)
{
	uint32_t h = known_hash(e->sel, e->orig, who);
	for (uint32_t i = 0; i < NOTE_KNOWN_PROBE; i++, h = (h + 1u) & (NOTE_KNOWN - 1u)) {
		uintptr_t k = __atomic_load_n(&g_known[h].key, __ATOMIC_RELAXED);
		if (k == (who | 1u) && g_known[h].e == e) {
			return;
		}
		if (k == 0) {
			g_known[h].e = e;
			__atomic_store_n(&g_known[h].key, who | 1u, __ATOMIC_RELEASE);
			return;
		}
	}
}

/* under g_tab_lock */
static void
full_publish(struct onc_ent *e)
{
	uint32_t h = onc_hash(e->sel, e->orig);
	if (__atomic_load_n(&g_full[h], __ATOMIC_RELAXED) == NULL) {
		__atomic_store_n(&g_full[h], e, __ATOMIC_RELEASE);
	}
}

static void
ent_set_kind(SEL sel, int orig, int kind, uint32_t size)
{
	os_unfair_lock_lock(&g_tab_lock);
	struct onc_ent *e = onc_find(&g_tab, sel, orig, 1);
	if (e) {
		e->kind = (uint8_t)kind;
		e->size = size;
	}
	os_unfair_lock_unlock(&g_tab_lock);
}

/* CPU counters (om_perf.h, -[OceanMTLDevice oceanPerfCounters]) */
struct om_perf g_perf = { .version = OM_PERF_VERSION, .size = sizeof(struct om_perf) };

const struct om_perf *
om_perf_counters(void)
{
	if (g_perf.tb_denom == 0) {
		struct mach_timebase_info tb = { 0, 0 };
		(void)mach_timebase_info(&tb);
		g_perf.tb_numer = tb.numer ? tb.numer : 1;
		g_perf.tb_denom = tb.denom ? tb.denom : 1;
	}
	return &g_perf;
}

/*
 * Count a call; log it when it is the first one for this selector or comes
 * from a new caller (the first frame outside libobjc, CoreFoundation and
 * OceanMetal; four per selector). Returns the return-kind of the entry (and
 * its size). Every OceanMetal method calls this, so the usual call (a
 * selector whose four callers are known) is one hash lookup, and the frame
 * walk classifies each return address with dladdr only once (notecore.h).
 */
int
om_note(int orig, id self, SEL sel, const char *extra, uint32_t *size)
{
	/* the fast paths time one call in 8 (x8): a timer read costs ~100 ns on the phone (boot 176) */
	static uint32_t g_note_seq;
	uint32_t seq = __atomic_load_n(&g_note_seq, __ATOMIC_RELAXED) + 1u;
	__atomic_store_n(&g_note_seq, seq, __ATOMIC_RELAXED);   /* racy on purpose: only a sampling phase */
	int timed = (seq & 7u) == 0;
	uint64_t t0 = timed ? mach_absolute_time() : 0;
	uintptr_t fp = (uintptr_t)__builtin_frame_address(0);
	uintptr_t who[2] = { 0, 0 };
	int first = 0, newcaller = 0, kind = RET_REGS;
	uint32_t calls = 0, sz = 0;

	struct onc_ent *fe = __atomic_load_n(&g_full[onc_hash(sel, orig)], __ATOMIC_ACQUIRE);
	int nwho = -1;
	if (!(fe && fe->sel == sel && fe->orig == (uint8_t)orig)) {
		nwho = om_callers(fp, who, 1);  /* the decision needs the first caller only */
		fe = known_find(sel, orig, nwho > 0 ? who[0] : 0);
		if (fe) {
			OM_PERF_ADD(note_fast_caller, 1);
		}
	}
	if (fe) {       /* full, or a known caller: count only, no lock */
		(void)__atomic_add_fetch(&fe->calls, 1, __ATOMIC_RELAXED);
		if (size) {
			*size = fe->size;
		}
		OM_PERF_ADD(note_calls, 1);
		OM_PERF_ADD(note_fast, 1);
		if (timed) {
			OM_PERF_ADD(note_ticks, (mach_absolute_time() - t0) * 8u);
		}
		return fe->kind;
	}
	if (!timed) {
		t0 = mach_absolute_time();      /* the locked paths: every call timed */
	}
	os_unfair_lock_lock(&g_tab_lock);
	struct onc_ent *e = onc_find(&g_tab, sel, orig, 1);
	if (e && onc_full(e)) {         /* nothing left to log for it: count only */
		(void)__atomic_add_fetch(&e->calls, 1, __ATOMIC_RELAXED);
		kind = e->kind;
		sz = e->size;
		full_publish(e);
		os_unfair_lock_unlock(&g_tab_lock);
		if (size) {
			*size = sz;
		}
		OM_PERF_ADD(note_calls, 1);
		OM_PERF_ADD(note_ticks, mach_absolute_time() - t0);
		return kind;
	}
	os_unfair_lock_unlock(&g_tab_lock);
	if (nwho < 0) {
		nwho = om_callers(fp, who, 1);
	}
	uintptr_t w0 = nwho > 0 ? who[0] : 0;
	os_unfair_lock_lock(&g_tab_lock);
	e = onc_find(&g_tab, sel, orig, 1);
	calls = onc_count(e, w0, &first, &newcaller);
	if (e) {
		kind = e->kind;
		sz = e->size;
		/* later calls from W0 can log nothing: W0 is one of the entry's callers now (or 0) */
		int known = w0 == 0;
		for (int i = 0; i < ONC_CALLERS && !known; i++) {
			known = e->callers[i] == w0;
		}
		if (known) {
			known_publish(e, w0);
		}
	}
	os_unfair_lock_unlock(&g_tab_lock);
	OM_PERF_ADD(note_calls, 1);
	OM_PERF_ADD(note_walks, 1);

	if (size) {
		*size = sz;
	}
	if (!first && !newcaller) {
		OM_PERF_ADD(note_ticks, mach_absolute_time() - t0);
		return kind;
	}
	nwho = om_callers(fp, who, 2);
	struct line l;
	line_begin(&l);
	put_s(&l, orig_name[orig]);
	put_s(&l, " ");
	put_s(&l, (orig == ORIG_CLASS) ? "+[" : "-[");
	/* our other classes (queue, buffer, ...) are named as themselves */
	Class own = (self && orig != ORIG_CLASS && om_is_own_class(object_getClass(self))) ? object_getClass(self) : NULL;
	put_s(&l, own ? class_getName(own) : OM_CLASS);
	put_s(&l, " ");
	put_s(&l, sel ? sel_getName(sel) : "(nil)");
	put_s(&l, "]");
	if (self && orig != ORIG_CLASS && !own) {
		Class k = object_getClass(self);
		if (k != g_dev) {
			put_s(&l, " on ");
			put_s(&l, k ? class_getName(k) : "?");
		}
	}
	if (extra) {
		put_s(&l, " ");
		put_s(&l, extra);
	}
	put_s(&l, newcaller ? " new caller, call #" : " call #");
	put_u(&l, calls);
	for (int i = 0; i < nwho; i++) {
		put_s(&l, i ? " <- " : " from ");
		put_pc(&l, who[i]);
	}
	line_emit(&l);
	OM_PERF_ADD(note_ticks, mach_absolute_time() - t0);
	return kind;
}

/* ------------------------------------------------------------- zero stub */

/*
 * The IMP every stubbed selector gets. objc_msgSend branches to it with the
 * caller's registers intact: x0 self, x1 _cmd, x8 the result buffer when the
 * method returns a large struct. It notes the call (which zero fills the x8
 * buffer for the selectors that return in memory) and returns 0 in x0/x1 and
 * v0-v3, which is 0, nil, NO, 0.0 or an all-zero small struct.
 */
void ocean_stub_called(id self, SEL cmd, void *x8) __attribute__((visibility("hidden"), used));
void ocean_zero_imp(void) __attribute__((visibility("hidden")));

__asm__(
	"	.text\n"
	"	.p2align 2\n"
	"	.private_extern _ocean_zero_imp\n"
	"_ocean_zero_imp:\n"
	"	stp x29, x30, [sp, #-16]!\n"
	"	mov x29, sp\n"
	"	mov x2, x8\n"
	"	bl _ocean_stub_called\n"
	"	movi v0.16b, #0\n"
	"	movi v1.16b, #0\n"
	"	movi v2.16b, #0\n"
	"	movi v3.16b, #0\n"
	"	mov x0, #0\n"
	"	mov x1, #0\n"
	"	ldp x29, x30, [sp], #16\n"
	"	ret\n");

void
ocean_stub_called(id self, SEL cmd, void *x8)
{
	int orig = (g_sink_cls && object_getClass(self) == g_sink_cls) ? ORIG_FWD : ORIG_STUB;
	uint32_t size = 0;
	int kind = om_note(orig, self, cmd, NULL, &size);
	if (kind == RET_MEMORY && x8 != NULL) {
		volatile uint8_t *p = (volatile uint8_t *)x8;
		for (uint32_t i = 0; i < size; i++) {
			p[i] = 0;
		}
	}
}

/* ------------------------------------------------------------- resolvers */

static void
describe_ret(char *dst, unsigned cap, const char *types, int kind, uint32_t size)
{
	struct line l;
	l.n = 0;
	put_s(&l, "types=");
	put_s(&l, types);
	if (kind == RET_MEMORY) {
		put_s(&l, " (returns ");
		put_u(&l, size);
		put_s(&l, " bytes through x8)");
	}
	unsigned i;
	for (i = 0; i + 1 < cap && i < l.n; i++) {
		dst[i] = l.b[i];
	}
	dst[i] = 0;
}

static BOOL
om_resolveInstanceMethod(Class self, SEL _cmd, SEL sel)
{
	(void)_cmd;
	char extra[320];
	struct objc_method_description d = { NULL, NULL };
	if (g_spi && sel) {
		d = protocol_getMethodDescription(g_spi, sel, YES, YES);
	}
	if (d.name && d.types) {
		uint32_t size;
		int kind = classify(d.types, &size);
		ent_set_kind(sel, ORIG_STUB, kind, size);
		BOOL ok = class_addMethod(self, sel, (IMP)ocean_zero_imp, d.types);
		struct line l;
		l.n = 0;
		put_s(&l, ok ? "required by MTLDeviceSPI: zero stub added, " : "required by MTLDeviceSPI: class_addMethod FAILED, ");
		describe_ret(extra, sizeof(extra), d.types, kind, size);
		put_s(&l, extra);
		l.b[l.n] = 0;
		om_note(ORIG_RESOLVE, NULL, sel, l.b, NULL);
		return ok;
	}
	if (g_spi && sel) {
		d = protocol_getMethodDescription(g_spi, sel, NO, YES);
	}
	om_note(ORIG_RESOLVE, NULL, sel,
	    d.name ? "optional in MTLDeviceSPI: not implemented (respondsToSelector: NO, a call goes to the null sink)"
		   : "not in MTLDeviceSPI: not implemented (respondsToSelector: NO, a call goes to the null sink)", NULL);
	return NO;
}

static BOOL
om_resolveClassMethod(Class self, SEL _cmd, SEL sel)
{
	(void)self;
	(void)_cmd;
	om_note(ORIG_CLASS, NULL, sel, "class method not implemented (a call goes to the null sink)", NULL);
	return NO;
}

static id
om_forwardingTargetForSelector(id self, SEL _cmd, SEL sel)
{
	(void)self;
	(void)_cmd;
	(void)sel;
	return g_sink;
}

static void
om_doesNotRecognizeSelector(id self, SEL _cmd, SEL sel)
{
	(void)_cmd;
	om_note(ORIG_ABSTRACT, self, sel, "(abstract in _MTLDevice; returning its 0 instead of raising)", NULL);
}

/* The sink answers every selector it is sent with the zero stub. */
static BOOL
sink_resolveInstanceMethod(Class self, SEL _cmd, SEL sel)
{
	(void)_cmd;
	struct objc_method_description d = { NULL, NULL };
	if (g_spi && sel) {
		d = protocol_getMethodDescription(g_spi, sel, YES, YES);
		if (!d.types) {
			d = protocol_getMethodDescription(g_spi, sel, NO, YES);
		}
	}
	const char *types = d.types ? d.types : "@16@0:8";
	uint32_t size;
	int kind = d.types ? classify(d.types, &size) : (size = 0, RET_REGS);
	ent_set_kind(sel, ORIG_FWD, kind, size);
	return class_addMethod(self, sel, (IMP)ocean_zero_imp, types);
}

/* ------------------------------------------------------ implemented methods */

static uint32_t
dev_port(id self)
{
	return g_port_off > 0 ? *(uint32_t *)((char *)self + g_port_off) : 0;
}

static id
om_initWithAcceleratorPort(id self, SEL _cmd, uint32_t port)
{
	/* -[_MTLDevice initWithAcceleratorPort:] is abstract (it calls
	 * doesNotRecognizeSelector:); -[_MTLDevice init] is the real base
	 * initialiser (queues, library builder, serialization paths). */
	struct objc_super sup = { self, g_super };
	om_note(ORIG_IMPL, self, _cmd, NULL, NULL);
	self = ((id (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, sel_registerName("init"));
	struct line l;
	line_begin(&l);
	put_s(&l, "initWithAcceleratorPort: port ");
	put_x(&l, port);
	if (port) {
		char name[128];
		uint64_t rid = 0;
		name[0] = 0;
		(void)IORegistryEntryGetName(port, name);
		name[127] = 0;
		(void)IORegistryEntryGetRegistryEntryID(port, &rid);
		put_s(&l, " (");
		put_s(&l, name);
		put_s(&l, ", registry id ");
		put_x(&l, rid);
		put_s(&l, ")");
	}
	put_s(&l, self ? " -> device " : " -> [_MTLDevice init] returned nil");
	if (self) {
		put_x(&l, (uintptr_t)self);
	}
	line_emit(&l);
	if (self == NULL) {
		return NULL;
	}
	if (port) {
		(void)IOObjectRetain(port);     /* the caller releases its reference */
	}
	if (g_port_off > 0) {
		*(uint32_t *)((char *)self + g_port_off) = port;
	}
	om_objects_set_device(self);
	return self;
}

static id
om_name(id self, SEL _cmd)
{
	om_note(ORIG_IMPL, self, _cmd, NULL, NULL);
	return OCEAN_CFSTR("Adreno 506 (ocean)");
}

static id
om_vendorName(id self, SEL _cmd)
{
	om_note(ORIG_IMPL, self, _cmd, NULL, NULL);
	return OCEAN_CFSTR("Qualcomm");
}

static id
om_familyName(id self, SEL _cmd)
{
	om_note(ORIG_IMPL, self, _cmd, NULL, NULL);
	return OCEAN_CFSTR("Adreno");
}

static id
om_productName(id self, SEL _cmd)
{
	om_note(ORIG_IMPL, self, _cmd, NULL, NULL);
	return OCEAN_CFSTR("506 (ocean)");
}

static uint64_t
om_featureProfile(id self, SEL _cmd)
{
	om_note(ORIG_IMPL, self, _cmd, NULL, NULL);
	return OM_FEATURE_PROFILE;
}

static uint64_t
om_registryID(id self, SEL _cmd)
{
	uint64_t rid = 0;
	om_note(ORIG_IMPL, self, _cmd, NULL, NULL);
	if (dev_port(self)) {
		(void)IORegistryEntryGetRegistryEntryID(dev_port(self), &rid);
	}
	/* stable and non-zero also without a service (mtl-probe's port 0):
	 * CoreAnimation and HDRProcessing compare it to spot a device change */
	return rid ? rid : 0x6f6365616e4d544cull;      /* "oceanMTL" */
}

static uint32_t
om_acceleratorPort(id self, SEL _cmd)
{
	om_note(ORIG_IMPL, self, _cmd, NULL, NULL);
	return dev_port(self);
}

static uint64_t
om_maxBufferLength(id self, SEL _cmd)
{
	om_note(ORIG_IMPL, self, _cmd, NULL, NULL);
	return 16ull << 20;     /* objects.c new_buffer refuses more (OD_MAXSIZE_GUESS) */
}

/*
 * Memory figures (boot 125, docs/60fps-plan.md section 7 "GPU memory"): honest and small, so a
 * client that sizes caches from them (Metal's MTLDevice contract; CoreAnimation did not ask in
 * boot 125) keeps its working set well inside what the kernel gives: 128 MB of OGPU_ALLOC pool
 * shared with every client, large textures in IOSurfaces of our own (wired system memory of a
 * 4 GB phone). currentAllocatedSize: this process' live buffers and textures.
 */
static uint64_t
om_recommendedMaxWorkingSetSize(id self, SEL _cmd)
{
	om_note(ORIG_IMPL, self, _cmd, NULL, NULL);
	return 128ull << 20;
}

static uint64_t
om_currentAllocatedSize(id self, SEL _cmd)
{
	om_note(ORIG_IMPL, self, _cmd, NULL, NULL);
	return om_res_bytes();
}

static BOOL
om_hasUnifiedMemory(id self, SEL _cmd)
{
	om_note(ORIG_IMPL, self, _cmd, NULL, NULL);
	return YES;
}

struct mtl_size {
	uint64_t width, height, depth;
};

static struct mtl_size
om_maxThreadsPerThreadgroup(id self, SEL _cmd)
{
	om_note(ORIG_IMPL, self, _cmd, NULL, NULL);
	struct mtl_size s = { 512, 512, 512 };  /* Apple1 values; no compute yet */
	return s;
}

/* ------------------------------------------------------------ registration */

static int
add(Class c, const char *sel, void *imp, const char *types)
{
	if (!class_addMethod(c, sel_registerName(sel), (IMP)imp, types)) {
		om_log("class_addMethod failed: ", sel);
		return 0;
	}
	return 1;
}

static int
make_sink(void)
{
	Class nsobject = objc_getClass("NSObject");
	Class c = objc_allocateClassPair(nsobject, OM_SINK, 0);
	if (c == NULL) {
		om_log("objc_allocateClassPair failed for ", OM_SINK);
		return 0;
	}
	add(object_getClass((id)c), "resolveInstanceMethod:", (void *)sink_resolveInstanceMethod, "B24@0:8:16");
	objc_registerClassPair(c);
	g_sink_cls = c;
	id o = ((id (*)(Class, SEL))objc_msgSend)(c, sel_registerName("alloc"));
	g_sink = ((id (*)(id, SEL))objc_msgSend)(o, sel_registerName("init"));
	return g_sink != NULL;
}

/* oceanmetal=N from the kernel boot arguments, -1 if absent or unreadable
 * (sandboxed processes may not read kern.bootargs: that fails closed). */
static long
bootarg_oceanmetal(void)
{
	static char ba[2048];
	size_t n = sizeof(ba) - 1;
	if (sysctlbyname("kern.bootargs", ba, &n, NULL, 0) != 0 || n >= sizeof(ba)) {
		return -1;
	}
	ba[n] = 0;
	static const char key[] = "oceanmetal=";
	for (size_t i = 0; ba[i]; i++) {
		if (i > 0 && ba[i - 1] != ' ') {
			continue;
		}
		size_t k = 0;
		while (key[k] && ba[i + k] == key[k]) {
			k++;
		}
		if (key[k] == 0) {
			long v = 0;
			for (const char *d = &ba[i + k]; *d >= '0' && *d <= '9'; d++) {
				v = v * 10 + (*d - '0');
			}
			return v;
		}
	}
	return -1;
}

static int
om_enabled_here(void)
{
	const char *p = getprogname();
	if (p && om_streq(p, "mtl-probe")) {
		return 1;
	}
	const char *e = getenv("OCEANMETAL_ALLPROCS");
	if (e && e[0] == '1') {
		return 1;
	}
	if (bootarg_oceanmetal() >= 2) {
		return 1;
	}
	return om_gate_app();   /* om_gate.c: this app or program listed (docs/metal-apps.md) */
}

__attribute__((constructor)) static void
oceanmetal_init(void)
{
	om_ci_guard_install();  /* every process that loads us: CoreImage's GL fallback would crash (docs/apps.md) */
	const char *off = getenv("OCEANMETAL_DISABLE");
	if (off && off[0] && !(off[0] == '0' && off[1] == 0)) {
		om_log("OCEANMETAL_DISABLE set: not registering ", OM_CLASS);
		return;
	}
	if (!om_enabled_here()) {
		om_log("loaded but not enabled in this process (mtl-probe, OCEANMETAL_ALLPROCS=1, boot-arg oceanmetal=2, "
		       "or listed in OCEANMETAL_APPS / oceanmetal-apps.plist): no ", OM_CLASS " registered, Metal gets no device");
		return;
	}
	if (objc_getClass(OM_CLASS)) {
		om_log(OM_CLASS, " already exists (bundle loaded twice?)");
		return;
	}
	if (!om_guard_allow()) {        /* om_guard.c: crash-loop guard (docs/m9-bringup.md) */
		return;
	}
	g_super = objc_getClass("_MTLDevice");
	if (g_super == NULL) {
		om_log("no _MTLDevice class (Metal not loaded?): ", "nothing registered");
		return;
	}
	if ((void *)g_super != (void *)&om_linked_mtldevice) {
		om_log("note: objc_getClass(_MTLDevice) differs from the linked class symbol", NULL);
	}
	Protocol *pdev = objc_getProtocol("MTLDevice");
	g_spi = objc_getProtocol("MTLDeviceSPI");
	if (pdev == NULL || g_spi == NULL) {
		om_log("missing protocol MTLDevice or MTLDeviceSPI: ", "Metal's MTLAddDevice will assert");
	}
	if (!make_sink()) {
		om_log("null sink not created: ", "unknown selectors will raise");
	}

	Class c = objc_allocateClassPair(g_super, OM_CLASS, 0);
	if (c == NULL) {
		om_log("objc_allocateClassPair failed for ", OM_CLASS);
		return;
	}
	(void)class_addIvar(c, OM_PORT_IVAR, sizeof(uint32_t), 2, "I");
	int ok = 1;
	ok &= add(c, "initWithAcceleratorPort:", (void *)om_initWithAcceleratorPort, "@20@0:8I16");
	ok &= add(c, "name", (void *)om_name, "@16@0:8");
	ok &= add(c, "vendorName", (void *)om_vendorName, "@16@0:8");
	ok &= add(c, "familyName", (void *)om_familyName, "@16@0:8");
	ok &= add(c, "productName", (void *)om_productName, "@16@0:8");
	ok &= add(c, "featureProfile", (void *)om_featureProfile, "Q16@0:8");
	ok &= add(c, "registryID", (void *)om_registryID, "Q16@0:8");
	ok &= add(c, "acceleratorPort", (void *)om_acceleratorPort, "I16@0:8");
	ok &= add(c, "maxBufferLength", (void *)om_maxBufferLength, "Q16@0:8");
	ok &= add(c, "hasUnifiedMemory", (void *)om_hasUnifiedMemory, "B16@0:8");
	ok &= add(c, "recommendedMaxWorkingSetSize", (void *)om_recommendedMaxWorkingSetSize, "Q16@0:8");
	ok &= add(c, "currentAllocatedSize", (void *)om_currentAllocatedSize, "Q16@0:8");
	ok &= add(c, "maxThreadsPerThreadgroup", (void *)om_maxThreadsPerThreadgroup, "{?=QQQ}16@0:8");
	ok &= add(c, "forwardingTargetForSelector:", (void *)om_forwardingTargetForSelector, "@24@0:8:16");
	ok &= add(c, "doesNotRecognizeSelector:", (void *)om_doesNotRecognizeSelector, "v24@0:8:16");
	Class meta = object_getClass((id)c);
	ok &= add(meta, "resolveInstanceMethod:", (void *)om_resolveInstanceMethod, "B24@0:8:16");
	ok &= add(meta, "resolveClassMethod:", (void *)om_resolveClassMethod, "B24@0:8:16");
	ok &= add(meta, "forwardingTargetForSelector:", (void *)om_forwardingTargetForSelector, "@24@0:8:16");
	/* M6: the device's resource / queue / pipeline methods and the other
	 * classes (objects.c) */
	ok &= om_objects_init(c);
	om_guard_hook();
	/* _MTLDevice itself adopts no protocol; MTLAddDevice asserts both. */
	if (pdev) {
		ok &= class_addProtocol(c, pdev);
	}
	if (g_spi) {
		ok &= class_addProtocol(c, g_spi);
	}
	objc_registerClassPair(c);
	g_dev = c;
	Ivar iv = class_getInstanceVariable(c, OM_PORT_IVAR);
	g_port_off = iv ? ivar_getOffset(iv) : -1;

	struct line l;
	line_begin(&l);
	put_s(&l, "loaded; " OM_CLASS " : _MTLDevice registered");
	put_s(&l, ok ? "" : " (with errors)");
	put_s(&l, ", MTLDevice ");
	put_s(&l, pdev && class_conformsToProtocol(c, pdev) ? "yes" : "NO");
	put_s(&l, ", MTLDeviceSPI ");
	put_s(&l, g_spi && class_conformsToProtocol(c, g_spi) ? "yes" : "NO");
	put_s(&l, ", port ivar at ");
	put_x(&l, (uint64_t)g_port_off);
	put_s(&l, ", featureProfile ");
	put_u(&l, OM_FEATURE_PROFILE);
	line_emit(&l);
}
