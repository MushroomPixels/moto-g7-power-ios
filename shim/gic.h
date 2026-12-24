#pragma once
#include <stdint.h>

struct gic_result {
	uint32_t ctlr_d, ctlr_c, cpu_if, enabled;
	uint32_t pend, hppir, iar_timer, iar_sgi;
	uint32_t irqs, irq_last, irq_other;
};

void gic_test(struct gic_result *r);
void shim_irq(void);
