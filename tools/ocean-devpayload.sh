#!/bin/bash
# Build a dev payload: the small HFS+ image a boot image carries as xnu's RAM
# disk, mounted at boot on /private/var/ocean/dev by ocean-devload, which then
# runs the jobs of its devpayload.conf (docs/dev-payload.md).
#
#   tools/ocean-devpayload.sh [OPTIONS] OUT.img [SRC[:DEST]]...
#
# SRC is a file or directory copied into the payload at DEST (relative to the
# mount point). Without :DEST an executable file goes to bin/NAME, a NAME.bundle
# directory to Extensions/NAME.bundle, anything else to NAME.
# OPTIONS, turned into devpayload.conf lines in the order given:
#   --run "PATH ARGS"   start PATH at boot, do not wait (relative PATH: in the payload)
#   --wait "PATH ARGS"  start PATH and wait for it
#   --sleep N           wait N seconds before the next line
#   --env NAME=VALUE    environment of the jobs after it
#   --conf FILE         append FILE's lines verbatim
#   --oceanmetal[=DIR]  DIR (default build/oceanmetal, from tools/oceanmetal/build.sh):
#                       OceanMetal.bundle -> Extensions/OceanMetal.bundle and
#                       mtl-probe -> bin/mtl-probe, plus the lines
#                       "env OCEANMETAL_BUNDLE=<that bundle>" and
#                       "run bin/mtl-probe --delay=60" (as the root's com.ocean.mtl-probe)
#   --ca-swap[=DIR]     DIR (default build/oceanmetal): ca-swap -> bin/ca-swap, plus
#                       "run bin/ca-swap --gate --delay=180": it presents frames only
#                       when the boot-args have oceancaswap=1 (2: with backboardd
#                       paused); docs/ca-swap-test.md. Use with --oceanmetal.
# The next four go to m9.conf, run by the payload's own bin/ocean-devload (copied from
# build/oceandev, $OCEANDEV_DIR or $OCEANDEV_LOADER) at the place of the first of them:
#   --inject "LIB PROG..."   kern.exec_inject += LIB for PROG (LIB relative: in the payload)
#   --caenv "PROG NAME=VALUE" environment that an injected ocean-caenv.dylib sets in PROG
#   --kickstart "LABEL [PROC]" restart that KeepAlive launchd job (SIGTERM, launchd restarts it)
#   --watch "PROC SECONDS [N]" N more starts of PROC within SECONDS: payload libraries out of
#                       kern.exec_inject (crash-loop safety net)
#   --waitgpu SECONDS   wait until /dev/oceangpu reports the GPU ready (at most SECONDS)
#   --m9[=DIR]          M9 bring-up, backboardd composites on OceanMetal (docs/m9-bringup.md):
#                       DIR's OceanMetal.bundle (default build/oceanmetal) and
#                       build/oceandev/ocean-caenv.dylib ($OCEANDEV_DIR) -> lib/, the lines
#                       "caenv backboardd OCEANMETAL_ALLPROCS=1" and CA_* bring-up options,
#                       "inject lib/ocean-caenv.dylib backboardd", "waitgpu $M9_WAITGPU"
#                       (default 240: the restart waits for the GPU), "kickstart com.apple.backboardd",
#                       "watch backboardd 900 4"
#                       (4 more starts in 15 min: injection removed). Put it before --oceanmetal so the
#                       restart happens early in the boot (before SpringBoard is up).
#                       CoreAnimation draws with its generic uber shader (CA_FORCE_GENERIC_SHADERS=1):
#                       2 pipelines, always cached, but ~32k instructions per pixel.
#   --m9-specialised[=DIR]  the same with CA_DISABLE_GENERIC_SHADERS=1 instead: CoreAnimation
#                       compiles a specialised pipeline per layer kind (cached image layer:
#                       11 instructions); a set the cache lacks falls back to the generic
#                       entry and is logged (/private/var/tmp/oceanmetal-fc-misses.txt) for the
#                       next cache (docs/m9-bringup.md section 11). M9_SHADERS=specialised makes
#                       --m9 do this too (M9_SHADERS=generic, the default, keeps the generic shader).
#                       More environment for --m9 / --m9-specialised: M9_DIRTY_REGIONS=1 (CA's dirty
#                       regions on), M9_GPU_TIME=0 (no pass timestamps), M9_GMEM=1|2, M9_RESYNC=0
#                       (no CA_FORCE_RESOURCE_SYNC: finish_image stops waiting for the GPU;
#                       docs/60fps-plan.md section 12), M9_WAITGPU=SECONDS.
#   --uikit-prefs[=CLASS] status bar for the 720x1520 notched panel (docs/display-scaling.md):
#                       prefs/com.apple.UIKit.plist with UIStatusBarVisualProviderClassName = CLASS
#                       (default _UIStatusBarVisualProvider_Split1125) and
#                       UIPreferredContentSizeCategoryName = UICTContentSizeCategoryM (the value
#                       the root had before boot 96 replaced the file), build/oceandev/ocean-putfile
#                       ($OCEANDEV_DIR) -> bin/, and the line "wait bin/ocean-putfile ... 501 501 600"
#                       that installs it as mobile's /private/var/mobile/Library/Preferences/com.apple.UIKit.plist
#   --metal-apps "ID..." the per-process gate (docs/metal-apps.md): oceanmetal-apps.plist at the
#                       payload root ({Apps = [ID...]}, bundle identifiers or program names,
#                       "com.example.*" prefixes), read by OceanMetal.bundle in every Metal client:
#                       the listed ones get the GPU (with boot-arg oceanmetal=1). Repeatable.
#   --mtl-app[=DIR]     DIR's mtl-app (default build/oceanmetal) -> bin/mtl-app, "mtl-app" added to
#                       --metal-apps, and "run bin/mtl-app --delay=$MTL_APP_DELAY --as-mobile
#                       --seconds=60" (default delay 300: after --m9's backboardd restart): an
#                       animated CAMetalLayer composited by backboardd. Use with --m9.
#   --wkfix[=PROG,...]  wallpaper at @2x (docs/wallpaper-statusbar.md section 7): build/oceandev/
#                       ocean-wkfix.dylib ($OCEANDEV_DIR) -> lib/, and the line "inject
#                       lib/ocean-wkfix.dylib CollectionsPoster" (or the listed programs): WallpaperKit
#                       then loads the @3x-only wallpaper bundles (only the 375w-812h@3x variant).
#                       Give it before --m9, so the inject line is not behind --m9's waitgpu.
#   --torch             flashlight (docs/flashlight.md): build/oceandev/ocean-torch.dylib ($OCEANDEV_DIR)
#                       -> lib/, and the m9.conf lines "inject lib/ocean-torch.dylib mediaserverd",
#                       "kickstart com.apple.mediaserverd", "watch mediaserverd 900 4": mediaserverd
#                       serves com.apple.coremedia.flashlight from the kernel's kern.ocean_torch.
#                       Needs boot-arg oceantorch=1 (tools/mkboot-xnu.sh then also puts
#                       /product/camera "flash" into the ADT: MobileGestalt camera-flash).
#   --wallpaper-png DIR wallpaper 7400's layers as PNG (docs/wallpaper-statusbar.md section 8): DIR from
#                       python3 -I tools/wallpaper-heic2png.py --out DIR (NAME.ca/main.caml and
#                       NAME.ca/assets/*.png of the 375w-812h@3x bundle only) -> wallpaper/, the list
#                       wallpaper/files.txt (PNGs first, each main.caml last), build/oceandev/ocean-putfile
#                       ($OCEANDEV_DIR) -> bin/, and the m9.conf line "wait bin/ocean-putfile
#                       --wallpaper-list /private/var/ocean/dev/wallpaper/files.txt": writes them into
#                       the bundle's .ca directories and into every copy of the bundle in PosterBoard's
#                       data store, which is what CollectionsPoster draws (section 8.6) (owner/mode of
#                       the main.caml there; originals of main.caml saved once to
#                       /private/var/ocean/orig/; unchanged files skipped; HFS journal committed).
#                       Give it before --wkfix and --m9 (ahead of waitgpu, before the poster starts).
#   --wallpaper-restore the m9.conf line "wait bin/ocean-putfile --wallpaper-restore": the saved
#                       main.caml files back, in the bundle and in the data-store copies (undoes
#                       --wallpaper-png; the PNG files stay, unused)
#   --leanallow NAMES   NAME[,NAME]: the line "leanallow NAMES" right after mgcache, at the top of
#                       m9.conf (repeatable, names merged): the payload's loader adds them to the
#                       kernel's kern.ocean_lean_allow (ocean 2104), so daemons of the kernel's lean
#                       list run without boot-arg oceanleanallow= (launchd retries each ~10 s).
#                       Repeats dropped; at most 510 characters, names at most 32 (p_name). Notes
#                       names not in the kernel's lean list and RunAtLoad-only ones that the
#                       sysctl cannot bring back (docs/dev-payload.md "Lean allow list")
#   --no-mgcache        leave out the "mgcache" line every payload otherwise starts m9.conf
#                       with: the payload's loader moves MobileGestalt's answer cache aside
#                       (to /private/var/ocean/orig/, never deleted) when the ADT hash in
#                       boot-arg oceanmg= (tools/mkboot-xnu.sh) differs from
#                       /private/var/ocean/mg-adt-stamp, so iOS rebuilds it from the new
#                       device tree (docs/mobilegestalt.md). Runs first, before any kickstart.
#   --size BYTES        image size (default: contents + 25% + 256 KB, 16 KB multiple)
# Then: tools/mkboot-xnu.sh --devpayload=OUT.img KERNEL [BOOT.img] [boot-args]
# SPDX-License-Identifier: MIT
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
usage() { sed -n '2,/^# SPDX/p' "$0" | sed 's/^# \{0,1\}//; /^SPDX/d' >&2; exit 2; }

conf=()
size=()
items=()
gens=()
out=
have_bundle=0
have_caenv=0
have_wkfix=0
have_torch=0
have_putfile=0
have_wallpaper=0
metal_apps=()
# --m9's CoreAnimation options for backboardd (reasons: docs/m9-bringup.md, section 3)
M9_CAENV=(CA_DISABLE_PRECOMPILED_PIPELINES=1 CA_DISABLE_TILE_SHADERS=1
	CA_DISABLE_INPLACE_SHADERS=1 CA_DISABLE_FRAMEBUFFER_COMPRESSION=1 CA_FORCE_RESOURCE_SYNC=1
	CA_DISABLE_DIRTY_REGIONS=1 CA_DISABLE_ACCELERATED_HDR=1 CA_DISABLE_HDR_PREWARM=1
	CA_DISABLE_APL_FILTER=1 CA_DISABLE_TONEMAPPING=1 OCEANMETAL_FRAMELOG_S=10 OCEANMETAL_DUMP=1
	OCEANMETAL_GPU_TIME=1)
# inject / caenv / kickstart / watch lines go to m9.conf, which the payload's own copy of
# ocean-devload runs ("wait bin/ocean-devload --conf m9.conf" where the first of them was
# given), so a root with an older one-time loader works too
m9conf=()
m9line() {
	[ ${#m9conf[@]} -gt 0 ] || conf+=("wait bin/ocean-devload --conf m9.conf")
	m9conf+=("$1")
}
# OceanMetal.bundle (once) and the env line pointing at it
add_bundle() {
	local d=$1 f
	for f in "$d/OceanMetal.bundle/OceanMetal" "$d/OceanMetal.bundle/Info.plist"; do
		[ -f "$f" ] || { echo "ocean-devpayload: $f missing (run tools/oceanmetal/build.sh)" >&2; exit 1; }
	done
	[ $have_bundle = 0 ] || return 0
	have_bundle=1
	items+=("$d/OceanMetal.bundle:Extensions/OceanMetal.bundle")
	conf+=("env OCEANMETAL_BUNDLE=/private/var/ocean/dev/Extensions/OceanMetal.bundle")
}
# mgcache (docs/mobilegestalt.md): first line of m9.conf unless --no-mgcache is given anywhere
mgcache=1
leanallow=
prev=
for a in "$@"; do
	[ "$a" != --no-mgcache ] || mgcache=0
	if [ "$prev" = --leanallow ]; then
		[[ $a =~ ^[A-Za-z0-9._-]+(,[A-Za-z0-9._-]+)*$ ]] || { echo "ocean-devpayload: bad --leanallow list '$a'" >&2; exit 1; }
		leanallow=${leanallow:+$leanallow,}$a
	fi
	prev=$a
done
if [ -n "$leanallow" ]; then
	# the loader keeps at most 510 characters (kern.ocean_lean_allow is 512 bytes with the NUL) and
	# drops repeats; the kernel compares p_name, the file name cut to 32 characters
	declare -A seen=()
	uniq=
	IFS=, read -ra names <<< "$leanallow"
	for n in "${names[@]}"; do
		[ -z "${seen[$n]:-}" ] || continue
		seen[$n]=1
		uniq=${uniq:+$uniq,}$n
		[ ${#n} -le 32 ] || { echo "ocean-devpayload: --leanallow name '$n' is longer than 32 characters: the kernel compares the first 32 only (p_name)" >&2; exit 1; }
	done
	[ ${#uniq} -le 510 ] || { echo "ocean-devpayload: --leanallow list is ${#uniq} characters, kern.ocean_lean_allow holds 510" >&2; exit 1; }
	leanallow=$uniq
	# names the kernel does not refuse anyway (no effect), when the kernel source is here
	ksrc=$root/refs/xnu-8796/bsd/kern/kern_exec.c
	if [ -f "$ksrc" ]; then
		klean=$(sed -n '/exec_ocean_lean\[\] = {/,/^};/p' "$ksrc" | grep -o '"[^"]*"' | tr -d '"' | tr '\n' ' ')
		for n in "${names[@]}"; do
			[[ " $klean " == *" $n "* ]] || echo "ocean-devpayload: note: --leanallow $n: not in the kernel's lean list, no effect" >&2
		done
	fi
	# RunAtLoad jobs that launchd starts before the loader writes the sysctl: refused then, and
	# not asked for again, so launchd never retries them (boots 126-128, docs/wallpaper-statusbar.md 7.8)
	for n in "${names[@]}"; do
		case $n in peopled | nanoprefsyncd | softwareupdated | OTACrashCopier | accessoryupdaterd | familynotificationd)
			echo "ocean-devpayload: note: --leanallow $n: started at load before the loader runs and not retried; only boot-arg oceanleanallow= lets it run" >&2 ;;
		esac
	done
fi
[ $mgcache = 0 ] || m9line "mgcache"
# leanallow (ocean 2104): early, before any waitgpu/kickstart, so launchd's next retry starts them
[ -z "$leanallow" ] || m9line "leanallow $leanallow"
while [ $# -gt 0 ]; do
	case $1 in
	--no-mgcache) shift ;;
	--leanallow) [ $# -ge 2 ] || usage; shift 2 ;;
	--run) conf+=("run $2"); shift 2 ;;
	--wait) conf+=("wait $2"); shift 2 ;;
	--sleep) conf+=("sleep $2"); shift 2 ;;
	--env) conf+=("env $2"); shift 2 ;;
	--conf) while IFS= read -r l || [ -n "$l" ]; do conf+=("$l"); done < "$2"; shift 2 ;;
	--oceanmetal|--oceanmetal=*)
		d=$root/build/oceanmetal
		[ "$1" = --oceanmetal ] || d=${1#--oceanmetal=}
		[ -f "$d/mtl-probe" ] || { echo "ocean-devpayload: $d/mtl-probe missing (run tools/oceanmetal/build.sh)" >&2; exit 1; }
		add_bundle "$d"
		items+=("$d/mtl-probe:bin/mtl-probe")
		conf+=("run bin/mtl-probe --delay=60")
		shift ;;
	--inject) m9line "inject $2"; shift 2 ;;
	--caenv) m9line "caenv $2"; shift 2 ;;
	--kickstart) m9line "kickstart $2"; shift 2 ;;
	--watch) m9line "watch $2"; shift 2 ;;
	--waitgpu) m9line "waitgpu $2"; shift 2 ;;
	--m9|--m9=*|--m9-specialised|--m9-specialised=*)
		d=$root/build/oceanmetal
		shaders=${M9_SHADERS:-generic}
		case $1 in
		--m9-specialised) shaders=specialised ;;
		--m9-specialised=*) shaders=specialised; d=${1#--m9-specialised=} ;;
		--m9=*) d=${1#--m9=} ;;
		esac
		case $shaders in
		generic) shader_env=CA_FORCE_GENERIC_SHADERS=1 ;;
		specialised) shader_env=CA_DISABLE_GENERIC_SHADERS=1 ;;
		*) echo "ocean-devpayload: M9_SHADERS=$shaders: generic or specialised" >&2; exit 2 ;;
		esac
		lib=${OCEANDEV_DIR:-$root/build/oceandev}/ocean-caenv.dylib
		[ -f "$lib" ] || { echo "ocean-devpayload: $lib missing (run tools/oceandev/build.sh)" >&2; exit 1; }
		add_bundle "$d"
		[ $have_caenv = 1 ] || items+=("$lib:lib/ocean-caenv.dylib")
		have_caenv=1
		# docs/m9-bringup.md: backboardd only gets the device (boot-arg oceanmetal=1 keeps
		# every other process on the gate), CoreAnimation's bring-up options, then a restart
		# M9_DIRTY_REGIONS=1: leave CA_DISABLE_DIRTY_REGIONS out (partial redraws). Only worth it once
		# CA reuses its swap surfaces (docs/m9-bringup.md section 13): a fresh surface is redrawn whole
		caenv=("${M9_CAENV[@]}")
		[ "${M9_DIRTY_REGIONS:-0}" = 1 ] && caenv=("${caenv[@]/CA_DISABLE_DIRTY_REGIONS=1/}")
		# M9_GPU_TIME=0: no render pass timestamps (OCEANMETAL_GPU_TIME, docs/metal-ca-gpu-cost.md section 2)
		[ "${M9_GPU_TIME:-1}" = 0 ] && caenv=("${caenv[@]/OCEANMETAL_GPU_TIME=1/}")
		# M9_RESYNC=0: leave CA_FORCE_RESOURCE_SYNC out (docs/60fps-plan.md item 4, section 12): CA's
		# finish_image then no longer waits for the GPU inside the encode window. For an A/B boot
		# against the default (1: as before); read the frames3 line's waitUntilCompleted counts
		case ${M9_RESYNC:-1} in
		0) caenv=("${caenv[@]/CA_FORCE_RESOURCE_SYNC=1/}") ;;
		1) ;;
		*) echo "ocean-devpayload: M9_RESYNC=${M9_RESYNC}: 0 or 1" >&2; exit 2 ;;
		esac
		# M9_GMEM=1 / 2: OCEANMETAL_GMEM for backboardd (docs/metal-gmem.md; off by default since
		# boot 142, where GMEM for the large passes made them 25-60 % slower: no binning pass yet)
		case ${M9_GMEM:-0} in
		1|2) caenv+=("OCEANMETAL_GMEM=${M9_GMEM}") ;;
		esac
		for v in OCEANMETAL_ALLPROCS=1 "$shader_env" "${caenv[@]}"; do
			[ -n "$v" ] || continue
			m9line "caenv backboardd $v"
		done
		m9line "inject lib/ocean-caenv.dylib backboardd"
		# boot 94: backboardd's Metal device was made before /dev/oceangpu existed; restart it
		# once the GPU is up (the kernel's bring-up takes a while after launchd starts)
		m9line "waitgpu ${M9_WAITGPU:-240}"
		m9line "kickstart com.apple.backboardd"
		m9line "watch backboardd 900 4"
		shift ;;
	--ca-swap|--ca-swap=*)
		d=$root/build/oceanmetal
		[ "$1" = --ca-swap ] || d=${1#--ca-swap=}
		[ -f "$d/ca-swap" ] || { echo "ocean-devpayload: $d/ca-swap missing (run tools/oceanmetal/build.sh)" >&2; exit 1; }
		items+=("$d/ca-swap:bin/ca-swap")
		conf+=("run bin/ca-swap --gate --delay=180")
		shift ;;
	--uikit-prefs|--uikit-prefs=*)
		cls=_UIStatusBarVisualProvider_Split1125
		[ "$1" = --uikit-prefs ] || cls=${1#--uikit-prefs=}
		[[ $cls =~ ^_UIStatusBarVisualProvider_[A-Za-z0-9_]+$ ]] || { echo "ocean-devpayload: bad class '$cls'" >&2; exit 1; }
		putfile=${OCEANDEV_DIR:-$root/build/oceandev}/ocean-putfile
		[ -f "$putfile" ] || { echo "ocean-devpayload: $putfile missing (run tools/oceandev/build.sh)" >&2; exit 1; }
		gen=$(mktemp -d)
		gens+=("$gen")
		python3 -I -c 'import plistlib, sys
plistlib.dump({"UIStatusBarVisualProviderClassName": sys.argv[2],
               "UIPreferredContentSizeCategoryName": "UICTContentSizeCategoryM"},
              open(sys.argv[1], "wb"), fmt=plistlib.FMT_BINARY)' "$gen/com.apple.UIKit.plist" "$cls"
		[ $have_putfile = 1 ] || items+=("$putfile:bin/ocean-putfile")
		have_putfile=1
		items+=("$gen/com.apple.UIKit.plist:prefs/com.apple.UIKit.plist")
		conf+=("wait bin/ocean-putfile /private/var/ocean/dev/prefs/com.apple.UIKit.plist /private/var/mobile/Library/Preferences/com.apple.UIKit.plist 501 501 600")
		shift ;;
	--wkfix|--wkfix=*)
		progs=CollectionsPoster
		[ "$1" = --wkfix ] || progs=${1#--wkfix=}
		[[ $progs =~ ^[A-Za-z0-9._-]+(,[A-Za-z0-9._-]+)*$ ]] || { echo "ocean-devpayload: bad --wkfix list '$progs'" >&2; exit 1; }
		lib=${OCEANDEV_DIR:-$root/build/oceandev}/ocean-wkfix.dylib
		[ -f "$lib" ] || { echo "ocean-devpayload: $lib missing (run tools/oceandev/build.sh)" >&2; exit 1; }
		[ $have_wkfix = 1 ] || items+=("$lib:lib/ocean-wkfix.dylib")
		have_wkfix=1
		m9line "inject lib/ocean-wkfix.dylib ${progs//,/ }"
		shift ;;
	--torch)
		lib=${OCEANDEV_DIR:-$root/build/oceandev}/ocean-torch.dylib
		[ -f "$lib" ] || { echo "ocean-devpayload: $lib missing (run tools/oceandev/build.sh)" >&2; exit 1; }
		[ $have_torch = 0 ] || { echo "ocean-devpayload: --torch given twice" >&2; exit 1; }
		have_torch=1
		items+=("$lib:lib/ocean-torch.dylib")
		m9line "inject lib/ocean-torch.dylib mediaserverd"
		m9line "kickstart com.apple.mediaserverd"
		m9line "watch mediaserverd 900 4"
		shift ;;
	--wallpaper-png|--wallpaper-restore)
		putfile=${OCEANDEV_DIR:-$root/build/oceandev}/ocean-putfile
		[ -f "$putfile" ] || { echo "ocean-devpayload: $putfile missing (run tools/oceandev/build.sh)" >&2; exit 1; }
		[ $have_putfile = 1 ] || items+=("$putfile:bin/ocean-putfile")
		have_putfile=1
		if [ "$1" = --wallpaper-restore ]; then
			m9line "wait bin/ocean-putfile --wallpaper-restore"
			shift
			continue
		fi
		[ $# -ge 2 ] && [ -d "$2" ] || { echo "ocean-devpayload: --wallpaper-png DIR: no directory '${2:-}'" >&2; exit 1; }
		[ $have_wallpaper = 0 ] || { echo "ocean-devpayload: --wallpaper-png given twice" >&2; exit 1; }
		have_wallpaper=1
		gen=$(mktemp -d)
		gens+=("$gen")
		# the same check as ocean-putfile's: 7400's three .ca directories, main.caml and assets/*.png only
		python3 -I - "$2" "$gen/files.txt" <<'PY' || exit 1
import os, re, sys
src, out = sys.argv[1], sys.argv[2]
cas = ["7400.WWDC_2022_%s-375w-812h@3x~iphone.ca" % k for k in ("Background", "Floating", "Foreground")]
lines, total = [], 0
def bad(m):
    sys.exit("ocean-devpayload: --wallpaper-png: " + m)
for d, subdirs, files in os.walk(src):
    rel = os.path.relpath(d, src)
    for f in files:
        r = os.path.normpath(os.path.join(rel, f))
        parts = r.split(os.sep)
        if parts[0] not in cas:
            bad(f"{r}: not in one of wallpaper 7400's .ca directories {cas}")
        if parts[1:] == ["main.caml"]:
            if re.search(rb'src="[^"]*\.HEIC"', open(os.path.join(src, r), "rb").read(), re.I):
                bad(f"{r} still names HEIC files (run tools/wallpaper-heic2png.py --out)")
            continue
        if len(parts) != 3 or parts[1] != "assets" or not parts[2].endswith(".png") or parts[2][0] == "." \
                or len(parts[2]) > 120 or any(ord(c) < 32 or c == "\x7f" for c in parts[2]):
            bad(f"{r}: only NAME.ca/main.caml and NAME.ca/assets/X.png")
        if open(os.path.join(src, r), "rb").read(8) != b"\x89PNG\r\n\x1a\n":
            bad(f"{r}: not a PNG")
        total += os.path.getsize(os.path.join(src, r))
        lines.append(r)
for ca in cas:
    if os.path.isfile(os.path.join(src, ca, "main.caml")):
        lines.append(ca + "/main.caml")
if not lines:
    bad(f"{src}: nothing to install")
lines.sort(key=lambda r: (r.split("/")[0], r.endswith("/main.caml"), r))
with open(out, "w") as f:
    f.write("\n".join(lines) + "\n")
print(f"  wallpaper 7400: {len(lines)} files, {total} bytes of PNG", file=sys.stderr)
if total > 8 << 20:
    print("ocean-devpayload: note: more than 8 MB of PNG; the payload rides in the boot image and xnu's RAM", file=sys.stderr)
PY
		items+=("$2:wallpaper" "$gen/files.txt:wallpaper/files.txt")
		m9line "wait bin/ocean-putfile --wallpaper-list /private/var/ocean/dev/wallpaper/files.txt"
		shift 2 ;;
	--metal-apps)
		for id in $2; do
			[[ $id =~ ^[A-Za-z0-9._-]+(\.\*)?$ ]] || { echo "ocean-devpayload: bad --metal-apps entry '$id'" >&2; exit 1; }
			metal_apps+=("$id")
		done
		shift 2 ;;
	--mtl-app|--mtl-app=*)
		d=$root/build/oceanmetal
		[ "$1" = --mtl-app ] || d=${1#--mtl-app=}
		[ -f "$d/mtl-app" ] || { echo "ocean-devpayload: $d/mtl-app missing (run tools/oceanmetal/build.sh)" >&2; exit 1; }
		items+=("$d/mtl-app:bin/mtl-app")
		metal_apps+=(mtl-app)
		conf+=("run bin/mtl-app --delay=${MTL_APP_DELAY:-300} --as-mobile --seconds=60")
		shift ;;
	--size) size=(--size "$2"); shift 2 ;;
	-h|--help) usage ;;
	-*) echo "ocean-devpayload: unknown option $1" >&2; usage ;;
	*) if [ -z "$out" ]; then out=$1; else items+=("$1"); fi; shift ;;
	esac
done
[ -n "$out" ] || usage
if [ ${#metal_apps[@]} -gt 0 ]; then
	gen=$(mktemp -d)
	gens+=("$gen")
	python3 -I -c 'import plistlib, sys
plistlib.dump({"Apps": sorted(set(sys.argv[2:]))}, open(sys.argv[1], "wb"))' "$gen/oceanmetal-apps.plist" "${metal_apps[@]}"
	items+=("$gen/oceanmetal-apps.plist:oceanmetal-apps.plist")
fi
if [ ${#m9conf[@]} -gt 0 ]; then
	loader=${OCEANDEV_LOADER:-${OCEANDEV_DIR:-$root/build/oceandev}/ocean-devload}
	[ -f "$loader" ] || { echo "ocean-devpayload: $loader missing (run tools/oceandev/build.sh)" >&2; exit 1; }
	items+=("$loader:bin/ocean-devload")
fi

stage=$(mktemp -d)
trap 'rm -rf "$stage" "${gens[@]}"' EXIT
for it in "${items[@]}"; do
	src=${it%%:*}
	if [ "$src" != "$it" ]; then
		dest=${it#*:}
	elif [ -d "$src" ] && [[ $src == *.bundle ]]; then
		dest=Extensions/$(basename "$src")
	elif [ -f "$src" ] && [ -x "$src" ]; then
		dest=bin/$(basename "$src")
	else
		dest=$(basename "$src")
	fi
	dest=${dest#/}
	[ -e "$src" ] || { echo "ocean-devpayload: $src: no such file" >&2; exit 1; }
	case /$dest/ in */../*|*/./*|//) echo "ocean-devpayload: bad destination '$dest'" >&2; exit 1 ;; esac
	mkdir -p "$stage/$(dirname "$dest")"
	cp -R --no-preserve=ownership -P "$src" "$stage/$dest"
	echo "  $src -> $dest"
done

if [ ${#m9conf[@]} -gt 0 ]; then
	{
		echo "# m9.conf, made by tools/ocean-devpayload.sh: run by bin/ocean-devload --conf m9.conf (docs/m9-bringup.md)"
		printf '%s\n' "${m9conf[@]}"
	} > "$stage/m9.conf"
fi
{
	echo "# devpayload.conf, made by tools/ocean-devpayload.sh (format: tools/oceandev/ocean-devload.c)"
	[ ${#conf[@]} -eq 0 ] || printf '%s\n' "${conf[@]}"
} > "$stage/devpayload.conf"
rev=$(git -C "$root" rev-parse --short HEAD 2>/dev/null || echo nogit)
git -C "$root" diff --quiet HEAD 2>/dev/null || rev=$rev-dirty
echo "$(basename "$out") $(date -u +%Y-%m-%dT%H:%M:%SZ) $rev" > "$stage/devpayload.id"
chmod -R u+rwX,go+rX,go-w "$stage"

python3 -I "$root/tools/ocean-devpayload.py" build "$out" "$stage" "${size[@]}"
bytes=$(stat -c %s "$out")
[ "$bytes" -le $((64 << 20)) ] || echo "ocean-devpayload: warning: $bytes bytes; the boot image and xnu's RAM both carry it" >&2
if command -v fsck.hfsplus >/dev/null; then
	fsck.hfsplus -n "$out" | grep -q 'appears to be OK' || { fsck.hfsplus -n "$out" >&2; echo "ocean-devpayload: fsck failed" >&2; exit 1; }
	echo "fsck.hfsplus: OK"
fi
echo "== devpayload.conf"
{ grep -v '^#' "$stage/devpayload.conf" || true; } | sed 's/^/  /'
if [ -f "$stage/m9.conf" ]; then
	echo "== m9.conf"
	grep -v '^#' "$stage/m9.conf" | sed 's/^/  /'
fi
echo "== $out"
python3 -I "$root/tools/ocean-devpayload.py" ls "$out" | sed 's/^/  /'
