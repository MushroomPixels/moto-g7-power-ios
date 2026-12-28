#!/bin/bash
# SPDX-License-Identifier: MIT
# Shader sweep (docs/metal-shader-sweep.md), everything that runs on the PC:
#  1. build build/oceangpu/sweep/sweepref (LLVM-JIT CPU reference + the A5xx state
#     emitter, tools/metalsh/ocean_a5xx_emit.c, through sweep-emit.c)
#  2. gen-sweep.py: pair the cached CoreAnimation shaders, make the inputs, run
#     sweepref per pair, pack build/oceangpu/sweep/ocean-sweep.bin (+ .txt report)
#   tools/oceangpu/build-sweep.sh [gen-sweep.py options]
# Inputs (read only): build/metalsh/ocean-shaders.cache and build/metalsh/cache-work
# (tools/metalsh/mkcache.py), Mesa in build/mesa for the stream decode check.
# OCEAN_BUILD=DIR (or --inputs DIR) reads those from DIR instead of this checkout's build/
set -euo pipefail
repo=$(cd "$(dirname "$0")/../.." && pwd)
here=$repo/tools/oceangpu
out=$repo/build/oceangpu/sweep
mkdir -p "$out"
srcs=("$here/sweepref.cpp" "$here/sweep-emit.c" "$here/sweep-emit.h" "$repo/tools/metalsh/ocean_a5xx_emit.c"
	"$repo/tools/metalsh/ocean_a5xx_emit.h" "$repo/tools/metalsh/ocean_shader_cache.h")
stale=0
[[ -x $out/sweepref ]] || stale=1
for s in "${srcs[@]}"; do [[ $s -nt $out/sweepref ]] && stale=1; done
if ((stale)); then
	cc -std=c11 -O2 -Wall -Wextra -Wno-unused-parameter -I "$repo/tools/metalsh" -c "$here/sweep-emit.c" -o "$out/sweep-emit.o"
	cc -std=c11 -O2 -I "$repo/tools/metalsh" -c "$repo/tools/metalsh/ocean_a5xx_emit.c" -o "$out/ocean_a5xx_emit.o"
	mapfile -t lflags < <(llvm-config --cxxflags | tr ' ' '\n' | grep -v -e '^-std=' -e '^$')
	c++ -O1 -g "${lflags[@]}" -std=c++17 -Wall -I "$here" -c "$here/sweepref.cpp" -o "$out/sweepref.o"
	c++ "$out/sweepref.o" "$out/sweep-emit.o" "$out/ocean_a5xx_emit.o" -o "$out/sweepref" \
		$(llvm-config --ldflags --libs core irreader bitreader support orcjit native) -lpthread -lm -ldl
fi
python3 -I "$here/gen-sweep.py" "$@"
