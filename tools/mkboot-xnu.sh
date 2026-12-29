#!/bin/bash
# Build a fastboot-bootable image that boots xnu on ocean (RAM only):
#   kernel  = our shim
#   ramdisk = SWEETXNU payload (CI kernel + ocean ADT + boot-args)
#             [+ dev payload, see below]
# Usage: tools/mkboot-xnu.sh [--devpayload=IMG] KERNEL [OUT.img] ["boot-args"]
# --devpayload=IMG (or DEVPAYLOAD=IMG): IMG (tools/ocean-devpayload.sh) rides
# in the payload as xnu's RAM disk (mkpayload.py --ramdisk: ADT /chosen/
# memory-map RAMDisk). xnu makes it /dev/md0 while the root stays rd=emmcroot0;
# ocean-devload (tools/ocean-root-tweaks.py --devpayload) mounts it on
# /private/var/ocean/dev and runs its jobs (docs/dev-payload.md).
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
devpayload=${DEVPAYLOAD:-}
case ${1:-} in --devpayload=*) devpayload=${1#--devpayload=}; shift ;; esac
kernel=${1:?usage: tools/mkboot-xnu.sh [--devpayload=IMG] KERNEL [OUT.img] [boot-args]}
out=${2:-$root/build/ocean-xnu-boot.img}
# sweetbattery/sweetcpufreq/sweetfb_direct default on in topaz and read SD685
# hardware (I2C1, CPU freq LUT, MDP), which raises an SError on ocean.
# Root: the pinned /data/iosroot.img in userdata (ADT /ocean-emmcroot from
# build/iosroot.extents), writable. The userland args are topaz's (launchd
# without AMFI's cache loader, no user watchdog check-in).
# oceangold=1401: Gold PLL at 1401.6 MHz (2035, no voltage change; 800 = GPLL0,
# 2027; ABL leaves the Gold cores at 19.2 MHz).
# sweetfb_stayon/noconsole: keep the panel on (no wake input before 2028/2029)
# and hide the kernel console under the UI. sweetnoexec: services that only
# crash-loop here (FairPlay, Bluetooth without a driver, ReportCrash).
# Lean mode (refuse the daemons in 2037's list, 1.45 GB of RAM, see the plan) is the
# kernel's default since 2104, so oceanlean=1 is no longer passed (12 bytes); oceanlean=0
# turns it off. A kernel before 2104 needs oceanlean=1 in the boot-args. More allowed
# daemons: the dev payload's --leanallow (kern.ocean_lean_allow), not oceanleanallow=.
args=${3:-"debug=0xc serial=3 cpus=4 keepsyms=1 -noprogress wdt=-1 sweetbattery=0 sweetcpufreq=0 sweetfb_direct=0 rd=emmcroot0 emmcrw=1 rootrw=1 unentitled_ios_sim_launch=1 ignition_level=1 wdt_test=no_user_checkin launchd_unsecure_cache=1 sweetnull=SpringBoard sweetusb=2 oceanpanicfb=60 sweetfb_native=1 oceangold=1401 sweetfb_stayon=1 sweetfb_noconsole=1 oceanleanallow=biomed sweetnoexec=fairplayd.H2,bluetoothd,ReportCrash -v"}
mkdir -p "$root/build"
# Eight cores (docs/eight-cores.md): boot-arg cpus=8 (or OCEAN_EIGHT_CORES=1) makes the ADT list
# the four Silver cores after the Gold ones (mkadt_ocean.py --eight-cores). Only the 4 KiB-page
# kernel (CI pages=4k, artifact xnu-kernel-4k) can run them: the Silver cores have no 16 KiB
# granule. The 4 KiB kernel links at 0xfffffff007004000, the 16 KiB one at 0xfffffe0007004000.
case " $args " in *" cpus=8 "*) export OCEAN_EIGHT_CORES=1 ;; esac
# OCEAN_EIGHT_CORES=1 with the default boot-args: cpus=8 instead of cpus=4
[ "${OCEAN_EIGHT_CORES:-0}" != 1 ] || args=$(sed 's/\(^\| \)cpus=4\( \|$\)/\1cpus=8\2/' <<<"$args")
if [ "${OCEAN_EIGHT_CORES:-0}" = 1 ]; then
	text=$(python3 -I -c 'import sys; sys.path.insert(0, sys.argv[1]); import mkpayload
print(hex(mkpayload.parse_macho(bytearray(open(sys.argv[2], "rb").read()))["segs"][0]["vmaddr"]))' \
		"$root/tools/third_party/ios-sweet" "$kernel")
	case $text in
	0xfffffff0*) echo "eight cores: 4 KiB kernel (__TEXT $text), ADT with Gold + Silver" ;;
	*) echo "mkboot-xnu: eight cores need the 4 KiB kernel; $kernel has __TEXT at $text (16 KiB build?)" >&2; exit 1 ;;
	esac
fi
# oceanmg=HASH: the ADT parts MobileGestalt reads (tools/mkadt_ocean.py --mg-hash) plus the
# sweetfb_* boot-args (the framebuffer size and pitch MobileGestalt gets from the kernel).
# The dev payload's "mgcache" line moves MobileGestalt's cache aside when it changes
# (docs/mobilegestalt.md). An oceanmg= already in the boot-args is kept.
fbargs=$(tr ' ' '\n' <<<"$args" | grep '^sweetfb_' | sort | tr '\n' ' ' || true)
# oceantorch=N (N != 0, the kernel's torch, docs/flashlight.md): the ADT gets /product/camera
# "flash" (MobileGestalt camera-flash, the Control Center flashlight) unless OCEAN_CAMERA_FLASH
# is set already. It changes the MobileGestalt hash, so the payload's mgcache line rebuilds the cache.
case " $args " in
*" oceantorch=0 "*) ;;
*" oceantorch="*) export OCEAN_CAMERA_FLASH=${OCEAN_CAMERA_FLASH:-1} ;;
esac
mghash=$(OCEAN_MG_HASH_EXTRA="$fbargs" python3 -I "$root/tools/mkadt_ocean.py" "$root/build/ocean.adt" --mg-hash)
case " $args " in
*" oceanmg="*) echo "MobileGestalt ADT hash $mghash (boot-args keep their own oceanmg=)" ;;
*) args="$args oceanmg=$mghash"; echo "MobileGestalt ADT hash $mghash: boot-arg oceanmg=$mghash" ;;
esac
# mkpayload.py's boot_args line holds 607 bytes and cuts the rest off silently
[ ${#args} -le 607 ] || { echo "mkboot-xnu: boot-args are ${#args} bytes, the limit is 607" >&2; exit 1; }
rd=()
if [ -n "$devpayload" ]; then
	[ -f "$devpayload" ] || { echo "mkboot-xnu: $devpayload missing" >&2; exit 1; }
	rd=(--ramdisk "$devpayload")
fi
info=$(python3 -I "$root/tools/third_party/ios-sweet/mkpayload.py" "$kernel" "$root/build/ocean.adt" \
	"$root/build/ocean-xnu.payload" --cmdline "$args" "${rd[@]}")
[ -z "$devpayload" ] || echo "dev payload $devpayload: $(echo "$info" | grep '^ramdisk:')"

RAMDISK="$root/build/ocean-xnu.payload" "$root/shim/build.sh" "$root/backups/boot_b.img" "$out"
