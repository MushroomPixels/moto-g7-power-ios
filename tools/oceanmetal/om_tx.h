/*
 * The GPU transport (transport.c) and the kernel interface beyond
 * docs/gpu-uapi.md version 3: the user client and OGPU_SURF_WAIT (API 4) are in
 * the kernel since xnu patch 2130 (docs/apps.md) and in tools/oceangpu/oceangpu.h,
 * which wins over the fallbacks below (#ifndef). The userland side copes with
 * an older kernel (ENOTTY / no such user client).
 * SPDX-License-Identifier: MIT
 */
#ifndef OM_TX_H
#define OM_TX_H
#include "oceangpu.h"

/* IOServiceOpen(IOAcceleratorES "sgx", mach_task_self(), OGPU_UC_TYPE, &conn) gives a
 * user client that is one /dev/oceangpu client. External method N is ioctl number N (the low
 * byte of the request): IOConnectCallStructMethod with the ioctl's structure as input (IN
 * direction) and output (OUT direction), the size from the request. */
#ifndef OGPU_UC_TYPE
#define OGPU_UC_TYPE            0x4f475055u     /* 'OGPU' */
#endif
/* a BSD errno E comes back as this IOReturn (iokit_vendor_specific_err(E)) */
#ifndef OGPU_UC_ERR
#define OGPU_UC_ERR(e)          (0xe3ff8000u | (uint32_t)(e))
#endif
#define OGPU_UC_ERR_MASK        0xfffff000u
#define OGPU_UC_ERR_BASE        0xe3ff8000u

/* API version 4: wait for the GPU submit that last wrote (flags OGPU_SURF_WAIT_WRITE) or
 * used (0) an IOSurface, by its global id, from any client: the K3 surface fence of SwapEnd made
 * available to every CPU reader of a surface (another process's GPU output). result as OGPU_WAIT;
 * seq the submit waited for (0: the surface was never listed in a SUBMIT2, result DONE). */
#ifndef OGPU_SURF_WAIT
struct ogpu_surf_wait {
	uint32_t surface_id;    /* in: IOSurfaceGetID */
	uint32_t timeout_ms;    /* in: 0 just looks, at most 1000 */
	uint32_t flags;         /* in: OGPU_SURF_WAIT_WRITE */
	uint32_t result;        /* out: OGPU_WAIT_DONE / BUSY / ABORTED */
	uint32_t seq;           /* out: the submit */
	uint32_t done;          /* out: as OGPU_WAIT */
};
#define OGPU_SURF_WAIT          OGPU_IOC(OGPU_IN | OGPU_OUT, 14, sizeof(struct ogpu_surf_wait))
#define OGPU_SURF_WAIT_WRITE    1u
#define OGPU_SURF_WAIT_INVAL    2u
#endif
#define OGPU_API_SURF_WAIT      4u      /* OGPU_VERSION from which OGPU_SURF_WAIT exists */

/* transport.c: which transport the open uses */
enum { OM_TX_NONE, OM_TX_DEV, OM_TX_UC };
int om_tx_kind(void);
const char *om_tx_name(void);

#endif
