/* Freestanding stand-in for <string.h>: the libSystem functions the shader
 * cache reader and the A5xx emitter (tools/metalsh) and the M8 code use;
 * all listed in tbd/libSystem.tbd. SPDX-License-Identifier: MIT */
#ifndef OM_SYSINC_STRING_H
#define OM_SYSINC_STRING_H
#include <stddef.h>
void *memcpy(void *d, const void *s, size_t n);
void *memmove(void *d, const void *s, size_t n);
void *memset(void *d, int c, size_t n);
int memcmp(const void *a, const void *b, size_t n);
int strcmp(const char *a, const char *b);
size_t strlen(const char *s);
/* -fno-builtin (build.sh) made every memcpy / memset a call into libSystem, also the fixed 2-, 4- and
 * 12-dword ones of the emitter's inner loops (emit_consts' 4-byte constant reads, fui, the texture
 * descriptors); the explicit builtins let clang inline the small constant-size ones and still call
 * libSystem for the rest (docs/60fps-plan.md section 15). Same semantics, same streams. */
#define memcpy(d, s, n) __builtin_memcpy((d), (s), (n))
#define memset(d, c, n) __builtin_memset((d), (c), (n))
#endif
