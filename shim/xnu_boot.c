/*
 * Act as iBoot for xnu on ocean.
 *
 * The boot image's ramdisk is a SWEETXNU payload (tools/third_party/ios-sweet/
 * mkpayload.py: kernel segments with chained fixups already resolved + ADT +
 * boot command line). Layout and boot_args follow ios-sweet's MIT loader.
 *
 *   1. find the payload through /chosen linux,initrd-start / -end
 *   2. copy each segment to phys_base + (vmaddr - virt_base)
 *   3. ADT and boot_args (Revision/Version 2) right behind the kernel
 *   4. start xnu on Gold cpu4 (MPIDR 0x100) with PSCI CPU_ON: the core enters
 *      at the given address at EL1 with MMU and caches off and x0 = context,
 *      which is exactly xnu's entry contract (x0 = boot_args, physical)
 *   5. this (Silver) core turns itself off
 *
 * Runs with the MMU off: every load and store goes straight to RAM, so the
 * Gold core sees all of it without any cache maintenance.
 */
#include <stdint.h>
#include "console.h"
#include "fdt.h"
#include "pstore.h"
#include "xnu_boot.h"

#define BOOT_LINE_LENGTH	608
#define PAGE_16K		0x4000UL
#define PSCI_CPU_OFF		0x84000002
#define PSCI_CPU_ON		0xc4000003
#define PSCI_AFFINITY_INFO	0xc4000004
#define XNU_MPIDR		0x100	/* topaz's kernel insists on booting here */

extern uint64_t smc_call(uint64_t fn, uint64_t a1, uint64_t a2, uint64_t a3);

struct payload_seg { uint64_t vmaddr, vmsize, file_off, file_size; };
struct payload {
	char magic[8];
	uint32_t version, nsegs;
	uint64_t virt_base, entry_va, adt_off, adt_size, kernel_end;
	uint64_t phys_base, mem_size;
	char cmdline[BOOT_LINE_LENGTH];
	struct payload_seg segs[];
};
struct boot_video { uint64_t v_baseAddr, v_display, v_rowBytes, v_width, v_height, v_depth; };
struct boot_args {		/* pexpert/pexpert/arm64/boot.h, Revision/Version 2 */
	uint16_t Revision, Version;
	uint64_t virtBase, physBase, memSize, topOfKernelData;
	struct boot_video Video;
	uint32_t machineType;
	uint64_t deviceTreeP;
	uint32_t deviceTreeLength;
	char CommandLine[BOOT_LINE_LENGTH];
	uint64_t bootFlags, memSizeActual;
};
_Static_assert(__builtin_offsetof(struct payload, segs) == 0x2a8, "payload header layout");
_Static_assert(__builtin_offsetof(struct boot_args, Video) == 40, "boot_args layout");
_Static_assert(__builtin_offsetof(struct boot_args, CommandLine) == 108, "boot_args layout");
_Static_assert(sizeof(struct boot_args) == 736, "boot_args layout");

/* MMU off: Device memory, aligned 8-byte accesses only */
static void copy64(uintptr_t dst, uintptr_t src, uint64_t n)
{
	volatile uint64_t *d = (volatile uint64_t *)dst;
	volatile const uint64_t *s = (volatile const uint64_t *)src;
	for (uint64_t i = 0; i < (n + 7) / 8; i++) d[i] = s[i];
}
static void zero64(uintptr_t dst, uint64_t n)
{
	volatile uint64_t *d = (volatile uint64_t *)dst;
	for (uint64_t i = 0; i < n / 8; i++) d[i] = 0;
}

static int chosen_addr(uintptr_t dtb, const char *prop, uint64_t *out)
{
	uint32_t len;
	const uint8_t *v = fdt_prop(dtb, "/chosen", prop, &len);
	if (!v) return 0;
	if (len == 4) { *out = fdt_be32(v); return 1; }
	if (len == 8) { *out = (uint64_t)fdt_be32(v) << 32 | fdt_be32(v + 4); return 1; }
	return 0;
}

static int is_payload(const volatile char *m)
{
	static const char want[8] = { 'S', 'W', 'E', 'E', 'T', 'X', 'N', 'U' };
	for (int i = 0; i < 8; i++) if (m[i] != want[i]) return 0;
	return 1;
}

int xnu_payload_present(uintptr_t dtb)
{
	uint64_t rd;
	return chosen_addr(dtb, "linux,initrd-start", &rd) && is_payload((const volatile char *)rd);
}

const char *xnu_boot(uintptr_t dtb, const struct fb *fb)
{
	uint64_t rd_start, rd_end;
	if (!chosen_addr(dtb, "linux,initrd-start", &rd_start) ||
	    !chosen_addr(dtb, "linux,initrd-end", &rd_end))
		return "no initrd in /chosen";
	con_kv2("INITRD", "lo=", rd_start, "hi=", rd_end);
	const volatile struct payload *p = (const volatile struct payload *)rd_start;
	if (!is_payload(p->magic)) return "no SWEETXNU payload";
	if (p->version != 1 || (p->adt_off & 7) || (rd_start & 7)) return "bad payload header";

	uint64_t pa_of_va = p->phys_base - p->virt_base;	/* pa = va + this */
	con_kv2("XNU MEM", "base=", p->phys_base, "size=", p->mem_size);
	con_kv2("XNU", "virt=", p->virt_base, "entry=", p->entry_va);
	if (rd_end > p->phys_base && rd_start < p->phys_base + p->mem_size)
		return "ramdisk overlaps xnu memory";

	for (uint32_t i = 0; i < p->nsegs; i++) {
		const volatile struct payload_seg *s = &p->segs[i];
		uintptr_t dst = s->vmaddr + pa_of_va;
		if (dst < p->phys_base || dst + s->vmsize > p->phys_base + p->mem_size)
			return "segment outside xnu memory";
		copy64(dst, rd_start + s->file_off, s->file_size);
		uint64_t done = (s->file_size + 7) & ~7UL;
		if (s->vmsize > done) zero64(dst + done, s->vmsize - done);
	}
	con_kv2("SEGS", "n=", p->nsegs, "end=", p->kernel_end + pa_of_va);

	uintptr_t adt_pa = p->kernel_end + pa_of_va;
	copy64(adt_pa, rd_start + p->adt_off, p->adt_size);
	uintptr_t ba_pa = (adt_pa + p->adt_size + PAGE_16K - 1) & ~(PAGE_16K - 1);
	uintptr_t top = ba_pa + PAGE_16K;
	zero64(ba_pa, PAGE_16K);

	volatile struct boot_args *ba = (volatile struct boot_args *)ba_pa;
	ba->Revision = 2;
	ba->Version = 2;
	ba->virtBase = p->virt_base;
	ba->physBase = p->phys_base;
	ba->memSize = p->mem_size;
	ba->topOfKernelData = top;
	ba->Video.v_baseAddr = fb->base;
	ba->Video.v_display = 1;
	ba->Video.v_rowBytes = fb->stride;
	ba->Video.v_width = fb->width;
	ba->Video.v_height = fb->height;
	ba->Video.v_depth = 32;
	ba->deviceTreeP = adt_pa - pa_of_va;	/* xnu reads it with its MMU on: a VA */
	ba->deviceTreeLength = (uint32_t)p->adt_size;
	for (int i = 0; i < BOOT_LINE_LENGTH; i++) ba->CommandLine[i] = p->cmdline[i];
	ba->memSizeActual = p->mem_size;
	con_kv2("BOOTARGS", "pa=", ba_pa, "top=", top);
	if (fb->cpp != 4) return "framebuffer is not 32 bpp";

	uintptr_t entry_pa = p->entry_va + pa_of_va;
	con_kv2("JUMP", "entry_pa=", entry_pa, "cpu=", XNU_MPIDR);
	pstore_puts(">> handing over to xnu on gold cpu 0x100\n");
	__asm__ volatile("dsb sy\n isb" ::: "memory");

	uint64_t rc = smc_call(PSCI_CPU_ON, XNU_MPIDR, entry_pa, ba_pa);
	if (rc != 0) {
		con_kv("CPU_ON rc", rc);
		return "PSCI CPU_ON failed";
	}
	/* xnu owns the screen and pstore from here: this core goes quiet. */
	smc_call(PSCI_CPU_OFF, 0, 0, 0);
	for (;;) __asm__ volatile("wfe");
}
