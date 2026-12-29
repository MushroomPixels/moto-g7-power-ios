/*
 * ocean-torch.dylib: the Control Center flashlight (and every AVFlashlight
 * client) on the kernel's torch driver (bsd/dev/ocean_torch.c, ocean xnu
 * 2121, sysctl kern.ocean_torch). docs/flashlight.md has the whole path.
 *
 * iOS 16 path (static analysis of the 20H392 dyld cache, names only):
 * SpringBoard's SBUIFlashlightController uses AVFlashlight (AVFCapture);
 * +[AVFlashlight hasFlashlight] is MobileGestalt "camera-flash" (presence of
 * /product/camera "flash" in the device tree). AVFlashlight talks to
 * FigFlashlightRemote (CMCapture), a FigXPC client of the mach service
 * com.apple.coremedia.flashlight in mediaserverd. There, FigFlashlightServerStart
 * (CMCapture, looked up by FigStartCaptureServers in CMCaptureCore) calls
 * CoreMedia's FigXPCServerStart("com.apple.coremedia.flashlight", callbacks,
 * NULL, &server), and its FigFlashlight drives the torch through a camera
 * capture stream of the ISP (BWFigCaptureDeviceVendor
 * copyStreamForFlashlightWithPosition:...), which this phone does not have.
 *
 * This library is injected into mediaserverd (kern.exec_inject, the dev
 * payload's --torch) and interposes FigXPCServerStart: for that one service
 * name it starts the server with its own two message handlers instead, when
 * the kernel driver answers (kern.ocean_torch_state); every other service,
 * or no driver, goes to CoreMedia unchanged. The handlers speak the same
 * messages FigFlashlightRemote sends (opcode, ".objectID", ".payload"):
 *   'crea' -> reply .objectID of the one served object
 *   'disp' -> disassociate it from the connection
 *   'avai' / 'heat' -> .payload bool (available / overheated)
 *   'pwr1' / 'pwr0' -> power on (fails when unavailable) / off (no-op)
 *   'slvl' .payload double 0..1 -> kern.ocean_torch = level * 1000
 *   'glvl' -> .payload double
 *   'notf' (no reply) -> post FlashlightAvailable, FlashlightLevel,
 *                         FlashlightOverheated with {FlashlightValue: ...}
 * Notifications are posted on the served object to CoreMedia's default local
 * center; FigXPC forwards them to every connection the object is associated
 * with, where AVFlashlight updates its KVO properties. A 1 s timer reads the
 * kernel state back: an auto-off or a fault there shows up as level 0 (and
 * "overheated" for a fault) in Control Center.
 *
 * Built by tools/oceandev/build.sh: arm64 MH_DYLIB, freestanding, against the
 * stub .tbd files in this directory.
 * SPDX-License-Identifier: MIT
 */
typedef unsigned long size_t;
typedef long ssize_t;
typedef unsigned long long uint64_t;
typedef unsigned int uint32_t;
typedef int int32_t;
typedef int32_t OSStatus;
#define NULL ((void *)0)
#define O_WRONLY 1
#define O_NOCTTY 0x20000

typedef const void *CFTypeRef;
typedef const struct __CFString *CFStringRef;
typedef const struct __CFDictionary *CFDictionaryRef;
typedef struct __CFDictionary *CFMutableDictionaryRef;
typedef const struct __CFAllocator *CFAllocatorRef;
typedef const struct __CFBoolean *CFBooleanRef;
typedef const struct __CFNumber *CFNumberRef;
typedef long CFIndex;
typedef struct {
	CFIndex version;
	const void *retain, *release, *copyDescription, *equal, *hash;
} CFDictionaryKeyCallBacks;
typedef struct {
	CFIndex version;
	const void *retain, *release, *copyDescription, *equal;
} CFDictionaryValueCallBacks;
typedef void *xpc_object_t;
typedef void *xpc_connection_t;
typedef void *dispatch_queue_t;
typedef void *dispatch_source_t;
typedef uint64_t dispatch_time_t;
typedef struct {
	uint32_t opaque;
} os_unfair_lock;

int open(const char *path, int flags, ...);
int close(int fd);
ssize_t write(int fd, const void *buf, size_t n);
const char *getprogname(void);
int sysctlbyname(const char *name, void *oldp, size_t *oldlenp, void *newp, size_t newlen);
void os_unfair_lock_lock(os_unfair_lock *lock);
void os_unfair_lock_unlock(os_unfair_lock *lock);

dispatch_queue_t dispatch_queue_create(const char *label, void *attr);
void dispatch_async_f(dispatch_queue_t q, void *ctx, void (*work)(void *));
extern const struct dispatch_source_type_s _dispatch_source_type_timer;
dispatch_source_t dispatch_source_create(const void *type, unsigned long handle, unsigned long mask, dispatch_queue_t q);
void dispatch_source_set_timer(dispatch_source_t s, dispatch_time_t start, uint64_t interval, uint64_t leeway);
void dispatch_source_set_event_handler_f(dispatch_source_t s, void (*handler)(void *));
void dispatch_resume(void *obj);
dispatch_time_t dispatch_time(dispatch_time_t when, long long delta);

double xpc_dictionary_get_double(xpc_object_t d, const char *key);
void xpc_dictionary_set_double(xpc_object_t d, const char *key, double v);
void xpc_dictionary_set_bool(xpc_object_t d, const char *key, _Bool v);
uint64_t xpc_dictionary_get_uint64(xpc_object_t d, const char *key);
void xpc_dictionary_set_uint64(xpc_object_t d, const char *key, uint64_t v);
int xpc_connection_get_pid(xpc_connection_t c);

extern const CFBooleanRef kCFBooleanTrue, kCFBooleanFalse;
extern const CFDictionaryKeyCallBacks kCFTypeDictionaryKeyCallBacks;
extern const CFDictionaryValueCallBacks kCFTypeDictionaryValueCallBacks;
CFStringRef CFStringCreateWithCString(CFAllocatorRef a, const char *s, uint32_t encoding);
CFDictionaryRef CFDictionaryCreate(CFAllocatorRef a, const void **keys, const void **values, CFIndex n,
    const CFDictionaryKeyCallBacks *kcb, const CFDictionaryValueCallBacks *vcb);
CFMutableDictionaryRef CFDictionaryCreateMutable(CFAllocatorRef a, CFIndex cap,
    const CFDictionaryKeyCallBacks *kcb, const CFDictionaryValueCallBacks *vcb);
CFNumberRef CFNumberCreate(CFAllocatorRef a, CFIndex type, const void *value);
void CFRelease(CFTypeRef cf);

/* CoreMedia (exported; argument use as in CMCapture's flashlight server) */
typedef OSStatus (*fig_reply_fn)(xpc_connection_t conn, xpc_object_t msg, xpc_object_t reply);
typedef OSStatus (*fig_noreply_fn)(xpc_connection_t conn, xpc_object_t msg);
struct fig_server_callbacks {
	uint64_t version;               /* 1 */
	fig_reply_fn reply;
	fig_noreply_fn noreply;
	void *unused[2];
};
OSStatus FigXPCServerStart(const char *name, const struct fig_server_callbacks *cb, CFDictionaryRef options,
    void **server);
OSStatus FigXPCMessageGetOpCode(xpc_object_t msg, uint32_t *op);
OSStatus FigXPCServerAssociateObjectWithConnection(xpc_connection_t conn, CFTypeRef object, void *a2, void *a3,
    void *a4, uint64_t *object_id);
OSStatus FigXPCServerDisassociateObjectWithConnection(xpc_connection_t conn, uint64_t object_id);
CFTypeRef CMNotificationCenterGetDefaultLocalCenter(void);
OSStatus CMNotificationCenterPostNotification(CFTypeRef center, CFStringRef name, CFTypeRef object,
    CFDictionaryRef payload, uint32_t flags);

#define SERVICE         "com.apple.coremedia.flashlight"
#define KEY_OBJECT_ID   ".objectID"
#define KEY_PAYLOAD     ".payload"
#define OP(a, b, c, d)  ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))
#define ERR_UNHANDLED   (-666)          /* what CMCapture's handlers return for other opcodes */
#define ERR_FAILED      (-12782)
#define ST_AVAIL        0x1
#define ST_ON           0x2
#define ST_FAULT        0x4
#define kCFStringEncodingUTF8 0x08000100u
#define kCFNumberFloatType 5

static os_unfair_lock lock;
static CFTypeRef served;                /* the one FigFlashlight stand-in (a CF dictionary) */
static dispatch_queue_t queue;
static float level;                     /* last level set, 0 = off */
static int avail, overheated;
static CFStringRef n_avail, n_level, n_heat, k_value;

static void
say(const char *a, const char *b)
{
	char msg[256];
	unsigned n = 0;
	const char *parts[5] = { "ocean-torch[", getprogname(), "]: ", a, b };
	for (int i = 0; i < 5; i++) {
		for (const char *p = parts[i] ? parts[i] : ""; *p && n < sizeof(msg) - 2; p++) {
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

static int
k_state(void)
{
	int v = 0;
	size_t len = sizeof(v);
	return sysctlbyname("kern.ocean_torch_state", &v, &len, NULL, 0) == 0 ? v : -1;
}

static int
k_set(int permille)
{
	size_t len = sizeof(permille);
	return sysctlbyname("kern.ocean_torch", NULL, NULL, &permille, len);
}

struct note {
	CFStringRef name;
	int kind;                       /* 0 bool, 1 float */
	int b;
	float f;
};

static void
post_one(void *ctx)
{
	struct note *n = ctx;
	CFTypeRef value = n->kind ? (CFTypeRef)CFNumberCreate(NULL, kCFNumberFloatType, &n->f)
	    : (CFTypeRef)(n->b ? kCFBooleanTrue : kCFBooleanFalse);
	const void *keys[1] = { k_value }, *vals[1] = { value };
	CFDictionaryRef payload = CFDictionaryCreate(NULL, keys, vals, 1, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	(void)CMNotificationCenterPostNotification(CMNotificationCenterGetDefaultLocalCenter(), n->name, served,
	    payload, 0);
	if (payload) {
		CFRelease(payload);
	}
	if (n->kind && value) {
		CFRelease(value);
	}
}

/* posted in order on the serial queue; the notes live in a small ring */
static struct note ring[64];
static unsigned ring_next;

static void
post(CFStringRef name, int kind, int b, float f)
{
	os_unfair_lock_lock(&lock);
	struct note *n = &ring[ring_next++ % 64u];
	n->name = name;
	n->kind = kind;
	n->b = b;
	n->f = f;
	os_unfair_lock_unlock(&lock);
	dispatch_async_f(queue, n, post_one);
}

static void
post_all(void)
{
	os_unfair_lock_lock(&lock);
	int a = avail, h = overheated;
	float l = level;
	os_unfair_lock_unlock(&lock);
	post(n_avail, 0, a, 0);
	post(n_level, 1, 0, l);
	post(n_heat, 0, h, 0);
}

/* kernel state -> ours; notify what changed (the timer, and after each set) */
static void
poll_kernel(void *ctx)
{
	(void)ctx;
	int st = k_state();
	int a = st >= 0 && (st & ST_AVAIL);
	int on = st >= 0 && (st & ST_ON);
	int fault = st >= 0 && (st & ST_FAULT);
	int ca, cl = 0, ch;
	os_unfair_lock_lock(&lock);
	ca = a != avail;
	avail = a;
	if (level > 0 && !on) {
		level = 0;                      /* auto-off or fault in the kernel */
		cl = 1;
	}
	ch = fault != overheated;
	overheated = fault;
	os_unfair_lock_unlock(&lock);
	if (ca) {
		post(n_avail, 0, a, 0);
	}
	if (cl) {
		say("kernel turned the torch off (timeout or fault)", "");
		post(n_level, 1, 0, 0);
	}
	if (ch) {
		post(n_heat, 0, fault, 0);
	}
}

static OSStatus
set_level(double v)
{
	if (!(v > 0)) {
		v = 0;
	}
	if (v > 1) {
		v = 1;
	}
	int permille = (int)(v * 1000.0 + 0.5);
	if (v > 0 && permille == 0) {
		permille = 1;
	}
	if (k_set(permille) != 0) {
		poll_kernel(NULL);
		return ERR_FAILED;
	}
	os_unfair_lock_lock(&lock);
	level = (float)v;
	os_unfair_lock_unlock(&lock);
	post(n_level, 1, 0, (float)v);
	return 0;
}

static OSStatus
h_reply(xpc_connection_t conn, xpc_object_t msg, xpc_object_t reply)
{
	uint32_t op = 0;
	uint64_t id = 0;
	OSStatus err = FigXPCMessageGetOpCode(msg, &op);
	if (err) {
		return err;
	}
	switch (op) {
	case OP('c', 'r', 'e', 'a'):
		err = FigXPCServerAssociateObjectWithConnection(conn, served, NULL, NULL, NULL, &id);
		if (!err) {
			xpc_dictionary_set_uint64(reply, KEY_OBJECT_ID, id);
		}
		return err;
	case OP('d', 'i', 's', 'p'):
		return FigXPCServerDisassociateObjectWithConnection(conn, xpc_dictionary_get_uint64(msg, KEY_OBJECT_ID));
	case OP('a', 'v', 'a', 'i'):
		poll_kernel(NULL);
		os_unfair_lock_lock(&lock);
		xpc_dictionary_set_bool(reply, KEY_PAYLOAD, avail != 0);
		os_unfair_lock_unlock(&lock);
		return 0;
	case OP('h', 'e', 'a', 't'):
		os_unfair_lock_lock(&lock);
		xpc_dictionary_set_bool(reply, KEY_PAYLOAD, overheated != 0);
		os_unfair_lock_unlock(&lock);
		return 0;
	case OP('p', 'w', 'r', '1'):
		poll_kernel(NULL);
		return avail ? 0 : ERR_FAILED;
	case OP('p', 'w', 'r', '0'):
		return 0;
	case OP('s', 'l', 'v', 'l'):
		return set_level(xpc_dictionary_get_double(msg, KEY_PAYLOAD));
	case OP('g', 'l', 'v', 'l'):
		os_unfair_lock_lock(&lock);
		xpc_dictionary_set_double(reply, KEY_PAYLOAD, level);
		os_unfair_lock_unlock(&lock);
		return 0;
	}
	return ERR_UNHANDLED;
}

static OSStatus
h_noreply(xpc_connection_t conn, xpc_object_t msg)
{
	(void)conn;
	uint32_t op = 0;
	OSStatus err = FigXPCMessageGetOpCode(msg, &op);
	if (err) {
		return err;
	}
	if (op == OP('n', 'o', 't', 'f')) {
		poll_kernel(NULL);
		post_all();
		return 0;
	}
	return ERR_UNHANDLED;
}

static const struct fig_server_callbacks callbacks = { 1, h_reply, h_noreply, { NULL, NULL } };

static int
is_service(const char *s)
{
	const char *t = SERVICE;
	if (s == NULL) {
		return 0;
	}
	while (*s && *s == *t) {
		s++;
		t++;
	}
	return *s == 0 && *t == 0;
}

static OSStatus
ocean_FigXPCServerStart(const char *name, const struct fig_server_callbacks *cb, CFDictionaryRef options,
    void **server)
{
	if (!is_service(name)) {
		return FigXPCServerStart(name, cb, options, server);
	}
	int st = k_state();
	if (st < 0 || !(st & ST_AVAIL)) {
		say("kern.ocean_torch_state unavailable (no boot-arg oceantorch=1?): stock flashlight server", "");
		return FigXPCServerStart(name, cb, options, server);
	}
	n_avail = CFStringCreateWithCString(NULL, "FlashlightAvailable", kCFStringEncodingUTF8);
	n_level = CFStringCreateWithCString(NULL, "FlashlightLevel", kCFStringEncodingUTF8);
	n_heat = CFStringCreateWithCString(NULL, "FlashlightOverheated", kCFStringEncodingUTF8);
	k_value = CFStringCreateWithCString(NULL, "FlashlightValue", kCFStringEncodingUTF8);
	served = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	queue = dispatch_queue_create("com.ocean.torch", NULL);
	if (!n_avail || !n_level || !n_heat || !k_value || !served || !queue) {
		say("setup failed: stock flashlight server", "");
		return FigXPCServerStart(name, cb, options, server);
	}
	avail = 1;
	/* the kernel may have been left on by an earlier mediaserverd: start from off */
	(void)k_set(0);
	dispatch_source_t t = dispatch_source_create(&_dispatch_source_type_timer, 0, 0, queue);
	if (t) {
		dispatch_source_set_event_handler_f(t, poll_kernel);
		dispatch_source_set_timer(t, dispatch_time(0, 1000000000LL), 1000000000ull, 100000000ull);
		dispatch_resume(t);
	}
	OSStatus err = FigXPCServerStart(name, &callbacks, options, server);
	say(err ? "FigXPCServerStart failed for " : "serving ", SERVICE " from kern.ocean_torch");
	return err;
}

/* dyld: calls to FigXPCServerStart from every other image go to ours */
__attribute__((used, section("__DATA,__interpose"))) static const struct {
	const void *replacement, *original;
} interpose[] = {
	{ (const void *)ocean_FigXPCServerStart, (const void *)FigXPCServerStart },
};
