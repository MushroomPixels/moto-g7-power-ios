/*
 * Framebuffer text console: 8x16 glyphs drawn at 2x (16x32 px cells),
 * white on black. Only black and white are used, so the console is correct
 * whatever the pixel component order is; only bytes-per-pixel matters.
 */
#include "console.h"
#include "font.h"
#include "pstore.h"

#define SCALE	2
#define CW	(8 * SCALE)
#define CH	(16 * SCALE)

static struct fb F;
static uint32_t cols, rows, cx, cy;

static inline void put_px(uintptr_t p, uint32_t on)
{
	uint32_t v = on ? 0xffffffffu : 0;
	switch (F.cpp) {
	case 4: *(volatile uint32_t *)p = v; break;
	case 2: *(volatile uint16_t *)p = (uint16_t)v; break;
	default:
		((volatile uint8_t *)p)[0] = (uint8_t)v;
		((volatile uint8_t *)p)[1] = (uint8_t)v;
		((volatile uint8_t *)p)[2] = (uint8_t)v;
	}
}

void con_init(const struct fb *fb)
{
	F = *fb;
	cols = F.width / CW;
	rows = F.height / CH;
	cx = cy = 0;
}

void con_clear(void)
{
	for (uint32_t y = 0; y < F.height; y++) {
		uintptr_t row = F.base + (uintptr_t)y * F.stride;
		if (F.cpp == 4) {
			for (uint32_t x = 0; x < F.width; x++)
				((volatile uint32_t *)row)[x] = 0;
		} else {
			for (uint32_t x = 0; x < F.width; x++)
				put_px(row + x * F.cpp, 0);
		}
	}
	cx = cy = 0;
}

void con_goto(uint32_t row) { cx = 0; cy = row < rows ? row : 0; }
uint32_t con_row(void) { return cy; }

static void glyph(uint32_t col, uint32_t row, char c)
{
	const unsigned char *g = font8x16[(c < 0x20 || c > 0x7e) ? 0 : c - 0x20];
	for (uint32_t gy = 0; gy < 16; gy++) {
		for (uint32_t sy = 0; sy < SCALE; sy++) {
			uint32_t y = row * CH + gy * SCALE + sy;
			uintptr_t p = F.base + (uintptr_t)y * F.stride + (uintptr_t)col * CW * F.cpp;
			for (uint32_t gx = 0; gx < 8; gx++) {
				uint32_t on = (g[gy] >> (7 - gx)) & 1;
				for (uint32_t sx = 0; sx < SCALE; sx++, p += F.cpp)
					put_px(p, on);
			}
		}
	}
}

static void newline(void)
{
	/* finish the line with blanks, so rewriting a row erases old text */
	while (cx < cols)
		glyph(cx++, cy, ' ');
	cx = 0;
	if (++cy >= rows)
		cy = 0;		/* wrap to the top instead of scrolling */
}

static void putc_(char c)
{
	pstore_putc(c);		/* no-op until pstore_init() */
	if (c == '\n') { newline(); return; }
	if (cx >= cols) newline();
	glyph(cx++, cy, c);
}

void con_puts(const char *s) { while (*s) putc_(*s++); }

void con_hex(uint64_t v, int digits)
{
	con_puts("0x");
	for (int i = digits - 1; i >= 0; i--)
		putc_("0123456789abcdef"[(v >> (i * 4)) & 0xf]);
}

void con_dec(uint64_t v)
{
	char b[21]; int n = 0;
	do { b[n++] = '0' + v % 10; v /= 10; } while (v);
	while (n) putc_(b[--n]);
}

static void label(const char *l)
{
	int n = 0;
	for (; l[n]; n++) putc_(l[n]);
	for (; n < 8; n++) putc_(' ');
	putc_(' ');
}

/* shortest hex that holds v: keeps 64-bit values on one 45-column line */
static int hexdigits(uint64_t v)
{
	int d = 1;
	while (d < 16 && (v >> (d * 4))) d++;
	return d;
}

void con_kv(const char *l, uint64_t v)
{
	label(l); con_hex(v, hexdigits(v)); putc_('\n');
}

void con_kv2(const char *l, const char *k1, uint64_t v1, const char *k2, uint64_t v2)
{
	label(l);
	con_puts(k1); con_hex(v1, hexdigits(v1)); putc_(' ');
	con_puts(k2); con_hex(v2, hexdigits(v2)); putc_('\n');
}

void con_line(const char *l, const char *text)
{
	label(l); con_puts(text); putc_('\n');
}
