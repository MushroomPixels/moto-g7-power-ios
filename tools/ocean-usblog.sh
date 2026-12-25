#!/bin/bash
# Live XNU console from the phone over USB (boot-arg sweetusb=2, patch 2015).
#
#   tools/ocean-usblog.sh [LOGFILE]      (default device-info/logs/live-<time>.txt)
#
# The phone enumerates as a CDC-ECM USB Ethernet adapter (VID 1209, the
# pid.codes test ID) and hands the PC the MAC 02:00:5e:77:ee:01. It is
# 192.168.7.2 and sends its console as UDP datagrams to 192.168.7.1:5140,
# starting with everything still in its 4 MiB log ring. This script waits
# for that interface, gives it 192.168.7.1/24 (sudo ip), and prints and
# saves what arrives. Start it before or after `fastboot boot`; Ctrl-C ends.
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
log=${1:-$root/device-info/logs/live-$(date +%Y%m%d-%H%M%S).txt}
mac=02:00:5e:77:ee:01
command -v socat >/dev/null || { echo "needs socat (pacman -S socat)" >&2; exit 1; }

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
echo "== logging to $log (Ctrl-C to stop)"
# -u: UDP; fork-free receive of every datagram into stdout
socat -u UDP-RECV:5140,bind=192.168.7.1,reuseaddr - | tee -a "$log"
