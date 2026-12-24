/*
 * Minimal eMMC access through the SDHCI-MSM controller LK already set up.
 *
 * LK boots the phone from this eMMC, so the card is powered, clocked and
 * selected (transfer state) when we get control. We don't re-initialise
 * anything: we just issue CMD17 in PIO mode (no DMA, no interrupts) and read
 * the 512 bytes through the buffer data port.
 *
 * All register accesses are 32-bit; combined 16-bit registers are written
 * together (transfer mode + command in one store starts the command).
 */
#include "emmc.h"

/* standard SDHCI registers */
#define R_BLKSIZE	0x04	/* [15:0] block size, [31:16] block count */
#define R_ARG		0x08
#define R_XFER_CMD	0x0c	/* [15:0] transfer mode, [31:16] command */
#define R_RESP0		0x10
#define R_DATA		0x20
#define R_PRESENT	0x24
#define R_HOSTCTL	0x28
#define R_CLKCTL	0x2c	/* clock ctrl, timeout ctrl, software reset */
#define R_INTSTAT	0x30	/* [15:0] normal, [31:16] error; write 1 to clear */
#define R_INTEN		0x34
#define R_INTSIG	0x38
#define R_CAPS		0x40
#define R_CAPS_HI	0x44
#define R_VERSION	0xfc	/* [31:16] host controller version */

#define CMDQ_CFG	(0x07824e00UL + 0x08)	/* "cmdq_mem" + CQCFG */
#define SDHC1_CORE	0x07824000UL		/* "core_mem" (MCI / vendor block) */
#define CORE_HC_MODE	0x78
#define HC_MODE_EN	(1u << 0)
#define FF_CLK_SW_RST_DIS (1u << 13)
#define CORE_PWRCTL_STATUS 0xdc		/* sdhci-msm v4 ("mci") layout */
#define CORE_PWRCTL_MASK   0xe0
#define CORE_PWRCTL_CLEAR  0xe4
#define CORE_PWRCTL_CTL    0xe8
#define R_DLL_CONFIG	0x100	/* vendor regs in the hc window (Linux: host->ioaddr + off) */
#define R_VENDOR_SPEC	0x10c
#define VS_LK_DEFAULT	0xa1cu	/* LK sdhci_msm_init() value */
#define VS_IO_PAD_PWR_SWITCH_EN (1u << 15)
#define VS_IO_PAD_PWR_SWITCH    (1u << 16)	/* 1.8 V pads */
#define PWR_BUS_OFF	(1u << 0)
#define PWR_BUS_ON	(1u << 1)
#define PWR_IO_LOW	(1u << 2)
#define PWR_IO_HIGH	(1u << 3)
#define PWR_BUS_SUCCESS	(1u << 0)
#define PWR_IO_SUCCESS	(1u << 2)

#define INT_CMD_DONE	(1u << 0)
#define INT_XFER_DONE	(1u << 1)
#define INT_BUF_RD	(1u << 5)
#define INT_ERR		(1u << 15)

#define PRES_CMD_INHIBIT (1u << 0)
#define PRES_DAT_INHIBIT (1u << 1)

#define TIMER_HZ	19200000UL

static inline uint32_t rd(uint32_t off) { return *(volatile uint32_t *)(SDHC1_BASE + off); }
static inline void wr(uint32_t off, uint32_t v) { *(volatile uint32_t *)(SDHC1_BASE + off) = v; }
static inline uint32_t crd(uint32_t off) { return *(volatile uint32_t *)(SDHC1_CORE + off); }
static inline void cwr(uint32_t off, uint32_t v) { *(volatile uint32_t *)(SDHC1_CORE + off) = v; }
static inline uint64_t ticks(void)
{
#ifdef __aarch64__
	uint64_t v;
	__asm__ volatile("isb\n mrs %0, cntpct_el0" : "=r"(v));
	return v;
#else
	return 0;	/* host test build: only the GPT helpers are exercised */
#endif
}

/* Qualcomm power handshake: the controller asks software to switch bus
 * power / IO voltage and stalls until acknowledged. The regulators are
 * already in the state LK left them, so just say "done". Returns what was
 * pending (0 = nothing). */
uint32_t emmc_pwrctl_service(void)
{
	uint32_t st = crd(CORE_PWRCTL_STATUS) & 0xf;
	if (!st)
		return 0;
	cwr(CORE_PWRCTL_CLEAR, st);
	for (int i = 0; i < 10 && (crd(CORE_PWRCTL_STATUS) & st); i++)
		cwr(CORE_PWRCTL_CLEAR, st);
	uint32_t ack = 0;
	if (st & (PWR_BUS_OFF | PWR_BUS_ON)) ack |= PWR_BUS_SUCCESS;
	if (st & (PWR_IO_LOW | PWR_IO_HIGH)) ack |= PWR_IO_SUCCESS;
	cwr(CORE_PWRCTL_CTL, ack);
	return st;
}

/* wait up to `ms` for a power request and acknowledge it */
static uint32_t pwrctl_wait(uint32_t ms)
{
	uint64_t end = ticks() + ms * (TIMER_HZ / 1000);
	uint32_t seen = 0;
	do { seen |= emmc_pwrctl_service(); } while (!seen && ticks() < end);
	return seen;
}

void emmc_diag(struct emmc_diag *d)
{
	d->present = rd(R_PRESENT);
	d->hostctl = rd(R_HOSTCTL);
	d->clkctl = rd(R_CLKCTL);
	d->caps = rd(R_CAPS);
	d->caps_hi = rd(R_CAPS_HI);
	d->version = rd(R_VERSION) >> 16;
	d->intstat = rd(R_INTSTAT);
	d->cmdq_cfg = *(volatile uint32_t *)CMDQ_CFG;
	d->hc_mode = crd(CORE_HC_MODE);
	d->pwr_status = crd(CORE_PWRCTL_STATUS);
	d->pwr_mask = crd(CORE_PWRCTL_MASK);
	d->vendor_spec = rd(R_VENDOR_SPEC);
	d->dll_config = rd(R_DLL_CONFIG);
	d->hostctl2 = rd(0x3c) >> 16;
}

/* wait until any bit of `mask` (or an error) is set; 100 ms timeout */
static int wait_int(uint32_t mask, uint32_t *st)
{
	uint64_t end = ticks() + TIMER_HZ / 10;
	uint32_t s;
	do {
		s = rd(R_INTSTAT);
		if (s & INT_ERR) { *st = s; return -1; }
		if (s & mask) { *st = s; return 0; }
	} while (ticks() < end);
	*st = s;
	return -2;
}

static void end_wait_stable(void)
{
	uint64_t end = ticks() + TIMER_HZ / 100;
	while (!(rd(R_CLKCTL) & 2) && ticks() < end) ;	/* internal clock stable */
}

void emmc_reset_lines(void);
static void reset_lines(void) { emmc_reset_lines(); }
void emmc_reset_lines(void)
{
	/* software reset CMD (bit 25) and DAT (bit 26) lines; clock bits kept */
	wr(R_CLKCTL, rd(R_CLKCTL) | (3u << 25));
	uint64_t end = ticks() + TIMER_HZ / 10;
	while ((rd(R_CLKCTL) & (3u << 25)) && ticks() < end) ;
}

static int idle(void)
{
	uint64_t end = ticks() + TIMER_HZ / 10;
	while (rd(R_PRESENT) & (PRES_CMD_INHIBIT | PRES_DAT_INHIBIT))
		if (ticks() >= end) return -1;
	return 0;
}

static void prep(void)
{
	if (idle()) {
		reset_lines();
		idle();
	}
	wr(R_INTSTAT, 0xffffffff);	/* clear everything LK left */
	wr(R_INTEN, 0xffff0033);	/* status: cmd, xfer, buf ready + all errors */
	wr(R_INTSIG, 0);		/* never raise the IRQ line */
}

/* Non-data command. flags: response type/check bits of the SDHCI command
 * register (0x1a = R1, 0x1b = R1b). For R1b also wait for busy to end. */
uint32_t emmc_cmd(uint32_t idx, uint32_t arg, uint32_t flags, uint32_t *status)
{
	uint32_t st;
	prep();
	wr(R_ARG, arg);
	wr(R_XFER_CMD, (uint32_t)((idx << 8) | flags) << 16);
	if (wait_int(INT_CMD_DONE, &st)) {
		*status = st;
		wr(R_INTSTAT, 0xffffffff);
		reset_lines();
		return 0xffffffff;
	}
	wr(R_INTSTAT, INT_CMD_DONE);
	uint32_t r = rd(R_RESP0);
	if ((flags & 3) == 3) {		/* R1b: busy on DAT0 ends with xfer done */
		uint32_t s2;
		if (!wait_int(INT_XFER_DONE, &s2))
			wr(R_INTSTAT, INT_XFER_DONE);
		st |= s2;
	}
	*status = st;
	return r;
}

uint32_t emmc_card_status(uint32_t rca)
{
	uint32_t st;
	return emmc_cmd(13, rca << 16, 0x1a, &st);
}

/* LK's target_uninit() calls sdhci_mode_disable() before booting a kernel,
 * which drops the controller back to legacy MCI mode: SDHCI registers stay
 * readable but commands never run. Turn SDHCI mode back on (HC_MODE_EN). */
void emmc_hc_mode_on(uint32_t *before, uint32_t *after)
{
	*before = crd(CORE_HC_MODE);
	if ((*before & (HC_MODE_EN | FF_CLK_SW_RST_DIS)) != (HC_MODE_EN | FF_CLK_SW_RST_DIS)) {
		/* same two steps as LK's sdhci_msm_init() and Linux probe */
		cwr(CORE_HC_MODE, *before | HC_MODE_EN);
		cwr(CORE_HC_MODE, crd(CORE_HC_MODE) | FF_CLK_SW_RST_DIS);
		__asm__ volatile("dsb sy" ::: "memory");
		uint64_t end = ticks() + TIMER_HZ / 100;	/* settle 10 ms */
		while (ticks() < end) ;
	}
	*after = crd(CORE_HC_MODE);
	cwr(CORE_PWRCTL_MASK, 0xf);		/* let power requests show in STATUS */
	emmc_pwrctl_service();
	/* make sure the card clock runs again (internal clk, stable, SD clk) */
	uint32_t c = rd(R_CLKCTL);
	if ((c & 5) != 5) {
		wr(R_CLKCTL, c | 1);
		end_wait_stable();
		wr(R_CLKCTL, rd(R_CLKCTL) | 4);
	}
}

int emmc_read(uint32_t lba, void *buf, uint32_t *status)
{
	uint32_t st = 0;
	prep();
	wr(R_BLKSIZE, (1u << 16) | 512);
	wr(R_ARG, lba);			/* >2 GB card: sector addressing */
	/* xfer: read (bit 4), block count enable (bit 1), PIO.
	 * cmd: CMD17, data present (bit 5), index+CRC check, R1 48-bit */
	wr(R_XFER_CMD, (uint32_t)((17u << 8) | 0x3a) << 16 | 0x12);

	int rc = -10;
	if (wait_int(INT_CMD_DONE, &st)) goto fail;
	wr(R_INTSTAT, INT_CMD_DONE);
	rc = -11;
	if (wait_int(INT_BUF_RD, &st)) goto fail;
	wr(R_INTSTAT, INT_BUF_RD);
	volatile uint32_t *out = buf;
	for (int i = 0; i < 128; i++)
		out[i] = rd(R_DATA);
	rc = -12;
	if (wait_int(INT_XFER_DONE, &st)) goto fail;
	wr(R_INTSTAT, INT_XFER_DONE);
	*status = st;
	return 0;
fail:
	*status = st;
	wr(R_INTSTAT, 0xffffffff);
	reset_lines();
	return rc;
}

/* ---- full re-initialisation (fallback) ---- */

static void set_clock(uint32_t n)	/* SD clock = base / (2n), 10-bit n */
{
	uint32_t c = rd(R_CLKCTL);
	c &= ~0xffffu;				/* clock off, keep timeout + reset bytes */
	wr(R_CLKCTL, c);
	c |= (n & 0xff) << 8 | ((n >> 8) & 3) << 6 | 1;	/* divider + internal clk */
	c = (c & ~0xf0000u) | 0xe0000u;		/* data timeout: max */
	wr(R_CLKCTL, c);
	end_wait_stable();
	wr(R_CLKCTL, rd(R_CLKCTL) | 4);		/* SD clock on */
	uint64_t end = ticks() + TIMER_HZ / 500;	/* 2 ms */
	while (ticks() < end) ;
}

/* Reset the controller and bring the eMMC up from scratch in legacy 1-bit
 * mode at a slow clock. Returns 0 or the failing step; `log` gets
 * (step, value) pairs for the screen. Read-only: no command here writes
 * card data. */
int emmc_reinit(uint32_t rca, void (*log)(const char *, uint32_t, uint32_t))
{
	uint32_t st, r;

	/* 1. software reset all, then answer the BUS_OFF request it raises.
	 * Keep LK's vendor-spec value (clock path / pad config) across it. */
	uint32_t vs = rd(R_VENDOR_SPEC);
	wr(R_CLKCTL, rd(R_CLKCTL) | (1u << 24));
	uint64_t end = ticks() + TIMER_HZ / 10;
	while ((rd(R_CLKCTL) & (1u << 24)) && ticks() < end) ;
	log("RST ALL", rd(R_CLKCTL), pwrctl_wait(50));
	log("VS was/now", vs, rd(R_VENDOR_SPEC));
	/* LK leaves HS400 clocking selected (MCLK_SEL=3, HC_SELECT_IN=HS400,
	 * e.g. 0x358b1c). For 1-bit legacy identification go back to LK's
	 * init value (default MCLK path), keeping the 1.8 V pad bits. */
	vs = VS_LK_DEFAULT | (vs & (VS_IO_PAD_PWR_SWITCH_EN | VS_IO_PAD_PWR_SWITCH));
	wr(R_VENDOR_SPEC, vs);
	log("VS set", rd(R_VENDOR_SPEC), rd(R_DLL_CONFIG));

	/* 2. bus power on at 1.8 V (eMMC VCCQ), answer BUS_ON / IO_LOW */
	uint32_t h = rd(R_HOSTCTL);
	h = (h & ~0xff00u) | (0x0bu << 8);	/* power ctl: 1.8 V, on */
	h &= ~0xffu;				/* host ctl1: 1-bit, no DMA, legacy */
	wr(R_HOSTCTL, h);
	log("POWER", rd(R_HOSTCTL), pwrctl_wait(50));

	/* 2b. 1.8 V signalling (eMMC VCCQ): host ctrl2 bit 3 -> IO_LOW request;
	 * acknowledge it and switch the pads, as Linux's pwr irq handler does */
	wr(0x3c, rd(0x3c) | (1u << 19));
	uint32_t io = pwrctl_wait(50);
	if (io & PWR_IO_LOW)
		wr(R_VENDOR_SPEC, rd(R_VENDOR_SPEC) | VS_IO_PAD_PWR_SWITCH_EN | VS_IO_PAD_PWR_SWITCH);
	log("1V8", rd(0x3c) >> 16, io);
	log("VS", rd(R_VENDOR_SPEC), 0);

	/* 3. ~200-400 kHz identification clock (base 200-384 MHz / 1000) */
	set_clock(500);
	log("CLK ID", rd(R_CLKCTL), 0);

	/* 4. CMD0 -> idle (works from sleep state too) */
	log("CMD0 go", rd(R_PRESENT), crd(CORE_PWRCTL_STATUS));
	emmc_cmd(0, 0, 0x00, &st);
	log("CMD0 done", st, crd(CORE_PWRCTL_STATUS));
	end = ticks() + TIMER_HZ / 100;
	while (ticks() < end) ;

	/* 5. CMD1 until ready: sector mode, 1.7-1.95 V + 2.7-3.6 V window */
	r = 0;
	/* Poll gently: 10 ms between tries, up to 2 s. With caches on, an
	 * unpaced loop sent ~2000 CMD1s/s and the card never left busy. */
	end = ticks() + 2 * TIMER_HZ;
	uint32_t tries = 0;
	do {
		if (tries) {
			uint64_t w = ticks() + TIMER_HZ / 100;
			while (ticks() < w) ;
		}
		r = emmc_cmd(1, 0x40ff8080, 0x02, &st);
		if (tries < 3) log("CMD1 try", r, st);
		tries++;
	} while ((r == 0xffffffff || !(r & 0x80000000u)) && ticks() < end);
	log("CMD1 OCR", r, tries);
	if (r == 0xffffffff || !(r & 0x80000000u)) return -1;

	/* 6. CMD2 (CID, R2), CMD3 set RCA, CMD7 select */
	r = emmc_cmd(2, 0, 0x09, &st);
	log("CMD2 CID", r, st);
	if (r == 0xffffffff) return -2;
	r = emmc_cmd(3, rca << 16, 0x1a, &st);
	log("CMD3", r, st);
	if (r == 0xffffffff) return -3;
	r = emmc_cmd(7, rca << 16, 0x1b, &st);
	log("CMD7", r, st);
	if (r == 0xffffffff) return -4;

	/* 7. data clock: base / 16 (12.5-24 MHz), still 1-bit legacy timing */
	set_clock(8);
	r = emmc_card_status(rca);
	log("CMD13", r, (r >> 9) & 0xf);
	return r == 0xffffffff ? -5 : 0;
}

/* ---- GPT ---- */

static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t le64(const uint8_t *p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }

int gpt_header(const uint8_t *s, uint64_t *entries_lba, uint32_t *n, uint32_t *esize)
{
	static const char sig[8] = { 'E', 'F', 'I', ' ', 'P', 'A', 'R', 'T' };
	for (int i = 0; i < 8; i++)
		if (s[i] != (uint8_t)sig[i]) return -1;
	*entries_lba = le64(s + 72);
	*n = le32(s + 80);
	*esize = le32(s + 84);
	return 0;
}

int gpt_entry(const uint8_t *e, struct gpt_part *p)
{
	int used = 0;
	for (int i = 0; i < 16; i++) used |= e[i];
	if (!used) return 0;
	p->first = le64(e + 32);
	p->last = le64(e + 40);
	int i = 0;
	for (; i < 36; i++) {		/* UTF-16LE name, ASCII only */
		uint16_t c = e[56 + 2 * i] | e[57 + 2 * i] << 8;
		if (!c) break;
		p->name[i] = c < 0x80 ? (char)c : '?';
	}
	p->name[i] = 0;
	return 1;
}
