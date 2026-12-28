# Display scaling: the 720x1520 panel at @2x (360x760 points), 1:1 pixels

Collected 2026-12-28 by static analysis on the PC (iOS 16.7.16 / 20H392 dyld cache in
`build/dyld/`, the D22AP device tree in `build/ipsw-x/d22ap.adt`, a read-only copy of the phone's
MobileGestalt cache from `build/iosroot-phone.img`, the panel photo
`device-info/photos/2026-12-24-probe-v2-fine-stripes.jpg`). Names, facts and addresses only, no
Apple code. Addresses are unslid dyld-cache addresses. Method as in docs/wallpaper-statusbar.md §5
(`a2s.cache` symbol table, CFString/ADRP+ADD xrefs, `rz-asm` for reading).

Labels: **[obs]** seen in a binary, the device tree, the cache file or a log; **[inf]** inferred,
not checked on the phone.

## 0. Summary

| | now (boots up to 96) | chosen |
| --- | --- | --- |
| framebuffer | 720x1520, copied 1:1 into the panel (`sweetfb_native=1`) | unchanged |
| `/chosen display-scale` (ADT) | 3 | **2** (`tools/mkadt_ocean.py`, `OCEAN_DISPLAY_SCALE` overrides) |
| MobileGestalt `main-screen-scale` | 3.0, **precached** in com.apple.MobileGestalt.plist | 2.0 after the cache is rebuilt (one-time root change, §3) |
| UIScreen | 240 x 506.67 points @3x | **360 x 760 points @2x** |
| SpringBoard screen type | fallback type 4 (iPhone X Display Zoom, 320x693 pt), does not fit in 240 pt | type 4 again, now it fits (360 >= 320, 760 >= 693) |
| status bar | `_UIStatusBarVisualProvider_LegacyPhone` (centred clock, under the notch) | **`_UIStatusBarVisualProvider_Split1125`** (iPhone X split: time left, indicators right) |

Why @2x: it is the only scale that gives integral point sizes on this panel (720/2 = 360,
1520/2 = 760; @3x gives 506.67 points), it is the scale Motorola's Android uses on it
(`ro.sf.lcd_density = 320` in `device-info/getprop.txt`, i.e. 2.0x, 360x760 dp), and 360x760
points is larger than the smallest notched-iPhone layout SpringBoard has (320x693), so the home
screen, the keyboard and the apps get a phone-sized canvas instead of 240 points.

Why it stays crisp: the scale only changes how many pixels a point is. CoreAnimation still renders
the display at its mode size, 720x1520 pixels, and the kernel copies each frame into the panel
without scaling (`AppleCLCD` SwapEnd: memcpy of the layer surface, SweetFramebuffer.cpp "Copy each
enabled layer's surface into the panel memory (no scaling)"). No canvas/scaler step is involved:
iOS's non-1:1 modes (Display Zoom, the Plus phones' 1242->1080 downsample) need a canvas size
different from the display size and the hardware scaler, which this port does not use (the
iPhone X 1125x2436 presentation needed AppleM2ScalerCSCDriver and never swapped, PORTING-PLAN.md
"Display: with the presented size 1125x2436"). The only resampling left is inside images: the system's asset catalogs carry
iPhone X (@3x) renditions, which UIKit draws at 2/3 size on a @2x screen, exactly as on any @2x
iPhone given @3x-only assets.

## 1. Where the scale comes from

### 1.1 MobileGestalt computes it from the device tree [obs]
libMobileGestalt (`/usr/lib/libMobileGestalt.dylib`, `__text` 0x19c556440) has one screen-info
routine (starts 0x19c560a54, source file `MGIOMFBSupport.c`):
- reads `IODeviceTree:/chosen` `display-scale` (integer, default 0) and `display-rotation`
  (helper 0x19c57c95c);
- reads the size from IOMobileFramebuffer (`IOMobileFramebufferGetMainDisplay`,
  `...GetDisplaySize`; width = the smaller, height = the larger value) and
  `...GetDotPitch`;
- looks the (width, height, scale, pitch) tuple up in a fixed table of Apple screens to get
  `main-screen-class`. Known @2x/@3x phone entries are e.g. 750x1334@2 326 ppi, 828x1792@2,
  1125x2436@3 458 ppi (class 15), 1170x2532@3, 1242x2688@3. There is no 720x1520 entry at any
  scale; an unknown tuple logs *"screen parameters are unexpected: MGScreenClass..."* and gives
  class -1 (as today), nothing else fails;
- returns {width, height, pitch, (float)scale, rotation, class}.
So `main-screen-scale` = `/chosen display-scale` (iBoot fills it on real iPhones; the shipped
D22AP tree has 0 there), `main-screen-width/height` = the framebuffer's display size,
`main-screen-pitch` = its dot pitch (AppleCLCD reports 458, `SWEET_FB_DOT_PITCH`).

### 1.2 CoreAnimation, FrontBoard and UIKit take it from MobileGestalt [obs]
- `-[CADisplayMode preferredScale]` (QuartzCore 0x18836b7a8): a mode's explicit scale if set;
  else for the built-in display `MGGetFloat32Answer("main-screen-scale", 2.0)`; else (external)
  2 when wider than 1080, otherwise 1. `CADeviceInternalDisplayScale` reads the same key.
- `-[FBSDisplayMode _initWithCADisplayMode:scale:rotation:]` / `-[FBSDisplayMode _caPreferredScale]`
  (FrontBoardServices) carry that scale into `FBSDisplayConfiguration`, from which UIKit's
  `UIScreen` scale and bounds come. SpringBoardFoundation's `SBFMainScreenScale` is the
  SpringBoard side of the same value.
- The display size in pixels is the mode CoreAnimation reads from AppleCLCD (`TimingElements`,
  `publishModes()`, 720x1520 with `sweetfb_native=1`), so bounds = 720/scale x 1520/scale.

### 1.3 MobileGestalt caches it [obs]
- The cache is `/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist`
  (`CacheVersion`, `CacheUUID`, `CacheData`, `CacheExtra`). It is thrown away only when the build
  or the build UUID changes, the release type changes, or the file is missing (*"Cache file did
  not exist. Rebuilding."*). A device tree change does **not** invalidate it.
- The question table (in libMobileGestalt `__DATA_CONST,__const`, 0xa0-byte entries: key pointer
  at +0, flags byte at +0x98 (bit 4 = precacheable), signed 16-bit cache index at +0x9a, type at
  +0x9c) has `main-screen-scale` (obfuscated `SNfDJgQFV2Xj7+WnozcJPw`) precacheable, index 380,
  type 7 (float). `_MGWriteCache` (0x19c58e28c) writes `CacheData` as 0x1290 bytes of 8-byte
  slots followed by 594 "present" bytes (0x14e2 bytes in all).
- The phone's cache (copy in `build/iosroot-phone.img`, CacheVersion 20H392): slot 380 present,
  **3.0f** (byte offset 3040). Also precached: `main-screen-pitch` 458, `DeviceCornerRadius` 39.0,
  `DeviceClassNumber` 1; `MainScreenCanvasSizes` (CacheExtra) = 720x1520; `ArtworkTraits`
  (CacheExtra) = phone, subtype 2436, scale factor 3. `main-screen-width/height` are not cached.
- Consequence: the ADT change alone does nothing on this phone until the cache is moved aside
  once (§3). Then MobileGestalt answers from the device tree again and writes a new cache.
  Since then this is automatic: the payload's `mgcache` line moves the cache whenever the ADT hash
  changes (docs/mobilegestalt.md §2).

## 2. What the userland does with 360x760 @2x

### 2.1 SpringBoard screen type (home screen grid, display shape) [obs]
`_SBHScreenTypeForCurrentDevice` (SpringBoardHome, block 0x1c5303d1c) calls `__SBHScreenTypeLookup`
(0x1c5321634) with the device class, `SBFEffectiveHomeButtonType` (2: no home button),
`SBFEffectiveArtworkSubtype` (2436), the main screen's reference bounds in points and its scale.
- It first looks for an exact screen specification (`SBHEnumerateScreenTypes`,
  `SBHScreenSpecificationEqualToScreenSpecification`). Sizes known (`SBDisplayMetrics`): 320x480,
  320x568, 375x667, 414x736, 320x693, 375x812, 390x844, 414x896, 428x926, 393x852, 430x932 and the
  iPads. 360x760 is not one of them.
- Fallback for a phone without a home button: the largest notched type that fits,
  `BSSizeGreaterThanOrEqualToSize`: >= 430x932, 428x926, 414x896, 393x852, 390x844, 375x812, else
  **type 4**. `SBHGetScreenSpecification(4)` = 320x693 points, scale 3, subtype 2436: the iPhone X
  in Display Zoom.
- So both today (240x506) and @2x (360x760) end in type 4. Today its 320-point layout is cut to
  240 points (the boot 96 screenshot: two icon columns, a three-icon dock). At @2x it fits with
  40 points to spare [inf: grid spacing spreads or centres; not checked].

### 2.2 The notch (exclusion area) [obs]
- SpringBoard publishes the display shape with `+[UISDisplaySingleRectShape(SpringBoard)
  sb_thisDeviceDisplayShape]` -> `sb_displayShapeForScreenType:` (0x1c5c3e348) for that screen
  type, in `+[UISDisplayContext(SpringBoard) sb_embeddedDisplayDefaultContext]` (`setExclusionArea:`).
  Type 3 and 4 both use the iPhone X notch in pixels, x 249, y 0, 627 x 90, divided by the
  type's native scale (`__SBHNativeScaleForScreenType`: 3 for type 3, 3 x 375/320 = 3.5156 for
  type 4).
- Type 4 therefore gives the rect **x 70.8, y 0, 178.4 x 25.6 points**. UIKit gets it as
  `-[UIScreen _exclusionArea]` (from its `_UIDisplayInfoProvider`, filled from the display context
  over XPC).
- The real notch, measured on the panel photo (white screen; the screen is 1051 photo pixels for
  720 panel pixels): about 273 px wide at the top edge, 192 px at its bottom, about 55 px deep,
  centred; i.e. at @2x about x 111.5 to 248.5 points, 27.5 points deep. The display corners
  have a radius of about 48 px (24 points).
- SpringBoard's rect is not centred on a 360-point screen (it was made for 320): its left edge
  (70.8) is left of the real notch, its right edge (249.2) just right of it (248.5). Everything
  the status bar puts outside the rect is outside the real notch.

### 2.3 The status bar provider [obs]
- Selection (docs/wallpaper-statusbar.md §1.2): the automatic walk needs `nativeDisplayWidth` =
  720 pixels and fails (Split1125/1080/1170/1242/828/1284 only; FixedSplit off by Jindo).
  The `com.apple.UIKit` override `UIStatusBarVisualProviderClassName` is taken as is.
- Class tree (superclass pointers): `_Split1125`, `_Split1080_Wide`, `_Split1170(_Wide)`,
  `_Split1242`, `_Split1284(_Wide)`, `_Split828` -> **`_UIStatusBarVisualProvider_FixedSplit`** ->
  `_Split` -> `_Phone` -> `_iOS`; `_Split1080` -> `_Split1125`.
- FixedSplit lays out from the live screen, not from constants: `-notchRect`
  (0x189abac64) = `[[statusBar _effectiveTargetScreen] _exclusionArea].rect` x `_nativeScale` /
  `_scale`; `-notchSize` = its size; `-bottomLeadingWidth` = floor(notchRect.x) minus a margin;
  `-referenceWidth` = `nativeBounds.width / scale` (or `+referenceScreenScale` where a subclass has
  one, only Split1080 does: 2.88); `-nativeDisplayWidth` = `nativeBounds.width`. The class
  methods `+nativeDisplayWidth` / `+notchSize` (Split1125: 1125, 209x30) are only used by the
  automatic matching.
- What the subclasses change is the look: `+height` (Split1125 44, Split828 48, Split 47),
  pill sizes, fonts. **Split1125 is the iPhone X status bar** (44-point bar, the same 44 points as
  the top safe area below).
- Expected layout at 360x760 [inf]: leading region 0 to 70.8 points (time, centred in it),
  notch gap 70.8 to 249.2, trailing region 249.2 to 360 (signal, Wi-Fi, battery, right aligned).
  The time sits clear of the real notch (which starts at 111.5); the indicators are right aligned
  far from 249. Slightly asymmetric (the gap is 20 points left of centre) because SpringBoard's
  rect is the 320-point one.

### 2.4 Safe areas and the home indicator [obs]
- `+[UISApplicationSupportDisplayEdgeInfo defaultDisplayEdgeInfoForceInsets:]` (UIKitServices,
  block 0x19345519c) reads `ArtworkTraits`/`ArtworkDeviceSubType` and `HomeButtonType`. For the
  notched subtypes (1792, 2340, 2436, 2532, 2556, 2688, 2778, 2796) it sets the portrait safe
  area to top 44 (2436, 2688; 48 for 1792, 50 for 2340, other values for the newer ones) and
  bottom 34. Subtype 2436 stays (ADT `/product`, cached), so: **top 44,
  bottom 34 points** at any scale.
- At @2x that is 88 px at the top (the notch is 55 px) and 68 px at the bottom (home indicator
  zone). Nothing draws content under the notch; the bottom keeps the iPhone X home indicator.

### 2.5 Other values that stay iPhone X [obs, effect inf]
- `ArtworkDeviceScaleFactor` 3 / subtype 2436 (`/product`, CacheExtra): asset selection and
  app-thinning traits stay iPhone X; images are @3x and drawn at 2/3. Not changed: a subtype
  that is not 2436 would move SpringBoard and the safe areas off the notched-phone paths above.
- `DeviceCornerRadius` 39 points (fallback value: the tree has no `/product display-corner-radius`)
  is 78 px at @2x vs about 48 px on the glass: rounded corners of cards and the switcher a bit
  too round. Cosmetic, left as is.
- `main-screen-class` stays -1 (unknown screen), as today.

## 3. The change

1. **ADT (committed, RAM boot):** `tools/mkadt_ocean.py` writes `/chosen display-scale = 2`.
   `OCEAN_DISPLAY_SCALE=3 tools/mkboot-xnu.sh ...` builds the old value. Needs
   `sweetfb_native=1` (the default boot-args of `tools/mkboot-xnu.sh` have it): without it the
   framebuffer presents 1125x2436 and 2 would give 562x1218 points with a cropped window.
   No kernel patch: AppleCLCD already presents the panel at its real size and copies 1:1.
2. **MobileGestalt cache (root image, one-time, needs the user's OK):**
   `tools/ocean-root-tweaks.py MOUNTED_ROOT --ogpu-only --mg-cache-reset` moves
   `/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist`
   (8012 bytes in the Dec 27 copy) to `/private/var/ocean/orig/com.apple.MobileGestalt.plist.0`
   (creating `/private/var/ocean/orig`, root 0755, if missing). Nothing is edited or deleted.
   libMobileGestalt rebuilds the file on the next boot from the device tree. (Alternative, not
   implemented: patch the float at CacheData byte offset 3040 from 3.0 to 2.0.)
3. **Status bar preference (payload, ocean-putfile; the key was already approved):**
   `tools/ocean-devpayload.sh --uikit-prefs OUT.img` adds `bin/ocean-putfile`,
   `prefs/com.apple.UIKit.plist` and the line
   `wait bin/ocean-putfile /private/var/ocean/dev/prefs/com.apple.UIKit.plist /private/var/mobile/Library/Preferences/com.apple.UIKit.plist 501 501 600`.
   The file (binary plist, 190 bytes, md5 6cacd19eec7d0946383a25d02375225f) is:
   ```xml
   <dict>
     <key>UIPreferredContentSizeCategoryName</key><string>UICTContentSizeCategoryM</string>
     <key>UIStatusBarVisualProviderClassName</key><string>_UIStatusBarVisualProvider_Split1125</string>
   </dict>
   ```
   It replaces boot 96's file (which had only the status bar key, LegacyPhone). The text size key
   is the value the root had in that file before boot 96 overwrote it (Dec 27 copy).
   `--uikit-prefs=CLASS` writes another class (e.g. `_UIStatusBarVisualProvider_LegacyPhone`).
   Use Split1125 only together with step 2: at @3x (240 points) the 320-point notch rect does not
   fit and the trailing region would be empty or negative.

## 4. Boot and test

1. Kernel: the CI kernel as for boot 96 (no xnu change).
2. Payload: `tools/oceandev/build.sh`, then the boot 96 payload plus the new option, e.g.
   `tools/ocean-devpayload.sh --uikit-prefs [boot 96's other options] build/devpayload-97.img`;
   check that the listed devpayload.conf has the `wait bin/ocean-putfile ...` line.
3. Boot image: `tools/mkboot-xnu.sh --devpayload=build/devpayload-97.img KERNEL build/boot97.img "<boot 96 boot-args>"`
   (display-scale 2 is now the default; check with `python3 -I tools/mkadt_ocean.py build/ocean.adt --dump | grep display-scale`).
4. Root (after the user's OK): pull the current `/data/iosroot.img` (or use the exact copy of what
   the phone holds), copy it, `fsck.hfsplus -fy COPY`, `sudo mount -t hfsplus -o loop,force COPY MNT`,
   `sudo python3 -I tools/ocean-root-tweaks.py MNT --ogpu-only --mg-cache-reset`, `sudo umount MNT`,
   `fsck.hfsplus -fy COPY`, then `python3 -I tools/ocean-image-sync.py ORIG COPY` (adb root, Android up).
5. Boot (`tools/ocean-boot.sh` as usual), screenshot (`tools/ocean-screenshot.py`).
   Expected [inf]: icons about 2/3 of today's size, four columns and a four-icon dock; clock and date on
   the lock screen smaller; status bar with the time on the left of the notch and signal/Wi-Fi/
   battery right of it, no red bar; content starting 88 px down; home indicator at the bottom.
   The kernel log should still say `SWEET FB: modes published: 720x1520`.
   - Still 240 points (same icon size as boot 96): the cache was not moved, or was rebuilt before
     the ADT changed. Check the ADT and that `/private/var/ocean/orig/com.apple.MobileGestalt.plist.0`
     exists on the root.
   - Status bar wrong but scale right: payload with `--uikit-prefs=_UIStatusBarVisualProvider_LegacyPhone`.
6. Rollback: `OCEAN_DISPLAY_SCALE=3` for the boot image plus `--mg-cache-reset` again (or put the
   saved cache file back), and the LegacyPhone payload.
