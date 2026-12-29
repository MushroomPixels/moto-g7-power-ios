/*
 * /dev/oceangpu interface (kernel side: refs/xnu-8796/bsd/dev/ocean_gpudev.c,
 * patch xnu/patches/2069). Keep the two in step.
 *
 * GPU addresses are physical addresses (identity-mapped by the GPU SMMU
 * with oceansmmu=1), boot-arg oceangpu=5, bring-up use only.
 */
#ifndef OCEANGPU_H
#define OCEANGPU_H
#include <stdint.h>

struct ogpu_info {
	uint32_t chip_id;       /* 0x05000600: Adreno 506 */
	uint32_t gmem_bytes;
	uint32_t ready;
	uint32_t pad;           /* patch 2105: the handles one client may hold (0 before: 256 for all) */
};
struct ogpu_alloc {
	uint64_t size;
	uint32_t handle;
	uint32_t pad;
	uint64_t gpu_addr;
};
struct ogpu_xfer {
	uint32_t handle;
	uint32_t pad;
	uint64_t offset;
	uint64_t user_ptr;
	uint64_t len;
};
struct ogpu_submit {
	uint32_t handle;
	uint32_t ndw;
	uint64_t offset;
	uint32_t timeout_ms;
	uint32_t seq;
	uint32_t rbbm_status;
	uint32_t pad;
};

/* BSD ioctl encoding (sys/ioccom.h) */
#define OGPU_IOC(dir, n, size)  ((uint32_t)(dir) | ((uint32_t)(size) & 0x1fffu) << 16 | (uint32_t)'g' << 8 | (n))
#define OGPU_IN                 0x80000000u
#define OGPU_OUT                0x40000000u
#define OGPU_INFO       OGPU_IOC(OGPU_OUT, 1, sizeof(struct ogpu_info))
#define OGPU_ALLOC      OGPU_IOC(OGPU_IN | OGPU_OUT, 2, sizeof(struct ogpu_alloc))
#define OGPU_FREE       OGPU_IOC(OGPU_IN, 3, sizeof(uint32_t))
#define OGPU_WRITE      OGPU_IOC(OGPU_IN, 4, sizeof(struct ogpu_xfer))
#define OGPU_READ       OGPU_IOC(OGPU_IN, 5, sizeof(struct ogpu_xfer))
#define OGPU_SUBMIT     OGPU_IOC(OGPU_IN | OGPU_OUT, 6, sizeof(struct ogpu_submit))

/*
 * API 2 (patch 2080, docs/gpu-uapi.md): OGPU_VERSION answers 2 (ENOTTY before).
 * Several opens, each owning its buffers; open needs root or the
 * com.ocean.gpu entitlement. SUBMIT and SUBMIT_ASYNC share struct ogpu_submit.
 */
struct ogpu_map {
	uint32_t handle;
	uint32_t flags;         /* OGPU_MAP_CACHED, else write-combined */
	uint64_t addr;          /* out: address in this process, stable until FREE / close */
	uint64_t size;          /* out: bytes mapped (the whole buffer) */
};
struct ogpu_sync {
	uint32_t handle;
	uint32_t op;            /* OGPU_SYNC_CLEAN (CPU wrote, GPU reads) | OGPU_SYNC_INVAL (GPU wrote, CPU reads) */
	uint64_t offset;
	uint64_t len;
};
struct ogpu_wait {
	uint32_t seq;           /* from SUBMIT / SUBMIT_ASYNC */
	uint32_t timeout_ms;    /* 0 = just look; at most 60000 */
	uint32_t result;        /* out: OGPU_WAIT_DONE / _BUSY / _ABORTED */
	uint32_t done;          /* out: everything up to this number finished or was aborted */
};
struct ogpu_import {
	uint32_t kind;          /* OGPU_IMPORT_SURFACE (id = IOSurface id) / OGPU_IMPORT_FRAMEBUFFER */
	uint32_t id;
	uint32_t handle;        /* out */
	uint32_t pad;
	uint64_t gpu_addr;      /* out */
	uint64_t size;          /* out */
};
#define OGPU_MAP        OGPU_IOC(OGPU_IN | OGPU_OUT, 7, sizeof(struct ogpu_map))
#define OGPU_SYNC       OGPU_IOC(OGPU_IN, 8, sizeof(struct ogpu_sync))
#define OGPU_SUBMIT_ASYNC OGPU_IOC(OGPU_IN | OGPU_OUT, 9, sizeof(struct ogpu_submit))
#define OGPU_WAIT       OGPU_IOC(OGPU_IN | OGPU_OUT, 10, sizeof(struct ogpu_wait))
#define OGPU_IMPORT     OGPU_IOC(OGPU_IN | OGPU_OUT, 11, sizeof(struct ogpu_import))
#define OGPU_VERSION    OGPU_IOC(OGPU_OUT, 12, sizeof(uint32_t))
#define OGPU_MAP_CACHED         1u
#define OGPU_SYNC_CLEAN         1u
#define OGPU_SYNC_INVAL         2u
#define OGPU_WAIT_DONE          0u
#define OGPU_WAIT_BUSY          1u
#define OGPU_WAIT_ABORTED       2u
#define OGPU_IMPORT_SURFACE     1u
#define OGPU_IMPORT_FRAMEBUFFER 2u
#define OGPU_ENTITLEMENT        "com.ocean.gpu"

/*
 * API 3 (patches 2082-2085, docs/gpu-uapi.md): OGPU_VERSION answers 3.
 * With oceansmmu=1 an IOSurface import (scattered or not) gets a GPU address
 * in the VA window 0x10000000-0x3fffffff, not its physical address.
 * OGPU_SUBMIT2 = SUBMIT_ASYNC + the buffers the IB uses: imported surfaces
 * are cache-cleaned (read) or cleaned + invalidated (written) before the IB,
 * and the display's SwapEnd waits for the submit before showing them.
 */
struct ogpu_res {
	uint32_t handle;
	uint32_t flags;         /* OGPU_RES_READ | OGPU_RES_WRITE */
};
struct ogpu_submit2 {
	uint32_t handle;        /* as struct ogpu_submit */
	uint32_t ndw;
	uint64_t offset;
	uint32_t timeout_ms;
	uint32_t seq;           /* out */
	uint32_t nres;          /* 0..OGPU_MAXRES */
	uint32_t flags;         /* 0 */
	uint64_t res;           /* pointer to struct ogpu_res[nres] */
};
#define OGPU_SUBMIT2    OGPU_IOC(OGPU_IN | OGPU_OUT, 13, sizeof(struct ogpu_submit2))
#define OGPU_RES_READ           1u
#define OGPU_RES_WRITE          2u
#define OGPU_MAXRES             64u
#define OGPU_VA_BASE            0x10000000ull
#define OGPU_VA_END             0x40000000ull

/*
 * API 4 (xnu patch 2130, docs/apps.md): OGPU_VERSION answers 4.
 * OGPU_SURF_WAIT: wait for the SUBMIT2 that last wrote (OGPU_SURF_WAIT_WRITE)
 * or used an IOSurface, by its global id, from any client (the fence SwapEnd
 * waits on, for CPU readers of another process's GPU output); with
 * OGPU_SURF_WAIT_INVAL the surface's CPU caches are cleaned + invalidated once
 * a recorded GPU write is done. An unknown id answers DONE with seq 0.
 * The same clients through an IOKit user client: IOServiceOpen(IOAcceleratorES,
 * mach_task_self(), OGPU_UC_TYPE): external method N = ioctl number N, the
 * structure as input (IN) and / or output (OUT); an errno E comes back as the
 * IOReturn OGPU_UC_ERR(E).
 */
struct ogpu_surf_wait {
	uint32_t surface_id;    /* IOSurfaceGetID */
	uint32_t timeout_ms;    /* 0 just looks, at most 1000 */
	uint32_t flags;         /* OGPU_SURF_WAIT_WRITE | OGPU_SURF_WAIT_INVAL */
	uint32_t result;        /* out: OGPU_WAIT_DONE / BUSY / ABORTED */
	uint32_t seq;           /* out: the submit waited for, 0 when none was recorded */
	uint32_t done;          /* out: as struct ogpu_wait */
};
#define OGPU_SURF_WAIT          OGPU_IOC(OGPU_IN | OGPU_OUT, 14, sizeof(struct ogpu_surf_wait))
#define OGPU_SURF_WAIT_WRITE    1u
#define OGPU_SURF_WAIT_INVAL    2u
#define OGPU_UC_TYPE            0x4f475055u     /* 'OGPU' */
#define OGPU_UC_ERR(e)          (0xe3ff8000u | (uint32_t)(e))

/*
 * API 5 (xnu patch 2170, docs/60fps-plan.md section 12): OGPU_VERSION answers 5. Two hints a
 * client may send only to a kernel that answered 5 (an older one refuses them with EINVAL):
 * OGPU_RES_GPU_ONLY in a SUBMIT2 entry: no CPU wrote the surface since this handle's last SUBMIT2
 * maintenance; the kernel then leaves the clean (+ invalidate) out if it did that maintenance and
 * the surface's lock seed is unchanged. OGPU_SYNC_SWAP with OGPU_SYNC_INVAL (alone): the
 * invalidate is left out for a display swap surface (its swap path invalidates after the GPU
 * itself). Boot-arg oceangpuonly=0 makes the kernel ignore both.
 */
#define OGPU_RES_GPU_ONLY       4u
#define OGPU_SYNC_SWAP          4u
#define OGPU_API_GPU_ONLY       5u

/* PM4 packet headers (odd parity per field) */
static inline uint32_t
ogpu_parity(uint32_t v)
{
	return (0x9669u >> (0xfu & (v ^ v >> 4 ^ v >> 8 ^ v >> 12 ^ v >> 16 ^ v >> 20 ^ v >> 24 ^ v >> 28))) & 1u;
}
static inline uint32_t
ogpu_pkt7(uint32_t op, uint32_t cnt)
{
	return 0x70000000u | cnt | ogpu_parity(cnt) << 15 | (op & 0x7fu) << 16 | ogpu_parity(op) << 23;
}
static inline uint32_t
ogpu_pkt4(uint32_t reg, uint32_t cnt)
{
	return 0x40000000u | cnt | ogpu_parity(cnt) << 7 | (reg & 0x3ffffu) << 8 | ogpu_parity(reg) << 27;
}
#define OGPU_CP_MEM_WRITE       0x3d
#define OGPU_CP_NOP             0x10
#endif
