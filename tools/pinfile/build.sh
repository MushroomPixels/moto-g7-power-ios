#!/bin/sh
# Static aarch64 Linux binary, no libc: build/pinfile
set -e
root=$(cd "$(dirname "$0")/../.." && pwd)
mkdir -p "$root/build"
clang --target=aarch64-linux-gnu -O2 -ffreestanding -fno-stack-protector -nostdlib -static \
	-fuse-ld=lld -Wl,-e,_start -o "$root/build/pinfile" "$root/tools/pinfile/pinfile.c"
