#!/bin/bash
# Build ogpu-test, a freestanding arm64 iOS Mach-O (no SDK needed: libSystem
# comes from an empty stub, and the binary gets an ad-hoc signature).
#   tools/oceangpu/build.sh [OUT]       (default build/oceangpu/ogpu-test)
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=${1:-build/oceangpu/ogpu-test}
mkdir -p "$(dirname "$out")"
obj=$(mktemp --suffix=.o)
trap 'rm -f "$obj"' EXIT
clang -target arm64-apple-ios16.0 -ffreestanding -fno-stack-protector -fno-builtin -nostdlib -O2 \
	-Wall -Wextra -c "$here/ogpu-test.c" -o "$obj"
ld64.lld -arch arm64 -platform_version ios 16.0 16.0 -adhoc_codesign -o "$out" "$obj" "$here/libSystem.tbd"
echo "$out"
