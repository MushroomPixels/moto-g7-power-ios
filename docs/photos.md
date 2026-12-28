# Photos (MobileSlideShow) and assetsd

Status 2026-12-28 (boot 137, kernel 2105): the Photos app opens to nothing because its library
daemon `assetsd` dies in a loop. Below: what the crash is, where in assetsd it happens, what is
ruled out, and what the next boot must log to name the cause. Nothing on the phone or its image was
changed. Tags: [obs] seen in a log, a binary or the image; [inf] inferred.

Sources: `device-info/logs/live-20261228-110526.txt` (boot 137) and the earlier live logs, the dyld
cache of 20H392 (`build/dyld/20H392__iPhone10,3_6`, symbols from `build/dyld/a2s.cache`), assetsd,
launchd plists and preferences read with `7z` from `build/iosroot-phone.img` (the 12-27 19:35 phone
dump), file owners from that image's HFS+ catalog (read-only walk). All of it read only.

## 1. The crash [obs]

Boot 137: 17 `exec assetsd`, 16 `CRASH assetsd[...] sig 6`, all with the same registers and
backtrace, `reason ns 2 code 0x6: (none)` (a plain SIGABRT, no exit reason). launchd restarts it
each time (`KeepAlive: {Crashed: true}`). Same signature in every boot since 12-25 23:26
(`live-20261225-232615.txt`); the two earlier boots that exec'd assetsd (12-25 16:47 and 20:45) never
got as far as its first keybag call.

Symbolicated (`tools/ocean-symbolicate.py LOG assetsd`, slide 0x4064000 from the CRASH header):

| frame | unslid | image | symbol |
| --- | --- | --- | --- |
| pc | 0x1c2617198 | libsystem_kernel | `__pthread_kill +0x8` |
| lr | 0x1d1ba65f8 | libsystem_pthread | `pthread_kill +0xd0` |
| 0 | 0x18dc5c4b8 | libsystem_c | `abort +0x7c` |
| 1 | 0x1d1adef54 | libc++abi | end of `abort_message` (the return address lands on the next symbol, `__aligned_malloc_with_fallback`) |
| 2 | 0x1d1acfa4c | libc++abi | `demangling_terminate_handler() +0x12c` |
| 3 | 0x1800d2afc | libobjc | `_objc_terminate() +0x7c` |
| 4-5 | 0x1d1ade424 / 0x1d1ade3d4 | libc++abi | `std::__terminate`, `std::terminate` |
| 6 | 0x18db98794 | libdispatch | `_dispatch_client_callout +0x24` |
| 7 | 0x18db3a73c | libdispatch | `_dispatch_continuation_pop +0x1bc` |
| 8 | 0x18db39e60 | libdispatch | `_dispatch_async_redirect_invoke +0x24c` |
| 9 | 0x18db47ab0 | libdispatch | `_dispatch_root_queue_drain +0x154` |

An **uncaught Objective-C exception** in a block run on a dispatch queue (a concurrent queue
redirected to a root queue). `_dispatch_client_callout` is where the exception stopped unwinding,
so the throwing frames are gone from the stack. The exception's name and reason are not in the log:
ReportCrash is refused (`sweetnoexec`), so there is no .ips, and the kernel's CRASH lines carry only
registers and the frame-pointer chain.

`syncdefaultsd` dies with the same top frames 23 times in boot 137 (and in every boot since 12-25),
but from an XPC/mach message handler (`_dispatch_client_callout4` ← `_dispatch_mach_msg_invoke`).
Same mechanism (uncaught exception), a different caller; whether the same cause is not known.

## 2. Where in assetsd [obs from the binaries, inf for the order]

Each run ends the same way in the log:

```
SWEET AKS: assetsd sel 0 ... -> 0x0      (libaks opens AppleKeyStore)
SWEET AKS: assetsd sel 7 ... -> 0x0      (aks_get_lock_state)
exec com.apple.datamigrator              (in 8 of the 16 runs, within 4 lines before the crash)
CRASH assetsd[...] sig 6
```

- **sel 7** is `MKBDeviceUnlockedSinceBoot` (MobileKeyBag, 0x1ae3df824): it returns bit 2 of the
  lock state. Our stub answers 0x4, so "unlocked since boot" is true and assetsd goes on. In
  PhotoLibraryServices it is called from `+[PLFirstUnlockProtection waitUntilFirstUnlock]` and
  `+[PLPhotoLibrary systemPhotoLibraryIsObtainable]` (BL scan of the PhotoLibraryServices text).
  No other keybag call follows (no sel 17, no wrap/unwrap): the keybag is not what fails.
- assetsd builds its library start-up as a list of operations
  (`-[PLIOSPlatformLibraryServicesDelegate ...]`, names like
  `PLiOSPlatformLibraryServicesOperationNameWaitForFirstUnlock`, `...RefreshRampState`,
  `...WaitDataMigrationCheckpoint`, `...PrepareOTARestore`, `...CameraIngestRecovery`,
  `...MigrateOrRebuild`, then the common `PLLibraryServicesOperationName*` ones), each created with
  `+operationWithName:requiredState:parentProgress:execution:` and run on queues.
- **WaitDataMigrationCheckpoint** (assetsd block at 0x100006ae0): `[[modelMigrator
  deviceRestoreMigrationSupport] hasCompletedDataMigratorPrerequisitesForTrackingRestoreFromCloud]`,
  and if not, `waitForDataMigratorPrerequisitesForTrackingRestoreFromCloud`. The first asks
  DataMigration `DMIsMigrationNeeded()` (soft-linked); the second dispatches
  `DMPerformMigrationReturningAfterPlugin(@"com.apple.MobileSlideShow")` to a global queue and
  waits on a semaphore. Both are XPC calls to `com.apple.datamigrator`, which launchd starts on
  demand: the `exec com.apple.datamigrator` right before half of the crashes [inf].
  The assertions on this path (`NSAssertionHandler`, so an NSInternalInconsistencyException):
  "Already waited for prerequisites" (`PLDeviceRestoreMigrationSupport.m` line 497, the wait
  called twice), and the soft-link failures for `DataMigrationLibrary()` and
  `PLDMPerformMigrationReturningAfterPlugin`. DataMigration.framework is in the cache, so the
  soft-link ones should not fire. DataMigration itself only logs on failure ("Can't connect to
  migrator service!", "Data migrator XPC interruption ...") and does not throw.
- So the exception is raised during library start-up, right around the data-migration checkpoint,
  before the library is created: `/private/var/mobile/Media/PhotoData` is still empty on the
  phone dump, and there is no `/private/var/mobile/Library/Photos` at all. The one thing assetsd
  has written is `com.apple.assetsd.plist` (`PLSyndicationLastUpdateDate`).

The exact throw site is not pinned: PhotoLibraryServices has 88 `objc_exception_throw` sites and
many more `+[NSException raise:format:]` / `NSAssert` sites, and the exception unwound past them.

## 3. Ruled out [obs]

| suspect | finding |
| --- | --- |
| keybag / data protection (AppleKeyStore stub, patch 2099) | only sel 0 and sel 7, both succeed; first unlock reads as done |
| library directory permissions | `/private/var/mobile/Media`, `Media/PhotoData`, `Media/DCIM`, `Media/Photos`: uid 501 gid 501 mode 0750 (HFS+ catalog of `iosroot-phone.img`), as on a real phone |
| daemon refused by oceanlean | boot 137 ran with `oceanlean=0`; only fairplayd.H2, bluetoothd and ReportCrash are refused (`sweetnoexec`) |
| sandbox | no `SWEET Sandbox` line for assetsd |
| data migration never configured | `com.apple.migration.plist` for mobile has `LastSystemVersion = 20H392` and `DMUserDataDisposition` (`tools/ocean-root-tweaks.py`); the MobileSlideShow migrator bundle is present |
| DataMigration soft link | `/System/Library/PrivateFrameworks/DataMigration.framework/DataMigration` is in the shared cache |
| GPU / Metal, HEIC decode | assetsd dies before any library exists, so before any thumbnail or decode work |

## 4. Next boot: log the exception reason (no code change)

The kernel already has the tool: for a process named in boot-arg **`sweetscan`** that dies with
SIGABRT or SIGTRAP, `sweet_crash_strings()` (osfmk/kern/exception.c) prints the printable runs of
its malloc heap as `STR ...` lines (at least 24 characters with 2 spaces, at most 700 lines per
crash). The NSException's reason string is among them. The default list is
`backboardd,SpringBoard`, so assetsd was never scanned.

Boot 138+ (same kernel, same payload): add

```
sweetscan=assetsd,syncdefaultsd
```

Boot 137's arguments are 568 characters and the limit is 607 (`BOOT_LINE_LENGTH` 608), so this
(+31) fits. If `sweetsyserr=assetsd` (failing syscalls with their paths, +20) is wanted as well,
drop something to stay under 607 (for example `sweetfps=1`, 11 characters, and `-noprogress`, 12).
Use `sweetscan=assetsd` alone if the log gets too long: each crash can add up to 700 lines.

What to look for after `STR scan of assetsd heap`:

- `*** Terminating app due to uncaught exception '<Name>', reason: '<reason>'` or the reason text
  alone, near `NSInternalInconsistencyException` / `NSInvalidArgumentException`.
- PhotoLibraryServices assertion texts and file names (`PLDeviceRestoreMigrationSupport.m`,
  "Already waited for prerequisites", "Invalid parameter not satisfying: ...").
- Paths under `/private/var/mobile/Media/PhotoData` or `/private/var/mobile/Library/Photos`.
- The `STR done: N KiB scanned, M strings` line ends each scan.

Then pick the fix by where the reason points:

| reason points at | most contained fix |
| --- | --- |
| a data-migration answer (migration needed / plugin state) | preference change on the image (com.apple.migration / assetsd domain), described for the user's OK first |
| a missing service (an XPC connection that is nil / invalid) | allow or start that daemon (dev payload `leanallow`, or out of `sweetnoexec`) |
| a missing system capability (volume capabilities, clone, file protection on HFS+) | kernel answer (patch proposal 2106+) |
| a bad file in PhotoData or the assetsd preferences | move that file aside on the image, described for the user's OK first |

## 5. What Photos needs after assetsd [inf unless marked]

- **assetsd** owns the library and every client talks to it (`com.apple.photos.service`): Photos,
  PhotosPosterProvider, PhotosReliveWidget, photoanalysisd and mediaanalysisd (all exec'd in boot
  137 [obs]). Nothing in Photos works until it stays up.
- **Library**: empty (DCIM and PhotoData have no files [obs]), so the first working start creates
  `Photos.sqlite` and shows an empty library. No migration of old data is needed.
- **JPEG**: ImageIO decodes JPEG in software when the hardware JPEG driver is missing.
- **HEIC**: decoded in software on this phone (no HEVC hardware: no `AppleVXD393` / `AppleAVD`
  [obs, docs/wallpaper-statusbar.md]). The wallpaper's tiled HEIC layers came out with missing or
  garbled 512x512 tiles in boots 131/134 [obs], so HEIC photos and HEIC thumbnails may show the same
  blocks. JPEG and PNG imports avoid it.
- **HEVC video**: same software path, slow at best. H.264 is the safer test format.
- **Thumbnails** are made by assetsd (table thumbs) with ImageIO / CoreGraphics on the CPU.
- **The grid**: PhotosUICore draws it with `PXGEngine`, which has a Metal renderer
  (`PXGMetalRenderer`) and a view/layer renderer (`PXGViewRenderer`) [obs, symbols]. Which one runs
  without an app Metal device is not checked; apps' Metal (oceanmetal=2, docs/metal-apps.md) would
  give it the Metal one.

## 6. Tools

- `tools/ocean-symbolicate.py LOG [PROCESS]`: symbolicates the CRASH lines of a live log with the
  slide from each header (needs `build/dyld/a2s.txt`, a sorted text dump of `a2s.cache`; see the
  script's help).
- File owners were read with a short read-only HFS+ catalog walk (volume header -> catalog fork
  extents -> leaf records, BSD info at +32 of each file/folder record); the image was not mounted.
