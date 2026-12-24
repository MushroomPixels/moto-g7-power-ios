/*
 * Host test for the shim's console and FDT code: parse a real DTB and render
 * the console into a 720x1520 buffer at 3 and 4 bytes per pixel, saved as PGM.
 *
 *   shim/host_test.sh   (builds and runs this)
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "console.h"
#include "fdt.h"

static uint8_t *load(const char *path, long *n)
{
	FILE *f = fopen(path, "rb");
	if (!f) { perror(path); exit(1); }
	fseek(f, 0, SEEK_END); *n = ftell(f); rewind(f);
	uint8_t *b = malloc(*n);
	if (fread(b, 1, *n, f) != (size_t)*n) exit(1);
	fclose(f);
	return b;
}

static void render(uintptr_t dtb, uint32_t cpp, uint32_t stride, const char *out)
{
	uint8_t *buf = calloc(stride, 1520);
	struct fb fb = { (uintptr_t)buf, stride, cpp, 720, 1520 };
	con_init(&fb);
	memset(buf, 0x80, (size_t)stride * 1520);	/* grey: proves con_clear works */
	con_clear();
	con_line("SHIM", "ocean milestone 2 (host test)");
	con_kv2("FB", "stride=", stride, "cpp=", cpp);
	uint32_t len;
	const char *model = fdt_prop(dtb, "/", "model", &len);
	con_line("MODEL", model ? model : "?");
	const uint8_t *reg = fdt_prop(dtb, "/memory", "reg", &len);
	for (uint32_t i = 0; reg && i + 16 <= len; i += 16)
		con_kv2("MEM", "base=", (uint64_t)fdt_be32(reg + i) << 32 | fdt_be32(reg + i + 4),
			"size=", (uint64_t)fdt_be32(reg + i + 8) << 32 | fdt_be32(reg + i + 12));
	const char *args = fdt_prop(dtb, "/chosen", "bootargs", &len);
	con_kv("BOOTARGS", args ? len : 0);
	con_kv("PSHOLD?", fdt_prop(dtb, "/soc/restart", "reg", &len) ? len : 0);
	con_puts("123456789012345678901234567890123456789012345678901234567890\n");
	con_puts("DONE     reset via PS_HOLD in 120 s\n");

	FILE *f = fopen(out, "wb");
	fprintf(f, "P5\n720 1520\n255\n");
	for (int y = 0; y < 1520; y++)
		for (int x = 0; x < 720; x++)
			fputc(buf[(size_t)y * stride + (size_t)x * cpp], f);
	fclose(f);
	printf("%s: model=%s mem_reg_len=%u bootargs=%s\n", out, model ? model : "(none)",
	       reg ? 1 : 0, args ? "yes" : "no");
	free(buf);
}

int main(int argc, char **argv)
{
	long n;
	uint8_t *dtb = load(argv[1], &n);
	if (!fdt_ok((uintptr_t)dtb)) { puts("bad dtb"); return 1; }
	printf("dtb size %u (file %ld)\n", fdt_size((uintptr_t)dtb), n);
	render((uintptr_t)dtb, 4, 2944, argc > 2 ? argv[2] : "con4.pgm");
	render((uintptr_t)dtb, 3, 2160, argc > 3 ? argv[3] : "con3.pgm");
	return 0;
}
