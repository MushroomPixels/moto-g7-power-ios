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
| black wallpaper, boot 122 and later (`oceanlean=0`: the renderer runs, draws only 1x1 surfaces) | since the @2x display scale (boot 97+) WallpaperKit's screen class is `...@2x~iphone`, and every bundle of the iOS 16 collection is `@3x` only, so the default wallpaper 7400 is never loaded (§7) | dev payload `--wkfix` (`lib/ocean-wkfix.dylib` injected into CollectionsPoster), no root change (§7.4) |
| WWDC 2022 wallpaper drawn with tile-shaped blocks missing or garbled (boots 131 and 134) | its layers are 512x512-tiled HEIC images, decoded in software on the phone (no HEVC hardware) | lossless PNG copies of the five layers and `main.caml` pointed at them, written by the dev payload (`--wallpaper-png`, §8) |
| the same blocks in boots 136 and 137 although the `/Library` files were patched | CollectionsPoster does not draw the patched `/Library` bundle but (most likely) its copies in PosterBoard's data store (descriptor and configuration contents), and boot 136's writes were lost in the HFS journal replay (§8.6) | `ocean-putfile --wallpaper-list` also patches every data-store copy and commits the journal (`F_FULLFSYNC`, `sync`) (§8.2, §8.5) |
| black wallpaper with lean on, boots 126-128 (`--wkfix`, run-time allow lists) | PosterBoard stops after the provider `exec`s (no sel 17). 15 lean daemons that clients keep asking for were never allowed (nanoregistryd first), and six RunAtLoad-only ones are refused before the payload sets `kern.ocean_lean_allow` and are never retried (§7.8) | boot 129: the 493-character allow list plus `oceanleanallow=biomed,duetexpertd,peopled,nanoprefsyncd`, then bisect (§7.8) |
| the same blocks still in boots 181-182, PNG route blocked by the root's write failures (§8.7) | the kernel's IOSurface use count traps did nothing, so `IOSurfaceIsInUse` always said no and CMPhoto's surface pool handed out tile and image surfaces that were still in use (§9) | xnu patch 2190 (use counts in the state page), no root write (§9.4) |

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
- **Correction (§7):** at @2x this change alone does not help. 7390 is a `375w-812h@3x` bundle
  like 7400 and is skipped for the same screen-class reason. It needs `--wkfix` too (§7.4), or
  a wallpaper whose `logicalScreenClass` is `any` (§7.5).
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

## 7. Boots 121 and 122: the renderer runs and draws nothing (2026-12-28, third pass)

Sources: `live-20261228-082225.txt` (boot 121, `oceanlean=1
oceanleanallow=biomed,duetexpertd,contextstored,triald`), `live-20261228-082956.txt` (boot 122,
`oceanlean=1 oceanlean=0`: the last one wins, nothing refused), `build/boot122-lock.png`,
`build/iosroot-next.img` (root listing and the wallpaper plists, read in scratch) and the dyld
cache (WallpaperKit `0x1b23ba000`, disassembled with `rz-asm`, symbols from `a2s.cache`).
Nothing was written to the phone or its image.

### 7.1 What boot 122 shows [obs]
- PosterBoard (pid 206) reaches `SWEET AKS: PosterBoard sel 17` twice (line 3215) right after the
  seven provider `exec`s. Then two more `exec CollectionsPoster` follow (3217, 3219): the renderer.
- The planned M9 restart (`kickstart com.apple.backboardd`, `SSDROP backboardd` at 3271, `exec
  backboardd` 3278) also restarts SpringBoard and PosterBoard (pid 313, line 3620). The second
  PosterBoard gets to sel 17 at once (3679) and starts the renderer again (3780, pid 321, still
  alive at the end: `TOP CollectionsPoste[321] cpu 2289 ms`).
- **CollectionsPoster's only surfaces are 1x1 `BGRA`** (ids 7, 11, 12, 30, 31, 35, 36, 40, 41;
  16-byte rows, 11 keys). No 1326x1326 `BGRA`, no `L008` masks, no `420f` planes. **No `SWEET SURF:
  mediaserverd` line at all.** In the rendering boot 140418 (12-26, @3x) the first renderer surface
  was a 1326x1326 `L008`, followed at once by `mediaserverd trap 1/4/5`.
  No other process in any log creates 1x1 surfaces.
- PosterBoard creates 31 surfaces of 720x1520 `BGRA` (ids 15 to 53). These are its poster snapshots
  (720x1520 is the whole panel). AegirPoster (Astronomy) is started about 30 times for them and
  aborts each time (`sig 6`, no Metal device: §2.3).
- GCWidgets (3x), ScreenTimeWidget, PhotosReliveWidget, PeopleWidget and SleepWidget are killed with
  "extension check-in timeout" between lines 1628 and 1982, before PosterBoard starts. They are
  WidgetKit extensions for chronod, not on the wallpaper path. The first CollectionsPoster
  (discovery, pid 267) and ExtragalacticPoster are killed the same way (3183, 3178). The renderers
  are not.
- `TOP mediaserverd[28] cpu 9940 ms (usr 841) pageins 2770` (line 1583) is early in the boot,
  before PosterBoard. It is system time with many page-ins, so it is start-up I/O [inf]. Nothing on
  the wallpaper path talks to mediaserverd in boot 122.

So the HEIC/VideoToolbox candidate is not reached, mobileassetd is not involved (7400's assets are
on the root and it is not an offloaded wallpaper), and the check-in timeouts do not hit the
renderer. **CollectionsPoster runs and has no wallpaper to draw.** The 1x1 surfaces are the backing
stores of empty layers (placeholders, nothing to show) [inf]. PosterBoard's snapshots and the lock
screen then show the poster scene's empty, black background. The clock and date are SpringBoard's
own layers above it.

### 7.2 Why there is no wallpaper: WallpaperKit's screen class [obs, code]
- The poster's configuration (§6.6) names wallpaper 7400 ("WWDC 2022", iOS 16 collection). The
  collection has only three variants of it, and of every other wallpaper in it:
  `7400.WWDC_2022-375w-812h@3x~iphone.wallpaper`, `-393w-852h@3x~iphone` and `-430w-932h@3x~iphone`.
  Each one's `Wallpaper.plist` has `logicalScreenClass` = its own class (e.g. `375w-812h@3x~iphone`).
  There are no @2x variants. Bokeh (`5010` to `5090`) and `Stills/Any` have `logicalScreenClass` =
  `any`.
- `+[WKWallpaperRepresentingCollection _loadWallpaperRepresentingContentFromURL:collectionMetadata:isLegacyContent:]`
  keeps only the bundles for which `+[WKWallpaperBundle shouldLoadWallpaperBundleAtURL:]`
  (`0x1b23beca0`) says YES. After the file checks, that method:
  - skips the screen check if `-[NSUserDefaults(WKAdditions) wk_ignoreLogicalScreenClassForWallpaperBundle]`
    is YES (`0x1b23bf024`). That method (`0x1b23c8e60`) reads its default
    (`ignoreLogicalScreenClassForWallpaperBundle`) only when `-[UIDevice sf_isInternalInstall]` is
    true, so on a customer root it is always NO;
  - otherwise compares the bundle's `logicalScreenClass` with `_WKLogicalScreenClassString()`
    (`0x1b23cbc60`) and with `any` (`WKWallpaperRepresentingLogicalScreenClassAny`). Neither
    equal: the bundle is not loaded (`0x1b23bf0cc` → `0x1b23bf280`, an os_log line we do not see).
- `_WKLogicalScreenClassString()` is `[NSString stringWithFormat:@"%.0fw-%.0fh@%@x~%@", w, h,
  @([UIScreen mainScreen].scale), [MGCopyAnswer(@"DeviceClass") lowercaseString]]`. w/h are
  `[[UIScreen mainScreen] _referenceBounds].size`, or, when `-[UIDevice sf_deviceSupportsDisplayZoom]`,
  `_WKStandardDisplayModeScreenSize()`: entries 1 and 3 of the `default` array of a MobileGestalt
  answer (the Display Zoom sizes, from ArtworkDeviceSubType 2436), i.e. 375x812.
- Boot 140418 ran at @3x (before commit 7164565, ADT `display-scale` 2). Its reference bounds were
  240x506.67 points, which would not have matched. It rendered, so the Display Zoom branch is the one
  taken, and the class was `375w-812h@3x~iphone`: an exact match [inf, from the two boots]. Since the
  @2x change (boots 97 and later) the class is `375w-812h@2x~iphone`, and **no bundle of the iOS 16
  collection matches any more**. The lean boots never got this far, so boot 122 is the first boot
  that shows it.

### 7.3 What else was checked
- **HEIC/HEVC via mediaserverd:** not reached in boot 122 (no mediaserverd surface lookups). It is
  the next possible blocker once 7400 loads (§2.3: the 140418 renderer was killed inside
  `VTDecompressionSessionRemote` while disposing the HEIF decoder). CMPhoto has a
  `PreferSoftwareCodec` option string [obs, string]; whether a software HEVC path exists for an A11
  identity was not checked.
- **mobileassetd / `com.apple.MobileAsset.Wallpaper`:** used by
  `-[WKWallpaperBundleDownloadManager downloadWallpaperRepresentingIfNeeded:...]` for offloaded
  wallpapers only. 7400 is on the root. Not involved.
- **Extension check-in timeouts:** they hit discovery instances and widgets, not the renderer
  (pid 321 lives to the end of the log).

### 7.4 The fix: `ocean-wkfix.dylib` in CollectionsPoster (dev payload, no root change)
`tools/oceandev/ocean-wkfix.c`, built by `tools/oceandev/build.sh` into
`build/oceandev/ocean-wkfix.dylib`. Payload option `tools/ocean-devpayload.sh --wkfix` copies it to
`lib/` and adds `inject lib/ocean-wkfix.dylib CollectionsPoster` to m9.conf. Through the kernel's
`kern.exec_inject` (several `LIB NAME...` groups, joined with `;`), CollectionsPoster then starts with
`DYLD_INSERT_LIBRARIES` set, as backboardd does with ocean-caenv (docs/m9-bringup.md §2).
- The constructor sets `wk_ignoreLogicalScreenClassForWallpaperBundle` to return YES and wraps
  `shouldLoadWallpaperBundleAtURL:`. A bundle whose file name carries a screen class other than
  `375w-812h@3x~` is refused. Others go to the original method, which then skips only the screen
  check. Result: exactly the bundles a real iPhone X loads (one per wallpaper identifier, 1125x2436
  assets drawn into 360x760 points), and the `any` bundles unchanged.
- CollectionsPoster links WallpaperKit, so its classes are there when the constructor runs. If not,
  it retries on each new image (`_dyld_register_func_for_add_image`).
- Its imports were checked against the 20H392 cache (`tools/oceanmetal/check-cache.py`: all present).
  It needs no file access: inside the extension's sandbox its one console line
  (`ocean-wkfix[CollectionsPoster]: wallpaper bundles: screen class ignored, ...`) may not appear.
- Give `--wkfix` **before** `--m9`, so the inject line comes before `--m9`'s `waitgpu`. The renderer
  that matters is the one started after the backboardd restart anyway.
- `--wkfix=CollectionsPoster,PosterBoard` also injects it into PosterBoard (for its gallery). It is
  not needed for the lock screen.

### 7.5 Root-image alternatives (describe only: each needs the user's OK)
1. In the nine `Library/Wallpaper/Collections/iOS_16~iphone.wallpaperCollection/Wallpapers/*-375w-812h@3x~iphone.wallpaper/Wallpaper.plist`
   files (7365 to 7420), change one string: `logicalScreenClass` `375w-812h@3x~iphone` → `any`. Same
   effect as §7.4 for every process, but it changes Apple files on the root (keep binary plist,
   owner root, mode 644). Needed only if the injection cannot be used.
2. Switch the poster to a wallpaper that is already `any` and needs no image decode: in the
   data-store file of §6.6, `wallpaperRepresentingIdentifier` `"7400"` → `"5070"` (Bokeh "Blue",
   procedural bubbles, no image files). It loads without §7.4. Whether CollectionsPoster draws Bokeh
   with no feature flags set (`Wallpapers/LayeredBokeh` is an os feature check in WallpaperKit) was
   not checked [inf]. It also avoids the HEIC path.
3. §6.6's 7390 (Stripe) works only together with §7.4 or with change 1.

### 7.6 Which lean daemons PosterBoard needs [obs; the answer is not complete]
- Boot 121 (`allow=biomed,duetexpertd,contextstored,triald`): contextstored and triald run, but
  PosterBoard (two starts, 1785 and 3702) stops after sel 0/7 again. These four are not enough.
- The refusals there with the most retries during PosterBoard's first start (each one means a
  pending request): wcd, UsageTrackingAgent, sociallayerd, sleepd, siriknowledged, siriactionsd,
  sharingd, ScreenTimeAgent, nanoregistryd, mapspushd, gamed, fmfd, corespeechd, assistantd,
  amsengagementd, amsaccountsd (6 each), then parsecd, **ospredictiond**, ManagedSettingsAgent,
  cloudd (5), searchd, homed (4).
- New since §6.4: **ospredictiond** is now requested and refused (25 times in boot 121). In boot
  96 nobody asked for it. In boot 122 `exec ospredictiond` and `exec intelligenceplatformd` come for
  the first time between PosterBoard's start and its sel 17. In 121 intelligenceplatformd was never
  asked for, probably because its client waits on ospredictiond first [inf]. Both are Proactive
  prediction daemons, on the same path as duetexpertd's face-gallery answer (§6.3). **ospredictiond
  is the first suspect now**, then sleepd, siriactionsd, the ScreenTime trio and homed (homed's sel 17
  calls come just before PosterBoard's sel 17 in 140418 and again in boot 122, line 3208).
- **Boot-args budget:** boot 121's args were 598 bytes against the 607 limit (mkpayload.py), so
  `oceanleanallow` can grow by 9 characters at most, i.e. one more name. Boot 122's
  `oceanlean=1 oceanlean=0` (567 bytes) leaves 40 bytes. Bisecting with the boot-arg is not
  practical.
- **Kernel-side proposal (for the kernel agent; not done here, no xnu/patches edited):** a writable
  sysctl next to the boot-arg, e.g. `kern.ocean_lean_allow` (string, 512 bytes, same comma format,
  checked in `exec_sweet_noexec_match` together with `exec_ocean_lean_allow`), plus an ocean-devload
  line `leanallow NAME,...` that writes it early in m9.conf. launchd retries a refused daemon every
  ~10 s, so names allowed after launchd started still come up at the next retry. That moves the
  allow list into the dev payload and costs no boot-arg bytes. Once the needed names are known,
  take them out of `exec_ocean_lean[]` (as was done for biomed, healthd, suggestd, familycircled).
- **Done in 2104** (xnu/patches/2104-ocean-lean-allow-sysctl.patch): `kern.ocean_lean_allow` as
  proposed, and `tools/ocean-devpayload.sh --leanallow NAME[,NAME]` (m9.conf line `leanallow`,
  right after `mgcache`; docs/dev-payload.md "Lean allow list"). Lean is now the kernel's default,
  so `oceanlean=1` can go from the boot-args (12 bytes); keep `oceanlean=0` to turn it off. Not
  booted yet.

### 7.7 Next boot (main session)
- Payload: `tools/oceandev/build.sh`, then `tools/ocean-devpayload.sh --wkfix --m9 ...` (the
  current options with `--wkfix` added in front of `--m9`).
- Boot-args: as boot 122, but `oceanlean=0` only (drop the extra `oceanlean=1`, 12 bytes). Keep
  lean off until the wallpaper works, so there is only one change between 122 and this boot.
- Look for, in order:
  1. `ocean-devload: inject: kern.exec_inject = /private/var/ocean/dev/lib/ocean-wkfix.dylib
     CollectionsPoster`, and on the next inject line the same with `; .../ocean-caenv.dylib
     backboardd` appended.
  2. `exec CollectionsPoster` after `SWEET AKS: PosterBoard sel 17`, and no crash of it right
     after start. A crash at once, with dyld in the backtrace, means the library did not load.
  3. Maybe `ocean-wkfix[CollectionsPoster]: wallpaper bundles: screen class ignored, variant
     375w-812h@3x~ only` (it may be blocked by the sandbox).
  4. **`SWEET SURF: CollectionsPoster create` with real sizes** instead of 1x1: `L008` masks
     (`0x4c303038`), `BGRA` (`0x42475241`) and `420f` (`0x34323066`) surfaces of several hundred
     to ~1300 pixels, then `SWEET SURF: mediaserverd trap` lines (HEIC decode through
     VideoToolbox's remote session).
  5. Screenshot: the WWDC 2022 wallpaper, or still black.
- If 4 shows the big surfaces but the screen stays black or the renderer gets `extension check-in
  timeout` inside VideoToolbox (§2.3): the HEIC decode is the next blocker. Then use §7.5 option 2
  (Bokeh, no images) with the user's OK, or add `CollectionsPoster` and `mediaserverd` to
  `sweetsample` for backtraces.
- If 4 still shows only 1x1 surfaces: the injection did not take (check line 1 and whether the
  constructor's line shows up), or another filter applies. Then try `--wkfix=CollectionsPoster,PosterBoard`.

### 7.8 Boots 124 to 128: what lean still blocks (2026-12-28, fourth pass)
Sources: boot 124 (`live-20261228-085553.txt`, `oceanlean=0`, `--wkfix`: **renders**), boots 126,
127, 128 (`live-20261228-093513.txt`, `-094202.txt`, `-094923.txt`: lean on, run-time allow lists
from the task, black), boot 122 for comparison, the lean code in `refs/xnu-8796/bsd/kern/kern_exec.c`
(xnu 2104), the launchd plists of `build/iosroot-next.img` and the dyld cache dependency tree of
PosterBoard (read in scratch). Nothing booted or written.

**What the kernel's lean mode checks [code].** One place only: `exec_mach_imgact`, iOS-platform
branch, `exec_sweet_noexec_match(p->p_name)`. `p_name` is the exec'd file's name, cut to 32
characters (hence `com.apple.SiriTTSService.TrialPr`). A name in `exec_ocean_lean[]` (81 names) is
refused unless it is in boot-arg `oceanleanallow=` or in `kern.ocean_lean_allow`. Nothing else:
no check on XPC services, app extensions, xpcproxy, the launchd label, the parent, or the bundle id.
`xpcproxy` itself is never refused (it execs the daemon, and that exec is the one checked).
Extensions and XPC services are refused only when their file name is in the list: the Siri
helpers, `IMDPersistenceAgent`, `IMDMessageServicesAgent` and the `UARPUpdaterService*` names.
`oceanlean` has no other use in the kernel. The allow list works as designed: every allowed name
that someone asked for after the sysctl ran (`exec NAME` with no `refused`).

**Per-boot facts [obs].**
- The sysctl is set at line 904 (126), 937 (127) and 983 (128). launchd's RunAtLoad starts come
  before it (lines ~810 to 905).
- Six lean daemons are refused once, before the sysctl, and never asked for again in all three
  boots: `peopled`, `nanoprefsyncd`, `softwareupdated`, `OTACrashCopier`, `accessoryupdaterd`,
  `familynotificationd`. All six are RunAtLoad without KeepAlive (plists). launchd does not retry
  them, so allowing them in the sysctl does nothing: `peopled` was in 127's list and never ran.
  In 124 all six run (lines 827 to 874). The other early refusals come back. `sleepd` and
  `ManagedSettingsAgent` run after the sysctl, and KeepAlive jobs and jobs with clients are retried.
  No "throttled" or "too many failures" lines from launchd. The "Too many corpses" lines are
  ReportCrash being refused (sweetnoexec).
- Lean names that ran: 78 of 81 in 122 and 124, 11 in 126, 30 in 127 and 16 in 128. In 128,
  `intelligenceplatformd` and most of the second half of the list were never asked for
  (`mediaanalysisd`, `financed`, `maild`, `itunesstored` and others: no `exec` line at all).
- **Asked for in every lean boot and never allowed** (about 20 to 27 refusals per boot, so a
  client is waiting): `nanoregistryd`, `carkitd`, `wcd`, `navd`, `mapspushd`, `findmydeviced`,
  `fmfd`, `fmflocatord`, `gamed`, `itunescloudd`, `appstored`, `watchlistd`, `safetyalertsd`,
  `backupd`, `coreidvd`. Also `parsec-fbf` (127, 128), and, only in 127 where Siri was allowed,
  `com.apple.siri.embeddedspeech`, `siriinferenced`, `announced` and `IMDPersistenceAgent`. Every
  lean boot also refuses `SiriTTSSynthesizerAU`, `KonaSynthesizer` and `MacinTalkAUSP`.
- In PosterBoard's dependency tree (level 3), Sleep, CoreDuet, FocusSettingsUI and IntlPreferences
  link **NanoRegistry** (`com.apple.nano.nanoregistry.paireddeviceregistry` → nanoregistryd) and
  NanoPreferencesSync (nanoprefsyncd). Focus and FocusSettingsUI link CarKit (carkitd), SPOwner
  links FindMyDevice (findmydeviced), and GeoServices has navd's and mapspushd's services.
  duetexpertd's own tree (level 2) has GeoServices and PeopleSuggester.
- **PosterBoard, side by side [obs].** In 124 the second PosterBoard (3652) goes sel 0/7 (3668),
  the seven provider `exec`s, PhotosPosterProvider, an assetsd crash, then sel 17 (3688), all
  within 20 lines. In 128 (3796) the same sequence happens up to the assetsd crash (3838). Then
  there is no sel 17: instead `mapspushd`, `rapportd`, `corespeechd`, `sharingd`, `itunescloudd`,
  `backupd`, `parsec-fbf`, `gamed`, `awdd` are refused. 126 and 127 look the same.
  - The step after the providers (gallery update and the push to Proactive, §6.3) waits on
    something that never answers [inf]. The first PosterBoard in 124 also starts `mediaanalysisd`
    and `financed` right before its sel 17. Nobody asks for either in the lean boots, so they come
    after the blocked step, not before it.
  - duetexpertd's keybag pattern is the same in all boots (sel 0/7, sel 17 bursts near lines
    1700, 1900, 2150 and 3050). In lean boots its last burst comes after PosterBoard's sel 0, in
    124 before it. Boot 122 has it after too and still renders, so the order is not the cause.
  - CRASH lines near PosterBoard: the same in 122/124 and in lean boots (assetsd sig 6, syncdefaultsd
    sig 6 when it runs, widget check-in timeouts). No new crash in the lean boots.

**Conclusion.** The blocker is one (or more) of the 15 daemons above, which 126-128 never
allowed, or one of the six RunAtLoad-only ones, which the sysctl cannot bring back. The ten
allowed in 126 and the extra ones in 127 and 128 are not enough on their own. The lean boots
can't tell which one. **nanoregistryd is the first suspect** [inf]: PosterBoard's frameworks link
NanoRegistry, it is asked for right after the provider `exec`s in 127 and 128, and its paired-device
registry is a synchronous client API. Then carkitd (Focus), navd and mapspushd (GeoServices) and
findmydeviced. All of `exec_ocean_lean[]` is 1109 characters, so the sysctl (510) cannot just allow
everything.

**Payload change (done, tools/).** `tools/ocean-devpayload.sh --leanallow` now drops repeats,
refuses a list over 510 characters or a name over 32, and notes names the kernel does not refuse
anyway (from `refs/xnu-8796`, when present) and the six RunAtLoad-only names. Before this, a list
over 510 was cut short on the phone (`would be too long: not all names added`). Host tests: three
new cases (`tools/oceandev/host-test.sh`).

**Next boot (129): allow everything that is asked for.** Keep `--wkfix` and the rest of boot 128's
options. Two settings:
- Boot-args: `oceanleanallow=biomed,duetexpertd,peopled,nanoprefsyncd` (adds 22 bytes: 599 of 607).
  The two RunAtLoad-only names that are in PosterBoard's tree (PeopleSuggester, NanoPreferencesSync)
  are only possible here.
- Payload (493 characters, every name a lean-list name):
  ```bash
  tools/ocean-devpayload.sh --leanallow nanoregistryd,carkitd,wcd,navd,mapspushd,findmydeviced,fmfd,fmflocatord,gamed,itunescloudd,appstored,watchlistd,safetyalertsd,backupd,coreidvd,parsec-fbf \
      --leanallow ospredictiond,intelligenceplatformd,contextstored,triald,sleepd,siriactionsd,ScreenTimeAgent,ManagedSettingsAgent,UsageTrackingAgent,homed \
      --leanallow searchd,cloudd,imagent,identityservicesd,amsengagementd,amsaccountsd,rapportd,sharingd,sociallayerd,awdd,analyticsd,rtcreportingd,aggregated,syncdefaultsd,parsecd,assistantd,siriknowledged,corespeechd \
      --wkfix --m9 ... build/devpayload-129.img
  ```
  Left out: the Siri voice helpers, `com.apple.siri.embeddedspeech`, `siriinferenced`,
  `announced`, `IMDPersistenceAgent` (only asked for once Siri runs), and the names nobody asked
  for in 126-128 (`mediaanalysisd`, `photoanalysisd`, `financed`, `maild`, `itunesstored`,
  `nearbyd`, `searchpartyd`, `promotedcontentd`, `voiced`, `fitcored`, `ckdiscretionaryd`, ...).
  The names in the task lists that are not lean names (`biomesyncd`, `suggestd`, `countryd`,
  `diagnosticextensionsd`, `pipelined`) never did anything.
- Look for: `ocean-devload: leanallow: kern.ocean_lean_allow = nanoregistryd,...` (no "too
  long"), `exec nanoregistryd` with no `refused`, `exec peopled` with no `refused` near line 830,
  then `SWEET AKS: PosterBoard sel 17` after the provider `exec`s, the renderer's big surfaces
  (§7.7 step 4) and the wallpaper.

**Then bisect (payload only, boot-args as in 129):**
1. If 129 renders: boot 130a = 126's ten + `nanoregistryd,carkitd,wcd,navd,mapspushd,findmydeviced,fmfd,fmflocatord`.
   If 130a renders, halve those eight. If not, boot 130b = 126's ten +
   `gamed,itunescloudd,appstored,watchlistd,safetyalertsd,backupd,coreidvd,parsec-fbf`. If neither
   renders, the block needs a name from 127's extra set too: add it back half by half.
   For the six RunAtLoad-only names, one boot with `oceanleanallow=biomed,duetexpertd` (without
   `peopled,nanoprefsyncd`) decides.
2. If 129 does not render, what is still different from 124: the four Siri/IDS helpers left out
   above, the names nobody asked for, the other four RunAtLoad-only names, and the timing (the
   allowed daemons start about 10 s later than in 124). That needs the kernel change below to test
   in one boot.
3. Whatever turns out to be needed goes out of `exec_ocean_lean[]` for good, as was done for
   biomed, healthd, suggestd and familycircled.

**Kernel change (proposal for the kernel agent; 2105 is GPU memory, so this would be 2106; not
written here):** in `bsd/kern/kern_exec.c`:
- `exec_ocean_lean_allow_rt` 512 → 2048 bytes (`sysctl_ocean_lean_allow`'s `buf` follows it).
- `exec_ocean_lean_allowed()` treats a list entry `*` as "every name", and an entry `-NAME` as
  "not NAME even under `*`", checked first. Then `leanallow *,-nanoregistryd` bisects from the
  other side (everything but one name). The loader's 512-byte buffers in `do_leanallow` go to
  2048, and its name check takes `*` and a leading `-`.
- `*` also in the boot-arg (`oceanleanallow=*`, 17 bytes). With the sysctl's `-NAME` entries, a
  test boot then refuses nothing before the loader runs (as in 124) and only the named daemons
  after it, so the early window drops out of the comparison.
- Simpler, if the six RunAtLoad-only names turn out to matter: take them out of
  `exec_ocean_lean[]` (all small, and none of them has work to do on ocean).

## 8. Wallpaper 7400's layers as PNG (boots 131 and 134: tile-shaped blocks)
Boots 131 and 134 draw the WWDC 2022 wallpaper (`build/boot131-lock.png`, `build/boot134-lock.png`), but
with rectangular blocks missing or garbled. The layers are HEIC images made of 512x512 HEVC tiles, and
the phone has no hardware HEVC decoder, so they are decoded in software, and that decode goes wrong
tile by tile [obs: the block size; inf: where it goes wrong]. The fix does not look for that bug: it
decodes the layers once on the PC and gives CoreAnimation PNG files instead.

Idea from the ios-sailfish port (a Pixel, same problem): give every `*.ca/assets/*.HEIC` a lossless
PNG twin and point the layer's `main.caml` at it, keeping the HEIC files. Only that fact was taken.
ios-sailfish has no license, so its code and text were not used. Our tools are new.

**Boots 136 and 137 (§8.6):** patching `/Library` alone did not change the picture. CollectionsPoster
draws (most likely) a copy of the bundle in PosterBoard's data store, and boot 136's writes were lost in the HFS
journal replay. `ocean-putfile --wallpaper-list` now patches every data-store copy as well, and
commits the journal when it is done.

### 8.1 The files [obs]
Bundle (both `build/iosroot-next.img` and `build/iosroot-phone.img`, 16.7.16 / 20H392, the same bytes in
all 15 files of the bundle):
`/Library/Wallpaper/Collections/iOS_16~iphone.wallpaperCollection/Wallpapers/7400.WWDC_2022-375w-812h@3x~iphone.wallpaper/`

| .ca directory | HEIC layer | size, tiles | alpha | PNG bytes |
| --- | --- | --- | --- | --- |
| `7400.WWDC_2022_Background-375w-812h@3x~iphone.ca` | `Head.HEIC` | 1105x1160, 3x3 | no | 1 286 005 |
| | `Head Mask.HEIC` (`src="assets/Head%20Mask.HEIC"`) | 650x683, untiled | yes | 100 555 |
| | `Leg.HEIC` | 1326x1160, 3x3 | yes | 729 419 |
| `7400.WWDC_2022_Floating-375w-812h@3x~iphone.ca` | `Arm.HEIC` | 1326x1326, 3x3 | yes | 1 353 959 |
| `7400.WWDC_2022_Foreground-375w-812h@3x~iphone.ca` | `Body.HEIC` | 1271x1823, 3x4 | yes | 1 612 719 |

Each layer is named once in its `main.caml` (`<contents type="CGImage" src="assets/NAME.HEIC"/>`).
`index.xml` and `assetManifest.caml` don't name the assets. All five PNGs: 5.08 MB (HEIC: 2.47 MB).

### 8.2 How
1. Extract the bundle read-only (as in §5) into `build/` and convert it:
   ```bash
   W='iOSRoot/Library/Wallpaper/Collections/iOS_16~iphone.wallpaperCollection/Wallpapers/7400.WWDC_2022-375w-812h@3x~iphone.wallpaper'
   7z x -obuild/wallpaper-7400/next build/iosroot-next.img "$W/*"
   python3 -I tools/wallpaper-heic2png.py --out build/wallpaper-7400/png "build/wallpaper-7400/next/$W"
   ```
   `tools/wallpaper-heic2png.py` runs libheif's `heif-convert` (PNG, zlib level 9) per layer and checks
   each PNG against `heif-info`: same width and height, and alpha when the HEIC has alpha. It changes
   only the `src` of `<contents>` elements that name `assets/*.HEIC` (`Head%20Mask.HEIC` becomes
   `Head%20Mask.png`; layer names stay) and checks that the result parses as XML. Without `--out` it
   writes into the given `.ca` directories instead (for a mounted root copy). The output is Apple data:
   it stays in `build/` and is never committed.
2. Payload: `tools/ocean-devpayload.sh --wallpaper-png build/wallpaper-7400/png ...`. It accepts only
   the three `.ca` names above with `main.caml` and `assets/*.png` (PNG signature checked, no HEIC
   `src` left), copies them to `wallpaper/` in the payload, writes `wallpaper/files.txt` (the PNGs
   first, each `main.caml` after its PNGs) and adds `build/oceandev/ocean-putfile` and the m9.conf line
   `wait bin/ocean-putfile --wallpaper-list /private/var/ocean/dev/wallpaper/files.txt`. Give it before
   `--wkfix` and `--m9`: the line then runs right after `mgcache`, ahead of `waitgpu` and the
   backboardd restart, so before CollectionsPoster starts. Size: +6.5 MB of payload (10.1 MB → 16.6 MB
   for boot 134's options, boot image ≈ 34.3 MB).
3. On the phone, `ocean-putfile --wallpaper-list` (tools/oceandev/ocean-putfile.c) checks every line
   against a fixed rule and writes nothing else. It applies the list first to the bundle in
   `/Library` (BUNDLE below), then to every copy of the bundle in PosterBoard's data store (§8.6):
   - the destination is `BUNDLE/NAME.ca/main.caml` or `BUNDLE/NAME.ca/assets/X.png`, NAME.ca one of the
     three above, X without `/`, control characters or a leading dot, and `assets/X.HEIC` must exist;
   - the `.ca` directory and its `main.caml` must exist (no directory is made); owner and mode are
     copied from that `main.caml`. The `.ca` and `assets/` directories must be real directories,
     and an existing destination must be a plain file (no symlinks);
   - each file goes to `DST.ocean-new`, fsync, rename (atomic); a file that already holds the same
     bytes is left alone (`wallpaper: unchanged ...`), so the same payload can stay in every boot;
   - before a `main.caml` is replaced the first time, the original is copied to
     `/private/var/ocean/orig/NAME.ca.main.caml` (for a data-store copy:
     `/private/var/ocean/orig/poster.N.KIND.UUID.V.NAME.ca.main.caml`). An existing copy is never
     overwritten, so it stays Apple's file even after later versions;
   - a data-store copy is a directory
     `/private/var/mobile/Library/Application Support/PRBPosterExtensionDataStore/N/Extensions/com.apple.WallpaperKit.CollectionsPoster/KIND/UUID/versions/V/contents/7400.WWDC_2022-375w-812h@3x~iphone.wallpaper`,
     with N and V decimal numbers, KIND `configurations` or `descriptors` and UUID of the form
     8-4-4-4-12 hex. Every component must be a real directory (lstat, no symlink). Nothing else in
     the store is opened for writing. At most 24 copies;
   - when anything was written: `F_FULLFSYNC` on the last file and `sync()`, so HFS's journal is on
     disk (`wallpaper: committed to disk (F_FULLFSYNC, sync)`, §8.6). The other modes (preferences,
     `--wallpaper`, `--wallpaper-restore`, `--move-mg-cache`) do the same.
   Host tests (`tools/oceandev/host-test.sh`, "wallpaper" lines): install, order, owner/mode, second run,
   21 destinations refused (other variants, other `.ca` names, `..`, `//`, subdirectories, HEIC names,
   files without a HEIC twin, the Preferences directory, relative paths), a list with a bad line, a
   missing bundle, restore. "poster" lines: the two data-store copies (a configuration and a
   descriptor) written with their own originals and modes; decoys left alone (another provider, a
   store `x59`, a version `x1`, a bad UUID, a symlinked `versions`, the 393w variant in a copy); no
   commit when nothing changed; restore of the copies. Also run on a scratch root made of the real
   bundle and the real data store from `build/iosroot-phone.img` (exit 0, one copy found:
   `descriptors/BB37A971-.../versions/11`, all five `src` values point at PNGs, second run all
   `unchanged`). The new imports (`lstat`, `fcntl`, `sync`, `opendir`, `readdir`, `closedir`) are in
   the 20H392 cache (`tools/oceanmetal/check-cache.py build/oceandev/ocean-putfile`).

### 8.3 What is written to the phone
- New: the five PNGs next to their HEIC files in the three `assets/` directories, in the bundle and in
  each data-store copy (5.08 MB each).
- Replaced: the three `main.caml` files, in the bundle and in each copy (only the five `src` values
  differ).
- New: `/private/var/ocean/orig/` + the three `NAME.ca.main.caml` originals, and three
  `poster.N.KIND.UUID.V.NAME.ca.main.caml` per copy.
- Not touched: the HEIC files, `Wallpaper.plist`, every other wallpaper and variant, the data store's
  plists, userInfo files and snapshots (`RuntimeSnapshot-lock.atx`, `SNAPSHOT_GALLERY-*.atx`).
  Nothing is deleted or moved.

### 8.4 Undo
- Payload option `--wallpaper-restore` (m9.conf line `wait bin/ocean-putfile --wallpaper-restore`)
  copies the saved `main.caml` files back, in the bundle and in every data-store copy that has saved
  originals (atomic, owner/mode of the current file). The wallpaper then uses the HEIC files again;
  the PNG files stay but nothing reads them. Leave out `--wallpaper-png` in that payload, or it puts
  the PNG version back.
- By hand (root shell): copy `/private/var/ocean/orig/NAME.ca.main.caml` back to
  `BUNDLE/NAME.ca/main.caml` (and each `poster.N.KIND.UUID.V.NAME.ca.main.caml` back to
  `.../N/Extensions/com.apple.WallpaperKit.CollectionsPoster/KIND/UUID/versions/V/contents/7400.WWDC_2022-375w-812h@3x~iphone.wallpaper/NAME.ca/main.caml`),
  and delete the `assets/*.png` files if wanted.
- The original files are also in `build/iosroot-next.img` (same bytes, §8.1); the descriptor copy's
  are byte-identical to them (§8.6).

### 8.5 Next boot (main session)
Boot 134's options with `--wallpaper-png` in front, as for boots 136-138, with the new `ocean-putfile` (boot 138 and what changed since: §8.7):
```bash
tools/oceandev/build.sh
M9_SHADERS=specialised tools/ocean-devpayload.sh --wallpaper-png build/wallpaper-7400/png --wkfix --m9 \
    --caenv "backboardd OCEANMETAL_DUMP=0" --caenv "backboardd OCEANMETAL_FRAMELOG_S=2" \
    --caenv "backboardd OCEANMETAL_SWAP_EARLY=1" --oceanmetal build/devpayload-139.img
```
Expected lines, in this order, right after `ocean-devload: running /private/var/ocean/dev/m9.conf` and
`mgcache` (`/Library/...` is the full bundle path of §8.1, `STORE` is
`/private/var/mobile/Library/Application Support/PRBPosterExtensionDataStore`):
```
ocean-devload: wait bin/ocean-putfile --wallpaper-list /private/var/ocean/dev/wallpaper/files.txt
ocean-putfile: wallpaper: wrote /Library/.../7400.WWDC_2022_Background-375w-812h@3x~iphone.ca/assets/Head Mask.png
  (Head.png, Leg.png, Arm.png, Body.png; then for each .ca:)
ocean-putfile: wallpaper: saved the original to /private/var/ocean/orig/7400.WWDC_2022_Background-375w-812h@3x~iphone.ca.main.caml
ocean-putfile: wallpaper: wrote /Library/.../7400.WWDC_2022_Background-375w-812h@3x~iphone.ca/main.caml
  (if the configuration has a copy:)
ocean-putfile: wallpaper: poster data store copy: STORE/59/Extensions/com.apple.WallpaperKit.CollectionsPoster/configurations/9156B490-7A02-4791-8DAF-44C121D448D4/versions/V/contents/7400.WWDC_2022-375w-812h@3x~iphone.wallpaper
  (the same eight files there, originals saved as poster.59.configurations.9156B490-...V.NAME.ca.main.caml)
ocean-putfile: wallpaper: poster data store copy: STORE/59/Extensions/com.apple.WallpaperKit.CollectionsPoster/descriptors/BB37A971-930C-4142-BE5D-52BFE01A768D/versions/W/contents/7400.WWDC_2022-375w-812h@3x~iphone.wallpaper
  (W was 11 on 12-27; the same eight files there)
ocean-putfile: wallpaper: committed to disk (F_FULLFSYNC, sync)
ocean-putfile: wallpaper: done: /private/var/ocean/dev/wallpaper/files.txt
ocean-devload: bin/ocean-putfile exited 0
```
- The `/Library` lines are `wrote` and `saved the original` again (boot 137's writes were most likely
  lost the same way as boot 136's, §8.6). The store's version numbers V and W are not known offline
  (in the 12-27 dump the configuration had only `versions/0` and no copy, §8.6). Which copies appear
  tells where CollectionsPoster can read; `no copy of 7400... in the poster data store` means the
  store has none, and then only `/Library` is used.
- On the boot after that, with the same payload: `unchanged` for every file, no `saved the original`
  and no `committed` line. If instead the lines are `wrote` again, the journal commit did not help
  (look for `jnl: ... replay_journal` near the top of that boot's log).
- Then: CollectionsPoster's `0x34323066` (420f) and `0x34343466` (444f) surfaces should be gone and
  the layer surfaces should be plain `BGRA`/`L008` only (PNG decodes in ImageIO, no CMPhoto/HEVC)
  [inf]. Screenshot: the wallpaper without tile blocks. PosterBoard may first show its saved
  snapshot (`RuntimeSnapshot-lock.atx`) until the poster renders again [inf].
- If 420f surfaces are still there in that boot and no `configurations/...` copy line appeared: the
  copy was made by CollectionsPoster after ocean-putfile scanned (the first CollectionsPoster starts
  while ocean-putfile is still writing, §8.6). The `/Library` bundle is then already patched and on
  disk, so the copy made in the next boot is the PNG version; boot once more.
- Any `refused` or `failed` line means nothing was written for that file (exit status 1 or 2).

### 8.6 Where CollectionsPoster reads the layers (boots 136 and 137) [obs unless marked]
Sources: `live-20261228-105804.txt` (boot 136), `live-20261228-110526.txt` (boot 137), the data store in
`build/iosroot-phone.img` (12-27 19:35), CollectionsPoster's binary from that image and WallpaperKit in
the dyld cache (`llvm-objdump`, `rizin`, symbols from `a2s.cache`), read in scratch only.

**What the logs show.** Boot 136 wrote all eight files into `/Library` (lines 1096-3451). The renderer
started after the backboardd restart (`exec CollectionsPoster` 3830 and 3919, after `done` at 3451)
still made the HEIC surfaces: 1326x1326 `L008` + `BGRA` (Arm), then 512x512 `420f` tiles, 1271x1823
(Body), 650x684 `420f` and `444f` (Head Mask), 1105x1160 `420f` (Head), 1326x1160 (Leg) (4315-4503).
Those are the sizes of the 375w-812h@3x layers (§8.1), so the variant is the right one: the renderer
reads the HEIC files of a bundle that was not patched.

**The copies.** WallpaperKit's poster render (`WKWallpaperPosterViewModel.loadState(userInfo:
assetDirectory:...)`, called by CollectionsPoster's render delegate with the poster's `contents`
directory and its userInfo) reads `wallpaperRepresentingFileName` from the userInfo and loads the
bundle of that name inside the contents directory (`initWithURL:`). Only without a file name does
it fall back to `wallpaperRepresentingIdentifier`, which looks the wallpaper up in the collections
under `/Library/Wallpaper` [obs: the strings and calls in that order in WallpaperKit `0x1b24150b4`;
inf: the branch logic]. CollectionsPoster's update path resolves the identifier, finds the wallpaper in the
collection and copies it (`WKWallpaperRepresenting.copy(to:)`) into the new poster version's contents,
then writes both keys into the userInfo ("Updated configuration for wallpaper identifier %s"). If the
wallpaper cannot be loaded it logs "No updated wallpaper asset found ..." and keeps the configuration
[obs: CollectionsPoster `0x10000c37c`-`0x10000d5a8`].
In the 12-27 dump:
- descriptor `.../CollectionsPoster/descriptors/BB37A971-930C-4142-BE5D-52BFE01A768D/versions/11/contents/`
  holds a full copy, `7400.WWDC_2022-375w-812h@3x~iphone.wallpaper/`, byte-identical to the
  `/Library` bundle (15 files, `diff -r`), with userInfo `{wallpaperRepresentingFileName =
  "7400.WWDC_2022-375w-812h@3x~iphone.wallpaper", wallpaperRepresentingIdentifier = 7400}`;
- configuration `9156B490-...` (the lock screen) had only `versions/0` with userInfo `{identifier
  7400}`, no copy. The dump is from the @3x boots (before boot 97), when 7400 loaded without
  `ocean-wkfix`, so a configuration does not get a copy every time it renders [inf];
- `/private/var/tmp/com.apple.posterkit.provider.path.descriptor-*`: 94 leftover staging directories,
  23 of them with a 7400 copy. These are the extension's new descriptors before PosterBoard imports
  them into the store (CollectionsPoster: "Creating new descriptor for default wallpaper"), each one
  copied from `/Library` at that moment [inf]. They are not read after the import [inf] and are left
  alone;
- CollectionsPoster's own data container (`Containers/Data/PluginKitPlugin/D9467C2C-...`) is empty: no
  image cache there.
Both renderers of boot 136 (pids 333 and 322) decoded all five layers from HEIC, so neither read the
patched `/Library` bundle. What they drew is therefore a data-store copy: the descriptor copy (gallery
snapshots of the descriptors that PosterBoard re-imported in that boot, made from the unpatched files
while ocean-putfile was still writing) or a configuration version with its own copy made since the
dump [inf; which one is not known offline]. ocean-putfile now patches every copy it finds, and the
next boot's `poster data store copy:` lines show which exist. A lock screen drawn from the
identifier alone uses `/Library`, which is patched as before.
- Not the cause: another variant (the sizes are 375w-812h's, and `ocean-wkfix` admits only it), a
  compiled CA archive (WallpaperKit opens the `.ca` with `+[CAPackage packageWithContentsOfURL:type:
  options:error:]`, i.e. `index.xml` → `main.caml`), a disk image cache (WallpaperKit's
  `_wallpaperCache` is an `NSCache`, in memory; no cache path among its strings), or WallpaperKit
  decoding the HEIC files itself (the layered wallpapers go through `CAPackage`, and the layers'
  images are the `main.caml` `src` values [inf; short Swift strings are immediates, so a string
  search cannot rule this out completely]).
- Timing: `wait` only holds ocean-devload. In boot 136 PosterBoard (`exec` at 1612) and the first
  CollectionsPoster (3279) started while ocean-putfile was still writing; a copy made by that
  CollectionsPoster may still come from the old `/Library` files.

**Boot 136's writes were lost.** Boot 137 wrote all eight `/Library` files again and saved the
originals again (lines 1077-3362), so neither the bundle files nor `/private/var/ocean/orig/` were
on disk. Its log starts with `jnl: b(2, 0): replay_journal` (160) and `hfs: Removed 16 orphaned /
unlinked files and 100 directories` (253): boot 136 ended in a reset, and the root is one journaled
HFS+ volume (no data volume). Each file was fsync'ed before its rename, but the renames stayed in the
journal's in-memory transaction [inf]. ocean-putfile now ends every writing run with `F_FULLFSYNC`
(which flushes the whole journal and the eMMC cache) and `sync()`.

**Do the HEIC files have to be replaced?** No. The PNG is used when the `main.caml` of the copy that
is drawn names it. CoreAnimation loads `<contents src=...>` with `CGImageSourceCreateWithURL` and
imports no `kCGImageSourceTypeIdentifierHint` [obs: QuartzCore imports], so ImageIO picks the decoder
from the file's bytes, not its name [inf]. PNG data under the `.HEIC` name would therefore probably
decode too, but it changes Apple's files and is not needed; it was not done.

### 8.7 Boot 138: nothing could be created (`live-20261228-114518.txt`) [obs unless marked]
- The installer of 1aa8a73 ran (`exec ocean-putfile` 929, lines 1876-3263) and ended `done, with
  errors`. **Every file it tried to write failed at the first step:** `cannot create ….ocean-new`
  for the five PNGs and the three originals in `/Library` and `/private/var/ocean/orig/`, and for
  every file of the data-store copy `descriptors/1D1CB739-98FD-4BC2-9619-471937C8A9DF/versions/13`.
  `cannot save the original, main.caml NOT replaced` follows from that: there was no saved original
  (else the line is `original kept from an earlier run`, which was already allowed to go on), so it
  tried to create one and could not. The backups of boots 136/137 were not on disk either.
- Reading worked (the `same` comparisons and the copy scan ran). That error message had no errno,
  so the cause is not known. Candidates: the volume full, the root read-only by then, or a damaged
  directory after three journal replays in a row (`hfs: Removed 31 orphaned / unlinked files and 201
  directories`, line 256; boot 137: 16 and 100) [inf]. Other daemons wrote early in that boot
  (`UMD_INIT: diskSaveUserSessions Success`, 610), and the store itself changed since 12-27 (a new
  descriptor UUID with versions 11 to 13), so the volume is not read-only from the start [inf].
- Versions 11 and 12 of that descriptor were found but each line was refused with `no such wallpaper
  on this root` for its `NAME.ca/main.caml`: in those versions the `.ca` directory or its `main.caml`
  is missing or not a plain file (a symlink, say). Which one was not printed. Only version 13 was a
  complete copy. No configuration copy exists. CollectionsPoster still made 9 `420f` and 2 `444f`
  surfaces: nothing had changed on disk.

What changed in ocean-putfile:
- every failure says why: `cannot create X (errno N)`, `cannot open X (errno N)`, `fchown|fchmod|
  fsync|rename|read/write failed (errno N) for X`; after the first failed create, one line
  `ocean-putfile: volume: F of B blocks free, block size S, mounted read-write|READ-ONLY` (statfs);
- a data-store copy is used only if all three `NAME.ca` are real directories with a plain
  `main.caml`. Otherwise one line `wallpaper: poster data store copy skipped, incomplete (NAME.ca/
  main.caml is missing|a symlink|a directory|...): ROOT`, which is not an error (exit 0);
- a `main.caml` that already names PNG files (ours, its original lost) is not saved as the
  "original": `main.caml already names PNG files, no original to save`, and the write goes on. A saved
  original that names PNG files gets a `WARNING` line, and `--wallpaper-restore` refuses to put it
  back.
Host tests for each (an `assets/` directory with mode 555: errno 13 and the volume line, the file
left as it was, exit 1; versions 10 and 12 of a descriptor with a missing and a symlinked
`main.caml`; our `main.caml` with no backup; a PNG "original").

Next boot: the command of §8.5 (`build/devpayload-139.img`).
- If the `cannot create` lines come back, the errno and the `volume:` line say what to do:
  errno 28 (ENOSPC) or few free blocks: free space (with the user's OK: the image is synced from the
  PC, `tools/ocean-image-sync.py`); errno 30 (EROFS) or `READ-ONLY`: find what remounts `/`; errno 5
  (EIO) or 2 (ENOENT) in only these directories: check the volume offline with `fsck.hfsplus -n` on a
  fresh copy of the phone's root (`docs/display-scaling.md` describes the copy and sync steps).
- If the writes work: the lines of §8.5, with `skipped, incomplete` for the descriptor's versions 11
  and 12 and `poster data store copy:` for version 13; on the boot after, all `unchanged`.

## 9. The tile blocks are surfaces reused while in use: IOSurface use counts (xnu 2190, 2026-12-29)
Boots 181 and 182 still draw wallpaper 7400 with 512x512 blocks (`device-info/ui-runs/20261229-180012/10-back-home-home.png`:
some black, some showing another tile's pixels, some right). The PNG route of §8 cannot work while
the root refuses writes (§8.7). This section finds the cause in the kernel instead; the fix needs no
write to the phone's root.

Sources: `live-20261229-175542.txt` (boot 181), `live-20261229-180426.txt` (boot 182), IOSurface,
CMPhoto and CoreVideo in the 20H392 dyld cache (`build/dyld/20H392__iPhone10,3_6`, symbols from
`build/dyld/a2s.txt`, disassembled with `rz-asm` in scratch), SweetSurface.cpp of the ios-topaz base
with our patches applied (facts only).

### 9.1 What the logs show [obs]
- The decode surfaces are made by CollectionsPoster itself (`SWEET SURF: CollectionsPoster create ...`),
  not by mediaserverd. Per tiled layer there is exactly **one** 512x512 `420f` surface and one 512x512
  `BGRA` surface, next to the layer's full-size `L008` and `BGRA` (boot 182, lines 4299-4362: Arm
  1326x1326 ids 21-24, Body 1271x1823 ids 25-28, Leg 1326x1160 ids 35-38). Head (1105x1160, 3x3 tiles)
  gets a full-size `420f` (id 34) and no tile surface of its own; backboardd samples id 34 directly
  (`newTextureWithDescriptor:iosurface:plane: ... surface 34 '420f' plane 0/1`).
- Nine to twelve tiles per layer went through one tile surface. Correct output would need the tiles
  decoded strictly one after another; the screen shows tiles with other tiles' pixels and black tiles,
  i.e. tile surfaces overwritten (or not yet written) while still being read.

### 9.2 Why: the use count traps did nothing [obs: code; inf: that this is the whole cause]
- IOSurface.framework keeps a use count per `IOSurfaceClient` and category at client + 8 (two u32).
  `IOSurfaceClientIncrementUseCountForCategory` (`0x1a3986ad4`) calls `iokit_user_client_trap` index 0
  with (surface id at client + 0x80, category) only when that count goes 0 -> 1;
  `...DecrementUseCountForCategory` (`0x1a3986c30`) calls index 1 when it goes 1 -> 0. Category must
  be 0 or 1.
- `IOSurfaceIsInUse` -> `IOSurfaceClientIsInUse` (`0x1a39832d0`) reads the **u64 at +0x18 of the shared
  state page** (client + 0x70 = lock result + 8) and answers `!= 0`;
  `IOSurfaceClientIsInUseForCategory` (`0x1a3986dfc`) reads one u32 of it. That word is the count of
  all tasks: only the kernel can keep it. `IOSurfaceGetUseCount` returns the local count (client + 8).
- SweetSurface's traps 0 and 1 (`trapUseCount`) returned success and did nothing. The word only
  moved with SweetFramebuffer's display holds (`sweet_hold`, +1 while a surface is on the panel), so
  every other surface always read as **not in use**.
- Who depends on it: CMPhoto's surface pool, `CMPhotoSurfacePoolCreateImageSurfaceWithAlignment`
  (`0x1a5db1fe4`-`0x1a5db202c`): for each pooled surface on its free list, skip it if
  `IOSurfaceIsInUse`, else reuse it when the size matches. `Pool_MarkBufferAsUsed` increments the use
  count of a surface it hands out, `CMPhotoCreateCGImageWithPixelBuffer` increments it for the
  CGImage it wraps around a surface, and the tiled-layer decode
  (`-[CMPhotoTiledLayer _decodeImageRectangle:...]` block) increments it too. CoreVideo's
  `CVPixelBufferBacking::okToReuse` (`0x1a1ec09ac`) and `CVDataBufferBacking::okToReuse` make
  CVPixelBufferPool behave the same way. QuartzCore and VideoToolbox increment and test it as well.
- So a tile (or image) surface returned to the pool while a decode, a conversion or a CGImage still
  held it was handed out again at once: one tile surface per layer, tiles overwritten. This matches
  §9.1 [inf: not traced at run time]. The earlier PNG twins (§8) would have avoided CMPhoto, which is
  why they were expected to help.

### 9.3 The fix: xnu patch 2190 [obs: the change; it is not booted yet]
`xnu/patches/2190-ocean-surface-use-count.patch` (SweetSurface.cpp only):
- Each view (`SweetSurfaceRef`, one task's mapping of a surface) counts the uses it holds per
  category. Trap 0 adds 1 to the view and atomically to the state page u32 at +0x18 + 4 x category;
  trap 1 takes 1 off both. Trap 1 for a category the task does not hold changes nothing (logged).
  The non-detached view is used; while the framework releases a view (trap 4 seen) the detached one.
- A view gives back what it still holds when it is released (trap 5) or freed (its task's user
  client closes), so a task that dies holding a surface does not leave it in use forever.
- The display's holds use the same word (64-bit add on the low u32) and are unchanged.
- boot-arg `sweetsurf_use=0`: both traps do nothing again (the old behaviour).
- Builds: push to main (16 KB, with 2180-2182, run 52636366003), and branch `bisect/4k-no2180-2190`
  = `bisect/4k-no2180` (boot 182's kernel: no 2180-2182) + 2190, 4 KB (run 52636417831,
  `gh workflow run xnu.yml --ref bisect/4k-no2180-2190 -f pages=4k`). 2190 touches only
  SweetSurface.cpp, 2180-2182 only SweetFramebuffer.cpp.

### 9.4 Next boot (main session)
Same payload as boot 182 (no new payload option; `--wkfix` stays, no `--wallpaper-png`), only the
kernel changes:
```bash
gh run download 52636417831 -n xnu-kernel-4k -D build/xnu/out-4k-2190/xnu-kernel-4k
mkdir -p build/xnu/out-4k-2190/xnu-kernel && cp build/xnu/out-4k-2190/xnu-kernel-4k/* build/xnu/out-4k-2190/xnu-kernel/
KERNEL=build/xnu/out-4k-2190 build/boot-ui.sh 183      # same environment as boot 182 (8 cores)
```
(For the 16 KB kernel instead: `gh run download 52636366003 -n xnu-kernel -D build/xnu/out-2190` and
`KERNEL=build/xnu/out-2190`.)

Expected lines:
```
SWEET SURF: IOCoreSurfaceRoot registered
SWEET SURF: use counts kept (state page +0x18, patch 2190; boot-arg sweetsurf_use=0 turns them off)
SWEET SURF: use: backboardd +1 id N category 0 -> 1 (this task 1)        (OceanMetal command buffers)
SWEET SURF: use: backboardd -1 id N category 0 -> 0 (this task 0)
SWEET SURF: use: CollectionsPoster +1 id N category 0 -> 1 (this task 1)  (CMPhoto's pool)
```
(the first 4 changes of each of the first 12 process names, 64 lines at most), and up to 16
`SWEET SURF: use: id N released with A/B uses held, given back -> X/Y`.
- In CollectionsPoster's create lines: **more than one** 512x512 `0x34323066` surface per tiled layer
  (one per tile in flight) [inf]. Still exactly one per layer means the decode does not go through
  the in-use test, and the cause is elsewhere (then look at the order of the tile writes).
- Screenshot: the wallpaper without blocks.
- `no such surface in this task` or `none held by this task` lines in numbers point at a view
  bookkeeping problem (they should be rare: a lookup racing a release).

Risks: surfaces now really read as in use, so CoreAnimation, CMPhoto and CoreVideo allocate a new
buffer instead of reusing one that is held: more surfaces alive (watch the `census` lines and wired
MB). Anything that increments and never decrements now keeps its surface out of reuse (before, such
leaks were invisible); backboardd's leaked swap textures (`swap surfaces: still alive ... (leaked)`)
are the candidate. If frames stall or memory grows, boot with `XARGS="sweetsurf_use=0"` to compare.

Undo: boot a kernel without 2190 (`out-4k-no2180`, `out-2182`), or `sweetsurf_use=0`. Nothing is
written to the phone.

Not done: the "redirect the HEIC reads to PNGs in ocean-wkfix" route (B). It needs no kernel, but
only hides the bug from this one wallpaper (Photos, CMPhoto thumbnails and every pooled CVPixelBuffer
user have the same problem). Keep it for the case where 2190 does not change the picture.
