#!/bin/bash
# Build the OceanMetal Metal driver (M6) and its test client:
#   build/oceanmetal/OceanMetal.bundle/{OceanMetal,Info.plist}   (MH_BUNDLE)
#   build/oceanmetal/mtl-probe                                    (MH_EXECUTE)
# Freestanding arm64 iOS 16 Mach-Os, no SDK: prototypes in runtime.h, the
# libraries are the stub .tbd files in tbd/, both are ad-hoc signed by lld.
#   tools/oceanmetal/build.sh [OUTDIR]      (default build/oceanmetal)
# Check the result with tools/oceanmetal/check.sh [OUTDIR].
# SPDX-License-Identifier: MIT
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=${1:-build/oceanmetal}
tbd=$here/tbd
mkdir -p "$out/OceanMetal.bundle"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
# The phone's CPU (Kryo 250: Cortex-A73/A53) is ARMv8.0: no LSE atomics, so
# keep clang's default arm64 CPU (apple-a7) instead of an A11 tuning.
cflags=(-target arm64-apple-ios16.0 -ffreestanding -fno-builtin -fno-stack-protector -fno-stack-check
	-fno-common -fvisibility=hidden -fno-omit-frame-pointer -mno-omit-leaf-frame-pointer
	-nostdlib -nostdinc -O2 -g0 -Wall -Wextra -Werror)
ldflags=(-arch arm64 -platform_version ios 16.0 16.0 -adhoc_codesign)

# objects.c includes tools/oceangpu/oceangpu.h (the /dev/oceangpu ABI) as is;
# sysinc/ stands in for its <stdint.h>.
clang "${cflags[@]}" -c "$here/oceanmetal.c" -o "$tmp/oceanmetal.o"
clang "${cflags[@]}" -isystem "$here/sysinc" -I "$here/../oceangpu" -c "$here/objects.c" -o "$tmp/objects.o"
ld64.lld "${ldflags[@]}" -bundle -o "$out/OceanMetal.bundle/OceanMetal" "$tmp/oceanmetal.o" "$tmp/objects.o" \
	"$tbd/libSystem.tbd" "$tbd/libobjc.tbd" "$tbd/CoreFoundation.tbd" "$tbd/IOKit.tbd" "$tbd/Metal.tbd"
cp "$here/Info.plist" "$out/OceanMetal.bundle/Info.plist"

clang "${cflags[@]}" -fblocks -c "$here/mtl-probe.c" -o "$tmp/mtl-probe.o"
ld64.lld "${ldflags[@]}" -o "$out/mtl-probe" "$tmp/mtl-probe.o" \
	"$tbd/libSystem.tbd" "$tbd/libobjc.tbd" "$tbd/CoreFoundation.tbd" "$tbd/IOKit.tbd" "$tbd/Metal.tbd"
echo "$out/OceanMetal.bundle"
echo "$out/mtl-probe"
