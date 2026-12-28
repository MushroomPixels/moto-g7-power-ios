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

# wallpaper 7400 (docs/wallpaper-statusbar.md section 8): --wallpaper-png puts PNG layers and the edited
# main.caml files into the bundle's .ca directories through ocean-putfile, nothing else (fake files only)
wb=Library/Wallpaper/Collections/iOS_16~iphone.wallpaperCollection/Wallpapers/7400.WWDC_2022-375w-812h@3x~iphone.wallpaper
w393=Library/Wallpaper/Collections/iOS_16~iphone.wallpaperCollection/Wallpapers/7400.WWDC_2022-393w-852h@3x~iphone.wallpaper
bg=7400.WWDC_2022_Background-375w-812h@3x~iphone.ca
fl=7400.WWDC_2022_Floating-375w-812h@3x~iphone.ca
fg=7400.WWDC_2022_Foreground-375w-812h@3x~iphone.ca        # present with its main.caml, no files in the list
pf=$t/bin/ocean-putfile-host
ds="private/var/mobile/Library/Application Support/PRBPosterExtensionDataStore"
cfg=configurations/9156B490-7A02-4791-8DAF-44C121D448D4
dsc=descriptors/BB37A971-930C-4142-BE5D-52BFE01A768D
lnk=configurations/11111111-2222-3333-4444-555555555555
pc="/$ds/59/Extensions/com.apple.WallpaperKit.CollectionsPoster"
cfgw="$pc/$cfg/versions/1/contents/7400.WWDC_2022-375w-812h@3x~iphone.wallpaper"
dscw="$pc/$dsc/versions/11/contents/7400.WWDC_2022-375w-812h@3x~iphone.wallpaper"
mkdir -p "$t/hostdev" && cp "$pf" "$t/hostdev/ocean-putfile"        # the payload's putfile, host build
wproot() {        # fake root: the bundle with fake HEIC layers and main.caml files (mode 640), the payload
	fake none
	cp "$t/wp.img" "$t/root/dev/md0"; ln -s md0 "$t/root/dev/rmd0"
	for ca in $bg $fl; do mkdir -p "$t/root/$wb/$ca/assets"; done
	printf '<caml><contents src="assets/Head%%20Mask.HEIC"/></caml>\n' > "$t/root/$wb/$bg/main.caml"
	printf '<caml><contents src="assets/Arm.HEIC"/></caml>\n' > "$t/root/$wb/$fl/main.caml"
	printf 'heic' > "$t/root/$wb/$bg/assets/Head Mask.HEIC"
	printf 'heic' > "$t/root/$wb/$fl/assets/Arm.HEIC"
	chmod 640 "$t/root/$wb/$bg/main.caml" "$t/root/$wb/$fl/main.caml"
	mkdir -p "$t/root/$wb/$fg/assets"; printf '<caml/>\n' > "$t/root/$wb/$fg/main.caml"
	mkdir -p "$t/root/$w393/7400.WWDC_2022_Floating-393w-852h@3x~iphone.ca/assets"
	printf 'x' > "$t/root/$w393/7400.WWDC_2022_Floating-393w-852h@3x~iphone.ca/main.caml"
	cp -R "$t/wsrc" "$t/root/wsrc"        # sources for direct calls ($OD_ROOT prefixes their paths too)
	# PosterBoard's data store: two copies of the bundle (mode 644) and decoys that must stay as they are
	local cp=$t/root/$ds/59/Extensions/com.apple.WallpaperKit.CollectionsPoster
	for c in "$cp/$cfg/versions/1/contents" "$cp/$dsc/versions/11/contents" "$cp/$cfg/versions/x1/contents" \
		"$cp/not-a-uuid/versions/1/contents" "$t/root/$ds/59/Extensions/com.apple.EmojiPoster.EmojiPosterExtension/$cfg/versions/1/contents" \
		"$t/root/$ds/x59/Extensions/com.apple.WallpaperKit.CollectionsPoster/$cfg/versions/1/contents" "$t/elsewhere/versions/2/contents"; do
		for ca in $bg $fl; do mkdir -p "$c/7400.WWDC_2022-375w-812h@3x~iphone.wallpaper/$ca/assets"; done
		cp "$t/root/$wb/$bg/main.caml" "$c/7400.WWDC_2022-375w-812h@3x~iphone.wallpaper/$bg/main.caml"
		cp "$t/root/$wb/$fl/main.caml" "$c/7400.WWDC_2022-375w-812h@3x~iphone.wallpaper/$fl/main.caml"
		printf 'heic' > "$c/7400.WWDC_2022-375w-812h@3x~iphone.wallpaper/$bg/assets/Head Mask.HEIC"
		printf 'heic' > "$c/7400.WWDC_2022-375w-812h@3x~iphone.wallpaper/$fl/assets/Arm.HEIC"
		chmod 644 "$c/7400.WWDC_2022-375w-812h@3x~iphone.wallpaper/$bg/main.caml" "$c/7400.WWDC_2022-375w-812h@3x~iphone.wallpaper/$fl/main.caml"
		mkdir -p "$c/7400.WWDC_2022-375w-812h@3x~iphone.wallpaper/$fg"; printf '<caml/>\n' > "$c/7400.WWDC_2022-375w-812h@3x~iphone.wallpaper/$fg/main.caml"
	done
	# boot 138: older versions of a descriptor that are not complete bundles (skipped with the reason, no error)
	local v10=$cp/$dsc/versions/10/contents/7400.WWDC_2022-375w-812h@3x~iphone.wallpaper
	mkdir -p "$v10/$bg/assets" "$v10/$fl/assets" "$v10/$fg"
	printf 'heic' > "$v10/$bg/assets/Head Mask.HEIC"
	local v12=$cp/$dsc/versions/12/contents/7400.WWDC_2022-375w-812h@3x~iphone.wallpaper
	mkdir -p "$v12/$bg/assets" "$v12/$fl" "$v12/$fg"
	ln -s "../../../../11/contents/7400.WWDC_2022-375w-812h@3x~iphone.wallpaper/$bg/main.caml" "$v12/$bg/main.caml"
	mkdir -p "$cp/$dsc/versions/11/contents/7400.WWDC_2022-393w-852h@3x~iphone.wallpaper/$fl"
	printf 'x' > "$cp/$dsc/versions/11/contents/7400.WWDC_2022-393w-852h@3x~iphone.wallpaper/$fl/main.caml"
	mkdir -p "$cp/$lnk"; ln -s "$t/elsewhere/versions" "$cp/$lnk/versions"        # a symlinked component: skipped
}
mkdir -p "$t/wsrc/$bg/assets" "$t/wsrc/$fl/assets"
printf '\x89PNG\r\n\x1a\nhead mask' > "$t/wsrc/$bg/assets/Head Mask.png"
printf '\x89PNG\r\n\x1a\narm' > "$t/wsrc/$fl/assets/Arm.png"
printf '<caml><contents src="assets/Head%%20Mask.png"/></caml>\n' > "$t/wsrc/$bg/main.caml"
printf '<caml><contents src="assets/Arm.png"/></caml>\n' > "$t/wsrc/$fl/main.caml"
OCEANDEV_DIR=$t/hostdev OCEANDEV_LOADER=$loader "$root/tools/ocean-devpayload.sh" --wallpaper-png "$t/wsrc" --waitgpu 1 \
	"$t/wp.img" > "$t/wpbuild.log" 2>&1
check "wallpaper payload build" "$(cat "$t/wpbuild.log")" "fsck.hfsplus: OK" "wallpaper 7400: 4 files" \
	"wait bin/ocean-putfile --wallpaper-list /private/var/ocean/dev/wallpaper/files.txt" "/wallpaper/$bg/assets/Head Mask.png"
grep -A1 '^  mgcache$' "$t/wpbuild.log" | grep -q 'ocean-putfile --wallpaper-list' && echo "ok   wallpaper line before waitgpu" \
	|| { echo "FAIL wallpaper line is not right after mgcache"; fail=1; }
mkdir -p "$t/wbad/7400.WWDC_2022_Floating-393w-852h@3x~iphone.ca" "$t/wbad2/$fl/assets" "$t/wbad3/$fl"
cp "$t/wsrc/$fl/main.caml" "$t/wbad/7400.WWDC_2022_Floating-393w-852h@3x~iphone.ca/"
printf '\x89PNG\r\n\x1a\n' > "$t/wbad2/$fl/assets/x.HEIC"
printf '<caml><contents src="assets/Arm.HEIC"/></caml>\n' > "$t/wbad3/$fl/main.caml"
for b in wbad wbad2 wbad3; do
	if OCEANDEV_DIR=$t/hostdev OCEANDEV_LOADER=$loader "$root/tools/ocean-devpayload.sh" --wallpaper-png "$t/$b" "$t/bad.img" >/dev/null 2>&1; then
		echo "FAIL --wallpaper-png took $b"; fail=1
	else
		echo "ok   --wallpaper-png refuses $b"
	fi
done
wproot
out=$(run)
check "wallpaper install" "$out" "wallpaper: saved the original to /private/var/ocean/orig/$bg.main.caml" \
	"wallpaper: wrote /$wb/$bg/assets/Head Mask.png" "wallpaper: wrote /$wb/$fl/main.caml" \
	"wallpaper: done: /private/var/ocean/dev/wallpaper/files.txt" "bin/ocean-putfile exited 0"
grep "wallpaper: wrote" <<<"$out" | grep -A1 "Arm.png" | grep -q "$fl/main.caml" && echo "ok   PNG written before its main.caml" \
	|| { echo "FAIL write order"; fail=1; }
cmp -s "$t/wsrc/$bg/assets/Head Mask.png" "$t/root/$wb/$bg/assets/Head Mask.png" && cmp -s "$t/wsrc/$fl/main.caml" "$t/root/$wb/$fl/main.caml" \
	&& [ "$(cat "$t/root/private/var/ocean/orig/$fl.main.caml")" = '<caml><contents src="assets/Arm.HEIC"/></caml>' ] \
	&& [ "$(cat "$t/root/$wb/$fl/assets/Arm.HEIC")" = heic ] && echo "ok   wallpaper files, original saved, HEIC kept" \
	|| { echo "FAIL wallpaper files"; fail=1; }
[ "$(stat -c %a "$t/root/$wb/$fl/assets/Arm.png")" = 640 ] && [ "$(stat -c %a "$t/root/$wb/$bg/main.caml")" = 640 ] \
	&& echo "ok   wallpaper mode taken from main.caml" || { echo "FAIL wallpaper mode $(stat -c %a "$t/root/$wb/$fl/assets/Arm.png")"; fail=1; }
find "$t/root" -name '*.ocean-new' | grep -q . && { echo "FAIL temporary file left"; fail=1; } || echo "ok   no temporary files left"
# the data-store copies (section 8.6): same files, own originals, the decoys untouched
check "wallpaper poster copies" "$out" "wallpaper: poster data store copy: $cfgw" "wallpaper: poster data store copy: $dscw" \
	"wallpaper: wrote $cfgw/$bg/assets/Head Mask.png" "wallpaper: wrote $dscw/$fl/main.caml" \
	"wallpaper: saved the original to /private/var/ocean/orig/poster.59.$(tr / . <<<"$cfg").1.$bg.main.caml" \
	"wallpaper: saved the original to /private/var/ocean/orig/poster.59.$(tr / . <<<"$dsc").11.$fl.main.caml" \
	"wallpaper: committed to disk (F_FULLFSYNC, sync)"
check "wallpaper incomplete copies skipped" "$out" \
	"poster data store copy skipped, incomplete ($bg/main.caml is missing): $pc/$dsc/versions/10/contents/" \
	"poster data store copy skipped, incomplete ($bg/main.caml is a symlink): $pc/$dsc/versions/12/contents/" \
	"bin/ocean-putfile exited 0"
[ "$(grep -c 'poster data store copy:' <<<"$out")" = 2 ] && echo "ok   exactly two poster copies" || { echo "FAIL poster copies: $(grep 'poster data store copy' <<<"$out")"; fail=1; }
grep -n "wallpaper: wrote\|poster data store copy" <<<"$out" | head -1 | grep -q "/$wb/" && echo "ok   /Library bundle first" || { echo "FAIL order"; fail=1; }
cmp -s "$t/wsrc/$fl/main.caml" "$t/root$cfgw/$fl/main.caml" && cmp -s "$t/wsrc/$bg/assets/Head Mask.png" "$t/root$dscw/$bg/assets/Head Mask.png" \
	&& [ "$(stat -c %a "$t/root$dscw/$fl/assets/Arm.png")" = 644 ] && [ "$(cat "$t/root$cfgw/$fl/assets/Arm.HEIC")" = heic ] \
	&& grep -q HEIC "$t/root/private/var/ocean/orig/poster.59.$(tr / . <<<"$dsc").11.$fl.main.caml" \
	&& echo "ok   poster copies written, mode from their main.caml, HEIC kept" || { echo "FAIL poster copy files"; fail=1; }
nd=$(find "$t/root/$ds" "$t/elsewhere" -name '*.png' | grep -v -F -e "$t/root$cfgw/" -e "$t/root$dscw/" | wc -l || true)
[ "$nd" = 0 ] && [ ! -e "$t/root$pc/$dsc/versions/10/contents/7400.WWDC_2022-375w-812h@3x~iphone.wallpaper/$fl/main.caml" ] && grep -q HEIC "$t/elsewhere/versions/2/contents/7400.WWDC_2022-375w-812h@3x~iphone.wallpaper/$fl/main.caml" \
	&& [ "$(cat "$t/root$pc/$dsc/versions/11/contents/7400.WWDC_2022-393w-852h@3x~iphone.wallpaper/$fl/main.caml")" = x ] \
	&& echo "ok   decoys untouched (other provider, bad names, symlink, other variant)" || { echo "FAIL a decoy was written ($nd PNGs)"; fail=1; }
out=$(run)
check "wallpaper install again" "$out" "wallpaper: unchanged /$wb/$fl/main.caml" "wallpaper: unchanged /$wb/$bg/assets/Head Mask.png" \
	"wallpaper: unchanged $cfgw/$fl/main.caml" "wallpaper: unchanged $dscw/$bg/assets/Head Mask.png"
grep -q "committed to disk" <<<"$out" && { echo "FAIL commit with nothing written"; fail=1; } || echo "ok   no commit when nothing changed"
grep -q "saved the original" <<<"$out" && { echo "FAIL original saved twice"; fail=1; } || echo "ok   original saved once"
# boot 138: a directory where nothing can be created -> the errno is shown, main.caml is not replaced
if [ "$(id -u)" != 0 ]; then
	cp "$t/root/wsrc/$fl/assets/Arm.png" "$t/root/arm.keep"
	printf '\x89PNG\r\n\x1a\narm2' > "$t/root/wsrc/$fl/assets/Arm.png"
	printf '%s\n' "$fl/assets/Arm.png" > "$t/root/wsrc/files-arm.txt"
	chmod 555 "$t/root$cfgw/$fl/assets"
	rc=0; out=$(OD_ROOT=$t/root "$pf" --wallpaper-list /wsrc/files-arm.txt 2>&1) || rc=$?
	chmod 755 "$t/root$cfgw/$fl/assets"
	check "wallpaper: create fails, errno shown" "$out" "cannot create $cfgw/$fl/assets/Arm.png.ocean-new (errno 13)" "blocks free, block size" "mounted read-write" \
		"wallpaper: wrote $dscw/$fl/assets/Arm.png" "done, with errors"
	[ $rc = 1 ] && [ "$(cat "$t/root$cfgw/$fl/assets/Arm.png")" != "$(cat "$t/root/wsrc/$fl/assets/Arm.png")" ] \
		&& echo "ok   failed file left as it was, exit 1" || { echo "FAIL create failure (exit $rc)"; fail=1; }
	mv "$t/root/arm.keep" "$t/root/wsrc/$fl/assets/Arm.png"
	OD_ROOT=$t/root "$pf" --wallpaper-list /wsrc/files-arm.txt >/dev/null 2>&1 || { echo "FAIL Arm.png put back"; fail=1; }
fi
# main.caml already the PNG version and its original lost (boots 136/137): proceeds, saves nothing
mv "$t/root/private/var/ocean/orig/$fl.main.caml" "$t/root/orig-fl.keep"
printf '<caml><contents src="assets/Arm.png"/><!-- ours, older --></caml>\n' > "$t/root/$wb/$fl/main.caml"
out=$(OD_ROOT=$t/root "$pf" --wallpaper "/wsrc/$fl/main.caml" "/$wb/$fl/main.caml" 2>&1)
check "wallpaper: main.caml already ours, no backup" "$out" "main.caml already names PNG files, no original to save: /$wb/$fl/main.caml" \
	"wallpaper: wrote /$wb/$fl/main.caml"
[ ! -e "$t/root/private/var/ocean/orig/$fl.main.caml" ] && echo "ok   no PNG version saved as the original" || { echo "FAIL PNG version saved as original"; fail=1; }
# a saved "original" that names PNG files: warned about, and never restored
cp "$t/root/$wb/$fl/main.caml" "$t/root/private/var/ocean/orig/$fl.main.caml"
printf '<caml><contents src="assets/Arm.png"/><!-- ours, v3 --></caml>\n' > "$t/root/wsrc/$fl/main.caml"
check "wallpaper: PNG original warned" "$(OD_ROOT=$t/root "$pf" --wallpaper "/wsrc/$fl/main.caml" "/$wb/$fl/main.caml" 2>&1)" \
	"WARNING: the saved original names PNG files (not Apple's), kept as it is" "wallpaper: wrote /$wb/$fl/main.caml"
check "wallpaper: PNG original not restored" "$(OD_ROOT=$t/root "$pf" --wallpaper-restore 2>&1 || true)" \
	"restore: refused, the saved file names PNG files (not Apple's): /private/var/ocean/orig/$fl.main.caml"
mv "$t/root/orig-fl.keep" "$t/root/private/var/ocean/orig/$fl.main.caml"
# a newer main.caml: the saved original stays the first one
printf '<caml><contents src="assets/Arm.png"/><!-- v2 --></caml>\n' > "$t/root/wsrc/$fl/main.caml"
check "wallpaper: newer main.caml" "$(OD_ROOT=$t/root "$pf" --wallpaper "/wsrc/$fl/main.caml" "/$wb/$fl/main.caml" 2>&1)" \
	"original kept from an earlier run" "wallpaper: wrote /$wb/$fl/main.caml"
grep -q HEIC "$t/root/private/var/ocean/orig/$fl.main.caml" && echo "ok   first original kept" || { echo "FAIL original overwritten"; fail=1; }
# the path restriction: every one refused (exit 2), nothing written
echo x > "$t/root/x.png"
nbad=0 ntried=0
for d in "/private/var/mobile/Library/Preferences/x.png" "/$wb/x.png" "/$wb/Wallpaper.plist" "/$wb/$fl/x.png" \
	"/$wb/$fl/assets/x.png" "/$wb/$fl/assets/Arm.HEIC" "/$wb/$fl/assets/../main.caml" "/$wb/$fl/assets/sub/Arm.png" \
	"/$wb/$fl/assets/.Arm.png" "/$wb/$fl/index.xml" "/$wb/$fl/../$bg/main.caml" "/$wb/7400.WWDC_2022_Other-375w-812h@3x~iphone.ca/main.caml" \
	"/$wb/../7400.WWDC_2022-393w-852h@3x~iphone.wallpaper/7400.WWDC_2022_Floating-393w-852h@3x~iphone.ca/main.caml" \
	"/$w393/7400.WWDC_2022_Floating-393w-852h@3x~iphone.ca/main.caml" "/$wb/$fl/assets/Arm.png/" "/$wb/$fl" \
	"$wb/$fl/main.caml" "//$wb/$fl/main.caml" "/$wb/$fl//main.caml" "/$wb/$fl/main.caml.png" "/$wb/$fl/assets/A$(printf '\t')rm.png"; do
	ntried=$((ntried + 1))
	rc=0; OD_ROOT=$t/root "$pf" --wallpaper /x.png "$d" 2>/dev/null || rc=$?
	if [ $rc != 2 ]; then echo "FAIL --wallpaper took $d (exit $rc)"; fail=1; nbad=$((nbad + 1)); fi
done
[ $nbad = 0 ] && echo "ok   --wallpaper refuses $ntried destinations outside 7400's .ca files"
[ "$(cat "$t/root/$w393/7400.WWDC_2022_Floating-393w-852h@3x~iphone.ca/main.caml")" = x ] && ! find "$t/root/Library" "$t/root/private" -name x.png | grep -q . \
	&& echo "ok   nothing written by the refused ones" || { echo "FAIL a refused file was written"; fail=1; }
printf '%s\n' "$fl/assets/Arm.png" "../$fl/main.caml" > "$t/root/wsrc/bad-list.txt"
out=$(OD_ROOT=$t/root "$pf" --wallpaper-list /wsrc/bad-list.txt 2>&1) && { echo "FAIL list with a bad line passed"; fail=1; }
check "wallpaper list with a bad line" "$out" "wallpaper: unchanged /$wb/$fl/assets/Arm.png" \
	"refused (not in one of 7400's three .ca directories): ../$fl/main.caml" "done, with errors"
rm -rf "${t:?}/root/$wb/$bg"
check "wallpaper missing on the root" "$(OD_ROOT=$t/root "$pf" --wallpaper "/wsrc/$bg/main.caml" "/$wb/$bg/main.caml" 2>&1)" \
	"refused, no such wallpaper on this root"
[ ! -e "$t/root/$wb/$bg" ] && echo "ok   no directory made" || { echo "FAIL a directory was made"; fail=1; }
# undo
check "wallpaper restore" "$(OD_ROOT=$t/root "$pf" --wallpaper-restore 2>&1)" "wallpaper: restored the original /$wb/$fl/main.caml" \
	"no main.caml to restore at /$wb/$bg/main.caml"
[ "$(cat "$t/root/$wb/$fl/main.caml")" = '<caml><contents src="assets/Arm.HEIC"/></caml>' ] && [ "$(stat -c %a "$t/root/$wb/$fl/main.caml")" = 640 ] \
	&& echo "ok   original main.caml back" || { echo "FAIL restore"; fail=1; }
[ "$(cat "$t/root$cfgw/$bg/main.caml")" = "$(cat "$t/root/private/var/ocean/orig/$bg.main.caml")" ] && grep -q HEIC "$t/root$dscw/$fl/main.caml" \
	&& [ "$(stat -c %a "$t/root$dscw/$fl/main.caml")" = 644 ] && echo "ok   poster copies' main.caml back" || { echo "FAIL poster copies restore"; fail=1; }
check "wallpaper restore again" "$(OD_ROOT=$t/root "$pf" --wallpaper-restore 2>&1)" "restore: already the original: $cfgw/$fl/main.caml"
OCEANDEV_DIR=$t/hostdev OCEANDEV_LOADER=$loader "$root/tools/ocean-devpayload.sh" --wallpaper-restore "$t/wr.img" > "$t/wrbuild.log" 2>&1
check "wallpaper restore payload" "$(cat "$t/wrbuild.log")" "fsck.hfsplus: OK" "wait bin/ocean-putfile --wallpaper-restore"
# the preferences mode still refuses everything outside Preferences/
rc=0; OD_ROOT=$t/root "$pf" /x.png "/$wb/$fl/main.caml" 0 0 644 2>/dev/null || rc=$?
[ $rc = 2 ] && echo "ok   preferences mode refuses the wallpaper" || { echo "FAIL preferences mode (exit $rc)"; fail=1; }

# ocean-caenv (host build, preloaded into sh): only its own program's and "*" lines
printf 'caenv sh CA_A=1\ncaenv backboardd CA_B=1\ncaenv * OM=2\n  # caenv sh CA_C=1\ncaenv sh bad\n' > "$t/caenv.conf"
out=$(OCEAN_CAENV_CONF=$t/caenv.conf LD_PRELOAD=$t/bin/ocean-caenv-host.so sh -c 'echo "got CA_A=$CA_A CA_B=${CA_B-unset} OM=$OM CA_C=${CA_C-unset}"' 2>&1)
check "caenv library" "$out" "got CA_A=1 CA_B=unset OM=2 CA_C=unset" "sh]: CA_A=1 OM=2"
out=$(OCEAN_CAENV_CONF=$t/none.conf LD_PRELOAD=$t/bin/ocean-caenv-host.so sh -c 'echo ran' 2>&1)
check "caenv library without a conf" "$out" "cannot read" "ran"
[ $fail = 0 ] && echo "all host tests passed"
exit $fail
