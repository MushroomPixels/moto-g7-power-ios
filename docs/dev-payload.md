# Dev payload: userland test files in the boot image

Status 2026-12-27: built and checked offline only (the payload image, the boot image that carries
it, the loader's logic on the PC, the root tweak on a fake root). Not booted yet.

Testing a new userland build (OceanMetal.bundle + mtl-probe, ogpu-pipe, ...) used to cost an
Android `adb root`, a 7-14 minute pull of `/data/iosroot.img`, a sudo install into a copy and a
block sync. With a dev payload those files travel in the `fastboot boot` image instead, so a driver
change needs only a new boot image. The iOS root changes once, to install a small loader.

## How it works

```
tools/ocean-devpayload.sh  ->  devpayload.img (HFSX volume, built in user space, no sudo)
tools/mkboot-xnu.sh --devpayload=devpayload.img
    mkpayload.py --ramdisk: the image is one more payload segment right after the kernel, and
    the ADT gets /chosen/memory-map "RAMDisk" = <phys, size>
boot: the shim copies it like a kernel segment, below the ADT and boot_args (inside
    topOfKernelData, so the VM never takes it over)
xnu IOFindBSDRoot: a RAMDisk entry always becomes /dev/md0 (mdevadd); rd=emmcroot0 still roots
    on the eMMC, so md0 is just a spare block device
launchd job com.ocean.devpayload -> /usr/local/bin/ocean-devload (installed once):
    no /dev/md0 or no HFS+ header on it -> exit (normal boot)
    mount("hfs", /dev/md0, MNT_RDONLY|MNT_NODEV) on /private/var/ocean/dev
    print devpayload.id, then do devpayload.conf line by line (env / sleep / run / wait)
/System/Library/Extensions/OceanMetal.bundle -> /private/var/ocean/dev/Extensions/OceanMetal.bundle
    (symlink, installed once), so Metal's own MetalPluginName load and mtl-probe's dlopen both
    get the payload's copy
```

No kernel change: md0 from the memory-map `RAMDisk` property is stock xnu
(iokit/bsddev/IOKitBSDInit.cpp, before the ocean `emmcroot0` case), and ios-sweet booted root
file systems from exactly this `mkpayload.py --ramdisk` placement on its phone (boots 0024-0027:
`Added memory device md0`, `hfs: mounted SweetRoot on device b(1, 0)`). HFS is built into our
kernel (topaz 0026). The payload is in RAM, mounted read-only, and a boot image without a payload
leaves `/private/var/ocean/dev` an empty directory. The one root write is the `mgcache` line's:
when the ADT changed it renames MobileGestalt's cache into `/private/var/ocean/orig/` and rewrites
`/private/var/ocean/mg-adt-stamp` (docs/mobilegestalt.md §2.2). Payload jobs can write more:
`bin/ocean-putfile` (options `--uikit-prefs` and `--wallpaper-png`), each mode limited to fixed
paths (docs/wallpaper-statusbar.md §1.4 and §8).

### devpayload.conf

One command per line, `#` starts a comment, words are split on blanks (no quoting):

| line | effect |
| --- | --- |
| `env NAME=VALUE` | added to the environment of the jobs after it |
| `sleep N` | wait N seconds |
| `run PATH ARG...` | start PATH, do not wait |
| `wait PATH ARG...` | start PATH, wait, log `exited N` / `killed by signal N` |
| `inject LIB PROG...` | append `LIB PROG...` to the kernel's `kern.exec_inject` (PROG starts with `DYLD_INSERT_LIBRARIES=LIB`); refused unless LIB is a Mach-O |
| `caenv PROG NAME=VALUE` | logged only; an injected `lib/ocean-caenv.dylib` setenv()s it in PROG |
| `kickstart LABEL [PROC]` | SIGTERM (SIGKILL after 5 s) to every PROC (default: LABEL's last part), log the new pid launchd starts |
| `watch PROC SECONDS [N]` | background watcher: N (4) more starts of PROC within SECONDS take the payload's libraries out of `kern.exec_inject` |
| `leanallow NAME[,NAME]...` | add the names to the kernel's `kern.ocean_lean_allow` (ocean 2104), skipping ones already there; see "Lean allow list" below |
| `mgcache` | move MobileGestalt's cache to `/private/var/ocean/orig/` when boot-arg `oceanmg=` differs from `/private/var/ocean/mg-adt-stamp` (docs/mobilegestalt.md); `ocean-devpayload.sh` puts it first in every m9.conf (`--no-mgcache`: not) |

The `inject` to `watch` lines are new (docs/m9-bringup.md), `mgcache` newer still. A root whose one-time loader predates them still
works: `tools/ocean-devpayload.sh` puts them into `m9.conf` and ships the current loader as
`bin/ocean-devload`, started by the line `wait bin/ocean-devload --conf m9.conf`.

A PATH without a leading `/` is inside the payload. Jobs run as root, with stdout and stderr on
`/dev/console` (the USB live log shows them), `OCEAN_DEV=/private/var/ocean/dev`,
`PATH=$OCEAN_DEV/bin:/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin`, `HOME=/var/root`.

Boot-arg `oceandev=0`: ignore the payload; `oceandev=1`: mount it but run nothing (to start jobs
by hand).

### Payload layout (ocean-devpayload.sh defaults)

```
/devpayload.conf             the jobs
/devpayload.id               image name, build time (UTC), git revision (-dirty)
/bin/NAME                    executables given as SRC
/Extensions/NAME.bundle      bundles given as SRC (the targets of the Extensions symlinks)
```

The image is HFSX (case-sensitive HFS+, binary name order), 4 KB blocks, one contiguous extent
per file, owner root:wheel, the source's mode bits; its size is a multiple of 16 KB so that it
ends where md0 ends. `tools/ocean-devpayload.py` writes it from scratch (volume headers, bitmap,
empty extents and attributes B-trees, multi-level catalog B-tree) and reads it back
(`ls`, `extract`). `ocean-devpayload.sh` runs `fsck.hfsplus -n` on every image.

### Lean allow list (`leanallow`, kernel 2104)

The kernel's lean mode (`exec_ocean_lean[]` in bsd/kern/kern_exec.c, on by default since 2104,
boot-arg `oceanlean=0` turns it off) refuses ~80 daemons. Two lists let some of them run: the
boot-arg `oceanleanallow=NAME[,NAME]` (128 characters, and the boot-args hold only 607 bytes)
and, since 2104, the sysctl `kern.ocean_lean_allow` (512 bytes, same format, root-only write,
only `[A-Za-z0-9._-]` and commas, a write replaces it and the kernel logs
`ocean: kern.ocean_lean_allow = "..." (oceanlean on)`). A name in either list runs; a name
also in `sweetnoexec=` is still refused.

```bash
tools/ocean-devpayload.sh --leanallow ospredictiond,intelligenceplatformd \
    --leanallow sleepd,siriactionsd --wkfix --m9 build/devpayload.img
```

puts `leanallow ospredictiond,intelligenceplatformd,sleepd,siriactionsd` into m9.conf right after
`mgcache`, i.e. before `waitgpu` and the kickstarts, a few seconds after launchd starts the
loader. A daemon refused before that is retried by launchd about every 10 s and comes up at its
next try (`exec NAME` without `refused` in the log). The loader logs
`ocean-devload: leanallow: kern.ocean_lean_allow = ...`, or `no sysctl kern.ocean_lean_allow
(kernel before ocean 2104): not set` on an older kernel. To bisect, change only the payload:
the boot-args stay the same from boot to boot. By hand (root shell): `sysctl
kern.ocean_lean_allow=a,b` replaces the list, `sysctl kern.ocean_lean_allow=""` empties it
(daemons already running keep running).

Limits (boots 126 to 128, docs/wallpaper-statusbar.md §7.8):
- The kernel matches only the exec'd file name (`p_name`, cut to 32 characters). It applies to
  XPC services and helpers too, but only to the names in the list. There is no other lean check.
- launchd retries a refused job only while someone asks for it (a pending Mach message), or when
  it is KeepAlive. A RunAtLoad-only job refused before the loader writes the sysctl is not
  started again: `peopled`, `nanoprefsyncd`, `softwareupdated`, `OTACrashCopier`,
  `accessoryupdaterd`, `familynotificationd` never run with lean on, even when allowed. Only the
  boot-arg `oceanleanallow=` helps there.
- `--leanallow` drops repeated names. It refuses a list over 510 characters (the loader's and the
  sysctl's limit) or a name over 32. It notes names the kernel does not refuse anyway (when
  `refs/xnu-8796` is there) and the six names above. The whole lean list is 1109 characters, so
  `kern.ocean_lean_allow` cannot allow everything.

## Once: install the loader into the root

At the next root-image install (the same mount steps as `tools/ocean-ogpu-install.sh`), with sudo:

```bash
tools/oceandev/build.sh                       # build/oceandev/ocean-devload (+ a host build)
img=build/iosroot-ogpu.img                    # the copy that goes to the phone
sudo fsck.hfsplus -f -y "$img"
m=$(mktemp -d)
sudo mount -t hfsplus -o loop,force,nodev,nosuid,noexec "$img" "$m"
sudo python3 -I tools/ocean-root-tweaks.py "$m" --ogpu-only \
    --devpayload=build/oceandev/ocean-devload \
    --devpayload-ext=OceanMetal \
    --remove-job=com.ocean.mtl-probe
sudo umount "$m"; rmdir "$m"
sudo fsck.hfsplus -f -y "$img"; sudo fsck.hfsplus -f -y "$img"
# then tools/ocean-image-sync.py as usual
```

- `--devpayload=BIN`: `/usr/local/bin/ocean-devload`, launchd job `com.ocean.devpayload`
  (run once at load, root, output on `/dev/console`), mount point `/private/var/ocean/dev`.
- `--devpayload-ext=OceanMetal`: moves the installed bundle to `/private/var/ocean/orig/` and
  makes `/System/Library/Extensions/OceanMetal.bundle` a symlink into the payload. A boot without
  a payload then has no OceanMetal at all (driver off, which is the safe default). Repeat for
  other bundles later (e.g. `--devpayload-ext=OceanGLD` for docs/opengl-es-plan.md step 2).
- `--remove-job=com.ocean.mtl-probe`: the root's own probe job would otherwise also run (from
  `/usr/local/bin`, an old build); the payload starts the probe instead. Likewise
  `--remove-job=com.ocean.ogpu-test`.

All three are safe to repeat. `--oceanmetal=DIR` refuses to write through the symlink afterwards.

## Each iteration

```bash
tools/oceanmetal/build.sh                     # or any other userland build
tools/ocean-devpayload.sh --oceanmetal build/devpayload.img \
    build/oceangpu/ogpu-pipe --wait "bin/ogpu-pipe"      # extra files/jobs as needed
tools/mkboot-xnu.sh --devpayload=build/devpayload.img xnu/out/kernel.development.sweet \
    build/ocean-xnu-bootNN.img                # same kernel, same boot-args
fastboot boot build/ocean-xnu-bootNN.img
```

`--oceanmetal` adds `OceanMetal.bundle` and `mtl-probe` and the lines
`env OCEANMETAL_BUNDLE=/private/var/ocean/dev/Extensions/OceanMetal.bundle` and
`run bin/mtl-probe --delay=60` (what the root's `com.ocean.mtl-probe` job did). `--ca-swap` adds
`bin/ca-swap` and `run bin/ca-swap --gate --delay=180`, which presents test frames only with boot-arg
`oceancaswap=1` (docs/ca-swap-test.md). Other options:
`--run`, `--wait`, `--sleep`, `--env`, `--conf FILE`, `--size`; `SRC:DEST` places a file anywhere
in the payload. `DEVPAYLOAD=IMG tools/mkboot-xnu.sh ...` works too; without the option the boot
image is built exactly as before.

The console then shows, e.g.:

```
ocean-devload: /dev/md0 mounted read-only on /private/var/ocean/dev
ocean-devload: payload devpayload.img 2026-12-27T19:10:00Z 981e00e-dirty
ocean-devload: run bin/mtl-probe --delay=60
```

Size: the payload is in the boot image and stays in xnu's RAM for the whole boot (about
0.7 MB for OceanMetal + mtl-probe). `ocean-devpayload.sh` warns above 64 MB; LK loads the boot
ramdisk at 0x81000000 and the shim refuses one that reaches xnu's RAM at 0x92000000 (272 MB).

## mtl-probe without the symlink (proposed change, not applied)

`tools/oceanmetal/mtl-probe.c` dlopens the fixed path
`/System/Library/Extensions/OceanMetal.bundle/OceanMetal`. With `--devpayload-ext=OceanMetal`
that path already resolves into the payload, so mtl-probe needs no change. To also let it load
a bundle from anywhere (a root without the symlink, or a second bundle under test), it could take
the bundle directory from `OCEANMETAL_BUNDLE`, which the payload already sets (`getenv` is
already in its libSystem.tbd):

```c
/* mtl-probe.c: replaces the uses of BUNDLE_EXE in the direct-load path */
static const char *
bundle_exe(void)
{
	static char buf[512];
	const char *dir = getenv("OCEANMETAL_BUNDLE");  /* e.g. /private/var/ocean/dev/Extensions/OceanMetal.bundle */
	size_t i = 0;
	if (dir == NULL || dir[0] != '/') {
		return BUNDLE_EXE;
	}
	for (const char *s = dir; *s && i < sizeof(buf) - 12; s++) {
		buf[i++] = *s;
	}
	for (const char *s = "/OceanMetal"; *s; s++) {
		buf[i++] = *s;
	}
	buf[i] = 0;
	return buf;
}
...
	say("mtl-probe: direct: dlopen ");
	say(bundle_exe());
	say("\n");
	if (dlopen(bundle_exe(), RTLD_NOW) == NULL) {
```

Keep the symlink anyway when Metal itself loads the driver (`oceanmetal=1` kernel,
MetalPluginName): Metal builds `/System/Library/Extensions/<name>.bundle` itself, and a process
that gets one copy from Metal and another from `OCEANMETAL_BUNDLE` would register the
`OceanMTLDevice` class twice.

## Checks done offline

- `tools/oceandev/host-test.sh`: builds a payload of shell-script jobs, `fsck.hfsplus -n`, then
  runs the loader (built for Linux with `-DOD_HOST`) against a fake root for each case: no md0,
  md0 without HFS+, `oceandev=0`, `oceandev=1`, full run (env, run, wait, sleep, exit status,
  missing binary) and a second run on an already mounted payload; payload files byte-identical.
  Also `leanallow` (a file stands in for `kern.ocean_lean_allow`): merged into an existing value
  without duplicates, a second run adds nothing, no file (older kernel) is reported and not
  created, and `--leanallow` refuses a bad list and puts its line right after `mgcache`.
- `fsck.hfsplus -n` clean on payloads with 1800 files in 30 folders (3-level catalog B-tree),
  with empty files and symlinks; `ocean-devpayload.py extract` gives back identical trees.
- `mkboot-xnu.sh --devpayload=`: the boot image's ramdisk equals the payload, its last segment
  equals the dev image, the ADT's RAMDisk = <segment PA, size> and ends at kernel_end; without
  the option the output equals the previous script's (apart from the ADT, which differs between
  any two builds).
- The phone build of ocean-devload: every import is in the 20H392 dyld cache
  (tools/oceanmetal/check-cache.py), LC_CODE_SIGNATURE present.
- `ocean-root-tweaks.py --devpayload --devpayload-ext --remove-job` on a fake root (dry run, then
  twice for real with chown stubbed): files, symlink, moved bundle and launchd.plist as expected.

## Not tested yet (needs the phone)

- md0 and the HFS mount on ocean: the `hfs_mount_args` layout passed to `mount(2)` (taken from
  Apple's hfs_mount.h, checked with a static assert, not against a real mount_hfs) and the read of
  the RAM disk through the kernel's static mapping on the 4 KB-page kernel. Failure shows as
  `ocean-devload: mount /dev/md0 ... failed, error N` and the boot otherwise continues.
- Code signing / dyld of binaries and bundles on the md0 mount and through the Extensions symlink
  (same ad-hoc signatures as from the root, so expected to behave the same).
- Ordering: processes that load Metal before the payload is mounted (backboardd with
  `oceanmetal=2`) see a dangling symlink; mtl-probe, started by the loader, does not race.
  launchd starts backboardd and ocean-devload in the same burst (the three payload boot logs
  `live-20261227-200855`, `-205834`, `-210823`: either first); in those boots the mount still came
  before backboardd's Metal start, by luck. docs/m9-bringup.md makes it
  deterministic with `kickstart com.apple.backboardd` (`tools/ocean-devpayload.sh --m9`).
