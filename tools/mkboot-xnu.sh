#!/bin/bash
# Build a fastboot-bootable image that boots xnu on ocean (RAM only):
#   kernel  = our shim
#   ramdisk = SWEETXNU payload (CI kernel + ocean ADT + boot-args)
# Usage: tools/mkboot-xnu.sh KERNEL [OUT.img] ["boot-args"]
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
kernel=${1:?usage: tools/mkboot-xnu.sh KERNEL [OUT.img] [boot-args]}
out=${2:-$root/build/ocean-xnu-boot.img}
args=${3:-"debug=0xc serial=3 cpus=1 keepsyms=1 -noprogress wdt=-1"}
mkdir -p "$root/build"
python3 -I "$root/tools/mkadt_ocean.py" "$root/build/ocean.adt"
python3 -I "$root/tools/third_party/ios-sweet/mkpayload.py" "$kernel" "$root/build/ocean.adt" \
	"$root/build/ocean-xnu.payload" --cmdline "$args" >/dev/null
RAMDISK="$root/build/ocean-xnu.payload" "$root/shim/build.sh" "$root/backups/boot_b.img" "$out"
