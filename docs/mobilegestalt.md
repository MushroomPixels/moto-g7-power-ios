# MobileGestalt on ocean: how answers come from our device tree, automatic cache rebuild, audit

Collected 2026-12-28 by static analysis on the PC (iOS 16.7.16 / 20H392 dyld cache in
`build/dyld/`, read with `build/glre/dsc.py`; the D22AP device tree `build/ipsw-x/d22ap.adt`; our
tree from `tools/mkadt_ocean.py`; phone facts from `device-info/`). Names, facts and addresses
only, no Apple code. Addresses are unslid dyld-cache addresses.
Labels: **[obs]** seen in a binary, a tree or a log; **[inf]** inferred, not checked on the phone.

## 0. Summary

- libMobileGestalt answers about 790 questions. Roughly 210 of them read `IODeviceTree` (mostly
  `/product` and its child nodes, `/chosen`, `/buttons`, `/arm-io/*`), about 250 depend only on the
  device class taken from the product type (`iPhone10,3` -> iPhone), and the rest come from IOKit
  services, sysctl/host_info, IOMobileFramebuffer (the kernel's AppleCLCD) or other daemons.
- Most answers are **precached** in `com.apple.MobileGestalt.plist`, and that cache is rebuilt
  only when the iOS build changes or the file is missing. An ADT change used to need a manual cache
  move (boot 99 for the @2x scale, docs/m9-bringup.md §14 for the sRGB gamut).
- **Now automatic (§2):** `tools/mkboot-xnu.sh` puts a hash of the ADT into the boot-args
  (`oceanmg=`). The payload's loader compares it with `/private/var/ocean/mg-adt-stamp` and moves
  the cache aside when they differ. **This writes to the phone's iOS root by itself whenever the
  ADT changes**: it renames exactly the one cache file into `/private/var/ocean/orig/` (never
  deletes anything) and rewrites the stamp file. The user approved cache moves for the display
  fixes; the mechanism is limited to that file.
- **Audit (§3):** besides the gamut fix (a305b97) three `/product` values now describe the real
  panel: `oled-display` 0 (LCD), `supports-burnin-mitigation` 0, and a `display-corner-radius`
  (48 px / display-scale, so 24 points at @2x instead of the 39-point iPhone X fallback). Each has
  an `OCEAN_*` variable that restores the iPhone X value. The product type, ArtworkDeviceSubType
  2436, the artwork scale factor and the graphics feature-set class stay iPhone X on purpose.

## 1. How MobileGestalt derives and caches answers

### 1.1 The question table [obs]
- `/usr/lib/libMobileGestalt.dylib` (`__TEXT,__text` 0x19c556440) has a question table in
  `__DATA_CONST,__const` of 0xa0-byte entries: +0x00 key (the obfuscated name, a C string),
  +0x08 handler, +0x98 flags (bit 4 = precacheable), +0x9a signed 16-bit cache index, +0x9c type.
  792 entries are used (e.g. 0x1d730cae0 = `HasExtendedColorDisplay`, handler 0x19c566a88).
- Obfuscated keys are `base64(md5("MGCopyAnswer" + name))[:22]`. Hashing every C string in the
  dyld cache names 381 entries. The exported `MobileGestalt_get_*` / `MobileGestalt_copy_*`
  wrappers (one key each) name 611. Many device tree property names inside the handlers are
  obfuscated the same way; hashing every property name of the D22AP tree and of ours resolves
  them (e.g. `fxnMXVRwuznDzWhoDCxb2A` = `oled-display`).

### 1.2 Kinds of handlers [obs]
| kind | helper | rule |
| --- | --- | --- |
| DT integer | 0x19c57cc98 -> 0x19c57c95c | `IODeviceTree:<path> <prop>` as a 4-byte number; true if != 0; missing -> 0 |
| DT presence | 0x19c559970 | true if the property **exists**, whatever its value |
| DT data / string | 0x19c55b368, 0x19c57ce1c, 0x19c55b154 | raw bytes or strings (`artwork-display-gamut`, `display-corner-radius`, `side-button-location`, ...) |
| DT node | 0x19c584b44 / 0x19c584c44 | presence of a node such as `/arm-io/uart3/stockholm` (NFC), `/arm-io/disp0` (always-on) |
| device class | 0x19c55f588 | dispatch_once over the product type prefix (`iPhone`, `iPad`, ...): 251 callers |
| IOKit service | | `IOPMPowerSource` (battery), HID matching (ALS), `IONetworkController` (MACs), BiometricKit (`PearlIDCapability`) |
| kernel | | `host_info` (CPU type/subtype), `sysctlbyname("hw.memsize")`, `statfs` (DiskUsage), IOMobileFramebuffer (screen) |

The screen routine (`MGIOMFBSupport.c`, display-scaling.md §1.1) combines IOMobileFramebuffer's
size and dot pitch with `/chosen display-scale` and `display-rotation`.

### 1.3 The cache [obs]
`/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist`,
details in docs/display-scaling.md §1.3: rebuilt when the build, build UUID or release type
changes or the file is missing, **not** when the device tree changes. Every value changed in §3 is
precacheable (flags bit 4): `HasExtendedColorDisplay` index 327, `ArtworkTraitDisplayGamut` 32,
`ArtworkTraits` 33, `OLEDDisplay` 407, `supports-burnin-mitigation` 516, `DeviceCornerRadius` 97,
`main-screen-scale` 380. Without a rebuild the new ADT changes none of them.

## 2. Automatic invalidation: the ADT stamp

### 2.1 Pieces
1. `tools/mkadt_ocean.py OUT --mg-hash` writes the ADT and prints `mg_hash()`: SHA-256 (first 16
   hex digits) over every node and property in tree order, **except** `/chosen random-seed` (new
   each build), `AAPL,phandle`, and the nodes no handler reads: `/ocean-firmware`,
   `/ocean-emmcroot` (changes whenever iosroot.img is re-pinned), `/ocean-pstore`, `/pram`,
   `/sweet-fbcon`. Hashing the whole rest (not just the ~210 properties of §3) means a property we
   missed can only cause one extra rebuild, never a stale answer. `OCEAN_MG_HASH_EXTRA` is mixed in.
2. `tools/mkboot-xnu.sh` sets `OCEAN_MG_HASH_EXTRA` to the `sweetfb_*` boot-args (they decide the
   framebuffer size and pitch the kernel reports to MobileGestalt) and appends
   `oceanmg=<hash>` to the boot-args (kept as is if the boot-args already have one). It prints
   `MobileGestalt ADT hash H: boot-arg oceanmg=H` and now refuses boot-args over mkpayload.py's 607
   bytes (they used to be cut off silently; the defaults are 432 + 25).
3. `tools/ocean-devpayload.sh` starts every payload's m9.conf with the line `mgcache` (so the
   payload's own loader runs it, whatever loader the root has; it is the first job of the boot,
   before any kickstart). `--no-mgcache` leaves it out.
4. `ocean-devload` (`do_mgcache`, tools/oceandev/ocean-devload.c):
   - no `oceanmg=` boot-arg (a boot image from before this change), or not 8-32 lower-case hex
     digits: nothing is touched;
   - hash == the first line of `/private/var/ocean/mg-adt-stamp`: nothing is touched;
   - otherwise (different, or no stamp yet): if the cache exists it is `rename()`d to
     `/private/var/ocean/orig/com.apple.MobileGestalt.plist.N`, N = the lowest free of 0-9 (the
     numbering `ocean-putfile --move-mg-cache` and `ocean-root-tweaks.py --mg-cache-reset` use;
     boot 99's copy is `.0`). Then the stamp is written (`mg-adt-stamp.new`, fsync, rename).
   - All of .0-.9 taken: the cache is **not** moved and the stamp is not updated (so the next
     boot tries again); move old copies off the phone by hand. Nothing is ever deleted.
   - A failed rename leaves the stamp alone too.

### 2.2 What it writes on the phone
Only when the hash changed (or on the first boot with a stamp-aware payload, since there is no
stamp yet): one rename of the cache file into `/private/var/ocean/orig/` (created 0755 if
missing), and `/private/var/ocean/mg-adt-stamp` (0644, root). Nothing else on the root, and only
with a payload booted without `oceandev=0/1`. libMobileGestalt then writes a fresh cache from the
current ADT the next time a process with access to the cache asks a question.

### 2.3 Timing [inf]
launchd starts com.ocean.devpayload together with the other early daemons, so some processes
read the old cache into memory before `mgcache` moves it. They keep the old answers until they
exit (a process only writes the cache when it found none at its start, so they do not put the
old one back). With `--m9` backboardd is restarted after `mgcache` (kickstart) and gets the new
answers in the same boot; everything else gets them for sure from the **next** boot. So after an
ADT change: boot once (cache moved), then judge UI behaviour on the boot after.

### 2.4 Rollback
`OCEAN_*` variables of §3 for the old ADT values; the hash changes again, so the cache is rebuilt
again by itself. The moved copies stay in `/private/var/ocean/orig/` and can be put back by hand.
`--no-mgcache` (payload) turns the mechanism off; so does a boot image without `oceanmg=`.

## 3. Audit: what MobileGestalt reports from our tree

Our ADT has its own `/`, `/chosen`, `/cpus`, `/arm-io` (gic, wdt, disp0 only), `/buttons`,
`/defaults`, and the **properties** of D22AP's `/product` (not its child nodes `camera`,
`facetime`, `maps`, `haptics`, `audio`). Values below: X = D22AP tree, ours = `mkadt_ocean.py`.

### 3.1 Changed (UI/GPU paths) [obs for the reads, inf for the effects]
| key (DT source) | iPhone X | ours | effect | restore |
| --- | --- | --- | --- | --- |
| HasExtendedColorDisplay, ArtworkTraitDisplayGamut, ArtworkTraits.gamut (`/product artwork-display-gamut`) | P3 | **sRGB** | CADeviceUseCIF10 off: 'BGRA' swap surfaces, CA reuses them (m9-bringup §14); UIKit display gamut and asset renditions sRGB | `OCEAN_ARTWORK_GAMUT=P3` |
| OLEDDisplay (`/product oled-display`, integer) | 1 | **0** | CADeviceHasLCDPanel true (QuartzCore sets an AppleDisplay flag from it in `AppleDisplay::AppleDisplay` and reads it in HDR tone mapping); CoreBrightness, libEDR, CoreMedia, PowerlogCore also read it. LCD is the path of iPhone XR/11/SE on iOS 16 | `OCEAN_OLED=1` |
| supports-burnin-mitigation (`/product`, integer) | 1 | **0** | OLED burn-in avoidance off (an OLED-only feature) | `OCEAN_OLED=1` |
| DeviceCornerRadius (`/product display-corner-radius`, `<u32 num, u32 den>` -> num/den points; handler 0x19c565ff8) | absent -> fallback 39 pt | **48/2 = 24 pt** (48/scale) | screen-corner masks, switcher cards, sheets (UIKitCore, SpringBoardFoundation, UIKitServices, QuartzCore, WebKit read it); 39 pt was 78 px on a 48 px corner | `OCEAN_CORNER_RADIUS_PX=0` (fallback) |

`main-screen-scale` (`/chosen display-scale` 2, docs/display-scaling.md) was the earlier fix.

### 3.2 Kept iPhone X on purpose
| key (source) | value | real hardware | why kept |
| --- | --- | --- | --- |
| ProductType, HWModelStr, DeviceClass (kernel hw.machine/model, `/ compatible`, `target-sub-type`) | iPhone10,3 / D22AP | moto g(7) power XT1955-5 | the userland is the iPhone X IPSW; 251 handlers and the product tables key on it |
| ArtworkDeviceSubType (`/product artwork-device-subtype`) | 2436 | (720x1520 notched) | SpringBoard screen type, safe areas, AvailableDisplayZoomSizes (docs/display-scaling.md §2) |
| ArtworkDeviceScaleFactor (`artwork-scale-factor`) | 3 | 2 | asset thinning traits; @3x renditions drawn at 2/3 (display-scaling.md §2.5) |
| graphics-featureset-class / -fallbacks | APPLE4 / APPLE3... | Adreno 506 | asset catalog and Metal feature-set selection follow the A11 family OceanMetal presents |
| device-perf-memory-class | 4 | 3 GB phone, 1.45 GB for xnu | read with the artwork traits; lowering it is a separate experiment |
| ChipID (`/chosen chip-id`) | 0x8015 | SDM632 | CADeviceUseCompression and other A11 paths (docs/metal-ca-compositing.md) |
| HomeButtonType (`/buttons home-button-type`) | 2 | no home button | gesture UI, matches |
| marketing-name / PhysicalHardwareNameString (`product-name`), `product-description` | iPhone X | moto g(7) power | part of ArtworkTraits; only text in Settings |
| HasThinBezel (`thin-bezel`, presence), ui-reachability, side-button-location, volume-*-button-location, front-cam-offset-from-center | X geometry | power key on the right like the X's side button, camera centred in the notch | close enough; no UI path found that needs exact values |
| MicrophoneCount (`builtin-mics`) | 4 | 2 [inf] | no audio driver |
| WifiChipset `4357`, BasebandChipset `mav17` | X | Qualcomm WCNSS Wi-Fi / Qualcomm modem | no Wi-Fi or baseband driver; HasBaseband is false (no `/baseband` node) |
| security (`/chosen certificate-*`, `effective-*`, `boot-manifest-hash`, `crypto-hash-method`, `unique-chip-id`) | X / synthetic | | needed to boot; not hardware facts |

### 3.3 Hardware exists, no driver: the answer is false, which is what iOS can use [obs]
| key (source) | iPhone X | ours | phone |
| --- | --- | --- | --- |
| still-camera, RearCameraCapability (`/arm-io/isp camera-rear`), front-facing-camera, camera-flash, auto-focus, all `/product/camera` keys | true | false (no node) | rear and front cameras, flash (`qcom,camera`, `qcom,camera-flash` in device-info/ocean.dts): no camera driver. camera-flash (presence of `/product/camera flash`) becomes true with `OCEAN_CAMERA_FLASH=1`, set by mkboot-xnu.sh for boot-arg `oceantorch=N` (docs/flashlight.md) |
| DeviceSupportsHaptics (node `/product/haptics`), haptics (3rd party), closed-loop | true | false | awinic aw8624 LRA, no driver: UIKit feedback generators do nothing |
| PearlIDCapability (BiometricKit at run time), get_pearlCameraCapability | true | false [inf: no SEP/pearl device] | no Face ID; also makes CADeviceHasNotch false, which QuartzCore only uses to place its debug overlay |
| touch-id (`/arm-io mesa`) | false | false | fpc1020 fingerprint, no driver |
| NFCRadio, nfc (node `/arm-io/uart3/stockholm`) | true | false | st21nfc, no driver |
| HasBaseband, telephony paths (`/baseband` node) | true | false | modem, no driver |
| SupportsForceTouch (`/arm-io/multi-touch force-supported`) | true | false | no 3D Touch: UIKit uses the long-press paths (matches) |
| ringer-switch (`/buttons function-button_ringerab`), `button-names` without `ringerab` | true | false | no ring/silent switch (matches) |
| isPwrOpposedVol (`/buttons opposed-power-vol-buttons`) | true | false | power and volume on the same side (matches) |
| DeviceSupportsAOP, HasSEP, sika, phosphorus, AlwaysOnTime (`/arm-io/aop`, `/arm-io/sep`, `/arm-io/disp0` props) | true | false | none |
| ambient-light-sensor (HID usage match), FrameSynchronousBrightness (`/backlight`) | true | false | sensors exist (`ro.hardware.sensors=ocean`), no driver |
| `/product/audio` keys (always-listening, stereo recording, ...) | true | false | no audio driver |

### 3.4 From the kernel, not the ADT (out of scope here) [obs]
| key | ours | real |
| --- | --- | --- |
| main-screen-width/height, MainScreenCanvasSizes (IOMobileFramebuffer) | 720 x 1520 | 720 x 1520 (matches) |
| main-screen-pitch | 458 (AppleCLCD `SWEET_FB_DOT_PITCH`) | about 271 ppi (1682 px diagonal / 6.2") |
| main-screen-class | -1 (no table entry for 720x1520) | |
| CPUType/CPUSubType/CPUArchitecture (host_info) | arm64 | Kryo 250 (ARMv8.0) |
| hw.memsize users (EnhancedMultitasking, AdvancedMapRendering, OnDemandPhotoAnalysis) | about 1.45 GB | 3 GB physical |
| DiskUsage (statfs) | the pinned iosroot.img | |
| battery keys (IOPMPowerSource) | no battery service (`sweetbattery=0`) | a battery [inf: 5000 mAh spec, not in device-info] |
The pitch would need an AppleCLCD change; not done here (no kernel edits in this task).

## 4. Test plan

Offline (done): `tools/oceandev/build.sh`; `tools/oceandev/host-test.sh` (mgcache cases: no
boot-arg, bad value, first boot without stamp, same hash, changed hash, changed hash without a
cache, all ten slots taken); `python3 -I tools/mkadt_ocean.py build/ocean.adt --dump` shows
`oled-display = ''` (4 zero bytes), `supports-burnin-mitigation = ''`, `display-corner-radius =
0x200000030` (48, 2) and `artwork-display-gamut = 'sRGB'`; with `OCEAN_OLED=1
OCEAN_CORNER_RADIUS_PX=0 OCEAN_ARTWORK_GAMUT=P3` the dump equals the pre-a305b97 tree.

On the phone (next boot):
1. `tools/oceandev/build.sh`, the usual payload (it now has the mgcache line; the build output lists
   `== m9.conf` with `mgcache` first), `tools/mkboot-xnu.sh --devpayload=...`: note the printed
   `MobileGestalt ADT hash H`.
2. First boot, console:
   ```
   ocean-devload: mgcache: ADT hash (no stamp) -> H
   ocean-devload: mgcache: MobileGestalt cache moved aside to /private/var/ocean/orig/com.apple.MobileGestalt.plist.1 (iOS rebuilds it from this device tree)
   ocean-devload: mgcache: wrote /private/var/ocean/mg-adt-stamp = H
   ```
   (`.1` if boot 99's `.0` is still there.) Then the backboardd kickstart.
3. Same boot image again: `ocean-devload: mgcache: ADT hash H unchanged, MobileGestalt cache kept`.
4. Effects (best judged on the second boot):
   - no backboardd `newTextureWithDescriptor: ... format 550` / `554` warmup lines and backboardd's
     swap surfaces reused (docs/m9-bringup.md §14 list);
   - rounder screen-edge masks gone: app switcher cards and sheet corners about 24 points
     (48 px) instead of 39 (78 px) [inf];
   - nothing visibly different from the LCD flag expected [inf]; if anything regresses, rebuild
     with `OCEAN_OLED=1` (one more automatic cache move) and compare.
5. Not expected: `mgcache: no oceanmg= boot-arg` (boot image built without the new mkboot-xnu.sh),
   `already holds 10 saved caches` (clear `/private/var/ocean/orig` by hand), `rename failed`.
