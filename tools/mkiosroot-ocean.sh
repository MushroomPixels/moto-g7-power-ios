#!/bin/bash
# Build the iOS root filesystem image for ocean: one journaled, case-sensitive
# HFS+ volume (open-source XNU has no APFS) holding the iPhone X OS volume and
# its two cryptexes, for the iOS partition on the eMMC (rd=emmcroot0).
#
#   tools/mkiosroot-ocean.sh OS.dmg SYSTEMOS.dmg APPOS.dmg OUT.img [SIZE]
#
# Inputs come from the user's own IPSW (BuildManifest: OS, Cryptex1,SystemOS,
# Cryptex1,AppOS), unpacked into build/. The output contains Apple's software:
# it stays in build/ (git-ignored) and is never published.
#
# Needs apfs-fuse, hfsprogs (mkfs.hfsplus / fsck.hfsplus), rsync and sudo:
# the volumes are mounted as root so ownership, modes, hard links and
# symlinks copy over unchanged (rsync -aH --numeric-ids).
#
# Same layout as ios-sweet / ios-topaz use (their notes explain why):
#  - cryptexes under /private/preboot/Cryptexes/{OS,App} (one volume here,
#    where a real device has a separate preboot volume);
#  - the shared cache also at /System/Library/Caches/com.apple.dyld (hard
#    links), and cryptex-only files hard-linked to their root path, since
#    dyld without cryptex support does not look inside the cryptexes;
#  - logd's stores pre-made (owner _logd 272, .migrated markers);
#  - a plain-plist system keybag for topaz's built-in AppleKeyStore.
set -euo pipefail

usage() { sed -n '2,8p' "$0"; exit 2; }
[[ $# -ge 4 ]] || usage
os=$(realpath "$1"); sysos=$(realpath "$2"); appos=$(realpath "$3")
out=$4; size=${5:-16G}
for t in apfs-fuse mkfs.hfsplus fsck.hfsplus rsync; do
	command -v "$t" >/dev/null || { echo "missing tool: $t" >&2; exit 1; }
done
[[ ! -e $out ]] || { echo "$out exists; refusing to overwrite" >&2; exit 1; }

work=$(mktemp -d "${TMPDIR:-/tmp}/mkiosroot.XXXXXX")
mounted=()
finish() {
	local still=0 m
	for ((i = ${#mounted[@]} - 1; i >= 0; i--)); do
		m=${mounted[i]}
		# root-owned FUSE mounts are opaque to this user: ask as root
		sudo mountpoint -q "$m" && { sudo umount "$m" 2>/dev/null || sudo umount -l "$m" || true; }
		sudo mountpoint -q "$m" && still=1
	done
	if [[ $still == 0 ]]; then
		# only links and empty mount points live here: no recursive delete
		find "$work" -maxdepth 1 -type l -delete
		find "$work" -mindepth 1 -maxdepth 1 -type d -empty -delete
		rmdir "$work" 2>/dev/null || true
	else
		echo "something is still mounted under $work; left as is" >&2
	fi
}
trap finish EXIT

# apfs-fuse only treats a file as a disk image when its name ends in .dmg,
# and splits options on ',' (iPhone10,3 paths): mount through plain links.
mount_apfs() {      # SRC NAME
	ln -s "$1" "$work/$2.dmg"
	mkdir "$work/$2"
	sudo "$(command -v apfs-fuse)" "$work/$2.dmg" "$work/$2"
	mounted+=("$work/$2")
}
mount_apfs "$os" os
mount_apfs "$sysos" sysos
mount_apfs "$appos" appos

echo "== creating $size HFS+ image $out"
truncate -s "$size" "$out"
mkfs.hfsplus -s -J -v iOSRoot "$out"
R="$work/root"
mkdir "$R"
sudo mount -t hfsplus -o loop,force "$out" "$R"
mounted+=("$R")

put() {     # SRC DST
	echo "== copying ${1#"$work"/} -> /${2#"$R"/}"
	sudo mkdir -p "$2"
	sudo rsync -aH --numeric-ids "$1/" "$2/"
}
put "$work/os/root" "$R"
put "$work/sysos/root" "$R/private/preboot/Cryptexes/OS"
put "$work/appos/root" "$R/private/preboot/Cryptexes/App"

echo "== shared cache links"
cache=System/Library/Caches/com.apple.dyld
sudo mkdir -p "$R/$cache"
for f in "$R/private/preboot/Cryptexes/OS/$cache"/*; do
	sudo ln -f "$f" "$R/$cache/$(basename "$f")"
done

echo "== cryptex-only files at their root path"
linked=0
for c in OS App; do
	base="$R/private/preboot/Cryptexes/$c"
	while IFS= read -r -d '' rel; do
		rel=${rel#./}
		[[ $rel == "$cache"/* ]] && continue
		dst="$R/$rel"
		sudo test -e "$dst" -o -L "$dst" && continue
		sudo mkdir -p "$(dirname "$dst")"
		# Linux hfsplus cannot hard-link a symlink: copy those
		if sudo test -L "$base/$rel"; then
			sudo cp -P "$base/$rel" "$dst"
		else
			sudo ln "$base/$rel" "$dst"
		fi
		linked=$((linked + 1))
	done < <(cd "$base" && sudo find . ! -type d -print0)
done
echo "   $linked files"

echo "== logd stores and system keybag"
db="$R/private/var/db"
sudo install -d -o 272 -g 272 -m 0751 "$db/diagnostics"
sudo install -d -o 272 -g 272 -m 0755 "$db/uuidtext" "$db/diagnostics/timesync"
for d in diagnostics uuidtext diagnostics/timesync; do
	sudo install -o 272 -g 272 -m 0644 /dev/null "$db/$d/.migrated"
done
sudo install -d -o 0 -g 0 -m 0700 "$R/private/var/keybags"
cat <<'EOF' | sudo install -o 0 -g 0 -m 0600 /dev/stdin "$R/private/var/keybags/systembag.kb"
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict><key>KeyBagKeys</key><data>T0NFQU4=</data></dict></plist>
EOF

df -h "$R"
sudo umount "$R"
# Linux hfsplus decomposes a few non-ASCII names differently from Apple's
# tables; fsck_hfs rewrites them (first pass), the second must find it OK.
fsck.hfsplus -f -y "$out" | grep -v 'Illegal name' || true
fsck.hfsplus -f -y "$out" | tail -1 | grep -q 'appears to be OK' ||
	{ echo "fsck still repairing $out" >&2; exit 1; }
# Advisory: the Linux port's check-only mode still flags a "minor repair" of
# the volume header right after a clean repair pass (VIStat 0x8000); XNU
# mounts it and replays the journal.
fsck.hfsplus -f -n "$out" | tail -1 || true
echo "== $out ready"
