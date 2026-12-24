#!/bin/bash
# Build the 16 KB granule probe into a fastboot-bootable image.
# Usage: tools/granule-probe/build.sh [STOCK_BOOT.img] [OUT.img]
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
stock=${1:-$root/backups/boot_b.img}
out=${2:-$root/build/granule-probe.img}
mkdir -p "$(dirname "$out")"
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT

clang --target=aarch64-none-elf -nostdlib -ffreestanding -fuse-ld=lld \
	-Wl,--image-base=0 -Wl,-Ttext=0 -Wl,--build-id=none -Wl,-e,_head \
	"$here/probe.S" -o "$tmp/probe.elf"
llvm-objcopy -O binary "$tmp/probe.elf" "$tmp/Image"
python3 -I "$root/tools/mkboot-v1.py" "$stock" "$tmp/Image" "$out"
