/*
 * OceanMetal crash guard (M9 bring-up, docs/m9-bringup.md).
 *
 * When backboardd composites on our driver and the driver crashes it, launchd
 * restarts backboardd (KeepAlive), it loads the driver again and crashes
 * again: no UI until the next boot. The guard stops that loop after LIMIT
 * failed starts (default 2) on the same boot:
 *
 *   om_guard_allow()  at device registration (oceanmetal_init), in every
 *                     process the gate enables except the test clients
 *                     mtl-probe and ca-swap. It reads
 *                     /private/var/tmp/oceanmetal-guard-<prog>.txt
 *                       "boot=<boot id: hash of kern.bootsessionuuid> fails=F armed=PID cleared=N"
 *                     A record from an earlier boot counts as empty. If the
 *                     record is still armed, the process that armed it ended
 *                     before it cleared the record: one more failure, unless
 *                     ocean-devload stopped it on purpose (its pid is in
 *                     /private/var/tmp/oceanmetal-kick-<prog>.txt "boot=S pid=P",
 *                     same boot only, since pids repeat across boots; written by
 *                     the payload's kickstart line). With F >= LIMIT it logs
 *                     why and returns 0: no OceanMTLDevice in this process,
 *                     Metal finds no device and CoreAnimation draws in
 *                     software, so the next start brings the UI back.
 *                     Otherwise it arms the record with its own pid.
 *   om_guard_hook()   wraps -commit and -commitAndWaitUntilSubmitted of our
 *                     command buffer class (cmdbuf.c is not changed): after
 *                     CLEAR commits (default 30), or 120 s after arming with
 *                     at least one commit, the record is cleared (fails=0,
 *                     armed=0). The wrapper also logs a rate-limited frame
 *                     line (every OCEANMETAL_FRAMELOG_S seconds, default 10,
 *                     0 = off): "frames: N commits (+d in Ts)".
 *
 * Knobs (environment; for backboardd through the payload's caenv lines):
 *   OCEANMETAL_GUARD=0          no guard
 *   OCEANMETAL_GUARD_LIMIT=N    failures before the driver backs off (default 2)
 *   OCEANMETAL_GUARD_CLEAR=N    commits that count as a good start (default 30)
 *   OCEANMETAL_FRAMELOG_S=S     frame line interval
 * Reset by hand: rm /private/var/tmp/oceanmetal-guard-backboardd.txt (or reboot).
 * A hang is not a crash: the guard does not catch it (docs/m9-bringup.md).
 *
 * The decision itself (og_decide) is plain C without the runtime, so that
 * tools/oceanmetal/guard-host.c can test it on the PC (#define OM_GUARD_CORE_ONLY).
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef OM_GUARD_CORE_ONLY
#include "om_obj.h"
#endif

struct og_state {
	uint64_t boot;          /* kern.boottime seconds of the record */
	uint32_t fails;         /* failed starts on that boot */
	uint32_t armed;         /* pid of the start that has not cleared yet, 0 none */
	uint32_t cleared;       /* commits of the last start that cleared */
};

enum { OG_ALLOW, OG_ALLOW_EXCUSED, OG_ALLOW_FAILED, OG_DISABLE };

static int
og_in(const uint32_t *a, int n, uint32_t v)
{
	for (int i = 0; i < n; i++) {
		if (a[i] == v) {
			return 1;
		}
	}
	return 0;
}

/* S: the record as read (all zero if none); updates it to what must be written. */
static int
og_decide(struct og_state *s, uint64_t boot_now, uint32_t pid, const uint32_t *kicked, int nkicked,
    uint32_t limit, uint32_t *prev_pid)
{
	int r = OG_ALLOW;
	*prev_pid = 0;
	if (s->boot != boot_now) {
		s->boot = boot_now;
		s->fails = 0;
		s->armed = 0;
		s->cleared = 0;
	}
	if (s->armed) {
		*prev_pid = s->armed;
		if (og_in(kicked, nkicked, s->armed)) {
			r = OG_ALLOW_EXCUSED;
		} else {
			s->fails++;
			r = OG_ALLOW_FAILED;
		}
		s->armed = 0;
	}
	if (s->fails >= limit) {
		return OG_DISABLE;
	}
	s->armed = pid;
	return r;
}

/* "key=N" fields of a record line */
static uint64_t
og_field(const char *t, const char *key)
{
	for (const char *p = t; *p; p++) {
		if (p != t && p[-1] != ' ' && p[-1] != '\n') {
			continue;
		}
		const char *k = key, *q = p;
		while (*k && *q == *k) {
			k++;
			q++;
		}
		if (*k == 0 && *q == '=') {
			uint64_t v = 0;
			for (q++; *q >= '0' && *q <= '9'; q++) {
				v = v * 10 + (uint64_t)(*q - '0');
			}
			return v;
		}
	}
	return 0;
}

static void
og_parse(const char *t, struct og_state *s)
{
	s->boot = og_field(t, "boot");
	s->fails = (uint32_t)og_field(t, "fails");
	s->armed = (uint32_t)og_field(t, "armed");
	s->cleared = (uint32_t)og_field(t, "cleared");
}

/* every "pid=N" of the kick marker */
static int
og_parse_pids(const char *t, uint32_t *out, int max)
{
	int n = 0;
	for (const char *p = t; *p && n < max; p++) {
		if ((p == t || p[-1] == ' ' || p[-1] == '\n') && p[0] == 'p' && p[1] == 'i' && p[2] == 'd' && p[3] == '=') {
			uint32_t v = 0;
			for (p += 4; *p >= '0' && *p <= '9'; p++) {
				v = v * 10 + (uint32_t)(*p - '0');
			}
			if (v) {
				out[n++] = v;
			}
			if (!*p) {
				break;
			}
		}
	}
	return n;
}

/* the kick marker's pids, only if it was written on this boot ("boot=S pid=N ...") */
static int
og_kicked(const char *t, uint64_t boot_now, uint32_t *out, int max)
{
	return og_field(t, "boot") == boot_now ? og_parse_pids(t, out, max) : 0;
}

static unsigned
og_fmt_u(char *b, unsigned n, uint64_t v)
{
	char t[21];
	int i = 20;
	t[i] = 0;
	do {
		t[--i] = (char)('0' + v % 10);
		v /= 10;
	} while (v);
	while (t[i]) {
		b[n++] = t[i++];
	}
	return n;
}

static unsigned
og_fmt_s(char *b, unsigned n, const char *s)
{
	while (*s) {
		b[n++] = *s++;
	}
	return n;
}

/* the record as one line (B: at least 128 bytes) */
static unsigned
og_format(char *b, const struct og_state *s)
{
	unsigned n = og_fmt_s(b, 0, "boot=");
	n = og_fmt_u(b, n, s->boot);
	n = og_fmt_s(b, n, " fails=");
	n = og_fmt_u(b, n, s->fails);
	n = og_fmt_s(b, n, " armed=");
	n = og_fmt_u(b, n, s->armed);
	n = og_fmt_s(b, n, " cleared=");
	n = og_fmt_u(b, n, s->cleared);
	b[n++] = '\n';
	b[n] = 0;
	return n;
}

#ifndef OM_GUARD_CORE_ONLY

#ifndef O_TRUNC
#define O_TRUNC 0x0400
#endif
#ifndef O_RDONLY
#define O_RDONLY 0
#endif
#define OG_DIR "/private/var/tmp/"

IMP class_replaceMethod(Class cls, SEL name, IMP imp, const char *types);  /* libobjc */
ssize_t read(int fd, void *buf, size_t n);                                /* libSystem */

static int g_on;                /* the guard runs in this process */
static struct og_state g_st;
static char g_path[256];
static os_unfair_lock g_glock;
static uint64_t g_commits_n, g_t_arm, g_t_log, g_n_log, g_ticks_per_s;
static uint32_t g_clear_n = 30, g_framelog_s = 10;
static void (*g_orig_commit)(id, SEL);
static BOOL (*g_orig_commitwait)(id, SEL);

static uint32_t
env_u(const char *name, uint32_t dflt)
{
	const char *e = getenv(name);
	if (e == NULL || *e < '0' || *e > '9') {
		return dflt;
	}
	uint32_t v = 0;
	for (; *e >= '0' && *e <= '9'; e++) {
		v = v * 10 + (uint32_t)(*e - '0');
	}
	return v;
}

static void
path_for(char *dst, unsigned size, const char *kind, const char *prog)
{
	unsigned n = og_fmt_s(dst, 0, OG_DIR "oceanmetal-");
	n = og_fmt_s(dst, n, kind);
	n = og_fmt_s(dst, n, "-");
	for (const char *p = prog; *p && n < size - 8; p++) {
		dst[n++] = (*p == '/' || *p == ' ') ? '_' : *p;
	}
	n = og_fmt_s(dst, n, ".txt");
	dst[n] = 0;
}

static int
read_text(const char *path, char *buf, unsigned size)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		buf[0] = 0;
		return -1;
	}
	ssize_t n = read(fd, buf, size - 1);
	(void)close(fd);
	buf[n > 0 ? n : 0] = 0;
	return 0;
}

static int
write_state(void)
{
	char b[160];
	unsigned n = og_format(b, &g_st);
	int fd = open(g_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
	if (fd < 0) {
		return -1;
	}
	(void)fchmod(fd, 0666);         /* root and mobile processes share the directory */
	ssize_t w = write(fd, b, n);
	(void)close(fd);
	return w == (ssize_t)n ? 0 : -1;
}

static void
guard_line(const char *a, uint64_t v1, const char *b, uint64_t v2, const char *c)
{
	struct line l;
	line_begin(&l);
	put_s(&l, "guard: ");
	put_s(&l, a);
	put_u(&l, v1);
	if (b) {
		put_s(&l, b);
		put_u(&l, v2);
	}
	if (c) {
		put_s(&l, c);
	}
	line_emit(&l);
}

int
om_guard_allow(void)
{
	const char *prog = getprogname();
	if (prog == NULL || om_streq(prog, "mtl-probe") || om_streq(prog, "ca-swap")) {
		return 1;
	}
	if (env_u("OCEANMETAL_GUARD", 1) == 0) {
		om_log("guard: off (OCEANMETAL_GUARD=0)", NULL);
		return 1;
	}
	uint32_t limit = env_u("OCEANMETAL_GUARD_LIMIT", 2);
	g_clear_n = env_u("OCEANMETAL_GUARD_CLEAR", 30);
	g_framelog_s = env_u("OCEANMETAL_FRAMELOG_S", 10);
	if (limit == 0) {
		limit = 1;
	}
	if (g_clear_n == 0) {
		g_clear_n = 1;
	}

	/*
	 * Boot id: a hash of kern.bootsessionuuid (new every boot); the phone has no RTC, so
	 * kern.boottime is the same on every boot (boot 97 kept boot 94's two failures).
	 * Falls back to kern.boottime. Must match tools/oceandev/ocean-devload.c's kick marker.
	 */
	struct { int64_t sec; int32_t usec; int32_t pad; } bt = { 0, 0, 0 };
	char bsu[64];
	size_t bsn = sizeof(bsu) - 1;
	if (sysctlbyname("kern.bootsessionuuid", bsu, &bsn, NULL, 0) == 0 && bsn > 8) {
		uint64_t h = 14695981039346656037ull;
		for (size_t i = 0; i < bsn && bsu[i]; i++) {
			h = (h ^ (unsigned char)bsu[i]) * 1099511628211ull;
		}
		bt.sec = (int64_t)(h >> 1);
	} else {
		size_t btn = sizeof(bt);
		if (sysctlbyname("kern.boottime", &bt, &btn, NULL, 0) != 0) {
			bt.sec = 0;
		}
	}
	char text[256], kick_path[256];
	uint32_t kicked[8];
	path_for(g_path, sizeof(g_path), "guard", prog);
	path_for(kick_path, sizeof(kick_path), "kick", prog);
	(void)read_text(g_path, text, sizeof(text));
	og_parse(text, &g_st);
	(void)read_text(kick_path, text, sizeof(text));
	int nkicked = og_kicked(text, (uint64_t)bt.sec, kicked, 8);

	uint32_t prev = 0;
	int r = og_decide(&g_st, (uint64_t)bt.sec, (uint32_t)getpid(), kicked, nkicked, limit, &prev);
	int wr = write_state();
	if (r == OG_ALLOW_FAILED) {
		guard_line("the previous start (pid ", prev, ") ended before it had committed ", g_clear_n,
		    " command buffers: counted as a driver failure");
	} else if (r == OG_ALLOW_EXCUSED) {
		guard_line("the previous start (pid ", prev, NULL, 0, ") was stopped by ocean-devload's kickstart: not counted");
	}
	if (r == OG_DISABLE) {
		guard_line("DISABLED: ", g_st.fails, " starts on this boot ended early (limit ", limit,
		    "): no OceanMTLDevice in this process, Metal finds no device, CoreAnimation renders in software."
		    " Reset: reboot, or rm the guard file");
		om_log("guard: file ", g_path);
		return 0;
	}
	if (wr != 0) {
		om_log("guard: cannot write (guard inactive here): ", g_path);
		return 1;
	}
	struct mach_timebase_info tb;
	if (mach_timebase_info(&tb) == 0 && tb.numer) {
		g_ticks_per_s = 1000000000ull * tb.denom / tb.numer;
	}
	g_t_arm = mach_absolute_time();
	g_t_log = g_t_arm;
	g_on = 1;
	guard_line("armed: failures on this boot ", g_st.fails, " of ", limit, NULL);
	return 1;
}

/* one commit: maybe clear the record, maybe log the frame line */
static void
guard_commit(void)
{
	uint64_t n = __atomic_add_fetch(&g_commits_n, 1, __ATOMIC_RELAXED);
	if (!g_on || g_ticks_per_s == 0) {
		return;
	}
	uint64_t now = mach_absolute_time();
	int clear = g_st.armed && (n >= g_clear_n || now - g_t_arm >= 120 * g_ticks_per_s);
	int dolog = g_framelog_s && now - g_t_log >= g_framelog_s * g_ticks_per_s;
	if (!clear && !dolog) {
		return;
	}
	os_unfair_lock_lock(&g_glock);
	if (clear && g_st.armed) {
		g_st.armed = 0;
		g_st.fails = 0;
		g_st.cleared = (uint32_t)n;
		(void)write_state();
		guard_line("cleared after ", n, " commits, ", (now - g_t_arm) / g_ticks_per_s,
		    " s: this start counts as good");
	}
	if (dolog && now - g_t_log >= g_framelog_s * g_ticks_per_s) {
		struct line l;
		line_begin(&l);
		put_s(&l, "guard: frames: ");
		put_u(&l, n);
		put_s(&l, " commits, +");
		put_u(&l, n - g_n_log);
		put_s(&l, " in ");
		put_u(&l, (now - g_t_log) / g_ticks_per_s);
		put_s(&l, " s");
		put_s(&l, g_st.armed ? " (guard armed)" : "");
		line_emit(&l);
		g_t_log = now;
		g_n_log = n;
	}
	os_unfair_lock_unlock(&g_glock);
}

static void
w_commit(id self, SEL cmd)
{
	if (g_orig_commit) {
		g_orig_commit(self, cmd);
	}
	guard_commit();         /* after: a commit that crashes is not counted */
}

static BOOL
w_commitwait(id self, SEL cmd)
{
	BOOL r = g_orig_commitwait ? g_orig_commitwait(self, cmd) : NO;
	guard_commit();
	return r;
}

void
om_guard_hook(void)
{
	Class c = g_cls[K_CB];
	if (c == NULL || !g_on) {
		return;
	}
	IMP a = class_replaceMethod(c, sel_registerName("commit"), (IMP)w_commit, "v16@0:8");
	IMP b = class_replaceMethod(c, sel_registerName("commitAndWaitUntilSubmitted"), (IMP)w_commitwait, "B16@0:8");
	if (a == NULL || b == NULL) {
		om_log("guard: command buffer commit methods were missing (cmdbuf.c changed?): the guard never clears", NULL);
	}
	g_orig_commit = (void (*)(id, SEL))a;
	g_orig_commitwait = (BOOL (*)(id, SEL))b;
}

#endif /* OM_GUARD_CORE_ONLY */
