/*
 * ocean-caenv.dylib: environment for a program launchd starts, without
 * touching its launchd job (docs/m9-bringup.md).
 *
 * CoreAnimation reads its debug options (CA_DISABLE_TILE_SHADERS, ...) once
 * per process with getenv(); the CFPreferences domain com.apple.coreanimation
 * is only consulted on internal builds (init_debug checks
 * os_variant_has_internal_ui first), so on 16.7.16 the environment is the one
 * way in. launchd's job for backboardd sets none, and changing its plist would
 * change the root image. Instead the payload's devpayload.conf says
 *
 *     caenv backboardd CA_DISABLE_TILE_SHADERS=1
 *     inject lib/ocean-caenv.dylib backboardd
 *     kickstart com.apple.backboardd
 * (in m9.conf, run by the payload's own loader: see ocean-devload.c --conf)
 *
 * ocean-devload adds this library to the kernel's kern.exec_inject (topaz
 * patch 0919: the named programs start with DYLD_INSERT_LIBRARIES=it) and
 * restarts backboardd. dyld runs an inserted library's initialiser right
 * after libSystem's, before any framework's, so the setenv() calls below
 * happen before QuartzCore or OceanMetal look at the environment.
 *
 * The constructor reads /private/var/ocean/dev/devpayload.conf and m9.conf
 * (tools/ocean-devpayload.sh --m9 writes the caenv lines into m9.conf;
 * $OCEAN_CAENV_CONF replaces both, for the PC test) and does
 * setenv(NAME, VALUE, 1) for every "caenv PROG NAME=VALUE" line whose PROG is
 * this program's name or "*". One line to /dev/console lists what it set.
 * Nothing else: no threads, no other libraries, no failure path that could
 * stop the program (an unreadable conf just sets nothing).
 *
 * Built by tools/oceandev/build.sh (phone: arm64 MH_DYLIB against
 * libSystem.tbd; -DOD_HOST: a Linux shared object that host-test.sh preloads).
 * SPDX-License-Identifier: MIT
 */
#ifdef OD_HOST
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>
static const char *
progname(void)
{
	return program_invocation_short_name;
}
#else
typedef unsigned long size_t;
typedef long ssize_t;
#define NULL ((void *)0)
#define O_RDONLY 0
#define O_WRONLY 1
#define O_NOCTTY 0x20000
int open(const char *path, int flags, ...);
int close(int fd);
ssize_t read(int fd, void *buf, size_t n);
ssize_t write(int fd, const void *buf, size_t n);
int setenv(const char *name, const char *value, int overwrite);
char *getenv(const char *name);
int getpid(void);
const char *getprogname(void);
static const char *
progname(void)
{
	return getprogname();
}
#endif

#define CONF "/private/var/ocean/dev/devpayload.conf"
#define M9CONF "/private/var/ocean/dev/m9.conf"

static int
eq(const char *a, const char *b)
{
	while (*a && *a == *b) {
		a++;
		b++;
	}
	return *a == *b;
}

static void
add(char *dst, unsigned *n, unsigned size, const char *s)
{
	while (*s && *n + 2 < size) {
		dst[(*n)++] = *s++;
	}
	dst[*n] = 0;
}

static void
add_num(char *dst, unsigned *n, unsigned size, unsigned v)
{
	char t[12];
	int i = 11;
	t[i] = 0;
	do {
		t[--i] = (char)('0' + v % 10);
		v /= 10;
	} while (v && i > 0);
	add(dst, n, size, t + i);
}

__attribute__((constructor)) static void
ocean_caenv_init(void)
{
	static char conf[16384], msg[1024];
	const char *paths[2] = { getenv("OCEAN_CAENV_CONF"), NULL };
	const char *me = progname();
	unsigned m = 0, nset = 0;
	int nread = 0;
	if (paths[0] == NULL || paths[0][0] == 0) {
		paths[0] = CONF;
		paths[1] = M9CONF;
	}
	if (me == NULL) {
		me = "?";
	}
	ssize_t len = 0, r;
	for (int i = 0; i < 2 && paths[i]; i++) {
		int fd = open(paths[i], O_RDONLY);
		if (fd < 0) {
			continue;
		}
		nread++;
		while (len < (ssize_t)sizeof(conf) - 2 && (r = read(fd, conf + len, sizeof(conf) - 2 - (size_t)len)) > 0) {
			len += r;
		}
		conf[len++] = '\n';
		(void)close(fd);
	}
	conf[len > 0 ? len : 0] = 0;
	add(msg, &m, sizeof(msg), "ocean-caenv[");
	add_num(msg, &m, sizeof(msg), (unsigned)getpid());
	add(msg, &m, sizeof(msg), " ");
	add(msg, &m, sizeof(msg), me);
	add(msg, &m, sizeof(msg), "]:");
	for (char *line = conf; *line;) {
		char *end = line, *w[4];
		int nw = 0;
		while (*end && *end != '\n') {
			end++;
		}
		int last = *end == 0;
		*end = 0;
		for (char *p = line; *p && nw < 4;) {
			while (*p == ' ' || *p == '\t' || *p == '\r') {
				*p++ = 0;
			}
			if (!*p || *p == '#') {
				break;
			}
			w[nw++] = p;
			while (*p && *p != ' ' && *p != '\t' && *p != '\r') {
				p++;
			}
		}
		if (nw == 3 && eq(w[0], "caenv") && (eq(w[1], me) || eq(w[1], "*"))) {
			char *v = w[2];
			while (*v && *v != '=') {
				v++;
			}
			if (*v == '=' && v != w[2]) {
				*v++ = 0;
				if (setenv(w[2], v, 1) == 0) {
					nset++;
					add(msg, &m, sizeof(msg), " ");
					add(msg, &m, sizeof(msg), w[2]);
					add(msg, &m, sizeof(msg), "=");
					add(msg, &m, sizeof(msg), v);
				}
			}
		}
		if (last) {
			break;
		}
		line = end + 1;
	}
	if (nread == 0) {
		add(msg, &m, sizeof(msg), " cannot read ");
		add(msg, &m, sizeof(msg), paths[0]);
	} else if (nset == 0) {
		add(msg, &m, sizeof(msg), " no caenv lines for this program");
	}
	add(msg, &m, sizeof(msg), "\n");
#ifdef OD_HOST
	(void)!write(2, msg, m);
#else
	int con = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (con >= 0) {
		(void)write(con, msg, m);
		(void)close(con);
	}
#endif
}
