/*
 * ocean-putfile: copy one file from the dev payload into the iOS root, with an
 * owner and mode, atomically (write DST.ocean-new, fsync, rename):
 *
 *   ocean-putfile SRC DST UID GID MODE(octal)
 *
 * Run by ocean-devload from a payload conf line, e.g. the status bar setting
 * (docs/wallpaper-statusbar.md):
 *   wait bin/ocean-putfile prefs/com.apple.UIKit.plist
 *        /private/var/mobile/Library/Preferences/com.apple.UIKit.plist 501 501 600
 * Refuses a DST outside /private/var/mobile/Library/Preferences/ so a payload
 * can't use it to change system files.
 *
 *   ocean-putfile --move-mg-cache
 *
 * moves MobileGestalt's answer cache aside (never deletes it) to
 * /private/var/ocean/orig/com.apple.MobileGestalt.plist.N so iOS rebuilds it from
 * the device tree on the next boot (docs/display-scaling.md: the @2x scale).
 * That one path only. The dev payload's "mgcache" line (ocean-devload) now does
 * this by itself when the ADT changes (docs/mobilegestalt.md); this stays for
 * a forced rebuild. Freestanding like ocean-devload.
 * SPDX-License-Identifier: MIT
 */
typedef unsigned long size_t;
typedef long ssize_t;
typedef unsigned int uid_t;
typedef unsigned int gid_t;
typedef unsigned short mode_t;

int open(const char *path, int flags, ...);
int close(int fd);
ssize_t read(int fd, void *buf, size_t n);
ssize_t write(int fd, const void *buf, size_t n);
int fchown(int fd, uid_t uid, gid_t gid);
int fchmod(int fd, mode_t mode);
int fsync(int fd);
int rename(const char *from, const char *to);
int unlink(const char *path);
int mkdir(const char *path, mode_t mode);
int access(const char *path, int mode);
int *__error(void);

#define O_RDONLY 0x0000
#define O_WRONLY 0x0001
#define O_CREAT 0x0200
#define O_TRUNC 0x0400
#define O_NOCTTY 0x20000
#define O_CLOEXEC 0x01000000

static const char ALLOWED[] = "/private/var/mobile/Library/Preferences/";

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
say(const char *a, const char *b)
{
	char line[600];
	size_t n = 0;
	const char *p[3] = { "ocean-putfile: ", a, b };
	for (int i = 0; i < 3; i++) {
		for (const char *s = p[i]; s && *s && n < sizeof(line) - 2; s++) {
			line[n++] = *s;
		}
	}
	line[n++] = '\n';
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);
	if (fd >= 0) {
		(void)write(fd, line, n);
		(void)close(fd);
	}
}

static unsigned long
num(const char *s, unsigned base, int *ok)
{
	unsigned long v = 0;
	*ok = *s != 0;
	for (; *s; s++) {
		unsigned d = (unsigned)(*s - '0');
		if (d >= base) {
			*ok = 0;
			return 0;
		}
		v = v * base + d;
	}
	return v;
}

static const char MG_CACHE[] =
    "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/"
    "com.apple.MobileGestalt.plist";

static int
move_mg_cache(void)
{
	if (access(MG_CACHE, 0) != 0) {
		say("no MobileGestalt cache to move (already rebuilt or moved): ", MG_CACHE);
		return 0;
	}
	(void)mkdir("/private/var/ocean", 0755);
	(void)mkdir("/private/var/ocean/orig", 0755);
	char to[96] = "/private/var/ocean/orig/com.apple.MobileGestalt.plist.";
	size_t b = slen(to);
	for (int n = 0; n < 100; n++) {
		size_t k = b;
		if (n >= 10) {
			to[k++] = (char)('0' + n / 10);
		}
		to[k++] = (char)('0' + n % 10);
		to[k] = 0;
		if (access(to, 0) == 0) {
			continue;
		}
		if (rename(MG_CACHE, to) != 0) {
			say("rename failed for ", MG_CACHE);
			return 1;
		}
		say("moved the MobileGestalt cache aside to ", to);
		return 0;
	}
	say("too many saved MobileGestalt caches in ", "/private/var/ocean/orig");
	return 1;
}

int
main(int argc, char **argv)
{
	if (argc == 2 && argv[1][0] == '-' && argv[1][1] == '-' && argv[1][2] == 'm') {
		const char *want = "--move-mg-cache";
		const char *a = argv[1];
		size_t i = 0;
		while (want[i] && a[i] == want[i]) {
			i++;
		}
		if (!want[i] && !a[i]) {
			return move_mg_cache();
		}
	}
	if (argc != 6) {
		say("usage: ocean-putfile SRC DST UID GID MODE", "");
		return 2;
	}
	const char *src = argv[1], *dst = argv[2];
	size_t al = slen(ALLOWED), dl = slen(dst);
	int ok = dl > al && dl < 400;
	for (size_t i = 0; ok && i < al; i++) {
		ok = dst[i] == ALLOWED[i];
	}
	for (size_t i = al; ok && i < dl; i++) {
		ok = dst[i] != '/' && !(dst[i] == '.' && dst[i + 1] == '.');
	}
	if (!ok) {
		say("refused (only files directly in /private/var/mobile/Library/Preferences/): ", dst);
		return 2;
	}
	int ok1, ok2, ok3;
	uid_t uid = (uid_t)num(argv[3], 10, &ok1);
	gid_t gid = (gid_t)num(argv[4], 10, &ok2);
	mode_t mode = (mode_t)num(argv[5], 8, &ok3);
	if (!ok1 || !ok2 || !ok3 || mode > 0777) {
		say("bad UID/GID/MODE", "");
		return 2;
	}
	static char buf[65536];
	int in = open(src, O_RDONLY | O_CLOEXEC);
	if (in < 0) {
		say("cannot open ", src);
		return 1;
	}
	ssize_t n = read(in, buf, sizeof(buf));
	(void)close(in);
	if (n <= 0 || n == (ssize_t)sizeof(buf)) {
		say("empty or too large: ", src);
		return 1;
	}
	char tmp[420];
	size_t t = 0;
	for (size_t i = 0; i < dl; i++) {
		tmp[t++] = dst[i];
	}
	const char *suf = ".ocean-new";
	for (size_t i = 0; suf[i]; i++) {
		tmp[t++] = suf[i];
	}
	tmp[t] = 0;
	int out = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (out < 0) {
		say("cannot create ", tmp);
		return 1;
	}
	int bad = write(out, buf, (size_t)n) != n || fchown(out, uid, gid) != 0 || fchmod(out, mode) != 0 ||
	    fsync(out) != 0;
	(void)close(out);
	if (bad || rename(tmp, dst) != 0) {
		(void)unlink(tmp);
		say("write/chown/rename failed for ", dst);
		return 1;
	}
	say("wrote ", dst);
	return 0;
}
