#!/bin/bash
# Offline test of the dev payload chain on this PC (no phone, no sudo):
# tools/ocean-devpayload.sh builds a payload of shell-script jobs, fsck.hfsplus
# checks it, and ocean-devload-host (tools/oceandev/build.sh) runs against a
# fake root where dev/md0 is the image and "mount" extracts it with
# tools/ocean-devpayload.py. Checks each boot case of docs/dev-payload.md.
#   tools/oceandev/host-test.sh
# SPDX-License-Identifier: MIT
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
"$root/tools/oceandev/build.sh" "$t/bin" >/dev/null
loader=$t/bin/ocean-devload-host
fail=0
check() {        # check NAME OUTPUT PATTERN...
	local name=$1 out=$2; shift 2
	for p in "$@"; do
		if ! grep -qF -- "$p" <<<"$out"; then
			echo "FAIL $name: missing '$p'"; echo "$out" | sed 's/^/    /'; fail=1; return
		fi
	done
	echo "ok   $name"
}

mkdir -p "$t/src"
cat > "$t/src/hello" <<'SH'
#!/bin/sh
echo "hello: args=$* FOO=$FOO dev=${OCEAN_DEV##*/private} path1=${PATH%%:*}"
SH
printf '#!/bin/sh\necho "fail: exiting 3"\nexit 3\n' > "$t/src/fail"
chmod 755 "$t/src/hello" "$t/src/fail"
mkdir -p "$t/src/Fake.bundle" && echo bundle > "$t/src/Fake.bundle/Fake"
"$root/tools/ocean-devpayload.sh" --env FOO=bar --wait "bin/hello a b" --run "bin/hello bg" --sleep 1 \
	--wait bin/fail --wait /no/such/binary "$t/dev.img" "$t/src/hello" "$t/src/fail" "$t/src/Fake.bundle" \
	> "$t/build.log"
check "payload build + fsck" "$(cat "$t/build.log")" "fsck.hfsplus: OK" "/bin/hello" "/Extensions/Fake.bundle/Fake"

fake() {        # fresh fake root; $1 = what dev/md0 is
	rm -rf "$t/root"; mkdir -p "$t/root/dev" "$t/root/private/var"
	case $1 in
	payload) cp "$t/dev.img" "$t/root/dev/md0"; ln -s md0 "$t/root/dev/rmd0" ;;
	junk) head -c 65536 /dev/zero > "$t/root/dev/md0"; ln -s md0 "$t/root/dev/rmd0" ;;
	esac
}
run() { OD_ROOT=$t/root OD_PAYLOAD_TOOL=$root/tools/ocean-devpayload.py OD_BOOTARGS=${1:-} "$loader" 2>&1; }

fake none
check "no RAM disk" "$(run)" "no /dev/md0"
fake junk
check "RAM disk without HFS+" "$(run)" "holds no HFS+ volume"
fake payload
check "oceandev=0" "$(run 'rd=emmcroot0 oceandev=0')" "payload ignored"
[ ! -e "$t/root/private/var/ocean/dev/devpayload.conf" ] || { echo "FAIL oceandev=0 mounted"; fail=1; }
check "oceandev=1" "$(run 'oceandev=1 -v')" "mounted read-only" "payload dev.img" "jobs not run"
out=$(run 'debug=0xc oceandev=2'; sleep 0.3)
check "full run (already mounted)" "$out" "already mounted" \
	"wait bin/hello a b" "hello: args=a b FOO=bar dev=/var/ocean/dev path1=$t/root/private/var/ocean/dev/bin" \
	"bin/hello exited 0" "run bin/hello bg" "hello: args=bg" "sleep 1" \
	"fail: exiting 3" "bin/fail exited 3" "wait /no/such/binary" "spawn failed, error 2" "ocean-devload: done"
fake payload
out=$(run; sleep 0.3)
check "full run from a fresh mount" "$out" "mounted read-only" "hello: args=a b FOO=bar" "done"
cmp -s "$t/src/hello" "$t/root/private/var/ocean/dev/bin/hello" && cmp -s "$t/src/Fake.bundle/Fake" \
	"$t/root/private/var/ocean/dev/Extensions/Fake.bundle/Fake" && echo "ok   payload files byte-identical" \
	|| { echo "FAIL payload contents"; fail=1; }
[ $fail = 0 ] && echo "all host tests passed"
exit $fail
