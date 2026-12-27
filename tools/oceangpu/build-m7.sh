#!/bin/bash
# SPDX-License-Identifier: MIT
# GPU milestone M7, everything that runs on the PC:
#  1. compile the chosen CoreAnimation pipelinelib functions with air2ir3
#     (build/metalre-sh/pl/flat/*.bc -> build/oceangpu/m7/sh/<fn>.{bin,json,asm,ll})
#  2. gen-pipe.py: command streams + scene files (build/oceangpu/m7/ogpu_pipe.h, *.scene)
#  3. airref: run the same AIR functions on x86 through an LLVM JIT and write
#     the expected images (build/oceangpu/m7/expect_<pipe>.h)
#   tools/oceangpu/build-m7.sh
set -euo pipefail
repo=$(cd "$(dirname "$0")/../.." && pwd)
here=$repo/tools/oceangpu
out=$repo/build/oceangpu/m7
mesa=$repo/build/mesa
pl=$repo/build/metalre-sh/pl/flat
fns=(003-fixed_vert_lph_spc 004-fixed_frag_lph_cph 005-fixed_vert_lph_spc 070-fixed_frag_lph_cph)
pipes=("grad 003-fixed_vert_lph_spc 004-fixed_frag_lph_cph" "tex 005-fixed_vert_lph_spc 070-fixed_frag_lph_cph")

[[ -x $repo/build/metalsh/air2ir3 ]] || "$repo/tools/metalsh/build.sh"
mkdir -p "$out/sh"
for fn in "${fns[@]}"; do
	"$repo/build/metalsh/air2ir3" -o "$out/sh/$fn.bin" -r "$out/sh/$fn.json" "$pl/$fn.bc" >"$out/sh/$fn.asm"
	llvm-dis "$pl/$fn.bc" -o "$out/sh/$fn.ll"
done
python3 -I "$here/gen-pipe.py" "$mesa" "$out/sh" "$out"

# airref: LLVM ORC JIT reference renderer
if [[ ! -x $out/airref || $here/airref.cpp -nt $out/airref ]]; then
	mapfile -t lflags < <(llvm-config --cxxflags | tr ' ' '\n' | grep -v -e '^-std=' -e '^$')
	c++ -O1 -g "${lflags[@]}" -std=c++17 -Wall "$here/airref.cpp" -o "$out/airref" \
		$(llvm-config --ldflags --libs core irreader bitreader support orcjit native) -lpthread -lm -ldl
fi
for p in "${pipes[@]}"; do
	read -r name vs fs <<<"$p"
	"$out/airref" "$out/$name.scene" "$pl/$vs.bc" "$pl/$fs.bc" "$out/expect_$name.h" "$name"
done
echo "$out"
