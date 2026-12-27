#!/bin/bash
# Install ogpu-test (GPU milestone M4 client) into a COPY of the iOS root
# image, nothing else:
#
#   sudo tools/ocean-ogpu-install.sh build/iosroot-ogpu.img build/oceangpu/ogpu-test [build/oceanmetal]
#
# The optional third argument also installs OceanMetal.bundle and mtl-probe
# (ocean-root-tweaks.py --oceanmetal=DIR).
#
# fsck, mount (loop, nodev/nosuid/noexec), ocean-root-tweaks.py
# --ogpu-test=BIN --ogpu-only (binary to /usr/local/bin/ogpu-test, run-once
# launchd job com.ocean.ogpu-test), unmount, fsck twice. Then
# tools/ocean-image-sync.py writes only the changed blocks to the phone.
# The image holds Apple's software: it stays in build/.
set -euo pipefail
img=${1:?image}; bin=${2:?ogpu-test binary}; metal=${3:-}
[[ $(id -u) == 0 ]] || { echo "run with sudo" >&2; exit 1; }
[[ -f $img && ! -L $img ]] || { echo "no image $img" >&2; exit 1; }
[[ -f $bin && ! -L $bin ]] || { echo "no binary $bin" >&2; exit 1; }
[[ -z $metal || -d $metal/OceanMetal.bundle ]] || { echo "no OceanMetal.bundle in $metal" >&2; exit 1; }
here=$(cd "$(dirname "$0")" && pwd)
fsck.hfsplus -f -y "$img" | tail -1
m=$(mktemp -d)
mount -t hfsplus -o loop,force,nodev,nosuid,noexec "$img" "$m"
trap 'umount "$m" 2>/dev/null; rmdir "$m"' EXIT
python3 -I "$here/ocean-root-tweaks.py" "$m" "--ogpu-test=$(realpath "$bin")" ${metal:+"--oceanmetal=$(realpath "$metal")"} --ogpu-only
ls -l "$m/usr/local/bin/ogpu-test"
python3 -I -c 'import plistlib,sys; j=plistlib.load(open(sys.argv[1],"rb"))["LaunchDaemons"]["/System/Library/LaunchDaemons/com.ocean.ogpu-test.plist"]; print("job:", j["Label"], j["Program"], j["UserName"])' "$m/System/Library/xpc/launchd.plist"
[[ -z $metal ]] || ls -ld "$m/System/Library/Extensions/OceanMetal.bundle" "$m/usr/local/bin/mtl-probe"
sync
umount "$m"
trap 'rmdir "$m"' EXIT
fsck.hfsplus -f -y "$img" | tail -1
fsck.hfsplus -f -y "$img" | tail -1
echo "done: $img"
