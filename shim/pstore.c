/*
 * Linux persistent_ram_buffer: { u32 sig; u32 start; u32 size; u8 data[]; }
 * sig = 0x43474244 ("DBGC") for the console zone. We write linearly, keeping
 * start == size == bytes written; Linux's save_old() then returns
 * data[0..size) as the previous boot's console.
 *
 * Every store is cleaned to RAM right away (dc cvac + dsb): a PS_HOLD reset
 * or a TZ/watchdog reset can come at any moment, and dirty cache lines would
 * be lost. Slow, but the shim prints only a few KB.
 */
#include "pstore.h"

#define SIG	0x43474244u
#define HDR	12u

static uint32_t pos;
static int on;

static inline void clean(uintptr_t a)
{
#ifdef __aarch64__
	__asm__ volatile("dc cvac, %0" :: "r"(a) : "memory");
#else
	(void)a;
#endif
}

static inline void sync(void)
{
#ifdef __aarch64__
	__asm__ volatile("dsb sy" ::: "memory");
#endif
}

static void hdr(uint32_t start, uint32_t size)
{
	volatile uint32_t *h = (volatile uint32_t *)PSTORE_CONSOLE;
	h[1] = start;
	h[2] = size;
	clean(PSTORE_CONSOLE);
}

void pstore_init(void)
{
	volatile uint32_t *h = (volatile uint32_t *)PSTORE_CONSOLE;
	pos = 0;
	h[0] = SIG;
	hdr(0, 0);
	sync();
	on = 1;
}

void pstore_putc(char c)
{
	if (!on || pos >= PSTORE_SIZE - HDR)
		return;
	uintptr_t a = PSTORE_CONSOLE + HDR + pos;
	*(volatile uint8_t *)a = (uint8_t)c;
	clean(a);
	pos++;
	hdr(pos, pos);
	sync();
}

void pstore_puts(const char *s)
{
	while (*s)
		pstore_putc(*s++);
}

void pstore_pause(void) { on = 0; }
