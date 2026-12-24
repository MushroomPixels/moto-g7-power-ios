#pragma once
#include <stdint.h>

/*
 * Identity map for the shim, built from the DTB at boot:
 *   0-1 GB         Device-nGnRE, XN (peripherals; never speculated)
 *   /memory RAM    Normal write-back
 *   no-map regions UNMAPPED (TZ / hypervisor / modem carve-outs: a
 *                  speculative access there is an XPU violation -> reset)
 *   extra NC list  Normal non-cacheable, XN (framebuffer, pstore)
 * 39-bit VA, 4 KB granule: L1 1 GB -> L2 2 MB blocks -> L3 4 KB pages only
 * where a region boundary falls inside a 2 MB block.
 */

enum { MAP_NONE = 0, MAP_WB = 1, MAP_NC = 2, MAP_DEV = 3 };

struct mmu_stats {
	int ram, holes, nc;		/* ranges used */
	int blk_wb, blk_nc, blk_none;	/* 2 MB blocks by type */
	int l3;				/* 4 KB tables used */
	int err;
};

/* Build the tables. nc[] = {base, size} pairs mapped non-cacheable. */
int mmu_build(uintptr_t dtb, const uint64_t (*nc)[2], int nnc, struct mmu_stats *st);
/* Walk the built tables: MAP_* for physical/virtual address `a`. */
int mmu_lookup(uint64_t a);
/* Load TTBR0/TCR/MAIR and turn on MMU + caches. */
void mmu_on(void);
