# Moto G7 Power (ocean) — device survey

Collected 2026-12-24 over adb (root via LineageOS Rooted debugging).

## Identity
| | |
|---|---|
| Model / SKU | moto g(7) power, XT1955-5 |
| Codename | ocean |
| SoC | SDM632 (`ro.board.platform=msm8953`) |
| OS | LineageOS 22.2 nightly (Android 15), userdebug |
| Kernel | 4.9.337-perf+ (downstream, 4 KB pages, 39-bit VA) |
| Bootloader | 0xC111, **unlocked** (`flash.locked=0`, verified boot `orange`) |
| Active slot | `_b` (A/B device, no `super` — separate `system_a`/`system_b`) |

## CPU
- 4× Kryo 250 Silver (part 0x801, Cortex-A53 based) — cpu0–3
- 4× Kryo 250 Gold (part 0x800, Cortex-A73 based) — cpu4–7
- Features: `fp asimd evtstrm aes pmull sha1 sha2 crc32` → **ARMv8.0** (no LSE atomics, no PAC, no v8.2 extensions)
- Implication: iOS 16 only; use iPhone 8 firmware (as the Pixel 2016 port does). Need to confirm 16 KB translation-granule support (ID_AA64MMFR0_EL1.TGran16) from our own loader — else build XNU for 4 KB pages like the Redmi Note 12 port.

## Memory / storage
- RAM: 2.75 GB visible (3 GB model) — too small for HackiOS's run-from-RAM mode
- Storage: **eMMC** via SDHCI (`7824900.sdhci`, `mmcblk0`) — existing ports have UFS drivers only; needs a new SDHCI driver

## Display / input
- Panel: 720×1520 @ 320 dpi, MDSS DSI (`CONFIG_FB_MSM_MDSS`)
- Panel: `mdss_dsi_mot_csot_622_720p_vid_v0` — CSOT 6.2" 720p **video-mode** panel (no manual refresh needed once the bootloader leaves it on)
- Bootloader splash framebuffer: `cont_splash_mem` at **0x90001000**, size 0x13ff000 (fb0 virtual 720×3040 = double-buffered)
- Touch: **Novatek NT36xxx** (`NVT-ts` at i2c bus 3, addr 0x62, IRQ on TLMM GPIO 65). FocalTech (0x38) driver also binds; Ilitek node unused on this unit
- Also present: ABOV capacitive keys, `gpio_keys` (volume), `qpnp_pon` (power key)
- GPU: Adreno 506 (not in any port's table)

## Interrupts / timers / SMP
- Interrupt controller: **GICv2** (`qcom,msm-qgic2`, dist 0x0b000000, cpu if 0x0b002000) — existing ports target GICv3, so this needs a new driver
- Timer: `arm,armv8-timer`
- Secondary cores: PSCI 1.0 (`enable-method = "psci"`)
- Debug UART: blsp_uart2 pins exist, but no easy external access — plan on framebuffer + reserved-RAM logs

## Power
- RPM over SMD (`CONFIG_MSM_RPM_SMD`), not RPMh — touch/regulator power needs new code

## Partitions to back up before anything is flashed
`persist`, `persist2`, `modemst1`, `modemst2`, `fsg_a`, `fsg_b`, `fsc`, `boot_a`, `boot_b`, `dtbo_a`, `dtbo_b`, `vbmeta_a`, `vbmeta_b`, plus Motorola's `utags`, `utagsBackup`, `hw`. Full list in `partitions.txt`.

**Done:** all 17 copied to `backups/` (158 MB, git-ignored) and checked against on-device SHA-256 (`backups/SHA256SUMS`). `persist` is mounted read-write, so it was snapshotted to a file on the phone first. **Copy `backups/` somewhere off this PC too.**

## Device tree
- `ocean.dtb` (live FDT) and `ocean.dts` (decompiled, ~15k lines). Root compatible `qcom,sdm632-mtp`, msm-id 0x15d, dtbo index 5
- Source for generating the Apple Device Tree; mainline `sdm632-motorola-ocean.dts` is a cleaner cross-reference

## Files
`getprop.txt`, `cpuinfo.txt`, `meminfo.txt`, `uname.txt`, `kernel-config.txt` (+ `.gz`), `partitions.txt`, `proc_partitions.txt`, `iomem.txt`, `cmdline.txt`, `fb0.txt`, `ocean.dtb`, `ocean.dts`. Raw dumps include the serial number, MAC addresses and device UID — they're git-ignored; don't post them publicly.
