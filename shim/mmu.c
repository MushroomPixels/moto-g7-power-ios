#include "mmu.h"
#include "fdt.h"

#define GB	(1ULL << 30)
#define MB2	(1ULL << 21)
#define KB4	(1ULL << 12)

#define MAXR	48
#define L3_POOL	48

struct rng { uint64_t b, e; };

static struct rng ram[8], hole[MAXR], ncr[8];
static int nram, nhole, nnc_;

static uint64_t l1[512] __attribute__((aligned(4096)));
static uint64_t l2[3][512] __attribute__((aligned(4096)));	/* GB 1, 2, 3 */
static uint64_t l3[L3_POOL][512] __attribute__((aligned(4096)));
static int l3_used;

/* MAIR: attr0 Device-nGnRE, attr1 Normal WB RW-alloc, attr2 Normal NC */
#define AF		(1ULL << 10)
#define SH_INNER	(3ULL << 8)
#define XN		(3ULL << 53)	/* UXN | PXN */
#define ATTR(i)		((uint64_t)(i) << 2)

static uint64_t leaf_bits(int t)
{
	switch (t) {
	case MAP_WB:  return ATTR(1) | SH_INNER | AF;
	case MAP_NC:  return ATTR(2) | SH_INNER | AF | XN;
	case MAP_DEV: return ATTR(0) | AF | XN;
	default:      return 0;
	}
}

static int in(const struct rng *r, int n, uint64_t a)
{
	for (int i = 0; i < n; i++)
		if (a >= r[i].b && a < r[i].e) return 1;
	return 0;
}

static int page_type(uint64_t a)
{
	if (in(ncr, nnc_, a)) return MAP_NC;		/* explicit wins (pstore is no-map) */
	if (in(hole, nhole, a)) return MAP_NONE;
	if (in(ram, nram, a)) return MAP_WB;
	return MAP_NONE;
}

/* any range edge strictly inside (b, e)? then the block is mixed */
static int edge_inside(const struct rng *r, int n, uint64_t b, uint64_t e)
{
	for (int i = 0; i < n; i++) {
		if (r[i].b > b && r[i].b < e) return 1;
		if (r[i].e > b && r[i].e < e) return 1;
	}
	return 0;
}

static void add_hole(uint64_t base, uint64_t size, int nomap, void *ctx)
{
	(void)ctx;
	if (!nomap || !size || nhole >= MAXR) return;
	hole[nhole].b = base & ~(KB4 - 1);				/* round outward */
	hole[nhole].e = (base + size + KB4 - 1) & ~(KB4 - 1);
	nhole++;
}

int mmu_build(uintptr_t dtb, const uint64_t (*nc)[2], int nnc, struct mmu_stats *st)
{
	uint32_t len;
	st->err = 0;
	nram = nhole = nnc_ = l3_used = 0;
	st->blk_wb = st->blk_nc = st->blk_none = 0;

	const uint8_t *reg = fdt_prop(dtb, "/memory", "reg", &len);
	for (uint32_t i = 0; reg && i + 16 <= len && nram < 8; i += 16) {
		uint64_t b = (uint64_t)fdt_be32(reg + i) << 32 | fdt_be32(reg + i + 4);
		uint64_t s = (uint64_t)fdt_be32(reg + i + 8) << 32 | fdt_be32(reg + i + 12);
		ram[nram].b = (b + KB4 - 1) & ~(KB4 - 1);		/* round inward */
		ram[nram].e = (b + s) & ~(KB4 - 1);
		nram++;
	}
	if (!nram) { st->err = -1; return -1; }
	fdt_reserved(dtb, add_hole, 0);
	for (int i = 0; i < nnc && nnc_ < 8; i++) {
		ncr[nnc_].b = nc[i][0] & ~(KB4 - 1);
		ncr[nnc_].e = (nc[i][0] + nc[i][1] + KB4 - 1) & ~(KB4 - 1);
		nnc_++;
	}

	for (int i = 0; i < 512; i++) l1[i] = 0;
	l1[0] = 0x0ULL | 1 | leaf_bits(MAP_DEV);		/* 0-1 GB device block */

	for (int g = 1; g <= 3; g++) {
		uint64_t *t2 = l2[g - 1];
		for (int i = 0; i < 512; i++) {
			uint64_t b = (uint64_t)g * GB + (uint64_t)i * MB2, e = b + MB2;
			int mixed = edge_inside(ram, nram, b, e) || edge_inside(hole, nhole, b, e) ||
				    edge_inside(ncr, nnc_, b, e);
			if (!mixed) {
				int t = page_type(b);
				t2[i] = t ? (b | 1 | leaf_bits(t)) : 0;
				if (t == MAP_WB) st->blk_wb++;
				else if (t == MAP_NC) st->blk_nc++;
				else st->blk_none++;
				continue;
			}
			if (l3_used >= L3_POOL) { st->err = -2; return -2; }
			uint64_t *t3 = l3[l3_used++];
			for (int j = 0; j < 512; j++) {
				uint64_t a = b + (uint64_t)j * KB4;
				int t = page_type(a);
				t3[j] = t ? (a | 3 | leaf_bits(t)) : 0;
			}
			t2[i] = (uintptr_t)t3 | 3;
		}
		l1[g] = (uintptr_t)t2 | 3;
	}
	st->ram = nram; st->holes = nhole; st->nc = nnc_; st->l3 = l3_used;
	return 0;
}

static int type_of(uint64_t d)
{
	if (!(d & 1)) return MAP_NONE;
	switch ((d >> 2) & 7) {
	case 0: return MAP_DEV;
	case 1: return MAP_WB;
	case 2: return MAP_NC;
	}
	return -1;
}

int mmu_lookup(uint64_t a)
{
	uint64_t d = l1[(a >> 30) & 511];
	if ((d & 3) != 3) return type_of(d);
	d = ((uint64_t *)(uintptr_t)(d & 0xfffffffff000ULL))[(a >> 21) & 511];
	if ((d & 3) != 3) return type_of(d);
	d = ((uint64_t *)(uintptr_t)(d & 0xfffffffff000ULL))[(a >> 12) & 511];
	return (d & 3) == 3 ? type_of(d) : MAP_NONE;
}

#ifdef __aarch64__
#define wsr(r, v) __asm__ volatile("msr " #r ", %0" :: "r"((uint64_t)(v)))
void mmu_on(void)
{
	uint64_t s;
	__asm__ volatile("dsb sy" ::: "memory");
	wsr(mair_el1, 0x04ULL | 0xffULL << 8 | 0x44ULL << 16);
	/* T0SZ=25 (39-bit), IRGN0/ORGN0=WBWA, SH0=inner, TG0=4K, EPD1, IPS=32-bit */
	wsr(tcr_el1, 25ULL | 1ULL << 8 | 1ULL << 10 | 3ULL << 12 | 1ULL << 23);
	wsr(ttbr0_el1, (uintptr_t)l1);
	__asm__ volatile("isb\n tlbi vmalle1\n dsb sy\n ic iallu\n dsb sy\n isb" ::: "memory");
	__asm__ volatile("mrs %0, sctlr_el1" : "=r"(s));
	s |= 1ULL << 0 | 1ULL << 2 | 1ULL << 12;	/* M, C, I */
	s &= ~(1ULL << 1);				/* no alignment faults */
	wsr(sctlr_el1, s);
	__asm__ volatile("isb" ::: "memory");
}
#else
void mmu_on(void) {}
#endif
