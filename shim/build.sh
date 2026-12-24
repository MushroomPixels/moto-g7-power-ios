#!/bin/bash
# Build the ocean shim into a fastboot-bootable image (RAM only).
# Usage: shim/build.sh [STOCK_BOOT.img] [OUT.img]
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/.." && pwd)
stock=${1:-$root/backups/boot_b.img}
out=${2:-$root/build/shim.img}
obj=$root/build/shim
font=${FONT:-/usr/share/kbd/consolefonts/cp850-8x16.psfu.gz}
mkdir -p "$obj"

python3 -I "$root/tools/gen_font.py" "$font" "$obj/font.h"

CFLAGS="--target=aarch64-none-elf -O2 -ffreestanding -nostdlib -fno-pic -fno-pie
	-mgeneral-regs-only -mstrict-align -fno-stack-protector -fno-builtin
	-Wall -Wextra -I$obj"
for f in start.S main.c console.c fdt.c emmc.c pstore.c mmu.c gic.c xnu_boot.c; do
	clang $CFLAGS -c "$here/$f" -o "$obj/${f%.*}.o"
done

# No relocation pass at runtime: the C objects must be PC-relative only.
abs=$(llvm-readelf -r "$obj"/main.o "$obj"/console.o "$obj"/fdt.o "$obj"/emmc.o "$obj"/pstore.o "$obj"/mmu.o "$obj"/gic.o "$obj"/xnu_boot.o | grep -c R_AARCH64_ABS64 || true)
[ "$abs" = 0 ] || { echo "error: $abs absolute relocations in C objects" >&2
	llvm-readelf -r "$obj"/*.o | grep ABS64 >&2; exit 1; }

clang $CFLAGS -fuse-ld=lld -static -Wl,-T,"$here/shim.ld" -Wl,--build-id=none \
	-Wl,--image-base=0 "$obj"/start.o "$obj"/main.o "$obj"/console.o "$obj"/fdt.o "$obj"/emmc.o "$obj"/pstore.o "$obj"/mmu.o "$obj"/gic.o "$obj"/xnu_boot.o \
	-o "$obj/shim.elf"
llvm-objcopy -O binary "$obj/shim.elf" "$obj/Image"
# LK copies the file only: pad to image_size so .bss and the stack exist.
size=$(llvm-nm "$obj/shim.elf" | awk '$3=="_end"{print strtonum("0x"$1)}')
truncate -s "$size" "$obj/Image"
python3 -I "$root/tools/mkboot-v1.py" "$stock" "$obj/Image" "$out" ${RAMDISK:+"$RAMDISK"}
