#!/bin/bash
# SPDX-License-Identifier: MIT
# Build tools/metalsh/air2ir3 (AIR bitcode -> NIR -> ir3 for the Adreno 506)
# against the system LLVM (llvm-config, any version that reads AIR 2.5 /
# typed-pointer bitcode; tested with LLVM 23) and Mesa's NIR + freedreno ir3
# compiler built in build/mesa/_b by tools/oceangpu/build-ir3asm.sh.
#   tools/metalsh/build.sh   -> build/metalsh/air2ir3
set -euo pipefail
repo=$(cd "$(dirname "$0")/../.." && pwd)
m=$repo/build/mesa
b=$m/_b
export PATH=$repo/build/pyenv/bin:$PATH
[[ -f $b/build.ninja ]] || "$repo/tools/oceangpu/build-ir3asm.sh"
libs=(src/freedreno/ir3/libfreedreno_ir3.a src/freedreno/isa/libir3encode.a src/freedreno/isa/libir3decode.a
	src/freedreno/common/libfreedreno_common.a src/compiler/nir/libnir.a src/compiler/libcompiler.a
	src/util/libmesa_util.a src/util/libmesa_util_clflush.a src/util/libmesa_util_clflushopt.a
	src/util/libmesa_util_simd.a src/c11/impl/libmesa_util_c11.a src/util/blake3/libblake3.a
	src/compiler/isaspec/libisaspec.a)
ninja -C "$b" "${libs[@]}" >/dev/null
# include paths / defines Mesa used for its own C++ ir3 source (relative to $b)
mapfile -t flags < <(python3 -I -c 'import json,shlex,sys
e=[x for x in json.load(open(sys.argv[1])) if x["file"].endswith("ir3/ir3_disk_cache.cpp")][0]
print("\n".join(a for a in shlex.split(e["command"]) if a.startswith(("-I","-D"))))' "$b/compile_commands.json")
mkdir -p "$repo/build/metalsh"
cd "$b"
# llvm-config --cxxflags carries -std=c++17 -fno-exceptions; we need C++20
# (in-order designated initialisers in nir_builder macros) and exceptions.
mapfile -t lflags < <(llvm-config --cxxflags | tr ' ' '\n' | grep -v -e '^-std=' -e '^-fno-exceptions' -e '^$')
c++ -O1 -g "${lflags[@]}" -std=c++20 -fexceptions -Wno-missing-field-initializers -Wno-c99-designator \
	"${flags[@]}" -c "$repo/tools/metalsh/air2ir3.cpp" -o "$repo/build/metalsh/air2ir3.o"
c++ -o "$repo/build/metalsh/air2ir3" "$repo/build/metalsh/air2ir3.o" \
	-Wl,--start-group "${libs[@]}" -Wl,--end-group $(llvm-config --ldflags --libs core irreader bitreader support passes) \
	-lz -lexpat -lpthread -lm -ldl
echo "$repo/build/metalsh/air2ir3"
