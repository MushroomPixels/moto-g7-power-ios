# Flashlight (Control Center torch) on ocean

Status 2026-12-28: written and checked offline only (kernel patches 2120/2121 apply on
topaz-applied and pass a stub-header syntax check, CI builds them; ocean-torch.dylib links; the ADT
and payload changes were run on the PC). **Not booted yet.** Labels: **[obs]** seen in a binary, a
device tree or a log; **[inf]** inferred, not checked on the phone.

## 1. Hardware [obs: device-info/ocean.dts]

| | |
| --- | --- |
| LED | one rear flash LED on **PMI632 LED1** (flash module `qcom,qpnp-flash-led-v2`, `qcom,leds@d300`) |
| SPMI | PMI632 second SID: **SID 3**, peripheral base **0xd300** (PPID 0x3d3); arbiter v2 at core 0x200f000, chnls 0x2400000, obsrvr 0x2c00000, cnfg 0x200a000 (EE 0) |
| camera use | `qcom,camera-flash`: flash-source flash_0, **torch-source torch_0**, switch_0 (led-mask 3) |
| torch_0 | `qcom,max-current` 500 mA, `qcom,current-ma` 300 mA, Moto's `qcom,current` **200 mA**, `qcom,ires-ua` 12500, hdrm 400 mV, window 100 mV |
| flash_0 | max 1500 mA, 1000 mA, 1280 ms (never used here) |
| power | charger flash block `qcom,schgm-flash@a600` on SID 2 (`qcom,flash-disable-soc` 1 %); STATUS_2 0xa607 bit 4 = VREG_OK |
| interrupts | peripheral 0xd3 irq 0 led-fault, 3 all-ramp-down-done, 4 all-ramp-up-done (INT_RT_STS 0xd310 bits) |

The KTD3136 backlight chip's `ktd,flash-*` properties are its driver defaults; the camera's flash
LED is the PMI632's.

Registers (Linux `leds-qpnp-flash-v2.c`, `schgm-flash.h`; facts only), offsets from 0xd300, per-LED
ones at + LED id (0):

| reg | name | torch use |
| --- | --- | --- |
| 0x04/0x05 | TYPE / SUBTYPE | logged at start |
| 0x08/0x09 | LED_STATUS1/2 | logged on a fault |
| 0x10 | INT_RT_STS | bit 0 = led fault -> off |
| 0x40 | SAFETY_TMR | 0x13 = timer off (torch) |
| 0x43 | TGR_CURRENT | bits 6:0, code = mA / 12.5 - 1 (IRES 12.5 mA) |
| 0x46 | MOD_CTRL | bit 7 module enable |
| 0x47 | IRES | 2 bits per LED, 0 = 12.5 mA steps |
| 0x49 | STROBE_CTRL | bit 2 = 0: software strobe |
| 0x4c | EN_LED_CTRL | bit 0 = LED1 on |
| 0x4d | HDRM_PRGM | 0xb4 (400 mV, 100 mV window) |

Linux's torch on (switch_set): IRES, STROBE_CTRL, TGR_CURRENT, SAFETY_TMR, MOD_CTRL enable, on
PMI632 wait for the charger's VREG_OK (up to 60 x 5 ms), EN_LED_CTRL. Off: EN_LED_CTRL 0, MOD_CTRL 0,
TGR_CURRENT 0, SAFETY_TMR 0x13.

## 2. What iOS 16 expects [obs: 20H392 dyld cache, names and addresses only]

```
Control Center FlashlightModule.bundle   Info.plist UIRequiredDeviceCapabilities: camera-flash
  -> SpringBoardUI SBUIFlashlightController  KVO on AVFlashlight available / overheated / flashlightLevel;
                                             turnPowerOnWithError:, setFlashlightLevel:withError:, turnPowerOff
  -> AVFCapture AVFlashlight                 +hasFlashlight = MGGetBoolAnswer("camera-flash"); -init returns nil
                                             without it or without a FigFlashlight
  -> CMCapture FigFlashlightRemote           FigXPC client of mach service com.apple.coremedia.flashlight
  -> mediaserverd (MachServices of com.apple.mediaserverd.plist): FigStartCaptureServers (CMCaptureCore)
     looks up FigFlashlightServerStart by name -> CoreMedia FigXPCServerStart(name, callbacks, NULL, &server)
  -> CMCapture FigFlashlight                 BWFigCaptureDeviceVendor copyStreamForFlashlightWithPosition:...
                                             a FigCaptureStream of the camera (H10 ISP firmware, AppleH10CamIn)
```

MobileGestalt `camera-flash` (handler 0x19c563598) is the **presence** of property `flash` in
`IODeviceTree:/product/camera`. The torch itself is a property of the ISP capture stream: on an
iPhone X the strobe belongs to the camera stack (AppleH10CamIn + ISP firmware). **No small IOKit
service satisfies that**: FigFlashlight needs a whole capture device (vendor, stream, ISP). So the
fallback the task allows is used: a sysctl in the kernel and a small userland piece that serves the
flashlight's own XPC service.

FigXPC messages of FigFlashlightRemote (opcode = FourCC, keys `.objectID`, `.payload`):

| opcode | from | reply |
| --- | --- | --- |
| `crea` | FigFlashlightRemoteCreate | `.objectID` uint64 (server: FigXPCServerAssociateObjectWithConnection) |
| `disp` | Finalize | none (Disassociate) |
| `avai` / `heat` | IsAvailable / IsOverheated | `.payload` bool |
| `pwr1` / `pwr0` | PowerOn / PowerOff | status only |
| `slvl` | SetLevel, `.payload` double | status only |
| `glvl` | GetLevel | `.payload` double |
| `notf` (no reply) | NotifyForCurrentState | server posts the three notifications |

Notifications (CMNotificationCenter, posted on the served object, forwarded by FigXPC):
`FlashlightAvailable`, `FlashlightLevel`, `FlashlightOverheated`, payload `{FlashlightValue: NSNumber}`
(bool, float, bool). AVFlashlight's `_handleNotification:payload:` turns them into KVO changes.

## 3. Design

```
SpringBoard (AVFlashlight, unchanged)
   | XPC com.apple.coremedia.flashlight
mediaserverd + ocean-torch.dylib (kern.exec_inject, dev payload --torch)
   | __interpose FigXPCServerStart: for this one name, our two handlers instead of CMCapture's
   | sysctl kern.ocean_torch (permille), kern.ocean_torch_state (1 s poll)
xnu bsd/dev/ocean_torch.c (2121) -> ocean_spmi_chnl_write / obs reads (2120) -> PMI632 0xd300
```

- **Kernel 2120** `ocean_spmi_chnl_write()` in bsd/dev/ocean_keys.c: one-byte EXT_WRITEL on the APID's
  channel (WDATA0, command, status DONE without error), under the same lock as every observer read.
- **Kernel 2121** `bsd/dev/ocean_torch.c`, started from `ocean_keys_init()`:
  - off unless **boot-arg `oceantorch=1`** (cap 100 mA) or `oceantorch=MA` (25..200 mA cap);
  - **hard ceiling 200 mA** (code 15), the lowest stock torch value (stock torch default 300 mA,
    max 500 mA); torch only (safety timer off, no flash pulse), LED1 only, IRES 12.5 mA;
  - start: checks the apps EE owns the flash APID, logs the registers, forces the off state;
  - every write read back; no VREG_OK while enabling refuses the on; a 500 ms check while on turns the
    LED off on a fault (INT_RT_STS bit 0, EN or current changed); **auto-off** after
    `oceantorchto=SECONDS` (default 300, 10..1800);
  - `oceantorchtest=1`: one 3 s blink at half the cap 20 s after start, no userland;
  - `kern.ocean_torch` (int, permille of the cap, 0 = off): readable by all, written only by root or
    by a process named mediaserverd running as uid 501; `kern.ocean_torch_state` (1 available, 2 on,
    4 fault, 8 timed out, cap mA / 4 in bits 15:8).
- **tools/oceandev/ocean-torch.c** (ocean-torch.dylib, MIT): interposes CoreMedia's
  FigXPCServerStart in mediaserverd. For `com.apple.coremedia.flashlight`, when kern.ocean_torch_state
  answers, it starts the FigXPC server with its own handlers (the table in section 2), one served
  CF object, a serial queue for notifications, and a 1 s timer that reads the kernel state back
  (auto-off or fault -> level 0, fault -> overheated). Without the kernel driver it passes the call to
  CoreMedia unchanged (stock behaviour). Level 0..1 maps to permille of the cap.
- **ADT** (tools/mkadt_ocean.py): `OCEAN_CAMERA_FLASH=1` adds `/product/camera` with only `flash`.
  tools/mkboot-xnu.sh sets it whenever the boot-args contain `oceantorch=N`, N != 0. The MobileGestalt
  hash changes, so the payload's `mgcache` line moves the cache aside (docs/mobilegestalt.md §2).
- **Payload** (tools/ocean-devpayload.sh `--torch`): lib/ocean-torch.dylib and the m9.conf lines
  `inject lib/ocean-torch.dylib mediaserverd`, `kickstart com.apple.mediaserverd`,
  `watch mediaserverd 900 4` (4 crashes in 15 min take the library out again).

Nothing on the root image changes (no plist edit); without `oceantorch=` and `--torch` everything is
as before.

## 4. Boot test (main session)

```
tools/oceandev/build.sh                                   # build/oceandev/ocean-torch.dylib
tools/ocean-devpayload.sh [usual options] --torch build/devpayload-torch.img
tools/mkboot-xnu.sh --devpayload=build/devpayload-torch.img KERNEL-2121 OUT.img "<usual args> oceantorch=1 oceantorchtest=1 oceantorchto=60"
```

Boot-arg cost: ` oceantorch=1` 13 bytes, ` oceantorchtest=1` 17, ` oceantorchto=60` 17 (47 in all;
mkboot-xnu.sh refuses more than 607). Boot 1 also moves the MobileGestalt cache (new ADT hash);
SpringBoard is only sure to see camera-flash (the Control Center button) from **boot 2** on (same
image again; `oceantorchtest=1` can be dropped then).

Log lines, in order:

| when | line | meaning |
| --- | --- | --- |
| kernel start | `OCEAN TORCH: flash apid N (owner 0), schgm apid M: type ... en 0 ... reads ok` | channel found, apps owns it; type/subtype non-zero |
| | `OCEAN TORCH: ready, cap 100 mA (ceiling 200), auto-off 60 s; kern.ocean_torch` | driver on |
| +20 s (test) | `OCEAN TORCH: self-test: on ...`, `OCEAN TORCH: on, level 500/1000, code 3 = 50.0 mA ...`, `OCEAN TORCH: off (request)`, `self-test done` | **LED lit for 3 s** |
| payload | `inject: kern.exec_inject = ... ocean-torch.dylib mediaserverd`, `kickstart com.apple.mediaserverd: ...` | |
| mediaserverd | `topaz: mediaserverd starts WITH DYLD_INSERT_LIBRARIES` (if logged), `ocean-torch[mediaserverd]: serving com.apple.coremedia.flashlight from kern.ocean_torch` (only if mobile may open /dev/console), and the kernel's `OCEAN TORCH: state read by mediaserverd[PID]` | interposer ran |
| CC toggle | `OCEAN TORCH: on, level 1000/1000, code 7 = 100.0 mA ...`, then `OCEAN TORCH: off (request)` | the UI path works |
| timeout | `OCEAN TORCH: off (auto-off timeout)` after oceantorchto s | |

Failure lines: `no arbiter channel`, `owned by EE N, not apps` (writes impossible: stop), `write ... failed, arbiter status` / `reads back` (SPMI write path), `no VREG_OK from the charger's flash block` (power path: see 6), `fault: ...`, `write refused for NAME[PID]`, `kern.ocean_torch_state unavailable ... stock flashlight server` (dylib without the kernel boot-arg).

If `state read by mediaserverd` never appears: the interpose did not apply (dyld did not patch
CMCapture's call inside the shared cache) or the inject failed. Fallback then: the same handlers
behind ObjC swizzles of AVFlashlight in SpringBoard (section 6).

## 5. Optional read-only Android check (main session only, not done here)

To compare with the registers the kernel logs (LineageOS, root):
```
adb shell su -c 'ls /sys/class/leds'                                # led:torch_0, led:switch_0, ...
adb shell su -c 'cat /sys/class/leds/led:torch_0/max_brightness'    # 500 expected (max-current)
adb shell su -c 'ls /sys/kernel/debug/regmap/ | grep -i spmi'
adb shell su -c 'cat /sys/kernel/debug/regmap/<spmi0-03 entry>/registers' | grep -E "^d3(0[45]|4[0-9a-d]|10)"
adb shell su -c 'cat /sys/kernel/debug/regmap/<spmi0-02 entry>/registers' | grep -E "^a60[78]"
```
Read only: do not write brightness files from Android for this check.

## 6. Open points [inf]

- dyld4 interposing of a shared-cache-internal call (CMCapture -> CoreMedia) is expected to work
  through the cache's patch table; not yet seen on the phone.
- The served object is a CF dictionary rather than a FigFlashlight CMBaseObject; FigXPC only keeps a
  weak reference and posts on it. AVConferenced clients get the same object (no per-client one).
- PMI632 VREG_OK comes from the charger's flash block; we never write charger registers (Linux
  writes only SOC thresholds and headroom mode there). If VREG_OK never comes, read 0xa608 (the log
  prints it) before changing anything.
- MOD_CTRL off at each off; Linux keeps a reference count across switches (one switch here).
- Brightness levels: AVFlashlight level x cap (Control Center's 4 steps -> 25-100 % of 100 mA).
