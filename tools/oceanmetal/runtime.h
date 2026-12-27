/*
 * Hand-declared prototypes for the few iOS libraries OceanMetal and
 * mtl-probe use. There is no iOS SDK on the build machine: every name here
 * is a public C symbol that was checked against the exports of the dyld
 * shared cache of build 20H392 (see check.sh), and every library has a stub
 * .tbd in tbd/ that lists exactly these symbols.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef OCEANMETAL_RUNTIME_H
#define OCEANMETAL_RUNTIME_H

typedef unsigned long size_t;
typedef long ssize_t;
typedef unsigned long uintptr_t;
typedef unsigned long long uint64_t;
typedef long long int64_t;
typedef unsigned int uint32_t;
typedef int int32_t;
typedef unsigned short uint16_t;
typedef unsigned char uint8_t;
typedef _Bool BOOL;                     /* ObjC BOOL is bool on arm64 */
#define YES ((BOOL)1)
#define NO ((BOOL)0)
#define NULL ((void *)0)

/* libobjc.A.dylib */
typedef struct objc_object *id;
typedef struct objc_class *Class;
typedef struct objc_selector *SEL;
typedef struct objc_ivar *Ivar;
typedef struct objc_object Protocol;
typedef void (*IMP)(void);
struct objc_super {
	id receiver;
	Class super_class;              /* class where the method search starts */
};
struct objc_method_description {
	SEL name;
	char *types;
};

Class objc_getClass(const char *name);
Class objc_allocateClassPair(Class superclass, const char *name, size_t extra);
void objc_registerClassPair(Class cls);
BOOL class_addMethod(Class cls, SEL name, IMP imp, const char *types);
BOOL class_addProtocol(Class cls, Protocol *protocol);
BOOL class_addIvar(Class cls, const char *name, size_t size, uint8_t alignment, const char *types);
Ivar class_getInstanceVariable(Class cls, const char *name);
long ivar_getOffset(Ivar v);
Protocol *objc_getProtocol(const char *name);
BOOL class_conformsToProtocol(Class cls, Protocol *protocol);
struct objc_method_description protocol_getMethodDescription(Protocol *p, SEL sel, BOOL required, BOOL instance);
Class class_getSuperclass(Class cls);
const char *class_getName(Class cls);
Class object_getClass(id obj);
SEL sel_registerName(const char *name);
const char *sel_getName(SEL sel);
void *objc_autoreleasePoolPush(void);
void objc_autoreleasePoolPop(void *pool);
id objc_retain(id o);
void objc_release(id o);
id objc_autorelease(id o);
/* Never called through these types: always cast to the exact prototype. */
void objc_msgSend(void);
void objc_msgSendSuper(void);

/* CoreFoundation */
typedef const struct __CFString *CFStringRef;
typedef const void *CFTypeRef;
typedef void *CFMutableDictionaryRef;
#define kCFStringEncodingUTF8 0x08000100u
BOOL CFStringGetCString(CFStringRef s, char *buf, long size, uint32_t encoding);
#define OCEAN_CFSTR(s) ((id)__builtin___CFStringMakeConstantString(s))

/* IOKit */
typedef uint32_t mach_port_t;
typedef mach_port_t io_object_t;
typedef io_object_t io_service_t;
typedef int kern_return_t;
kern_return_t IOObjectRetain(io_object_t o);
kern_return_t IOObjectRelease(io_object_t o);
kern_return_t IORegistryEntryGetRegistryEntryID(io_object_t entry, uint64_t *id);
kern_return_t IORegistryEntryGetName(io_object_t entry, char name[128]);
CFMutableDictionaryRef IOServiceMatching(const char *name);
io_service_t IOServiceGetMatchingService(mach_port_t mainPort, CFMutableDictionaryRef matching);

/* Metal */
id MTLCreateSystemDefaultDevice(void);
void MTLAddDevice(id device);

/* libSystem (libdyld, libsystem_kernel, libsystem_c, libsystem_trace, libsystem_platform) */
typedef struct {
	const char *dli_fname;
	void *dli_fbase;
	const char *dli_sname;
	void *dli_saddr;
} Dl_info;
int dladdr(const void *addr, Dl_info *info);
void *dlopen(const char *path, int mode);
const char *dlerror(void);
#define RTLD_NOW 0x2
int open(const char *path, int flags, ...);
int close(int fd);
int ioctl(int fd, unsigned long request, ...);
void *malloc(size_t n);
void *calloc(size_t n, size_t size);
void free(void *p);
void *_Block_copy(const void *block);
void _Block_release(const void *block);
#define O_RDWR 0x0002
ssize_t write(int fd, const void *buf, size_t n);
int getpid(void);
const char *getprogname(void);
char *getenv(const char *name);
unsigned int sleep(unsigned int s);
int sysctlbyname(const char *name, void *old, size_t *oldlen, void *new_, size_t newlen);
#define O_WRONLY 0x0001
#define O_NOCTTY 0x20000
#define O_CLOEXEC 0x01000000
typedef struct os_unfair_lock_s {
	uint32_t opaque;
} os_unfair_lock;
void os_unfair_lock_lock(os_unfair_lock *l);
void os_unfair_lock_unlock(os_unfair_lock *l);
typedef void *os_log_t;
extern struct os_log_s _os_log_default;
void _os_log_impl(void *dso, os_log_t log, uint8_t type, const char *fmt, uint8_t *buf, uint32_t size);
extern char __dso_handle[];     /* provided by the linker */

#endif
