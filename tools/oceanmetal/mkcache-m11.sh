#!/bin/bash
# Build the shader cache with the M11 test kernels (docs/metal-m11.md):
# tools/metalsh/mkcache.py over its default inputs (QuartzCore's default.metallib
# and the 451 pipelinelib metallibs, Apple's: never committed) plus our own
# build/oceanmetal/m11/m11.metallib (tools/oceanmetal/mk-m11.py), with
# --tile-fallback so that the 4 tile_downsample kernels are in it too, and
# tools/metalsh/ca-ycbcr.variants (CoreAnimation's YCbCr image-layer sets beyond
# cavariants.py's, docs/metal-ca-compositing.md 6.5).
#   tools/oceanmetal/mkcache-m11.sh [CACHE [MKCACHE OPTION]...]
#       CACHE default build/metalsh/ocean-shaders.cache; the options go to mkcache.py
#       (e.g. --ubo-speculate used, --air2ir3 PATH, --work DIR)
# Environment:
#   OM_APPLE_SHADERS  directory with QuartzCore-default.metallib and pl/libs/
#                     (default build/metalre-sh)
#   OM_M11_DIR        where mk-m11.py writes (default build/oceanmetal/m11)
#   OM_CA_DESC        QuartzCore's pipelines.desc for CoreAnimation's function-constant
#                     variants (default: where mkcache.py looks, next to OM_APPLE_SHADERS)
# Needs build/metalsh/air2ir3 (tools/metalsh/build.sh) and llvm-as.
# SPDX-License-Identifier: MIT
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
cache=${1:-$root/build/metalsh/ocean-shaders.cache}
[ $# -gt 0 ] && shift
apple=${OM_APPLE_SHADERS:-$root/build/metalre-sh}
m11=${OM_M11_DIR:-$root/build/oceanmetal/m11}
python3 -I "$here/mk-m11.py" "$m11"
libs=()
[ -f "$apple/QuartzCore-default.metallib" ] && libs+=("$apple/QuartzCore-default.metallib")
[ -d "$apple/pl/libs" ] && libs+=("$apple/pl/libs")
[ ${#libs[@]} -eq 0 ] && echo "note: no Apple metallibs in $apple: the cache holds the M11 kernels only" >&2
# CoreAnimation's function-constant sets (docs/metal-ca-variants.md), as mkcache.py's default run finds them
qc=System/Library/Frameworks/QuartzCore.framework/default.pipelinelib/pipelines.desc
dflags=()
for desc in ${OM_CA_DESC:-} "$apple/pl/iOSRoot/$qc" "$apple/../metalre-ca/root/iOSRoot/$qc"; do
	if [ -f "$desc" ]; then
		dflags=(--desc "$desc")
		break
	fi
done
python3 -I "$root/tools/metalsh/mkcache.py" -o "$cache" --tile-fallback ${dflags[@]+"${dflags[@]}"} \
	--variants "$root/tools/metalsh/ca-ycbcr.variants" "$@" \
	${libs[@]+"${libs[@]}"} "$m11/m11.metallib"
