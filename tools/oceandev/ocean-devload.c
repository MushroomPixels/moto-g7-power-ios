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
 *      A PATH without a leading / is relative to the mount point. Jobs run
 *      as root with stdout/stderr = ours (/dev/console) and get
 *      OCEAN_DEV=/private/var/ocean/dev and PATH=$OCEAN_DEV/bin:...
 *
 * Boot-arg oceandev=0: do nothing; oceandev=1: mount only, run no jobs.
 * Nothing is written to the root: the payload lives in RAM and is gone at
 * the next boot without one.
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
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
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
#define EEXIST 17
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

/* boot-arg oceandev=N, -1 when absent */
static int
bootarg_oceandev(void)
{
	static char args[1024];
	size_t len = sizeof(args) - 1;
#ifdef OD_HOST
	const char *e = getenv("OD_BOOTARGS");
	len = 0;
	for (; e && *e && len < sizeof(args) - 1; e++) {
		args[len++] = *e;
	}
	args[len] = 0;
#else
	if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) != 0) {
		return -1;
	}
	args[len < sizeof(args) ? len : sizeof(args) - 1] = 0;
#endif
	for (char *p = args; *p; p++) {
		if ((p == args || p[-1] == ' ') && prefix(p, "oceandev=")) {
			int v = 0;
			for (p += 9; *p >= '0' && *p <= '9'; p++) {
				v = v * 10 + (*p - '0');
			}
			return v;
		}
	}
	return -1;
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
	(void)argc;
	(void)argv;
#ifdef OD_HOST
	if (getenv("OD_ROOT")) {
		cat3(root_prefix, sizeof(root_prefix), getenv("OD_ROOT"), NULL, NULL);
	}
#endif
	int mode = bootarg_oceandev();
	if (mode == 0) {
		say("ocean-devload: oceandev=0, payload ignored\n");
		return 0;
	}
	rp(mnt, sizeof(mnt), MOUNT_POINT);
	if (access(rp(path, sizeof(path), MOUNT_POINT "/" CONF), 0) == 0) {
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
	show_file(MOUNT_POINT "/devpayload.id", "ocean-devload: payload ");
	if (mode == 1) {
		say("ocean-devload: oceandev=1, jobs not run\n");
		return 0;
	}
	int fd = open(rp(path, sizeof(path), MOUNT_POINT "/" CONF), O_RDONLY);
	if (fd < 0) {
		say("ocean-devload: no " CONF ", nothing to run\n");
		return 0;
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
	envp[nenv] = NULL;
	run_conf(conf);
	say("ocean-devload: done\n");
	return 0;
}
