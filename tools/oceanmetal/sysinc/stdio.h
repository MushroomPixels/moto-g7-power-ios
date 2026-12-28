/* Freestanding stand-in for <stdio.h>: formatting only (libSystem, listed
 * in tbd/libSystem.tbd). SPDX-License-Identifier: MIT */
#ifndef OM_SYSINC_STDIO_H
#define OM_SYSINC_STDIO_H
#include <stdarg.h>
#include <stddef.h>
int snprintf(char *s, size_t n, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
int vsnprintf(char *s, size_t n, const char *fmt, va_list ap) __attribute__((format(printf, 3, 0)));
#endif
