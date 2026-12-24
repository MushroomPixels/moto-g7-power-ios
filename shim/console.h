#pragma once
#include <stdint.h>

struct fb {
	uintptr_t base;		/* first pixel */
	uint32_t stride;	/* bytes per row */
	uint32_t cpp;		/* bytes per pixel: 2, 3 or 4 */
	uint32_t width, height;	/* pixels */
};

void con_init(const struct fb *fb);
void con_clear(void);
void con_goto(uint32_t row);
uint32_t con_row(void);
void con_puts(const char *s);
void con_hex(uint64_t v, int digits);
void con_dec(uint64_t v);
/* "LABEL   0x0123..." on one line */
void con_kv(const char *label, uint64_t v);
void con_kv2(const char *label, const char *k1, uint64_t v1, const char *k2, uint64_t v2);
void con_line(const char *label, const char *text);
