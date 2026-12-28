/*
 * ocean-devload: mount the dev payload the boot image carries and run its
 * jobs (docs/dev-payload.md).
 *
 * tools/mkboot-xnu.sh --devpayload=IMG puts IMG (tools/ocean-devpayload.sh)
 * into the payload as xnu's RAM disk; IOFindBSDRoot turns /chosen/memory-map
 * "RAMDisk" into /dev/md0 whatever rd= says, so with rd=emmcroot0 the root
 * stays on the eMMC and md0 is a spare block device. launchd runs this once
 * at boot (job com.ocean.devpayload, tools/ocean-root-tweaks.py --devpayload):
 *
 *   1. no /dev/md0, or no HFS+ header on it: nothing to do (normal boot);
 *   2. mount md0 read-only (hfs) at /private/var/ocean/dev;
 *   3. read /private/var/ocean/dev/devpayload.conf and do its lines in order:
 *        env NAME=VALUE        added to the environment of later jobs
 *        sleep SECONDS
 *        run PATH [ARG...]     start PATH, do not wait
 *        wait PATH [ARG...]    start PATH and wait for it, log its status
 *        inject LIB PROG...    add "LIB PROG..." to the kernel's kern.exec_inject
 *                              (topaz): PROG's next exec gets
 *                              DYLD_INSERT_LIBRARIES=LIB; LIB must be a Mach-O
 *        caenv PROG NAME=VALUE logged only: read by lib/ocean-caenv.dylib
 *                              (ocean-caenv.c), which an inject line puts into
 *                              PROG and which setenv()s it there
 *        kickstart LABEL [PROC] restart a KeepAlive launchd job: SIGTERM (then
 *                              SIGKILL) to every PROC (default: LABEL's last
 *                              dot-separated part), launchd starts it again;
 *                              waits up to 60 s for the new pid
 *        waitgpu SECONDS       wait until /dev/oceangpu opens and reports the
 *                              GPU ready (at most SECONDS, then go on anyway)
 *        watch PROC SECONDS [N] start a watcher (this program, --watch) that
 *                              takes the payload's libraries out of
 *                              kern.exec_inject if PROC starts N (default 4)
 *                              more times within SECONDS: a crash loop then
 *                              ends with a stock PROC
 *        leanallow NAME[,NAME]... add the names to the kernel's kern.ocean_lean_allow
 *                              (ocean 2104): daemons of its lean list that may run
 *                              (launchd's next retry, ~10 s, starts them)
 *        mgcache               move MobileGestalt's answer cache aside when the
 *                              ADT hash in boot-arg oceanmg= differs from
 *                              /private/var/ocean/mg-adt-stamp (do_mgcache)
 *      A PATH without a leading / is relative to the mount point. Jobs run
 *      as root with stdout/stderr = ours (/dev/console) and get
 *      OCEAN_DEV=/private/var/ocean/dev and PATH=$OCEAN_DEV/bin:...
 *      inject + caenv + kickstart are the M9 bring-up (docs/m9-bringup.md):
 *      backboardd started before the payload was mounted (its Metal device
 *      list and CoreAnimation's debug options are read once per process), so
 *      it is restarted with the payload in place and the environment we want.
 *
 * ocean-devload --conf FILE: run FILE (relative: in the payload) on the mounted
 * payload. A payload ships this loader as bin/ocean-devload and starts it with
 * "wait bin/ocean-devload --conf m9.conf", so lines newer than the root's
 * one-time install (inject, kickstart, watch) work without a root change.
 * ocean-devload --watch PROC SECONDS N: the watcher of a "watch" line.
 *
 * Boot-arg oceandev=0: do nothing; oceandev=1: mount only, run no jobs.
 * The payload lives in RAM and is gone at the next boot without one. The
 * only root writes are the "mgcache" line's (one rename of MobileGestalt's
 * cache plus a stamp file, when the ADT changed; docs/mobilegestalt.md).
 *
 * Built two ways (tools/oceandev/build.sh): for the phone, freestanding
 * against stub .tbd files like tools/oceanmetal; with -DOD_HOST for Linux,
 * where tools/oceandev/host-test.sh runs it against a fake root (OD_ROOT
 * prefixes every path, the "mount" extracts the image with
 * tools/ocean-devpayload.py, boot-args come from $OD_BOOTARGS).
 *
 * SPDX-License-Identifier: MIT
 */
#ifdef OD_HOST
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#else
typedef unsigned long size_t;
typedef long ssize_t;
typedef int pid_t;
typedef unsigned short mode_t;
#define NULL ((void *)0)
#define O_RDONLY 0
#define O_WRONLY 1
#define O_RDWR 2
#define O_CREAT 0x200
#define O_TRUNC 0x400
#define EEXIST 17
#define SIGKILL 9
#define SIGTERM 15
int kill(pid_t pid, int sig);
int proc_listallpids(void *buf, int bufsize);
int proc_name(int pid, void *buf, unsigned int size);
int open(const char *path, int flags, ...);
int close(int fd);
ssize_t read(int fd, void *buf, size_t n);
ssize_t write(int fd, const void *buf, size_t n);
int mkdir(const char *path, mode_t mode);
int access(const char *path, int mode);
int mount(const char *type, const char *dir, int flags, void *data);
int *__error(void);
#define errno (*__error())
unsigned int sleep(unsigned int seconds);
int posix_spawn(pid_t *pid, const char *path, const void *file_actions, const void *attr,
		char *const argv[], char *const envp[]);
pid_t waitpid(pid_t pid, int *status, int options);
int sysctlbyname(const char *name, void *old, size_t *oldlen, void *new_, size_t newlen);
int ioctl(int fd, unsigned long request, ...);
int rename(const char *from, const char *to);
int unlink(const char *path);
int fsync(int fd);
#endif

#define MNT_RDONLY_FLAG 0x00000001
#define MNT_NODEV_FLAG  0x00000010
#define MOUNT_POINT "/private/var/ocean/dev"
#define DEVICE "/dev/md0"
#define RAW_DEVICE "/dev/rmd0"
#define CONF "devpayload.conf"

static char root_prefix[256];

static size_t
slen(const char *s)
{
	size_t n = 0;
	while (s[n]) {
		n++;
	}
	return n;
}

static void
say(const char *s)
{
	(void)write(1, s, slen(s));
}

static void
saynum(long v)
{
	char buf[24];
	int i = (int)sizeof(buf);
	int neg = v < 0;
	unsigned long u = neg ? (unsigned long)-v : (unsigned long)v;
	buf[--i] = 0;
	do {
		buf[--i] = (char)('0' + u % 10);
		u /= 10;
	} while (u && i > 1);
	if (neg) {
		buf[--i] = '-';
	}
	say(buf + i);
}

/* dst = a + b (+ c), truncated to n */
static char *
cat3(char *dst, size_t n, const char *a, const char *b, const char *c)
{
	size_t i = 0;
	const char *parts[3] = { a, b, c };
	for (int p = 0; p < 3; p++) {
		for (const char *s = parts[p]; s && *s && i + 1 < n; s++) {
			dst[i++] = *s;
		}
	}
	dst[i] = 0;
	return dst;
}

/* path on the device: OD_ROOT prefix (host test only) + absolute path */
static char *
rp(char *dst, size_t n, const char *abs)
{
	return cat3(dst, n, root_prefix, abs, NULL);
}

static int
streq(const char *a, const char *b)
{
	while (*a && *a == *b) {
		a++;
		b++;
	}
	return *a == *b;
}

static int
prefix(const char *s, const char *p)
{
	while (*p) {
		if (*s++ != *p++) {
			return 0;
		}
	}
	return 1;
}

/* the kernel's boot-args (host test: $OD_BOOTARGS); "" when unreadable */
static const char *
bootargs(void)
{
	static char args[1024];
	static int done;
	size_t len = sizeof(args) - 1;
	if (done) {
		return args;
	}
	done = 1;
#ifdef OD_HOST
	const char *e = getenv("OD_BOOTARGS");
	len = 0;
	for (; e && *e && len < sizeof(args) - 1; e++) {
		args[len++] = *e;
	}
	args[len] = 0;
#else
	if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) != 0) {
		args[0] = 0;
		return args;
	}
	args[len < sizeof(args) ? len : sizeof(args) - 1] = 0;
#endif
	return args;
}

/* the value of boot-arg NAME= (NAME includes the '='), up to the next blank, or NULL */
static const char *
bootarg(const char *name, char *val, size_t n)
{
	const char *args = bootargs();
	size_t nl = slen(name);
	for (const char *p = args; *p; p++) {
		if ((p == args || p[-1] == ' ') && prefix(p, name)) {
			size_t i = 0;
			for (p += nl; *p && *p != ' ' && i + 1 < n; p++) {
				val[i++] = *p;
			}
			val[i] = 0;
			return val;
		}
	}
	return NULL;
}

/* boot-arg oceandev=N, -1 when absent */
static int
bootarg_oceandev(void)
{
	char v[16];
	if (!bootarg("oceandev=", v, sizeof(v))) {
		return -1;
	}
	int r = 0;
	for (const char *p = v; *p >= '0' && *p <= '9'; p++) {
		r = r * 10 + (*p - '0');
	}
	return r;
}

static int
mkdirs(const char *abs)
{
	char path[512], *p;
	rp(path, sizeof(path), abs);
	for (p = path + slen(root_prefix) + 1; *p; p++) {
		if (*p == '/') {
			*p = 0;
			if (mkdir(path, 0755) != 0 && errno != EEXIST) {
				return -1;
			}
			*p = '/';
		}
	}
	if (mkdir(path, 0755) != 0 && errno != EEXIST) {
		return -1;
	}
	return 0;
}

/* HFS+ / HFSX signature at byte 1024 of the RAM disk? */
static int
payload_present(void)
{
	static unsigned char buf[4096];
	char path[512];
	int fd = open(rp(path, sizeof(path), RAW_DEVICE), O_RDONLY);
	if (fd < 0) {
		return 0;
	}
	ssize_t n = read(fd, buf, sizeof(buf));
	(void)close(fd);
	if (n < 1026) {
		say("ocean-devload: " RAW_DEVICE " too short\n");
		return 0;
	}
	if (buf[1024] == 'H' && (buf[1025] == '+' || buf[1025] == 'X')) {
		return 1;
	}
	say("ocean-devload: " RAW_DEVICE " holds no HFS+ volume, not a dev payload\n");
	return 0;
}

#ifdef OD_HOST
/* host test: "mount" = extract the image file standing in for md0 */
static int
do_mount(const char *mnt)
{
	char img[512];
	char *script = getenv("OD_PAYLOAD_TOOL");
	pid_t pid;
	int st;
	char *argv[] = { "python3", "-I", script, "extract", img, (char *)mnt, NULL };
	extern char **environ;
	rp(img, sizeof(img), DEVICE);
	if (!script || posix_spawnp(&pid, "python3", NULL, NULL, argv, environ) != 0) {
		return -1;
	}
	if (waitpid(pid, &st, 0) < 0 || st != 0) {
		return -1;
	}
	return 0;
}
#else
/* struct hfs_mount_args (hfs_mount.h) as user space passes it: the kernel
 * takes fspec first (VFC_VFSLOCALARGS), then copies in the rest. */
struct hfs_args {
	const char *fspec;
	unsigned int hfs_uid, hfs_gid;
	unsigned short hfs_mask, pad;
	unsigned int hfs_encoding;
	int tz_minuteswest, tz_dsttime;
	int flags, journal_tbuffer_size, journal_flags, journal_disable;
};
_Static_assert(sizeof(struct hfs_args) == 48 && __builtin_offsetof(struct hfs_args, hfs_uid) == 8 &&
    __builtin_offsetof(struct hfs_args, hfs_encoding) == 20 && __builtin_offsetof(struct hfs_args, flags) == 32,
    "hfs_mount_args layout");

static int
do_mount(const char *mnt)
{
	struct hfs_args a = {
		.fspec = DEVICE,
		.hfs_uid = 0xffffffffu,         /* VNOVAL: keep the volume's owners */
		.hfs_gid = 0xffffffffu,
		.hfs_mask = 0xffff,             /* VNOVAL */
		.hfs_encoding = 0,              /* kTextEncodingMacRoman */
	};
	return mount("hfs", mnt, MNT_RDONLY_FLAG | MNT_NODEV_FLAG, &a);
}
#endif

#define MAX_ENV 40
#define MAX_ARGS 32
static char *envp[MAX_ENV + 1];
static int nenv;
static char env_path[600], env_dev[300];

static void
spawn(char **argv, int wait_for_it)
{
	char path[512];
	pid_t pid;
	int st, err;
	if (argv[0][0] == '/') {
		rp(path, sizeof(path), argv[0]);
	} else {
		cat3(path, sizeof(path), root_prefix, MOUNT_POINT "/", argv[0]);
	}
	say("ocean-devload: ");
	say(wait_for_it ? "wait" : "run");
	for (int i = 0; argv[i]; i++) {
		say(" ");
		say(argv[i]);
	}
	say("\n");
	err = posix_spawn(&pid, path, NULL, NULL, argv, envp);
	if (err != 0) {
		say("ocean-devload: spawn failed, error ");
		saynum(err);
		say("\n");
		return;
	}
	if (!wait_for_it) {
		return;
	}
	if (waitpid(pid, &st, 0) < 0) {
		say("ocean-devload: waitpid failed\n");
		return;
	}
	say("ocean-devload: ");
	say(argv[0]);
	if ((st & 0x7f) == 0) {
		say(" exited ");
		saynum((st >> 8) & 0xff);
	} else {
		say(" killed by signal ");
		saynum(st & 0x7f);
	}
	say("\n");
}

/* ------------------------------------------------ M9: inject, kickstart */

#define INJECT_SYSCTL "kern.exec_inject"
#define TMPDIR "/private/var/tmp"

/* a string sysctl ("" when unset); host test: the file /sysctl/NAME in the fake root, and
 * no such file = no such sysctl (an older kernel) */
static int
sysstr_get(const char *name, char *buf, size_t n)
{
	size_t len = n - 1;
#ifdef OD_HOST
	char path[512], file[300];
	int fd = open(rp(path, sizeof(path), cat3(file, sizeof(file), "/sysctl/", name, NULL)), O_RDONLY);
	if (fd < 0 && !streq(name, INJECT_SYSCTL)) {
		return -1;
	}
	ssize_t r = fd >= 0 ? read(fd, buf, n - 1) : 0;
	if (fd >= 0) {
		(void)close(fd);
	}
	len = r > 0 ? (size_t)r : 0;
#else
	if (sysctlbyname(name, buf, &len, NULL, 0) != 0) {
		return -1;
	}
#endif
	buf[len < n ? len : n - 1] = 0;
	while (len > 0 && (buf[len - 1] == 0 || buf[len - 1] == '\n')) {
		buf[--len] = 0;
	}
	return 0;
}

static int
sysstr_set(const char *name, const char *val)
{
#ifdef OD_HOST
	char path[512], file[300];
	(void)mkdirs("/sysctl");
	int fd = open(rp(path, sizeof(path), cat3(file, sizeof(file), "/sysctl/", name, NULL)), O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) {
		return -1;
	}
	ssize_t w = write(fd, val, slen(val));
	(void)close(fd);
	return w == (ssize_t)slen(val) ? 0 : -1;
#else
	return sysctlbyname(name, NULL, NULL, (void *)val, slen(val) + 1);
#endif
}

/* kern.exec_inject as a string ("" when unset) */
static int
inject_get(char *buf, size_t n)
{
	return sysstr_get(INJECT_SYSCTL, buf, n);
}

static int
inject_set(const char *val)
{
	return sysstr_set(INJECT_SYSCTL, val);
}

/* a 64-bit Mach-O (thin or fat) at PATH? dyld aborts a program whose inserted library is missing */
static int
is_macho(const char *path)
{
	unsigned char m[4];
	int fd = open(path, O_RDONLY);
	if (fd < 0) {
		return 0;
	}
	ssize_t n = read(fd, m, sizeof(m));
	(void)close(fd);
	return n == 4 && ((m[0] == 0xcf && m[1] == 0xfa && m[2] == 0xed && m[3] == 0xfe) ||
	    (m[0] == 0xca && m[1] == 0xfe && m[2] == 0xba && m[3] == 0xbe));
}

static void
do_inject(char **argv)
{
	static char cur[512], val[512];
	char lib[512], host[512];
	if (argv[0][0] == '/') {
		cat3(lib, sizeof(lib), argv[0], NULL, NULL);
	} else {
		cat3(lib, sizeof(lib), MOUNT_POINT "/", argv[0], NULL);
	}
	if (!is_macho(rp(host, sizeof(host), lib))) {
		say("ocean-devload: inject: ");
		say(lib);
		say(" is missing or not a Mach-O: not injected (dyld would abort the program)\n");
		return;
	}
	if (inject_get(cur, sizeof(cur)) != 0) {
		say("ocean-devload: inject: no sysctl " INJECT_SYSCTL " (kernel without topaz 0919): not injected\n");
		return;
	}
	cat3(val, sizeof(val), cur, cur[0] ? "; " : "", lib);
	for (int i = 1; argv[i]; i++) {
		cat3(val, sizeof(val), val, " ", argv[i]);
	}
	if (slen(val) >= sizeof(val) - 1) {
		say("ocean-devload: inject: " INJECT_SYSCTL " would be too long: not injected\n");
		return;
	}
	if (inject_set(val) != 0) {
		say("ocean-devload: inject: writing " INJECT_SYSCTL " failed, error ");
		saynum(errno);
		say("\n");
		return;
	}
	say("ocean-devload: inject: " INJECT_SYSCTL " = ");
	say(val);
	say("\n");
}

/*
 * leanallow NAME[,NAME]...: add the names to the kernel's kern.ocean_lean_allow (ocean 2104), the
 * run-time twin of boot-arg oceanleanallow=: daemons of the kernel's lean list (exec_ocean_lean[])
 * that may run after all. Names already in it are skipped. launchd retries a refused daemon about
 * every 10 s, so a daemon refused before this line comes up at its next try. Names: [A-Za-z0-9._-]
 * (the kernel refuses anything else).
 */
#define LEAN_SYSCTL "kern.ocean_lean_allow"

static int
in_list(const char *list, const char *name, size_t nl)
{
	for (const char *t = list; *t;) {
		const char *e = t;
		while (*e && *e != ',') {
			e++;
		}
		if ((size_t)(e - t) == nl) {
			size_t i = 0;
			while (i < nl && t[i] == name[i]) {
				i++;
			}
			if (i == nl) {
				return 1;
			}
		}
		t = *e ? e + 1 : e;
	}
	return 0;
}

static void
do_leanallow(char **argv)
{
	static char cur[512], val[512];
	size_t k;
	int added = 0;
	if (sysstr_get(LEAN_SYSCTL, cur, sizeof(cur)) != 0) {
		say("ocean-devload: leanallow: no sysctl " LEAN_SYSCTL " (kernel before ocean 2104): not set\n");
		return;
	}
	k = 0;
	for (const char *s = cur; *s && k < sizeof(val) - 1; s++) {
		val[k++] = *s;
	}
	val[k] = 0;
	for (int a = 0; argv[a]; a++) {
		for (const char *t = argv[a]; *t;) {
			const char *e = t;
			int ok = 1;
			while (*e && *e != ',') {
				char c = *e++;
				ok &= (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
				    c == '.' || c == '_' || c == '-';
			}
			size_t nl = (size_t)(e - t);
			if (nl && !ok) {
				say("ocean-devload: leanallow: bad name in ");
				say(argv[a]);
				say(": skipped\n");
			} else if (nl && !in_list(val, t, nl)) {
				val[k] = 0;
				if (k + (k ? 1 : 0) + nl >= sizeof(val) - 1) {
					say("ocean-devload: leanallow: " LEAN_SYSCTL " would be too long: not all names added\n");
					goto out;
				}
				if (k) {
					val[k++] = ',';
				}
				for (size_t i = 0; i < nl; i++) {
					val[k++] = t[i];
				}
				val[k] = 0;
				added++;
			}
			t = *e ? e + 1 : e;
		}
	}
out:
	val[k] = 0;
	if (!added) {
		say("ocean-devload: leanallow: nothing new, " LEAN_SYSCTL " = ");
		say(val);
		say("\n");
		return;
	}
	if (sysstr_set(LEAN_SYSCTL, val) != 0) {
		say("ocean-devload: leanallow: writing " LEAN_SYSCTL " failed, error ");
		saynum(errno);
		say("\n");
		return;
	}
	say("ocean-devload: leanallow: " LEAN_SYSCTL " = ");
	say(val);
	say("\n");
}

/* pids of the processes called NAME (at most MAX) */
static int
find_procs(const char *name, int *out, int max)
{
	int n = 0;
#ifdef OD_HOST
	/* host test: Linux /proc/PID/comm */
	DIR *d = opendir("/proc");
	struct dirent *e;
	while (d && n < max && (e = readdir(d)) != NULL) {
		char path[300], comm[64];
		int pid = 0;
		const char *q = e->d_name;
		for (; *q >= '0' && *q <= '9'; q++) {
			pid = pid * 10 + (*q - '0');
		}
		if (*q || pid <= 0) {
			continue;
		}
		cat3(path, sizeof(path), "/proc/", e->d_name, "/comm");
		int fd = open(path, O_RDONLY);
		ssize_t r = fd >= 0 ? read(fd, comm, sizeof(comm) - 1) : 0;
		if (fd >= 0) {
			(void)close(fd);
		}
		if (r <= 0) {
			continue;
		}
		comm[r] = 0;
		if (comm[r - 1] == '\n') {
			comm[r - 1] = 0;
		}
		if (streq(comm, name) && pid != getpid()) {
			out[n++] = pid;
		}
	}
	if (d) {
		(void)closedir(d);
	}
#else
	static int pids[2048];
	int cnt = proc_listallpids(pids, (int)sizeof(pids));
	for (int i = 0; i < cnt && i < 2048 && n < max; i++) {
		char comm[64];
		if (pids[i] > 0 && proc_name(pids[i], comm, sizeof(comm)) > 0 && streq(comm, name)) {
			out[n++] = pids[i];
		}
	}
#endif
	return n;
}

static int
contains(const int *a, int n, int v)
{
	for (int i = 0; i < n; i++) {
		if (a[i] == v) {
			return 1;
		}
	}
	return 0;
}

/* TMPDIR/oceanmetal-kick-NAME.txt = "pid=P ..." of the processes we stop: OceanMetal's crash
 * guard (tools/oceanmetal/om_guard.c) does not count their deaths as failures of the driver */
static void
write_kick_marker(const char *name, const int *pids, int n)
{
	char path[512], file[300], line[256];
	cat3(file, sizeof(file), TMPDIR "/oceanmetal-kick-", name, ".txt");
	int fd = open(rp(path, sizeof(path), file), O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) {
		say("ocean-devload: kickstart: cannot write ");
		say(file);
		say("\n");
		return;
	}
	/* the boot it belongs to: pids repeat from boot to boot (backboardd is about pid 57 every time) */
	struct { long long sec; int usec, pad; } bt = { 0, 0, 0 };
#ifdef OD_HOST
	const char *fake_bt = getenv("OD_BOOTTIME");
	bt.sec = fake_bt ? atoll(fake_bt) : 0;
#else
	/*
	 * The boot id: kern.bootsessionuuid (new every boot). kern.boottime is no good here:
	 * the phone has no RTC, so every boot starts at the same time (boot 97 kept boot 94's
	 * guard state). Falls back to kern.boottime. Same rule as om_guard.c.
	 */
	char bsu[64];
	size_t bsn = sizeof(bsu) - 1;
	if (sysctlbyname("kern.bootsessionuuid", bsu, &bsn, NULL, 0) == 0 && bsn > 8) {
		unsigned long long h = 14695981039346656037ull;
		for (size_t i = 0; i < bsn && bsu[i]; i++) {
			h = (h ^ (unsigned char)bsu[i]) * 1099511628211ull;
		}
		bt.sec = (long long)(h >> 1);
	} else {
		size_t btn = sizeof(bt);
		if (sysctlbyname("kern.boottime", &bt, &btn, NULL, 0) != 0) {
			bt.sec = 0;
		}
	}
#endif
	{
		char num[24];
		int k = (int)sizeof(num);
		unsigned long long v = (unsigned long long)bt.sec;
		num[--k] = 0;
		do {
			num[--k] = (char)('0' + v % 10);
			v /= 10;
		} while (v && k > 0);
		cat3(line, sizeof(line), "boot=", num + k, " ");
	}
	for (int i = 0; i < n; i++) {
		char num[16];
		int k = (int)sizeof(num);
		unsigned v = (unsigned)pids[i];
		num[--k] = 0;
		do {
			num[--k] = (char)('0' + v % 10);
			v /= 10;
		} while (v && k > 0);
		cat3(line, sizeof(line), line, i ? " pid=" : "pid=", num + k);
	}
	cat3(line, sizeof(line), line, "\n", NULL);
	(void)write(fd, line, slen(line));
	(void)close(fd);
}

/* new processes called NAME that are not in OLD -> NOW; returns 1 if one of OLD still runs */
static int
scan_procs(const char *name, const int *old, int nold, int *now, int *nnow)
{
	int cur[8], ncur = find_procs(name, cur, 8), alive = 0;
	*nnow = 0;
	for (int i = 0; i < ncur; i++) {
		if (contains(old, nold, cur[i])) {
			alive = 1;
		} else {
			now[(*nnow)++] = cur[i];
		}
	}
	return alive;
}

static void
do_kickstart(char **argv)
{
	const char *label = argv[0], *name = argv[1];
	int old[8], now[8], nold, nnow = 0, alive = 1, t;
	if (name == NULL) {
		name = label;
		for (const char *p = label; *p; p++) {
			if (*p == '.') {
				name = p + 1;
			}
		}
	}
	nold = find_procs(name, old, 8);
	say("ocean-devload: kickstart ");
	say(label);
	say(": ");
	say(name);
	if (nold == 0) {
		say(" not running (launchd starts it)\n");
		return;
	}
	say(" pid ");
	saynum(old[0]);
	say(nold > 1 ? " (and others): SIGTERM\n" : ": SIGTERM\n");
	write_kick_marker(name, old, nold);
	for (int i = 0; i < nold; i++) {
		(void)kill(old[i], SIGTERM);
	}
	/* gone within 5 s, else SIGKILL; launchd then starts it again (KeepAlive, ThrottleInterval 10 s) */
	for (t = 0; t < 60; t++) {
		alive = scan_procs(name, old, nold, now, &nnow);
		if (!alive && nnow) {
			break;
		}
		if (alive && t == 5) {
			say("ocean-devload: kickstart: still running after 5 s: SIGKILL\n");
			for (int i = 0; i < nold; i++) {
				(void)kill(old[i], SIGKILL);
			}
		}
		(void)sleep(1);
	}
	say("ocean-devload: kickstart: ");
	say(name);
	if (!alive && nnow) {
		say(" restarted as pid ");
		saynum(now[0]);
		say(" after ");
		saynum(t);
		say(" s\n");
	} else {
		say(alive ? " did not stop within 60 s\n" : " stopped, not restarted within 60 s\n");
	}
}

static unsigned
parse_u(const char *s)
{
	unsigned v = 0;
	for (; *s >= '0' && *s <= '9'; s++) {
		v = v * 10 + (unsigned)(*s - '0');
	}
	return v;
}

/*
 * waitgpu SECONDS: wait (one try a second, at most SECONDS) until /dev/oceangpu
 * opens and OGPU_INFO says the GPU is ready (tools/oceangpu/oceangpu.h; the
 * kernel brings the GPU up during boot, after launchd has started backboardd).
 * Put before "kickstart com.apple.backboardd", so that the restarted
 * backboardd's Metal device finds the GPU at once (boot 94: it was made
 * before the GPU existed). Each try is one short open and close (a cloning
 * node: a free client slot is taken only for that moment). On the host build
 * dev/oceangpu is a plain file: ready when its first byte is '1'.
 */
#define OGPU_INFO_REQ 0x40106701ul      /* OGPU_IOC(OGPU_OUT, 1, 16): chip_id, gmem_bytes, ready, pad */

static int
gpu_ready(void)
{
	char path[512];
	unsigned info[4] = { 0, 0, 0, 0 };
	int fd = open(rp(path, sizeof(path), "/dev/oceangpu"), O_RDWR);
	if (fd < 0) {
		return 0;
	}
#ifdef OD_HOST
	char c = 0;
	int ok = read(fd, &c, 1) == 1 && c == '1';
	(void)info;
#else
	int ok = ioctl(fd, OGPU_INFO_REQ, info) == 0 && info[2] != 0;
#endif
	(void)close(fd);
	return ok;
}

static void
do_waitgpu(const char *secs_s)
{
	unsigned secs = parse_u(secs_s), t;
	say("ocean-devload: waitgpu: up to ");
	saynum(secs);
	say(" s for /dev/oceangpu\n");
	for (t = 0;; t++) {
		if (gpu_ready()) {
			say("ocean-devload: waitgpu: /dev/oceangpu ready after ");
			saynum(t);
			say(" s\n");
			return;
		}
		if (t >= secs) {
			break;
		}
		(void)sleep(1);
	}
	say("ocean-devload: waitgpu: /dev/oceangpu not ready after ");
	saynum(secs);
	say(" s: going on (OceanMetal retries the open every 500 ms)\n");
}

/*
 * Watch mode (ocean-devload --watch PROC SECONDS RESTARTS), started by a
 * "watch" line: if PROC is started RESTARTS more times within SECONDS, take
 * every library of the payload out of kern.exec_inject, so that its next start
 * is the stock one (no ocean-caenv: no OCEANMETAL_ALLPROCS, no CA options;
 * with oceanmetal=1 OceanMetal then registers nothing and CoreAnimation draws
 * in software). The safety net under OceanMetal's own crash guard (which acts
 * after 2 failed starts): it also covers deaths before the driver loads (dyld
 * refusing the inserted library, a crash in CoreAnimation's bring-up paths).
 */
static int
watch_main(const char *name, unsigned secs, unsigned max)
{
	static char cur[512], val[512];
	int seen[64], nseen, restarts = 0;
	nseen = find_procs(name, seen, 8);
	say("ocean-devload: watch: ");
	say(name);
	say(" for ");
	saynum(secs);
	say(" s, ");
	saynum(max);
	say(" restarts take the payload's libraries out of " INJECT_SYSCTL "\n");
	for (unsigned t = 0; t < secs; t++) {
		int cur_pids[8], n = find_procs(name, cur_pids, 8);
		for (int i = 0; i < n; i++) {
			if (!contains(seen, nseen, cur_pids[i]) && nseen < 64) {
				seen[nseen++] = cur_pids[i];
				restarts++;
				say("ocean-devload: watch: ");
				say(name);
				say(" started again as pid ");
				saynum(cur_pids[i]);
				say(" (restart ");
				saynum(restarts);
				say(" at ");
				saynum(t);
				say(" s)\n");
			}
		}
		if (restarts >= (int)max) {
			unsigned k = 0;
			if (inject_get(cur, sizeof(cur)) != 0) {
				return 1;
			}
			/* keep the groups that do not name a payload library ("LIB PROG...; LIB PROG...") */
			for (char *g = cur; *g;) {
				char *e = g;
				while (*e && *e != ';') {
					e++;
				}
				int more = *e == ';';
				*e = 0;
				while (*g == ' ') {
					g++;
				}
				if (*g && !prefix(g, MOUNT_POINT "/")) {
					for (const char *s = k ? "; " : ""; *s; s++) {
						val[k++] = *s;
					}
					for (; *g && k < sizeof(val) - 1; g++) {
						val[k++] = *g;
					}
				}
				g = more ? e + 1 : e;
			}
			val[k] = 0;
			if (inject_set(val) != 0) {
				say("ocean-devload: watch: cannot write " INJECT_SYSCTL "\n");
				return 1;
			}
			say("ocean-devload: watch: ");
			say(name);
			say(" restarted ");
			saynum(restarts);
			say(" times in ");
			saynum(t);
			say(" s: payload libraries removed, " INJECT_SYSCTL " = \"");
			say(val);
			say("\" (its next start is the stock one)\n");
			return 0;
		}
		(void)sleep(1);
	}
	say("ocean-devload: watch: ");
	say(name);
	say(restarts ? " restarted, but fewer times than the limit" : " not restarted");
	say(" within the watch time: done\n");
	return 0;
}

static char self_path[512] = "/usr/local/bin/ocean-devload";

static void
do_watch(char **argv)
{
	pid_t pid;
	char *wargv[] = { self_path, "--watch", argv[0], argv[1], argv[2] ? argv[2] : "4", NULL };
#ifdef OD_HOST
	static char root_env[300];
	char *wenv[] = { root_env, NULL };
	cat3(root_env, sizeof(root_env), "OD_ROOT=", root_prefix, NULL);
#else
	char *wenv[] = { NULL };
#endif
	int err = posix_spawn(&pid, self_path, NULL, NULL, wargv, wenv);
	if (err != 0) {
		say("ocean-devload: watch: spawn failed, error ");
		saynum(err);
		say("\n");
	}
}

/*
 * mgcache: keep MobileGestalt's answer cache in step with the device tree
 * (docs/mobilegestalt.md). libMobileGestalt rebuilds
 * com.apple.MobileGestalt.plist only when the iOS build changes or the file is
 * missing, never when the ADT changes, so every ADT change that reaches a
 * cached answer (display-scale, artwork-display-gamut, ...) needed a manual
 * move. tools/mkboot-xnu.sh puts a hash of the ADT parts MobileGestalt reads
 * into the boot-args (oceanmg=HEX, tools/mkadt_ocean.py --mg-hash); this
 * compares it with the one in MG_STAMP (the ADT the cache was built from):
 *   no oceanmg= boot-arg        nothing (boot image older than the stamp)
 *   same hash                   nothing
 *   different or no stamp       the cache file is renamed (never deleted) to
 *                               /private/var/ocean/orig/com.apple.MobileGestalt.plist.N
 *                               (lowest free N below MG_KEEP; all taken: not
 *                               moved, stamp kept, logged), then the stamp is
 *                               written; iOS rebuilds the cache from this ADT
 * Touches exactly the cache file, MG_STAMP and /private/var/ocean/orig.
 */
#define MG_CACHE "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/" \
	"Library/Caches/com.apple.MobileGestalt.plist"
#define MG_STAMP "/private/var/ocean/mg-adt-stamp"
#define MG_ORIG "/private/var/ocean/orig"
#define MG_KEEP 10

static int
mg_write_stamp(const char *hash)
{
	char tmp[512], dst[512], line[80];
	rp(tmp, sizeof(tmp), MG_STAMP ".new");
	rp(dst, sizeof(dst), MG_STAMP);
	cat3(line, sizeof(line), hash, "\n", NULL);
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) {
		return -1;
	}
	int bad = write(fd, line, slen(line)) != (ssize_t)slen(line) || fsync(fd) != 0;
	(void)close(fd);
	if (bad || rename(tmp, dst) != 0) {
		(void)unlink(tmp);
		return -1;
	}
	return 0;
}

static void
do_mgcache(void)
{
	char hash[40], old[40], path[512], cache[512];
	if (!bootarg("oceanmg=", hash, sizeof(hash))) {
		say("ocean-devload: mgcache: no oceanmg= boot-arg (boot image not from tools/mkboot-xnu.sh), "
		    "MobileGestalt cache left alone\n");
		return;
	}
	int ok = hash[0] != 0;
	for (const char *p = hash; *p; p++) {
		ok &= (*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f');
	}
	if (!ok || slen(hash) < 8 || slen(hash) > 32) {
		say("ocean-devload: mgcache: bad oceanmg= value, MobileGestalt cache left alone\n");
		return;
	}
	old[0] = 0;
	int fd = open(rp(path, sizeof(path), MG_STAMP), O_RDONLY);
	if (fd >= 0) {
		ssize_t n = read(fd, old, sizeof(old) - 1);
		(void)close(fd);
		old[n > 0 ? n : 0] = 0;
		for (char *p = old; *p; p++) {
			if (*p == '\n' || *p == ' ') {
				*p = 0;
				break;
			}
		}
	}
	if (streq(old, hash)) {
		say("ocean-devload: mgcache: ADT hash ");
		say(hash);
		say(" unchanged, MobileGestalt cache kept\n");
		return;
	}
	say("ocean-devload: mgcache: ADT hash ");
	say(old[0] ? old : "(no stamp)");
	say(" -> ");
	say(hash);
	say("\n");
	rp(cache, sizeof(cache), MG_CACHE);
	if (access(cache, 0) == 0) {
		char to[160], num[4];
		int n;
		if (mkdirs(MG_ORIG) != 0) {
			say("ocean-devload: mgcache: cannot create " MG_ORIG ", cache not moved\n");
			return;
		}
		for (n = 0; n < MG_KEEP; n++) {
			num[0] = (char)('0' + n);
			num[1] = 0;
			cat3(to, sizeof(to), MG_ORIG "/com.apple.MobileGestalt.plist.", num, NULL);
			if (access(rp(path, sizeof(path), to), 0) != 0) {
				break;
			}
		}
		if (n == MG_KEEP) {
			say("ocean-devload: mgcache: " MG_ORIG " already holds ");
			saynum(MG_KEEP);
			say(" saved caches (.0-.9): cache NOT moved, stamp kept; move old copies off the phone\n");
			return;
		}
		if (rename(cache, path) != 0) {
			say("ocean-devload: mgcache: rename failed, error ");
			saynum(errno);
			say(", cache not moved\n");
			return;
		}
		say("ocean-devload: mgcache: MobileGestalt cache moved aside to ");
		say(to);
		say(" (iOS rebuilds it from this device tree)\n");
	} else {
		say("ocean-devload: mgcache: no MobileGestalt cache (iOS builds it from this device tree)\n");
	}
	if (mkdirs("/private/var/ocean") != 0 || mg_write_stamp(hash) != 0) {
		say("ocean-devload: mgcache: cannot write " MG_STAMP ", error ");
		saynum(errno);
		say("\n");
		return;
	}
	say("ocean-devload: mgcache: wrote " MG_STAMP " = ");
	say(hash);
	say("\n");
}

static void
run_conf(char *text)
{
	char *line = text;
	int lineno = 0;
	while (*line) {
		char *end = line, *argv[MAX_ARGS + 1];
		int argc = 0;
		lineno++;
		while (*end && *end != '\n') {
			end++;
		}
		int last = *end == 0;
		*end = 0;
		/* split on blanks; # starts a comment */
		for (char *p = line; *p && argc < MAX_ARGS;) {
			while (*p == ' ' || *p == '\t' || *p == '\r') {
				*p++ = 0;
			}
			if (!*p || *p == '#') {
				break;
			}
			argv[argc++] = p;
			while (*p && *p != ' ' && *p != '\t' && *p != '\r') {
				p++;
			}
		}
		argv[argc] = NULL;
		if (argc == 0) {
			;
		} else if (streq(argv[0], "env") && argc == 2) {
			if (nenv < MAX_ENV) {
				envp[nenv++] = argv[1];
				envp[nenv] = NULL;
			} else {
				say("ocean-devload: too many env lines\n");
			}
		} else if (streq(argv[0], "sleep") && argc == 2) {
			unsigned s = 0;
			for (const char *q = argv[1]; *q >= '0' && *q <= '9'; q++) {
				s = s * 10 + (unsigned)(*q - '0');
			}
			say("ocean-devload: sleep ");
			saynum(s);
			say("\n");
			(void)sleep(s);
		} else if ((streq(argv[0], "run") || streq(argv[0], "wait")) && argc >= 2) {
			spawn(argv + 1, argv[0][0] == 'w');
		} else if (streq(argv[0], "inject") && argc >= 3) {
			do_inject(argv + 1);
		} else if (streq(argv[0], "leanallow") && argc >= 2) {
		do_leanallow(argv + 1);
	} else if (streq(argv[0], "caenv") && argc == 3) {
			say("ocean-devload: caenv ");
			say(argv[1]);
			say(" ");
			say(argv[2]);
			say(" (set in that program by an injected ocean-caenv.dylib)\n");
		} else if (streq(argv[0], "kickstart") && (argc == 2 || argc == 3)) {
			do_kickstart(argv + 1);
		} else if (streq(argv[0], "waitgpu") && argc == 2) {
			do_waitgpu(argv[1]);
		} else if (streq(argv[0], "watch") && (argc == 3 || argc == 4)) {
			do_watch(argv + 1);
		} else if (streq(argv[0], "mgcache") && argc == 1) {
			do_mgcache();
		} else {
			say("ocean-devload: " CONF " line ");
			saynum(lineno);
			say(": not understood: ");
			say(argv[0]);
			say("\n");
		}
		if (last) {
			break;
		}
		line = end + 1;
	}
}

static void
show_file(const char *abs, const char *label)
{
	static char buf[256];
	char path[512];
	int fd = open(rp(path, sizeof(path), abs), O_RDONLY);
	if (fd < 0) {
		return;
	}
	ssize_t n = read(fd, buf, sizeof(buf) - 1);
	(void)close(fd);
	if (n <= 0) {
		return;
	}
	buf[n] = 0;
	for (ssize_t i = 0; i < n; i++) {
		if (buf[i] == '\n') {
			buf[i] = 0;
		}
	}
	say(label);
	say(buf);
	say("\n");
}

int main(int argc, char **argv);

int
main(int argc, char **argv)
{
	static char conf[16384];
	char path[512], mnt[512];
#ifdef OD_HOST
	if (getenv("OD_ROOT")) {
		cat3(root_prefix, sizeof(root_prefix), getenv("OD_ROOT"), NULL, NULL);
	}
#endif
	/* our own path, for the watcher: the root's /usr/local/bin/ocean-devload, or a newer copy in
	 * the payload started by "wait bin/ocean-devload --conf FILE" (relative to the mount point) */
	if (argc > 0 && argv[0][0] == '/') {
		cat3(self_path, sizeof(self_path), argv[0], NULL, NULL);
	} else if (argc > 0 && argv[0][0]) {
		cat3(self_path, sizeof(self_path), root_prefix, MOUNT_POINT "/", argv[0]);
	}
	if (argc == 5 && streq(argv[1], "--watch")) {
		return watch_main(argv[2], parse_u(argv[3]), parse_u(argv[4]));
	}
	/* --conf FILE: run FILE's lines (in the payload unless absolute) on the mounted payload. The
	 * payload ships its own loader this way, so lines newer than the root's loader (inject,
	 * kickstart, watch) need no root-image install: devpayload.conf says
	 * "wait bin/ocean-devload --conf m9.conf" */
	const char *conf_name = MOUNT_POINT "/" CONF;
	char conf_buf[512];
	int nested = argc == 3 && streq(argv[1], "--conf");
	if (nested) {
		conf_name = argv[2][0] == '/' ? argv[2] : cat3(conf_buf, sizeof(conf_buf), MOUNT_POINT "/", argv[2], NULL);
	}
	int mode = bootarg_oceandev();
	if (mode == 0) {
		say("ocean-devload: oceandev=0, payload ignored\n");
		return 0;
	}
	rp(mnt, sizeof(mnt), MOUNT_POINT);
	if (nested) {
		if (access(rp(path, sizeof(path), MOUNT_POINT "/" CONF), 0) != 0) {
			say("ocean-devload: --conf: no payload mounted at " MOUNT_POINT "\n");
			return 1;
		}
		say("ocean-devload: running ");
		say(conf_name);
		say("\n");
	} else if (access(rp(path, sizeof(path), MOUNT_POINT "/" CONF), 0) == 0) {
		say("ocean-devload: payload already mounted at " MOUNT_POINT "\n");
	} else {
		if (access(rp(path, sizeof(path), DEVICE), 0) != 0) {
			say("ocean-devload: no " DEVICE " (boot image without a dev payload)\n");
			return 0;
		}
		if (!payload_present()) {
			return 0;
		}
		if (mkdirs(MOUNT_POINT) != 0) {
			say("ocean-devload: cannot create " MOUNT_POINT ", error ");
			saynum(errno);
			say("\n");
			return 1;
		}
		if (do_mount(mnt) != 0) {
			say("ocean-devload: mount " DEVICE " on " MOUNT_POINT " failed, error ");
			saynum(errno);
			say("\n");
			return 1;
		}
		say("ocean-devload: " DEVICE " mounted read-only on " MOUNT_POINT "\n");
	}
	if (!nested) {
		show_file(MOUNT_POINT "/devpayload.id", "ocean-devload: payload ");
	}
	if (mode == 1) {
		say("ocean-devload: oceandev=1, jobs not run\n");
		return 0;
	}
	int fd = open(rp(path, sizeof(path), conf_name), O_RDONLY);
	if (fd < 0) {
		say("ocean-devload: no ");
		say(conf_name);
		say(", nothing to run\n");
		return nested;
	}
	ssize_t n = 0, r;
	while (n < (ssize_t)sizeof(conf) - 1 && (r = read(fd, conf + n, sizeof(conf) - 1 - (size_t)n)) > 0) {
		n += r;
	}
	(void)close(fd);
	conf[n < 0 ? 0 : n] = 0;

	cat3(env_dev, sizeof(env_dev), "OCEAN_DEV=", mnt, NULL);
	cat3(env_path, sizeof(env_path), "PATH=", mnt, "/bin:/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin");
	envp[nenv++] = env_path;
	envp[nenv++] = env_dev;
	envp[nenv++] = "HOME=/var/root";
#ifdef OD_HOST
	/* host test: a nested loader (--conf) needs the fake root too */
	static char host_env[4][600];
	const char *keys[4] = { "OD_ROOT", "OD_PAYLOAD_TOOL", "OD_BOOTARGS", "OD_BOOTTIME" };
	for (int i = 0; i < 4; i++) {
		if (getenv(keys[i])) {
			envp[nenv++] = cat3(host_env[i], sizeof(host_env[i]), keys[i], "=", getenv(keys[i]));
		}
	}
#endif
	envp[nenv] = NULL;
	run_conf(conf);
	say(nested ? "ocean-devload: done (" : "ocean-devload: done");
	say(nested ? conf_name : "");
	say(nested ? ")\n" : "\n");
	return 0;
}
