#!/bin/bash
# Build ocean-devload, the boot-time loader of the dev payload (docs/dev-payload.md):
#   build/oceandev/ocean-devload        arm64 iOS 16 Mach-O for the phone (ad-hoc signed)
#   build/oceandev/ocean-devload-host   the same code for this PC (tools/oceandev/host-test.sh)
#   build/oceandev/ocean-caenv.dylib    arm64 dylib the payload injects into backboardd (ocean-caenv.c)
#   build/oceandev/ocean-caenv-host.so  the same for this PC (host-test.sh preloads it)
#   build/oceandev/ocean-wkfix.dylib    arm64 dylib injected into CollectionsPoster (ocean-wkfix.c,
#                                       docs/wallpaper-statusbar.md section 7)
#   build/oceandev/ocean-torch.dylib    arm64 dylib injected into mediaserverd: the flashlight
#                                       server on kern.ocean_torch (ocean-torch.c, docs/flashlight.md)
#   build/oceandev/ocean-putfile        arm64: payload files into the root (preferences, wallpaper 7400's
#                                       PNG layers, docs/wallpaper-statusbar.md section 8)
#   build/oceandev/ocean-putfile-host   the same for this PC (host-test.sh, $OD_ROOT)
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
# ocean-caenv.dylib: the library the payload's inject line puts into backboardd (docs/m9-bringup.md)
clang "${cflags[@]}" -c "$here/ocean-caenv.c" -o "$tmp/ocean-caenv.o"
ld64.lld "${ldflags[@]}" -dylib -install_name /private/var/ocean/dev/lib/ocean-caenv.dylib \
	-o "$out/ocean-caenv.dylib" "$tmp/ocean-caenv.o" "$here/libSystem.tbd"
cc -DOD_HOST -O2 -Wall -Wextra -Werror -shared -fPIC -o "$out/ocean-caenv-host.so" "$here/ocean-caenv.c"
# ocean-wkfix.dylib: WallpaperKit loads its @3x wallpaper bundles at @2x (docs/wallpaper-statusbar.md 7)
clang "${cflags[@]}" -c "$here/ocean-wkfix.c" -o "$tmp/ocean-wkfix.o"
ld64.lld "${ldflags[@]}" -dylib -install_name /private/var/ocean/dev/lib/ocean-wkfix.dylib \
	-o "$out/ocean-wkfix.dylib" "$tmp/ocean-wkfix.o" "$here/libSystem.tbd" "$here/libobjc.tbd"
# ocean-torch.dylib: mediaserverd's flashlight server on kern.ocean_torch (docs/flashlight.md)
clang "${cflags[@]}" -c "$here/ocean-torch.c" -o "$tmp/ocean-torch.o"
ld64.lld "${ldflags[@]}" -dylib -install_name /private/var/ocean/dev/lib/ocean-torch.dylib \
	-o "$out/ocean-torch.dylib" "$tmp/ocean-torch.o" "$here/libSystem.tbd" "$here/CoreFoundation.tbd" \
	"$here/CoreMedia.tbd"
# ocean-putfile: copies payload files into /private/var/mobile/Library/Preferences/ or wallpaper 7400
clang "${cflags[@]}" -c "$here/ocean-putfile.c" -o "$tmp/ocean-putfile.o"
ld64.lld "${ldflags[@]}" -o "$out/ocean-putfile" "$tmp/ocean-putfile.o" "$here/libSystem.tbd"
cc -DOD_HOST -O2 -Wall -Wextra -Werror -o "$out/ocean-putfile-host" "$here/ocean-putfile.c"
echo "$out/ocean-devload"
echo "$out/ocean-devload-host"
echo "$out/ocean-caenv.dylib"
echo "$out/ocean-caenv-host.so"
echo "$out/ocean-wkfix.dylib"
echo "$out/ocean-torch.dylib"
echo "$out/ocean-putfile"
echo "$out/ocean-putfile-host"
