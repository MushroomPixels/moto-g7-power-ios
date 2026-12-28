# Display sleep and wake (xnu 2098, 2099)

Boot 101 showed the problem. A power press made SpringBoard lock (AppleKeyStore sel 26/27,
then sel 8 failing with `0xe00002c7`) and backboardd ask for the display off
(IOMobileFramebuffer `RequestPowerChange`, sel 12, state 0). `sweetfb_stayon=1` ignored the
request, so iOS stopped drawing while the panel stayed lit, and the phone looked frozen.

## Hardware facts (stock DT, datasheet; no GPL code)

- Panel: video-mode LCD, 720x1520 (csot/tianma/ofilm, `qcom,mdss_dsi_mot_*_622_720p_vid_v0`),
  `qcom,mdss-dsi-bl-pmic-control-type = "bl_ctrl_wled"` (Motorola's name: PMI632 has no WLED).
- The backlight is a **Kinetic KTD3136** at `ktd@36`, 7-bit address 0x36, on `i2c@7af5000`
  (BLSP2 QUP1, Linux "i2c_5", 400 kHz). Its pins are TLMM GPIO 18/19, function 3 (`blsp_i2c5`
  in mainline pinctrl-msm8953), 2 mA, pull-up. A second-source **SM5350** sits at 0x37.
- HWEN = PM8953 GPIO 4 (`bklt_en`, `qcom,platform-bklight-en-gpio`, output high). Driving it
  low would reset the KTD3136 to its defaults (backlight mode off), so **it is never touched**.
- KTD3136 (datasheet rev 04c): 0x00 ID (bits[5:3] = 011, reads 0x18); 0x02 mode
  (bits[7:3] full-scale current, **bit 0 backlight enable**: clearing it ramps down with I2C
  alive); 0x04/0x05 11-bit ratio (code 0 = sinks and boost off); 0x06 PWM; 0x07 on/off ramp
  (8 ms default); 0x0a status (latched faults).
- Clocks (mainline gcc-msm8953): BLSP2 AHB vote = GCC 0x45004 bit 20; QUP1 I2C RCG CMD
  0x0c00c, CFG 0x0c010 (XO /1 = 0x1); branch CBCR 0x0c008.
- DSI0 is at 0x1a94000 (DT `mdss_dsi_ctrl0`). The DT off-command is DCS 0x28, then 0x10, plus
  vendor 0x04/0x05 writes, all in LP mode. It is **not used**: there is no MDSS driver, and LK
  owns the DSI host. Backlight off plus a black frame is enough for an LCD.

## What the kernel does now

| | |
|---|---|
| `oceansleep=1` (default) | Display off: `ocean_display_asleep = 1`, KTD3136 mode bit 0 cleared, one black frame, swaps kept pending (no CPU or GPU copy), no vsync notifications, timer at 10 Hz. Display on: the timer restarts, the newest frame is copied (up to 150 ms wait), then the backlight comes on. |
| `oceansleep=0` | The old behaviour: in-place fade, vsync kept, `sweetfb_stayon=1` honoured. |
| `sweetfb_stayon=1` | Ignored while `oceansleep=1`. `sweetfb_stayon=2` still blocks display off. |
| `oceansleep_vsync=1` | Keeps 60 Hz vsync notifications while off (if CoreAnimation turns out to need them). |
| `oceanbl=0` | No I2C at all: display sleep is the black frame only (the LCD stays lit, black). |
| `oceantapwake=0` | No tap to wake. By default a tap while asleep (< 400 ms, < 40 px) sends a short power press. |

While asleep, touches never reach iOS (a finger iOS still sees is lifted first), and the touch
poll slows from 10 to 40 ms. The keys thread (PON every 20 ms) is unchanged. The power key
reaches SpringBoard, which asks for the display on. Injected taps (UDP 5141) take the
tap-wake path too.

The KTD3136 is only ever written to after its ID read matches, and then only mode register
bit 0. The probe 3 s after AppleCLCD starts is read-only: it logs registers 0x00-0x0a. If an
SM5350 answers instead, it is only logged, and sleep falls back to the black frame.

2099: `aks_lock_device(handle, flag)` in the iOS 16.7 AppleKeyStore.framework (dyld cache
20H392) calls `IOConnectCallMethod(sel = flag ? 32 : 8, in = {handle}, no output)` and returns
its result. Selectors 8 and 32 now succeed, and the lock state stays "unlocked, no passcode", as
on an iPhone without a passcode.

## Expected log

```
SWEET FB: ocean display sleep on: backlight off + black, no copies (oceansleep=1)
OCEAN BL: BLSP2 QUP1 I2C: ahb-vote ... rcg ... cbcr ... pins ...; QUP version ...
OCEAN BL: ktd3136 0x36 answered: id 0x18 mode 0x.. ctrl .. ratio ../.. (N) pwm .. ramp .. status ..
-- power press --
OCEAN KEYS: power down / up
SWEET AKS: SpringBoard sel 8 arg0 0 in 1/0 out 0/0 -> 0x0
OCEAN BL: backlight off: mode 0x99 -> 0x98 (read back 0x98): done        (values for illustration)
SWEET FB: display asleep: backlight off, N ms
SWEET FB: display off
SWEET FB: display asleep: black frame, vsync stopped (10 Hz timer)
-- power press or tap --
OCEAN TOUCH: display asleep: tap at X,Y (N ms): power press to wake      (tap only)
OCEAN BL: backlight on: mode 0x98 -> 0x99 (read back 0x99): done
SWEET FB: display awake: backlight on, N ms
SWEET FB: display on
```

What to look for in the first boot, and what each case means:

- **`ktd3136 0x36 no answer` / `not a KTD3136`**: nothing was written; sleep is black-only.
  Send the probe line and the `sm5350` line back; the I2C clock or pin setup may need work
  (the `ahb-vote`/`cbcr`/pins values show what LK left behind).
- **`backlight ... FAILED`**: the I2C write or read-back failed. On wake it still tries again
  at the next request; a second power press retries.
- **`(newest frame not copied yet)`**: the backlight came on before the redraw, so you may
  see a black flash. That is harmless.

## Test steps (main session; nobody touches the phone)

1. Build with 2098 and 2099. Use the boot-args of the last good boot, with `sweetfb_stayon=1`
   left in or removed (it is ignored now). No `gpu=1`.
2. When the lock screen or home screen is up, take `tools/ocean-ui.py shot before.png`.
3. Run `tools/ocean-ui.py key power press` and wait 2 s. Check the log lines above, and that
   `tools/ocean-ui.py shot asleep.png` is all black. Check that the "SWEET FB: N swaps so far"
   counter stops growing. A camera, or the user, confirms the backlight is off.
4. Run `tools/ocean-ui.py key power press` and wait 2 s. Check for `display awake: backlight
   on` and that `shot awake.png` shows the lock screen with the clock advancing.
5. Tap to wake: step 3, then `tools/ocean-ui.py tap 360 760`. Expect `OCEAN TOUCH: display
   asleep: tap ... power press to wake`, then the wake lines.
6. Auto-lock: leave it idle for about 1 minute; it should go dark by itself. Then repeat step 4.
7. Regression: boot once with `oceansleep=0`; behaviour should match boot 101.
8. Check that `SWEET AKS: SpringBoard sel 8 ... -> 0x0` appears, and no `0xe00002c7` on lock.

## Risks

- **The register map is wrong for the fitted part.** Writes are gated on the ID match and touch
  only one bit. A mismatch means no writes.
- **The backlight stays off after a failed wake write.** Another power press retries; the
  black-frame path is unaffected. Worst case: reboot. HWEN is never dropped, so the
  bootloader's KTD setup survives.
- **The BLSP2 clock or pin programming touches a block LK used.** It is only done when the
  branch is off or the pin function differs, and every value before and after is logged.
  GCC 0x45004 is a read-modify-write shared with the touch init (2 s; ours runs at 3 s).
- **CoreAnimation stalls on wake without vsync.** The timer restarts at once on wake. If a
  stall shows, boot with `oceansleep_vsync=1`.
- **Tap wake while iOS thinks the display is on.** It only fires while `ocean_display_asleep`
  is set, which happens only on iOS's own off request.
- Not built locally (XNU builds only on the macOS CI). Code is written for `-Weverything -Werror`.

## Deeper idle (design; not implemented)

Already true while the display is off:

- No frame copies and no vsync notifications to backboardd (the timer runs at 10 Hz).
- The touch poll is at 40 ms.
- The GPU governor (`oceangpufreq=4`) soft-slumbers after 80 ms without submits, and its tick
  stops while asleep (2089/2094). With the display off, nothing submits.
- The CPUs idle in WFI.

Next safe steps:

1. Slow the vsync timer further, or stop it while the console is muted (`sweetfb_noconsole=1`).
2. Drop the Gold cluster to its lowest OPP while asleep, never above the stock DT voltage
   ceilings (`oceangold`).
3. Take the touch poll down to the TDDI's IRQ (GPIO 65 through the GIC/TLMM summary IRQ)
   instead of polling, and the keys to the PON KPDPWR interrupt (PM8953 PON RT_STS bit 0 via
   the SPMI arbiter's peripheral interrupt).

Full suspend would need:

- **PSCI.** CPU_SUSPEND with a power-down state (cluster/system), or SYSTEM_SUSPEND. Ask
  PSCI_FEATURES first: SYSTEM_RESET is already reported unsupported, so this TZ may not offer
  SYSTEM_SUSPEND.
- **Wake sources** armed as non-secure interrupts that the MPM (the always-on interrupt
  controller, as in the Linux msm-mpm) can see in deep sleep: PON KPDPWR via SPMI, the touch
  IRQ GPIO 65, the USB VBUS/ID PMIC interrupts, and the RTC alarm.
- **RPM sleep sets.** Every active vote we made (CX/MX corners, BIMC, GPU bus via oceanrpm,
  the XO buffer) needs a sleep-set value, so the RPM can drop XO and enter VDD minimization
  once the APSS is down.
- **Device state saved and restored:** the GIC, timers (the arch timer stops in deep states,
  so a broadcast timer is needed), SDHCI, the USB gadget, the GPU (a full power collapse
  instead of soft slumber), and the KTD3136.
- **iOS IOPMrootDomain sleep/wake** messages to drivers. Today nothing in our drivers takes
  part in system sleep.
