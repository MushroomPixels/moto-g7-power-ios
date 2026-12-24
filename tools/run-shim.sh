#!/bin/bash
# Boot an image with `fastboot boot` (RAM only), wait for Android to come back,
# and save the shim's pstore log.  Usage: tools/run-shim.sh IMG LOG [RUNS]
set -uo pipefail
img=$1 log=$2 runs=${3:-1}
for r in $(seq 1 "$runs"); do
	out=$log; [ "$runs" -gt 1 ] && out=${log%.txt}-$r.txt
	adb reboot bootloader >/dev/null 2>&1
	for i in $(seq 1 60); do fastboot devices | grep -q . && break; sleep 1; done
	fastboot boot "$img" >/dev/null 2>&1 || { echo "run $r: fastboot boot failed"; continue; }
	t0=$(date +%s)
	for i in $(seq 1 400); do adb devices | grep -q 'device$' && break; sleep 1; done
	back=$(( $(date +%s) - t0 ))
	for i in $(seq 1 90); do [ "$(adb shell getprop sys.boot_completed 2>/dev/null | tr -d '\r')" = 1 ] && break; sleep 1; done
	adb root >/dev/null 2>&1; sleep 3; adb wait-for-device
	adb shell cat /sys/fs/pstore/console-ramoops > "$out" 2>&1
	echo "run $r: android back after ${back}s, last stage: $(grep '^>>' "$out" | tail -1), $(grep -E '^SOAK|^DONE' "$out" | tail -1)"
done
