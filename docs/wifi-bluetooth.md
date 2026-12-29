# Wi-Fi and Bluetooth on ocean

Status (2026-12-28): research done, step 1 (firmware boot + SMD channels) written as kernel
patch 2110, **not booted yet**. Nothing is handed to iOS yet.

Sources: the phone's own DT (`device-info/ocean.dts`), `getprop.txt`, `kernel-config.txt`, the
firmware files' ELF headers, the iPhone X ADT (`build/ipsw-x/d22ap.adt`) and strings in the iOS
16.7 root image, plus Linux (mainline `qcom_wcnss.c`, `qcom_wcnss_iris.c`, `qcom_smd.c`,
`smp2p.c`, `qcom_smem.c`, `wcnss_ctrl.c`, `btqcomsmd.c`, `wcn36xx`, `pinctrl-msm8953.c`,
`msm8953.dtsi`) **used for facts only**: Linux is GPL, so none of its code is copied.

## 1. The hardware

| | ocean | where it comes from |
|---|---|---|
| Subsystem | **WCNSS, Pronto v3 core** inside the SDM632, an ARM core that runs its own firmware and does Wi-Fi MAC, Bluetooth controller and FM | DT `qcom,pronto@a21b000` (`qcom,pil-tz-generic`, `qcom,pas-id = 6`, `firmware-name "wcnss"`), `qcom,wcnss-wlan@a000000` (`qcom,is-pronto-v3`, `qcom,has-pronto-hw`); kernel config `CONFIG_WCNSS_CORE_PRONTO`, `CONFIG_PRONTO_WLAN`, `CONFIG_PRIMA_WLAN_*` (the prima/pronto Wi-Fi driver) |
| RF chip | **external IRIS chip, a WCN36xx**, on a 5-wire bus (GPIO 76-80, functions `wcss_wlan2/1/0`, `wcss_wlan` x2) | DT `qcom,iris-*` supplies, pinctrl `wcnss_pmux_5wire` |
| Which WCN36xx | **not confirmed.** The DT's IRIS voltages (vddxo 1.8 V, vddrfa 1.3 V, vddpa 3.3 V, vdddig 1.8 V) match WCN3620, WCN3660B and WCN3680 in Linux's table, not plain WCN3660. WCN3620 is 2.4 GHz only and runs its XO at 19.2 MHz; WCN3660B/3680 are dual-band with a 48 MHz XO. The DT has `qcom,has-autodetect-xo` (the downstream driver reads the mode from the chip). Needs an Android read (section 7) | |
| Wi-Fi data path | not SMD: the **DXE DMA engine** at 0x0a000000 (`wcnss_mmio`, 0x280000), TX/RX interrupts SPI 145/146 | DT `qcom,wcnss-wlan` reg/interrupts; mainline `wcn36xx` |
| Wi-Fi control | SMD channel **WLAN_CTRL** (the wcn36xx "HAL" messages: start, scan, join, keys, ...) and **WCNSS_CTRL** (version, NV download, calibration) | mainline msm8953.dtsi `wcnss_ctrl` (`qcom,smd-channels = "WCNSS_CTRL"`), `wcn36xx` |
| Bluetooth | HCI inside the same firmware, over SMD: **APPS_RIVA_BT_CMD** (commands out, events in) and **APPS_RIVA_BT_ACL** (ACL data), raw HCI without the H4 type byte | DT `qcom,smdtty` ports `APPS_RIVA_BT_CMD/ACL`; mainline `btqcomsmd`; kernel config `CONFIG_MSM_BT_POWER`. (`CONFIG_BTFM_SLIM_WCN3990` is also set, but nothing in the DT uses it) |
| FM | APPS_FM (smdtty) | not planned |
| Addresses | `ro.boot.wifimacaddr` holds two Wi-Fi MACs from the bootloader (Motorola utags). The BT address comes from the firmware/NV or `persist` | getprop; the values are in git-ignored dumps only |

### Interrupts, doorbells, shared memory

| | value |
|---|---|
| SMD edge | 6 (APPS-WCNSS), remote host/pid 4; interrupt from WCNSS: SPI 142; doorbell to it: APCS IPC 0x0b011008 bit 17 |
| SMP2P | APPS -> WCNSS item 431, WCNSS -> APPS item 451; interrupt SPI 143, doorbell bit 18. Entries "master-kernel" (out: bit 0 = stop) and "slave-kernel" (in: bit 0 fatal, 1 ready, 2 handover, 3 stop-ack) |
| SMSM | edge 6, SPI 144, bit 19 (wlan tx-enable / tx-rings-empty states) |
| Watchdog | SPI 149 (`qcom,pronto` interrupts) |
| Crash reason | SMEM item 422 |
| SMEM | 0x86300000, 1 MB (DT `qcom,smem`). Channel tables 13 (info 14 + cid, FIFO 338 + cid) and 266 (138 + cid, 202 + cid) |

## 2. How it is powered and booted

The order of mainline `qcom_wcnss.c` `wcnss_start`, with ocean's values (the stock DT's; never
anything higher):

1. **Power domains / rails** (RPM over SMD, `bsd/dev/ocean_rpm.c`):
   - VDD_MX = pm8953 S7 level (`smpa` 7, key `vlvl`), DT `qcom,vddmx-voltage-level` nominal 0x180;
   - VDD_CX = pm8953 S2 level (`smpa` 2), DT nominal 0x100 (NOM; `ocean_rpm_cx_level` floor);
   - VDD_PX = pm8953 L5 1.8 V (also IRIS vdddig);
   - IRIS: vddxo = L7 1.8 V (also `vdd_pronto_pll`, 18 mA, the PIL proxy vote), vddrfa = L19
     1.3 V / 100 mA, vddpa = L9 3.3 V / 515 mA, vdddig = L5 / 10 mA. RPM `ldoa` N, keys `uv`,
     `ma`, `swen`.
2. **IRIS XO clock**: RF_CLK2 (RPM `clka` 5, key `Enab`) in mainline msm8953 (the downstream DT
   names it `rf_clk` in a clock hash that is not readable).
3. **Pins**: GPIO 76-80 to function 1, 6 mA, pull-up (TLMM CFG = 0x87).
4. **PMU** (Pronto PMU 0x0a21b000): SPARE (+0x1088) bit 25 "NV will be downloaded"; then the IRIS
   XO setup in CFG (+0x1004): `0`, `GC_BUS_MUX_SEL_TOP(5) | IRIS_XO_EN(4)`, XO_MODE (bits 2:1, 0 =
   19.2 MHz, 3 = 48 MHz), IRIS_RESET(7) until RESET_STS(8) clears, clear reset, IRIS_XO_CFG(3)
   until XO_CFG_STS(6) clears, clear MUX_SEL_TOP and XO_CFG, wait 20 ms.
5. **PIL through TrustZone** (PAS 6; `bsd/dev/ocean_scm.c` already has the calls and the
   interrupted-call resume): crypto clocks on (as for the GPU zap), `init_image(6, metadata)`,
   `mem_setup(6, 0x8e700000, size)`, copy the segments, unmap, `auth_and_reset(6)`.
6. **Wait for "ready"** (SMP2P slave-kernel bit 1, up to 5 s in Linux). Mainline drops its votes
   afterwards: from the handover on, the firmware votes for its own rails through the RPM.
7. **WCNSS_CTRL**: VERSION_REQ (0x01000000) -> VERSION_RESP (major, minor, version, revision);
   then the NV image `WCNSS_qcom_wlan_nv.bin` in 3 KB fragments (DOWNLOAD_NV_REQ 0x01000002);
   Wi-Fi does not start without it. Bluetooth does not need it (to be confirmed on the phone).
8. **WLAN_CTRL** / DXE for Wi-Fi; APPS_RIVA_BT_* for Bluetooth.

### The firmware, from the phone

`wcnss.mdt` + `wcnss.b00`...`b12` (no `b03`, `b05`, `b07`, `b08`: those segments have no file
data) live in the phone's **modem partition** (`modem_a/_b`, FAT, mounted by Android at
`/vendor/firmware_mnt`, files under `image/`). They are already copied to `build/firmware/`
(git-ignored) next to the GPU zap. The NV file (`WCNSS_qcom_wlan_nv.bin`, usually in
`/vendor/firmware/wlan/prima/`) and `WCNSS_qcom_cfg.ini` are **not** copied yet (section 7).
Nothing of it is ever committed: `tools/mkadt_ocean.py` packs the files into the ADT node
`/ocean-firmware` at image build time when `OCEAN_FW_WCNSS=1` is set (4.2 MB more ADT), and the
kernel reads them from there, as it does for the zap shader. Reading the FAT partition from the
eMMC at runtime would also work but needs a FAT reader in the kernel; not worth it for now.

ELF facts (from the headers only): 32-bit ARM, entry 0x8e601920, 13 program headers, the hash
segment (ph 1, 0x1ac8 bytes) follows the headers inside the .mdt (7324 bytes = metadata for
`init_image` as is), loadable segments relocatable (flag bit 27), linked at 0x8e600000-0x8ec57000
(0x657000 bytes). The DT region `wcnss_fw_region` is 0x8e700000 + 0x700000 (no-map; below xnu's
DRAM at 0x92000000), so the image is relocated by +0x100000 (to be checked against Android's
pil log: section 7). It does not overlap the GPU zap (0x8f800000) or the secure page table pool
(0x8f000000).

## 3. What iOS 16 expects

### Bluetooth

- The iPhone X ADT has `arm-io/uart1/bluetooth`: `compatible "bluetooth,n88"`, `device_type
  bluetooth`, `transport-encoding 3`, `transport-speed 3000000`, `vendor-id 0x05ac`, `product-id
  0x12a0`, `local-mac-address "macaddr/btaddr,syscfg/BMac/6,zeroes/6"`, GPIO functions
  `power_enable` and `bt_wake`.
- **bluetoothd** (strings in its binary): "No valid serial port found (tried cu.bluetooth and
  uart.bluetooth)" -> it opens **`/dev/cu.bluetooth`**, then **`/dev/uart.bluetooth`**, and
  reads `local-mac-address` of the IODeviceTree "bluetooth" service ("Unable to match bluetooth
  service in device tree", "Not a valid MAC address (all 00s)"). It also accepts
  `BT_DEVICE_ADDRESS` from the environment.
- **BlueTool** (its entitlements): user clients `AppleBTHciUC`, `AppleBTMgmtUC`,
  `AppleBluetoothModuleUserClient`, `AppleConvergedIPCUserClient` (the PCIe-era transport of
  newer phones), seatbelt profile BlueTool. On a UART phone BlueTool powers the chip
  (`power_enable`), sets the baud rate and downloads the Broadcom patch RAM before bluetoothd
  starts; on ocean the WCNSS firmware is already the controller, so BlueTool's boot script has to
  be answered or skipped (not studied yet; today `sweetnoexec` refuses bluetoothd).
- So the smallest transport is a **tty, `/dev/cu.bluetooth` (+ `/dev/uart.bluetooth`)**, H4 framed
  (one type byte: 1 command, 2 ACL, 4 event), whose other end is the two SMD channels: H4 type 1
  -> APPS_RIVA_BT_CMD, 2 -> APPS_RIVA_BT_ACL, and back with the type byte added. Plus an ADT
  `bluetooth` node with a `local-mac-address`.

### Wi-Fi

- The iPhone X ADT has `arm-io/uart4/wlan` (`wlan-pcie-uart,bcm4357`, many `wlan.*`/`bcom.*`
  tuning properties): Apple's Broadcom PCIe driver, which ocean cannot use.
- The kernel tree already has (from ios-topaz, built in every CI kernel) **the Apple80211 side**:
  `bsd/dev/redwood_apple80211.c` answers wifid's `SIOCGA80211`/`SIOCSA80211` requests and posts
  the 802.11 kernel events; `bsd/dev/redwood_net.c` makes `en0`; `bsd/sys/redwood_sta.h` is a
  plain C **"station boundary"**: a radio backend fills `struct redwood_sta_ops` (`power`, `scan`,
  `heard`, `join`, `leave`, `state`, `channels`, `address`) and calls `redwood_sta_attach()`,
  `redwood_net_attach()`, `redwood_net_input()`, `redwood_net_link_state()`. topaz's own backend
  (`topaz_sta.c`, over its modem) shows the shape. We only **call** that interface from our own
  code (ios-topaz has no licence: nothing of it is copied into this repository).
- So Wi-Fi needs **a WCNSS station backend**: HAL messages over WLAN_CTRL for start/scan/join/keys,
  frames over DXE, WPA2 4-way handshake in the kernel (the boundary's `join` gets the passphrase
  or PMK).

## 4. Design: the smallest path

All in one kernel file family (`bsd/dev/ocean_wcnss*.c`), polled first, interrupts later:

| step | what | testable by |
|---|---|---|
| **1 (patch 2110)** | power votes, pins, PMU, PAS boot, SMEM/SMD channel discovery, SMP2P bits, WCNSS_CTRL version, BT HCI Reset / Read Local Version / Read BD_ADDR | log lines (section 5) |
| 2 | SMD as a small library with the GIC SPI 142 interrupt instead of polling; NV download (needs `WCNSS_qcom_wlan_nv.bin` packed like the firmware) | "NV download done", WLAN_CTRL appears/opens |
| 3 | Bluetooth tty: `/dev/cu.bluetooth` + `/dev/uart.bluetooth` (H4 <-> SMD), ADT `arm-io/uart1/bluetooth` node with ocean's address; find what BlueTool sends and answer or skip it; drop bluetoothd from `sweetnoexec` | bluetoothd log "Server attached", Settings > Bluetooth on, a scan finds devices |
| 4 | Wi-Fi station backend over WLAN_CTRL: HAL start, scan (`redwood_sta_ops.scan`/`heard`) | Settings > Wi-Fi lists networks |
| 5 | DXE data path, join (open, then WPA2-PSK), `redwood_net_input`/transmit | DHCP lease, ping |

## 5. Step 1: the boot test

Build: patch 2110 in the series (CI), and the ADT with the firmware:

```bash
OCEAN_FW_WCNSS=1 python3 -I tools/mkadt_ocean.py build/ocean.adt
```

Boot-args to **add** (the rest as usual; 2110 waits for the GPU thread's TrustZone calls, so
`oceangpu=6` can stay):

| boot | add | expect |
|---|---|---|
| A | `oceanwcnss=1` (13 bytes) | read only: "PAS is_supported(6): status 0 result 0x1", "0 channels on edge 6 before the boot" |
| B | `oceanwcnss=4` (13 bytes) | the full step: votes, boot, channels, version, HCI |
| C (if B's firmware reports fatal or never ready) | `oceanwcnss=4 oceanwcnssf=1` (+ `oceanwcnssf=3` for a 48 MHz chip) | IRIS XO set up first |

Lines to look for (prefix `OCEAN WCNSS:`), in order:

1. `start (stage 4, flags 0)`, `SMEM version[7] ...; APPS-WCNSS partition yes|no`
2. `RPM vddmx smpa 7 vlvl = 384: ack`, `RPM L19 iris rfa ldoa 19 uv = 1300000: ack`, ... (every
   one `ack`; a NACK names a wrong resource/key, not a danger)
3. `GPIO 76 cfg 0x... -> 0x87` (x5), `PMU cfg ... spare ...`
4. `crypto clocks on`, `init_image(6, 7324 bytes at 0x...): status 0 result 0`
5. `mem_setup(6, 0x8e700000 + 0x657000): status 0 result 0`
6. `wcnss.b02 -> 0x8e700000 ...` ... `wcnss.b12 -> 0x8ed31000 ...`, `... words differ on read-back`
   must be 0
7. **`auth_and_reset(6): status 0 result 0: TrustZone started the WCNSS`**
8. `t+... SMP2P slave-kernel 0x...: ready` (or `fatal` followed by `crash reason (...)`)
9. `channel WCNSS_CTRL (table 13, cid N, flags 0x...: packet) ...`, likewise `WLAN_CTRL`,
   `APPS_RIVA_BT_CMD`, `APPS_RIVA_BT_ACL`, `APPS_FM`...
10. `WCNSS_CTRL open after N ms`, **`WCNSS_CTRL: firmware version a.b.c.d: the WCNSS runs`**
11. `BT: HCI_Reset status 0`, `BT: ... manufacturer 0x1d ...` (0x1d = Qualcomm), `BT: BD_ADDR
    xx:xx:xx:xx:xx:xx` (only the vendor half is printed)
12. `step 1 done`

A failure stops at the step it happened (the 3 s pause line before each step shows the last
one). After a failed `mem_setup`/auth the kernel calls PAS shutdown(6); if PAS calls answer -13
on the next boots, boot Android once (it shuts down and reloads the WCNSS itself), as with the
zap shader.

## 6. Open points

- Which IRIS chip (XO mode) and whether the firmware needs the IRIS XO setup to come up at all.
- Whether the WCNSS SMD channels are packet or stream mode and byte or word info (the code reads
  both from SMEM and logs them).
- Whether SMP2P needs our outbound item (431) to exist before the firmware signals "ready";
  step 1 only reads 451.
- BlueTool's boot sequence on a UART phone (what it sends before bluetoothd may start).
- NV file, calibration upload/download (the firmware asks over WCNSS_CTRL).

## 7. Read-only Android reads wanted (the main session runs them)

```bash
adb shell 'su -c "dmesg | grep -i -E \"wcnss|pronto|iris|wcn36|subsys-pil|pil-tz|smd.*wcnss|smp2p\""'
adb shell 'su -c "cat /sys/devices/platform/soc/a000000.qcom,wcnss-wlan/wcnss_version"'
adb shell 'su -c "ls -l /sys/devices/platform/soc/a000000.qcom,wcnss-wlan/"'
adb shell 'su -c "cat /sys/module/wcnss_wlan/parameters/* 2>/dev/null; ls /sys/module/ | grep -i -E \"wcn|wlan|prima\""'
adb shell 'su -c "ls -l /vendor/firmware_mnt/image/ | grep -i wcnss; ls -lR /vendor/firmware/wlan /vendor/etc/wifi 2>/dev/null"'
adb shell 'su -c "iw list 2>/dev/null | grep -E \"MHz|Band\" | head -40; cat /proc/net/wireless"'
adb shell 'su -c "cat /sys/kernel/debug/pinctrl/1000000.pinctrl/pinmux-pins | grep -E \"pin 7[6-9]|pin 80\""'
adb shell 'su -c "cat /sys/kernel/debug/clk/clk_summary 2>/dev/null | grep -i -E \"rf_clk|xo\""'
adb shell 'su -c "cat /sys/kernel/debug/regulator/regulator_summary 2>/dev/null | grep -E \"pm8953_(l5|l7|l9|l19|s2|s7)\""'
```

They answer: the chip (dmesg "IRIS" / wcn36xx chip id, `iw list` bands), the firmware load
address (pil-tz "loading from 0x... to 0x..."), whether autodetect picked 19.2 or 48 MHz, which
RF clock is on, the pinmux, the rail state while Wi-Fi is on, and where the NV file lives (it
can then be copied into `build/firmware`, never into git).
