/*
 * mtl-probe: test client for OceanMetal.bundle (milestone M6, step 1).
 *
 *   mtl-probe [--delay=SECONDS] [--no-direct] [--stdout]
 *
 * 1. MTLCreateSystemDefaultDevice(). With the kernel publishing
 *    MetalPluginName = OceanMetal on IOAcceleratorES this is our device.
 * 2. If that is nil (the kernel does not publish the property yet) and
 *    --no-direct is not given: dlopen the bundle from
 *    /System/Library/Extensions/OceanMetal.bundle, do by hand what Metal's
 *    MTLRegisterDevices() does ([[OceanMTLDevice alloc]
 *    initWithAcceleratorPort:<IOAcceleratorES service or 0>], then
 *    MTLAddDevice(), which runs initLimits/initFeatureQueries), and call
 *    MTLCreateSystemDefaultDevice() again to see that Metal now returns it.
 * 3. Sends a few messages and prints the results: name, registryID,
 *    featureProfile, conformance, maxBufferLength, supportsFamily:,
 *    maxThreadsPerThreadgroup, a struct-in-memory stub
 *    (sparseTileSizeWithTextureType:pixelFormat:sampleCount:), newCommandQueue,
 *    newBufferWithLength:options:, respondsToSelector: of an optional method,
 *    and a selector no protocol has (forwarded to the bundle's null sink).
 *
 * Output goes to /dev/console (or stdout with --stdout); the bundle's own log
 * lines (prefix "oceanmetal[pid mtl-probe]") go to /dev/console. Freestanding:
 * no SDK, prototypes in runtime.h, linked against the stubs in tbd/.
 *
 * SPDX-License-Identifier: MIT
 */
#include "runtime.h"

#define BUNDLE_EXE "/System/Library/Extensions/OceanMetal.bundle/OceanMetal"

static int out_fd = -1;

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
	if (out_fd >= 0 && s) {
		(void)write(out_fd, s, slen(s));
	}
}

static void
sayx(const char *label, uint64_t v)
{
	char b[20];
	int i = 0;
	b[i++] = '0';
	b[i++] = 'x';
	int started = 0;
	for (int sh = 60; sh >= 0; sh -= 4) {
		unsigned d = (unsigned)(v >> sh) & 0xfu;
		if (d || started || sh == 0) {
			b[i++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
			started = 1;
		}
	}
	b[i] = 0;
	say(label);
	say(b);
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
	while (*p && *s == *p) {
		s++;
		p++;
	}
	return *p == 0;
}

/* Typed objc_msgSend casts: arm64 needs the exact (non-variadic) prototype. */
static SEL S(const char *n) { return sel_registerName(n); }
static id msg_id(id o, const char *s) { return ((id (*)(id, SEL))objc_msgSend)(o, S(s)); }
static uint64_t msg_u64(id o, const char *s) { return ((uint64_t (*)(id, SEL))objc_msgSend)(o, S(s)); }
static BOOL msg_b_q(id o, const char *s, int64_t a) { return ((BOOL (*)(id, SEL, int64_t))objc_msgSend)(o, S(s), a); }
static BOOL msg_b_sel(id o, const char *s, SEL a) { return ((BOOL (*)(id, SEL, SEL))objc_msgSend)(o, S(s), a); }
static BOOL msg_b_proto(id o, const char *s, Protocol *a) { return ((BOOL (*)(id, SEL, Protocol *))objc_msgSend)(o, S(s), a); }
static id msg_id_u32(id o, const char *s, uint32_t a) { return ((id (*)(id, SEL, uint32_t))objc_msgSend)(o, S(s), a); }
static id msg_id_u64_u64(id o, const char *s, uint64_t a, uint64_t b) { return ((id (*)(id, SEL, uint64_t, uint64_t))objc_msgSend)(o, S(s), a, b); }

struct mtl_size {
	uint64_t w, h, d;
};

static struct mtl_size msg_size(id o, const char *s) { return ((struct mtl_size (*)(id, SEL))objc_msgSend)(o, S(s)); }
static struct mtl_size msg_size_3(id o, const char *s, uint64_t a, uint64_t b, uint64_t c)
{
	return ((struct mtl_size (*)(id, SEL, uint64_t, uint64_t, uint64_t))objc_msgSend)(o, S(s), a, b, c);
}

static void
say_str(const char *label, id str)
{
	char b[256];
	say(label);
	if (str == NULL) {
		say("nil");
	} else if (CFStringGetCString((CFStringRef)str, b, sizeof(b), kCFStringEncodingUTF8)) {
		say("\"");
		say(b);
		say("\"");
	} else {
		sayx("(not a string) ", (uintptr_t)str);
	}
}

static void
say_obj(const char *label, id o)
{
	say(label);
	if (o == NULL) {
		say("nil");
		return;
	}
	sayx("", (uintptr_t)o);
	say(" (");
	say(class_getName(object_getClass(o)));
	say(")");
}

static id
direct_device(void)
{
	say("mtl-probe: direct: dlopen " BUNDLE_EXE "\n");
	if (dlopen(BUNDLE_EXE, RTLD_NOW) == NULL) {
		say("mtl-probe: dlopen failed: ");
		say(dlerror());
		say("\n");
		return NULL;
	}
	Class cls = objc_getClass("OceanMTLDevice");
	if (cls == NULL) {
		say("mtl-probe: no class OceanMTLDevice after dlopen\n");
		return NULL;
	}
	io_service_t svc = IOServiceGetMatchingService(0, IOServiceMatching("IOAcceleratorES"));
	sayx("mtl-probe: IOAcceleratorES service ", svc);
	say(svc ? "\n" : " (none: initialising with port 0)\n");
	id dev = msg_id_u32(msg_id((id)cls, "alloc"), "initWithAcceleratorPort:", svc);
	if (svc) {
		(void)IOObjectRelease(svc);     /* as MTLRegisterDevices does; the device retains it */
	}
	say_obj("mtl-probe: [[OceanMTLDevice alloc] initWithAcceleratorPort:] = ", dev);
	say("\n");
	if (dev == NULL) {
		return NULL;
	}
	say("mtl-probe: MTLAddDevice (asserts MTLDevice/MTLDeviceSPI, runs initLimits/initFeatureQueries)\n");
	MTLAddDevice(dev);
	id again = MTLCreateSystemDefaultDevice();
	say_obj("mtl-probe: MTLCreateSystemDefaultDevice() now = ", again);
	say(again == dev ? " (our device)\n" : " (NOT our device)\n");
	return dev;
}

static void
exercise(id dev)
{
	Protocol *p1 = objc_getProtocol("MTLDevice"), *p2 = objc_getProtocol("MTLDeviceSPI");
	say("mtl-probe: conformsToProtocol: MTLDevice ");
	say(p1 && msg_b_proto(dev, "conformsToProtocol:", p1) ? "yes" : "NO");
	say(", MTLDeviceSPI ");
	say(p2 && msg_b_proto(dev, "conformsToProtocol:", p2) ? "yes" : "NO");
	say("\n");

	say_str("mtl-probe: name = ", msg_id(dev, "name"));
	say("\n");
	sayx("mtl-probe: registryID = ", msg_u64(dev, "registryID"));
	sayx(", featureProfile = ", msg_u64(dev, "featureProfile"));
	sayx(", maxBufferLength = ", msg_u64(dev, "maxBufferLength"));
	say("\n");
	say("mtl-probe: supportsFamily: Apple1 ");
	say(msg_b_q(dev, "supportsFamily:", 1001) ? "yes" : "no");
	say(", Apple2 ");
	say(msg_b_q(dev, "supportsFamily:", 1002) ? "yes" : "no");
	say(", Common1 ");
	say(msg_b_q(dev, "supportsFamily:", 3001) ? "yes" : "no");
	say("\n");

	struct mtl_size t = msg_size(dev, "maxThreadsPerThreadgroup");
	sayx("mtl-probe: maxThreadsPerThreadgroup = ", t.w);
	sayx(" ", t.h);
	sayx(" ", t.d);
	say("\n");
	/* a required method we do not implement that returns 24 bytes in memory:
	 * the bundle's zero stub must clear the caller's x8 buffer */
	struct mtl_size sp = { 0x1111, 0x2222, 0x3333 };
	sp = msg_size_3(dev, "sparseTileSizeWithTextureType:pixelFormat:sampleCount:", 2, 80, 1);
	sayx("mtl-probe: sparseTileSize (stub, expect 0 0 0) = ", sp.w);
	sayx(" ", sp.h);
	sayx(" ", sp.d);
	say("\n");

	id q = msg_id(dev, "newCommandQueue");
	say_obj("mtl-probe: newCommandQueue = ", q);
	say("\n");
	id b = msg_id_u64_u64(dev, "newBufferWithLength:options:", 4096, 0);
	say_obj("mtl-probe: newBufferWithLength:4096 options:0 = ", b);
	say("\n");

	say("mtl-probe: respondsToSelector: supportsYCBCRPackedFormats12 ");
	say(msg_b_sel(dev, "respondsToSelector:", S("supportsYCBCRPackedFormats12")) ? "yes" : "no");
	say(", newBufferWithLength:options: ");
	say(msg_b_sel(dev, "respondsToSelector:", S("newBufferWithLength:options:")) ? "yes" : "no");
	say("\n");
	id u = msg_id(dev, "oceanProbeSelectorNobodyImplements");
	say_obj("mtl-probe: oceanProbeSelectorNobodyImplements (forwarded, expect nil) = ", u);
	say("\n");
	say("mtl-probe: done (bundle log lines above list every stubbed selector)\n");
}

int main(int argc, char **argv);

int
main(int argc, char **argv)
{
	int direct = 1, to_stdout = 0;
	unsigned delay = 0;
	for (int i = 1; i < argc; i++) {
		if (streq(argv[i], "--no-direct")) {
			direct = 0;
		} else if (streq(argv[i], "--stdout")) {
			to_stdout = 1;
		} else if (prefix(argv[i], "--delay=")) {
			for (const char *p = argv[i] + 8; *p >= '0' && *p <= '9'; p++) {
				delay = delay * 10 + (unsigned)(*p - '0');
			}
		}
	}
	out_fd = to_stdout ? 1 : open("/dev/console", O_WRONLY | O_NOCTTY);
	if (out_fd < 0) {
		out_fd = 1;
	}
	if (delay) {
		sayx("mtl-probe: waiting (s) ", delay);
		say("\n");
		(void)sleep(delay);
	}
	void *pool = objc_autoreleasePoolPush();
	say("mtl-probe: MTLCreateSystemDefaultDevice()\n");
	id dev = MTLCreateSystemDefaultDevice();
	say_obj("mtl-probe: system default device = ", dev);
	say("\n");
	if (dev == NULL && direct) {
		dev = direct_device();
	}
	if (dev == NULL) {
		say("mtl-probe: no device: FAILED\n");
		objc_autoreleasePoolPop(pool);
		return 1;
	}
	exercise(dev);
	objc_autoreleasePoolPop(pool);
	return 0;
}
