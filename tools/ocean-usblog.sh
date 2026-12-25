#!/bin/bash
# Live XNU console from the phone over USB (boot-arg sweetusb=2, patch 2015).
#
#   tools/ocean-usblog.sh [LOGFILE]      (default device-info/logs/live-<time>.txt)
#
# The phone enumerates as a CDC-ECM USB Ethernet adapter (VID 1209, the
# pid.codes test ID) and hands the PC the MAC 02:00:5e:77:ee:01. It is
# 192.168.7.2 and, once asked (a datagram to its port 5141), sends its
# console as UDP datagrams to 192.168.7.1:5140, starting with everything
# still in its 4 MiB log ring. This script waits
# for that interface, gives it 192.168.7.1/24 (sudo ip), and prints and
# saves what arrives. Start it before or after `fastboot boot`; Ctrl-C ends.
# ufw drops the stream unless allowed once:
#   sudo ufw allow in on <interface> to any port 5140 proto udp
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
log=${1:-$root/device-info/logs/live-$(date +%Y%m%d-%H%M%S).txt}
mac=02:00:5e:77:ee:01
command -v socat >/dev/null || { echo "needs socat (pacman -S socat)" >&2; exit 1; }
# Ask for the password once, up front, and keep it fresh while we wait.
sudo -v
( while sleep 50; do sudo -n -v 2>/dev/null || exit; done ) &
keeper=$!
trap 'kill $keeper $fixer 2>/dev/null' EXIT
fixer=

echo "== waiting for the phone's USB Ethernet interface ($mac)"
ifc=
while [[ -z $ifc ]]; do
	for d in /sys/class/net/*; do
		[[ -r $d/address && $(cat "$d/address") == "$mac" ]] && ifc=${d##*/}
	done
	[[ -n $ifc ]] || sleep 1
done
echo "== found $ifc; setting 192.168.7.1/24"
# NetworkManager would try DHCP on it and drop the address: leave it alone
if command -v nmcli >/dev/null; then
	sudo nmcli device set "$ifc" managed no || true
fi
sudo ip addr flush dev "$ifc"
sudo ip addr add 192.168.7.1/24 dev "$ifc"
sudo ip link set "$ifc" up
# If something (NetworkManager) still drops the address, put it back.
( while sleep 2; do
	[[ -e /sys/class/net/$ifc ]] || exit
	ip -4 addr show dev "$ifc" | grep -q 192.168.7.1/ ||
		sudo -n ip addr replace 192.168.7.1/24 dev "$ifc" 2>/dev/null
done ) &
fixer=$!
echo "== logging to $log (Ctrl-C to stop)"
touch "$log"
# The phone (patch 2018) streams only after a request to its UDP port 5141,
# from the start of its log ring: ask every 2 s until data arrives.
( sleep 1; while [[ ! -s $log ]]; do
	echo go | socat -u - UDP-SENDTO:192.168.7.2:5141 2>/dev/null || true
	sleep 2
done ) &
asker=$!
trap 'kill $keeper $fixer $asker 2>/dev/null' EXIT
# -u: UDP; fork-free receive of every datagram into stdout
socat -u UDP-RECV:5140,bind=192.168.7.1,reuseaddr - | tee -a "$log"
