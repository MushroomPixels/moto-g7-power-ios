/*
 * ocean shim, milestone 3: read the eMMC from our own code.
 *
 *  1. find the framebuffer the bootloader left scanning out (MDP SSPP regs)
 *  2. one-line summaries of the milestone 2 facts (CPU, DTB, PSCI, GICv2)
 *  3. MMU + caches on, map built from the DTB: no-map carve-outs unmapped
 *  4. eMMC: controller state, CMD13, then PIO reads of the GPT, the
 *     partition table entries, and the first sector of boot_b / sbl1_a
 *  5. count down, then reset by dropping PS_HOLD
 *
 * Each step prints its name first, so a hang or fault shows where it stopped.
 */
#include <stdint.h>
#include "console.h"
#include "fdt.h"
#include "emmc.h"
#include "pstore.h"
#include "mmu.h"
#include "gic.h"
#include "xnu_boot.h"

/* ---- ocean constants (device-info/ocean.dts) ---- */
#define MDSS_BASE	0x01a00000UL
#define FB_FALLBACK	0x90001000UL	/* cont_splash_mem */
#define PANEL_W		720
#define PANEL_H		1520
#define GICD_BASE	0x0b000000UL
#define GICC_BASE	0x0b002000UL
#define PSHOLD		0x004ab000UL
#define TIMER_HZ	19200000UL	/* DT clock-frequency; CNTFRQ may be unset */
#define GOLD_MPIDR	0x100		/* cpu4 */

#define PSCI_VERSION		0x84000000
#define PSCI_CPU_OFF		0x84000002
#define PSCI_CPU_ON		0xc4000003
#define PSCI_AFFINITY_INFO	0xc4000004
#define PSCI_MIGRATE_INFO_TYPE	0x84000006
#define PSCI_SYSTEM_OFF		0x84000008
#define PSCI_SYSTEM_RESET	0x84000009
#define PSCI_FEATURES		0x8400000a
#define SMCCC_VERSION		0x80000000

extern uint64_t smc_call(uint64_t fn, uint64_t a1, uint64_t a2, uint64_t a3);
extern char sec_probe_entry[];
extern char _head[], _end[];

static inline uint32_t rd32(uintptr_t a) { return *(volatile uint32_t *)a; }
static inline void wr32(uintptr_t a, uint32_t v) { *(volatile uint32_t *)a = v; }
#define rsr(r) ({ uint64_t _v; __asm__ volatile("mrs %0, " #r : "=r"(_v)); _v; })
#define wsr(r, v) __asm__ volatile("msr " #r ", %0" :: "r"((uint64_t)(v)))
#define isb() __asm__ volatile("isb" ::: "memory")
#define dsb() __asm__ volatile("dsb sy" ::: "memory")

/* the compiler may emit these even with -ffreestanding */
void *memset(void *d, int c, unsigned long n)
{
	volatile unsigned char *p = d;
	while (n--) *p++ = (unsigned char)c;
	return d;
}
void *memcpy(void *d, const void *s, unsigned long n)
{
	volatile unsigned char *a = d; const volatile unsigned char *b = s;
	while (n--) *a++ = *b++;
	return d;
}

static uint64_t now(void) { isb(); return rsr(cntpct_el0); }
static void delay_ms(uint64_t ms)
{
	uint64_t end = now() + ms * (TIMER_HZ / 1000);
	while (now() < end) ;
}

static const char *stage;
/* step marker: on screen only in a fault report, always in pstore */
#define STAGE(name) do { stage = (name); pstore_puts(">> " name "\n"); } while (0)	/* set at runtime: a static pointer initializer would need a relocation */

static void __attribute__((noreturn)) pshold_reset(void)
{
	dsb();
	wr32(PSHOLD, 0);
	dsb();
	for (;;) __asm__ volatile("wfe");
}

/* called from the vector table in start.S */
void __attribute__((noreturn)) shim_exception(uint64_t kind, uint64_t esr, uint64_t far, uint64_t elr)
{
	con_puts("\n");
	con_line("!! FAULT", stage);
	con_kv2("VECTOR", "n=", kind, "ec=", esr >> 26);
	con_kv("ESR", esr);
	con_kv("FAR", far);
	con_kv("ELR", elr);
	con_line("", "reset in 120 s");
	delay_ms(120000);
	pshold_reset();
}

/* ---- 1. framebuffer ---- */


static int find_fb(struct fb *fb, uint32_t *pipe_off, uint32_t *fmt)
{
	/* SSPP offsets from qcom,mdss-pipe-{vig,rgb,dma}-off, relative to MDSS */
	static const uint32_t offs[] = { 0x05000, 0x15000, 0x17000, 0x25000 };
	for (unsigned i = 0; i < sizeof offs / sizeof offs[0]; i++) {
		uintptr_t b = MDSS_BASE + offs[i];
		uint32_t size = rd32(b + 0x00);		/* SRC_SIZE: h<<16 | w */
		uint32_t addr = rd32(b + 0x14);		/* SRC0_ADDR */
		uint32_t ystr = rd32(b + 0x24) & 0xffff; /* SRC_YSTRIDE0 */
		uint32_t f = rd32(b + 0x30);		/* SRC_FORMAT */
		uint32_t w = size & 0xffff, h = size >> 16;
		if (!addr || !w || !h || !ystr)
			continue;
		fb->base = addr;
		fb->stride = ystr;
		fb->cpp = ((f >> 9) & 3) + 1;
		fb->width = w > PANEL_W ? PANEL_W : w;
		fb->height = h > PANEL_H ? PANEL_H : h;
		*pipe_off = offs[i];
		*fmt = f;
		return 1;
	}
	fb->base = FB_FALLBACK;
	fb->stride = PANEL_W * 3;
	fb->cpp = 3;
	fb->width = PANEL_W;
	fb->height = PANEL_H;
	*pipe_off = 0;
	*fmt = 0;
	return 0;
}

/* Switch the pipe LK scans out from RGB888 to XRGB8888 in place (same buffer,
 * same component order, X byte added): the XNU framebuffer console and iOS
 * want 32 bpp. Values follow the MDP5 SSPP format encoding (Linux msm
 * mdp_format.c: XRGB8888 = elements 1,0,2,3, cpp 4, 4 components, tight). */
#define MDP_CTL0	(MDSS_BASE + 0x2000)	/* qcom,mdss-ctl-off <0x2000 0x2200 0x2400> */
#define CTL_FLUSH	0x18
static int mdp_to_xrgb(struct fb *fb, uint32_t pipe_off)
{
	if (!pipe_off || fb->cpp == 4) return 0;
	uintptr_t b = MDSS_BASE + pipe_off;
	uint32_t stride = fb->width * 4;
	if ((uint64_t)stride * fb->height > 0x13ff000) return -1;	/* splash region size */
	wr32(b + 0x24, (rd32(b + 0x24) & 0xffff0000u) | stride);	/* SRC_YSTRIDE0 */
	wr32(b + 0x30, 0x000236ffu);	/* A/R/G/B 8 bpc, cpp 4, 4 components, tight */
	wr32(b + 0x34, 0x03020001u);	/* unpack: C1 C0 C2 C3 (as RGB888's 0x20001 + X) */
	/* flush bit for this pipe: VIG0 0, RGB0 3, RGB1 4, DMA0 11 */
	uint32_t bit = pipe_off == 0x05000 ? 0 : pipe_off == 0x15000 ? 3 : pipe_off == 0x17000 ? 4 : 11;
	for (int c = 0; c < 3; c++)
		wr32(MDP_CTL0 + 0x200 * c + CTL_FLUSH, 1u << bit);
	delay_ms(50);					/* applied at the next vsync */
	fb->cpp = 4;
	fb->stride = stride;
	return 1;
}

/* ---- 5. Gold core probe ---- */

static volatile uint64_t mailbox[4] __attribute__((aligned(64)));

static void __attribute__((unused)) probe_gold(void)
{
	STAGE("cpu_on gold");
	for (int i = 0; i < 4; i++) mailbox[i] = 0;
	dsb();
	uint64_t rc = smc_call(PSCI_CPU_ON, GOLD_MPIDR,
			       (uintptr_t)sec_probe_entry, (uintptr_t)mailbox);
	con_kv2("CPU_ON", "mpidr=", GOLD_MPIDR, "rc=", rc);
	if (rc != 0)
		return;
	uint64_t end = now() + TIMER_HZ;	/* 1 s */
	while (mailbox[3] != 0x5ec0de5ec0deULL && now() < end) ;
	if (mailbox[3] != 0x5ec0de5ec0deULL) {
		con_line("GOLD", "no answer within 1 s");
		return;
	}
	con_kv2("GOLD", "midr=", mailbox[0], "mpidr=", mailbox[1]);
	con_kv2("GOLD", "mmfr0=", mailbox[2], "tg16=", (mailbox[2] >> 20) & 0xf);
	delay_ms(10);
	con_kv("AFF_INFO", smc_call(PSCI_AFFINITY_INFO, GOLD_MPIDR, 0, 0));
}

static uint64_t scratch[8192];
static uint64_t time_mem(void)
{
	uint64_t t = now();
	for (int pass = 0; pass < 8; pass++)
		for (int i = 0; i < 8192; i++)
			scratch[i] = scratch[i] * 3 + (uint64_t)i;
	return now() - t;
}
static uint64_t to_us(uint64_t ticks) { return ticks * 10 / 192; }

/* ---- 4. eMMC ---- */

static uint8_t sec[512] __attribute__((aligned(64)));
static uint8_t ents[512] __attribute__((aligned(64)));

static int is_android(const uint8_t *b)
{
	static const char m[8] = { 'A', 'N', 'D', 'R', 'O', 'I', 'D', '!' };
	for (int i = 0; i < 8; i++) if (b[i] != (uint8_t)m[i]) return 0;
	return 1;
}

static void show_bytes(const char *label, const uint8_t *b)
{
	char t[17];
	for (int i = 0; i < 16; i++) t[i] = (b[i] >= 0x20 && b[i] < 0x7f) ? (char)b[i] : '.';
	t[16] = 0;
	con_line(label, t);
}

static void log_step(const char *what, uint32_t a, uint32_t b)
{
	con_kv2(what, "", a, "", b);
}

static void emmc_test(void)
{
	struct emmc_diag d;
	uint32_t st;

	STAGE("emmc regs");
	emmc_diag(&d);
	con_kv2("SDHC", "ver=", d.version, "pres=", d.present);
	con_kv2("SDHC", "host=", d.hostctl, "clk=", d.clkctl);
	con_kv("SDHC int", d.intstat);
	con_kv2("CQCFG", "", d.cmdq_cfg, "hc_mode=", d.hc_mode);
	if (d.cmdq_cfg & 1) {
		con_line("EMMC", "command queue on: skip");
		return;
	}

	con_kv2("PWRCTL", "st=", d.pwr_status, "mask=", d.pwr_mask);
	con_kv2("VENDOR", "", d.vendor_spec, "dll=", d.dll_config);
	con_kv("HOSTCTL2", d.hostctl2);

	STAGE("emmc hc_mode");
	uint32_t hb, ha;
	emmc_hc_mode_on(&hb, &ha);
	con_kv2("HC_MODE", "was=", hb, "now=", ha);
	emmc_diag(&d);
	con_kv2("PWRCTL", "st=", d.pwr_status, "clk=", d.clkctl);

	/* A: LK left the card asleep. Wake (CMD5) and select (CMD7) RCA 2,
	 * the value LK assigns (MMC_RCA in lk2nd's mmc_sdhci.h). */
	STAGE("emmc wake");
	const uint32_t rca = 2;
	uint32_t w = emmc_cmd(5, rca << 16, 0x1b, &st);
	con_kv2("CMD5", "r=", w, "int=", st);
	uint32_t s7 = emmc_cmd(7, rca << 16, 0x1b, &st);
	con_kv2("CMD7", "r=", s7, "int=", st);
	uint32_t cs = emmc_card_status(rca);
	con_kv2("CMD13", "r1=", cs, "state=", cs == 0xffffffff ? 0xff : (cs >> 9) & 0xf);

	/* A2: maybe the command state machine is stuck after the mode switch:
	 * reset only the CMD/DAT lines (LK's clock and bus setup survive) */
	if (cs == 0xffffffff) {
		STAGE("emmc line reset");
		emmc_reset_lines();
		emmc_pwrctl_service();
		cs = emmc_card_status(rca);
		con_kv2("CMD13 A2", "r1=", cs, "", 0);
		if (cs == 0xffffffff) {
			w = emmc_cmd(5, rca << 16, 0x1b, &st);
			con_kv2("CMD5 A2", "r=", w, "int=", st);
			s7 = emmc_cmd(7, rca << 16, 0x1b, &st);
			con_kv2("CMD7 A2", "r=", s7, "int=", st);
			cs = emmc_card_status(rca);
			con_kv2("CMD13 A2", "r1=", cs, "state=", cs == 0xffffffff ? 0xff : (cs >> 9) & 0xf);
		}
	}

	/* B: still nothing -> reset the controller, identify the card again */
	if (cs == 0xffffffff) {
		STAGE("emmc reinit");
		con_line("EMMC", "no answer: full re-init");
		int ri = emmc_reinit(rca, log_step);
		con_kv("REINIT", (uint64_t)(int64_t)ri);
		if (ri) return;
	}

	STAGE("emmc gpt");
	int rc = emmc_read(1, sec, &st);
	con_kv2("READ 1", "rc=", (uint64_t)(int64_t)rc, "int=", st);
	if (rc) return;
	show_bytes("LBA 1", sec);
	uint64_t elba; uint32_t n, esz;
	if (gpt_header(sec, &elba, &n, &esz)) {
		con_line("GPT", "no EFI PART signature");
		return;
	}
	con_kv2("GPT", "n=", n, "at=", elba);

	STAGE("emmc entries");
	uint64_t boot_b = 0, sbl1_a = 0;
	uint32_t shown = 0, used = 0, per = esz ? 512 / esz : 0;
	for (uint32_t i = 0; per && i < n && i < 128; i++) {
		if (i % per == 0) {
			rc = emmc_read((uint32_t)(elba + i / per), ents, &st);
			if (rc) { con_kv2("READ ENT", "rc=", (uint64_t)(int64_t)rc, "int=", st); return; }
		}
		struct gpt_part p;
		if (!gpt_entry(ents + (i % per) * esz, &p)) continue;
		used++;
		if (shown < 3) {
			con_puts(" "); con_dec(i + 1); con_puts(" "); con_puts(p.name);
			con_puts(" @"); con_dec(p.first); con_puts("\n");
			shown++;
		}
		const char *nm = p.name;
		if (nm[0]=='b'&&nm[1]=='o'&&nm[2]=='o'&&nm[3]=='t'&&nm[4]=='_'&&nm[5]=='b'&&!nm[6]) boot_b = p.first;
		if (nm[0]=='s'&&nm[1]=='b'&&nm[2]=='l'&&nm[3]=='1'&&nm[4]=='_'&&nm[5]=='a'&&!nm[6]) sbl1_a = p.first;
	}
	con_kv2("GPT", "used=", used, "sbl1_a=", sbl1_a);
	con_kv("GPT", boot_b);

	STAGE("emmc boot_b");
	if (boot_b) {
		rc = emmc_read((uint32_t)boot_b, sec, &st);
		con_kv2("BOOT_B", "rc=", (uint64_t)(int64_t)rc, "int=", st);
		if (!rc) {
			show_bytes("BOOT_B", sec);
			con_line("BOOT_B", is_android(sec) ? "ANDROID! magic OK" : "magic MISMATCH");
		}
	}

	STAGE("emmc speed");
	uint64_t t = now();
	int bad = 0;
	for (uint32_t i = 0; i < 256; i++)
		bad |= emmc_read((uint32_t)boot_b + i, sec, &st);
	t = now() - t;
	con_kv2("128 KB", "us=", to_us(t), "err=", (uint64_t)bad);
}

/* ---- main ---- */

void shim_main(uintptr_t dtb)
{
	struct fb fb;
	uint32_t pipe_off, fmt;

	pstore_init();
	pstore_puts("ocean shim: pstore console log\n");
	STAGE("find fb");
	int found = find_fb(&fb, &pipe_off, &fmt);
	uint32_t fmt_was = fmt, stride_was = fb.stride;
	STAGE("mdp xrgb");
	int xrgb = mdp_to_xrgb(&fb, pipe_off);
	con_init(&fb);
	con_clear();
	(void)fmt;

	con_line("SHIM", "ocean milestone 3: eMMC");
	con_kv2("FB", found ? "pipe=" : "FALLBACK=", MDSS_BASE + pipe_off, "base=", fb.base);
	con_kv2("FB", "stride=", fb.stride, "cpp=", fb.cpp);
	con_kv2("XRGB", "rc=", (uint64_t)(int64_t)xrgb, "fmt now=", rd32(MDSS_BASE + pipe_off + 0x30));
	con_kv2("XRGB", "fmt was=", fmt_was, "stride was=", stride_was);
	con_line("XRGB", "if you can read this, 32 bpp works");

	/* Boot image carries an xnu payload: hand over (MMU still off). */
	if (xnu_payload_present(dtb)) {
		STAGE("xnu boot");
		con_line("XNU", "payload found, loading");
		const char *why = xnu_boot(dtb, &fb);
		con_line("XNU FAIL", why);
		pstore_puts(">> xnu boot failed\n");
		delay_ms(60000);
		pshold_reset();
	}
	/* Hold this screen 5 minutes so someone can look at it. */
	{
		uint32_t r = con_row();
		for (int t = 300; t > 0; t -= 5) {
			con_goto(r);
			con_puts("LOOK     32 bpp test screen, ");
			con_dec((uint64_t)t);
			con_puts(" s left\n");
			delay_ms(5000);
		}
	}

	STAGE("cpu regs");
	con_kv2("CPU", "midr=", rsr(midr_el1), "el=", rsr(CurrentEL) >> 2);
	STAGE("dtb");
	con_kv2("DTB", "at=", dtb, "ok=", (uint64_t)fdt_ok(dtb));
	STAGE("psci");
	con_kv("PSCI", smc_call(PSCI_VERSION, 0, 0, 0));
	STAGE("gic");
	con_kv("GICC IID", rd32(GICC_BASE + 0x0fc));

	/* Map only what Linux would: /memory minus every no-map reserved
	 * region (TZ, hypervisor, modem...). The first map covered all DRAM
	 * and the phone hard-reset at random (XPU violation on speculation). */
	STAGE("mmu");
	const uint64_t nc[2][2] = {
		{ fb.base, (uint64_t)fb.stride * fb.height },
		{ PSTORE_CONSOLE & ~0xfffffUL, 0xc0000 },	/* whole ramoops region */
	};
	struct mmu_stats ms;
	int rc = mmu_build(dtb, nc, 2, &ms);
	con_kv2("MAP", "rc=", (uint64_t)(int64_t)rc, "holes=", (uint64_t)ms.holes);
	con_kv2("MAP", "wb2m=", (uint64_t)ms.blk_wb, "l3=", (uint64_t)ms.l3);
	if (!rc) {
		uint64_t t_off = time_mem();
		mmu_on();
		uint64_t t_on = time_mem();
		con_kv2("MMU", "sctlr=", rsr(sctlr_el1), "", 0);
		con_kv2("MEM us", "off=", to_us(t_off), "on=", to_us(t_on));
		con_kv2("LOOKUP", "tz=", (uint64_t)mmu_lookup(0x86000000), "ram=", (uint64_t)mmu_lookup(0x40000000));
	}
	con_puts("\n");

	STAGE("gicv2");
	struct gic_result g;
	gic_test(&g);
	con_kv2("GIC", "dctlr=", g.ctlr_d, "cctlr=", g.ctlr_c);
	con_kv2("GIC", "cpu_if=", g.cpu_if, "en0=", g.enabled);
	con_kv2("VTIMER", "pend0=", g.pend, "hppir=", g.hppir);
	con_kv2("VTIMER", "iar=", g.iar_timer, "want=", 20);
	con_kv2("SGI", "iar=", g.iar_sgi, "want=", 1);
	con_kv2("IRQ", "taken=", g.irqs, "last=", g.irq_last);
	con_kv("IRQ other", g.irq_other);
	con_puts("\n");

	emmc_test();
	con_puts("\n");

	STAGE("soak");
	/* Keep caches and the prefetchers busy for ~90 s with the MMU on.
	 * Heartbeat every 10 s so pstore shows how long we survived. */
	uint32_t row = con_row();
	uint64_t t0 = now();
	for (int s = 0; s < 60; s++) {
		uint64_t end = now() + TIMER_HZ;
		while (now() < end) time_mem();
		if (s % 10 == 9) {
			con_goto(row);
			con_puts("SOAK     alive ");
			con_dec((uint64_t)s + 1);
			con_puts(" s, mmu on\n");
		}
	}
	con_kv("SOAK us", to_us(now() - t0));
	STAGE("done");
	con_line("DONE", "reset via PS_HOLD");
	delay_ms(2000);
	pshold_reset();
}
