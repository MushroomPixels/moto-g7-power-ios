/*
 * GICv2 bring-up test for ocean (qcom,msm-qgic2), the interrupt path XNU will
 * need (see xnu/OCEAN-GICV2.md):
 *   1. this CPU's interface bit (banked GICD_ITARGETSR0)
 *   2. enable PPI 20 (virtual timer, INTID from the ocean DT) + SGI 1 in the
 *      banked GICD_ISENABLER0, priorities, GICC/GICD enables
 *   3. polled: arm the virtual timer, see it pending, acknowledge via GICC_IAR
 *   4. polled: send SGI 1 to self via GICD_SGIR, acknowledge it
 *   5. real IRQ exceptions: unmask IRQ, let the timer fire 10 times through
 *      the vector table (start.S irq_entry -> shim_irq)
 */
#include <stdint.h>
#include "gic.h"

#define GICD		0x0b000000UL
#define GICC		0x0b002000UL
#define D_CTLR		0x000
#define D_ISENABLER	0x100
#define D_ICENABLER	0x180
#define D_ISPENDR	0x200
#define D_IPRIORITYR	0x400
#define D_ITARGETSR	0x800
#define D_SGIR		0xf00
#define C_CTLR		0x00
#define C_PMR		0x04
#define C_BPR		0x08
#define C_IAR		0x0c
#define C_EOIR		0x10
#define C_HPPIR		0x18

#define VTIMER		20
#define SGI_TEST	1
#define TIMER_HZ	19200000UL

static inline uint32_t r32(uintptr_t a) { return *(volatile uint32_t *)a; }
static inline void w32(uintptr_t a, uint32_t v) { *(volatile uint32_t *)a = v; }
static inline void w8(uintptr_t a, uint8_t v) { *(volatile uint8_t *)a = v; }
static inline uint64_t now(void) { uint64_t v; __asm__ volatile("isb\n mrs %0, cntpct_el0" : "=r"(v)); return v; }
static void spin_us(uint64_t us) { uint64_t e = now() + us * 19; while (now() < e) ; }

static void vtimer_arm(uint32_t ticks)
{
	__asm__ volatile("msr cntv_tval_el0, %0\n msr cntv_ctl_el0, %1\n isb"
			 :: "r"((uint64_t)ticks), "r"((uint64_t)1) : "memory");
}
static void vtimer_off(void)
{
	__asm__ volatile("msr cntv_ctl_el0, %0\n isb" :: "r"((uint64_t)2) : "memory");	/* IMASK */
}

static volatile uint32_t irq_count, irq_last, irq_other;

void shim_irq(void)
{
	uint32_t iar = r32(GICC + C_IAR);
	uint32_t id = iar & 0x3ff;
	if (id >= 1022) return;			/* spurious */
	irq_last = iar;
	if (id == VTIMER) {
		if (++irq_count < 10) vtimer_arm(TIMER_HZ / 1000);	/* again in 1 ms */
		else vtimer_off();
	} else {
		irq_other++;
	}
	w32(GICC + C_EOIR, iar);
}

void gic_test(struct gic_result *r)
{
	r->ctlr_d = r32(GICD + D_CTLR);
	r->ctlr_c = r32(GICC + C_CTLR);
	r->cpu_if = r32(GICD + D_ITARGETSR) & 0xff;		/* banked: SGI 0-3 targets = us */

	/* 2. configure, banked per CPU */
	w8(GICD + D_IPRIORITYR + VTIMER, 0xa0);
	w8(GICD + D_IPRIORITYR + SGI_TEST, 0xa0);
	w32(GICD + D_ISENABLER, (1u << VTIMER) | (1u << SGI_TEST));
	w32(GICC + C_BPR, 0);
	w32(GICC + C_PMR, 0xff);
	w32(GICC + C_CTLR, r32(GICC + C_CTLR) | 1);
	w32(GICD + D_CTLR, r32(GICD + D_CTLR) | 1);
	r->enabled = r32(GICD + D_ISENABLER);

	/* 3. timer, polled (IRQs still masked in PSTATE) */
	vtimer_arm(TIMER_HZ / 1000);
	spin_us(3000);
	r->pend = r32(GICD + D_ISPENDR);
	r->hppir = r32(GICC + C_HPPIR);
	uint32_t iar = r32(GICC + C_IAR);
	r->iar_timer = iar;
	vtimer_off();
	if ((iar & 0x3ff) < 1022) w32(GICC + C_EOIR, iar);

	/* 4. SGI to self (target list filter 0b10 = "this CPU only") */
	w32(GICD + D_SGIR, (2u << 24) | SGI_TEST);
	spin_us(100);
	iar = r32(GICC + C_IAR);
	r->iar_sgi = iar;
	if ((iar & 0x3ff) < 1022) w32(GICC + C_EOIR, iar);

	/* 5. real IRQs through the vector table */
	irq_count = irq_other = irq_last = 0;
	vtimer_arm(TIMER_HZ / 1000);
	__asm__ volatile("msr daifclr, #2\n isb" ::: "memory");	/* unmask IRQ */
	uint64_t end = now() + TIMER_HZ / 10;				/* 100 ms */
	while (irq_count < 10 && now() < end) ;
	__asm__ volatile("msr daifset, #2\n isb" ::: "memory");
	vtimer_off();
	r->irqs = irq_count;
	r->irq_last = irq_last;
	r->irq_other = irq_other;
}
