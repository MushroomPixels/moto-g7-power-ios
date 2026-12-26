#!/bin/bash
# Build a fastboot-bootable image that boots xnu on ocean (RAM only):
#   kernel  = our shim
#   ramdisk = SWEETXNU payload (CI kernel + ocean ADT + boot-args)
# Usage: tools/mkboot-xnu.sh KERNEL [OUT.img] ["boot-args"]
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
kernel=${1:?usage: tools/mkboot-xnu.sh KERNEL [OUT.img] [boot-args]}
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
# oceanlean=1: refuse the daemons in 2037's list (1.45 GB of RAM, see the plan).
args=${3:-"debug=0xc serial=3 cpus=4 keepsyms=1 -noprogress wdt=-1 sweetbattery=0 sweetcpufreq=0 sweetfb_direct=0 rd=emmcroot0 emmcrw=1 rootrw=1 unentitled_ios_sim_launch=1 ignition_level=1 wdt_test=no_user_checkin launchd_unsecure_cache=1 sweetnull=SpringBoard sweetusb=2 oceanpanicfb=60 sweetfb_native=1 oceangold=1401 sweetfb_stayon=1 sweetfb_noconsole=1 oceanlean=1 oceanleanallow=biomed sweetnoexec=fairplayd.H2,bluetoothd,ReportCrash -v"}
mkdir -p "$root/build"
python3 -I "$root/tools/mkadt_ocean.py" "$root/build/ocean.adt"
python3 -I "$root/tools/third_party/ios-sweet/mkpayload.py" "$kernel" "$root/build/ocean.adt" \
	"$root/build/ocean-xnu.payload" --cmdline "$args" >/dev/null
RAMDISK="$root/build/ocean-xnu.payload" "$root/shim/build.sh" "$root/backups/boot_b.img" "$out"
