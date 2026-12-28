/* Freestanding stand-in for <stddef.h>; the same types as runtime.h.
 * SPDX-License-Identifier: MIT */
#ifndef OM_SYSINC_STDDEF_H
#define OM_SYSINC_STDDEF_H
typedef unsigned long size_t;
typedef long ptrdiff_t;
#ifndef NULL
#define NULL ((void *)0)
#endif
#define offsetof(t, m) __builtin_offsetof(t, m)
#endif
