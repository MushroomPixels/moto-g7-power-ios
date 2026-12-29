#!/bin/bash
# Build the OceanMetal Metal driver (M6 + M8 + M10 + M11, events/drawables) and its test client:
#   build/oceanmetal/OceanMetal.bundle/{OceanMetal,Info.plist}   (MH_BUNDLE)
#   build/oceanmetal/OceanMetal.bundle/ocean-shaders.cache        (if built: the AOT shader cache)
#   build/oceanmetal/mtl-probe                                    (MH_EXECUTE)
#   build/oceanmetal/ca-swap                                      (MH_EXECUTE, docs/ca-swap-test.md)
#   build/oceanmetal/mtl-app                                      (MH_EXECUTE, docs/metal-apps.md; entitlements)
# Freestanding arm64 iOS 16 Mach-Os, no SDK: prototypes in runtime.h, the
# libraries are the stub .tbd files in tbd/, both are ad-hoc signed by lld.
#   tools/oceanmetal/build.sh [OUTDIR]      (default build/oceanmetal)
# Environment:
#   OM_SHADER_CACHE  cache copied into the bundle (default
#                    build/metalsh/ocean-shaders.cache, tools/metalsh/mkcache.py)
#   OM_M7_DIR        directory with expect_grad.h / expect_tex.h (default
#                    build/oceangpu/m7, tools/oceangpu/build-m7.sh): embedded
#                    into mtl-probe as the M8 test's expected images
# Neither file is committed (both are made from Apple's shaders on the PC).
# The M11 test library (our kernels, tools/oceanmetal/m11-kernels.ll) is
# assembled into OUTDIR/m11/ by mk-m11.py (needs llvm-as) and embedded into
# mtl-probe; the shader cache needs it too: tools/oceanmetal/mkcache-m11.sh.
# Check the result with tools/oceanmetal/check.sh [OUTDIR].
# SPDX-License-Identifier: MIT
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
out=${1:-build/oceanmetal}
tbd=$here/tbd
cache=${OM_SHADER_CACHE:-$root/build/metalsh/ocean-shaders.cache}
m7=${OM_M7_DIR:-$root/build/oceangpu/m7}
mkdir -p "$out/OceanMetal.bundle"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
# The phone's CPU (Kryo 250: Cortex-A73/A53) is ARMv8.0: no LSE atomics, so
# keep clang's default arm64 CPU (apple-a7) instead of an A11 tuning.
cflags=(-target arm64-apple-ios16.0 -ffreestanding -fno-builtin -fno-stack-protector -fno-stack-check
	-fno-common -fvisibility=hidden -fno-omit-frame-pointer -mno-omit-leaf-frame-pointer
	-nostdlib -nostdinc -O2 -g0 -Wall -Wextra -Werror)
ldflags=(-arch arm64 -platform_version ios 16.0 16.0 -adhoc_codesign)
# objects.c, cmdbuf.c, blit.c and surface.c include tools/oceangpu/oceangpu.h
# (the /dev/oceangpu ABI) as is, the M8 files tools/metalsh's cache reader and A5xx emitter (read only);
# sysinc/ stands in for their <stdint.h>, <string.h>, <stdio.h>, ...
inc=(-isystem "$here/sysinc" -I "$here/../oceangpu" -I "$here/../metalsh")

clang "${cflags[@]}" -c "$here/oceanmetal.c" -o "$tmp/oceanmetal.o"
objs=("$tmp/oceanmetal.o")
for f in objects cmdbuf blit surface library render m8core m10core omlife life omperf compute compute_emit tile events evcore drawable om_guard om_ciguard transport om_gate gputime gmem tiled tscan; do
	clang "${cflags[@]}" "${inc[@]}" -c "$here/$f.c" -o "$tmp/$f.o"
	objs+=("$tmp/$f.o")
done
clang "${cflags[@]}" "${inc[@]}" -c "$here/../metalsh/ocean_a5xx_emit.c" -o "$tmp/ocean_a5xx_emit.o"
objs+=("$tmp/ocean_a5xx_emit.o")
ld64.lld "${ldflags[@]}" -bundle -o "$out/OceanMetal.bundle/OceanMetal" "${objs[@]}" \
	"$tbd/libSystem.tbd" "$tbd/libobjc.tbd" "$tbd/CoreFoundation.tbd" "$tbd/IOKit.tbd" "$tbd/Metal.tbd" "$tbd/IOSurface.tbd"
cp "$here/Info.plist" "$out/OceanMetal.bundle/Info.plist"
if [ -f "$cache" ]; then
	cp "$cache" "$out/OceanMetal.bundle/ocean-shaders.cache"
	echo "$out/OceanMetal.bundle/ocean-shaders.cache (from $cache)"
else
	rm -f "$out/OceanMetal.bundle/ocean-shaders.cache"
	echo "note: no shader cache at $cache (tools/metalsh/mkcache.py): pipelines with functions will fail" >&2
fi

pflags=()
if [ -f "$m7/expect_grad.h" ] && [ -f "$m7/expect_tex.h" ]; then
	pflags=(-DOM_M8_EXPECT -I "$m7")
else
	echo "note: no $m7/expect_{grad,tex}.h (tools/oceangpu/build-m7.sh): the M8 test prints results without comparing" >&2
fi
mflags=()
if command -v llvm-as >/dev/null && python3 -I "$here/mk-m11.py" "$out/m11" >/dev/null; then
	mflags=(-DOM_M11_LIB -I "$out/m11")
else
	echo "note: no llvm-as / mk-m11.py failed: the M11 test runs the CoreAnimation kernels only" >&2
fi
clang "${cflags[@]}" -fblocks -c "$here/mtl-probe.c" -o "$tmp/mtl-probe.o"
clang "${cflags[@]}" ${pflags[@]+"${pflags[@]}"} -c "$here/mtl-probe-m8.c" -o "$tmp/mtl-probe-m8.o"
clang "${cflags[@]}" -fblocks ${mflags[@]+"${mflags[@]}"} -c "$here/mtl-probe-m11.c" -o "$tmp/mtl-probe-m11.o"
clang "${cflags[@]}" -fblocks -c "$here/mtl-probe-tile.c" -o "$tmp/mtl-probe-tile.o"
clang "${cflags[@]}" -fblocks -c "$here/mtl-probe-drawable.c" -o "$tmp/mtl-probe-drawable.o"
clang "${cflags[@]}" -fblocks -c "$here/mtl-probe-ca.c" -o "$tmp/mtl-probe-ca.o"
clang "${cflags[@]}" -c "$here/mtl-probe-tiled.c" -o "$tmp/mtl-probe-tiled.o"
clang "${cflags[@]}" -c "$here/mtl-probe-cc.c" -o "$tmp/mtl-probe-cc.o"
clang "${cflags[@]}" -c "$here/mtl-probe-surf.c" -o "$tmp/mtl-probe-surf.o"
clang "${cflags[@]}" -c "$here/mtl-probe-big.c" -o "$tmp/mtl-probe-big.o"
clang "${cflags[@]}" -c "$here/mtl-probe-ycbcr.c" -o "$tmp/mtl-probe-ycbcr.o"
clang "${cflags[@]}" -c "$here/mtl-probe-soak.c" -o "$tmp/mtl-probe-soak.o"
ld64.lld "${ldflags[@]}" -o "$out/mtl-probe" "$tmp/mtl-probe.o" "$tmp/mtl-probe-m8.o" "$tmp/mtl-probe-m11.o" "$tmp/mtl-probe-tile.o" \
	"$tmp/mtl-probe-drawable.o" "$tmp/mtl-probe-ca.o" "$tmp/mtl-probe-cc.o" "$tmp/mtl-probe-surf.o" "$tmp/mtl-probe-big.o" "$tmp/mtl-probe-tiled.o" "$tmp/mtl-probe-ycbcr.o" "$tmp/mtl-probe-soak.o" \
	"$tbd/libSystem.tbd" "$tbd/libobjc.tbd" "$tbd/CoreFoundation.tbd" "$tbd/IOKit.tbd" "$tbd/Metal.tbd" "$tbd/IOSurface.tbd"
clang "${cflags[@]}" -c "$here/ca-swap.c" -o "$tmp/ca-swap.o"
ld64.lld "${ldflags[@]}" -o "$out/ca-swap" "$tmp/ca-swap.o" \
	"$tbd/libSystem.tbd" "$tbd/libobjc.tbd" "$tbd/CoreFoundation.tbd" "$tbd/IOKit.tbd" "$tbd/Metal.tbd" "$tbd/IOSurface.tbd" \
	"$tbd/IOMobileFramebuffer.tbd"
# mtl-app (docs/metal-apps.md): an app-like CAMetalLayer client, re-signed with its entitlements
clang "${cflags[@]}" -fblocks -c "$here/mtl-app.c" -o "$tmp/mtl-app.o"
ld64.lld "${ldflags[@]}" -o "$out/mtl-app" "$tmp/mtl-app.o" \
	"$tbd/libSystem.tbd" "$tbd/libobjc.tbd" "$tbd/CoreFoundation.tbd" "$tbd/IOKit.tbd" "$tbd/Metal.tbd" "$tbd/IOSurface.tbd"
python3 -I "$here/sign-ents.py" "$out/mtl-app" "$out/mtl-app" "$here/mtl-app.entitlements" >/dev/null
echo "$out/OceanMetal.bundle"
echo "$out/mtl-probe"
echo "$out/ca-swap"
echo "$out/mtl-app"
