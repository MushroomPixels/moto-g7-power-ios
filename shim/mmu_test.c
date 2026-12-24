/*
 * Host test for shim/mmu.c: build the map from a real DTB and compare every
 * 4 KB page in 1-4 GB with Linux's view of usable RAM (/proc/iomem
 * "System RAM" lines). Explicit NC ranges must come out NC.
 *
 *   cc -Ishim shim/mmu_test.c shim/mmu.c shim/fdt.c -o mmu_test
 *   ./mmu_test device-info/ocean.dtb device-info/iomem.txt
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mmu.h"

static uint64_t sysram[16][2];
static int nsys;

static int is_sysram(uint64_t a)
{
	for (int i = 0; i < nsys; i++)
		if (a >= sysram[i][0] && a <= sysram[i][1]) return 1;
	return 0;
}

int main(int argc, char **argv)
{
	if (argc < 3) { fprintf(stderr, "usage: %s DTB IOMEM\n", argv[0]); return 2; }
	FILE *f = fopen(argv[1], "rb");
	fseek(f, 0, SEEK_END); long n = ftell(f); rewind(f);
	uint8_t *dtb = malloc(n);
	if (fread(dtb, 1, n, f) != (size_t)n) return 1;
	fclose(f);

	char line[256];
	f = fopen(argv[2], "r");
	while (fgets(line, sizeof line, f))
		if (line[0] != ' ' && strstr(line, "System RAM") && nsys < 16) {
			unsigned long long b, e;
			if (sscanf(line, "%llx-%llx", &b, &e) == 2) {
				sysram[nsys][0] = b; sysram[nsys][1] = e; nsys++;
			}
		}
	fclose(f);

	const uint64_t nc[2][2] = {
		{ 0x90001000, 0x13ff000 },	/* framebuffer (cont_splash_mem) */
		{ 0xef000000, 0xbf800 },	/* ramoops / pstore */
	};
	struct mmu_stats st;
	int rc = mmu_build((uintptr_t)dtb, nc, 2, &st);
	printf("build rc=%d ram=%d holes=%d nc=%d blocks wb=%d nc=%d none=%d l3=%d\n",
	       rc, st.ram, st.holes, st.nc, st.blk_wb, st.blk_nc, st.blk_none, st.l3);
	if (rc) return 1;

	long bad = 0, wb = 0, ncn = 0, none = 0;
	for (uint64_t a = 1ULL << 30; a < 4ULL << 30; a += 4096) {
		int want;
		if ((a >= nc[0][0] && a < nc[0][0] + nc[0][1]) ||
		    (a >= nc[1][0] && a < nc[1][0] + nc[1][1]))
			want = MAP_NC;
		else
			want = is_sysram(a) ? MAP_WB : MAP_NONE;
		int got = mmu_lookup(a);
		if (got == MAP_WB) wb++; else if (got == MAP_NC) ncn++; else none++;
		if (got != want) {
			if (bad < 10)
				printf("MISMATCH %#llx want %d got %d\n", (unsigned long long)a, want, got);
			bad++;
		}
	}
	printf("pages: wb=%ld nc=%ld unmapped=%ld (%.1f MB unmapped) mismatches=%ld\n",
	       wb, ncn, none, none * 4096.0 / (1 << 20), bad);
	printf("device 0-1GB: %d\n", mmu_lookup(0x0b000000));
	return bad != 0;
}
