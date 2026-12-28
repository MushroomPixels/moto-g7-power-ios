/*
 * Host test of om_calimits.h: the CA limits-word fix acts only at
 * new_metal_context's supportsTileShaders call site, only for this device,
 * and clears only the PVRTC / native-YCbCr bits (0x1, 0x4, 0x8). Bit
 * 0x100000 (half-precision shaders) and every other bit stay: boots 140/141
 * aborted when Apple1 NO also cleared 0x100000 (fixed_frag_lpf_cpf).
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <string.h>
#include "om_calimits.h"

static int fails;

static void
check(int ok, const char *what)
{
	printf("  %s: %s\n", what, ok ? "ok" : "FAIL");
	fails += !ok;
}

int
main(void)
{
	/* the words at 0x188488a5c in QuartzCore 20H392 and the three after them */
	uint32_t code[6] = { 0xb94a3ea8u, 0x7100001fu, 0x52a01009u, 0x1a9f1129u, 0x12087908u, 0x2a090108u };
	static _Alignas(8) uint8_t ctx[0xc00];
	int dev = 0, other = 0;
	uint32_t old;
	/* the limits boot 137 had (Apple1 YES): 0x1 | 0x4 | 0x8 | 0x2800 | 0x100000 | 0x600000 | 0x80000 */
	uint32_t before = 0x1u | 0x4u | 0x8u | 0x2800u | 0x100000u | 0x600000u | 0x80000u;
	void *d = &dev;
	memcpy(ctx + OM_CA_DEVICE_OFF, &d, sizeof(d));
	memcpy(ctx + OM_CA_LIMITS_OFF, &before, 4);
	uint32_t c = om_ca_limits_fix(code, ctx, &dev, &old);
	uint32_t after;
	memcpy(&after, ctx + OM_CA_LIMITS_OFF, 4);
	check(c == 0xdu && old == before && after == (before & ~0xdu), "the call site: 0x1/0x4/0x8 cleared");
	check((after & 0x100000u) && (after & 0x600000u) && (after & 0x2800u), "half precision, 0x600000, 0x2800 kept");
	/* again: nothing left to clear, nothing else changes */
	c = om_ca_limits_fix(code, ctx, &dev, &old);
	memcpy(&before, ctx + OM_CA_LIMITS_OFF, 4);
	check(c == 0 && before == after, "idempotent");
	/* another device: untouched */
	uint32_t w = 0xffffffffu;
	memcpy(ctx + OM_CA_LIMITS_OFF, &w, 4);
	c = om_ca_limits_fix(code, ctx, &other, &old);
	memcpy(&after, ctx + OM_CA_LIMITS_OFF, 4);
	check(c == 0 && after == 0xffffffffu && old == 0, "another device's context: untouched");
	/* any other caller: untouched (one word off) */
	for (int i = 0; i < 3; i++) {
		uint32_t bad[3] = { code[0], code[1], code[2] };
		bad[i] ^= 0x20u;
		c = om_ca_limits_fix(bad, ctx, &dev, &old);
		memcpy(&after, ctx + OM_CA_LIMITS_OFF, 4);
		check(c == 0 && after == 0xffffffffu, i == 0 ? "other code at the return address (word 0)" :
		    i == 1 ? "other code (word 1)" : "other code (word 2)");
	}
	check(om_ca_limits_fix(code, NULL, &dev, &old) == 0, "no context");
	check(om_ca_limits_fix(code, ctx + 4, &dev, &old) == 0, "misaligned context");
	check(om_ca_limits_fix(NULL, ctx, &dev, &old) == 0, "no return address");
	printf("calimits-host: %s\n", fails ? "FAIL" : "ok");
	return fails ? 1 : 0;
}
