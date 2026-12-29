/*
 * Shared between oceanmetal.c (device class, logging, zero stubs) and
 * objects.c (the M6 objects). All hidden (-fvisibility=hidden).
 * SPDX-License-Identifier: MIT
 */
#ifndef OM_H
#define OM_H

struct line {
	char b[640];
	unsigned n;
};

enum {
	ORIG_IMPL = 1,          /* one of our own methods */
	ORIG_STUB,              /* required protocol method, zero stub on the device */
	ORIG_FWD,               /* forwarded to the null sink */
	ORIG_ABSTRACT,          /* _MTLDevice method that called doesNotRecognizeSelector: */
	ORIG_RESOLVE,           /* +resolveInstanceMethod: (from a call or a respondsToSelector: probe) */
	ORIG_CLASS,             /* class method resolver */
};

void put_s(struct line *l, const char *s);
void put_x(struct line *l, uint64_t v);
void put_u(struct line *l, uint64_t v);
void line_begin(struct line *l);
void line_emit(struct line *l);
void line_emit_bg(struct line *l);      /* the same line, written later by a background queue */
void om_log(const char *a, const char *b);
int om_streq(const char *a, const char *b);
/* log the first call of SEL (and new callers); returns the stub return kind */
int om_note(int orig, id self, SEL sel, const char *extra, uint32_t *size);

extern id g_sink;               /* null sink: answers every selector with 0 */

/* CPU counters (om_perf.h; oceanmetal.c): relaxed atomic adds */
#include "om_perf.h"
extern struct om_perf g_perf;
const struct om_perf *om_perf_counters(void);   /* fills the timebase */
#define OM_PERF_ADD(f, v) ((void)__atomic_fetch_add(&g_perf.f, (uint64_t)(v), __ATOMIC_RELAXED))
/* a counter only ever changed under one lock (render.c's draw lock): a plain load and store, no
 * exclusive-monitor loop (ARMv8.0 has no LSE atomics); readers see whole 64-bit values */
#define OM_PERF_ADD_LOCKED(f, v) \
	__atomic_store_n(&g_perf.f, __atomic_load_n(&g_perf.f, __ATOMIC_RELAXED) + (uint64_t)(v), __ATOMIC_RELAXED)

/* objects.c */
int om_objects_init(Class device_class);
int om_is_own_class(Class c);
void om_objects_set_device(id dev);
uint64_t om_res_bytes(void);    /* live buffer / texture memory of this process (-currentAllocatedSize) */
/* CoreAnimation: compile its generic pipelines at run time (objects.c; device init, newCommandQueue) */
void om_ca_runtime_pipelines(void);
/* -formattedDescription: of every OceanMetal class (objects.c; Metal descriptors put it in NSArrays) */
id om_formattedDescription(id self, SEL _cmd, uint64_t indent);

/* om_gate.c: the per-process gate (an app or program listed in OCEANMETAL_APPS or the apps plist) */
int om_gate_app(void);

/* om_ciguard.c: CoreImage's OpenGL ES fallback returns nil instead of calling a null GL function */
void om_ci_guard_install(void);

/* om_guard.c: crash-loop guard */
int om_guard_allow(void);       /* 0: register no device in this process */
void om_guard_hook(void);       /* after om_objects_init: count commits */

#endif
