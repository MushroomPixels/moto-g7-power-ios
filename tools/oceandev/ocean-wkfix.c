/*
 * ocean-wkfix.dylib: let WallpaperKit load its screen-specific wallpaper
 * bundles on the 720x1520 panel at @2x (docs/wallpaper-statusbar.md section 7).
 *
 * WallpaperKit only loads a wallpaper bundle whose Wallpaper.plist
 * "logicalScreenClass" equals the device's class string
 * "<w>w-<h>h@<scale>x~<deviceclass>" (or "any"). w/h are the default Display
 * Zoom size from MobileGestalt (375x812 for artwork subtype 2436) or the main
 * screen's reference bounds; scale is [UIScreen mainScreen].scale. Since the
 * port runs at @2x (docs/display-scaling.md) the device is "375w-812h@2x~iphone"
 * (or "360w-760h@2x~iphone"), while the iOS 16 collection ships only @3x
 * variants (375w-812h, 393w-852h, 430w-932h). So every one of them, the
 * default poster's wallpaper 7400 included, is skipped and CollectionsPoster
 * has nothing to draw (boot 122: only 1x1 surfaces, black lock screen).
 *
 * WallpaperKit's own switch for this,
 * -[NSUserDefaults(WKAdditions) wk_ignoreLogicalScreenClassForWallpaperBundle],
 * reads its user default only on internal installs. This library, injected
 * into CollectionsPoster through the kernel's kern.exec_inject (an "inject"
 * line of the dev payload, docs/m9-bringup.md section 2), makes it return YES,
 * and wraps +[WKWallpaperBundle shouldLoadWallpaperBundleAtURL:] so that of the
 * screen-specific variants ("...-375w-812h@3x~iphone.wallpaper") only the
 * PREFERRED one loads (one bundle per wallpaper identifier, as on a real
 * iPhone X). Bundles without a screen class in their name ("any": Bokeh,
 * Stills) are passed through unchanged. Nothing on the root image changes.
 *
 * The constructor patches when WallpaperKit's classes are present (they are in
 * CollectionsPoster, which links WallpaperKit); otherwise it retries on every
 * image dyld adds. One line to /dev/console says what happened (inside a
 * sandboxed extension the console may be closed to it: then nothing is shown).
 *
 * Built by tools/oceandev/build.sh: arm64 MH_DYLIB, freestanding, against the
 * stub libSystem.tbd and libobjc.tbd in this directory.
 * SPDX-License-Identifier: MIT
 */
typedef unsigned long size_t;
typedef long ssize_t;
typedef long intptr_t;
#define NULL ((void *)0)
#define O_WRONLY 1
#define O_NOCTTY 0x20000

typedef struct objc_object *id;
typedef struct objc_selector *SEL;
typedef struct objc_class *Class;
typedef struct objc_method *Method;
typedef void (*IMP)(void);
struct mach_header;

int open(const char *path, int flags, ...);
int close(int fd);
ssize_t write(int fd, const void *buf, size_t n);
int getpid(void);
const char *getprogname(void);
void _dyld_register_func_for_add_image(void (*func)(const struct mach_header *mh, intptr_t slide));
Class objc_getClass(const char *name);
SEL sel_registerName(const char *name);
Method class_getInstanceMethod(Class cls, SEL sel);
Method class_getClassMethod(Class cls, SEL sel);
IMP method_getImplementation(Method m);
IMP method_setImplementation(Method m, IMP imp);
id objc_msgSend(id self, SEL op, ...);

/* the variant a real iPhone X loads; its assets are 1125x2436 pixels */
#ifndef WKFIX_PREFERRED
#define WKFIX_PREFERRED "375w-812h@3x~"
#endif

static int done;
static IMP orig_should_load;

static int
contains(const char *s, const char *pat)
{
	for (; *s; s++) {
		const char *a = s, *b = pat;
		while (*a && *b && *a == *b) {
			a++;
			b++;
		}
		if (*b == 0) {
			return 1;
		}
	}
	return 0;
}

/* "...<digits>w-<digits>h@<digit>x~..." in a bundle's file name */
static int
has_screen_class(const char *s)
{
	for (int i = 1; s[i] && s[i + 1] && s[i + 2]; i++) {
		if (s[i - 1] >= '0' && s[i - 1] <= '9' && s[i] == 'w' && s[i + 1] == '-' && s[i + 2] >= '0'
		    && s[i + 2] <= '9') {
			return contains(s + i, "h@") && contains(s + i, "x~");
		}
	}
	return 0;
}

static _Bool
wkfix_yes(id self, SEL cmd)
{
	(void)self;
	(void)cmd;
	return 1;
}

static _Bool
wkfix_should_load(id self, SEL cmd, id url)
{
	if (url != NULL) {
		id name = ((id(*)(id, SEL))objc_msgSend)(url, sel_registerName("lastPathComponent"));
		const char *s = name ? ((const char *(*)(id, SEL))objc_msgSend)(name, sel_registerName("UTF8String")) : NULL;
		if (s != NULL && has_screen_class(s) && !contains(s, WKFIX_PREFERRED)) {
			return 0;
		}
	}
	return ((_Bool(*)(id, SEL, id))orig_should_load)(self, cmd, url);
}

static void
say(const char *what)
{
	char msg[256];
	unsigned n = 0;
	const char *parts[4] = { "ocean-wkfix[", getprogname(), "]: ", what };
	for (int i = 0; i < 4; i++) {
		for (const char *p = parts[i] ? parts[i] : "?"; *p && n < sizeof(msg) - 2; p++) {
			msg[n++] = *p;
		}
	}
	msg[n++] = '\n';
	int con = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (con >= 0) {
		(void)write(con, msg, n);
		(void)close(con);
	}
}

/* 1 once patched (or found unpatchable), 0 while WallpaperKit is not loaded yet */
static int
try_patch(void)
{
	Class ud = objc_getClass("NSUserDefaults");
	Class wb = objc_getClass("WKWallpaperBundle");
	if (ud == NULL || wb == NULL) {
		return 0;
	}
	Method ign = class_getInstanceMethod(ud, sel_registerName("wk_ignoreLogicalScreenClassForWallpaperBundle"));
	Method sl = class_getClassMethod(wb, sel_registerName("shouldLoadWallpaperBundleAtURL:"));
	if (ign == NULL || sl == NULL) {
		say("WallpaperKit without wk_ignoreLogicalScreenClassForWallpaperBundle / "
		    "shouldLoadWallpaperBundleAtURL: (other iOS build?): not patched");
		return 1;
	}
	orig_should_load = method_getImplementation(sl); /* before the swap: no NULL window */
	(void)method_setImplementation(sl, (IMP)wkfix_should_load);
	(void)method_setImplementation(ign, (IMP)wkfix_yes);
	say("wallpaper bundles: screen class ignored, variant " WKFIX_PREFERRED " only");
	return 1;
}

static void
on_add_image(const struct mach_header *mh, intptr_t slide)
{
	(void)mh;
	(void)slide;
	if (!done) {
		done = try_patch();
	}
}

__attribute__((constructor)) static void
ocean_wkfix_init(void)
{
	done = try_patch();
	if (!done) {
		/* called at once for every loaded image, then for each new one */
		_dyld_register_func_for_add_image(on_add_image);
	}
}
