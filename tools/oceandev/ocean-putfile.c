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
 * a forced rebuild.
 *
 * Wallpaper 7400's PNG layers (docs/wallpaper-statusbar.md section 8):
 *
 *   ocean-putfile --wallpaper SRC DST
 *   ocean-putfile --wallpaper-list LIST
 *   ocean-putfile --wallpaper-restore
 *
 * DST must be inside one of the three NAME.ca directories of WALLPAPER_BUNDLE
 * below (the iPhone X variant of "WWDC 2022", the poster the phone shows) and be
 * either NAME.ca/main.caml or NAME.ca/assets/X.png where NAME.ca/assets/X.HEIC
 * exists. Nothing else is written there; no directory is made. Owner and mode
 * come from the .ca's existing main.caml. A DST that already has SRC's bytes is
 * left alone. Before a main.caml is replaced the first time, the original is
 * copied to /private/var/ocean/orig/NAME.ca.main.caml (never overwritten).
 * LIST holds one path per line relative to the bundle ("NAME.ca/assets/X.png");
 * each SRC is that path relative to LIST's directory (spaces allowed: the conf
 * lines of ocean-devload can't quote). --wallpaper-restore copies those saved
 * main.caml files back (the PNG files stay, unused).
 *
 * Freestanding like ocean-devload. With -DOD_HOST (tools/oceandev/build.sh) it
 * builds for Linux, and $OD_ROOT prefixes every absolute path
 * (tools/oceandev/host-test.sh); messages then go to stderr.
 * SPDX-License-Identifier: MIT
 */
#ifdef OD_HOST
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
#define O_CLOEXEC_ 0
#define O_NOCTTY_ 0
#else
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
/* struct stat of arm64 Darwin (64-bit inodes, the only layout there) */
struct stat {
	int st_dev;
	unsigned short st_mode, st_nlink;
	unsigned long long st_ino;
	unsigned int st_uid, st_gid;
	int st_rdev;
	long long st_times[8];  /* atime, mtime, ctime, birthtime: tv_sec, tv_nsec */
	long long st_size, st_blocks;
	int st_blksize;
	unsigned int st_flags, st_gen;
	int st_lspare;
	long long st_qspare[2];
};
_Static_assert(sizeof(struct stat) == 144 && __builtin_offsetof(struct stat, st_uid) == 16 &&
		       __builtin_offsetof(struct stat, st_size) == 96,
	       "arm64 Darwin struct stat");
int stat(const char *path, struct stat *st);

#define O_RDONLY 0x0000
#define O_WRONLY 0x0001
#define O_CREAT 0x0200
#define O_TRUNC 0x0400
#define O_NOCTTY_ 0x20000
#define O_CLOEXEC_ 0x01000000
#endif
#define S_IFMT_ 0170000
#define S_IFREG_ 0100000
#define S_IFDIR_ 0040000

static const char ALLOWED[] = "/private/var/mobile/Library/Preferences/";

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
say3(const char *a, const char *b, const char *c)
{
	char line[700];
	size_t n = 0;
	const char *p[4] = { "ocean-putfile: ", a, b, c };
	for (int i = 0; i < 4; i++) {
		for (const char *s = p[i]; s && *s && n < sizeof(line) - 2; s++) {
			line[n++] = *s;
		}
	}
	line[n++] = '\n';
#ifdef OD_HOST
	(void)write(2, line, n);
#else
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY_ | O_CLOEXEC_);
	if (fd >= 0) {
		(void)write(fd, line, n);
		(void)close(fd);
	}
#endif
}

static void
say(const char *a, const char *b)
{
	say3(a, b, 0);
}

/* dst = a + b + c; 0 if it does not fit */
static char *
cat3(char *dst, size_t n, const char *a, const char *b, const char *c)
{
	size_t i = 0;
	const char *parts[3] = { a, b, c };
	for (int p = 0; p < 3; p++) {
		for (const char *s = parts[p]; s && *s; s++) {
			if (i + 1 >= n) {
				return 0;
			}
			dst[i++] = *s;
		}
	}
	dst[i] = 0;
	return dst;
}

/* the path as this process opens it: $OD_ROOT + an absolute device path (host test only) */
static const char *
rp(char *dst, size_t n, const char *path)
{
	if (path[0] != '/' || !root_prefix[0]) {
		return path;
	}
	return cat3(dst, n, root_prefix, path, 0);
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
starts(const char *s, const char *p)
{
	while (*p) {
		if (*s++ != *p++) {
			return 0;
		}
	}
	return 1;
}

static int
ends(const char *s, const char *e)
{
	size_t a = slen(s), b = slen(e);
	return a >= b && streq(s + a - b, e);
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

/* stat of a device path; S_IFMT_ type wanted (0: does not exist or other type) */
static int
stat_is(const char *dev, unsigned type, struct stat *st)
{
	char b[600];
	const char *p = rp(b, sizeof(b), dev);
	return p && stat(p, st) == 0 && (st->st_mode & S_IFMT_) == type;
}

static const char MG_CACHE[] =
    "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/"
    "com.apple.MobileGestalt.plist";

static int
move_mg_cache(void)
{
	char a[600], b[600];
	if (access(rp(a, sizeof(a), MG_CACHE), 0) != 0) {
		say("no MobileGestalt cache to move (already rebuilt or moved): ", MG_CACHE);
		return 0;
	}
	(void)mkdir(rp(b, sizeof(b), "/private/var/ocean"), 0755);
	(void)mkdir(rp(b, sizeof(b), "/private/var/ocean/orig"), 0755);
	char to[96] = "/private/var/ocean/orig/com.apple.MobileGestalt.plist.";
	size_t base = slen(to);
	for (int n = 0; n < 100; n++) {
		size_t k = base;
		if (n >= 10) {
			to[k++] = (char)('0' + n / 10);
		}
		to[k++] = (char)('0' + n % 10);
		to[k] = 0;
		if (access(rp(b, sizeof(b), to), 0) == 0) {
			continue;
		}
		if (rename(a, b) != 0) {
			say("rename failed for ", MG_CACHE);
			return 1;
		}
		say("moved the MobileGestalt cache aside to ", to);
		return 0;
	}
	say("too many saved MobileGestalt caches in ", "/private/var/ocean/orig");
	return 1;
}

static char buf[65536], buf2[65536];

/*
 * Copy the file SRC (opened path) to DST (device path) atomically: DST.ocean-new,
 * owner/mode, fsync, rename. 0 on success.
 */
static int
put(const char *src, const char *dst, unsigned uid, unsigned gid, unsigned mode)
{
	char d[600], tmpdev[600], tmp[600];
	if (!rp(d, sizeof(d), dst) || !cat3(tmpdev, sizeof(tmpdev), dst, ".ocean-new", 0) ||
	    !rp(tmp, sizeof(tmp), tmpdev)) {
		say("path too long: ", dst);
		return 1;
	}
	int in = open(src, O_RDONLY | O_CLOEXEC_);
	if (in < 0) {
		say("cannot open ", src);
		return 1;
	}
	int out = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC_, 0600);
	if (out < 0) {
		(void)close(in);
		say("cannot create ", tmpdev);
		return 1;
	}
	int bad = 0;
	long total = 0;
	for (;;) {
		ssize_t n = read(in, buf, sizeof(buf));
		if (n < 0) {
			bad = 1;
		}
		if (n <= 0) {
			break;
		}
		if (write(out, buf, (size_t)n) != n) {
			bad = 1;
			break;
		}
		total += n;
	}
	(void)close(in);
	bad = bad || total == 0 || fchown(out, uid, gid) != 0 || fchmod(out, (mode_t)mode) != 0 || fsync(out) != 0;
	(void)close(out);
	if (bad || rename(tmp, d) != 0) {
		(void)unlink(tmp);
		say("write/chown/rename failed for ", dst);
		return 1;
	}
	return 0;
}

/* 1 if the files (opened paths) have the same bytes */
static int
same(const char *a, const char *b)
{
	int fa = open(a, O_RDONLY | O_CLOEXEC_), fb = fa < 0 ? -1 : open(b, O_RDONLY | O_CLOEXEC_);
	int eq = fa >= 0 && fb >= 0;
	while (eq) {
		ssize_t na = read(fa, buf, sizeof(buf));
		ssize_t nb = 0, k;
		while (na > 0 && nb < na && (k = read(fb, buf2 + nb, (size_t)(na - nb))) > 0) {
			nb += k;
		}
		if (na < 0 || na != nb) {
			eq = 0;
			break;
		}
		if (na == 0) {
			eq = read(fb, buf2, 1) == 0;
			break;
		}
		for (ssize_t i = 0; i < na; i++) {
			if (buf[i] != buf2[i]) {
				eq = 0;
				break;
			}
		}
	}
	if (fa >= 0) {
		(void)close(fa);
	}
	if (fb >= 0) {
		(void)close(fb);
	}
	return eq;
}

/* --- wallpaper 7400 ------------------------------------------------------- */

#define WALLPAPER_BUNDLE                                                                     \
	"/Library/Wallpaper/Collections/iOS_16~iphone.wallpaperCollection/Wallpapers/"     \
	"7400.WWDC_2022-375w-812h@3x~iphone.wallpaper"
static const char *const WALLPAPER_CA[] = {
	"7400.WWDC_2022_Background-375w-812h@3x~iphone.ca",
	"7400.WWDC_2022_Floating-375w-812h@3x~iphone.ca",
	"7400.WWDC_2022_Foreground-375w-812h@3x~iphone.ca",
};
#define N_CA 3
#define ORIG "/private/var/ocean/orig"

/*
 * Check REL ("NAME.ca/main.caml" or "NAME.ca/assets/X.png", relative to the bundle).
 * Returns the index of NAME.ca, or -1 (with the reason in *why). *is_caml set for
 * main.caml.
 */
static int
wallpaper_rel(const char *rel, int *is_caml, const char **why)
{
	int ca = -1;
	size_t cl = 0;
	for (int i = 0; i < N_CA; i++) {
		cl = slen(WALLPAPER_CA[i]);
		if (starts(rel, WALLPAPER_CA[i]) && rel[cl] == '/') {
			ca = i;
			break;
		}
	}
	if (ca < 0) {
		*why = "not in one of 7400's three .ca directories";
		return -1;
	}
	const char *r = rel + cl + 1;
	*is_caml = streq(r, "main.caml");
	if (*is_caml) {
		return ca;
	}
	if (!starts(r, "assets/")) {
		*why = "only main.caml or assets/X.png";
		return -1;
	}
	const char *name = r + 7;
	size_t nl = slen(name);
	if (nl < 5 || nl > 120 || name[0] == '.' || !ends(name, ".png")) {
		*why = "asset name must be X.png (no leading dot, at most 120 characters)";
		return -1;
	}
	for (size_t i = 0; i < nl; i++) {
		unsigned char c = (unsigned char)name[i];
		if (c == '/' || c < 0x20 || c == 0x7f) {
			*why = "asset name with '/' or a control character";
			return -1;
		}
	}
	return ca;
}

/* install SRC (opened path) at the bundle-relative REL, or say why not */
static int
wallpaper_put(const char *src, const char *rel)
{
	int is_caml = 0;
	const char *why = 0;
	int ca = wallpaper_rel(rel, &is_caml, &why);
	char dst[600], ref[600], heic[600], msg[300];
	if (ca < 0) {
		say3("wallpaper: refused (", cat3(msg, sizeof(msg), why, "): ", 0), rel);
		return 2;
	}
	if (!cat3(dst, sizeof(dst), WALLPAPER_BUNDLE "/", rel, 0) ||
	    !cat3(ref, sizeof(ref), WALLPAPER_BUNDLE "/", WALLPAPER_CA[ca], "/main.caml")) {
		say("wallpaper: path too long: ", rel);
		return 2;
	}
	struct stat rs, st;
	if (!stat_is(ref, S_IFREG_, &rs)) {
		say("wallpaper: refused, no such wallpaper on this root: ", ref);
		return 2;
	}
	if (!is_caml) {
		/* only a PNG twin of an existing HEIC layer */
		size_t n = slen(dst);
		if (!cat3(heic, sizeof(heic), dst, 0, 0) || n < 4) {
			return 2;
		}
		cat3(heic + n - 4, sizeof(heic) - (n - 4), ".HEIC", 0, 0);
		if (!stat_is(heic, S_IFREG_, &st)) {
			say("wallpaper: refused, no HEIC layer of that name: ", heic);
			return 2;
		}
	}
	char d[600];
	const char *dp = rp(d, sizeof(d), dst);
	if (!dp) {
		say("wallpaper: path too long: ", dst);
		return 2;
	}
	int exists = stat_is(dst, S_IFREG_, &st);
	if (!exists && access(dp, 0) == 0) {
		say("wallpaper: refused, not a plain file: ", dst);
		return 2;
	}
	if (exists && same(src, dp)) {
		say("wallpaper: unchanged ", dst);
		return 0;
	}
	if (is_caml && exists) {
		char bak[300], b[600];
		cat3(bak, sizeof(bak), ORIG "/", WALLPAPER_CA[ca], ".main.caml");
		if (stat_is(bak, S_IFREG_, &st)) {
			say("wallpaper: original kept from an earlier run: ", bak);
		} else {
			(void)mkdir(rp(b, sizeof(b), "/private/var/ocean"), 0755);
			(void)mkdir(rp(b, sizeof(b), ORIG), 0755);
			if (put(dp, bak, rs.st_uid, rs.st_gid, rs.st_mode & 07777) != 0) {
				say("wallpaper: cannot save the original, main.caml NOT replaced: ", dst);
				return 1;
			}
			say("wallpaper: saved the original to ", bak);
		}
	}
	if (put(src, dst, rs.st_uid, rs.st_gid, rs.st_mode & 07777) != 0) {
		return 1;
	}
	say("wallpaper: wrote ", dst);
	return 0;
}

/* --wallpaper SRC DST: DST a full device path */
static int
wallpaper_one(const char *src, const char *dst)
{
	static const char b[] = WALLPAPER_BUNDLE "/";
	char s[600];
	if (!starts(dst, b)) {
		say("wallpaper: refused (only inside " WALLPAPER_BUNDLE "): ", dst);
		return 2;
	}
	const char *sp = rp(s, sizeof(s), src);
	if (!sp) {
		return 2;
	}
	return wallpaper_put(sp, dst + sizeof(b) - 1);
}

/* --wallpaper-list LIST: every line a bundle-relative path; SRC = LIST's directory + line */
static int
wallpaper_list(const char *list)
{
	static char text[8192];
	char l[600], src[1200];
	const char *lp = rp(l, sizeof(l), list);
	int fd = lp ? open(lp, O_RDONLY | O_CLOEXEC_) : -1;
	if (fd < 0) {
		say("wallpaper: cannot open ", list);
		return 1;
	}
	ssize_t n = read(fd, text, sizeof(text) - 1);
	(void)close(fd);
	if (n <= 0 || n == (ssize_t)sizeof(text) - 1) {
		say("wallpaper: empty or too large: ", list);
		return 1;
	}
	text[n] = 0;
	/* LIST's directory as opened */
	size_t dl = slen(lp);
	while (dl > 0 && lp[dl - 1] != '/') {
		dl--;
	}
	if (dl == 0 || dl >= sizeof(src) - 200) {
		say("wallpaper: bad list path ", list);
		return 1;
	}
	int rc = 0, files = 0;
	for (char *line = text; *line;) {
		char *end = line;
		while (*end && *end != '\n') {
			end++;
		}
		int last = *end == 0;
		*end = 0;
		if (*line && *line != '#') {
			for (size_t i = 0; i < dl; i++) {
				src[i] = lp[i];
			}
			if (!cat3(src + dl, sizeof(src) - dl, line, 0, 0)) {
				say("wallpaper: path too long: ", line);
				rc = 2;
			} else {
				int r = wallpaper_put(src, line);
				rc = r > rc ? r : rc;
				files++;
			}
		}
		if (last) {
			break;
		}
		line = end + 1;
	}
	say(rc ? "wallpaper: done, with errors: " : "wallpaper: done: ", list);
	return files ? rc : 1;
}

/* --wallpaper-restore: the saved main.caml files back */
static int
wallpaper_restore(void)
{
	int rc = 0, found = 0;
	for (int i = 0; i < N_CA; i++) {
		char bak[300], dst[300], b[600];
		struct stat rs, st;
		cat3(bak, sizeof(bak), ORIG "/", WALLPAPER_CA[i], ".main.caml");
		cat3(dst, sizeof(dst), WALLPAPER_BUNDLE "/", WALLPAPER_CA[i], "/main.caml");
		if (!stat_is(bak, S_IFREG_, &st)) {
			continue;
		}
		found++;
		if (!stat_is(dst, S_IFREG_, &rs)) {
			say("wallpaper: restore: no main.caml to restore at ", dst);
			rc = 1;
			continue;
		}
		const char *bp = rp(b, sizeof(b), bak);
		char d[600];
		if (same(bp, rp(d, sizeof(d), dst))) {
			say("wallpaper: restore: already the original: ", dst);
			continue;
		}
		if (put(bp, dst, rs.st_uid, rs.st_gid, rs.st_mode & 07777) != 0) {
			rc = 1;
			continue;
		}
		say("wallpaper: restored the original ", dst);
	}
	if (!found) {
		say("wallpaper: restore: no saved main.caml in ", ORIG);
	}
	return rc;
}

int
main(int argc, char **argv)
{
#ifdef OD_HOST
	const char *r = getenv("OD_ROOT");
	if (r && !cat3(root_prefix, sizeof(root_prefix), r, 0, 0)) {
		return 2;
	}
#endif
	if (argc == 2 && streq(argv[1], "--move-mg-cache")) {
		return move_mg_cache();
	}
	if (argc == 4 && streq(argv[1], "--wallpaper")) {
		return wallpaper_one(argv[2], argv[3]);
	}
	if (argc == 3 && streq(argv[1], "--wallpaper-list")) {
		return wallpaper_list(argv[2]);
	}
	if (argc == 2 && streq(argv[1], "--wallpaper-restore")) {
		return wallpaper_restore();
	}
	if (argc != 6) {
		say("usage: ocean-putfile SRC DST UID GID MODE | --move-mg-cache | --wallpaper SRC DST | "
		    "--wallpaper-list LIST | --wallpaper-restore",
		    "");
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
	/* the preferences file: one read, so at most 64 KB as before */
	char s[600];
	const char *sp = rp(s, sizeof(s), src);
	int in = sp ? open(sp, O_RDONLY | O_CLOEXEC_) : -1;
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
	if (put(sp, dst, uid, gid, mode) != 0) {
		return 1;
	}
	say("wrote ", dst);
	return 0;
}
