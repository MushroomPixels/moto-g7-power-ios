#!/bin/bash
# Boot an XNU image on the phone from whatever state it is in (RAM only).
#
#   tools/ocean-boot.sh [IMAGE]       (default: newest build/ocean-xnu-*.img)
#
#   fastboot   -> fastboot boot IMAGE
#   Android    -> adb reboot bootloader, then the above
#   XNU (with patch 2019 and the USB live log) -> "fastboot" to UDP
#                 192.168.7.2:5141: the kernel syncs, stops processes,
#                 unmounts (patch 2106; power cut after oceanrebootwait=15 s
#                 at the latest) and drops PS_HOLD; the phone comes back in
#                 Android (the restart reason does not survive), then the
#                 above. "sync" to the same port only syncs the file systems.
# Anything else (hung, no USB log): hold Power + Volume Down.
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
img=${1:-$(ls -t "$root"/build/ocean-xnu-*.img | head -1)}
[[ -f $img ]] || { echo "no image $img" >&2; exit 1; }

in_fastboot() { fastboot devices 2>/dev/null | grep -q .; }

if ! in_fastboot; then
	if adb get-state 2>/dev/null | grep -q device; then
		echo "== Android: adb reboot bootloader"
		adb reboot bootloader
	elif ping -c 1 -W 1 192.168.7.2 >/dev/null 2>&1; then
		echo "== XNU: asking it to reboot into fastboot"
		echo fastboot | socat -u - UDP-SENDTO:192.168.7.2:5141
	else
		echo "== phone not reachable: hold Power + Volume Down"
	fi
	# An XNU reboot request lands in Android (the PS_HOLD reset clears the
	# IMEM restart reason): from there, adb reboot bootloader.
	for _ in $(seq 180); do
		in_fastboot && break
		if adb get-state 2>/dev/null | grep -q device; then
			echo "== Android: adb reboot bootloader"
			adb reboot bootloader
			sleep 5
		fi
		sleep 1
	done
	in_fastboot || { echo "no fastboot device after 3 min" >&2; exit 1; }
fi
echo "== fastboot boot $(basename "$img")"
fastboot boot "$img"
