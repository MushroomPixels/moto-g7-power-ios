# Adreno 506 DVFS: running the GPU at its real operating points (plan, not implemented)

Collected 2026-12-27. Facts only, no code copied. The sources are the phone's own DT
(`device-info/ocean.dts`, from the live FDT), the downstream LineageOS `android_kernel_motorola_sdm632`
lineage-18.1 kernel (the stock kernel family for this device), mainline Linux (GPL, read for facts) and
Mesa's `a5xx.xml` (MIT, in `build/mesa`). Each number carries its sources.
- **[DT]** = stock ocean DT, **[DS]** = downstream kernel, **[ML]** = mainline, **[MESA]** = a5xx.xml,
  **[HW]** = seen on this phone.
- **[UNVERIFIED]** marks anything that only one source gives, or that still has to be checked on the
  hardware.

**Where things stand.** The live boot-args (`device-info/logs/live-20261227-200855.txt`) are
`oceangpu=6 oceansmmu=1 oceanmetal=1`, with no `oceanzap` and no `oceanrpm`.
- The GPU therefore runs at **19.2 MHz (XO)**, so every Metal M6-M10 result so far was measured at
  2.6 % of the top clock.
- 200 MHz (GPLL0/4, `oceanzap=4`) was tested on boot 72 and the GPU kept answering.
- No CX rail vote and no GPU bus vote has ever been sent. The RPM client (`bsd/dev/ocean_rpm.c`) exists
  and works: boot 63 had 10 of 10 votes acknowledged.

---

## 1. Operating points

### 1.1 The stock table and the ceiling

The stock power levels are in `qcom,gpu-pwrlevels` under `qcom,kgsl-3d0@1c00000` (ocean.dts ~6196).
- There is **one table only**: no `qcom,gpu-pwrlevel-bins` and no speed-bin selection anywhere in the
  DT.
- So the ceiling for this device is **725 MHz at CX TURBO (RPM level 0x180)**.
- `qcom,initial-pwrlevel = 5` (320 MHz).

| lvl | GPU clock | gfx corner [DT gfxfreq-corner] | CX level [DT vdd-cx-corner-map] | mainline OPP [ML msm8953/sdm632.dtsi] | mem-acc bit0 @0x194415c | bus-freq idx (min..max) [DT] | GPU DDR ib [DT vectors-KBps] | BIMC clk vote (ib/8) |
|---|---|---|---|---|---|---|---|---|
| 0 | **725 MHz** | 7 | 0x180 TURBO | turbo (sdm632 only) | 0 | 10 (10..10) | 7 449 600 KB/s | 931 200 kHz |
| 1 | 650 MHz | 7 | 0x180 TURBO | turbo | 0 | 10 (10..10) | 7 449 600 | 931 200 |
| 2 | 560 MHz | 6 | 0x140 NOM_PLUS | nom_plus | 0 | 10 (8..10) | 7 449 600 | 931 200 |
| 3 | 510 MHz | 5 | 0x100 NOM | nom | 0 | 9 (6..10) | 6 758 400 | 844 800 |
| 4 | 400 MHz | 4 | 0xc0 SVS_PLUS | svs_plus | 0 | 7 (5..8) | 6 144 000 | 768 000 |
| 5 | 320 MHz | 3 | 0x80 SVS | svs | 1 | 4 (2..6) | 3 379 200 | 422 400 |
| 6 | 216 MHz | 2 | 0x40 LOW_SVS | low_svs | 1 | 3 (2..4) | 3 072 000 | 384 000 |
| 7 | 133.3 MHz | 1 | 0x40 LOW_SVS | **min_svs** (ML is lower; use DT) | 1 | 3 (1..4) | 3 072 000 | 384 000 |
| 8 | 19.2 MHz | 1 | 0x40 LOW_SVS | **min_svs** (use DT) | 1 | 0 | 0 | 0 |

How the columns are derived:
- **Frequencies.** `qcom,gpu-freq` decoded: 0x2b369f40 = 725 000 000 … 0x7f1ff20 = 133 300 000, and
  0x124f800 = 19 200 000. The mainline OPP table has the same nine frequencies: 19.2 / 133.3 / 216 /
  320 / 400 / 510 / 560 / 650, plus 725 in `sdm632.dtsi`.
- **gfx corner.** `clock_gcc_gfx` `qcom,gfxfreq-corner` (ocean.dts 9590): fmax 133.33 MHz → 1, 216 → 2,
  320 → 3, 400 → 4, 510 → 5, 560 → 6, 650 / 700 / 725 → 7. A rate uses the first corner whose fmax is ≥
  the rate [DS `of_get_fmax_vdd_class`].
- **CX level.** `gfx_vreg_corner` (`ldo@185f000`, ocean.dts 11604) maps corners 1..7 to
  `qcom,vdd-cx-corner-map = <0x40 0x40 0x80 0xc0 0x100 0x140 0x180>`.
  - `qcom,ldo-enable-corner-map` is all 0, so the GFX LDO is bypassed at every corner and GX runs on VDD_CX
    through the head switch (BHS), which matches the boot 47-50 bring-up.
  - The level names are from [DS rpm-smd-regulator.h]: 16 RETENTION, 48 MIN_SVS, 64 LOW_SVS, 128 SVS,
    192 SVS_PLUS, 256 NOM, 320 NOM_PLUS, 384 TURBO.
  - Mainline agrees from 216 MHz up; it is one step lower at 19.2 and 133.3 MHz. **Use the stock (higher)
    value.**
- **mem-acc.** `qcom,mem-acc-corner-map = <1 1 1 2 2 2 2>`. `gfx_mem_acc` has `corner-acc-map <1 0>`
  with a 1-bit field at bit 0 of 0x194415c.
  - mem-acc corner 1 therefore writes 1 and corner 2 writes 0 [DS mem-acc-regulator.c
    `__update_acc_sel`: field = `corner_acc_map[corner-1]`].
  - Result: GPU corners 1-3 → bit0 = 1, corners 4-7 → bit0 = 0. The register is read-modify-written
    (other bits kept).
- **Bus.**
  - Path: `qcom,msm-bus,vectors-KBps`, 11 cases, from master 26 (`mas-oxili`) to slave 512 (`slv-ebi`),
    ab 0. The ib values (KB/s, ×1000 = bytes/s) by index 0..10 are 0, 1 689 600, 2 227 200, 3 072 000,
    3 379 200, 4 454 400, 5 376 000, 6 144 000, 6 451 200, 6 758 400 and 7 449 600.
  - Cross-check: the `gpubw` devbw node's `qcom,bw-tbl` (MiB/s) is 0, 1611, 2124, 2929, 3222, 4248,
    5126, 5859, 6152, 6445, 7104. That is the same series (7104 × 1.048576 = 7449). Two DT sources agree.
  - BIMC clock = ib / 8-byte bus width (`slv-ebi` and `mas-oxili` `qcom,buswidth = 8`). This is the same
    rule `ocean_rpm_crypto_bus_vote()` already uses (3.936 GB/s → 492 MHz). 931.2 MHz is the LPDDR3-1866
    top step, consistent with the 8953 DDR plan [UNVERIFIED that the RPM picks exactly these steps; it
    rounds up to its own table].

**Never used, even though some table lists them:**
- 700 MHz: it is in `gfxfreq-corner` but is not a power level.
- 600 and 685 MHz: they are in the mainline clock table but in no OPP.
- 460.8 / 266.67 / 160 / 100 / 80 / 50 MHz: they are in the clock tables but are not power levels.
- Level 8 (19.2 MHz) is the slumber rate only. kgsl clamps the active range to `num_pwrlevels - 2`
  [DS kgsl_pwrctrl.c `_adjust_pwrlevel`, `min_pwrlevel`], so the lowest active level is 133.3 MHz.

### 1.2 Clock source per level (GCC, base 0x01800000)

The gfx3d RCG is at **CMD 0x59000 / CFG 0x59004** [DS hwio `GFX3D_CMD_RCGR`/`GFX3D_CFG_RCGR`, ML
`cmd_rcgr = 0x59000`, HW boots 47+]. HID is 5 bits with no M/N.
- CFG = `src << 8 | (2·div − 1)` [DS `F_MM` macro: `BVAL(4,0,2*div-1) | BVAL(10,8,src)`].
- Update: set CMD bit 0 (UPDATE) and poll until it clears. CMD bit 1 is ROOT_EN; the existing code sets it
  because of `qcom,force-enable-root-clk` on `gdsc_oxili_gx`. Bit 31 is ROOT_OFF.

Source numbers, with [DS hwio `*_src_val`] and [ML `gcc_gfx3d_map`] agreeing:
- 0 XO
- 1 GPLL0 (800 MHz) [DS `gpll0_clk_src.rate`, ML implied by 320 = GPLL0/2.5]
- 2 GPLL3
- 3 GPLL6 main
- 4 GPLL4 aux
- 5 GPLL0 early /2 (400 MHz)
- 6 GPLL6 early /2 (540 MHz)

| level | source, divider | CFG | sources |
|---|---|---|---|
| 725 / 650 / 560 / 510 | GPLL3 (post-div /2 in the PLL), RCG /1 | **0x201** | DS `ftbl_gfx3d_clk_src_sdm632` (selected by `qcom,gcc-gfx-sdm632`, which is the ocean DT's compatible) |
| 400 | GPLL0 / 2 | 0x103 | DS + ML |
| 320 | GPLL0 / 2.5 | 0x104 | DS + ML |
| 216 | GPLL6_DIV2 / 2.5 | 0x604 | DS only. **ML has no 216 entry**: its floor ops serve the 216 OPP at 200 MHz. Alternative: **200 MHz = GPLL0/4 = 0x107** (HW-tested on boot 72) or GPLL0_DIV2/2 = 0x503 (DS/ML table). |
| 133.3 | GPLL0_DIV2 / 3 | 0x505 | DS + ML (133.33 MHz) |
| 19.2 | XO | 0x000 | DS + ML + HW |

**Recommendation.** For level 6, use **200 MHz (0x107)** at first. It is at the same corner (2), it has
been tested on hardware, it matches mainline's behaviour, and it avoids depending on GPLL6. Add 216 via
GPLL6 later, once the GPLL6 state has been read: vote `APCS_GPLL_ENA_VOTE` 0x45000 bit 7, then poll
`GPLL6_STATUS` 0x37024 bit 2 [DS].

**GPLL3** (the GPU's own PLL) [DS clock-gcc-8953.c `gpll3_clk_src`, clock-alpha-pll.c; ML
`gpll3_early`]:

Registers (offsets from GCC base) [DS hwio]:

| register | offset |
|---|---|
| MODE | 0x22000 |
| L_VAL | 0x22004 |
| ALPHA_VAL | 0x22008 |
| ALPHA_VAL_U | 0x2200c |
| USER_CTL | 0x22010 |
| USER_CTL_U | 0x22014 |
| CONFIG_CTL | 0x22018 |
| TEST_CTL | 0x2201c |
| TEST_CTL_U | 0x22020 |

The ML `clk_alpha_pll_regs[DEFAULT]` layout is the same.

Configuration:
- VCO range 1000-2000 MHz (vco_val 0), with one range.
- `config_ctl_val = 0x4001055b` [DS = ML].
- USER_CTL:
  - output enable bits [3:0] = 1 (main);
  - post-div bits [11:8] = 1, meaning /2 [DS `post_div_config = 1 << 8`; ML `post_div_val = BIT(8)`];
  - alpha enable = bit 24;
  - VCO select = bits [21:20] = 0.
- USER_CTL_U: clear bit 11 (`PLL_LATCH_INTERFACE`) because the PLL is a "slew" PLL.
- TEST_CTL / TEST_CTL_U = 0 (masks are full, values unset).
- No FSM voting (no `fsm_en_mask`): the PLL is driven directly through MODE.
- VDD_DIG (CX) needs SVS whenever GPLL3 runs [DS `VDD_DIG_FMAX_MAP1(SVS, 2000000000)`]. Every GPLL3
  level is already at NOM or above, so this costs nothing.
- **VCO = 2 × GPU clock.** DS programs the PLL at `src_freq` = 2f with PLL post-div /2 and RCG /1.
  - ML instead uses RCG /2 on the post-div output. With post-div /2 that would need a 2.9 GHz VCO for
    725 MHz, so ML's set_rate must re-select post-div /1.
  - Either way the VCO is 2f. Follow DS (the stock kernel for this device). [UNVERIFIED on HW: confirm
    with the frequency measurement in §5.]

L / alpha: rate = 19.2 MHz × (L + a/2^32). The register holds a 40-bit alpha: the 32-bit value shifted
left by 8, low word into ALPHA_VAL and high byte into ALPHA_VAL_U. `a` is rounded up [DS `__calc_values`,
`setup_alpha_pll_values`]. Computed:

| GPU | VCO | L | ALPHA_VAL | ALPHA_VAL_U |
|---|---|---|---|---|
| 510 | 1020 MHz | 0x35 | 0x00000000 | 0x20 |
| 560 | 1120 MHz | 0x3a | 0x55555600 | 0x55 |
| 650 | 1300 MHz | 0x43 | 0x55555600 | 0xb5 |
| 725 | 1450 MHz | 0x4b | 0x55555600 | 0x85 |
| calibration | 1500 MHz | 0x4e | 0x00000000 | 0x20 |

Each value computed back gives the exact rate (the check `dyna_alpha_pll_set_rate` makes).

Enable sequence [DS `dyna_alpha_pll_enable` → `__calibrate_alpha_pll` → `__alpha_pll_enable`]:
1. One-time init: CONFIG_CTL, USER_CTL fields, USER_CTL_U bit 11 cleared, TEST_CTLs.
2. Program the calibration rate (L 0x4e, alpha as above, alpha-enable bit 24).
3. MODE |= BYPASSNL (bit 1), wait 5 µs, then MODE |= RESET_N (bit 2).
4. Poll LOCK (MODE bit 31) for up to 100 µs. Output stays off.
5. Write the target L and alpha, then MODE |= UPDATE (bit 22). Poll until bit 22 clears (≤100 µs), wait
   1 µs, then poll LOCK again.
6. MODE |= OUTCTRL (bit 0).

Disable: clear OUTCTRL, wait 1 µs, then clear BYPASSNL | RESET_N.

Runtime change between two GPLL3 levels: DS slews in place (write L/alpha, then the bit-22 dynamic
update) while the GPU runs on it.
- **Port choice:** park the RCG on GPLL0/2 (400 MHz, 0x103) first, slew or re-lock GPLL3, then switch
  back. 400 MHz sits at a lower corner than any GPLL3 level, so the rail stays valid.
- RCG switching needs both the old and the new source running. Switch to 0x201 only after LOCK and
  OUTCTRL. Turn GPLL3 off only after the RCG has left it.

### 1.3 Rail vote (CX) via RPM

- The resource is **`smpa` 2** (`rpm-regulator-smpa2`, `pm8953_s2_level`, phandle 0x11 = the
  `vdd-cx-supply` of `gfx_vreg_corner` and the `vdd_dig-supply` of `clock_gcc`) [DT].
  - [ML rpmpd.c] agrees: `MSM8953_VDDCX = cx_s2a_lvl`, type `RPMPD_SMPA` (0x61706d73 = "smpa"), id 2.
- Key **`vlvl`** (0x6c766c76), 4-byte value = the level above.
  - [DS rpm-smd-regulator.c `PARAM(LEVEL, … "vlvl")`], [ML `KEY_LEVEL 0x6c766c76 /* vlvl */`].
  - The DT gives `regulator-max-microvolt = <0x180>`: **never send more than 0x180**.
- Also send `swen` = 1 (0x6e657773) once before the first level vote, as both the DS regulator enable and
  ML `rpmpd_power_on` do. CX is always on, so this is harmless [UNVERIFIED whether it is needed].
- **Active set (0)** only. `qcom,set = 3` (both sets) is what stock uses. The sleep set only matters when
  apps power-collapses with an RPM handshake, which XNU does not do [UNVERIFIED: confirm that XNU never
  enters RPM-assisted sleep]. Leave the sleep set as the bootloader left it.
- **The RPM vote is the apps processor's single vote for CX. It replaces whatever the bootloader voted.**
  - In Linux every apps CX consumer is aggregated (max) before one request is sent.
  - The same CX also feeds USB, eMMC and MDP. [DS clock-gcc-8953.c VDD_DIG fmax] gives:
    - `usb30_master_clk_src`: LOW_SVS ≤ 80 MHz, NOM ≤ 133.33 MHz;
    - `sdcc1_apps_clk_src`: SVS ≤ 100 MHz, NOM ≤ 400 MHz;
    - `mdp_clk_src`: SVS ≤ 266.67 MHz, NOM ≤ 320 MHz.
  - The USB live log and eMMC at HS200 rates therefore very probably need **NOM**.
  - **Rule:** CX vote = max(`OCEAN_CX_FLOOR`, GPU need), with `OCEAN_CX_FLOOR` = 0x100 (NOM) until the
    other consumers' RCG rates have been read and mapped. In practice levels 3-8 then add nothing; only
    560 (NOM_PLUS) and 650/725 (TURBO) raise CX.
  - [UNVERIFIED: the current RPM CX level, which can't be read directly. RPM firmware also keeps MX ≥ CX
    itself; stock kgsl never votes MX.]

### 1.4 Bus vote via RPM (msm_bus equivalent)

- `mas-oxili` is `qcom,ap-owned` (QoS set by apps, `mas-rpm-id 6`), so **no `bmas` request is sent for
  it**. `slv-ebi` has `slv-rpm-id 0` [DT ad-hoc-bus].
- What stock sends per level:
  - ib = `vectors-KBps[bus-freq]` (at least index 1 while the GPU is on) [DS `kgsl_pwrctrl_buslevel_update`];
  - ab = 25 % of ib (`DEFAULT_BUS_P 25`, via the `gpubw` devbw);
  - the bus index can move between bus-min and bus-max under kgsl's bus DCVS. Skip that here and use
    bus-freq.
- RPM requests (the same format as `ocean_rpm_crypto_bus_vote`, boot 63 ACKed):
  - `bslv` 0, key `bw` (8 bytes, bytes/s) = **sum of every apps client's ab** (crypto 393.6 MB/s if that
    vote is kept, plus GPU ab);
  - `clk2` 0 (BIMC), key `KHz` (4 bytes) = **max over apps clients** of ib/8. The `qcom,util-fact 153`
    on fab-bimc scales ab: 1.53 × sum(ab) stays below ib here, so ib wins.
- Active set only (`gpubw` is `qcom,active-only`).
- Like CX, these are apps-wide votes. Add a small aggregator in `ocean_rpm.c` (per-client ab/ib, then
  sum/max) so that the GPU never lowers the crypto or display share.
- BIMC floor: keep ≥ 492 000 kHz while the crypto vote is wanted. Display scanout (720×1520×4 B×60 Hz ≈
  0.26 GB/s) fits under any level.

---

## 2. Safety

### 2.1 Ceiling (project rule: never exceed the stock DT)

- Frequency ≤ **725 MHz**, CX ≤ **0x180 (TURBO)**, only the nine frequencies of §1.1. 725 needs TURBO;
  there is no voltage knob beyond the RPM level.
- Implement the table as `static const` with a compile-time check that `max freq == 725000000` and
  `max cx == 0x180`.
- Clamp any requested level index to the table.
- Boot-args may only **lower** the cap (`oceangpumax=<level index>`); they can never add entries.
- Refuse a level whose CX vote was not ACKed: stay at, or fall back to, the highest level the
  acknowledged vote covers.

### 2.2 Thermal (stock DT thermal-zones)

- GPU sensor: TSENS (`tsens@4a8000`, TM block 0x4a9000), sensor **15** (`thermal-sensors = <0xc8 0x0f>`
  in `gpu0-step` / `gpu0-usr` / `gpu0-lowf`).
  - Read `0x4a9000 + 0xa0 + 4·15` = **0x4a90dc**: bits [11:0] are a signed temperature in 0.1 °C, bit 21
    is VALID; retry up to 3× if not valid.
  - First-round-ready flag: 0x4a90e4 bit 3.
  - [DS tsens2xxx.c, tsens.h (selected for `qcom,msm8953-tsens`)], [ML tsens-v2.c `TM_Sn_STATUS_OFF
    0xa0`, LAST_TEMP 0:11, VALID 21, `TM_TRDY_OFF 0xe4`].
- `gpu0-step` (step_wise): passive trip **95 °C** (0x17318), hysteresis 0, polling 250 ms when passive.
  The cooling map `<&msm_gpu NO_LIMIT NO_LIMIT>` means the cap moves down one level per 250 ms poll while
  above the trip and back up once below it.
- `gpu0-usr`: 125 °C (0x1e848), user_space governor, so the policy lives in Android's thermal-engine
  (not in the DT; its config wasn't captured). [UNVERIFIED: whether thermal-engine caps the GPU harder.]
- `*-lowf` (below 5 °C): stock raises floors (GPU state 2, `cx_cdev` NOM floor). Irrelevant indoors, and
  the NOM CX floor of §1.3 already covers it.
- **Port policy:**
  - Read sensor 15 on every governor tick that is ≥ 250 ms after the last read.
  - At ≥ 95 °C, lower the cap by one level every 250 ms.
  - Below 90 °C (a 5 °C hysteresis the port chooses), raise it by one every 250 ms.
  - At ≥ 110 °C, go straight to level 7 and log (port choice, under the 125 °C user trip).
  - An invalid read three times in a row caps at level 4 (400 MHz) until a read succeeds. (2088 caps at
    level 6, 200 MHz, which is stricter.)

### 2.3 What kgsl does on idle [DS kgsl_pwrctrl.c, adreno.c, adreno_a5xx.c]

- **NAP**, immediately when the active count drops to 0 (`kgsl_active_count_put` → `_nap`):
  - reads the busy counters first, then turns off every GPU clock except the RCG source: core, iface,
    mem_iface, alt_mem_iface, rbbmtimer, alwayson;
  - the rate is kept, and the rail and bus votes stay.
- **SLUMBER** after `qcom,idle-timeout` = **80 ms** (0x50 ms, `msecs_to_jiffies`):
  - stops the GPU (`ftbl->stop`), unprepares the clocks and sets the rate to the lowest level (19.2 MHz);
  - disables the regulators. The GX/CX GDSCs collapse, `gfx_vreg_corner` disables and its CX vote goes
    to 0.
  - drops the bus vote to 0 and releases the PM-QoS request.
  - Wake-up reruns the full start (microcode, hw_init). The zap is not reloaded thanks to
    `ADRENO_CPZ_RETENTION` on A506.
  - `qcom,deep-nap-timeout` is in the DT but this kernel doesn't parse it.
- **HW clock gating:** at every start, `a5xx_regulator_enable` writes RBBM_CLOCK_CNTL (0x67) = 0x55,
  then the `a50x` HWCG table, then RBBM_CLOCK_CNTL = 0xAAA8AA00 and RBBM_ISDB_CNT (0x533) = 0x182, then
  clears CLOCK_CNTL[7:0].
  - The table (dword offset = value), [DS `a50x_hwcg_regs`] = [ML `a50x_hwcg`]:
    `0x68=0x02222222 0x6c=0x02222220 0x70=0x0000f3cf 0x74=0x00000080 0x4a=0x22222222 0x4e=0x22222222
    0x52=0x00002222 0xb0=0x77777777 0xb4=0x77777777 0xb8=0x00007777 0xa4=0x11111111 0xa8=0x11111111
    0xac=0x00001111 0x5b=0x22222222 0x5c=0x22222222 0x5d=0x00222222 0x5a=0x22222222 0x5e=0x00fffff4
    0x5f=0x00000002 0x78=0x22222222 0x7c=0x00222222 0x82=0x00022220 0x8a=0x05522222 0x8b=0x00505555
    0x86=0x04040404 0x80=0x07444044 0x8c=0x00000002 0x81=0x00010011 0x63=0x04222222 0x60=0x02222222
    0x91=0x00002222 0x64=0 0x62=0x04104004 0x90=0 0x66=0 0x65=0x00004000 0x61=0x00000200 0x92=0x00002222`.
  - Offsets were checked against [MESA a5xx.xml] (0x4a CNTL_TP0, 0x67 CLOCK_CNTL, 0x68 CNTL_SP0, 0x80/0x81
    RAC, 0x92 DELAY_VFD, 0xb0 HYST_TP0, 0x533 ISDB_CNT).
  - The current ocean code never enables HWCG.
- `qcom,pm-qos-active-latency = 213 µs`: while the GPU is active, stock keeps the CPUs out of idle
  states deeper than 213 µs. XNU's ocean idle is WFI-only, so nothing is needed [UNVERIFIED].

### 2.4 Order of operations (stock order, kept)

The DS order comes from `kgsl_pwrctrl_pwrlevel_change`, the clock framework's vdd_class (vote before
rate up, unvote after rate down) and `msm_gfx_ldo_set_corner`.

**Up (from level i to a faster level j):**
1. Bus: send the BIMC `KHz` and `bslv bw` for level j, and wait for both ACKs ("update the bus before
   the GPU clock to prevent underrun").
2. Rail: CX `vlvl` = max(floor, cx[j]), and wait for the ACK. If the RPM NACKs or times out, **stop: do
   not raise the clock.**
3. mem-acc: if j's acc value differs, write 0x194415c bit0 (after CX, as `set_corner` does on UP).
4. Clock:
   - if j is on GPLL3: bring up / slew GPLL3 (from a GPLL0 park when i is also on GPLL3), then CFG =
     0x201 and UPDATE;
   - otherwise write CFG and UPDATE;
   - poll that UPDATE clears (≤500 µs) and that ROOT_OFF = 0.

**Down (to a slower level j):**
1. Clock to j. If you leave GPLL3, turn it off after the switch.
2. mem-acc first (the DOWN direction in `set_corner`).
3. CX `vlvl` down, still ≥ the floor.
4. Bus down. (kgsl lowers the bus before the clock even on the way down. Doing it last is the
   conservative choice.)

Never change the CX vote while an RPM request for the bus is still unacknowledged: one RPM transaction
at a time, under the `ocean_rpm` lock.

---

## 3. Governor and idle policy for this port

### 3.1 Busy signal

**Primary: an RBBM performance counter**, the same one kgsl and mainline use.
- Setup [DS `a5xx_enable_pwr_counters` writes `RBBM_PERFCTR_RBBM_SEL_0 = 6`; ML a5xx_gpu.c hw_init
  writes `RBBM_PERFCTR_GPU_BUSY_MASKED = 0xffffffff`, `RBBM_PERFCTR_CNTL = 1`, `RBBM_PERFCTR_RBBM_SEL_0 =
  6`; MESA 6 = `PERF_RBBM_STATUS_MASKED`]:

  | register | dword offset | value |
  |---|---|---|
  | RBBM_PERFCTR_CNTL | 0x464 | 1 |
  | RBBM_PERFCTR_GPU_BUSY_MASKED | 0x46f | 0xffffffff |
  | RBBM_PERFCTR_RBBM_SEL_0 | 0x46b | 6 (busy) |
  | RBBM_PERFCTR_RBBM_SEL_1 | 0x46c | 0 (`PERF_RBBM_ALWAYS_COUNT`, GPU-clock cycles, for the measurement in §5) |

- Counters (64-bit, read hi, lo, hi and retry on a carry): RBBM_0 at 0x3b0/0x3b1 holds busy cycles at
  the gfx3d clock; RBBM_1 at 0x3b2/0x3b3 [MESA].
- Wall time: `RBBM_ALWAYSON_COUNTER` 0x4d2/0x4d3, 19.2 MHz, already read by `og_read_gpu`. It belongs to
  the same block, so both deltas come from one sample.
- `busy_us = Δbusy / f_MHz` [DS `adreno_ticks_to_us(gpu_busy, active_freq)`; ML returns the core clock
  as the sample rate]. `total_us = Δaon / 19.2`.
- None of these registers is written by `ocean_gpu.c` today (`og_cp_regs` has no 0x464/0x46b/0x46f).
  Write them in `og_cp_regs`. They have to be rewritten after any GPU soft reset (`og_recover`).

**Fallback** (a counter reads 0 or doesn't move while fences retire): busy time = the union of the
[submit, retire] intervals from the existing fence path (`ocean_gpu_queue` / `og_update_done`), using
`mach_absolute_time`. It is coarser, but it needs no registers.

### 3.2 Governor ("ocean-ondemand")

The design takes the shape of stock's mechanics, not the TZ algorithm. The stock `msm-adreno-tz`
governor is a TrustZone black box:
- 10 ms polling;
- windows shorter than FLOOR = 5 ms, or with less than MIN_BUSY = 1 ms of busy time, are skipped;
- busy > CEILING = 50 ms accumulated jumps straight to the top.

Mainline uses `simple_ondemand` with 50 ms polling, upthreshold 50 % and downdifferential 10 %
[ML msm_gpu_devfreq.c].

- **Tick:** a `thread_call` every **16 ms** while the GPU is "active" (anything submitted in the last
  80 ms), plus an evaluation on each retire batch. It runs at most once per 5 ms (stock FLOOR).
- **Window:** accumulate total and busy time until total ≥ 16 ms; skip the decision if busy < 1 ms
  (stock MIN_BUSY), except for the idle handling below.
- `load = busy / total` (percent).
- **Up:**
  - `load ≥ 85 %` → one level up;
  - `load ≥ 95 %` in two windows in a row, or accumulated busy ≥ 50 ms without a down step (stock
    CEILING) → jump to the cap.
- **Down:** only if `load × f_cur / f_next < 60 %` (the projected load at the next lower level stays
  under the up threshold with margin) for **3 windows in a row** → one level down. That gives 25
  percentage points of hysteresis and about 50 ms of down-delay.
- **Range:** level 7 (133.3) up to `min(cap_thermal, cap_bootarg, 0)`. The first submit after idle starts
  at **level 5 (320 MHz)**, the stock `initial-pwrlevel`.
  - Stock's context-aware jump (`ca-target-pwrlevel 4`, `ca-busy-penalty 12000 µs`) can be approximated
    later as: two or more open `/dev/oceangpu` clients and busy ≥ 12 ms → ≥ level 4.
- **Fixed mode for tests:** `oceangpufreq=fixed:<lvl>` disables the governor.
- **Rate limits:** at most one level change per tick. GPLL3-to-GPLL3 changes take one park on GPLL0/2
  plus a PLL slew (≈100-300 µs), so allow at most 1 per tick. CX changes cost one RPM round trip each.

### 3.3 Idle policy (staged; each stage can be switched off with a boot-arg)

- **I1 (first):** no NAP and no GDSC collapse. Keep the current "GPU stays powered" model and add rate
  and vote drops only.
  - 16 ms with nothing in flight → level 7 (133.3 MHz).
  - **80 ms** idle (stock idle-timeout) → "soft slumber": RCG to XO (CFG 0), GPLL3 off, mem-acc 1, CX
    vote = floor, GPU bus vote ab = ib = 0 (the aggregator keeps the other clients).
  - The next `ocean_gpu_queue` first restores level 5 (the full UP sequence, at most 2 RPM round trips),
    then writes WPTR. The CP and ring state are untouched because the GDSCs never turn off.
- **I2:** HWCG on at CP start (the §2.3 sequence, after `og_cp_regs`, before ME_INIT), behind
  `oceanhwcg=1` until it is proven. It is cheap and saves dynamic power inside the GPU while it is up.
- **I3 (later):** NAP. Gate the `oxili_gfx3d` / `oxili_aon` / `oxili_timer` branches (CBCR bit 0) while
  idle.
  - This needs every GPU MMIO access (IRQ handler, hang checker, fence reads, `og_read_gpu`) to be
    behind a "clocks on" check first. With the iface clock off, a GPU register read hangs the bus
    (boot 50 style).
- **I4 (later):** SLUMBER. GX then CX GDSC off after 80 ms idle; on wake, redo M1 power-up,
  `restore_sec_cfg(18)`, SMMU CB0, `og_cp_regs`, microcode and ME_INIT, with no zap reload.
  [UNVERIFIED: that TZ keeps the zap across a GX/CX collapse on this TZ build (CPZ retention says yes).]

---

## 4. What the kernel touches today, and what to add

**Today** (`refs/xnu-8796/bsd/dev/ocean_gpu.c`, ocean patches up to 2086):
- GCC is mapped at 0x01859000 + 0x3000 only (`og_gcc`): gfx3d RCG 0x59000/4 (XO, ROOT_EN), branches
  0x59020/28/30/34/40/44, GDSCs 0x5901c/0x5904c, GX clamp 0x5b00c.
- The GFX LDO block 0x185f000 (BHS mode) and crypto clocks 0x1816004/8 and 0x1845004.
- The optional `oceanzap & 4` switch to 0x107 (200 MHz).
- No GPLL3, no mem-acc, no TSENS, no RPM CX or GPU bus vote, no perf counters, no HWCG.
- `ocean_rpm.c` has `ocean_rpm_open/send` (1 key per message, ACK polled in **1 ms** `delay()` steps,
  no lock) and the crypto vote, gated by `oceanrpm=1`.

**Add** (as the next free patch number, e.g. `xnu/patches/2087-ocean-gpu-dvfs.patch`):

1. **`ocean_rpm.c`:**
   - an `lck_mtx` around open, send and ACK;
   - ACK polling in 20 µs steps (`delay(20)`, the same 500 ms total);
   - `int ocean_rpm_cx_level(uint32_t lvl)`: clamp to ≤ 0x180 and ≥ `OCEAN_CX_FLOOR` 0x100, send
     `swen`=1 once, then `smpa` 2 `vlvl`, active set;
   - `int ocean_rpm_bimc_vote(unsigned client, uint64_t ab, uint64_t ib)`: clients CRYPTO, GPU; sends
     `bslv` 0 `bw` = Σab and `clk2` 0 `KHz` = max(ib)/8/1000, and skips messages whose value didn't
     change;
   - make the crypto vote use the aggregator;
   - DVFS needs the RPM channel, so `oceangpufreq` (non-zero) implies opening it (`oceanrpm` stays the
     switch for the crypto vote).
2. **`ocean_gpu.c`, mappings:**
   - GCC 0x01822000 (GPLL3, 0x1000);
   - 0x01837000 (GPLL6 status, read-only at first);
   - 0x01944000 (mem-acc page, register at +0x15c);
   - 0x004a9000 (TSENS TM, read-only).
   - Use `ml_io_map` (never unmapped).
3. **Probe (`oceangpufreq=1`, read-only):** log the following and change nothing. The values decide
   whether GPLL3 needs the full init.
   - GPLL3 MODE, L, ALPHA, ALPHA_U, USER_CTL, USER_CTL_U, CONFIG_CTL, TEST_CTL;
   - GPLL6 MODE / STATUS and 0x1845000;
   - mem-acc 0x194415c;
   - TSENS 0x4a90dc / 0x4a90e4;
   - the RCG CMD/CFG of `usb30_master` (0x3f00c/0x3f010), `sdcc1_apps` (0x42004/0x42008) and `mdp`
     (0x4d014/0x4d018) [DS hwio], plus their M/N/D registers where the RCG has them, to replace the NOM
     floor with a computed one.
4. **Level table** `og_lvl[9] = {freq, cfg, pll_l, pll_a, pll_au, cx, acc, ib_kBps}` from §1, plus
   static asserts for the ceiling (§2.1).
5. **`og_gpll3_on(l, a, au)` / `og_gpll3_slew()` / `og_gpll3_off()`** per §1.2. Lock timeouts return an
   error and are logged; a lock failure never panics and leaves the RCG on GPLL0.
6. **`og_set_level(n)`** per §2.4, with its own mutex and not under `og_sub_lock`, since RCG switches are
   glitch-free and need no GPU idle.
   - It logs one line per change (below) and records `og_cur_level`.
   - On any failure it rolls back to the last good level, or to level 4 / GPLL0 if the GPLL3 side
     failed.
   - Report `MSM_PARAM_MAX_FREQ` / `OGPU INFO` frequency as the current rate (oceangpu INFO currently has
     none; add it if the UAPI allows) [optional].
7. **Counters:** add 0x464=1, 0x46f=0xffffffff, 0x46b=6, 0x46c=0 to `og_cp_regs`, and again in
   `og_recover`. Add `og_counters(&busy, &cycles, &aon)`.
8. **Governor + idle** (§3) as a `thread_call`. It is armed by `ocean_gpu_queue` and disarmed after the
   80 ms soft slumber. `ocean_gpu_queue` calls `og_wake_level()` before writing WPTR.
9. **Thermal** hook in the tick (§2.2).
10. **Boot-args:**
    - `oceangpufreq=0` (off, today's behaviour: XO);
    - `=1` probe only;
    - `=2` sweep test;
    - `=3` governor;
    - `fixed:<lvl>` (a numeric form, e.g. `=0x10|lvl`, is easier to parse);
    - `oceangpumax=<lvl>` (cap, lower only);
    - `oceanhwcg=1`.
    - Default stays 0 until the sweep has passed.

**Log lines** (one per action, so the USB live log shows the last good step):
```
OCEAN GPUFREQ: probe: gpll3 mode %#x l %#x a %#x/%#x user %#x/%#x cfg %#x; gpll6 %#x; acc %#x; tsens15 %d.%d C (valid %d)
OCEAN GPUFREQ: rpm: cx vlvl %#x ack|NACK (%u us); bimc %u kHz bw %llu ack|NACK (%u us)
OCEAN GPUFREQ: gpll3 -> %u MHz: L %#x alpha %#x/%#x locked in %d us (mode %#x)
OCEAN GPUFREQ: level %u -> %u: %u MHz cfg %#x cx %#x acc %u bimc %u kHz (%u us total)
OCEAN GPUFREQ: measured %u.%u MHz at level %u (cycles %llu / aon %llu)
OCEAN GPUFREQ: gov: load %u%% level %u -> %u (cap %u, %d C)
OCEAN GPUFREQ: idle: soft slumber after %u ms / wake to level %u in %u us
```

---

## 5. Test plan (no step writes a voltage; each step is a boot)

1. **Probe** (`oceangpufreq=1`): the read-only log. Expected: GPLL3 off (MODE bit 31 = 0) or an
   ABL-chosen rate; mem-acc readable. Decide whether GPLL3 init is needed.
2. **Counters at XO and at 200 MHz** (`oceangpufreq=2`, the first sweep steps without RPM):
   - measured = Δ`RBBM_1` (ALWAYS_COUNT) / Δaon × 19.2 must give 19.2 ± 0.5 and 200 ± 2 MHz;
   - busy % ≈ 0 when idle and close to 100 % during the triangle loop.
   - This validates the measurement before trusting it for the GPLL3 levels. [UNVERIFIED that
     ALWAYS_COUNT runs at the core clock; if it doesn't, use the GCC debug mux (`gcc_oxili_gfx3d_clk`
     selector 0x1ea [DS]) instead.]
3. **RPM votes alone:** send CX `vlvl` 0x100 (the floor) and `bimc` 384 000 kHz with the GPU at XO.
   Check the ACKs, that USB and the display stay up, and that the eMMC keeps reading.
4. **Sweep up** (`oceangpufreq=2`):
   - Order: 133.3 → 200 → 320 → 400 → 510 → 560 → 650 → 725, stopping at `oceangpumax`.
   - At each level: run the full §2.4 sequence, wait 10 ms, measure the clock (step 2), then run the
     in-kernel triangle stream (`ocean_tri_stream.h`, the same as `oceangpu=6`) 200 times and log the
     ms per draw and the check result.
   - Then sweep down through the same levels. Each level must draw correctly with a clean RBBM_STATUS /
     CP_HW_FAULT / SMMU FSR.
   - Do the first boot with `oceangpumax=4` (≤ 400 MHz, GPLL0 only), the second with `=3` (first GPLL3
     level), then 2, then 0.
   - Expected: the ms per draw falls roughly as 1/f until the fixed costs dominate.
5. **Load test from user space:**
   - `mtl-probe` M10 (`clear` and `grad`, 200 commits) with `oceangpufreq=fixed:7`, `fixed:4` and
     `fixed:0`, then with `=3`.
   - Compare the "ms per frame" lines (docs/metal-m10.md).
   - With the governor the M10 async numbers should approach `fixed:0`, and the log should show the
     level climbing within 2-3 ticks and falling back to 7, then to soft slumber, after the run.
6. **Idle:** after the load, `soft slumber after 80 ms` appears. The next `ogpu-test` wakes the GPU to
   level 5 and passes.
7. **Thermal:** long M10 loops (or the sweep held at level 0 for minutes). Log TSENS 15 every 250 ms. At
   95 °C the cap must step down. Abort the test above 100 °C.
8. **HWCG** (`oceanhwcg=1`) with steps 4-5 repeated: pixels and counters still correct.

## 6. Uncertainties collected
- GPLL3 split between post-div and RCG divider (DS: PLL /2, RCG /1; ML: RCG /2). Both give VCO = 2f;
  the test in §5 step 4 confirms it.
- GPLL3's state from ABL, and the TEST_CTL defaults (DS writes 0).
- The RPM CX floor needed by the other apps consumers: NOM is a conservative guess from the VDD_DIG
  tables, not measured. The current RPM CX level can't be read back.
- That `swen` must accompany `vlvl`; that the sleep set can be left alone (XNU never does RPM-assisted
  sleep).
- RPM ACK latency (the existing 1 ms poll step hides it).
- 216 MHz via GPLL6 (DS) vs 200 MHz via GPLL0 (ML floor behaviour, HW-tested). The plan uses 200.
- `PERF_RBBM_ALWAYS_COUNT` semantics; TZ keeping the zap across a GDSC collapse (only for I4).
- Thermal-engine policy (Android userspace, not captured) may cap harder than the DT trip at 95 °C.

Local copies of the sources read for this plan, with scratch notes:
`/tmp/claude-1000/-home-therandom--config-Claude-scratch-workspaces-b5f04935-1f23-4194-b5a1-eacee3b1dbc3-cab51b1c-a0d8-4cc3-9609-b7a47375f220-scratch-2026-12-24-b74195/d721d96e-7c69-4908-ab33-7c35aa7258fb/scratchpad/gdvfs-src/`
and `.../scratchpad/gpu-dvfs-notes.md` (scratch only; may be cleared).

## 7. Implementation status (2087 tested in boots 89-108; the GPLL3 levels of 2088 and the 2089 governor not yet)

| patch | boot-args | what |
|---|---|---|
| 2087 | `oceangpufreq=1` / `=2` / `=3NN` | probe; sweep 19.2-400 MHz; hold level NN |
| 2088 | `oceangpumax=<0-8>` (default 4) | GPLL3 levels 3-0 (510-725 MHz) only with an explicit cap of 3 or lower; first use of each GPLL3 level is checked at RCG /2 (must measure f/2 +-3 %); thermal 95 C step-down per 250 ms, 90 C step-up, 110 C forces level 7; the sweep goes up to the cap |
| 2089 | `oceangpufreq=4` | governor (§3.2: 16 ms windows, up 85 %, cap at 95 % twice or 50 ms busy, down below 60 % projected 3 times) and idle stage I1 (soft slumber after 80 ms, wake to level 5 in `ocean_gpu_queue`) |

Order on the phone: stage 1 (`oceangpufreq=2`, default cap) must pass first; then `oceangpufreq=2
oceangpumax=3`, `=2`, `=0`; then `oceangpufreq=4` (default cap first). HWCG (I2), NAP (I3) and SLUMBER
(I4) are not implemented.

## 8. Phone test plan for 2088 / 2089 (review of 2026-12-28)

### 8.1 Review findings that gate the stages

Code read: `ocean_gpu.c` (DVFS part), `ocean_rpm.c`, `ocean_gpudev.c` at xnu 2091. Checked and found
right: the GPLL3 offsets and MODE bits, L / alpha for 510 / 560 / 650 / 725 and the 1500 MHz calibration
(each value recomputed), the enable order and its time limits, the /2 first-use check before /1, the park
on GPLL0/2 for GPLL3 -> GPLL3, the raise order (bus, CX with abort and bus rollback, mem-acc, clock) and
the lower order (clock, mem-acc, CX, bus), the compile-time ceiling checks, the CX clamp in `ocean_rpm.c`
(<= 0x180 independently of the table), `oceangpumax` only lowering the cap, the counters rewritten by
`og_cp_regs` after a recovery, and the default path (no `oceangpufreq`, and every mode except 4: the 2089
hooks return at once; boots 95-108 ran kernels with 2088 and 2089 in mode 304). Lock order is od_lock ->
og_freq_lock -> {og_sub_lock, or_lock}; no path takes them the other way.

| id | severity | finding | needed before |
|---|---|---|---|
| R1 | high | `ocean_rpm.c` keeps `or_cx_sent` / `or_sent_bw` / `or_sent_khz` after a vote that timed out, and `or_send_locked` reads only one answer, so a late ACK makes every later request look NACKed while the RPM applies them. A later raise to the cached CX level is then skipped and reported as ACKed: the clock can go up with CX below its need. Fix: forget the cached value on any failure, skip answers with another message id. | S6 (first hold with CX changes), S7, S8 |
| R2 | medium | If the gfx3d RCG does not take the rollback CFG either, `og_clk_to` still reports the old level and the caller lowers the votes under a clock in an unknown state. Fix: report "unknown", keep the higher votes, stop DVFS for the boot. | S2 (first GPLL3) |
| R3 | medium | A submit that waits more than 80 ms between `og_gov_submit` and its WPTR write (sub-lock contention, a recovery) can be slumbered under; it then runs at 19.2 MHz with the tick stopped. Fix: count submits in flight between the two. | S7 |
| R4 | low-medium | At >= 95 C every raise is refused, the wake to level 7 too: a slumbered GPU stays at 19.2 MHz while hot. Fix: let levels >= 7 (CX floor) through. | S7 |
| R5 | low | The governor rebases only when a counter goes backwards; also rebase when `og_recoveries` changed. Read ALPHA / ALPHA_U back like L. The slumber sends two bus votes (the level-8 minimum, then 0). A failed slumber leaves `og_req_level` 8, so the thermal tick retries it every 250 ms. | - |

The exact diffs are in the review report of 2026-12-28 (kernel changes are not committed with this
section).

R1-R4 are fixed in xnu patch 2094 (`2094-ocean-gpu-dvfs-review.patch`); R5 is open. New lines: `OCEAN RPM:
late answer to message M skipped (waiting for N)` (R1) and `OCEAN GPUFREQ: level O -> N: the gfx3d clock
is in an unknown state (rollback failed): ... no more level changes this boot` (R2).

### 8.2 Checker

`tools/ocean-dvfs-check.py LOG` reads a USB live log and prints PASS / WARN / FAIL lines and a verdict
(exit 0 / 1, 2 without any GPUFREQ line). For every mode it checks the ceiling (725 MHz, CX 0x180, VCO
2000 MHz, and each level's CX at least its table need), no NACK / no ACK / refused / FAILED / did NOT lock
/ WRONG / stopped line, TSENS 15 (WARN >= 90 C, FAIL >= 95 C; `--max-c 100` for the thermal stage) and GPU
recoveries (WARN). Sweep: all steps in the expected order with self-test and triangle ok, measured within
1 % (`--tol`), the GPLL3 /2 checks, `sweep done` at the cap. Hold: the hold check, level kept. Governor:
`gov: on`, every change / wake / slumber returned 0, no level faster than the cap, the 10 s summaries
(time per level), thermal events. Run it on the newest log:
`tools/ocean-dvfs-check.py $(ls -t device-info/logs/live-*.txt | head -1)`.

On the existing logs: boot 89 (sweep, `live-20261227-212629.txt`) PASS, 9 steps, worst 0.017 %, 35.9-36.9
C; boot 90 (hold 304, `live-20261227-213114.txt`) PASS, 35.0-36.6 C; boot 108 (hold 304,
`live-20261228-052223.txt`) PASS, 41.2-43.5 C.

### 8.3 Stages (one boot each; base boot-args as boots 93-108: `oceangpu=6 oceansmmu=1 oceanrecover=1
oceanmetal=1 oceangpuallow=1 oceanrpm=1 sweetfb_hz=60 sweetfps=1`)

Phone on USB power, battery above 50 %, on a hard surface, not in a case. Move to the next stage only
when the checker says PASS and the listed lines are there.

| stage | DVFS boot-args | kernel | checker must show | then also |
|---|---|---|---|---|
| S1 | `oceangpufreq=2` | as is | sweep order `8 7 6 5 4 5 6 7 8`, measured <= 1 % (expect <= 0.05 %), `sweep done 19.2-400`, cap level 4 | the 2088 code path at <= 400 MHz |
| S2 | `oceangpufreq=2 oceangpumax=3` | R2 fixed | `gpll3 -> 510 MHz (VCO 1020) ... locked`, `gpll3 check for level 3 ... 255.xxx ... ok`, measured 510 within 1 %, order `8 7 6 5 4 3 4 5 6 7 8`, TSENS < 60 C | first GPLL3 level, CX stays at the NOM floor |
| S3 | `oceangpufreq=303 oceangpumax=3` | as S2 | hold check ok at level 3, level kept, TSENS < 70 C over >= 10 min of lock screen + `mtl-probe` M10 | 510 MHz under real load |
| S4 | `oceangpufreq=2 oceangpumax=2` | as S2 | as S2 plus `cx vlvl 0x140 ack` and the level-2 /2 check (280 MHz) ok | first CX vote above the floor, first GPLL3 -> GPLL3 park |
| S5 | `oceangpufreq=2 oceangpumax=1`, then `=0` | as S2 | `cx vlvl 0x180 ack`, /2 checks 325 / 362.5 MHz ok, measured 650 / 725 within 1 %, `sweep done 19.2-650` / `-725` | the stock ceiling, reached step by step |
| S6 | `oceangpufreq=300 oceangpumax=0` | R1 fixed | hold check ok at level 0; run the checker with `--max-c 100` | 10-20 min of M10 / shader sweep: if TSENS reaches 95 C, `thermal: ... cap level` lines must follow within one 250 ms tick and the level must come back once below 90 C |
| S7 | `oceangpufreq=4` (default cap 4) | R1, R3, R4 fixed | `gov: on`, wakes / slumbers / changes all `: 0`, 10 s summaries, no `busy counter did not move`, no recovery | backboardd lock screen still drawn; M10 async ms per frame between the `303`/`304` hold numbers and the 19.2 MHz ones |
| S8 | `oceangpufreq=4 oceangpumax=3`, then `=0` | as S7 | as S7, summaries show time at 510 (and 560-725 with `=0`) under M10, and back to 19.2 when idle | the governor with GPLL3 and CX changes |

`oceangpufreq=4 oceangpumax=0` becomes the default only after S8 passes twice.

### 8.4 Stop conditions (go back to the last passing boot-args)

- Any checker FAIL; for S2-S5 in particular a `did NOT lock`, a `WRONG` /2 check, an RCG that did not
  take, or a measured clock more than 1 % off (more than 3 % refuses GPLL3 for the boot on its own).
- No `sweep done` / no `holding level` line: the phone froze or rebooted during a level. Do not repeat the
  same stage before the probe lines and the last level line of that log have been read.
- TSENS 15 >= 95 C outside S6, or >= 100 C in S6 (the sweep stops itself above 100 C; in hold and governor
  modes power the phone off by hand).
- Any RPM NACK or `no ACK` line, or USB / eMMC / display errors after a CX or bus vote (the CX floor covers
  the other consumers; if they fail at the floor, stop DVFS work).
- A GPU recovery or timeout in a stage whose previous stage had none.
- Never pass a cap below 0 or a level index above 8 (the kernel ignores both), and never change the table:
  725 MHz at CX 0x180 is the ceiling.
