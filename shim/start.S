/*
 * ocean shim entry. The Motorola bootloader (LK) jumps here at EL1 with the
 * MMU and D-cache off and x0 = physical address of the DTB.
 *
 * Everything is PC-relative: the image runs wherever LK put it.
 */
	.section .text.head, "ax"
	.globl	_head
_head:
	b	_start			/* code0 */
	.long	0			/* code1 */
	.quad	0x80000			/* text_offset */
	.quad	_end - _head		/* image_size (includes .bss + stacks) */
	.quad	0xa			/* flags: LE, 4K pages, place anywhere */
	.quad	0, 0, 0
	.ascii	"ARM\x64"
	.long	0

	.text
_start:
	msr	daifset, #0xf
	mov	x19, x0			/* keep DTB pointer */

	adr	x1, _stack_top
	mov	sp, x1

	adr	x1, vectors
	msr	vbar_el1, x1
	isb

	/* zero .bss (MMU off: Device memory, so aligned 8-byte stores only) */
	adr	x1, _bss_start
	adr	x2, _bss_end
1:	cmp	x1, x2
	b.hs	2f
	str	xzr, [x1], #8
	b	1b
2:
	mov	x0, x19
	bl	shim_main
3:	wfe
	b	3b

/*
 * Secondary-core probe, started with PSCI CPU_ON. x0 = mailbox (physical).
 * Records MIDR, MPIDR and ID_AA64MMFR0, then a magic word, then turns
 * itself off. No stack, no C: the core runs with MMU and caches off.
 */
	.globl	sec_probe_entry
sec_probe_entry:
	mrs	x1, midr_el1
	mrs	x2, mpidr_el1
	mrs	x3, id_aa64mmfr0_el1
	stp	x1, x2, [x0]
	str	x3, [x0, #16]
	dsb	sy
	ldr	x1, =0x5ec0de5ec0de
	str	x1, [x0, #24]
	dsb	sy
	ldr	w0, =0x84000002		/* PSCI CPU_OFF */
	smc	#0
4:	wfe
	b	4b

	.globl	smc_call
smc_call:				/* x0 = fn, x1..x3 = args -> x0 */
	smc	#0
	ret

/* Exception vectors: report and stop, so a fault shows on screen. */
	.macro	vent, kind
	.balign	0x80
	mov	x0, #\kind
	mrs	x1, esr_el1
	mrs	x2, far_el1
	mrs	x3, elr_el1
	b	shim_exception
	.endm

	.balign	0x800
vectors:
	vent	0
	vent	1
	vent	2
	vent	3
	vent	4
	.balign	0x80		/* 5: current EL, SPx, IRQ -> handled, returns */
	b	irq_entry
	vent	6
	vent	7
	vent	8
	vent	9
	vent	10
	vent	11
	vent	12
	vent	13
	vent	14
	vent	15

/* IRQ from the shim itself (EL1, SP_EL1): save caller-saved regs, call
 * shim_irq() in C, restore, return. */
irq_entry:
	sub	sp, sp, #(22 * 8)
	stp	x0, x1, [sp, #0]
	stp	x2, x3, [sp, #16]
	stp	x4, x5, [sp, #32]
	stp	x6, x7, [sp, #48]
	stp	x8, x9, [sp, #64]
	stp	x10, x11, [sp, #80]
	stp	x12, x13, [sp, #96]
	stp	x14, x15, [sp, #112]
	stp	x16, x17, [sp, #128]
	stp	x18, x29, [sp, #144]
	mrs	x0, elr_el1
	mrs	x1, spsr_el1
	stp	x30, x0, [sp, #160]
	str	x1, [sp, #176]
	bl	shim_irq
	ldr	x1, [sp, #176]
	ldp	x30, x0, [sp, #160]
	msr	spsr_el1, x1
	msr	elr_el1, x0
	ldp	x18, x29, [sp, #144]
	ldp	x16, x17, [sp, #128]
	ldp	x14, x15, [sp, #112]
	ldp	x12, x13, [sp, #96]
	ldp	x10, x11, [sp, #80]
	ldp	x8, x9, [sp, #64]
	ldp	x6, x7, [sp, #48]
	ldp	x4, x5, [sp, #32]
	ldp	x2, x3, [sp, #16]
	ldp	x0, x1, [sp, #0]
	add	sp, sp, #(22 * 8)
	eret

	.ltorg
