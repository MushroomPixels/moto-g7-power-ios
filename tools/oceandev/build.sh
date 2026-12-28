#!/bin/bash
# Build ocean-devload, the boot-time loader of the dev payload (docs/dev-payload.md):
#   build/oceandev/ocean-devload        arm64 iOS 16 Mach-O for the phone (ad-hoc signed)
#   build/oceandev/ocean-devload-host   the same code for this PC (tools/oceandev/host-test.sh)
#   tools/oceandev/build.sh [OUTDIR]    (default build/oceandev)
# Freestanding like tools/oceanmetal: no SDK, prototypes in the source, the one
# library is the stub libSystem.tbd here (symbols checked with check.sh).
# SPDX-License-Identifier: MIT
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=${1:-build/oceandev}
mkdir -p "$out"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
# ARMv8.0 phone CPU: keep clang's default arm64 CPU (see tools/oceanmetal/build.sh).
cflags=(-target arm64-apple-ios16.0 -ffreestanding -fno-builtin -fno-stack-protector -fno-stack-check
	-fno-common -fno-omit-frame-pointer -nostdlib -nostdinc -O2 -g0 -Wall -Wextra -Werror)
ldflags=(-arch arm64 -platform_version ios 16.0 16.0 -adhoc_codesign)
clang "${cflags[@]}" -c "$here/ocean-devload.c" -o "$tmp/ocean-devload.o"
ld64.lld "${ldflags[@]}" -o "$out/ocean-devload" "$tmp/ocean-devload.o" "$here/libSystem.tbd"
cc -DOD_HOST -O2 -Wall -Wextra -Werror -Wno-unused-parameter -o "$out/ocean-devload-host" "$here/ocean-devload.c"
echo "$out/ocean-devload"
echo "$out/ocean-devload-host"
