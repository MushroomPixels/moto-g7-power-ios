/*
 * /dev/oceangpu interface (kernel side: refs/xnu-8796/bsd/dev/ocean_gpudev.c,
 * patch xnu/patches/2069). Keep the two in step.
 *
 * GPU addresses are physical addresses (no GPU SMMU yet): root only,
 * boot-arg oceangpu=5, bring-up use only.
 */
#ifndef OCEANGPU_H
#define OCEANGPU_H
#include <stdint.h>

struct ogpu_info {
	uint32_t chip_id;       /* 0x05000600: Adreno 506 */
	uint32_t gmem_bytes;
	uint32_t ready;
	uint32_t pad;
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
