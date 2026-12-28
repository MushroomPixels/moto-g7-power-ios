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
CFTypeRef CFRetain(CFTypeRef cf);
void CFRelease(CFTypeRef cf);
long CFGetRetainCount(CFTypeRef cf);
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
kern_return_t IOServiceOpen(io_service_t service, mach_port_t owningTask, uint32_t type, mach_port_t *connect);
kern_return_t IOServiceClose(mach_port_t connect);
kern_return_t IOConnectCallStructMethod(mach_port_t connection, uint32_t selector, const void *in, size_t inSize,
    void *out, size_t *outSize);
extern mach_port_t mach_task_self_;     /* libsystem_kernel: mach_task_self() */

/* IOSurface.framework */
typedef struct __IOSurface *IOSurfaceRef;
#define kIOSurfaceLockReadOnly 0x1u
IOSurfaceRef IOSurfaceCreate(CFTypeRef properties);     /* CFDictionaryRef */
uint32_t IOSurfaceGetID(IOSurfaceRef s);
uint32_t IOSurfaceGetSeed(IOSurfaceRef s);
kern_return_t IOSurfaceLock(IOSurfaceRef s, uint32_t options, uint32_t *seed);
kern_return_t IOSurfaceUnlock(IOSurfaceRef s, uint32_t options, uint32_t *seed);
void *IOSurfaceGetBaseAddress(IOSurfaceRef s);
void *IOSurfaceGetBaseAddressOfPlane(IOSurfaceRef s, size_t plane);
size_t IOSurfaceGetBytesPerRowOfPlane(IOSurfaceRef s, size_t plane);
size_t IOSurfaceGetBytesPerElementOfPlane(IOSurfaceRef s, size_t plane);
size_t IOSurfaceGetWidthOfPlane(IOSurfaceRef s, size_t plane);
size_t IOSurfaceGetHeightOfPlane(IOSurfaceRef s, size_t plane);
size_t IOSurfaceGetPlaneCount(IOSurfaceRef s);
size_t IOSurfaceGetBytesPerRow(IOSurfaceRef s);
size_t IOSurfaceGetWidth(IOSurfaceRef s);
size_t IOSurfaceGetHeight(IOSurfaceRef s);
size_t IOSurfaceGetAllocSize(IOSurfaceRef s);
uint32_t IOSurfaceGetPixelFormat(IOSurfaceRef s);
void IOSurfaceIncrementUseCount(IOSurfaceRef s);
void IOSurfaceDecrementUseCount(IOSurfaceRef s);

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
void *dlsym(void *handle, const char *symbol);
#define RTLD_NOW 0x2
#define RTLD_DEFAULT ((void *)-2)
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
void sys_dcache_flush(void *start, size_t len);    /* data cache clean + invalidate of the range */
unsigned int sleep(unsigned int s);
int sysctlbyname(const char *name, void *old, size_t *oldlen, void *new_, size_t newlen);
#define O_WRONLY 0x0001
#define O_NOCTTY 0x20000
#define O_CLOEXEC 0x01000000
#define O_APPEND 0x0008
#define O_CREAT 0x0200
int fchmod(int fd, uint16_t mode);       /* mode_t is u16 on Darwin */
typedef struct os_unfair_lock_s {
	uint32_t opaque;
} os_unfair_lock;
void os_unfair_lock_lock(os_unfair_lock *l);
void os_unfair_lock_unlock(os_unfair_lock *l);
int usleep(uint32_t us);
/* libdispatch (in libSystem) */
typedef void *dispatch_queue_t;
typedef void *dispatch_group_t;
typedef uint64_t dispatch_time_t;
#define DISPATCH_TIME_NOW 0ull
#define DISPATCH_TIME_FOREVER (~0ull)
dispatch_queue_t dispatch_queue_create(const char *label, void *attr);  /* attr NULL: serial */
void dispatch_async_f(dispatch_queue_t q, void *ctx, void (*fn)(void *));
void dispatch_retain(id o);
void dispatch_release(id o);
dispatch_group_t dispatch_group_create(void);
void dispatch_group_enter(dispatch_group_t g);
void dispatch_group_leave(dispatch_group_t g);
long dispatch_group_wait(dispatch_group_t g, dispatch_time_t timeout);
dispatch_time_t dispatch_time(dispatch_time_t when, int64_t delta_ns);
typedef void *dispatch_semaphore_t;
dispatch_semaphore_t dispatch_semaphore_create(long value);
long dispatch_semaphore_wait(dispatch_semaphore_t s, dispatch_time_t timeout);
long dispatch_semaphore_signal(dispatch_semaphore_t s);
typedef void *dispatch_source_t;
extern const struct dispatch_source_type_s _dispatch_source_type_memorypressure;   /* DISPATCH_SOURCE_TYPE_MEMORYPRESSURE */
dispatch_source_t dispatch_source_create(const struct dispatch_source_type_s *type, uintptr_t handle, unsigned long mask,
                                         dispatch_queue_t q);
void dispatch_source_set_event_handler_f(dispatch_source_t s, void (*handler)(void *ctx));
unsigned long dispatch_source_get_data(dispatch_source_t s);
void dispatch_set_context(void *obj, void *ctx);
void dispatch_resume(void *obj);
/* libsystem_pthread, libsystem_kernel (errno) */
typedef struct _opaque_pthread_t *pthread_t;
int pthread_create(pthread_t *thread, const void *attr, void *(*start)(void *), void *arg);
int pthread_detach(pthread_t thread);
pthread_t pthread_self(void);
int *__error(void);
/* mach time (libsystem_kernel) */
struct mach_timebase_info {
	uint32_t numer, denom;
};
uint64_t mach_absolute_time(void);
kern_return_t mach_timebase_info(struct mach_timebase_info *info);
typedef void *os_log_t;
extern struct os_log_s _os_log_default;
void _os_log_impl(void *dso, os_log_t log, uint8_t type, const char *fmt, uint8_t *buf, uint32_t size);
extern char __dso_handle[];     /* provided by the linker */

#endif
