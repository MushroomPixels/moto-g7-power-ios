/*
 * Host check of om_slab.h (small resources sub-allocated from 1 MB slabs):
 * a random CoreAnimation-like workload of 8-64 KB resources made and freed,
 * with re-opens and memory-pressure trims, against a model of the kernel's
 * handles. Checks: no two live ranges overlap, ranges stay inside their slab
 * and 4 KB aligned, a slab handle is freed exactly once and only when empty,
 * stale slabs are never freed through the new open, and the handle count for
 * boot 125's census (251 allocations of about 100 KB, most of them <= 64 KB)
 * drops from one per resource to a few slabs.
 *   cc -O1 -Wall -Wextra -Werror -I tools/oceanmetal tools/oceanmetal/slab-host.c && ./a.out
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "om_slab.h"

static int g_fail;
#define CHECK(c, ...) do { if (!(c)) { printf("slab-host: FAIL: " __VA_ARGS__); printf("\n"); g_fail = 1; } } while (0)

#define NRES 4096
static struct { int live; uint32_t idx, gen; uint64_t off, bytes; } r[NRES];
static int kh_live[100000];     /* the mock kernel's handles */
static uint32_t next_h = 1, nkh;
static struct om_slabpool pool;
static uint32_t gen = 1;

static uint32_t
k_alloc(void)
{
	uint32_t h = next_h++;
	kh_live[h] = 1;
	nkh++;
	return h;
}

static void
k_free(uint32_t h)
{
	CHECK(h < 100000 && kh_live[h] == 1, "free of handle %u not live", h);
	if (h < 100000 && kh_live[h]) {
		kh_live[h] = 0;
		nkh--;
	}
}

static int
take(int i, uint64_t bytes)
{
	uint32_t idx;
	uint64_t off;
	if (!om_slab_take(&pool, bytes, gen, &idx, &off)) {
		uint32_t h = k_alloc();
		if (om_slab_add(&pool, h, (uint64_t)h << 20, NULL, gen) < 0) {
			k_free(h);
			return 0;
		}
		if (!om_slab_take(&pool, bytes, gen, &idx, &off)) {
			CHECK(0, "a fresh slab had no room for %llu bytes", (unsigned long long)bytes);
			return 0;
		}
	}
	CHECK(off % OM_SLAB_UNIT == 0 && off + bytes <= OM_SLAB_SIZE, "range %llu+%llu", (unsigned long long)off,
	    (unsigned long long)bytes);
	CHECK(pool.s[idx].gen == gen, "range in a stale slab");
	r[i].live = 1;
	r[i].idx = idx;
	r[i].gen = gen;
	r[i].off = off;
	r[i].bytes = bytes;
	return 1;
}

static void
put(int i)
{
	int stale = 0;
	uint32_t h = om_slab_put(&pool, r[i].idx, r[i].off, r[i].bytes, gen, &stale);
	if (h && !stale) {
		k_free(h);
	}
	CHECK(!(h && stale && r[i].gen == gen), "a current slab reported stale");
	r[i].live = 0;
}

static void
check_overlaps(void)
{
	static uint8_t map[OM_SLAB_MAX][OM_SLAB_UNITS];
	memset(map, 0, sizeof(map));
	for (int i = 0; i < NRES; i++) {
		if (!r[i].live || r[i].gen != gen) {
			continue;
		}
		for (uint32_t u = (uint32_t)(r[i].off / OM_SLAB_UNIT); u < (r[i].off + r[i].bytes + OM_SLAB_UNIT - 1) / OM_SLAB_UNIT; u++) {
			CHECK(!map[r[i].idx][u], "overlap in slab %u unit %u", r[i].idx, u);
			map[r[i].idx][u] = 1;
		}
	}
	for (uint32_t s = 0; s < OM_SLAB_MAX; s++) {
		if (pool.s[s].h == 0 || pool.s[s].gen != gen) {
			continue;
		}
		for (uint32_t u = 0; u < OM_SLAB_UNITS; u++) {
			CHECK(map[s][u] == om_slab_bit(&pool.s[s], u), "bitmap of slab %u unit %u", s, u);
		}
	}
}

int
main(void)
{
	srand(125);
	uint64_t peak_slabs = 0, live_peak = 0;
	for (int step = 0; step < 400000; step++) {
		int i = rand() % NRES;
		if (r[i].live) {
			put(i);
		} else if (rand() % 3 != 0 || step < 2000) {
			static const uint64_t sizes[] = { 4096, 8192, 12288, 16384, 32768, 65536, 20000, 50000 };
			(void)take(i, sizes[rand() % 8]);
		}
		if (step % 50000 == 49999) {
			check_overlaps();
		}
		if (step % 97 == 0) {
			uint32_t out[OM_SLAB_MAX];
			uint32_t n = om_slab_trim(&pool, gen, out);
			for (uint32_t k = 0; k < n; k++) {
				k_free(out[k]);
			}
		}
		if (step % 150001 == 150000) {  /* re-open: every kernel handle of the old open is gone */
			memset(kh_live, 0, sizeof(kh_live));
			nkh = 0;
			gen++;
			om_slab_new_gen(&pool, gen);
		}
		uint32_t live = 0;
		for (int k = 0; k < NRES && step % 1000 == 0; k++) {
			live += r[k].live;
		}
		if (live > live_peak) {
			live_peak = live;
		}
		if (pool.nslabs > peak_slabs) {
			peak_slabs = pool.nslabs;
		}
	}
	for (int i = 0; i < NRES; i++) {
		if (r[i].live) {
			put(i);
		}
	}
	CHECK(nkh <= 1, "%u slab handles left after every resource went (the one spare at most)", nkh);
	/* boot 125's shape: 251 small resources at once */
	memset(r, 0, sizeof(r));
	uint32_t h0 = nkh;
	for (int i = 0; i < 251; i++) {
		static const uint64_t sizes[] = { 8192, 16384, 32768, 65536, 12288 };
		CHECK(take(i, sizes[i % 5]), "boot-125 resource %d", i);
	}
	check_overlaps();
	printf("slab-host: random run: peak %llu slabs for up to %llu live resources (%llu takes, %llu puts, %llu slabs made); "
	    "boot 125's 251 small resources: %u handles instead of 251\n", (unsigned long long)peak_slabs,
	    (unsigned long long)live_peak, (unsigned long long)pool.nalloc, (unsigned long long)pool.nfree,
	    (unsigned long long)pool.nslab_made, nkh - h0 + (h0 ? 1 : 0));
	CHECK(nkh - h0 <= 10, "boot-125 workload took %u slabs", nkh - h0);
	CHECK(!om_slab_take(&pool, OM_SLAB_MAXALLOC + 1, gen, &(uint32_t){ 0 }, &(uint64_t){ 0 }), "oversized take");
	printf("slab-host: %s\n", g_fail ? "FAILED" : "ok");
	return g_fail;
}
