/*
 * Moto G7 Power (ocean) 16 KB translation-granule probe.
 *
 * Loaded by the Motorola bootloader with `fastboot boot` (RAM only).
 * Reads ID_AA64MMFR0_EL1.TGran16 (bits [23:20]; 0 = not supported) on the
 * boot CPU and answers twice:
 *
 *   screen  : solid WHITE            -> 16 KB pages supported
 *             white/black STRIPES    -> not supported (use a 4 KB-page kernel)
 *   power   : after ~15 s, supported -> PSCI SYSTEM_OFF  (phone powers off)
 *                          otherwise -> PSCI SYSTEM_RESET (phone reboots)
 *   if the PSCI call returns, the screen switches to FINE stripes
 *
 * Result 2026-12-24 (v1 of this probe): coarse stripes, no reboot -> no
 * 16 KB granule; reset path unverified (v1 trusted CNTFRQ_EL0).
 * Result v2 (fixed 19.2 MHz wait): fine stripes -> PSCI SYSTEM_RESET returns;
 * the firmware won't reset for us. v3 adds a PS_HOLD drop 5 s later.
 * Result v3: phone rebooted into Android -> PS_HOLD drop = hard reset.
 *
 * A crash or hang never powers the phone off, so "powered off" is the only
 * unambiguous "supported" answer. The screen pattern also confirms the
 * bootloader's splash framebuffer address for the later shim.
 *
 * Position independent, MMU and caches untouched (bootloader leaves them off).
 */

#define FB_BASE		0x90001000	/* cont_splash_mem from the live DT */
#define FB_BYTES	0x00500000	/* 5 MB: covers 720x1520 at up to 32 bpp */
#define STRIPE		0x00010000	/* 64 KB stripes, readable at any pixel format */

#define PSHOLD_BASE	0x004ab000	/* restart@4ab000 "pshold-base" */

#define PSCI_SYSTEM_OFF		0x84000008
#define PSCI_SYSTEM_RESET	0x84000009

	.text
	.globl	_head
_head:					/* arm64 Image header (Documentation/arm64/booting) */
	b	_start			/* code0 */
	.long	0			/* code1 */
	.quad	0x80000			/* text_offset */
	.quad	_end - _head		/* image_size */
	.quad	0xa			/* flags: little-endian, 4K, anywhere */
	.quad	0, 0, 0			/* res2-res4 */
	.ascii	"ARM\x64"		/* magic */
	.long	0			/* res5 */

_start:
	msr	daifset, #0xf		/* no interrupts */

	mrs	x19, id_aa64mmfr0_el1
	ubfx	x19, x19, #20, #4	/* x19 = TGran16 */

	/* paint the framebuffer */
	ldr	x0, =FB_BASE
	ldr	x1, =FB_BYTES
	add	x1, x0, x1		/* x1 = end */
	mov	x2, #-1			/* white */
1:	cbnz	x19, 2f			/* supported: always white */
	tst	x0, #STRIPE		/* unsupported: alternate every 64 KB */
	csinv	x2, xzr, xzr, ne	/* x2 = 0 if bit set, else ~0 */
2:	stp	x2, x2, [x0], #16
	cmp	x0, x1
	b.lo	1b
	dsb	sy

	/* wait ~15 s on the architected timer. 19.2 MHz is hardcoded: the ocean
	 * DT carries clock-frequency, so firmware may leave CNTFRQ_EL0 unset. */
	ldr	x3, =(19200000 * 15)
	mrs	x4, cntpct_el0
	add	x3, x3, x4
3:	isb
	mrs	x4, cntpct_el0
	cmp	x4, x3
	b.lo	3b

	/* answer through PSCI (method = "smc" in the ocean DT) */
	ldr	w0, =PSCI_SYSTEM_RESET
	ldr	w1, =PSCI_SYSTEM_OFF
	cmp	x19, #0
	csel	w0, w1, w0, ne
	mov	x1, xzr
	mov	x2, xzr
	mov	x3, xzr
	smc	#0

	/* PSCI returned (it must not): paint fine 4 KB stripes so the screen
	 * shows "PSCI call came back" instead of a frozen pattern. */
	ldr	x5, =FB_BASE
	ldr	x1, =FB_BYTES
	add	x1, x5, x1
5:	tst	x5, #0x1000
	csetm	x2, eq
	stp	x2, x2, [x5], #16
	cmp	x5, x1
	b.lo	5b
	dsb	sy

	/* v3: fall back to the Qualcomm way. Wait ~5 s so the fine stripes can be
	 * seen, then drop PS_HOLD (MPM2, `qcom,pshold` in the ocean DT). The PMIC
	 * then powers off or hard-resets, depending on how its PON is configured. */
	ldr	x3, =(19200000 * 5)
	mrs	x4, cntpct_el0
	add	x3, x3, x4
6:	isb
	mrs	x4, cntpct_el0
	cmp	x4, x3
	b.lo	6b
	ldr	x5, =PSHOLD_BASE
	str	wzr, [x5]
	dsb	sy
4:	wfe
	b	4b

	.ltorg
	.balign	4096
_end:
