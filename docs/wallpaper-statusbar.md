# Lock screen: the red "rdar:45025538" banner and the black wallpaper

Collected 2026-12-28 by static analysis on the PC (iOS 16.7.16 / 20H392 dyld cache, `build/dyld/`)
and the phone's boot logs (`device-info/logs/`). Names, facts and addresses only, no Apple code.
Addresses are unslid dyld-cache addresses (the crash lines' `slide` field is the shared-cache
slide: boot 95's `0x46c90000` maps `0x2092a7198` to `___pthread_kill+8` and `0x1d48ec4b8` to
`_abort+0x7c`).

Labels: **[obs]** seen in the binary or a log; **[inf]** inferred, not checked on the phone.

Screenshot (boot 95, `build/oceangpu/boot95-screen.png`, log `live-20261228-021422.txt`): black
background, red clock and date (the date overlaps the top of the clock), and a red bar with an
emoji and "rdar:45025538" where the status bar should be.

## 0. Summary

There are two separate problems. Neither is a GPU problem.

| symptom | cause | fix |
| --- | --- | --- |
| red "rdar:45025538" bar instead of the status bar | UIKit finds no status bar layout for a 720-pixel-wide notched screen. It then uses `_UIStatusBarVisualProvider_Fallback`, which is a red bar | set `UIStatusBarVisualProviderClassName` in the `com.apple.UIKit` defaults of `mobile` (§1.4) |
| black wallpaper | since `oceanlean=1` (boot 43+), the poster renderer process is never started: PosterBoard stops before its keybag call and before it asks for a render (§2.2). Before that, the renderer started, drew its images, and was killed with "extension check-in timeout" (§2.3) | bisect `oceanlean` (`duetexpertd` is the first suspect), then keep the renderer from blocking on the HEVC decode in mediaserverd (§3) |

PosterBoard and the poster extensions do not crash in the current boots (boots 94 and 95). They
also need no Metal device for the default poster (§4).

## 1. The red bar is UIKit's status bar fallback

### 1.1 Where the string comes from [obs]
- The cache has the string once: UIKitCore `__cstring` at `0x189f56626`, *"No status bar visual
  provider for screen %@ (width: %.2f, scale: %.2f, idiom: %ld, cornerRadius: %.2f). Please see
  rdar://45025538."*. Its CFString is at `0x1d5c6e828`.
- It has one user, `_UIStatusBarGetVisualProviderClassForScreen` (UIKitCore `0x1891aaa80`, the
  reference at `+0x234`). The function logs the message (`os_log`, UIKit log category
  "StatusBar", error level) and returns `_UIStatusBarVisualProvider_Fallback`.
- `-[_UIStatusBarVisualProvider_Fallback setupInContainerView:]` (`0x189aac47c`) builds a single
  "main" region with a `systemRedColor` background (with an alpha component). That is the red
  bar. Its `intrinsicContentSizeForOrientation:` and `clockFont` are separate small methods
  (`0x189aac454`, `0x189aac474`).
- So the bar is not a SpringBoard or PosterBoard message. It is UIKit's status bar, drawn in every
  UIKit process that shows one (SpringBoard's lock screen here).

### 1.2 How UIKit picks the layout [obs]
`_UIStatusBarGetVisualProviderClassForScreen(screen, info)`:
1. Embedded screen only (`-[UIScreen _isEmbeddedScreen]`): the result is cached in a global after
   the first call.
2. Override: `UIStatusBarVisualProviderClassName` from `_UIKitUserDefaults()`. That is
   `[[NSUserDefaults alloc] initWithSuiteName:@"com.apple.UIKit"]` (once-block at `0x1891d2c6c`).
   The value must be an NSString naming a class that conforms to the visual-provider protocol
   (checked up the superclass chain). It is honoured on any build. UIKit logs *"WARNING: Using
   overridden status bar visual provider class: %@"* (NSLog, `0x1891aadb8`).
3. Otherwise it starts from `_UIStatusBarVisualProvider_iOS` and walks
   `+visualProviderSubclassForScreen:visualProviderInfo:` (`_UIStatusBarGetVisualProviderSubclassForScreenWithVisualProviderInfo`,
   `0x189aaabd0`):
   - `_UIStatusBarVisualProvider_Phone` (`0x189ab546c`): if the screen's `_exclusionArea` (the
     notch, from the screen's display info provider) answers `rect`, it picks
     `_UIStatusBarVisualProvider_Split` when the rect's y is <= 0 and `_DynamicSplit` otherwise.
     With no exclusion area it picks `_LegacyPhone` (or `_Pad` when the internal preference
     `LegacyPhonesStatusBarUsesiPadLayout` is set).
   - `_UIStatusBarVisualProvider_Split` (`0x189ab566c`, block `0x189ab58a8`) tries nine
     subclasses: `Split1125`, `Split1080`, `Split1080_Wide`, `Split1170`, `Split1170_Wide`,
     `Split1242`, `Split828`, `Split1284`, `Split1284_Wide`. A class matches when
     `+nativeDisplayWidth` equals `CGRectGetWidth(screen._nativeDisplayBounds)` within 0.0001,
     and its `+notchSize` matches the exclusion area's size (scaled by
     `_nativeScale / referenceScreenScale`) within 0.0001.
   - The default is `_UIStatusBarVisualProvider_FixedSplit`, unless `os_feature_enabled(SpringBoard,
     Jindo)`. In that case the default is nil.
4. If nothing matched: the log line and `_Fallback`.

### 1.3 Why it fails on ocean [obs, except where marked]
- The panel is 720 pixels wide (`SWEET FB: modes published: 720x1520`, AppleCLCD 720x1520 in
  every log). The Split classes expect 1125 (iPhone X: `Split1125`, notch 209 x 30), 1080, 1170,
  1242, 828 or 1284 pixels. None of them is 720.
- The iPhone X userland still reports a notch (exclusion area), so the Phone class goes to Split
  and not to LegacyPhone [inf: the result proves it; LegacyPhone has no subclass step and could not
  have ended in Fallback].
- `/System/Library/FeatureFlags/Domain/SpringBoard.plist` on the root has
  `Jindo = {DevelopmentPhase = FeatureComplete}`. That enables the feature on a customer build,
  so the FixedSplit default is off and Split returns nil.
- Result: no provider, the red Fallback bar. The RTC, the date and the poster are not involved.

### 1.4 Fix
> Superseded for the class: docs/display-scaling.md (@2x, `_UIStatusBarVisualProvider_Split1125`,
> boot 96 used LegacyPhone, whose centred clock sits under the notch).

- **Override (recommended, root-only change, no code):** write
  `/private/var/mobile/Library/Preferences/com.apple.UIKit.plist` (owner mobile, 0600, binary or
  XML plist) with `UIStatusBarVisualProviderClassName = _UIStatusBarVisualProvider_LegacyPhone`.
  Put it in `tools/ocean-root-tweaks.py` next to the SpringBoard preferences, with the image
  offline. cfprefsd caches domains, so a running system would need a reboot anyway.
  - LegacyPhone is the classic 20-point bar. It lays itself out for any width.
    `_UIStatusBarVisualProvider_Split1125` keeps the notch layout, but it is sized for a 375-point
    wide iPhone X. The screenshot (clock 70% of the width) suggests UIKit uses about
    720 / 3 = 240 points here [inf], so Split1125 would probably overflow.
  - It covers every UIKit process that reads the `com.apple.UIKit` suite as `mobile`
    (SpringBoard and the apps). Root-user UIKit processes would need the same key in root's
    preferences.
- Alternatives, not recommended now: make the display report 1125 pixels (CoreAnimation would
  render 1125x2436 and scale it down; it changes every layout and costs memory and CPU); or remove
  the exclusion area from the display info (Phone then picks LegacyPhone by itself, but the notch
  information also drives the lock screen and safe areas).
- Check: screenshot without the red bar (time, battery and signal items on the left and right).
  The NSLog warning goes to os_log, not to our kernel log.

## 2. The wallpaper: poster processes in the logs

### 2.1 Every poster/wallpaper process [obs]
The same pattern in all `oceanlean=1` boots (boots 43 to 95; log lines from boot 95,
`live-20261228-021422.txt`):

| process | what it is | boot 95 |
| --- | --- | --- |
| `PosterBoard` (pid 255, `/Applications/PosterBoard.app`, LaunchAngel `com.apple.PosterBoard`, user mobile) | the poster data store and switcher; XPC `com.apple.posterboardservices.services` | `exec` at line 1716; keybag (`SWEET AKS`) sel 0 and sel 7 at 2023-2024; then nothing. Alive: `TOP PosterBoard[255] cpu 2555 ms ... syscalls 15090` (line 5910). Loads OceanMetal and gets no device (line 2045). No crash |
| `GradientPosterExtension`, `CollectionsPoster`, `ExtragalacticPoster`, `EmojiPosterExtension`, `PridePosterExtension`, `UnityPosterExtension`, `PhotosPosterProvider` | the seven `com.apple.posterkit.provider` extensions, one start each (provider discovery) via `extensionkitservice` | lines 2028-2041, one `exec` each, no crash. `CollectionsPoste[326]` still alive in TOP at line 5912 |
| renderer instance of the active poster (second `exec CollectionsPoster`) | draws the lock screen poster | **never started** |
| `assetsd` (Photos library) | used by PhotosPosterProvider | `exec` after the providers, then `CRASH assetsd[337] sig 6` (line 2086), an uncaught exception |
| `chronod` | widgets (WidgetKit) | runs, no device from OceanMetal (line 2292) |
| refused by oceanlean (logged as `refused (sweetnoexec)`) | 54 distinct programs in boot 95, among them `duetexpertd`, `triald`, `searchd`, `contextstored`, `photoanalysisd`/`mediaanalysisd` (both in the list, never asked for), `homed`, `cloudd`, `ScreenTimeAgent`, `ManagedSettingsAgent`, `UsageTrackingAgent`, `syncdefaultsd`, `sharingd` | |

Not seen in any log: `LegacyPoster` (PaperBoard.app, legacy wallpaper migration), `WeatherPoster`,
`wallpaperd`-like daemons. `AegirPoster` (the Astronomy poster, AegirProxyApp) only appears in the
`oceanlean=0` boots (§2.3).

No heap string scan ("STR ...") exists for any poster process or for assetsd. The only STR scans
in the logs are of backboardd. There are no exception reasons to quote.

### 2.2 What changed between "renders" and "never renders" [obs]
Counting per log: `exec PosterBoard`, `exec CollectionsPoster`, `SWEET SURF: CollectionsPoster
create` (IOSurfaces the poster drew into) and the `oceanlean` boot-arg:

| boots (logs) | oceanlean | CollectionsPoster execs | CollectionsPoster surfaces | PosterBoard keybag calls |
| --- | --- | --- | --- | --- |
| 2026-12-25 16:47, 23:26, 12-26 09:22 | (not in the kernel yet) | 29 to 3773 (crash loop) | 0 | 4-5 |
| 12-26 09:58 to 13:16 (8 boots) | (not in the kernel yet) | 3-7 | 43-56 | 4 |
| **12-26 14:04 (`live-20261226-140418.txt`)** | **0** | 3 | **56** | 4 |
| 12-26 14:22 to 12-28 02:14 (every PosterBoard boot) | 1 | **1** | **0** | **2** |

- In the rendering boots, a **second** CollectionsPoster starts right after PosterBoard makes two
  keybag calls with selector 17 (140418, lines 3085-3087). It creates the poster's surfaces:
  1326x1326 `BGRA` (6144 bytes per row), 1326x1326 and 650x684 `L008` masks, 512x512 and
  1105x1160 `420f` (bi-planar YCbCr), and PosterBoard creates 720x1520 `BGRA` snapshots.
- With `oceanlean=1`, PosterBoard never makes the sel-17 calls and never asks for the renderer. Its
  data store stops between "provider discovery" and "render the active configuration". It stays
  alive and busy (2.5 s CPU and 15,000 syscalls in two minutes), which looks like waiting or
  retrying on a service, not a crash [inf].
- The only boot with `oceanlean=0` after the option existed (140418) rendered. No `oceanlean=1`
  boot did. The root is persistent (`rootrw=1`), so state that PosterBoard saved in an earlier
  boot is the other possible explanation [inf]. One more `oceanlean=0` boot tells the two apart.

Which refused daemon? PosterBoard.framework uses `ATXFaceSuggestionClient`,
`ATXFaceGalleryConfiguration`, `ATXPosterDescriptor` and `ATXComplication` (AppPredictionClient),
`DNDModeConfigurationService` and `FCActivityManager` (classrefs) [obs]. The data store
(`PBFPosterExtensionDataStore`) loads and updates its gallery from Proactive
(`_fetchNewGalleryFromProactive:`, `pbf_loadLatestGalleryContainedWithinURL:...`) [obs, selectors].
AppPredictionClient's Mach services (`com.apple.proactive.FaceSuggestions.xpc`,
`com.apple.proactive.DefaultWidgetSuggester`, `com.apple.duet.expertcenter`, ...) all belong to
**duetexpertd** (its launchd plist), which `oceanlean` refuses. No PosterBoard image names a
refused daemon's service directly. **duetexpertd is the first suspect, not a proven cause.**

### 2.3 Why the renderer died before oceanlean [obs, symbolicated]
Every pre-lean CollectionsPoster exit is SIGKILL with *"extension check-in timeout"* (os reason
namespace 7, code 3). The extension was too slow to check in with its host, and was not crashing.
Backtraces (symbolicated against the cache, see §5):
- 12-25 to 12-26 09:22 (gold cores at 19 MHz or just raised): killed inside `libxpc` start-up
  (`_libxpc_initializer`, `_xpc_bundle_resolve`, malloc) and `_EXRunningExtension
  _startWithArguments:count:`. It was simply too slow to start.
- 12-26 morning: killed in file I/O during WallpaperKit's collection loading: `WKWallpaperRepresentingCollectionsManager
  _loadSystemWallpaperCollections` → `_loadCollectionMetadataWithURL:` → `read`;
  `WKWallpaperBundle _loadBundle` → `CFBundle` Info.plist read; `shouldLoadWallpaperBundleAtURL:`
  → `getattrlist`; `CFBundleCopyResourceURL` → `getdirentries64`. These are the slow eMMC reads
  (1-bit PIO) at the time.
- **12-26 14:04 (last pre-lean boot, gold at 1401 MHz):** killed while decoding the wallpaper's
  HEIC image: `CMPhoto _decodeImage` → `_applyDecodeStrategy` → `_decodeItem` →
  `HEIFItemDecoderRelease` → `CMPhotoDecompressionPluginDispose` →
  `VTTileDecompressionPluginClass_dispose` → `VideoToolbox VTDecompressionSessionRemote_SetProperty`
  → `VTDecompressionSessionRemoteClient_SetProperty` → `mach_msg` (blocked).
  - The remote decompression session is a synchronous Mach call into **mediaserverd**. Its launchd
    plist owns `com.apple.coremedia.decompressionsession` and `...decompressionsession.xpc` [obs].
  - VideoToolbox/CMPhoto look for Apple's hardware decoders (`AppleVXD393` on A11, `AppleAVD`) [obs,
    strings]. Ocean has neither. mediaserverd was already known to be slow (boot 39 note in
    PORTING-PLAN.md).
  - The wallpapers are Core Animation packages with HEIC assets
    (`/Library/Wallpaper/Collections/*/Wallpapers/*.wallpaper/*.ca/assets`, 48 `.HEIC` files) [obs,
    root listing].
- Other providers in the same era also died of check-in timeouts at start-up (Gradient:
  libAccessibility preferences; Emoji: `CADisplay displays` once-wait and bundle reads; Unity:
  corecrypto RNG init in `map_images`; Pride: XPC bootstrap look-up; PhotosPosterProvider: dyld
  image callbacks). All of these are slowness, not bugs.
- `AegirPoster` (Astronomy, pre-lean boots only): first `sig 6` aborts (uncaught exception on a
  FrontBoardServices serial queue: `objc_terminate` ← `_dispatch_block_invoke_direct` ←
  `FBSSerialQueue _targetQueue_performNextIfPossible`), then check-in timeouts. It is a 3D poster
  and probably fails without a Metal device [inf]. It is not the default poster.

### 2.4 assetsd [obs]
`assetsd` aborts in every boot (`sig 6`): `abort` ← `demangling_terminate_handler` ←
`objc_terminate` ← `std::terminate` ← `_dispatch_client_callout` ← `_dispatch_continuation_pop`
← `_dispatch_async_redirect_invoke` ← `_dispatch_root_queue_drain`. That is an uncaught
Objective-C exception in an async block. The reason is not in the log. It matters for the Photos
poster and the Photos app, not for CollectionsPoster.

## 3. Step plan

1. **Status bar (independent, do first):** add `com.apple.UIKit.plist` for mobile with
   `UIStatusBarVisualProviderClassName = _UIStatusBarVisualProvider_LegacyPhone` to
   `tools/ocean-root-tweaks.py`, apply it to the image offline, and boot. Expect: no red bar.
   If LegacyPhone looks wrong, try `_UIStatusBarVisualProvider_Split1125`.
2. **Find the refused daemon PosterBoard waits for (no code):**
   - Boot A: `oceanleanallow=biomed,duetexpertd`. Watch the live log for `SWEET AKS: PosterBoard sel
     17`, a second `exec CollectionsPoster` and `SWEET SURF: CollectionsPoster create`.
   - If A does not render: Boot B with `oceanlean=0` (as in 140418). If B renders, bisect the list
     with `oceanleanallow` (128 characters at most): first triald, searchd, contextstored,
     ManagedSettingsAgent, ScreenTimeAgent, UsageTrackingAgent, cloudd, homed, syncdefaultsd. If B
     does not render either, the cause is saved state on the root: move PosterBoard's data store
     aside on the image (in mobile's container, found with the root listing) and let it start over.
   - Keep whatever is needed out of the lean list (patch 2037's list in `bsd/kern/kern_exec.c`), as
     was done for biomed, healthd, suggestd and familycircled. Watch the memory cost in the TOP lines.
3. **Keep the renderer alive past check-in:** once the second CollectionsPoster runs again, look at
   how it exits.
   - If it is killed in the VideoToolbox remote call again: check mediaserverd (TOP lines, is its
     main thread done with dyld). Check what the decompression session does without `AppleVXD393` /
   `AppleAVD` (a software HEVC decoder, or a wait). Add `CollectionsPoster` and `mediaserverd` to
   `sweetsample` to get backtraces while it hangs.
   - Fallbacks if HEVC decode cannot work: make a poster that needs no HEIC decode the active one
     (Gradient, Emoji, Unity, Pride and Solid_Black are procedural or simple). That needs
     PosterBoard's gallery or editing UI (touch works). Or patch the wallpaper collection on the
     image to PNG assets.
   - Unknown: the check-in timeout value (set by ExtensionKit/RunningBoard on the host side) and
     whether a faster eMMC removes it on its own.
4. **Add heap string scans** ("STR") for `assetsd`, `CollectionsPoster` and `PosterBoard` crashes,
   so exception reasons show up in the log (assetsd's abort reason first).
5. **Red clock:** re-check once a poster renders. The lock screen's time style comes from the active
   poster's title-style configuration. The default, `+[PRPosterTitleStyleConfiguration
   defaultTitleColor]` (`0x18eeaa600`), is `PRPosterColor vibrantMaterialColor`, not red. The red
   is not explained yet. The date overlapping the clock suggests the layout assumes a different
   screen geometry [inf].

## 4. Is GPU acceleration needed?

**No, not for either problem.**
- The red bar is a geometry match in UIKit (§1). It needs no GPU.
- The default poster (CollectionsPoster) never touches Metal in the logs. Only PosterBoard and
  chronod load OceanMetal, both get "no device", and neither crashes. WallpaperKit and PosterKit
  name no Metal API. Their rendering is UIKit/Core Animation layers plus CMPhoto/VideoToolbox HEIC
  decoding. The layers are composited by backboardd, which works in software today (boot 95:
  `oceanmetal=1`, no M9 payload).
- What *will* matter for the GPU later:
  - **backboardd on OceanMetal (M9):** the poster layer is IOSurface content. backboardd must
    sample `420f` bi-planar YCbCr surfaces (two plane textures through
    `newTextureWithDescriptor:iosurface:plane:`: R8Unorm luma plus RG8Unorm chroma, and CA's YCbCr
    shader variants), `L008` masks as R8Unorm, and `BGRA` with a 6144-byte stride for a 1326-pixel
    width. See docs/metal-ca-usage.md (format table) and docs/metal-ca-compositing.md. The driver
    side (per-plane textures, import / copy / repack, CA's plane formats with no Apple GPU family) is
    docs/metal-ca-compositing.md §6, tested offline and by `mtl-probe`'s SURF section.
  - **Posters that render with Metal in their own process** (Astronomy/AegirPoster, and possibly
    Extragalactic): they get a device only through the gate, either with boot-arg `oceanmetal=2`
    or with `OCEANMETAL_ALLPROCS=1` injected for that program name (`caenv AegirPoster
    OCEANMETAL_ALLPROCS=1` plus `inject lib/ocean-caenv.dylib AegirPoster`, docs/m9-bringup.md §2).
    Each such process then gets its own crash guard. What they need from the driver (3D pipelines,
    depth, compute) has not been looked at, and they are not on the path to a wallpaper.
  - CMPhoto has a Metal conversion path for tiled layers (`com.apple.coremedia.tiledlayer.metalconversion`)
    [obs, string]. With no device it is not taken [inf].

## 5. How this was found (reproducible, scratch only)
- `build/dyld/a2s.cache` is a Go gob of `map[uint64]string` (ipsw's address-to-symbol cache).
  A 20-line decoder turns it into a sorted table. Symbolication is a bisect over the table, plus
  `build/glre/dsc.py` for the image ranges. The shared-cache slide is the crash line's `slide`
  field (it checks out against `___pthread_kill` / `_abort` frames).
- String → code: CFString in UIKitCore `__DATA_CONST,__cfstring` (pointer low 36 bits = string
  address), then an ADRP+ADD scan of UIKitCore's `__text`. Disassembly with `rz-asm` for reading
  only.
- Root-image files (FeatureFlags, launchd plists, PosterBoard and CollectionsPoster binaries)
  extracted read-only from `build/iosroot-next.img` with `7z`.

## 6. Boot 96 and after: what PosterBoard still waits for (2026-12-28, second pass)

Sources: every `device-info/logs/live-*` from 12-26 13:16 to 12-28 05:22, the lean list in
`refs/xnu-8796/bsd/kern/kern_exec.c` (`exec_ocean_lean[]`, 81 names), launchd plists and
entitlements from `build/iosroot-next.img`, PosterBoard's data store from the phone dump
`build/iosroot-phone.img` (12-27 19:35), and the dyld cache (`build/glre/dsc.py` plus the
`a2s.cache` symbol table, BL scans). Read-only, nothing written to the phone or its image.

### 6.1 Per-boot counts [obs]
| boots | args | `exec PosterBoard` | `exec CollectionsPoster` | CollectionsPoster surfaces | PosterBoard AKS calls |
| --- | --- | --- | --- | --- | --- |
| 12-26 13:16 | (no lean) | 1 | 4 | 59 | sel 0, 7, 17, 17 |
| **12-26 14:04** | `oceanlean=0` | 1 | 3 | 59 | sel 0, 7, 17, 17 |
| 12-26 14:22 to 12-28 02:14 (25 PosterBoard boots) | `oceanlean=1 oceanleanallow=biomed` | 1 | 1 | 0 | sel 0, 7 |
| 12-28 02:39 to 05:22 (14 boots, boot 96 onward) | `...allow=biomed,duetexpertd` | 1-2 | 1-2 | 0 | sel 0, 7 (per PosterBoard start) |

- Where PosterBoard runs twice (025354, 030955, 032647, 043321, 044155, 044906, 051438, 052223),
  SpringBoard was restarted first (`exec SpringBoard` again, e.g. 025354 line ~3444). Each
  PosterBoard start stops at the same point.
- Memory is not the limit any more: boot 96 `TOP mem ... avail 1317 MB`.

### 6.2 What the keybag calls are [obs, code]
- AKS selectors (`iokit/Kernel/arm/SweetKeyStore.cpp`): 0 = open, 7 = `aks_get_lock_state`,
  17 = `aks_get_device_state`, 35 = extended device state.
- `MKBDeviceUnlockedSinceBoot` (MobileKeyBag `0x1ae3de000` image) calls `_handleToUse` then
  `aks_get_lock_state`: that is PosterBoard's **sel 0 + sel 7**. `MKBGetDeviceLockState` goes through
  `__get_device_lock_state`, which picks plain `aks_get_device_state` (sel 17) or the extended call by
  an options key: PosterBoard's two **sel 17** calls are plain `MKBGetDeviceLockState`-style calls.
- PosterBoard.framework (`0x1c175b000`) has exactly one MobileKeyBag use:
  `-[PBFPosterExtensionDataStore _stateLock_hasBeenUnlockedSinceBoot]` (`0x1c1780f7c`, soft-linked
  `MKBDeviceUnlockedSinceBoot`, cached in an NSNumber). Callers: `posterExtensionProvider:foundExtensions:`,
  `_stateLock_updateExtensions:refreshDescriptors:...`, `prewarmWithCompletion:`,
  `_stateLock_enqueueReloadDescriptorsOperation...`, `_stateLock_enqueueRefreshPosterConfiguration...`.
  So sel 0/7 is the "first unlock" check inside the provider-discovery callback. Our kernel answers
  "unlocked" and the seven provider `exec`s follow at once: **the first-unlock gate passes**.
- The sel 17 pair does not come from PosterBoard.framework. Direct `MKBGetDeviceLockState` callers in
  frameworks PosterBoard loads (BL scan of the whole cache): UIKitCore
  `-[UIApplication isProtectedDataAvailable]` and `__keybagLockStatusChanged`, ProactiveSupport
  `_lockState` / `_registerForLockStateChanges` (under AppPredictionClient), Intents `_INIsDeviceLocked`,
  VoiceShortcutClient `_VCIsDeviceLocked`. Which one it is was not resolved. It is a marker for "the
  update after discovery finished", not a condition in itself [inf].

### 6.3 The step that never finishes [obs: call graph; inf: where it blocks]
`posterExtensionProvider:foundExtensions:` → `_stateLock_updateExtensions:...` → per extension
`_stateLock_enqueueReloadDescriptorsOperation...` (these are the seven provider `exec`s) →
`_stateLock_updateGalleryWithSuggestedLayout:...` → `_stateLock_pushPosterDescriptorsToProactiveForReason:completion:`
(`[ATXFaceSuggestionClient posterBoardDidUpdateDescriptors:completion:]`) →
`_stateLock_transitionToNewSwitcherConfigurationAfterAddedExtensions:...` /
`_stateLock_setupSwitcherConfigurationForFirstTime` → `_stateLock_pushPosterConfigurationsToProactiveWithCompletion:`
(`posterBoardDidUpdateConfigurations:completion:`) → `enqueueGalleryConfigurationUpdate...`
(`fetchFaceGalleryConfigurationWithCompletion:`, with its own "Proactive timed out calling
fetchFaceGalleryConfigurationWithCompletion:" message) → `_finishUpdateExtensionUpdateWithOptions:...`.
The snapshot queue (`PBFPosterSnapshotManager`, created suspended, `_assertionLock_updateOperationQueueSuspended:`)
runs only when in-use assertions are taken.

- Not the cause:
  - **Data migration:** `com.apple.datamigrator` runs in the rendering boot and in boot 96 alike.
    The store is version 59 and already migrated.
  - **Photos:** `assetsd` aborts in the rendering boot too (140418 line ~3101, after the render
    started). `photoanalysisd` and `mediaanalysisd` are **never asked for** in boot 96: no `exec ...
    refused` line at all.
  - **First unlock:** answered, see §6.2.
  - **Descriptor store:** the seven providers start.
- The answer side: `ATXFaceSuggestionServer` lives in duetexpertd (AppPredictionInternal
  `0x1bfd6f000`; it answers from a cached `faceGalleryConfiguration`, created in its `init` with
  several `sharedInstance` singletons). It answers only once duetexpertd has finished starting up.
- **duetexpertd itself looks stuck in boot 96**:

  | boot | duetexpertd AKS calls | notes |
  | --- | --- | --- |
  | 140418 (renders) | 23 | sel 0/7, then sel 17 bursts at 1836, 2065, 2928-2938 (right before PosterBoard's sel 0 at 3061), and more after |
  | boot 96 (023955) | 5 | sel 0/7, then sel 17 at 1764, 1765, 2057, then nothing for the rest of the boot |

  In boot 95 (`021422`) duetexpertd was refused and launchd retried it every ~10 s for the whole boot
  (about 140 `exec duetexpertd` lines). That retry pattern means a pending message, i.e. a client was waiting.
- A refused daemon never answers. launchd keeps its Mach port and retries the exec every ~10 s while
  a message is pending (the ~60-70 refusals per daemon in boot 96). A synchronous XPC call to it never
  returns, and an asynchronous one never calls its completion. So a blocker must show up as `exec X
  refused`, and every daemon that is never requested is ruled out.

### 6.4 Refused daemons on these paths, ranked
Requested and refused in boot 96 and in every later lean boot, and running in 140418 before
PosterBoard's sel 17 (line in 140418 in brackets). Who looks them up comes from the Mach service
names in the cstrings of PosterBoard's dependency tree (2 levels) and of duetexpertd's
AppPredictionInternal tree, matched against the launchd plists, plus duetexpertd's entitlements.

| rank | daemon | evidence |
| --- | --- | --- |
| 1 | **contextstored** (CoreDuetContext, `com.apple.coreduetd.context`, `com.apple.proactive.ModeAnchorModelSuggestion.xpc`) | client code in CoreDuet/CoreDuetContext/ProactiveContextClient, loaded both by PosterBoard (level 2) and by duetexpertd (level 1). In 140418 it was the busiest keybag user around PosterBoard's start [884]. Refused 71 times in boot 96 (one of the most retried) |
| 2 | **triald** (`com.apple.trial.status`, `com.apple.triald.namespace-management`, `.internal`) | duetexpertd has `com.apple.trial.client` (namespaces 180, 181). The Trial client is in both trees [1722]. First requested right after `exec PosterBoard` in 021422, 023955 and 051438 |
| 3 | **sleepd** (`com.apple.sleepd.sleepserver`) | in duetexpertd's mach-lookup exceptions. PosterBoard links SleepHealthUI → Sleep [825] |
| 4 | **siriactionsd** (`com.apple.siri.VoiceShortcuts.xpc`) | duetexpertd has `com.apple.siri.VoiceShortcuts.xpc`. VoiceShortcutClient is in PosterBoard's level-1 tree (Focus filters, "MadeForFocus" gallery) [1408] |
| 5 | ScreenTimeAgent, ManagedSettingsAgent, UsageTrackingAgent | no service string found in either tree. Requested in every lean boot near PosterBoard's start. Cheap to add while testing [1421, 835, 1801] |
| low | homed, searchd, fmfd, gamed, sociallayerd, siriknowledged | requested in the PosterBoard window, but no link from the scanned code (homed's sel 17 calls right before PosterBoard's in 140418 are probably a coincidence) |
| ruled out | intelligenceplatformd, ospredictiond, knowledgeconstructiond, parsecd, peopled (one RunAtLoad try), photoanalysisd, mediaanalysisd | never requested in boot 96, so nobody waits on them |

mediaserverd (the HEIC decode) and mobileassetd (CollectionsPoster's `com.apple.MobileAsset.Wallpaper`)
are not in the lean list.

### 6.5 Minimal boot-arg change
`oceanleanallow=biomed,duetexpertd,contextstored,triald,sleepd,siriactionsd,ScreenTimeAgent,ManagedSettingsAgent,UsageTrackingAgent`
(115 characters, under the 128 limit of `TUNABLE_STR`). Everything else stays as in the current boots.
If it renders, drop names from the end one boot at a time. The minimum is probably
`biomed,duetexpertd,contextstored,triald` [inf]. Whatever is needed then goes out of
`exec_ocean_lean[]` (kernel-side change for the kernel agent).

### 6.6 Fallback that avoids HEIC decoding (describe only: needs the user's OK to write the image)
Phone data store (from `build/iosroot-phone.img`):
`/private/var/mobile/Library/Application Support/PRBPosterExtensionDataStore/59/`
- `SwitcherConfigurationOrdering.plist` = `["9156B490-7A02-4791-8DAF-44C121D448D4"]`: one
  configuration, no `SelectedConfigurationIdentifier` file.
- That configuration belongs to CollectionsPoster:
  `Extensions/com.apple.WallpaperKit.CollectionsPoster/configurations/9156B490-.../versions/0/contents/com.apple.posterkit.provider.contents.userInfo`
  (binary plist) = `{wallpaperRepresentingIdentifier = "7400"}`.
- 7400 is "WWDC 2022" (`/Library/Wallpaper/Collections/iOS_16~iphone.wallpaperCollection`, type
  `LayeredAnimation`). Its 375w-812h@3x variant has five HEIC assets: Head, Leg, Arm, Body, Mask.
  Those are the HEIC decodes that hit mediaserverd.
- **Change (one string):** set `wallpaperRepresentingIdentifier` to `"7390"` (Stripe collection
  "Blue", `type = LayeredStripe`, background `#80CDEC`). Alternatives: 7365 Green to 7395 Black. The
  Stripe wallpapers are plist-only (no image files). WallpaperKit draws them itself
  (`WKLayeredStripeWallpaper`, "com.apple.WallpaperKit.StripesImage"), so there is no HEIC, no CMPhoto
  and no VideoToolbox. The poster stays CollectionsPoster with the same UUID, so nothing else in the
  store changes.
  - Keep the file a binary plist, owner mobile, same mode.
  - Optionally move `versions/0/RuntimeSnapshot-lock.atx`, its `:pbui_version` sidecar and
    `RuntimeSnapshotMetadata-lock.plist` aside, so the stale 7400 snapshot is not reused. PosterBoard
    rebuilds them.
- Heavier alternative: move the whole `PRBPosterExtensionDataStore/59` aside. PosterBoard then runs
  `_stateLock_setupSwitcherConfigurationForFirstTime` (`PBFWallpaperKitBridge
  shouldInstallCollectionsPosterAsDefaultLockScreenWallpaper` / `defaultWallpaperIdentifier`). That
  probably picks 7400 again, so it is not useful against HEIC [inf].
- The Gradient/Emoji posters would also avoid HEIC. But they need a new configuration directory
  (descriptor copy, providerInfo, new UUID in the ordering), which is more than one value.

### 6.7 Boot plan for the main session
1. **Boot A:** current args with the §6.5 allow list. Lines that show progress, in order:
   - `exec contextstored` and `exec triald` with no `refused` after them, and `SWEET AKS:
     contextstored sel 17` lines.
   - More than 5 `SWEET AKS: duetexpertd` lines, with a sel 17 burst before `SWEET AKS: PosterBoard sel 0`.
   - After the seven provider `exec`s: `SWEET AKS: PosterBoard sel 17` twice.
   - A second `exec CollectionsPoster`.
   - `SWEET SURF: CollectionsPoster create ... 1326x1326 fmt 0x42475241` (plus `0x4c303038` masks and
     `0x34323066` 512x512), and `SWEET SURF: mediaserverd trap` lines.
   - PosterBoard 720x1520 snapshot surfaces.
   - Then either a wallpaper in the screenshot or `CRASH CollectionsPoste ... extension check-in
     timeout` (go to step 3).
   - Also check `TOP mem ... avail` (it should stay above ~1 GB).
2. **Boot B (only if A shows no PosterBoard sel 17):** the same args with `oceanlean=0` (as in 140418).
   - If B renders: the blocker is in the rest of the lean list. Bisect it with `oceanleanallow` halves
     of the refused names (each list under 128 characters).
   - If B does not render: the cause is not oceanlean. It is the persistent root, or a change since
     12-26 14:04 (the @2x display scale, MobileGestalt cache, UIKit preferences, OceanMetal). Then try
     the data-store reset (§6.6, heavier alternative) with the user's OK.
3. **Boot C (if the renderer starts but dies in CMPhoto/VideoToolbox, or as a shortcut):** with the
   user's OK, apply §6.6 (7400 → 7390) offline, and boot with A's args. Expect:
   - the second `exec CollectionsPoster`;
   - `CollectionsPoster create` BGRA surfaces with **no** `0x34323066` (420f) surfaces and no
     `mediaserverd trap` lines;
   - no check-in-timeout kill;
   - a blue striped lock screen.
