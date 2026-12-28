#!/bin/bash
# One-time install of the dev-payload loader (docs/dev-payload.md) into a COPY
# of the iOS root image:
#
#   sudo tools/ocean-devload-install.sh build/iosroot-ogpu.img
#
# fsck, mount (loop, nodev/nosuid/noexec), ocean-root-tweaks.py --ogpu-only
# --devpayload=build/oceandev/ocean-devload --devpayload-ext=OceanMetal
# --remove-job=com.ocean.mtl-probe --remove-job=com.ocean.ogpu-test, unmount,
# fsck twice. After this, OceanMetal.bundle, mtl-probe and GPU test clients
# come from the boot image (tools/ocean-devpayload.sh, mkboot-xnu.sh
# --devpayload=IMG). Then tools/ocean-image-sync.py writes the changed blocks.
# The image holds Apple's software: it stays in build/.
set -euo pipefail
img=${1:?image}
[[ $(id -u) == 0 ]] || { echo "run with sudo" >&2; exit 1; }
[[ -f $img && ! -L $img ]] || { echo "no image $img" >&2; exit 1; }
here=$(cd "$(dirname "$0")" && pwd)
bin=$here/../build/oceandev/ocean-devload
[[ -f $bin && ! -L $bin ]] || { echo "no $bin (run tools/oceandev/build.sh)" >&2; exit 1; }
fsck.hfsplus -f -y "$img" | tail -1
m=$(mktemp -d)
mount -t hfsplus -o loop,force,nodev,nosuid,noexec "$img" "$m"
trap 'umount "$m" 2>/dev/null; rmdir "$m"' EXIT
python3 -I "$here/ocean-root-tweaks.py" "$m" --ogpu-only "--devpayload=$(realpath "$bin")" \
	--devpayload-ext=OceanMetal --remove-job=com.ocean.mtl-probe --remove-job=com.ocean.ogpu-test
ls -l "$m/usr/local/bin/ocean-devload" "$m/System/Library/Extensions/OceanMetal.bundle"
sync
umount "$m"
trap 'rmdir "$m"' EXIT
fsck.hfsplus -f -y "$img" | tail -1
fsck.hfsplus -f -y "$img" | tail -1
echo "done: $img"
