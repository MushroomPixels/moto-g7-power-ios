#!/bin/bash
# Build ogpu-test (M4), ogpu-api2 (API 2, docs/gpu-uapi.md), ogpu-sweep (shader sweep,
# docs/metal-shader-sweep.md) and ogpu-pipe (M7), freestanding arm64 iOS Mach-Os (no
# SDK needed: libSystem comes from an empty stub, and the binaries get an
# ad-hoc signature).
#   tools/oceangpu/build.sh [OUT]       (default build/oceangpu/ogpu-test;
#                                        ogpu-pipe goes next to it)
# ogpu-pipe needs the generated headers in build/oceangpu/m7 (stream, shaders,
# expected images); build-m7.sh makes them (air2ir3, Mesa, LLVM) if missing.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../.." && pwd)
out=${1:-build/oceangpu/ogpu-test}
mkdir -p "$(dirname "$out")"
m7=$repo/build/oceangpu/m7
obj=$(mktemp --suffix=.o)
trap 'rm -f "$obj"' EXIT
cflags=(-target arm64-apple-ios16.0 -ffreestanding -fno-stack-protector -fno-builtin -nostdlib -O2 -Wall -Wextra)
link() {
	ld64.lld -arch arm64 -platform_version ios 16.0 16.0 -adhoc_codesign -o "$1" "$obj" "$here/libSystem.tbd"
	# nothing may be imported but the stub's dyld_stub_binder
	local undef
	undef=$(llvm-nm -u "$1" | grep -v -e '^$' -e 'dyld_stub_binder' || true)
	if [[ -n $undef ]]; then
		echo "$1: undefined symbols: $undef" >&2
		exit 1
	fi
	echo "$1"
}
clang "${cflags[@]}" -c "$here/ogpu-test.c" -o "$obj"
link "$out"
clang "${cflags[@]}" -c "$here/ogpu-api2.c" -o "$obj"
link "$(dirname "$out")/ogpu-api2"
# ogpu-sweep reads its tests from a file at run time (gen-sweep.py / build-sweep.sh make it)
clang "${cflags[@]}" -c "$here/ogpu-sweep.c" -o "$obj"
link "$(dirname "$out")/ogpu-sweep"
[[ -f $m7/ogpu_pipe.h && -f $m7/expect_grad.h && -f $m7/expect_tex.h ]] || "$here/build-m7.sh"
clang "${cflags[@]}" -I "$m7" -c "$here/ogpu-pipe.c" -o "$obj"
link "$(dirname "$out")/ogpu-pipe"
