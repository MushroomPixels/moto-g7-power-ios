#!/bin/bash
# Build Mesa's freedreno ir3 assembler library (MIT) in build/mesa and link
# tools/oceangpu/ir3asm.c against it. One-time setup, all under build/
# (git-ignored):
#   python3 -m venv build/pyenv && build/pyenv/bin/pip install meson mako packaging pyyaml ninja
#   git clone --depth 1 https://gitlab.freedesktop.org/mesa/mesa.git build/mesa
# Then: tools/oceangpu/build-ir3asm.sh   -> build/oceangpu/ir3asm (and build/mesa/_b/src/freedreno/isa/ir3-disasm)
set -euo pipefail
repo=$(cd "$(dirname "$0")/../.." && pwd)
m=$repo/build/mesa
export PATH=$repo/build/pyenv/bin:$PATH
if [[ ! -f $m/_b/build.ninja ]]; then
	meson setup "$m/_b" "$m" -Dgallium-drivers=freedreno -Dvulkan-drivers= -Dplatforms= -Dglx=disabled \
		-Degl=disabled -Dgbm=disabled -Dllvm=disabled -Dtools= -Dbuild-tests=false -Dvalgrind=disabled \
		-Dlibunwind=disabled -Dzstd=disabled
fi
b=$m/_b
mkdir -p "$repo/build/oceangpu"
libs=(src/freedreno/ir3/libfreedreno_ir3.a src/freedreno/isa/libir3encode.a src/freedreno/isa/libir3decode.a
	src/freedreno/common/libfreedreno_common.a src/compiler/nir/libnir.a src/compiler/libcompiler.a
	src/util/libmesa_util.a src/util/libmesa_util_clflush.a src/util/libmesa_util_clflushopt.a
	src/util/libmesa_util_simd.a src/c11/impl/libmesa_util_c11.a src/util/blake3/libblake3.a
	src/compiler/isaspec/libisaspec.a)
ninja -C "$b" "${libs[@]}" src/freedreno/isa/ir3-disasm >/dev/null
# the include paths and defines Mesa itself used for ir3_assembler.c (relative to $b)
mapfile -t flags < <(python3 -I -c 'import json,shlex,sys
e=[x for x in json.load(open(sys.argv[1])) if x["file"].endswith("ir3/ir3_assembler.c")][0]
print("\n".join(a for a in shlex.split(e["command"]) if a.startswith(("-I","-D","-std"))))' "$b/compile_commands.json")
cd "$b"
cc -O1 "${flags[@]}" -c "$repo/tools/oceangpu/ir3asm.c" -o "$repo/build/oceangpu/ir3asm.o"
c++ -o "$repo/build/oceangpu/ir3asm" "$repo/build/oceangpu/ir3asm.o" \
	-Wl,--start-group "${libs[@]}" -Wl,--end-group -lz -lexpat -lpthread -lm -ldl
echo "$repo/build/oceangpu/ir3asm"
