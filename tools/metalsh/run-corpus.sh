#!/bin/bash
# SPDX-License-Identifier: MIT
# Compile every extracted AIR function under a directory with air2ir3 and
# summarise: tools/metalsh/run-corpus.sh build/metalre-sh/bc/QuartzCore-default
# Outputs per function go to build/metalsh/out/<lib>/<fn>.{bin,json,asm,err}.
set -uo pipefail
repo=$(cd "$(dirname "$0")/../.." && pwd)
tool=$repo/build/metalsh/air2ir3
for dir in "$@"; do
	lib=$(basename "$dir")
	out=$repo/build/metalsh/out/$lib
	mkdir -p "$out"
	ok=0
	fail=0
	for bc in "$dir"/*.bc; do
		fn=$(basename "$bc" .bc)
		if timeout 60 "$tool" -o "$out/$fn.bin" -r "$out/$fn.json" "$bc" >"$out/$fn.asm" 2>"$out/$fn.err"; then
			ok=$((ok + 1))
			rm -f "$out/$fn.err"
		else
			fail=$((fail + 1))
			[[ -s $out/$fn.err ]] || echo "crash (exit $?)" >"$out/$fn.err"
		fi
	done
	echo "$lib: $ok compiled, $fail failed"
	cat "$out"/*.err 2>/dev/null | sed -E 's/^[^:]*: //' | sed -E 's/(unsupported: [a-zA-Z_ /-]+[a-zA-Z0-9_.]*).*/\1/' |
		sort | uniq -c | sort -rn | head -20
done
