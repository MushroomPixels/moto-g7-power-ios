/*
 * Small Objective-C call helpers for library.c / render.c (objects.c has
 * its own static copies). Include after runtime.h.
 * SPDX-License-Identifier: MIT
 */
#ifndef OM_OBJC_H
#define OM_OBJC_H

static inline SEL S_(const char *n) { return sel_registerName(n); }
static inline id m_id(id o, const char *s) { return o ? ((id (*)(id, SEL))objc_msgSend)(o, S_(s)) : NULL; }
static inline uint64_t m_u64(id o, const char *s) { return o ? ((uint64_t (*)(id, SEL))objc_msgSend)(o, S_(s)) : 0; }
static inline BOOL m_bool(id o, const char *s) { return o ? ((BOOL (*)(id, SEL))objc_msgSend)(o, S_(s)) : NO; }
static inline float m_float(id o, const char *s) { return o ? ((float (*)(id, SEL))objc_msgSend)(o, S_(s)) : 0.0f; }
static inline id m_id_u64(id o, const char *s, uint64_t a) { return o ? ((id (*)(id, SEL, uint64_t))objc_msgSend)(o, S_(s), a) : NULL; }
static inline id m_id_id(id o, const char *s, id a) { return o ? ((id (*)(id, SEL, id))objc_msgSend)(o, S_(s), a) : NULL; }
static inline BOOL m_responds(id o, const char *s)
{
	return o ? ((BOOL (*)(id, SEL, SEL))objc_msgSend)(o, S_("respondsToSelector:"), S_(s)) : NO;
}
/* element I of a Metal descriptor array (colorAttachments, attributes, layouts) */
static inline id m_at(id arr, uint64_t i) { return m_id_u64(arr, "objectAtIndexedSubscript:", i); }

static inline void
m_set(id *slot, id v)
{
	if (v) {
		objc_retain(v);
	}
	if (*slot) {
		objc_release(*slot);
	}
	*slot = v;
}

/* objc_setAssociatedObject: keeps OBJ alive as long as OWNER (key = OBJ) */
void objc_setAssociatedObject(id object, const void *key, id value, uintptr_t policy);
#define OM_ASSOC_RETAIN_NONATOMIC 1u
static inline void
m_keep(id owner, id obj)
{
	if (owner && obj) {
		objc_setAssociatedObject(owner, obj, obj, OM_ASSOC_RETAIN_NONATOMIC);
	}
}

/* Block literal layout (the ABI), for calling handler blocks from C */
struct om_block_lit {
	void *isa;
	int flags, reserved;
	void (*invoke)(void *, ...);
	void *descriptor;
};

/* libSystem additions used by library.c (listed in tbd/libSystem.tbd) */
ssize_t read(int fd, void *buf, size_t n);
int64_t lseek(int fd, int64_t off, int whence);
#define OM_SEEK_SET 0
#define OM_SEEK_END 2
typedef id dispatch_data_t;
dispatch_data_t dispatch_data_create_map(dispatch_data_t data, const void **buffer_ptr, size_t *size_ptr);
void dispatch_release(id object);

#endif
