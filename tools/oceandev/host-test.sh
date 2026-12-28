#!/bin/bash
# Offline test of the dev payload chain on this PC (no phone, no sudo):
# tools/ocean-devpayload.sh builds a payload of shell-script jobs, fsck.hfsplus
# checks it, and ocean-devload-host (tools/oceandev/build.sh) runs against a
# fake root where dev/md0 is the image and "mount" extracts it with
# tools/ocean-devpayload.py. Checks each boot case of docs/dev-payload.md, and the
# M9 lines of docs/m9-bringup.md: inject (a fake kern.exec_inject file), kickstart (a
# respawn loop stands in for launchd), leanallow (a fake kern.ocean_lean_allow file), and
# ocean-caenv preloaded into sh.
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
OCEANDEV_LOADER=$loader "$root/tools/ocean-devpayload.sh" --env FOO=bar --wait "bin/hello a b" --run "bin/hello bg" --sleep 1 \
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

# M9 lines (docs/m9-bringup.md): inject, caenv, kickstart. A copy of sleep(1) called odtestbbd
# stands in for backboardd, a respawn loop for launchd's KeepAlive.
printf '\xcf\xfa\xed\xfe fake Mach-O' > "$t/src/fake.dylib"
cp "$(command -v sleep)" "$t/odtestbbd"
OCEANDEV_LOADER=$loader "$root/tools/ocean-devpayload.sh" --caenv "backboardd CA_X=1" --inject "lib/ocean-caenv.dylib odtestbbd" \
	--inject "lib/missing.dylib odtestbbd" --kickstart com.ocean.odtestbbd --kickstart "com.ocean.none odtestnone" \
	"$t/m9.img" "$t/src/fake.dylib:lib/ocean-caenv.dylib" > "$t/m9build.log"
check "M9 payload build" "$(cat "$t/m9build.log")" "fsck.hfsplus: OK" "kickstart com.ocean.odtestbbd" "/lib/ocean-caenv.dylib"
fake none
cp "$t/m9.img" "$t/root/dev/md0"; ln -s md0 "$t/root/dev/rmd0"
mkdir -p "$t/root/private/var/tmp" "$t/root/sysctl"
printf 'existing.dylib someprog' > "$t/root/sysctl/kern.exec_inject"
touch "$t/respawn"
( while [ -e "$t/respawn" ]; do "$t/odtestbbd" 300 || true; done ) 2>/dev/null &
loop=$!
sleep 0.3
oldpid=$(pgrep -x odtestbbd | head -1)
out=$(run)
rm -f "$t/respawn"
pkill -x odtestbbd 2>/dev/null || true; wait "$loop" 2>/dev/null || true
check "M9 inject" "$out" "wait bin/ocean-devload --conf m9.conf" "running /private/var/ocean/dev/m9.conf" "caenv backboardd CA_X=1" \
	"inject: kern.exec_inject = existing.dylib someprog; /private/var/ocean/dev/lib/ocean-caenv.dylib odtestbbd" \
	"lib/missing.dylib is missing or not a Mach-O: not injected"
[ "$(cat "$t/root/sysctl/kern.exec_inject")" = "existing.dylib someprog; /private/var/ocean/dev/lib/ocean-caenv.dylib odtestbbd" ] \
	|| { echo "FAIL kern.exec_inject: $(cat "$t/root/sysctl/kern.exec_inject")"; fail=1; }
check "M9 kickstart" "$out" "kickstart com.ocean.odtestbbd: odtestbbd pid $oldpid: SIGTERM" \
	"odtestbbd restarted as pid" "kickstart com.ocean.none: odtestnone not running" "done"
grep -qx "boot=0 pid=$oldpid" "$t/root/private/var/tmp/oceanmetal-kick-odtestbbd.txt" && echo "ok   kick marker for the guard" \
	|| { echo "FAIL kick marker: $(cat "$t/root/private/var/tmp/oceanmetal-kick-odtestbbd.txt" 2>&1)"; fail=1; }

# watch: a program that restarts every 0.3 s (a crash loop) loses the payload's library
cp "$(command -v sleep)" "$t/odtestwat"
OCEANDEV_LOADER=$loader "$root/tools/ocean-devpayload.sh" --inject "lib/ocean-caenv.dylib odtestwat" --watch "odtestwat 30 3" \
	"$t/w9.img" "$t/src/fake.dylib:lib/ocean-caenv.dylib" > "$t/w9build.log"
fake none
cp "$t/w9.img" "$t/root/dev/md0"; ln -s md0 "$t/root/dev/rmd0"
mkdir -p "$t/root/private/var/tmp" "$t/root/sysctl"
printf 'existing.dylib someprog' > "$t/root/sysctl/kern.exec_inject"
touch "$t/respawn"
( while [ -e "$t/respawn" ]; do "$t/odtestwat" 0.3 || true; done ) 2>/dev/null &
loop=$!
out=$(run; for _ in $(seq 20); do
	[ "$(cat "$t/root/sysctl/kern.exec_inject")" = "existing.dylib someprog" ] && break; sleep 0.5; done)
rm -f "$t/respawn"
wait "$loop" 2>/dev/null || true
check "M9 watch" "$out" "watch: odtestwat for 30 s, 3 restarts" "(restart 3 at" \
	"payload libraries removed, kern.exec_inject = \"existing.dylib someprog\""

# waitgpu: dev/oceangpu (a plain file here: '1' = OGPU_INFO ready) ready at once, not ready, absent
OCEANDEV_LOADER=$loader "$root/tools/ocean-devpayload.sh" --waitgpu 1 "$t/g9.img" "$t/src/hello" > "$t/g9build.log"
check "waitgpu payload build" "$(cat "$t/g9build.log")" "fsck.hfsplus: OK"
for st in ready notready absent; do
	fake none
	cp "$t/g9.img" "$t/root/dev/md0"; ln -s md0 "$t/root/dev/rmd0"
	case $st in ready) echo 1 > "$t/root/dev/oceangpu" ;; notready) echo 0 > "$t/root/dev/oceangpu" ;; esac
	out=$(run)
	if [ $st = ready ]; then
		check "waitgpu ($st)" "$out" "waitgpu: up to 1 s for /dev/oceangpu" "/dev/oceangpu ready after 0 s" "done"
	else
		check "waitgpu ($st)" "$out" "/dev/oceangpu not ready after 1 s: going on" "done"
	fi
done

# mgcache (docs/mobilegestalt.md): the default first m9.conf line; MobileGestalt's cache is moved
# aside only when boot-arg oceanmg= differs from the stamp, never deleted, at most 10 copies kept
mgc=private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist
OCEANDEV_LOADER=$loader "$root/tools/ocean-devpayload.sh" "$t/mg.img" "$t/src/hello" > "$t/mgbuild.log"
check "mgcache payload build" "$(cat "$t/mgbuild.log")" "fsck.hfsplus: OK" "wait bin/ocean-devload --conf m9.conf" "  mgcache"
OCEANDEV_LOADER=$loader "$root/tools/ocean-devpayload.sh" --no-mgcache "$t/nomg.img" "$t/src/hello" > "$t/nomgbuild.log"
grep -q mgcache "$t/nomgbuild.log" && { echo "FAIL --no-mgcache still has the line"; fail=1; } || echo "ok   --no-mgcache"
mgroot() {        # fresh fake root with the mg payload and a cache file holding $1
	fake none
	cp "$t/mg.img" "$t/root/dev/md0"; ln -s md0 "$t/root/dev/rmd0"
	mkdir -p "$t/root/$(dirname "$mgc")"
	[ -z "$1" ] || echo "$1" > "$t/root/$mgc"
}
mgroot cache-A
check "mgcache: no oceanmg= boot-arg" "$(run)" "mgcache: no oceanmg= boot-arg" "done"
[ "$(cat "$t/root/$mgc")" = cache-A ] && [ ! -e "$t/root/private/var/ocean/mg-adt-stamp" ] && echo "ok   mgcache: nothing touched" \
	|| { echo "FAIL mgcache touched the root without oceanmg="; fail=1; }
check "mgcache: bad value" "$(run 'oceanmg=../x')" "mgcache: bad oceanmg= value"
check "mgcache: first boot (no stamp)" "$(run 'oceanmg=00112233aabbccdd')" "mgcache: ADT hash (no stamp) -> 00112233aabbccdd" \
	"MobileGestalt cache moved aside to /private/var/ocean/orig/com.apple.MobileGestalt.plist.0" \
	"wrote /private/var/ocean/mg-adt-stamp = 00112233aabbccdd"
[ ! -e "$t/root/$mgc" ] && [ "$(cat "$t/root/private/var/ocean/orig/com.apple.MobileGestalt.plist.0")" = cache-A ] \
	&& [ "$(cat "$t/root/private/var/ocean/mg-adt-stamp")" = 00112233aabbccdd ] && echo "ok   mgcache: moved, stamp written" \
	|| { echo "FAIL mgcache move/stamp"; fail=1; }
echo cache-B > "$t/root/$mgc"        # iOS rebuilt it
check "mgcache: same hash" "$(run 'debug=0xc oceanmg=00112233aabbccdd -v')" "ADT hash 00112233aabbccdd unchanged, MobileGestalt cache kept"
[ "$(cat "$t/root/$mgc")" = cache-B ] && echo "ok   mgcache: cache kept" || { echo "FAIL mgcache moved an up-to-date cache"; fail=1; }
check "mgcache: ADT changed" "$(run 'oceanmg=99887766')" "ADT hash 00112233aabbccdd -> 99887766" "moved aside to /private/var/ocean/orig/com.apple.MobileGestalt.plist.1"
check "mgcache: changed, no cache" "$(run 'oceanmg=55554444')" "no MobileGestalt cache (iOS builds it" "mg-adt-stamp = 55554444"
for n in 2 3 4 5 6 7 8 9; do echo old > "$t/root/private/var/ocean/orig/com.apple.MobileGestalt.plist.$n"; done
echo cache-C > "$t/root/$mgc"
check "mgcache: 10 copies kept" "$(run 'oceanmg=12121212')" "already holds 10 saved caches (.0-.9): cache NOT moved, stamp kept"
[ "$(cat "$t/root/$mgc")" = cache-C ] && [ "$(cat "$t/root/private/var/ocean/mg-adt-stamp")" = 55554444 ] \
	&& echo "ok   mgcache: cap leaves cache and stamp" || { echo "FAIL mgcache cap"; fail=1; }

# leanallow (ocean 2104): names go into kern.ocean_lean_allow (a file here), merged, no duplicates;
# a kernel without the sysctl (no file) is reported, not written
OCEANDEV_LOADER=$loader "$root/tools/ocean-devpayload.sh" --waitgpu 1 --leanallow ospredictiond,sleepd \
	--leanallow sleepd,homed "$t/la.img" "$t/src/hello" > "$t/labuild.log"
check "leanallow payload build" "$(cat "$t/labuild.log")" "fsck.hfsplus: OK" "  leanallow ospredictiond,sleepd,homed"
grep -A1 '^  mgcache$' "$t/labuild.log" | grep -q '^  leanallow ' && echo "ok   leanallow right after mgcache" \
	|| { echo "FAIL leanallow is not the line after mgcache"; fail=1; }
if "$root/tools/ocean-devpayload.sh" --leanallow 'bad name' "$t/bad.img" "$t/src/hello" >/dev/null 2>&1; then
	echo "FAIL --leanallow took a bad list"; fail=1
else
	echo "ok   --leanallow refuses a bad list"
fi
if "$root/tools/ocean-devpayload.sh" --leanallow "$(printf 'name%03d,' $(seq 1 80))x" "$t/bad.img" "$t/src/hello" >/dev/null 2>&1; then
	echo "FAIL --leanallow took a list longer than kern.ocean_lean_allow"; fail=1
else
	echo "ok   --leanallow refuses a list over 510 characters"
fi
OCEANDEV_LOADER=$loader "$root/tools/ocean-devpayload.sh" --leanallow notlean,peopled "$t/la2.img" "$t/src/hello" > "$t/la2build.log" 2>&1
check "leanallow notes" "$(cat "$t/la2build.log")" "peopled: started at load before the loader runs" "fsck.hfsplus: OK"
# (the lean-list note needs the patched kernel source, refs/ is not in git)
[ ! -f "$root/refs/xnu-8796/bsd/kern/kern_exec.c" ] || check "leanallow note: not in the lean list" "$(cat "$t/la2build.log")" "notlean: not in the kernel's lean list"
fake none
cp "$t/la.img" "$t/root/dev/md0"; ln -s md0 "$t/root/dev/rmd0"
check "leanallow without the sysctl" "$(run)" "leanallow: no sysctl kern.ocean_lean_allow (kernel before ocean 2104): not set" "done"
[ ! -e "$t/root/sysctl/kern.ocean_lean_allow" ] && echo "ok   leanallow wrote nothing" || { echo "FAIL leanallow created the sysctl"; fail=1; }
mkdir -p "$t/root/sysctl"
printf 'biomed' > "$t/root/sysctl/kern.ocean_lean_allow"
check "leanallow" "$(run)" "leanallow: kern.ocean_lean_allow = biomed,ospredictiond,sleepd,homed" "done"
[ "$(cat "$t/root/sysctl/kern.ocean_lean_allow")" = biomed,ospredictiond,sleepd,homed ] && echo "ok   kern.ocean_lean_allow written" \
	|| { echo "FAIL kern.ocean_lean_allow: $(cat "$t/root/sysctl/kern.ocean_lean_allow")"; fail=1; }
check "leanallow again" "$(run)" "leanallow: nothing new, kern.ocean_lean_allow = biomed,ospredictiond,sleepd,homed"

# ocean-caenv (host build, preloaded into sh): only its own program's and "*" lines
printf 'caenv sh CA_A=1\ncaenv backboardd CA_B=1\ncaenv * OM=2\n  # caenv sh CA_C=1\ncaenv sh bad\n' > "$t/caenv.conf"
out=$(OCEAN_CAENV_CONF=$t/caenv.conf LD_PRELOAD=$t/bin/ocean-caenv-host.so sh -c 'echo "got CA_A=$CA_A CA_B=${CA_B-unset} OM=$OM CA_C=${CA_C-unset}"' 2>&1)
check "caenv library" "$out" "got CA_A=1 CA_B=unset OM=2 CA_C=unset" "sh]: CA_A=1 OM=2"
out=$(OCEAN_CAENV_CONF=$t/none.conf LD_PRELOAD=$t/bin/ocean-caenv-host.so sh -c 'echo ran' 2>&1)
check "caenv library without a conf" "$out" "cannot read" "ran"
[ $fail = 0 ] && echo "all host tests passed"
exit $fail
