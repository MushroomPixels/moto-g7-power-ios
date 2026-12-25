#!/bin/bash
# Live XNU console from the phone over USB, one log file per boot.
#
#   tools/ocean-usblog.sh [LOGDIR]      (default device-info/logs, git-ignored)
#
# Start it once and leave it running: each time the phone boots XNU with
# sweetusb=2 it enumerates as a CDC-ECM USB Ethernet adapter (VID 1209, the
# pid.codes test ID) and hands the PC the MAC 02:00:5e:77:ee:01. This script
# gives that interface 192.168.7.1/24, asks the phone (192.168.7.2, patch
# 2018: any datagram to its UDP port 5141) to stream, and prints and saves
# the console it sends to UDP 5140 into LOGDIR/live-<time>.txt. When the
# phone reboots it waits for the next boot. Ctrl-C ends.
#
# ufw drops the stream unless allowed once:
#   sudo ufw allow in on <interface> to any port 5140 proto udp
set -uo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
logdir=${1:-$root/device-info/logs}
mac=02:00:5e:77:ee:01
command -v socat >/dev/null || { echo "needs socat (pacman -S socat)" >&2; exit 1; }
mkdir -p "$logdir"

# Ask for the password once, up front, and keep it fresh.
sudo -v || exit 1
( while sleep 50; do sudo -n -v 2>/dev/null || exit; done ) &
keeper=$!
pids=()
cleanup() { kill "$keeper" "${pids[@]}" 2>/dev/null; }
trap 'cleanup; exit 0' INT TERM
trap cleanup EXIT

find_ifc() {
	local d
	for d in /sys/class/net/*; do
		[[ -r $d/address && $(cat "$d/address") == "$mac" ]] && { echo "${d##*/}"; return; }
	done
}

while :; do
	echo "== waiting for the phone's USB Ethernet interface ($mac)"
	ifc=
	while [[ -z $ifc ]]; do ifc=$(find_ifc); [[ -n $ifc ]] || sleep 1; done
	log=$logdir/live-$(date +%Y%m%d-%H%M%S).txt
	echo "== found $ifc; setting 192.168.7.1/24; logging to $log"
	# NetworkManager would try DHCP on it and drop the address: leave it alone
	command -v nmcli >/dev/null && sudo -n nmcli device set "$ifc" managed no 2>/dev/null
	sudo -n ip addr flush dev "$ifc"
	sudo -n ip addr add 192.168.7.1/24 dev "$ifc"
	sudo -n ip link set "$ifc" up
	: > "$log"
	socat -u UDP-RECV:5140,bind=192.168.7.1,reuseaddr - >> "$log" &
	pids=($!)
	tail -n +1 -f "$log" &
	pids+=($!)
	# keep the address; ask the phone to stream until data arrives
	ticks=0
	while [[ -e /sys/class/net/$ifc ]]; do
		ip -4 addr show dev "$ifc" 2>/dev/null | grep -q 192.168.7.1/ ||
			sudo -n ip addr replace 192.168.7.1/24 dev "$ifc" 2>/dev/null
		if [[ ! -s $log ]] && (( ticks % 2 == 0 )); then
			echo go | socat -u - UDP-SENDTO:192.168.7.2:5141 2>/dev/null
		fi
		ticks=$((ticks + 1))
		sleep 1
	done
	kill "${pids[@]}" 2>/dev/null
	pids=()
	echo
	echo "== phone gone ($(wc -c < "$log") bytes in $log)"
done
