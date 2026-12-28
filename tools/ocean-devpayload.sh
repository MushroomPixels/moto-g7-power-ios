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
#   --size BYTES        image size (default: contents + 25% + 256 KB, 16 KB multiple)
# Then: tools/mkboot-xnu.sh --devpayload=OUT.img KERNEL [BOOT.img] [boot-args]
# SPDX-License-Identifier: MIT
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
usage() { sed -n '2,/^# SPDX/p' "$0" | sed 's/^# \{0,1\}//; /^SPDX/d' >&2; exit 2; }

conf=()
size=()
items=()
out=
while [ $# -gt 0 ]; do
	case $1 in
	--run) conf+=("run $2"); shift 2 ;;
	--wait) conf+=("wait $2"); shift 2 ;;
	--sleep) conf+=("sleep $2"); shift 2 ;;
	--env) conf+=("env $2"); shift 2 ;;
	--conf) while IFS= read -r l || [ -n "$l" ]; do conf+=("$l"); done < "$2"; shift 2 ;;
	--oceanmetal|--oceanmetal=*)
		d=$root/build/oceanmetal
		[ "$1" = --oceanmetal ] || d=${1#--oceanmetal=}
		for f in "$d/OceanMetal.bundle/OceanMetal" "$d/OceanMetal.bundle/Info.plist" "$d/mtl-probe"; do
			[ -f "$f" ] || { echo "ocean-devpayload: $f missing (run tools/oceanmetal/build.sh)" >&2; exit 1; }
		done
		items+=("$d/OceanMetal.bundle:Extensions/OceanMetal.bundle" "$d/mtl-probe:bin/mtl-probe")
		conf+=("env OCEANMETAL_BUNDLE=/private/var/ocean/dev/Extensions/OceanMetal.bundle"
			"run bin/mtl-probe --delay=60")
		shift ;;
	--ca-swap|--ca-swap=*)
		d=$root/build/oceanmetal
		[ "$1" = --ca-swap ] || d=${1#--ca-swap=}
		[ -f "$d/ca-swap" ] || { echo "ocean-devpayload: $d/ca-swap missing (run tools/oceanmetal/build.sh)" >&2; exit 1; }
		items+=("$d/ca-swap:bin/ca-swap")
		conf+=("run bin/ca-swap --gate --delay=180")
		shift ;;
	--size) size=(--size "$2"); shift 2 ;;
	-h|--help) usage ;;
	-*) echo "ocean-devpayload: unknown option $1" >&2; usage ;;
	*) if [ -z "$out" ]; then out=$1; else items+=("$1"); fi; shift ;;
	esac
done
[ -n "$out" ] || usage

stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT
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
grep -v '^#' "$stage/devpayload.conf" | sed 's/^/  /'
echo "== $out"
python3 -I "$root/tools/ocean-devpayload.py" ls "$out" | sed 's/^/  /'
