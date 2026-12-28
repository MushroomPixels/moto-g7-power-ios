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
 * CollectionsPoster also draws from copies of that bundle: WallpaperKit copies it
 * into PosterBoard's data store, and a poster whose userInfo names a file loads
 * that copy (docs/wallpaper-statusbar.md section 8.6). So --wallpaper-list and
 * --wallpaper-restore also handle every copy at
 *   POSTER_STORE/N/Extensions/com.apple.WallpaperKit.CollectionsPoster/
 *     {configurations,descriptors}/UUID/versions/V/contents/<bundle name>
 * (N and V digits, UUID 8-4-4-4-12 hex; every component a real directory, no
 * symlinks), with the same rules; its originals are saved as
 * /private/var/ocean/orig/poster.N.KIND.UUID.V.NAME.ca.main.caml.
 * After writing, F_FULLFSYNC and sync() commit HFS's journal: boot 137 found
 * boot 136's files gone after the journal replay (section 8.6).
 *
 * Freestanding like ocean-devload. With -DOD_HOST (tools/oceandev/build.sh) it
 * builds for Linux, and $OD_ROOT prefixes every absolute path
 * (tools/oceandev/host-test.sh); messages then go to stderr.
 * SPDX-License-Identifier: MIT
 */
#ifdef OD_HOST
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#define O_CLOEXEC_ 0
#define O_NOCTTY_ 0
#define d_name_(e) ((e)->d_name)
#define errno_() (errno)
/* free blocks, block size, read-only flag of the volume holding PATH */
static int
vol_info(const char *path, unsigned long long *bfree, unsigned long long *blocks, unsigned *bsize, int *ro)
{
	struct statvfs v;
	if (statvfs(path, &v) != 0) {
		return -1;
	}
	*bfree = v.f_bavail;
	*blocks = v.f_blocks;
	*bsize = (unsigned)v.f_frsize;
	*ro = (v.f_flag & ST_RDONLY) != 0;
	return 0;
}
/* Linux has no F_FULLFSYNC: fsync stands in for it */
static int
full_fsync(int fd)
{
	return fsync(fd);
}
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
int lstat(const char *path, struct stat *st);
int fcntl(int fd, int cmd, ...);
void sync(void);
/* struct dirent of arm64 Darwin (64-bit inodes) */
struct dirent {
	unsigned long long d_ino, d_seekoff;
	unsigned short d_reclen, d_namlen;
	unsigned char d_type;
	char d_name[1024];
};
_Static_assert(__builtin_offsetof(struct dirent, d_name) == 21, "arm64 Darwin struct dirent");
typedef struct DIR_ DIR;
DIR *opendir(const char *path);
struct dirent *readdir(DIR *d);
int closedir(DIR *d);
#define d_name_(e) ((e)->d_name)
#define errno_() (*__error())
/* struct statfs of arm64 Darwin (the 64-bit layout, the only one there) */
struct statfs {
	unsigned int f_bsize;
	int f_iosize;
	unsigned long long f_blocks, f_bfree, f_bavail, f_files, f_ffree;
	int f_fsid[2];
	unsigned int f_owner, f_type, f_flags, f_fssubtype;
	char f_fstypename[16], f_mntonname[1024], f_mntfromname[1024];
	unsigned int f_flags_ext, f_reserved[7];
};
_Static_assert(__builtin_offsetof(struct statfs, f_flags) == 64 && sizeof(struct statfs) == 2168, "arm64 Darwin struct statfs");
int statfs(const char *path, struct statfs *buf);
#define MNT_RDONLY 0x1
static int
vol_info(const char *path, unsigned long long *bfree, unsigned long long *blocks, unsigned *bsize, int *ro)
{
	static struct statfs v;
	if (statfs(path, &v) != 0) {
		return -1;
	}
	*bfree = v.f_bavail;
	*blocks = v.f_blocks;
	*bsize = v.f_bsize;
	*ro = (v.f_flags & MNT_RDONLY) != 0;
	return 0;
}
#define F_FULLFSYNC 51
static int
full_fsync(int fd)
{
	return fcntl(fd, F_FULLFSYNC);
}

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

/* " (errno N)" for the last failed call, in a static buffer */
static const char *
eno(void)
{
	static char t[24];
	int e = errno_(), k = 0;
	char d[12];
	int n = 0;
	unsigned v = e < 0 ? 0u : (unsigned)e;
	do {
		d[n++] = (char)('0' + v % 10);
		v /= 10;
	} while (v && n < 11);
	const char *pre = " (errno ";
	while (*pre) {
		t[k++] = *pre++;
	}
	while (n) {
		t[k++] = d[--n];
	}
	t[k++] = ')';
	t[k] = 0;
	return t;
}

static char *cat3(char *dst, size_t n, const char *a, const char *b, const char *c);

/* decimal V into T (at least 24 bytes) */
static char *
dec(char *t, unsigned long long v)
{
	char d[24];
	int n = 0;
	do {
		d[n++] = (char)('0' + v % 10);
		v /= 10;
	} while (v && n < 23);
	int k = 0;
	while (n) {
		t[k++] = d[--n];
	}
	t[k] = 0;
	return t;
}

/* once per run, after the first create failure: is the volume full or read-only? (boot 138) */
static void
vol_report(const char *opened_path)
{
	static int done;
	if (done) {
		return;
	}
	done = 1;
	unsigned long long fr = 0, bl = 0;
	unsigned bs = 0;
	int ro = 0;
	char a[24], b[24], c[24], line[200];
	if (vol_info(opened_path, &fr, &bl, &bs, &ro) != 0) {
		say3("volume: statfs failed", eno(), " for that directory");
		return;
	}
	cat3(line, sizeof(line), dec(a, fr), " of ", dec(b, bl));
	cat3(line + slen(line), sizeof(line) - slen(line), " blocks free, block size ", dec(c, bs), 0);
	say3("volume: ", line, ro ? ", mounted READ-ONLY" : ", mounted read-write");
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

/* the same without following a symlink in the last component */
static int
lstat_is(const char *dev, unsigned type, struct stat *st)
{
	char b[600];
	const char *p = rp(b, sizeof(b), dev);
	return p && lstat(p, st) == 0 && (st->st_mode & S_IFMT_) == type;
}

/* the last file put() wrote (device path) and how many: commit() flushes them */
static char last_written[600];
static int n_written;

/*
 * Commit what put() wrote. Each file was fsync'ed before its rename, but the
 * renames (catalog records) stay in HFS's in-memory journal transaction until
 * the journal is flushed; boot 136 ended in a reset and boot 137's journal
 * replay had none of its files. F_FULLFSYNC on any file of the volume flushes
 * the whole journal and the eMMC cache; sync() as well, for good measure.
 */
static int
commit(const char *who)
{
	if (!n_written) {
		return 0;
	}
	char b[600];
	const char *p = rp(b, sizeof(b), last_written);
	int fd = p ? open(p, O_RDONLY | O_CLOEXEC_) : -1;
	int ok = fd >= 0 && full_fsync(fd) == 0;
	if (fd >= 0) {
		(void)close(fd);
	}
	sync();
	say3(who, ok ? ": committed to disk (F_FULLFSYNC, sync)" : ": F_FULLFSYNC FAILED (sync only): ",
	     ok ? 0 : last_written);
	return ok ? 0 : 1;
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
		(void)cat3(last_written, sizeof(last_written), to, 0, 0);
		n_written++;
		return commit("MobileGestalt cache");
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
		say3("cannot open ", src, eno());
		return 1;
	}
	int out = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC_, 0600);
	if (out < 0) {
		(void)close(in);
		say3("cannot create ", tmpdev, eno());
		/* the directory, as opened */
		char dir[600];
		size_t dl = slen(tmp);
		cat3(dir, sizeof(dir), tmp, 0, 0);
		while (dl > 1 && dir[dl - 1] != '/') {
			dl--;
		}
		dir[dl] = 0;
		vol_report(dir);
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
	const char *step = bad ? "read/write" : total == 0 ? "empty source" : 0;
	if (!step && fchown(out, uid, gid) != 0) {
		step = "fchown";
	}
	if (!step && fchmod(out, (mode_t)mode) != 0) {
		step = "fchmod";
	}
	if (!step && fsync(out) != 0) {
		step = "fsync";
	}
	(void)close(out);
	if (!step && rename(tmp, d) != 0) {
		step = "rename";
	}
	if (step) {
		char m[64];
		const char *e = eno();
		(void)unlink(tmp);
		say3(cat3(m, sizeof(m), step, " failed", e), " for ", dst);
		return 1;
	}
	(void)cat3(last_written, sizeof(last_written), dst, 0, 0);
	n_written++;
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

#define WALLPAPER_NAME "7400.WWDC_2022-375w-812h@3x~iphone.wallpaper"
#define WALLPAPER_BUNDLE "/Library/Wallpaper/Collections/iOS_16~iphone.wallpaperCollection/Wallpapers/" WALLPAPER_NAME
static const char *const WALLPAPER_CA[] = {
	"7400.WWDC_2022_Background-375w-812h@3x~iphone.ca",
	"7400.WWDC_2022_Floating-375w-812h@3x~iphone.ca",
	"7400.WWDC_2022_Foreground-375w-812h@3x~iphone.ca",
};
#define N_CA 3
#define ORIG "/private/var/ocean/orig"
/* PosterBoard's data store (one volume with the root: no data volume on this port) */
#define POSTER_STORE "/private/var/mobile/Library/Application Support/PRBPosterExtensionDataStore"
#define POSTER_PROVIDER "com.apple.WallpaperKit.CollectionsPoster"

/*
 * Where a copy of the wallpaper is written: ROOT is the bundle directory
 * (device path), PFX the prefix of its saved originals' names in ORIG ("" for
 * the bundle in /Library, "poster.N.KIND.UUID.V." for a data-store copy).
 */
struct wp_root {
	char root[400];
	char pfx[100];
};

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

/* 1 if the file (device path) names a PNG asset (src="assets/X.png"): our main.caml, not Apple's */
static int
names_png(const char *dev)
{
	static char t[65536];
	char b[600];
	const char *p = rp(b, sizeof(b), dev);
	int fd = p ? open(p, O_RDONLY | O_CLOEXEC_) : -1;
	if (fd < 0) {
		return 0;
	}
	ssize_t n = read(fd, t, sizeof(t) - 1);
	(void)close(fd);
	if (n <= 0) {
		return 0;
	}
	for (ssize_t i = 0; i + 5 <= n; i++) {
		if (t[i] == '.' && t[i + 1] == 'p' && t[i + 2] == 'n' && t[i + 3] == 'g' && t[i + 4] == '"') {
			return 1;
		}
	}
	return 0;
}

/* install SRC (opened path) at REL inside the bundle copy R, or say why not */
static int
wallpaper_put(const struct wp_root *r, const char *src, const char *rel)
{
	int is_caml = 0;
	const char *why = 0;
	int ca = wallpaper_rel(rel, &is_caml, &why);
	char dst[600], ref[600], heic[600], cadir[600], msg[300];
	if (ca < 0) {
		say3("wallpaper: refused (", cat3(msg, sizeof(msg), why, "): ", 0), rel);
		return 2;
	}
	if (!cat3(dst, sizeof(dst), r->root, "/", rel) || !cat3(cadir, sizeof(cadir), r->root, "/", WALLPAPER_CA[ca]) ||
	    !cat3(ref, sizeof(ref), cadir, "/main.caml", 0)) {
		say("wallpaper: path too long: ", rel);
		return 2;
	}
	struct stat rs, st;
	if (!lstat_is(cadir, S_IFDIR_, &st) || !lstat_is(ref, S_IFREG_, &rs)) {
		say("wallpaper: refused, no such wallpaper on this root: ", ref);
		return 2;
	}
	if (!is_caml) {
		/* only a PNG twin of an existing HEIC layer, in a real assets/ directory */
		size_t n = slen(dst);
		char adir[600];
		if (!cat3(heic, sizeof(heic), dst, 0, 0) || n < 4 || !cat3(adir, sizeof(adir), cadir, "/assets", 0)) {
			return 2;
		}
		cat3(heic + n - 4, sizeof(heic) - (n - 4), ".HEIC", 0, 0);
		if (!lstat_is(adir, S_IFDIR_, &st) || !lstat_is(heic, S_IFREG_, &st)) {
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
	int exists = lstat_is(dst, S_IFREG_, &st);
	if (!exists && lstat(dp, &st) == 0) {
		say("wallpaper: refused, not a plain file: ", dst);
		return 2;
	}
	if (exists && same(src, dp)) {
		say("wallpaper: unchanged ", dst);
		return 0;
	}
	if (is_caml && exists) {
		char bak[600], b[600];
		if (!cat3(bak, sizeof(bak), ORIG "/", r->pfx, WALLPAPER_CA[ca]) || !cat3(bak + slen(bak), sizeof(bak) - slen(bak), ".main.caml", 0, 0)) {
			say("wallpaper: path too long: ", dst);
			return 2;
		}
		if (stat_is(bak, S_IFREG_, &st)) {
			/* an earlier run saved it; it must be Apple's (HEIC) version */
			say(names_png(bak) ? "wallpaper: WARNING: the saved original names PNG files (not Apple's), kept as it is: "
					   : "wallpaper: original kept from an earlier run: ",
			    bak);
		} else if (names_png(dst)) {
			/* our version is already in place (its original was lost): nothing to save */
			say("wallpaper: main.caml already names PNG files, no original to save: ", dst);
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

static const struct wp_root BUNDLE_ROOT = { WALLPAPER_BUNDLE, "" };

/* a real directory (lstat: no symlink), device path */
static int
isdir(const char *dev)
{
	struct stat st;
	return lstat_is(dev, S_IFDIR_, &st);
}

/* NAME: 1 to 9 decimal digits */
static int
digits(const char *s)
{
	size_t n = slen(s);
	if (n < 1 || n > 9) {
		return 0;
	}
	for (size_t i = 0; i < n; i++) {
		if (s[i] < '0' || s[i] > '9') {
			return 0;
		}
	}
	return 1;
}

/* NAME: a UUID, 8-4-4-4-12 hex digits */
static int
uuid(const char *s)
{
	if (slen(s) != 36) {
		return 0;
	}
	for (int i = 0; i < 36; i++) {
		char c = s[i];
		int dash = i == 8 || i == 13 || i == 18 || i == 23;
		int hex = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f');
		if (dash ? c != '-' : !hex) {
			return 0;
		}
	}
	return 1;
}

/* the names in directory DEV (device path) that pass OK, at most MAX (sorted, so the order is stable) */
#define MAX_NAMES 64
static int
names_in(const char *dev, int (*ok)(const char *), char out[][40], int max)
{
	char b[600];
	const char *p = rp(b, sizeof(b), dev);
	DIR *dir = p ? opendir(p) : 0;
	if (!dir) {
		return 0;
	}
	int n = 0;
	struct dirent *e;
	while ((e = readdir(dir)) != 0) {
		const char *nm = d_name_(e);
		if (!ok(nm) || slen(nm) >= 40) {
			continue;
		}
		if (n == max) {
			say("wallpaper: too many entries, the rest skipped, in ", dev);
			break;
		}
		int i = n++;
		/* insertion sort */
		while (i > 0) {
			const char *a = out[i - 1], *c = nm;
			while (*a && *a == *c) {
				a++;
				c++;
			}
			if ((unsigned char)*a <= (unsigned char)*c) {
				break;
			}
			cat3(out[i], 40, out[i - 1], 0, 0);
			i--;
		}
		cat3(out[i], 40, nm, 0, 0);
	}
	(void)closedir(dir);
	return n;
}

/*
 * The copies of the bundle in PosterBoard's data store (section 8.6), each
 * component checked to be a real directory with the expected kind of name.
 * Returns how many were put in OUT.
 */
#define MAX_COPIES 24
static int
poster_copies(struct wp_root *out, int max)
{
	static const char *const KIND[] = { "configurations", "descriptors" };
	static char stores[MAX_NAMES][40], ids[MAX_NAMES][40], vers[MAX_NAMES][40];
	char p1[600], p2[600], p3[600], p4[600];
	int n = 0;
	if (!isdir(POSTER_STORE)) {
		return 0;
	}
	int ns = names_in(POSTER_STORE, digits, stores, MAX_NAMES);
	for (int s = 0; s < ns; s++) {
		if (!cat3(p1, sizeof(p1), POSTER_STORE "/", stores[s], 0) || !isdir(p1) ||
		    !cat3(p2, sizeof(p2), p1, "/Extensions", 0) || !isdir(p2) ||
		    !cat3(p2 + slen(p2), sizeof(p2) - slen(p2), "/" POSTER_PROVIDER, 0, 0) || !isdir(p2)) {
			continue;
		}
		for (int k = 0; k < 2; k++) {
			if (!cat3(p3, sizeof(p3), p2, "/", KIND[k]) || !isdir(p3)) {
				continue;
			}
			int ni = names_in(p3, uuid, ids, MAX_NAMES);
			for (int u = 0; u < ni; u++) {
				if (!cat3(p4, sizeof(p4), p3, "/", ids[u]) || !isdir(p4) ||
				    !cat3(p4 + slen(p4), sizeof(p4) - slen(p4), "/versions", 0, 0) || !isdir(p4)) {
					continue;
				}
				int nv = names_in(p4, digits, vers, MAX_NAMES);
				for (int v = 0; v < nv; v++) {
					char c[600], w[600];
					if (!cat3(c, sizeof(c), p4, "/", vers[v]) || !isdir(c) ||
					    !cat3(c + slen(c), sizeof(c) - slen(c), "/contents", 0, 0) || !isdir(c) ||
					    !cat3(w, sizeof(w), c, "/" WALLPAPER_NAME, 0) || !isdir(w)) {
						continue;
					}
					if (n == max) {
						say("wallpaper: too many copies in the poster data store, the rest skipped: ", w);
						return n;
					}
					struct wp_root *r = &out[n];
					char pf[100];
					if (!cat3(r->root, sizeof(r->root), w, 0, 0) ||
					    !cat3(pf, sizeof(pf), "poster.", stores[s], ".") ||
					    !cat3(pf + slen(pf), sizeof(pf) - slen(pf), KIND[k], ".", ids[u]) ||
					    !cat3(r->pfx, sizeof(r->pfx), pf, ".", vers[v]) ||
					    !cat3(r->pfx + slen(r->pfx), sizeof(r->pfx) - slen(r->pfx), ".", 0, 0)) {
						say("wallpaper: path too long, skipped: ", w);
						continue;
					}
					n++;
				}
			}
		}
	}
	return n;
}

/*
 * A data-store copy is used only when it is complete: its three NAME.ca are real
 * directories with a plain main.caml. Otherwise *why says what is missing and how
 * it looks (old versions may keep only part of the bundle, section 8.7).
 */
static int
copy_complete(const struct wp_root *r, char *why, size_t n)
{
	for (int i = 0; i < N_CA; i++) {
		char p[600];
		struct stat st;
		const char *what = "/main.caml";
		if (!cat3(p, sizeof(p), r->root, "/", WALLPAPER_CA[i])) {
			cat3(why, n, "path too long", 0, 0);
			return 0;
		}
		char *end = p + slen(p);
		int ok = lstat_is(p, S_IFDIR_, &st);
		if (ok) {
			cat3(end, sizeof(p) - (size_t)(end - p), "/main.caml", 0, 0);
			ok = lstat_is(p, S_IFREG_, &st);
		} else {
			what = "";
		}
		if (!ok) {
			char rp_[600];
			const char *q = rp(rp_, sizeof(rp_), p);
			int ex = q && lstat(q, &st) == 0;
			const char *kind = !ex ? "missing" : (st.st_mode & S_IFMT_) == 0120000 ? "a symlink"
						     : (st.st_mode & S_IFMT_) == S_IFDIR_ ? "a directory"
						     : (st.st_mode & S_IFMT_) == S_IFREG_ ? "a file"
											   : "not a plain file";
			char a[300];
			cat3(a, sizeof(a), WALLPAPER_CA[i], what, " is ");
			cat3(why, n, a, kind, 0);
			return 0;
		}
	}
	return 1;
}

/* --wallpaper SRC DST: DST a full device path in the /Library bundle */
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
	return wallpaper_put(&BUNDLE_ROOT, sp, dst + sizeof(b) - 1);
}

/*
 * --wallpaper-list LIST: every line a bundle-relative path; SRC = LIST's directory
 * + line. Written into the /Library bundle, then into every data-store copy.
 */
static int
wallpaper_list(const char *list)
{
	static char text[8192];
	static struct wp_root copies[MAX_COPIES];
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
	/* the lines */
	char *lines[64];
	int nl = 0;
	for (char *line = text; *line;) {
		char *end = line;
		while (*end && *end != '\n') {
			end++;
		}
		int last = *end == 0;
		*end = 0;
		if (*line && *line != '#') {
			if (nl == 64) {
				say("wallpaper: more than 64 lines in ", list);
				return 1;
			}
			lines[nl++] = line;
		}
		if (last) {
			break;
		}
		line = end + 1;
	}
	if (!nl) {
		say("wallpaper: no files in ", list);
		return 1;
	}
	int ncopies = poster_copies(copies, MAX_COPIES);
	if (!ncopies) {
		say("wallpaper: no copy of " WALLPAPER_NAME " in the poster data store ", POSTER_STORE);
	}
	int rc = 0;
	for (int c = -1; c < ncopies; c++) {
		const struct wp_root *r = c < 0 ? &BUNDLE_ROOT : &copies[c];
		if (c >= 0) {
			char why[400];
			if (!copy_complete(r, why, sizeof(why))) {
				char m[500];
				cat3(m, sizeof(m), "wallpaper: poster data store copy skipped, incomplete (", why, "): ");
				say(m, r->root);
				continue;
			}
			say("wallpaper: poster data store copy: ", r->root);
		}
		for (int i = 0; i < nl; i++) {
			for (size_t k = 0; k < dl; k++) {
				src[k] = lp[k];
			}
			if (!cat3(src + dl, sizeof(src) - dl, lines[i], 0, 0)) {
				say("wallpaper: path too long: ", lines[i]);
				rc = 2;
				continue;
			}
			int e = wallpaper_put(r, src, lines[i]);
			rc = e > rc ? e : rc;
		}
	}
	if (commit("wallpaper") != 0 && rc == 0) {
		rc = 1;
	}
	say(rc ? "wallpaper: done, with errors: " : "wallpaper: done: ", list);
	return rc;
}

/* the saved main.caml files of R back */
static int
restore_root(const struct wp_root *r, int *found)
{
	int rc = 0;
	for (int i = 0; i < N_CA; i++) {
		char bak[600], dst[600], b[600], d[600];
		struct stat rs, st;
		if (!cat3(bak, sizeof(bak), ORIG "/", r->pfx, WALLPAPER_CA[i]) ||
		    !cat3(bak + slen(bak), sizeof(bak) - slen(bak), ".main.caml", 0, 0) ||
		    !cat3(dst, sizeof(dst), r->root, "/", WALLPAPER_CA[i]) ||
		    !cat3(dst + slen(dst), sizeof(dst) - slen(dst), "/main.caml", 0, 0)) {
			continue;
		}
		if (!stat_is(bak, S_IFREG_, &st)) {
			continue;
		}
		(*found)++;
		if (!lstat_is(dst, S_IFREG_, &rs)) {
			say("wallpaper: restore: no main.caml to restore at ", dst);
			rc = 1;
			continue;
		}
		if (names_png(bak)) {
			say("wallpaper: restore: refused, the saved file names PNG files (not Apple's): ", bak);
			rc = 1;
			continue;
		}
		const char *bp = rp(b, sizeof(b), bak);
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
	return rc;
}

/* --wallpaper-restore: the saved main.caml files back, in /Library and in the data-store copies */
static int
wallpaper_restore(void)
{
	static struct wp_root copies[MAX_COPIES];
	int found = 0;
	int rc = restore_root(&BUNDLE_ROOT, &found);
	int ncopies = poster_copies(copies, MAX_COPIES);
	for (int c = 0; c < ncopies; c++) {
		int e = restore_root(&copies[c], &found);
		rc = e > rc ? e : rc;
	}
	if (!found) {
		say("wallpaper: restore: no saved main.caml in ", ORIG);
	}
	if (commit("wallpaper: restore") != 0 && rc == 0) {
		rc = 1;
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
		int rc = wallpaper_one(argv[2], argv[3]);
		int c = commit("wallpaper");
		return rc ? rc : c;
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
	return commit("preferences");
}
