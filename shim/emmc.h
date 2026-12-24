#pragma once
#include <stdint.h>

/* SDHCI-MSM on ocean (sdhc_1 "hc_mem", device-info/ocean.dts) */
#define SDHC1_BASE	0x07824900UL

struct emmc_diag {
	uint32_t present, hostctl, clkctl, caps, caps_hi, version, intstat, cmdq_cfg, hc_mode;
	uint32_t pwr_status, pwr_mask, vendor_spec, dll_config, hostctl2;
};

/* Snapshot of the controller as LK left it. */
void emmc_diag(struct emmc_diag *d);
/* PIO single-block read (CMD17) of 512-byte sector `lba` into buf.
 * Returns 0, or a negative step code with *status = interrupt status. */
int emmc_read(uint32_t lba, void *buf, uint32_t *status);
/* Re-enable SDHCI mode after LK's sdhci_mode_disable(); reports HC_MODE. */
void emmc_hc_mode_on(uint32_t *before, uint32_t *after);
/* Non-data command (flags 0x1a = R1, 0x1b = R1b); response or 0xffffffff. */
uint32_t emmc_cmd(uint32_t idx, uint32_t arg, uint32_t flags, uint32_t *status);
/* Software reset of the CMD and DAT lines only (keeps clock/bus setup). */
void emmc_reset_lines(void);
/* Acknowledge a pending Qualcomm power-control request; returns it (0 = none). */
uint32_t emmc_pwrctl_service(void);
/* Controller reset + eMMC identification from scratch (1-bit, slow clock). */
int emmc_reinit(uint32_t rca, void (*log)(const char *, uint32_t, uint32_t));
/* CMD13 SEND_STATUS for `rca`: returns the R1 card status, or 0xffffffff. */
uint32_t emmc_card_status(uint32_t rca);

/* GPT helpers (host-testable) */
struct gpt_part { uint64_t first, last; char name[37]; };
/* Parse a GPT header sector. Returns entry LBA, count and size, or -1. */
int gpt_header(const uint8_t *sec, uint64_t *entries_lba, uint32_t *n, uint32_t *esize);
/* Decode one entry; returns 0 for an unused slot. */
int gpt_entry(const uint8_t *e, struct gpt_part *p);
