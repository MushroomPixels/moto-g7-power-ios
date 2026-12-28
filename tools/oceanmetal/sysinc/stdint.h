/* Freestanding stand-in for <stdint.h>, so that tools/oceangpu/oceangpu.h
 * (the /dev/oceangpu ioctl ABI) and tools/metalsh's shader cache reader and
 * A5xx emitter can be included as is; the same types as runtime.h.
 * SPDX-License-Identifier: MIT */
#ifndef OM_SYSINC_STDINT_H
#define OM_SYSINC_STDINT_H
typedef unsigned long long uint64_t;
typedef long long int64_t;
typedef unsigned int uint32_t;
typedef int int32_t;
typedef unsigned short uint16_t;
typedef short int16_t;
typedef unsigned char uint8_t;
typedef signed char int8_t;
typedef unsigned long uintptr_t;
typedef long intptr_t;
#endif
