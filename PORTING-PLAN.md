# iOS 16 on Moto G7 Power (ocean) — porting gap map

Target: iOS 16 userland from **iPhone 8 firmware**, kernel **xnu-8796** with the ios-sweet patch stack, plus ARMv8.0 / 4 KB-page work from the community ports.
Device facts: [device-info/README.md](device-info/README.md). Reference clones (git-ignored, not built or run): `refs/`.

## Reference ports

| Repo | Device | Patches | Why it matters for ocean |
|---|---|---|---|
| `refs/ios-sweet` | Redmi Note 10 Pro (SM7150) | 84 | Base everything forks from: shim loader, ADT generator (`tools/mkadt.py`), rootfs builder (`tools/mkiosroot.sh`), patches 0001–0081 |
| `refs/ios-topaz` | Redmi Note 12 4G (SD685) | 204 | ARMv8.0 without LSE/PAN (0081), boot on a non-cpu0 cluster (0082), **4 KB pages** (0140, 0142), big.LITTLE clusters (0141), **FocalTech touch** (0083), MDP direct scanout, battery/charger |
| `refs/ios-sailfish` | Pixel 2016 (SD821) | 187 | iPhone 8 firmware on ARMv8.0 (0080), **boot header v0 builder** (`tools/mkboot-v0.sh`), **16 KB-granule probe** (`tools/granule-probe.S`), pstore logging, **RPM-driven touch rails** (0100), RPM clock voting (0147), Adreno 5xx GPU bring-up (0119–0164) |

All three share the same shim (`shim/`: start.S, MMU, framebuffer console, FDT parser, xnu loader, UFS driver) and patches 0001–0078.

## What carries over vs. what's new for ocean

| Area | Ocean hardware | Status | Source / work |
|---|---|---|---|
| Boot image | Android boot header **v1**, page 2048, `fastboot boot` | Small change | Adapt `mkboot-v0.sh` to v1 (extra `recovery_dtbo`/`header_size` fields) |
| First code + screen | Video-mode DSI panel; LK scans out **RGB0 pipe (0x1a15000)**: base `0x90001000`, **RGB888 (3 bpp), stride 2160**, 720×1520 | **Done** | Shim reads the pipe registers and draws text. It can also switch the pipe in place to **XRGB8888** (SRC_FORMAT 0x236ff, UNPACK 0x03020001, YSTRIDE 2880, CTL_FLUSH bit 3): verified on screen 2026-12-24. XNU's fbcon (32 bpp only) then needs no patch |
| Logs | No accessible UART; **ramoops console zone at `0xef020000`** (DT record-size 0x3f800 is rounded down to 0x20000 by Linux 4.9) | **Done** | `shim/pstore.c` mirrors all output there; after the reset, `adb shell cat /sys/fs/pstore/console-ramoops` returns it. RAM survives PS_HOLD reset |
| CPU baseline | ARMv8.0, no LSE/PAN/PAC | Reuse | sailfish 0080 + topaz 0081 |
| Page size | **Mixed:** Silver cpu0–3 have **no** 16 KB granule (MMFR0 0x1122); Gold cpu4–7 **do** (MMFR0 0x101122) | **Decided: 4 KB on all 8 cores** | topaz 0140/0142/0141 (SD685 has the same A73/A53-derived core pair). Fallback if first XNU boot stalls: 16 KB kernel on the 4 Gold cores only, boot on Gold like topaz 0082 |
| Boot CPU / SMP | LK boots on Silver cpu0 (MPIDR 0x80000000). Gold cpu4 = MPIDR 0x100, MIDR 0x51af8002. PSCI 1.0, CPU_ON **works** (shim started cpu4 and read back its registers, CPU_OFF ok) | Mostly reuse | sweet 0065/0078 PSCI SMP, topaz 0141 clusters, sailfish 0088 MPIDR matching |
| Timer | `arm,armv8-timer`; **`CNTFRQ_EL0` = 19.2 MHz** (programmed by firmware, read by the shim) | Reuse | sweet 0017 |
| Reset / power off | PSCI 1.0 over SMC; PS_HOLD at `0x004ab000` | **Solved (reset)** | PSCI_FEATURES reports `SYSTEM_RESET` **not supported** (-1); SMCCC_VERSION also -1 (SMCCC 1.0). Probe v3: writing 0 to PS_HOLD **reboots the phone into Android**, so the PMIC is set to hard-reset. Shim/XNU reset = PS_HOLD drop. Power-off still needs PMIC PON config over SPMI (later) |
| **Interrupt controller** | **GICv2** (GICD 0x0b000000, GICC 0x0b002000), Qualcomm, 352 IRQs | **Shim: done** | Virtual timer = INTID **20** (not 27), SGIs and real IRQ exceptions verified from our code; cpu0 interface bit 0x1. XNU patch design in `xnu/OCEAN-GICV2.md` |
| **Storage** | **eMMC** via SDHCI-MSM v4 at 0x07824900 (vendor block 0x07824000) | **Shim: done (PIO, 1-bit)** | LK hands over with SDHCI mode **off**, card **asleep**, a BUS_ON power request un-acked, and HS400 clocking in VENDOR_SPEC (0x358b1c). Working recipe (`shim/emmc.c` `emmc_reinit`): HC_MODE_EN + FF_CLK_SW_RST_DIS → SW reset all → VENDOR_SPEC = 0xa1c + 1.8 V pad bits → bus power 1.8 V (ack BUS_ON) → 1.8 V signalling (ack IO_LOW) → ~400 kHz → CMD0/1/2/3(RCA 2)/7 → base/16. GPT and boot_b read correctly with MMU + caches on; 128 KB in 81 ms. Still to do: 8-bit/HS, multi-block + ADMA, then an IOKit block driver in xnu |
| **Regulators / power** | RPM over **SMD** | **Partly new** | Sailfish talks RPM over GLINK (0100, 0147). Message format is the same; transport differs (SMD FIFOs in SMEM) |
| Display identity | 720×1520 | Adapt | iPhone 8 canvas (750×1334) scaled, cf. sailfish 0087 |
| Touch | **Novatek NT36xxx**, i2c bus 3 addr 0x62, IRQ GPIO 65 | **New driver** | Pattern from topaz 0083 (FocalTech) / sailfish 0096 (RMI4); port logic from Linux `nt36xxx`. Bus: BLSP I2C (QUP), not GENI as on sweet (0063) |
| Buttons | PON power key, `gpio_keys` volume, ABOV cap keys | Adapt | sweet 0060, sailfish 0089 |
| USB networking | DWC3 (`qcom,dwc-usb3-msm` + `snps,dwc3`) | Mostly reuse | sweet 0072–0077 also drive DWC3; PHY and clocks differ |
| GPU | Adreno 506 | Later | Sailfish Adreno 530 work is the closest (both a5xx) |
| Wi-Fi / Bluetooth | Integrated WCNSS (Pronto v3, PAS 6) + external WCN36xx IRIS RF chip; control over SMD, Wi-Fi data over DXE | **Step 1 written (2110), not booted** | [docs/wifi-bluetooth.md](docs/wifi-bluetooth.md): BT as an H4 tty `/dev/cu.bluetooth` over the SMD BT channels, Wi-Fi as a station backend for the existing Apple80211 side (`redwood_sta.h`) |
| Battery / charger | PMI632 | Later | sailfish 0114/0118, topaz 0091/0148 as patterns |

## Milestones

1. ~~**Granule probe**~~ — done 2026-12-24. Image accepted by `fastboot boot`, our code ran at EL1, splash framebuffer at 0x90001000 confirmed, **no 16 KB pages → 4 KB kernel**. PSCI reset is ignored by the firmware; **PS_HOLD reset works** (probe v3).
2. ~~**Shim on screen**~~ — done 2026-12-24 (`shim/`). Text console from the MDP pipe, CPU/DTB/PSCI/GICv2 facts, Gold core started via CPU_ON, **MMU + caches on** with a DT-driven map that leaves no-map carve-outs unmapped (memory loop ~8 ms → ~0.35 ms), PS_HOLD reset. Not yet: taking an interrupt through the GICv2.
3. ~~**eMMC read in shim**~~ — done 2026-12-24. Full controller + card re-init from our code, GPT parsed (64 partitions, matches Linux), `boot_b` sector 0 = `ANDROID!`. Read-only: no write commands exist in the shim.
4. **XNU to first log line** — sweet stack + ARMv8.0 + 4 KB pages (topaz) + GICv2 + ocean ADT, ramdisk root.
   - ~~4a. **Kernel builds in CI**~~ — done 2026-12-24 ([run 51658129037](https://github.com/MushroomPixels/moto-g7-power-ios/actions/runs/51658129037)). `kernel.development.sweet`, 17.5 MB, Mach-O arm64 (not arm64e), xnu-8796.141.3, topaz@e477291 (216 patches) + ours 2000/2001. Disassembly: no LSE / RCpc / non-hint PAC instructions (one `ldumaxah` match is the SHA-256 `K256` constant table, i.e. data). Getting there on macos-26 / Xcode 26.0.1 took: blanking non-macOS deployment targets on `xcodebuild` lines, unsetting them in libsyscall's mig script (2000), and backporting `IORPC.kernelContent` for Xcode 16+ iig (2001). GitHub often has no macOS arm64 runner free: 3 of 7 runs were cancelled before starting and had to be re-run.
   - 4b. ✅ ocean patches: GICv2 (`xnu/OCEAN-GICV2.md`), virtual timer INTID 20, CPU interface bits for IPIs.
   - 4c. ✅ ocean ADT from `ocean.dtb` (memory minus no-map, CPUs, GIC, timer, framebuffer) and the shim hand-off (load XNU from the ramdisk, jump).
5. **launchd / SpringBoard on ramdisk**, then eMMC root.
6. **Touch, buttons, display power** → usable lock screen.
7. GPU, Wi-Fi, battery, USB networking.

## Lessons so far
- **Never map no-map reserved RAM as Normal memory.** With the shim's first MMU map (all DRAM cacheable) the phone hard-reset at random moments a few seconds in, with no fault: a speculative access into a TZ/hypervisor carve-out (e.g. 0x84300000-0x86800000) is an XPU violation. **Fixed 2026-12-24** (`shim/mmu.c`): the map is built at boot from `/memory` minus every `no-map` child of `/reserved-memory` (8 regions, 167 MB unmapped), framebuffer + ramoops non-cacheable. Host test (`shim/mmu_test.c`) matches Linux's `/proc/iomem` System RAM on all 786,432 pages; on the phone 4 runs × 90 s MMU-on memory soak, 0 resets. XNU's ADT memory map must follow the same rule.
- With caches on, eMMC CMD1 must be paced (10 ms between polls); unpaced it sent ~2000/s and the card never left busy.
- PSCI `SYSTEM_RESET`/`SYSTEM_OFF` are not supported by this firmware; reset = PS_HOLD.
- Gold cores have 16 KB pages, Silver don't.
- The CI kernel is the 16 KB-page build (no `TOPAZ_4K=1`): fine while xnu runs on Gold only (`cpus=1`).
- topaz hard-codes Redmi screen addresses (early console at 0x9c000000, 1080×2400). First XNU boot
  (2026-12-24): shim hand-off fine (photo `device-info/photos/2026-12-24-xnu-boot1-handoff.jpg`),
  then nothing visible, because XNU drew into its own RAM. Patch 2004 retargets it to ocean and mirrors it to pstore.
- Second boot: XNU's stage-0 band appeared (Gold core runs XNU), then a hang before `arm_init`.
  Cause: xnu's physical base must be 32 MB aligned on the 16 KB build (start.s maps with 32 MB
  blocks); 0x91400000 put every kernel VA 20 MB off. Base is now 0x92000000.
- Third boot: XNU reached IOKit (full console, panic + stackshot). SError in `AppleCLCD::start`,
  reading SD685's DSI0 register. Patch 2005 skips SD685 MDP/DSI on ocean; boot-args
  `sweetbattery=0 sweetcpufreq=0 sweetfb_direct=0` keep other default-on SD685 code off.
- **Fourth boot (2026-12-24): XNU boots to the root-device wait** (`Waiting on IOMedia Apple_HFS`),
  no panic. AppleCLCD 720x1520 on the boot framebuffer. Next: a root filesystem.
- Fifth boot: **XNU reads the eMMC** (patch 2006, `rd=emmcroot0 emmcroot=boot_b`): card up after
  3 CMD1, GPT partition 42 `boot_b` at LBA 897024 (matches Linux), sector 0 `ANDROID!`, HFS tried
  it as root (signature 0, expected). Still slow: 1-bit bus, base/16 clock, PIO CMD17.

## Storage decision (2026-12-24)
- The iOS root (iPhone X `iPhone10,3` 16.7.16 20H392, HFS+ image built from the IPSW by
  `tools/mkiosroot-ocean.sh`) lives on the internal eMMC as a **pinned f2fs file**,
  `/data/iosroot.img` (16 GiB), inside an otherwise normal Android `userdata`. Android, adb and
  pstore log reading keep working.
- Why not a partition: Motorola's bootloader rejects a non-stock GPT. A 128-entry table with
  `userdata` shrunk and a new `iosroot` entry was rewritten back to its own 64-entry table at the
  next boot, and the slot switched to `_a` (recovery). `fastboot --set-active=b` recovered it, with
  no data lost. **Don't edit this phone's GPT, and don't use `fastboot -w`.**
- How: `tools/pinfile` (static aarch64) pins and preallocates the file (`F2FS_IOC_SET_PIN_FILE` +
  fallocate) and prints its FIEMAP extents into `build/iosroot.extents`. A pinned file is updated
  in place and never moved by GC, and it sits in a top-level, unencrypted /data directory, so its
  sectors on disk are the image as is. `tools/mkadt_ocean.py` puts the extents in ADT
  `/ocean-emmcroot`, and the XNU eMMC driver (patch 2008) maps root sectors through them.
- Run f2fs urgent GC first (`echo 1 > /sys/fs/f2fs/mmcblk0p64/gc_urgent` for ~1 min, then back to
  0): without it the file came out in 13,635 extents, and with it 58 (driver limit 256).
- Load it with `gzip -1 -c img | adb shell 'gzip -dc | dd of=/data/iosroot.img bs=4M conv=notrunc'`
  (`adb exec-in` passes no stdin here, and toybox dd has no `conv=fsync`). Check by sha256 of the
  raw extents read from `/dev/block/mmcblk0p64`.

## Boots 6-7 (2026-12-24): iOS root mounted, Apple launchd executed
- Boot 6 (read-only): 8-bit HS bus, 58 extents, volume signature `HX`. The HFS mount stopped at the
  journal header write (EROFS from the read-only driver).
- Boot 7 (`emmcrw=1`): eMMC writes work, the root mounts, and **launchd executes**. It was then
  killed: `unexpected SIGKILL of launchd (CS_KILLED) ... namespace 9 code 0xe ... handshake
  structure not initialized`. topaz's userland boot-args (`rootrw=1 unentitled_ios_sim_launch=1
  ignition_level=1 wdt_test=no_user_checkin launchd_unsecure_cache=1`) are now the default in
  `tools/mkboot-xnu.sh`.

## Ground rules
- Every early test is `fastboot boot` (RAM only). Nothing flashed until milestone 5.
- Partition backups are in `backups/` with `SHA256SUMS`; keep a copy off this PC.
- Apple firmware is downloaded by the user from Apple and never committed.
- Code in `refs/` is third-party and unreviewed: read it, don't run its scripts blindly.

## Boots 8-22 (2026-12-24/25): userland, display, live log, SMP
- eMMC: CMD12/CMD13 recovery + re-init (2010), register dump (2011), yielding waits (2012) and a
  final status check after a deadline (2013: "timeouts" were the thread being off the CPU).
- Console: cached shadow copied at vsync (2009); topaz's sampler started from ocean_emmc (2014).
- Live log over USB Ethernet (2015-2018): topaz's sweet_usb.c on ocean's DWC3 (0x07000000,
  QSCRATCH +0xf8800, GCC 0x01800000 USB30 clocks 0x3f0xx). PC: `tools/ocean-usblog.sh` (ufw rule
  for UDP 5140 on the phone's interface). The phone streams its whole 4 MiB console ring when the
  PC asks on UDP 5141.
- `cpus=4` works (Gold 0x100-0x103, GICv2 per-CPU setup from 2002): display on 5 min after boot,
  was 20+ min on one core.
- Hands-free loop (2019, `tools/ocean-boot.sh`): "fastboot" on UDP 5141 or 60 s after a panic
  the kernel drops PS_HOLD. The IMEM restart reason does not survive that reset, so the phone
  comes back in Android; the script continues with adb reboot bootloader.
- Display: with the presented size 1125x2436 CoreAnimation needed the iPhone scaler
  (AppleM2ScalerCSCDriver) for the 720x1520 panel and never swapped. `sweetfb_native=1` presents
  720x1520: backboardd swaps and the copy into the panel works (2020 logs it), but its frames
  are still the boot console (SpringBoard has not drawn).
- Blocker now (decoded with blacktop's ipsw from the IPSW's shared cache): SpringBoard waits on
  lsd; lsd waits for its database to finish seeding, which waits on a reply from cfprefsd
  ("_CFPREFERENCES_IS_WAITING_FOR_USER_CFPREFSD"). usermanagerd also fails
  host_set_multiuser_config_flags (KERN_NOT_SUPPORTED on the macOS-flavoured XNU).

## Boots 23-30 (2026-12-25/26): cfprefsd fixed, lsd seeding is CPU-bound
- Syscall error trace (2021, boot-arg `sweetsyserr=NAMES`; 2022 adds the path): cfprefsd failed
  `mkstemp` with ENOENT forever because the image had no `Preferences/ByHost`.
  `tools/ocean-root-tweaks.py` now creates it for mobile and root; cfprefsd's remaining failures
  are ordinary reads of preferences that do not exist yet.
- lsd then seeds its database (localization prewarm, then registering every built-in app:
  containers, personas, signatures, MobileGestalt), slowly but steadily.
- Load counters (2023: "TOP" lines each sample, eMMC ops/bytes/busy time): the CPU was 97% busy
  and the eMMC nearly idle. ReportCrash took a whole core (corpses of crash-looping daemons),
  fairplayd.H2 and bluetoothd restarted every ~10 s. Boot-arg `sweetnoexec=NAMES` (2023, 2024
  fixes the exit reason) refuses to run them: with
  `sweetnoexec=fairplayd.H2,bluetoothd,ReportCrash` the system is ~70% idle and lsd gets the
  CPU it asks for (~0.4 core, waiting on usermanagerd/containermanagerd in between).
- Unattended runs: `tools/ocean-root-helper.sh` (started once with sudo) creates directories in
  `build/iosroot-next.img` on request; nothing else needs root.
- **Boot 30: SpringBoard drew.** lsd finished seeding about 1 h 45 min after boot (23:25 ->
  01:10). SpringBoard then built its layers, set up the cover sheet (lock screen,
  SBCoverSheetPrimarySlidingViewController), started widget extensions, and backboardd presented
  frames that are no longer the boot console.
- Open: CPU frequency (sweetcpufreq=0 leaves the cores at the bootloader's clock) to cut the
  first-boot seeding time; the fairplayd/bluetoothd jobs (remove from launchd.plist instead of
  refusing each exec); widget extensions crashing.

## Boot 31 and next (2026-12-26): screenshots, CPU clock, Bluetooth, GPU
- **Screenshots over USB** (2025): `tools/ocean-screenshot.py [OUT.png] [--scale N] [--every S]`
  sends "shotN" to UDP 5141; the kernel replies to the request's port with the panel memory as
  RGB (720x1520 panel, half size in ~12 s). Boot 31's first one showed the boot console.
- Crash loops seen in boot 30: CollectionsPoster (lock-screen wallpaper extension) and the
  widget extensions are killed with "extension check-in timeout" (too slow to check in), not
  crashes; "Too many corpses" is the kernel skipping crash copies while ReportCrash is refused.
- **CPU clock** (2026, read-only probe first): SDM632 has no cpufreq-hw. Gold (cluster 1) =
  RCG at 0xb011050 fed by a cluster PLL (0xb016000, not in the DT), voltage from the CPR4
  hardware closed loop at 0xb018000 (corners 1-7 up to 1.8048 GHz / ceiling 1.065 V, APM switch
  at 875 mV, mem-acc). Raising the clock needs the voltage raised first (CPR corner, APM,
  mem-acc) -- never write a voltage above the stock DT ceiling for the corner.
- **Bluetooth**: bluetoothd/BlueTool look for Apple's IOKit transport (`AppleBTHci`,
  `AppleBTMgmt`, `AppleBluetoothModule`; BlueTool also boots Broadcom chips over UART/PCIe).
  Ocean's Bluetooth is inside the WCNSS/Pronto subsystem (pronto@a21b000, firmware "wcnss" from
  the phone's own partition): needs PIL boot through TrustZone (PAS), SMD channels to Pronto, then
  an `AppleBTHci`-compatible service carrying HCI over SMD. Wi-Fi uses the same subsystem.
- **GPU**: Adreno 506 (chipid 0x05000600, up to 725 MHz), behind an ARM SMMU v2
  (kgsl smmu@1c40000), zap shader "a506_zap" (phone's own firmware). ios-topaz draws the UI on
  its Adreno 610 through Mesa freedreno behind CoreAnimation's OpenGL ES renderer, using HackiOS
  code (kernel APSL 2.0, userland MIT: usable with attribution). Freedreno supports a5xx; the
  kernel side needs A506 power (GCC/GDSC, RPM votes), the SMMU, zap + PM4/PFP microcode.
- **Boot 32: the Gold cores ran at 19 MHz.** The read-only probe (2026) measured 19 MHz: ABL
  never clocks the cluster it does not use, so the Gold RCG (0xb011050) still selected XO.
  2027 (`oceangold=800`) moves it to GPLL0 like the downstream driver's boot code (cfg 0x401;
  the Silver RCG reads 0x401 too). Measured 800 MHz afterwards.
- **Boot 34: the iOS lock screen in 5 minutes** (oceangold=800, sweetfb_stayon=1,
  sweetfb_noconsole=1): Apple logo after ~2 min, then the lock screen (clock, date, home
  indicator) drawn by SpringBoard. Red clock and an "rdar:45025538" banner: SpringBoard's
  fallback while the poster (wallpaper) extension fails; date 1969/12/31 (no RTC driver).
  Display-off requests must be ignored (sweetfb_stayon=1) until there is input to wake it.
- Keys (2028): PM8953 PON over SPMI arbiter v2 (version 0x20010000, PON APID 40) and TLMM GPIO
  85 read correctly; presses not tested yet. Touch (2029): QUP3 I2C + Novatek/Ilitek/FocalTech
  probe, not tested yet.
- **Boot 34-37: buttons and touch work.** Power and volume presses reach iOS (a long power
  press opened the "Turn On Siri" sheet). Touch: the panel's Novatek controller answers at I2C
  0x01 (firmware 7, event page 0x11a00); 2030 fixed byte offsets, 2031 reads the ten records in
  one 60-byte transfer (split reads tore). Taps land at the right places; a swipe up on the
  lock screen did not unlock yet (to check: move events, swipe speed at 100 Hz polling).

## Next: Gold cores to 1.8 GHz (DVFS), and the GPU
**DVFS plan** (downstream LineageOS motorola_sdm632 clock-cpu-sdm632.c, clock-pll.c,
cpr4-apss-regulator.c, spm-regulator.c, msm-apm, mem-acc; facts, not code):
- VDD_APC = PM8953 S5+S6 ganged (SPMI SID 1, 0x2000/0x2300), one rail for Silver, Gold and
  CCI (CPR4 threads 0 and 1, votes combined with max). Linux sets it through the CCI SAW4
  (0xb1d2000: VCTL 0x900, PMIC_STS 0xc18); unused since reset on ocean.
- Gold PLL 0xb016000: rate = 19.2 MHz x L (1804.8 MHz = L 94); init USER_CTL |= 9,
  CONFIG_CTL 0x200d4828/6, TEST_CTL 0x1c000000/0x4000; enable BYPASSNL, RESET_N (200 us), lock =
  MODE bit 31, OUTCTRL. Mux 0x501 = PLL/1 (0x401 = GPLL0/1). Park on GPLL0 while relocking.
- Order going up: voltage (via exactly 875 mV and the APM switch APCC at 0xb1112a8 when
  crossing it), then mem-acc (0xb1d1360..70), then the clock. Going down: the reverse.
- Never above the stock DT ceiling for the corner (1401.6 MHz 865 mV, 1804.8 MHz 990 mV), and
  always enough for the Silver and CCI corners too. Open-loop voltages come from fuses
  (0xa4238/0xa4250, speed bin 0xa4124, revision 0xa423c).
- Step 1 (2033, read only): fuses, APM, mem-acc, SAW ID, CPR enable, S5/S6 type/range/vset.

**GPU plan** (Adreno 506, chipid 0x05000600; Mesa 25 freedreno supports it):
- Reusable with attribution: RedwoodGPU.cpp and the userland (eagl, Mesa patches, redwood-drm)
  from HackiOS (APSL 2.0 / MIT); topaz-woa TopazGpuW (BSD-2-Clause-Patent) for patterns.
  topaz-only code (TopazAdreno.cpp, injector, SweetSurface changes) must be written anew;
  Qualcomm firmware never goes into the repo (load a530_pm4/pfp and a506_zap from the phone).
- Never boot ocean with gpu=1: the compiled topaz Adreno 610 driver writes SM6225 addresses.
- Differences from topaz: the GPU SMMU is TrustZone-owned (restore_sec_cfg SCM call, then only
  context bank 0, LPAE); zap PAS 13 needs the crypto clocks voted and a reserved region
  (0x81800000); A5xx CP start (PM4/PFP microcode, ME_INIT dword 6 = 0x0b for A506); GPU on
  VDD_CX (stay <= 200 MHz until there is an RPM CX vote). All RAM is below 4 GiB.
- Milestones: M0 read-only GCC clocks/GDSCs (2034) -> M1 power on, VBIF_VERSION reads, always-on
  counter ticks -> M2 SCM/PAS, zap authenticated -> M3 SMMU CB0 + CP start, NOP IB fence ->
  M4 Mesa triangle into an IOSurface -> M5 CoreAnimation on the GPU -> M6 clocks/IRQ/scanout.

## Boots 38-41 (2026-12-26): 1.4 GHz, and why the lock screen does not react
- 2033 probe: VDD_APC = PM8953 S5/S6 FTS2.5 (type 0x1c, subtype 9, range 0) vset 0x9e =
  870 mV; APM on MX; mem-acc all zero (corner 2); CPR disabled; SAW4 id 0x2018006f.
  Fuses: a4124 0x624, a4238 0x2baebb2c, a423c 0x4610c6, a4250 0x3b8c0b31.
- **Boot 39: Gold at 1401.6 MHz** (2035, `oceangold=1401`, now the default): PLL L 73 locked,
  mux 0x501, measured 1401 MHz, voltage untouched (870 mV >= the 865 mV corner-4 ceiling).
- GPU M0 (2034): gfx3d RCG off (0x80000000), GX GDSC 0x8225801, CX GDSC 0x222801.
- The lock screen does not react: the synthetic swipe (2032, `oceanswipe=S`) reaches the HID
  service cleanly, iOS's display-off request comes ~1 min in (ignored by sweetfb_stayon), and
  only ~21 frames are ever presented (2035 frame counter). SpringBoard's main thread is blocked
  in a synchronous XPC call to mediaserverd (FigRoutingSessionManager long-form video manager);
  refusing mediaserverd stops SpringBoard at the Apple logo. mediaserverd's main thread was
  still in dyld startup after 5 minutes while the eMMC read ~1 GB per 2 minutes.
- Suspect: memory pressure. XNU is given 0x92000000-0xeee00000 (1.45 GB) of ~2.9 GB; the rest
  (0x40000000-0x842fffff, 0xef0c0000-0xffffffff, ...) sits around no-map firmware carve-outs.
  2036 adds "TOP mem" to confirm. Fixes to weigh: free the RAM below the kernel into the VM
  (it must stay out of the physical aperture where carve-outs are), and a faster eMMC (today
  1-bit PIO).
- **Memory was the stall.** The VM page is 16 KB (2038 fixes the TOP mem units). With every
  daemon running, the 1.45 GB filled up (boot 44: 218 MB available, 460 MB compressed, wired
  1.1 GB) and mediaserverd, which SpringBoard waits on, crawled through page faults. Swap stays
  off: vnode_open of the swap file fails with ENOENT both in /private/var/vm (which exists in
  the image) and in /private/var (2039); cause not found yet.
- `oceanlean=1` (2037/2040) refuses ~80 daemons with no use here yet. The data migration needs
  healthd, suggestd and familycircled (removed from the list), and SpringBoard's backlight
  services need biomed (`oceanleanallow=biomed`, now a default). With that, 1.3 GB stays
  available. Since 2104 lean is the kernel's default (`oceanlean=0`: off) and root can extend
  the allow list at run time with `kern.ocean_lean_allow` (dev payload `--leanallow`,
  docs/dev-payload.md).
- **Boot 46: the home screen.** The lock screen kept redrawing (the clock ticked), and the
  synthetic swipe (`oceanswipe=S`) unlocked it: the iOS 16 home screen with Photos, App Store,
  Settings, Search and the dock (Phone, Safari, Messages), about 7 minutes after boot.

## Boots 47-52 (2026-12-26): GPU M1, the Adreno 506 answers
- 2041 refused execs carry OS_REASON_FLAG_NO_CRASH_REPORT: the corpse storm from launchd's
  retries (85,000 in five hours on boot 46) is gone.
- GPU M1 (`oceangpu=1`, bsd/dev/ocean_gpu.c, 2041-2047), what each boot taught:
  - boot 47: CX/GX GDSCs and gfx3d/timer/aon turn on at XO; oxili_ahb and bimc_gfx only report
    running once CX is on (enable them first, check after CX).
  - boot 48: CX first, then those clocks: the phone froze before the live log came up.
  - boot 49: the first GPU register read froze the phone.
  - boot 50: the GX rail's head switch (GFX LDO block 0x185f000, PWRSWITCH_CTRL 0x1c) had
    LDO_CLAMP_IO set (0x80000038). Put in BHS mode as msm_gfx_ldo.c does, it acknowledges
    (status 0x3). The read still reset the phone into Android.
  - boot 51: the GPU SMMU context bank (0x1c48000) read resets it too: the whole block is
    fenced by access control that lives in the collapsed CX domain.
  - **boot 52: SCM MP restore_sec_cfg(18 = GPU, 0) returns 0/0, then the GPU answers:**
    VBIF_VERSION 0x200d0000, RBBM_STATUS 0x1, always-on counter ticking (~19.2 MHz), SMMU CB0
    SCTLR 0 / FSR 0x200. Boot continues normally.
- Order that works: oxili_ahb, bimc_gfx, bimc_gpu -> CX GDSC -> (clocks report on) -> gfx3d RCG
  XO + ROOT_EN -> GFX head switch to BHS mode -> GX clamp off -> GX GDSC -> gfx3d, timer, aon ->
  BHS ack -> restore_sec_cfg(18) -> GPU registers.
- TrustZone (`oceangpu=2`, bsd/dev/ocean_scm.c): PAS init_image/mem_setup/auth_and_reset/
  shutdown/is_supported, MP restore_sec_cfg and iommu_secure_ptbl_size are available; PAS
  peripherals 13 (GPU zap) and 6 (WCNSS) are supported. That opens M2 (zap shader) and the
  WCNSS firmware load for Bluetooth/Wi-Fi.

## Boots 53-60 (2026-12-27): GPU M2, the zap shader through TrustZone
- Firmware: a506_zap.mdt/.b00-.b02 and a530_pm4/pfp copied from the phone's /vendor partitions
  (adb root) into build/firmware (git-ignored); tools/mkadt_ocean.py packs them into the ADT
  node /ocean-firmware. The .b02 file's SHA-256 is in the .mdt hash table.
- Sequence (2048-2054, `oceangpu=3`): crypto clocks (APCS vote 0x1845004 bits 0-2, crypto RCG
  GPLL0/10 = 80 MHz) -> init_image(13, .mdt at 0x81900000) -> mem_setup(13, 0x8f800000, 0x2000)
  -> copy the PT_LOAD segment -> auth_and_reset(13) -> PAS shutdown(13) on failure.
- What the boots taught:
  - mem_setup at 0x81800000 (mainline's zap address) is refused (-2); 0x8f800000, where Android's
    pil-tz loads a506_zap on this phone, is accepted. The size must be 4 KB aligned (0x2000).
  - The "-13 with x1 untouched" answers (boots 54-57, 59) were our bug: an interrupted standard
    SCM call returns x0 = 1, a resume token in x1 and a session value in x6, and must continue
    with x0 = that x1 and x6 = that x6 (Linux __scm_smc_do_quirk). 2054 does that; boot 60 resumed
    once and got real answers throughout.
  - **Open:** auth_and_reset(13) returns -2 (EINVAL_ARG) with x1 = -15, on boots 58 and 60, with
    the segment read back identical and the GPU at 200 MHz. PAS shutdown then returns 0.
- Differences from Android's pil-tz that remain: no RPM bus vote (CRYPTO_CORE0 -> EBI, ib 3.9 GB/s;
  the crypto master sits on PCNOC, which runs), the region is mapped writable in xnu during
  auth (Linux unmaps it), and the GPU is not yet at a CP-ready state when auth runs (kgsl loads
  the zap from a5xx_rb_start, after writing the PM4/PFP instruction bases).

## Boots 61-71 (2026-12-27): the three auth fixes, and M2 done
- Fix 1 (2055): unmap the zap region in xnu before auth_and_reset, as Linux does.
- Fix 2 (2056): put the CP in kgsl's pre-zap state: *_ADDR_MODE_CNTL = 1 (64-bit mode) on the
  CP and the other blocks, and the PM4/PFP instruction bases pointing at the microcode.
- Fix 3 (2058, `oceanrpm=1`): an RPM-SMD client (bsd/dev/ocean_rpm.c) that opens rpm_requests
  in SMEM and sends pil-tz's crypto bus votes ('bw' on the crypto master/slave path) plus the
  pcnoc/snoc/bimc clock votes, checking each ACK.
- Boot 61 (2055 + 2056) reset the phone right after "M2: zap shader next"; the USB log loses its
  last second, so 2057 pauses one second before each step.
- Boot 62 (2057): reset during the CP setup (fix 2), before any zap call. 2058 pauses before
  every register read and write there, to find the access that resets the phone.
- Boot 63 (2058, `oceanrpm=1`): the RPM channel opened in 1 ms and all 10 votes were ACKed; every
  *_ADDR_MODE_CNTL write passed. Boots 63-68 then reset at a different step each time.
- The cause of those resets (and boot 61's) was ours: `ml_io_map()` takes a permanent io_submap
  range, and `ml_io_unmap()` frees it from kernel_map. Every reset fell at such an unmap (microcode,
  metadata, zap region). Fixes: the microcode (2059) and the zap metadata (2060) live in
  `kmem_alloc_contig` memory, cleaned to the PoC; the zap region is mapped with
  `ml_io_map_unmappable()` (2063). Boot 68 (no RPM votes) reset at the same place, so the RPM
  client was not the cause. 2061 dropped the 200 MHz switch; 2062 made the pauses 3 s, because
  the USB log loses the last lines before a reset after a 1 s pause.
- Boot 69 (2063): no reset; auth_and_reset -2 / -15 again with fixes 1-3 in.
- 2064: Linux resumes an interrupted SCM call with x0 = 1 (QCOM_SCM_INTERRUPTED), the original
  x1..x5 and x6 from the previous answer; 2054 used x0 = the returned x1. With that fixed (boot 70),
  init_image is the call that gets interrupted (33 resumes); auth still -2 / -15 at once. Only
  V2_EBUSY (-12) is retried now, as Linux.
- **2065, boot 71: M2 done.** The missing step was the GPU IOMMU secure page table pool that
  Android's IOMMU driver hands TrustZone at probe: MP IOMMU_SECURE_PTBL_SIZE (12/3) answered
  0x21000; IOMMU_SECURE_PTBL_INIT (12/4) took 0x8f000000 + 0x21000 (physical RAM outside xnu's
  DRAM, never mapped). Then auth_and_reset(13) returned 0 / 0: TrustZone accepted the zap shader,
  and iOS kept running.
- Next, M3: SMMU context bank 0, start the CP (CP_ME_CNTL), run a NOP indirect buffer and wait for
  a fence. Whether fixes 2 (CP state) and 3 (RPM votes) were needed for auth is not tested; the
  200 MHz switch reset the phone on boot 65 and needs a look before raising the GPU clock.

## Boots 72-74 (2026-12-27): what M2 needs, and GPU M3 done
- Boot 72 (2066, `oceanzap=7`, no `oceanrpm`): auth_and_reset 0 / 0 with the CP setup, the
  unmap before auth and the RPM votes all left out. **The secure page table pool was the only
  thing auth needed**; fixes 1-3 stay in the code (fix 2 is needed by M3 anyway) and can be
  switched off with `oceanzap`. The same boot switched gfx3d to GPLL0/4 (200 MHz) after auth and
  the GPU kept answering: boot 65's reset was the bad unmap right after the switch, not the clock.
- M3 (2067-2068, `oceangpu=4`), facts from mainline drm/msm a5xx_gpu.c, the a5xx/adreno_pm4
  register XML and downstream kgsl adreno_a5xx.c: the A506 setup registers of a5xx_hw_init, a
  32 KB ring (CP_RB_CNTL 0x0800020c, RPTR read by MMIO), CP_PFP_ME_CNTL = 0, then CP_ME_INIT
  (0x2f, 3, 0x20000000, 0, 0, 0xb, 0, 0), CP_SET_SECURE_MODE 0, PKT4 SCRATCH2 = 0xcafe; then an
  indirect buffer (SCRATCH3 = 0xbeef), CP_MEM_WRITE, CACHE_FLUSH_TS events and CP_WAIT_FOR_IDLE.
  GPU addresses are physical: the SMMU context bank 0 stays disabled and GPU reads and writes
  of xnu memory work. Ring, IB and fences are kmem_alloc_contig memory with cache maintenance.
- Boot 73: ring and IB ran, no faults; the timestamp event (EVENT_WRITE bit 30) writes the 64-bit
  always-on counter 8-byte aligned and had covered both fences.
- **Boot 74: M3 done.** RPTR 32 = WPTR, SCRATCH2 0xcafe, SCRATCH3 0xbeef, MEM_WRITE fence 0x1234,
  CACHE_FLUSH_TS fence 0x5678, GPU timestamp 0x4f215389 (always-on 0x4f24e825 just after),
  RBBM_STATUS 0x1 (idle) after the wait, no CP interrupt, HW fault or SMMU fault; iOS kept running.
- Next (M4): a kernel interface for user space to submit command buffers (ring ownership,
  fences, memory for GPU buffers), then a first triangle with hand-built PM4 or Mesa freedreno
  (turnip/gallium) built for iOS, before anything CoreAnimation-facing. Also open: SMMU
  translation (per-process GPU address spaces) instead of physical addresses, GPU interrupts
  (RBBM IRQ, SPI from the DT), and GPU clocks above 200 MHz (needs the CX vote via RPM).

## Boot 75 (2026-12-27): GPU M4, /dev/oceangpu
- 2069 (`oceangpu=5`, after M3): `ocean_gpu.c` keeps the ring and exports a locked
  `ocean_gpu_submit()` (CP_INDIRECT_BUFFER_PFE, CACHE_FLUSH_TS fence with a sequence number,
  CP_WAIT_FOR_IDLE, fence polled; a timeout logs the CP state and marks the GPU hung).
  `bsd/dev/ocean_gpudev.c` adds `/dev/oceangpu`: root only (0600), one open at a time; ioctls
  INFO, ALLOC/FREE (contiguous zeroed buffers, 16 MB each, 64 MB total), WRITE/READ (copyin /
  copyout with cache maintenance), SUBMIT. Buffers are freed at close. GPU addresses are
  physical (no SMMU yet): a command buffer can reach any RAM, so this is a bring-up tool only.
- Boot 75: the node appeared (major 19) and the kernel self-test (ALLOC, WRITE an IB with a
  CP_MEM_WRITE, SUBMIT, READ, FREE through the ioctl code) passed: seq 1, RBBM_STATUS 0x1, value
  read back.
- `tools/oceangpu/ogpu-test`: a user-space client built without an iOS SDK (raw syscalls, an
  empty libSystem stub for dyld, ad-hoc signed by ld64.lld). `tools/ocean-root-tweaks.py
  --ogpu-test=BIN` installs it with a run-once launchd job. Not run on the phone yet: it needs
  the iOS root image changed and rewritten to `/data/iosroot.img`.
- Installed (2026-12-27): the phone's `/data/iosroot.img` was pulled (`build/iosroot-phone.img`,
  SHA-256 equal to the phone's), copied, and `sudo tools/ocean-ogpu-install.sh` added the client
  with `--ogpu-only`. `tools/ocean-image-sync.py` wrote only the 320 changed 4 KiB blocks
  (16 ranges, 1.25 MiB) back in place; the whole phone file then hashed equal to the copy, and
  the changed ranges read from the raw eMMC extents matched too.
- **Boot 76: M4 done from user space.** launchd ran `ogpu-test` (output to /dev/console reaches
  the USB log): INFO chip 0x5000600 / GMEM 0x22000 / ready, ALLOC at 0x95854000, WRITE, SUBMIT
  (seq 2, RBBM_STATUS 0x1), READ: all 256 dwords written by the CP correct, FREE.
- Next (M5): a first triangle: GMEM/bypass render state, a hand-built PM4 draw with
  pre-compiled shaders (or Mesa freedreno's ir3 compiler run on the PC), into a buffer read
  back and later shown on the panel; then SMMU translation so buffers stop being physical.

## Boot 77 (2026-12-27): GPU M5, the first triangle
- Toolchain (all under git-ignored build/): meson, mako and ninja in a venv (`build/pyenv`), a
  shallow Mesa clone (`build/mesa`, MIT). `tools/oceangpu/build-ir3asm.sh` builds Mesa's ir3
  library with Mesa's own compile flags and links `ir3asm` (ir3 text -> A506 machine code, with
  the register footprint); `ir3-disasm -c 0x05000600` round-trips it.
- Shaders (`tools/oceangpu/shaders/`): the VS makes (-1,-1) (0,1) (1,-1) from the vertex id
  (VFD_CONTROL_1 REGID4VTX = r1.x, no vertex buffers; 3 instructions between dependent ALU ops,
  which hand-written ir3 must schedule itself); the FS writes (1.0, 0.5, 0.0, 1.0) from r0.
- Stream: `tools/oceangpu/gen-tri.py` emits 575 dwords following Mesa's freedreno a5xx sequence
  (fd5_emit_restore, fd5_emit_sysmem_prep, fd5_emit_state / fd5_program_emit, CP_DRAW_INDX_OFFSET
  0x884 / 1 / 3, fd5_emit_sysmem_fini) for sysmem (bypass) rendering into one 256x256 RGBA8
  linear target. Every register is given by name and offset and both are checked against Mesa's
  a5xx.xml. CP_SCRATCH_REG6 marks progress 1..7. The kernel test (2070, `oceangpu=6`) runs it
  through the /dev/oceangpu buffer and submit code.
- **Boot 77: the GPU drew the triangle.** 32768 of 65536 pixels (exactly half) are 0xff0080ff
  (R FF, G 80, B 00, A FF), the rest untouched, apex at the top; RBBM_STATUS 0x1 after. The check
  itself had a wrong mask (2071 fixes it). ogpu-test passed again from user space in the same boot.
- Next: show it on the panel (render into, or copy to, the framebuffer and take a screenshot),
  a user-space version of the triangle, SMMU translation, GPU interrupts, then Mesa's freedreno
  gallium driver built for iOS to replace hand-built streams.
- **Boot 79 (2072): the triangle on the panel.** The same stream, 720x720 with color swap WXYZ
  (Mesa's B8G8R8A8_UNORM), rendered by the GPU straight into the continuous-splash framebuffer the
  display scans out (0x90001000, 720x1520 BGRA, stride 2880; target from row 384 = 0x9010f000).
  The screenshot over USB shows it, orange, apex at row 384. 170112 of 518400 target pixels were
  orange instead of half: the kernel text console was still drawing on this screen and its next
  lines (black-background bands) covered the triangle from about row 960 down, which leaves
  (576/720)^2 x 259200 = ~165900 pixels, matching the count.

## Boot 80 (2026-12-27): GPU SMMU translation (sparse identity map)
- 2073 (`oceansmmu=1`, after M3): context bank 0 of the GPU SMMU translates with a CPU-built
  32-bit LPAE table (4 KB pages, tables made on demand, cleaned to the PoC; leaf PA | 0xe43,
  Normal NC). GPU address == physical address, but only for memory mapped on purpose: ring,
  fence page, PM4/PFP microcode, `/dev/oceangpu` buffers from ALLOC to FREE (unmap +
  TLBIALL/TLBSYNC before the memory is freed) and the panel target of `od_panel_tri` for that
  one draw. Polled terminate mode, SCTLR 0x1127; programming as in docs/gpu-smmu-notes.md.
  `oceansmmu=3` adds a fault test: an IB that CP_MEM_WRITEs into an unmapped kernel page.
- **Boot 80 (`oceangpu=6 oceansmmu=3`): translation on, everything passes.** CB0 SCTLR 0x1127,
  TCR 0x80002000, TTBR0 0x94cf4000, TLB sync ok; 3 tables / 28 pages for the CP's own memory.
  Self-test OK, 256x256 triangle 32768 orange / 32768 untouched, panel triangle 259200 of 518400
  (exactly half this time). Fault test: FSR 0x2 (TF), FAR 0x95da4100 = the unmapped address,
  FSYNR0 0x13 (write), the page unchanged, the mapped write after it landed (0x600d), and the
  self-test passed again: in terminate mode the CP drops the faulting write and carries on.

## Boot 81 (2026-12-27): GPU interrupts
- 2074 (`oceanirq=1`): a small GICv2 SPI table in pexpert/arm/pe_fiq.c
  (`sweet_gicv2_spi_register`: priority 0xa0, CPU 0 as target, level/edge, enable; sleh_irq
  asks `sweet_gicv2_spi_dispatch` first; a source firing 5000 times in a second is masked).
  The GPU takes kgsl_3d0_irq (GIC_SPI 33 = INTID 65: RBBM_INT_0_STATUS read and cleared, AHB
  error source first, CP error details kept) and, with translation on, the SMMU CB0 context
  fault (SPI 225 = INTID 257, SCTLR.CFIE, FSR cleared in the handler, a thread call logs it).
  Submit fences are CACHE_FLUSH_TS with the IRQ bit; ocean_gpu_submit sleeps on them.
- **Boot 81 (`oceangpu=6 oceansmmu=3 oceanirq=1`): both interrupts work.** Both SPIs enabled,
  SCTLR 0x1167; all six submits (self-test, both triangles, fault test, self-test, and
  ogpu-test from user space) completed "signalled by the CACHE_FLUSH_TS interrupt" in 77 us to
  3.7 ms, one GPU interrupt each, no storms. The fault test's write was reported by the SMMU
  interrupt: FSR 0x2, FAR 0x95df0100 (the unmapped address), FSYNR0 0x13 (write), memory unchanged.

## Boot 82 (2026-12-27): GPU hang recovery
- 2075 (`oceanrecover=1`): a submit timeout or error interrupt no longer marks the GPU hung for
  good. `og_recover()` soft-resets it as mainline a5xx_recover / kgsl do (RBBM_SW_RESET_CMD 0x43
  = 1, read back, = 0) and runs the M3 start again (64-bit address mode, PM4/PFP bases with the
  microcode kept, the a5xx_hw_init registers now shared as `og_cp_regs`, ring with WPTR 0,
  interrupt mask, CP_PFP_ME_CNTL = 0, CP_ME_INIT, CP_SET_SECURE_MODE 0, a SCRATCH2 marker). The
  zap shader is not loaded again and was not needed. `oceanrecover=3` runs two broken IBs, each
  followed by the self-test.
- **Boot 82 (`oceangpu=6 oceansmmu=3 oceanirq=1 oceanrecover=3`): both broken IBs recovered.**
  Everything from boots 80/81 passed first. Test 1, CP_WAIT_REG_MEM on a word that never
  matches: timeout after 528 ms (RBBM_STATUS 0x800001c1, CP stuck), soft reset (ME_CNTL back to
  0x303), CP restarted (SCRATCH2 0xcafe0001), then the self-test passed (fence by interrupt). Test
  2, a dword with packet type 0xd: CP_HW_ERROR interrupt (INT_0 0x200) after 28 ms, soft reset,
  restart (0xcafe0002), self-test passed. ogpu-test from user space passed afterwards. The SMMU
  context bank is untouched by the reset (SCTLR stayed 0x1167).
- Open: CP_INTERRUPT_STATUS / CP_HW_FAULT read 0 in the error handler (the cause of the
  CP error is not decoded yet); RBBM_STATUS stays 0x800001c1 after a reset until the next submit.
  All three steps are still behind boot-args; next would be making them the default with
  `oceangpu=6`, per-process GPU address spaces (more context banks or TTBR switching), and
  user-space mapping of buffers.

## Boot 83 (2026-12-27): first CoreAnimation shaders on the Adreno, Metal accepts our device
Kernel 2075, boot-args `oceangpu=6 oceansmmu=1 oceanirq=1 oceanrecover=1 oceanmetal=1`; root image with
ogpu-pipe (M7), mtl-probe and OceanMetal.bundle (installed via tools/ocean-ogpu-install.sh, block sync verified).
- **M7 done:** two air2ir3-compiled QuartzCore pipelinelib pipelines (gradient, textured) rendered on
  the GPU through /dev/oceangpu with SMMU translation and IRQ fences: 1590/1590 and 1779/1779 covered
  pixels, 0 mismatches, max error 1/255 against the LLVM-JIT CPU reference.
- **M6 step 1:** MTLCreateSystemDefaultDevice() is nil without the kernel property (patch 2076 adds it);
  the direct path (dlopen, initWithAcceleratorPort: on the IOAcceleratorES service, MTLAddDevice) works,
  after which MTLCreateSystemDefaultDevice() returns OceanMTLDevice ("Adreno 506 (ocean)"). MTLAddDevice
  only calls featureProfile and maxBufferLength. newCommandQueue / newBuffer are still nil (M6 work).

## Dev payload (2026-12-27): userland tests without a root-image install
- docs/dev-payload.md. `tools/ocean-devpayload.sh` builds a small HFSX image in user space
  (no sudo); `tools/mkboot-xnu.sh --devpayload=IMG` carries it as xnu's RAM disk
  (mkpayload.py `--ramdisk`, ADT `/chosen/memory-map` RAMDisk). xnu makes that /dev/md0 even
  with `rd=emmcroot0` (no kernel change). The one-time loader (`ocean-root-tweaks.py
  --devpayload=build/oceandev/ocean-devload`, launchd job `com.ocean.devpayload`) mounts it
  read-only on /private/var/ocean/dev and runs the jobs in its devpayload.conf;
  `--devpayload-ext=OceanMetal` points /System/Library/Extensions/OceanMetal.bundle into it.
  Checked offline only (fsck, boot image layout, loader on a fake root); first phone boot pending.

## Boot 84 (2026-12-27): Metal finds the driver; error decode, IRQ default, GPU API 2
Kernel 2076-2080 (CI run 52193080329), boot-args `oceangpu=6 oceansmmu=3 oceanrecover=3 oceanmetal=1`.
- **2076:** `SWEET FB: IOAcceleratorES MetalPluginName = OceanMetal`; mtl-probe's first
  MTLCreateSystemDefaultDevice() returns OceanMTLDevice "Adreno 506 (ocean)" without the direct load.
- **2077:** recovery test 1 decodes as "no error, only the CP busy: it is waiting (CP_WAIT_REG_MEM ...)";
  test 2 as "CP opcode error: the PFP did not know packet/opcode 0xd00dfeed" (CP_INT 0x1, read before the
  clear). After each recovery RBBM_STATUS reads 0x1 idle 10 us after ME_INIT + WAIT_FOR_IDLE.
- **2078:** IRQ fences on without oceanirq ("interrupts (default, oceanirq=0 polls)").
- **2080:** API 2 self-test: 4 async submits + fence waits work; ogpu-pipe (old ABI) still passes M7
  and its client close frees cleanly. Framebuffer import self-test returned 45 (ENOTSUP): open.
- SMMU fault test and M5 panel triangle unchanged (pass).

## Boot 85 (2026-12-27): dev payload works; Metal M6, M8 and M9 tests pass on the GPU
Kernel 2081, boot-args `oceangpu=6 oceansmmu=1 oceanmetal=1`, root with the one-time loader
(tools/ocean-devload-install.sh), boot image with a dev payload (driver e7989f0, shader cache,
mtl-probe, ogpu-pipe, ogpu-api2). From now on a driver change needs only a new boot image.
- **Dev payload:** md0 mounted read-only on /private/var/ocean/dev; backboardd and SpringBoard load
  OceanMetal.bundle through the Extensions symlink and back off (device gated to mtl-probe).
- **2081:** framebuffer import works (0x90001000 + 0x42d000); ogpu-api2's client-close lines match its
  leak test (3 buffers freed), but its own PASS line did not appear in the log.
- **M6:** clear 65536/65536, triangle 32768/32768 through Metal objects: PASS.
- **M8:** QuartzCore default.metallib (141 functions) and pipelinelib entries load through
  newLibraryWithURL:/newLibraryWithData:; grad 1590/1590 and tex 1779/1779 through
  newRenderPipelineState + encoder state, 0 mismatches against the M7 reference: PASS.
- **M9:** command-buffer contract (handlers in order, commitAndWaitUntilSubmitted), depth-stencil state,
  IOSurface texture clear 1094400/1094400 (copy path: scattered surface not importable on 2081),
  texture and buffer blits, mipmaps: PASS.

## Boot 86 (2026-12-27): scattered IOSurface imports, surface fence, M10 async driver
Kernel 2082-2086 (CI run 52204801447), boot-args `oceangpu=6 oceansmmu=1 oceanmetal=1`, dev payload with
the M10 driver (13baa25). GPU still at 19.2 MHz (no DVFS yet, see docs/gpu-dvfs.md).
- **2085 self-test:** a 256 KB IOSurface in 16 physical runs imported at GPU 0x10000000, 0 PTEs wrong;
  SUBMIT2 wrote 252/252 words across 63 page boundaries, the swap fence waited 447 us: PASS.
- **K1 in use:** mtl-probe's 720x1520 M9 surface imported zero-copy (1140 pages in 285 runs); M9 clear
  1094400/1094400: PASS. M6, M8 and M9 PASS; ogpu-pipe M7 PASS. Driver reports API 3.
- **M10 timing (200 commits, 19.2 MHz):** clear 582/s legacy, 587/s sync, 1024/s async (0.98 ms per
  frame); grad 802/s legacy, 631/s sync, 1009/s async.
- 2086 allowlist present and off by default (`allowlist off (oceangpuallow=0)`).

## Boot 87 (2026-12-27): Metal compute (M11) and Metal frames on the panel
Kernel 2086, boot-args `oceangpu=6 oceansmmu=1 oceanrecover=1 oceanmetal=1 oceancaswap=1`, dev payload with
the M11/SUBMIT2/fc-fallback driver and ca-swap.
- **M11 compute:** dispatchThreadgroups 1024/1024, non-uniform dispatchThreads 1000/1000 (partial group
  masked by the hardware), threadgroup memory + barrier, texture read/write, sampling: PASS. M6, M8, M9 PASS.
- **ca-swap:** 300 Metal frames rendered into two 720x1520 IOSurfaces and presented through
  IOMobileFramebuffer next to backboardd: PASS, 9.21 fps; GPU 19.1 ms per frame (GPU at 19.2 MHz),
  swap 1.9 ms.
- The shader sweep printed nothing (it writes to stdout without --console).

## Boot 88 (2026-12-27): DVFS probe, first shader sweep on the GPU
Kernel 2087, boot-args as boot 87 plus `oceangpufreq=1` (read-only), sweep run with --console.
- **Probe:** gfx3d RCG on XO (19.2 MHz), GPLL3 off, GPLL6 locked, GX/CX GDSC on, TSENS 15 = 36.6 C valid.
- **Sweep:** 459 run, 108 PASS, 351 FAIL, 0 HANG. Coverage right in every test; values wrong mostly in
  texture-sampling shaders (linear 164/176, deriv 69/76, fbfetch 102/162 fail; flat, vertex_id, vs_ssbo
  all pass). M7's textured pipeline still passes, so the sweep's texture setup or reference is suspect:
  being debugged.

## Boots 89-92 (2026-12-27/28): GPU at 400 MHz, shader sweep 401/459
- **Boot 89 (2087, `oceangpufreq=2 oceanrpm=1`):** DVFS sweep 19.2 -> 133.3 -> 200 -> 320 -> 400 MHz and back:
  every level measured within 0.02 % of the table (ALWAYS_COUNT vs always-on), every CX/BIMC vote ACKed,
  M4 self-test + 50 triangles at each level, TSENS 15 about 36 C throughout.
- **Boot 90 (`oceangpufreq=304`):** 400 MHz held, 35-37 C. mtl-probe/ca-swap ran (1217 and 300 submits) but
  lost every output line after the first: a /dev/console descriptor opened early can lose later writes;
  fixed in a322d1b (reopen per line, like the bundle's om_log).
- **Boot 91:** launchd never started com.ocean.devpayload (no payload jobs); not reproduced in boot 92.
- **Boot 92 (400 MHz, driver/cache/sweep from 30f89f7):**
  - shader sweep 401 PASS / 58 FAIL / 0 HANG (boot 88: 108 PASS) after the texture pitch, helper pixel and
    two-fb-read fixes (0ec9a15) and constexpr samplers (5d50ebd);
  - mtl-probe M6, M8, M9, M10 timing, drawable PASS; M11 apl_fast FAIL (pixel-coordinate constexpr sampler
    returns 0, same family as the failing asg_* sweep shaders);
  - ca-swap: full-screen Metal frame 4.3 ms GPU (19.1 ms at 19.2 MHz), 5.6 ms render; 9.47 fps only because
    the display holds the shown surface ~98 ms (default sweetfb_hz).

## Boots 93-94 (2026-12-28): backboardd's CoreAnimation runs on our Metal driver (first frame aborts)
Kernel 2087, M9 payload (docs/m9-bringup.md), boot-args `oceangpu=6 oceansmmu=1 oceanrecover=1 oceanmetal=1
oceangpuallow=1 oceangpufreq=304 oceanrpm=1 sweetfb_hz=60 sweetfps=1`.
- **Boot 93:** the gold CPU PLL was refused (S5 readback returned 0 with a clean status), the boot ran ~22 s
  slower and launchd never started the payload loader (same in boot 91). Patch 2090 makes the SPMI reads
  checked and retried (CI 52244040581; not yet booted).
- **Boot 94 (gold PLL fine):** loader injected the CA options and restarted backboardd (pid 114) WITH the
  library; crash guard armed; Metal registered OceanMTLDevice in backboardd; QuartzCore created its command
  queue, compiled its pipelines from our cache (downsample/blur/clear/home affordance ...), loaded
  HDRProcessing's library, wrapped its 720x1520 swap IOSurface and began its first frame (command buffer,
  enqueue, render encoder, setViewport:), then aborted (SIGABRT) - twice. On the third start the guard
  disabled the device and CA rendered in software, as designed. Also seen: an RGBA16F mipmapped render
  target refused by the PM4 path, texture format 550 unsupported, first GPU open before /dev/oceangpu existed.
  Being debugged (symbolicated backtrace, missing formats).

## Boots 95-96 (2026-12-28): S5 readback fixed, sweep 435/459, the status bar is back
- **2090:** Gold PLL locked with "S5 readback try 1 of 8, 0 read errors" in both boots.
- **Boot 95:** M11 apl_fast PASS (constexpr sampler slot fix, 2efacfe).
- **Boot 96** (`oceanleanallow=biomed,duetexpertd`, payload writes com.apple.UIKit.plist with
  UIStatusBarVisualProviderClassName = _UIStatusBarVisualProvider_LegacyPhone via ocean-putfile):
  - the normal status bar (carrier, time, battery) replaces the red rdar:45025538 fallback bar;
  - shader sweep 435 PASS / 24 FAIL / 0 HANG; mtl-probe M6, M8, M9, M11 PASS;
  - duetexpertd runs and CollectionsPoster starts once, but no poster surfaces: wallpaper still black;
  - UI still oversized (720 px panel at @3x = 240 pt). docs/display-scaling.md: ADT display-scale 2
    (360x760 pt, 1:1), MobileGestalt cache moved aside once (root change, awaiting OK), status bar
    override `_UIStatusBarVisualProvider_Split1125` (payload `--uikit-prefs`).

## Boots 97-102 (2026-12-28): backboardd composites on the GPU without crashing; @2x; sweep 453/458
- **Boot 97:** the crash guard counted boot 94's failures (kern.boottime is the same every boot: no RTC);
  now keyed on kern.bootsessionuuid (cd135ba).
- **Boot 98:** CA's generic pipeline builds (flag 0x100000 fix, 54f9767); next abort: nil from the null
  sink for -formattedDescription: inside an NSArray literal (CA logs pipeline descriptors) - fixed dad697b.
- **Boot 99:** ocean-putfile wrote the split status bar preference and moved the MobileGestalt cache aside.
- **Boot 100:** backboardd runs CoreAnimation on OceanMetal: generic pipelines, frames of 4 draws completed,
  "guard: cleared after 30 commits" - but the panel stayed black: commitAndWaitUntilSubmitted returned
  early, SwapEnd's 100 ms wait ran out on >100 ms generic-shader frames and showed empty, fresh surfaces;
  plus 620 SMMU faults from the fb-fetch barrier's timestamp write to address 0. Fixed 21c6d7c.
- **Boot 101:** UI at @2x (360x760 pt, 1:1 pixels), iPhone X split status bar around the notch.
  mtl-probe aborted on its first retire: completion thread free()d an inline segment list (fixed a9e4cb3).
- **Boot 102:** shader sweep 453 PASS / 5 FAIL / 0 HANG of 458 (round 3: sweep input/reference bugs).

## Boots 103-104 (2026-12-28): the iOS lock screen composited on the Adreno (M9)
- **Boot 103 (mtl-probe, driver a9e4cb3):** M6/M8/M9/M11, drawable, CA first frame, RGBA16F level, BGR5A1,
  nil attachment PASS; M10 clear async 2151 commits/s. CA-shaped timing: 50 image layers into 720x1520
  in 11.1 ms (GPU 7.0, encode 3.9, commit 1.9), 9.8 ms pipelined - but the specialised image-layer
  pipeline output is black (bug, being fixed). Two-plane 420f IOSurfaces report bytesPerRow 0 per plane
  (kernel SweetSurface; being fixed). Single-plane surface sampling PASS.
- **Boot 104 (M9 payload, 21c6d7c swap wait + OCEANMETAL_DUMP):** backboardd composites the lock screen on
  the GPU through OceanMetal: guard cleared after 30 commits, frames complete (4 draws, generic shader,
  ~97 ms per frame), GPU readbacks of the swap surfaces contain the clock/date, and the panel shows the
  lock screen (white clock, date, battery, camera button, home indicator) at @2x. No wallpaper (poster).

## Boots 105-108 (2026-12-28): specialised shaders, and backboardd stops after ~18 frames
- **105-107 (--m9-specialised):** CA uses the specialised shaders; logged fc-miss sets (8, then 17 total)
  added to the cache (1360 entries); first measured frame 86 ms -> 52 ms; boot 107 no misses.
- **108 (kernel 2091, oceanswipe=480):** three synthetic swipes, but no new frames: backboardd committed
  only 18 frames in the whole boot. The lock screen clock is frozen at 4:03 in boots 104/107/108 (the
  clock starts at 16:00 every boot): with backboardd on the GPU, CA stops rendering after its first
  ~18 frames and the panel keeps the last one. Boot 104's "lock screen on the GPU" is that frozen frame.
  Suspect: CA waits for a frame-done / surface-free signal (handlers, IOMFB swap-complete, IOSurface
  in-use) that never arrives. Being debugged.

## Boots 109-114 (2026-12-28): live iOS UI composited on the GPU
- **109:** wallpaper test with more daemons allowed (contextstored, triald, sleepd ...): duetexpertd gets
  further (9 keybag calls) but PosterBoard still never requests the drawing instance.
- **110-111 (mtl-probe):** CPU encode per 50-layer frame 3.9 -> 1.16 ms (om_note dladdr removed);
  420f planes import zero-copy with 2091; specialised image layer and YCbCr planes sample 0 through the
  indirect texture table (16-byte aligned table; fixed 9edd9fd, not yet re-tested); mtl-probe's own
  over-release of autoreleased command buffers fixed (fd881f7).
- **112 (kernel 2082-2097):** panic on the first /dev/oceangpu close: 2096 freed per-client page tables
  at their phystokv aliases (fixed in 2100, pushed). **113:** oceangpuiso=0 avoids it, but 2097 then
  refuses non-root backboardd (needs isolation or oceangpuallow bit 2).
- **114 (2097 kernel, oceangpuiso=0, oceangpuallow=5):** backboardd composites on the GPU and the UI stays
  live: the lock screen clock advances (4:04 -> 4:05). The 2093 leak fix works: "census: 12 surfaces
  alive (134 made, 122 freed), 47 MB" flat (boot 108: +1.2 GB). Frame stats: GPU 11.8 ms avg (max 33),
  encode 6.6 ms, submit 2.7 ms, 7 draws per frame. CA still makes a new surface for most frames.

## Boot 115 (2026-12-28): GPU isolation on; UI scenario finds the lag sources
Kernel 2082-2101 (2100 page-table free fix, 2101 build fix), default oceangpuiso, oceangpuallow=1,
measurement payload (no per-frame dump/wait, stats every 2 s).
- 2100 works: the loader's client gets its own GPU page table and "client table 1 freed"; backboardd
  opens through the hardened allowlist (platform binary at /usr/libexec/backboardd).
- 2098: the KTD3136 at I2C 0x36 did not answer (no writes): display sleep falls back to a black frame.
- tools/ocean-ui.py run (device-info/ui-runs/20261228-073022): lock screen, unlock and home screen render on
  the GPU (25-37 fps, GPU 11-19 ms/frame avg); Control Center, Notification Center, Settings and the
  keyboard stay BLACK: every frame fails with "command buffer full" (~75 draws/frame overflow the fixed
  per-command-buffer stream). Kernel SWEET FPS: most frames late, gaps of 250-466 ms. CA still creates a
  new swap surface for most frames (freed now). Agents on: growable command buffers, frame pacing,
  blur/material GPU cost, surface reuse.

## Flashlight (2026-12-28, not booted yet): torch on the PMI632 flash LED
Kernel 2120 (SPMI channel write) + 2121 (bsd/dev/ocean_torch.c, kern.ocean_torch), ocean-torch.dylib
in mediaserverd (dev payload --torch), ADT /product/camera "flash" for boot-arg oceantorch=N.
docs/flashlight.md: hardware facts (SID 3 0xd300 LED1, stock torch 200/300/500 mA), the iOS path
(AVFlashlight -> FigXPC com.apple.coremedia.flashlight -> FigFlashlight -> ISP capture stream, so no
small IOKit service fits), the design (cap 100 mA default, 200 mA ceiling, auto-off), and the boot test
(`oceantorch=1 oceantorchtest=1 oceantorchto=60`, 47 bytes; Control Center from the second boot).

## Boots 155-156 (2026-12-29): Gold cores at 1.8 GHz (xnu 2155)
- 2155 (`oceangold=1555|1804`) raises VDD_APC (PM8953 S5, apps-owned SPMI channel, 2120's write) in
  5 mV steps to the stock DT ceiling of the Gold corner (1555.2 MHz 920 mV, 1804.8 MHz 990 mV; 990 is
  a hard limit in the code), stopping at 875 mV to move the APM to APCC, then starts the PLL. A
  thermal thread (TSENS 5-8) parks Gold on GPLL0 above 85 C.
- Boot 155: `VDD_APC 870 -> 920 mV (STEP_CTRL 0x8c = 1200 uV/us), APM sts 0x303 (APCC)`, PLL L 81
  locked, measured 1555 MHz, peak 49.4 C. Boot 156: 870 -> 990 mV, L 94, measured 1804 MHz, peak
  54.3 C over both UI scenarios, no crash, never parked.
- UI fps per step (default scenario, luma boost off): 1401 MHz (boot 154) 30.8 29.6 20.8 26.5 41.1
  32.7 27.1 30.1; 1555 MHz 34.0 35.6 15.9 25.3 42.4 31.1 33.2 27.3; 1804 MHz 31.5 38.2 23.0 27.3
  43.3 38.6 31.4 34.3 (mean 29.9 -> 33.5). GPU exec is again 21-28 ms on most steps: the GPU is
  back in the critical path. `oceangold=1804` is used for test boots; tools/mkboot-xnu.sh keeps 1401.
- All 8 cores need the 4 KB-page kernel (Silver has no 16 KB granule): docs/eight-cores.md (agent).

## DDR / BIMC clock (xnu 2175-2176, not booted yet)
Details: docs/60fps-plan.md §11.
- **Votes today.** At 560-725 MHz the GPU already votes the stock grp3d top vector: ib 7449.6 MB/s,
  clk2 931200 kHz. Boot 156 logged it as ACKed. That vector is the stock ceiling, so the 650 MHz hold
  cannot vote higher. The **real** DDR rate is unknown:
  - XNU never sends the RPM clock-scaling enable that Linux sends (clk0 id 2 `Enab`);
  - nothing on the apps side had ever measured a bus clock.
- **2175, `oceanbus=1`.** Measures bimc, gcc_bimc_gpu/gfx, snoc, sysmmnoc and pcnoc with the GCC debug
  mux counter. A one-time probe switches the GPU's vote between vectors 3 and 10 and says whether the
  RPM follows it. After that: 10 s reports and one report per level change. Every apps BIMC vote is
  clamped to 931.2 MHz.
- **2176, `oceanbus=2` / `=3`.** The GPU levels' bus vector goes one stock step up, or to the DT's
  bus-max. This changes only 510 MHz and below (governor only). A NACK returns to stock for the boot.
- **Boot A.** Boot 156's args plus `oceanbus=1`. Read the `OCEAN BUS: probe:` verdict and the
  `OCEAN BUS: GPU level 1: bimc ...` lines:
  - "follows" (bimc ≈ 931.2): the DDR is already at the stock top, and the fps work is fewer bytes
    (tiled target, GMEM, mipmaps);
  - "does NOT follow": the RPM scaling enable with keep-alive votes is the next (separate) change.
  - Stop on `?` measurements, any RPM NACK, or display / USB / eMMC errors after the probe.

## Boots 163-164 (2026-12-29): fixed Wi-Fi/BT addresses; 4 KB kernel thread starvation

- **163** (16 KB out-2155, 1804 MHz, ADT with `/chosen mac-address-wifi0` / `mac-address-bluetooth0`,
  commit 96a0927; log live-20261229-090823): UI works, 0 backboardd crashes, 25-34 fps, peak 50 C.
- **164** (4 KB out-4k-52475614653, cpus=4; log live-20261229-091649): the MobileGestalt UDID wait is
  gone, but the UI still never draws. lsd t0 blocks in dispatch_sync on _LSPreferences' queue;
  SpringBoard waits for backboardd. The sampler shows SpringBoard and lsd with only 2 threads each
  (14 and up to 5 on the 16 KB kernel): new pthread/workqueue threads are not being created on the 4 KB
  kernel. Kernel fix being written (patches 2163+, docs/eight-cores.md).
- **165** (16 KB out-2176 = 2175-2176, `oceanbus=1`; log live-20261229-093432): the DDR already runs at
  the stock top: bimc 931.2 MHz as the boot left it, gcc_bimc_gpu 465.6, snoc 200, sysmmnoc 320, pcnoc 100.
  The RPM does not follow the apps' clk2 vote (bimc stays 931.2 at a 492 MHz vote), so the bootloader
  leaves BIMC at max. No NACKs, UI fine (22-59 fps). Bandwidth cannot be raised: the fps work is fewer bytes.

## Boots 166-168 (2026-12-29): perf round (xnu 2170, OceanMetal tiled / GMEM-small / fb-overlap / API 5)

- **166**: kernel out-2170 (2170 + 2175-2176) but a stale OceanMetal build (build/oceanmetal is not rebuilt
  by the payload script; build/boot-ui.sh now runs tools/oceanmetal/build.sh first). UI as before.
- **167** (out-2170 + driver from main; log live-20261229-095519): no crash. fps 34,35,12,18,48,34,27,35 /
  switcher 37,30,45,37,34. GPU-only hints on ~0.5 SUBMIT2 entries per frame. `frames3:` shows 0 blocked
  waitUntilCompleted and 0.03 texture waits per frame, so `M9_RESYNC=0` (item 4) would gain ~nothing: not booted.
  mtl-probe: fb fetch overlap PASS (no measurable GPU gain, 5.56 vs 5.36 ms); GMEM small PASS;
  **tiled target FAIL** (tiled 2-3x faster: opaque 24.9 -> 11.5 ms, source-over 20.7 -> 7.7 ms, but only the
  first 196608 = 768x256 pixels match) and **tiled scanout FAIL** (same 196608 on the clear frame). Agent fixing.
- **168** (167 + `OCEANMETAL_GMEM_SMALL=2`; log live-20261229-100330): no fps gain, and Control Center tiles
  are clipped with a stale strip at the top. Stays off; sent back to the agent.

## Boots 169-173 (2026-12-29): tiled layout dead end, GMEM-small fixed, GPU panel copy, luma boost off

- **169**: GMEM-small DontCare/mip cases PASS (GMEM ~10 % faster on small targets: 1.0 vs 0.9 ms; the
  boot-167 "much faster" reading was a misread of glued numbers). Tiled-layout baseline broken by a probe bug
  (texture matrix identity: every pixel sampled row 0; also fixed image filter nearest / TILED update).
- **170** (`OCEANMETAL_GMEM_SMALL=2` with the DontCare-as-Load fix): Control Center correct again; fps as 167. Off.
- **171**: draws (RB) write a different TILE5_3 layout than the 2D engine / TP (x1..x16 swapped with the
  64-row band bits); with the correct pattern tiling is only ~10 % faster per full-screen pass.
- **172** (`oceanfbgpu=1`): GPU panel copy self-test 0 wrong; copy 1.7 ms GPU, SwapEnd 0.14 ms CPU; fps
  28.7 29.7 17.8 28.3 46.4 38.5 30.4 32.8 / 36.0 42.6 32.2 41.7 (slightly up). Now default in build/boot-ui.sh.
- **173** (172 + `OCEANMETAL_LUMA_BOOST=0`): backboardd GPU exec mean 16.7 -> 13.9 ms; fps 38.5 40.2 16.7
  25.4 46.4 34.7 31.2 31.3 / 40.3 31.2 46.6 34.4 38.0. RB COLOR_TILE_MODE 1/2/3 all fail: tiled render
  targets don't work on this GPU in sysmem, tiled scanout stays off (dead end).
- Home wallpaper still shows black tile blocks on every boot (not caused by these options).
- **174** (4 KB kernel out-4k-2164 = 2163 cluster-type P + 2164 workq width log, cpus=4; log
  live-20261229-110138): **the 4 KB kernel reaches the UI.** `cluster 0 type=P`, `OCEAN WQ: cpus=4 max
  parallelism 4 4 4 4 4 4`, SpringBoard 15 threads; fps 36 39 16 26 44 36 41 30 32 / 30 41 31 37; 3 one-off
  `OCEAN WQ: ... failed` lines (pipelined kr=3 stack, extensionkitservice / CollectionsPoster kr=5).
- **175** (same, `OCEAN_EIGHT_CORES=1`; log live-20261229-110959): **8/8 CPUs up**, Gold P + Silver E,
  `max parallelism 8 8 8 8 4 4`, UI works, no crash; but Silver runs at 19.2 MHz (c1 mux src 0 = XO) so fps
  fell to 12.5 19 23 34 26 29 / 37 25 38. Silver clock setup: agent (patch 2165+).
- **176** (16 KB out-2170, `OCEANMETAL_VP_CACHE=1 OCEANMETAL_SEED_SKIP=1`, driver a12c942; log
  live-20261229-111851): commit 1.07 ms (was 1.3-2.8), draw 52.8 us (pre 13.6, emitter 16.6, post 11.3),
  encode 6.08 ms; viewport cache PASS; fps 39 30 17 30 45 34 38 29 40 / 37 35 44 32 38. Both now default in
  build/boot-ui.sh.
- **177** (out-2181 = 2170 + 2175-2176 + 2180-2181, `oceanfb_depth=2`; log live-20261229-113756): depth=2
  works (`SWEET FPS2: SwapWait newest ... 53 at once`), but the phone hung during mtl-probe's GMEM tests
  (log stops at line 5852, USB gone, back in Android by itself ~2 min later, no fastboot = no panic path).
  Sent back to the frame-pacing agent.
- **178** (out-2170, driver 7d6e272; log live-20261229-114536): no hang; draw 43.5 us (from 52.8), om_note
  fast 262.8 of 262.8, commit 1.05 ms; fps 37 30 25 26 45 39 31 33 / 38 30 46 30 37. AegirPoster (a wallpaper
  poster without Metal) crashed 20 times in an uncaught exception: it was not started on earlier boots.

## Boots 179-182: the 4 KB kernel hang is 2180-2181 (2026-12-29)
- **179** (4k, 2165 v1 + 2180-2181, 8 cores, default `oceansilver=park`): hung before USB (no
  enumeration, no log); needed a force restart. 2165 v2 (51171e0) made all Silver work deferred and opt-in.
- **180** (4k run 52579328767 = 2165 v2 + 2180-2182, 8 cores, no `oceansilver`): hung before USB the
  same way, so 2165 is not the cause (its no-argument path does nothing).
- **181** (4k out-4k-2164 = boot 175's kernel, 8 cores; log live-20261229-175542): boots, P+E
  clusters, WQ 8 8 8 8 4 4, 0 backboardd crashes, switcher 31-42 fps. 8-core boot is reproducible.
- **182** (4k bisect branch `bisect/4k-no2180`, run 52623468027 = 2165 v2 without 2180-2182, 8 cores;
  log live-20261229-180426): boots like 181, fps 30-42. **So 2180-2181 hang the 4 KB kernel before
  USB** (they booted on 16 KB in boot 177). Until fixed, 4k kernels must leave them out.
- Luma boost is now off by default (d32e143, user's choice); `OCEANMETAL_LUMA_BOOST=1` restores it.
