#!/bin/bash
# Offline checks of the OceanMetal build (no phone needed):
#   tools/oceanmetal/check.sh [OUTDIR]          (default build/oceanmetal)
#   OM_RE_ROOT=DIR: take build/metalre (dyld cache tools) from DIR's build/
#   (e.g. the main checkout, when run in a git worktree)
# - file type, platform, linked dylibs, initialiser section, LC_CODE_SIGNATURE;
# - every undefined symbol binds to one of our stub .tbd files and is listed
#   there (the .tbd files in tbd/ list exactly the symbols the four binaries
#   use; all were checked against the 20H392 dyld cache exports);
# - with the local dyld cache tools (build/metalre, git-ignored): every import
#   exists in the export trie of the real image (check-cache.py);
# - om_pm4.h's stream equals gen-tri.py's M5 streams word for word and its
#   shader words equal build/oceangpu/tri-*.bin (pm4-check.py; needs build/mesa);
# - the M8 path's stream for mtl-probe's M8 test equals gen-pipe.py's M7
#   streams with OCEANMETAL_FS_TWO_QUADS=1, the default differs only in the FS
#   thread size, and the multi-draw path (prebaked programs, draws continuing a
#   render pass, m8-host pass) equals the one-draw streams spliced (m8-check.py;
#   needs the shader cache, the pipelinelib, build/mesa and build/oceangpu/m7/sh);
# - the M11 compute emitter's streams equal a transcription of Mesa's
#   fd5_launch_grid for the M11 probe's dispatches and three CoreAnimation
#   kernels, compute_regs.h is what gen-a5xx-regs.py makes (m11-check.py;
#   needs build/mesa and the bundle's shader cache, from mkcache-m11.sh);
# - IOSurface planes (surf-host.c): per format and plane of the UI's and the
#   wallpaper's surfaces, CoreAnimation's pixel format, om_surfplan.h's
#   import / copy / repack choice and the emitter's TEX_CONST words;
# - evcore.c (events.c's waiters and held commits) against ev-host.c;
# - constexpr samplers: the AIR word decoding of known shaders, the cache's
#   records, and the driver's TEX_SAMP words and border colour entries against
#   fd5_sampler_state_create / setup_border_colors from a5xx.xml (check-csamp.py);
# - every vertex function reading [[vertex_id]] gets the draw's vertexStart /
#   baseVertex through its vtxid_base driver param (emit-test.c vtxid);
# - the M10 scheduler / IB ring (m10core.c) keep their ordering rules, and the
#   OGPU_SUBMIT2 resource lists and commitAndWaitUntilSubmitted's early-return
#   rule theirs, against a mock kernel (m10-host.c, built with the host cc);
#   with it the robustness rules (docs/metal-m10.md "Robustness"): kernel aborts,
#   submit errors (ENOMEM, ...) and the watchdog as Metal's error codes, a GPU
#   that stops or stays hung (device lost, fail fast, recovery), the nil rule;
# - growable command streams (cs-host.c with m10core.c): frames of 500+ draws and 200+ textures
#   recorded into chunks as cmdbuf.c / render.c do, run by a mock GPU: every range complete,
#   passes continued only inside a range, draws once each in order, SUBMIT2 lists beyond 64;
# - a long run (life-host.c: omlife.c's import cache and usage table with m10core.c, docs/metal-m10.md
#   section 5): 100000 CoreAnimation-like frames against a mock kernel with its limits (256 handles,
#   128 MB shared with another client, the VA window, deferred frees), surface churn, hangs, memory
#   warnings and re-opens: no stale free or submit, no import failing while it fits, caps, no leak;
# - library.c's function-constant digest of CoreAnimation's constant sets finds
#   the entries mkcache.py wrote (fc-host.c; needs the cache and its .ca-variants);
#   the generic pipelines (CA_FORCE_GENERIC_SHADERS) and the specialised ones
#   (CA_DISABLE_GENERIC_SHADERS: every vertex set cached, every A1 fragment set
#   linking and prebaking with its vertex set) pass the emitter's checks;
# - the miss path (fc-host --miss): the generic fallback of every cached A1
#   specialised fragment set treated as a miss, its config/bindings/linkage,
#   the refusals, OCEANMETAL_FC_STRICT, the deduplicated miss log, and
#   tools/metalsh/fc-misses.py turning that log into a variants file whose
#   digests mkcache.py's own parser reproduces;
# - om_slab.h (small buffers / textures in shared 1 MB slabs, slab-host.c): no overlap, slab handles freed
#   once and only when empty, re-opens, boot 125's 251 small resources in a handful of handles;
# - GMEM render passes (gmem.c, gmem-host.c, docs/metal-gmem.md): gmem_regs.h is what gen-a5xx-regs.py
#   makes, freedreno's bin layout, the GMEM stream's bins / restores / clears / IB2s / resolves, the
#   sysmem form; m8-check's pass: a recorded draw is the continued draw without its fini;
# - tiled copies of large static textures (om_tl.h, tl-host.c): in random orders of encodes, commits,
#   GPU runs, CPU writes and CPU steps no draw samples a copy older than its texture; the layout and
#   TEX_CONST words of a copy; blit2d-host.c the 2D engine's linear -> TILE5_3 copy;
# - the crash guard's decision and record format (guard-host.c, om_guard.c);
# - CoreAnimation's limits-word fix acts only at its call site (calimits-host.c, om_calimits.h);
# - om_note's bookkeeping (notecore.h) makes the old om_note's logging decisions with dladdr
#   once per return address instead of on every call (note-host.c);
# - the per-process gate's name matching (gate-host.c, om_gate.c) and mtl-app's
#   re-signed code signature with its entitlements (sign-ents.py --verify);
# - Cocoa ownership: no source releases a variable that only ever held +0
#   (autoreleased / borrowed) objects, e.g. a commandBuffer (own-check.py; boot 110's M11 crash);
# - disassembly of the bundle's load-time constructor.
# SPDX-License-Identifier: MIT
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=${1:-build/oceanmetal}
bundle=$out/OceanMetal.bundle/OceanMetal
probe=$out/mtl-probe
caswap=$out/ca-swap
app=$out/mtl-app
re_root=${OM_RE_ROOT:-$here/../..}
fail=0

for bin in "$bundle" "$probe" "$caswap" "$app"; do
	echo "== $bin"
	hdr=$(llvm-objdump --macho --private-headers "$bin")
	echo "$hdr" | awk '/filetype/{getline; print "  header:", $0}'
	echo "$hdr" | grep -A4 'cmd LC_BUILD_VERSION' | grep -E 'platform|minos|sdk' | sed 's/^ */  /'
	echo "$hdr" | grep -A2 'cmd LC_LOAD_DYLIB' | grep name | sed 's/^ *name /  dylib /; s/ (offset.*//'
	if echo "$hdr" | grep -q 'cmd LC_CODE_SIGNATURE'; then
		echo "  LC_CODE_SIGNATURE present"
	else
		echo "  LC_CODE_SIGNATURE MISSING"
		fail=1
	fi
	llvm-objdump --macho -h "$bin" | grep -E '__init_offsets|__mod_init_func' | sed 's/^/  init section: /' || true
	# undefined symbols -> tbd
	while read -r sym lib; do
		[ "$sym" = dyld_stub_binder ] && continue
		f=$here/tbd/$lib.tbd
		name=$sym
		if [[ $sym == _OBJC_CLASS_\$_* ]]; then
			name=${sym#_OBJC_CLASS_\$_}
		fi
		if [ -f "$f" ] && grep -qE "[[ ,]$(printf '%s' "$name" | sed 's/[$]/[$]/g')[] ,]" "$f"; then
			:
		else
			echo "  UNRESOLVED $sym (from $lib)"
			fail=1
		fi
	done < <(llvm-nm -m -u "$bin" | sed -n 's/.*external \([^ ]*\) (from \([^)]*\)).*/\1 \2/p')
	echo "  $(llvm-nm -m -u "$bin" | grep -c external) undefined symbols, all listed in tools/oceanmetal/tbd/*.tbd unless reported above"
done

if [ -f "$re_root/build/metalre/ann.py" ]; then
	OM_RE_ROOT=$re_root python3 "$here/check-cache.py" "$bundle" "$probe" "$caswap" "$app" || fail=1
else
	echo "(build/metalre not present: skipped the dyld cache export check)"
fi

echo "== Cocoa ownership: no release of a +0 (autoreleased / borrowed) object (own-check.py)"
python3 -I "$here/own-check.py" --self-test || fail=1
python3 -I "$here/own-check.py" "$here"/*.c || fail=1

echo "== PM4 emitter (om_pm4.h) against tools/oceangpu/gen-tri.py"
python3 -I "$here/pm4-check.py" ${OM_RE_ROOT:+"$re_root/build/mesa"} || fail=1

echo "== M8 draw path (m8core.c + tools/metalsh emitter) against tools/oceangpu/gen-pipe.py"
python3 -I "$here/m8-check.py" ${OM_RE_ROOT:+--build "$re_root/build"} || fail=1

echo "== framebuffer-fetch barrier only for an FS that reads the render target (mkcache.py fb_reads, OSC_F_FB_UNREAD)"
python3 -I - "$here/../metalsh" <<'PYEOF' || fail=1
import sys
sys.path.insert(0, sys.argv[1])
import mkcache
sys.exit(0 if mkcache.fb_reads_self_test() else 1)
PYEOF

echo "== M11 compute emitter (compute_emit.c) against a transcription of Mesa's fd5_launch_grid"
m11cache=$out/OceanMetal.bundle/ocean-shaders.cache
[ -f "$m11cache" ] || m11cache=$re_root/build/metalsh/ocean-shaders.cache
OM_SHADER_CACHE=$m11cache python3 -I "$here/m11-check.py" --build "$re_root/build" || fail=1

echo "== constexpr samplers: AIR decoding, cache records, sampler words / border colours against a5xx.xml (check-csamp.py)"
python3 -I "$here/../metalsh/check-csamp.py" --apple "$re_root/build/metalre-sh" --cache "$m11cache" \
	--mesa "$re_root/build/mesa" || fail=1

echo "== [[vertex_id]]: zero-based register + vtxid_base driver param (tools/metalsh/emit-test.c vtxid)"
vtmp=$(mktemp -d)
if cc -std=c11 -O1 -Wall -Wextra -Werror -Wno-unused-parameter -I "$here/../metalsh" "$here/../metalsh/emit-test.c" \
	"$here/../metalsh/ocean_a5xx_emit.c" -o "$vtmp/emit-test"; then
	vout=$("$vtmp/emit-test" "$m11cache" vtxid 2>/dev/null)
	echo "$vout" | grep WRONG || true
	vlast=$(echo "$vout" | tail -1)
	echo "  $vlast"
	if [[ $vlast =~ ^vtxid:\ ([0-9]+)\ of\ ([0-9]+) ]] && [ "${BASH_REMATCH[1]}" = "${BASH_REMATCH[2]}" ]; then
		:
	else
		fail=1
	fi
else
	echo "  emit-test did not build"
	fail=1
fi
rm -rf "$vtmp"

echo "== IOSurface planes (om_surfplan.h, surf-host.c): CoreAnimation's plane formats, import / copy / repack, TEX_CONST words per format and plane"
stmp=$(mktemp -d)
if cc -std=c11 -O1 -Wall -Wextra -Werror -I "$here" -I "$here/../metalsh" "$here/surf-host.c" \
	"$here/../metalsh/ocean_a5xx_emit.c" -o "$stmp/surf-host"; then
	"$stmp/surf-host" || fail=1
else
	echo "  surf-host did not build"
	fail=1
fi
rm -rf "$stmp"

echo "== pooled / inline command buffer memory: job.seg (seg_inline) and the IB stream (cb_stream) freed only by their helpers"
# boot 101: the completion thread free()d the inline segment list and libmalloc aborted the process
bad_free=$(grep -nE 'free\([^)]*(seg|->dw)\)' "$here/cmdbuf.c" "$here/objects.c" "$here/render.c" "$here/events.c" |
	grep -v 'cb_segs_free\|free(c->job.seg);\|free(dw);' || true)
if [ -n "$bad_free" ]; then
	echo "  FAILED: a direct free of a pooled or inline buffer:"
	echo "$bad_free" | sed 's/^/    /'
	fail=1
else
	echo "  ok: job.seg only through cb_segs_free, command streams only through cb_stream_put"
fi

echo "== M10 command buffer scheduler, SUBMIT2 lists, IB ring and robustness (m10core.c) against a mock of SUBMIT_ASYNC / SUBMIT2 / WAIT (aborts, timeouts, ENOMEM, device lost)"
m10tmp=$(mktemp -d)
if cc -O1 -Wall -Wextra -Werror -I "$here" "$here/m10-host.c" "$here/m10core.c" -o "$m10tmp/m10-host"; then
	"$m10tmp/m10-host" || fail=1
else
	echo "  m10-host did not build"
	fail=1
fi
rm -rf "$m10tmp"

echo "== growable command streams (m10core.c, cs-host.c): frames of 80 / 500 / 1500 draws and 200+ imported textures in chunks, passes across chunk ends, SUBMIT2 lists beyond OGPU_MAXRES"
cstmp=$(mktemp -d)
if cc -O1 -Wall -Wextra -Werror -I "$here" "$here/cs-host.c" "$here/m10core.c" -o "$cstmp/cs-host"; then
	"$cstmp/cs-host" || fail=1
else
	echo "  cs-host did not build"
	fail=1
fi
rm -rf "$cstmp"

echo "== long run (omlife.c + m10core.c, life-host.c): 100000 CoreAnimation-like frames against a mock kernel with its limits (256 handles, 128 MB, VA window, deferred frees), surface churn, hangs, memory warnings, re-opens"
lhtmp=$(mktemp -d)
if cc -O1 -Wall -Wextra -Werror -I "$here" "$here/life-host.c" "$here/omlife.c" "$here/m10core.c" -o "$lhtmp/life-host"; then
	"$lhtmp/life-host" 100000 || fail=1
else
	echo "  life-host did not build"
	fail=1
fi
rm -rf "$lhtmp"

echo "== events (evcore.c): waiters and held commits of encodeWaitForEvent: (docs/metal-cametallayer.md)"
evtmp=$(mktemp -d)
if cc -O1 -Wall -Wextra -Werror -I "$here" "$here/ev-host.c" "$here/evcore.c" -o "$evtmp/ev-host"; then
	"$evtmp/ev-host" || fail=1
else
	echo "  ev-host did not build"
	fail=1
fi
rm -rf "$evtmp"

echo "== small-resource slabs (om_slab.h, slab-host.c): ranges never overlap, slab handles freed once and only empty"
sltmp=$(mktemp -d)
if cc -O1 -Wall -Wextra -Werror -I "$here" "$here/slab-host.c" -o "$sltmp/slab-host"; then
	"$sltmp/slab-host" || fail=1
else
	echo "  slab-host did not build"
	fail=1
fi
rm -rf "$sltmp"

echo "== command buffer handler lists (om_hlist.h, hlist-host.c): any number of scheduled / completed handlers, in order"
hltmp=$(mktemp -d)
if cc -O1 -Wall -Wextra -Werror -I "$here" "$here/hlist-host.c" -o "$hltmp/hlist-host"; then
	"$hltmp/hlist-host" || fail=1
else
	echo "  hlist-host did not build"
	fail=1
fi
rm -rf "$hltmp"

echo "== blit copies on the 2D engine (om_blit2d.h, blit2d-host.c; offsets against a5xx.xml, b2d-check.py)"
b2tmp=$(mktemp -d)
if cc -O1 -Wall -Wextra -Werror -I "$here" "$here/blit2d-host.c" -o "$b2tmp/blit2d-host"; then
	"$b2tmp/blit2d-host" || fail=1
else
	echo "  blit2d-host did not build"
	fail=1
fi
rm -rf "$b2tmp"
python3 -I "$here/b2d-check.py" "$re_root/build/mesa" || fail=1

echo "== tiled copies of static textures (om_tl.h, tl-host.c): never sampled stale in any commit / write order, layout, TEX_CONST words"
tltmp=$(mktemp -d)
if cc -std=c11 -O1 -Wall -Wextra -Werror -I "$here" -I "$here/../metalsh" "$here/tl-host.c" "$here/../metalsh/ocean_a5xx_emit.c" \
	-o "$tltmp/tl-host"; then
	"$tltmp/tl-host" || fail=1
else
	echo "  tl-host did not build"
	fail=1
fi
rm -rf "$tltmp"

echo "== GMEM render passes (gmem.c, gmem-host.c; gmem_regs.h against a5xx.xml, docs/metal-gmem.md)"
gmtmp=$(mktemp -d)
if [ -f "$re_root/build/mesa/src/freedreno/registers/adreno/a5xx.xml" ]; then
	python3 -I "$here/../metalsh/gen-a5xx-regs.py" "$re_root/build/mesa" "$gmtmp/gmem_regs.h" "$here/gmem.c" >/dev/null &&
		cmp -s "$gmtmp/gmem_regs.h" "$here/gmem_regs.h" && echo "  gmem_regs.h: matches gen-a5xx-regs.py output for gmem.c" ||
		{ echo "  gmem_regs.h: DIFFERS from gen-a5xx-regs.py output for gmem.c (or a name not in a5xx.xml)"; fail=1; }
else
	echo "  (no build/mesa: gmem_regs.h not regenerated)"
fi
if cc -std=c11 -O1 -Wall -Wextra -Werror -I "$here" -I "$here/../metalsh" "$here/gmem-host.c" "$here/gmem.c" \
	"$here/../metalsh/ocean_a5xx_emit.c" -o "$gmtmp/gmem-host"; then
	"$gmtmp/gmem-host" || fail=1
else
	echo "  gmem-host did not build"
	fail=1
fi
rm -rf "$gmtmp"

echo "== crash guard decision (om_guard.c og_decide, guard-host.c)"
gtmp=$(mktemp -d)
if cc -O1 -Wall -Wextra -Werror -Wno-unused-function -I "$here" "$here/guard-host.c" -o "$gtmp/guard-host"; then
	"$gtmp/guard-host" || fail=1
else
	echo "  guard-host did not build"
	fail=1
fi
rm -rf "$gtmp"

echo "== CoreAnimation limits word fix (om_calimits.h, calimits-host.c): only CA's call site, only 0x1/0x4/0x8"
cltmp=$(mktemp -d)
if cc -O1 -Wall -Wextra -Werror -I "$here" "$here/calimits-host.c" -o "$cltmp/calimits-host"; then
	"$cltmp/calimits-host" || fail=1
else
	echo "  calimits-host did not build"
	fail=1
fi
rm -rf "$cltmp"

echo "== om_note bookkeeping (notecore.h) against the old om_note: same log decisions, dladdr once per return address (note-host.c)"
ntmp=$(mktemp -d)
if cc -O1 -Wall -Wextra -Werror -I "$here" "$here/note-host.c" -o "$ntmp/note-host"; then
	"$ntmp/note-host" || fail=1
else
	echo "  note-host did not build"
	fail=1
fi
rm -rf "$ntmp"

echo "== per-process gate matching (om_gate.c, gate-host.c)"
gatetmp=$(mktemp -d)
if cc -O1 -Wall -Wextra -Werror -I "$here" "$here/gate-host.c" -o "$gatetmp/gate-host"; then
	"$gatetmp/gate-host" || fail=1
else
	echo "  gate-host did not build"
	fail=1
fi
rm -rf "$gatetmp"

echo "== mtl-app signature: code hashes, requirements and entitlements blobs (sign-ents.py --verify)"
python3 -I "$here/sign-ents.py" --verify "$app" "$here/mtl-app.entitlements" || fail=1

echo "== function-constant digests (library.c om_fc_add) for CoreAnimation's constant sets against the shader cache"
fccache=${OM_SHADER_CACHE:-$re_root/build/metalsh/ocean-shaders.cache}
fclib=$re_root/build/metalre-sh/QuartzCore-default.metallib
if [ -f "$fccache" ] && [ -f "$fccache.ca-variants" ] && [ -f "$fclib" ]; then
	fctmp=$(mktemp -d)
	if cc -O1 -Wall -Wextra -Werror -DOM_FC_HOST -I "$here" -I "$here/../metalsh" "$here/fc-host.c" \
		"$here/library.c" "$here/m8core.c" "$here/../metalsh/ocean_a5xx_emit.c" -o "$fctmp/fc-host"; then
		"$fctmp/fc-host" "$fccache" "$fclib" "$fccache.ca-variants" | tail -3 || fail=1
		echo "== function-constant misses: generic fallback (om_fc_fallback), miss log, tools/metalsh/fc-misses.py"
		if "$fctmp/fc-host" --miss "$fccache" "$fclib" "$fccache.ca-variants" "$fctmp/misses.txt"; then
			# a console-style line of a set the cache has: parsed after "fc-miss: ", then excluded
			echo "oceanmetal[1 backboardd]: fc-miss: $(grep -m1 '^fixed_frag_lph_cph' "$fccache.ca-variants" |
				cut -d'#' -f1) # fc-miss digest=0000000000000000 test proc=backboardd" >>"$fctmp/misses.txt"
			# mtl-probe's deliberate misses (its generic-fallback test) stay out of the next cache
			echo "oceanmetal[2 mtl-probe]: fc-miss: fixed_frag_lph_cph fc_noise_width:uchar=5 # fc-miss" \
				"digest=0000000000000001 fallback=generic-entry-1 proc=mtl-probe" >>"$fctmp/misses.txt"
			if python3 -I "$here/../metalsh/fc-misses.py" -o "$fctmp/misses.variants" \
				--exclude "$fccache.ca-variants" --check "$fclib" "$fctmp/misses.txt" &&
				[ "$(grep -c '^fixed_frag' "$fctmp/misses.variants")" = 2 ]; then
				echo "fc-misses.py: 3 logged misses -> 2 new sets (mtl-probe's line left out), digests as mkcache.py computes them: ok"
			else
				echo "fc-misses.py: FAILED"
				fail=1
			fi
		else
			fail=1
		fi
	else
		echo "  fc-host did not build"
		fail=1
	fi
	rm -rf "$fctmp"
else
	echo "  (no shader cache with CoreAnimation variants, or no QuartzCore default.metallib: skipped)"
fi

if [ -f "$out/OceanMetal.bundle/ocean-shaders.cache" ]; then
	echo "== bundle shader cache: $(stat -c %s "$out/OceanMetal.bundle/ocean-shaders.cache") bytes"
else
	echo "== bundle shader cache: none (build/metalsh/ocean-shaders.cache missing at build time)"
fi

echo "== constructor (__init_offsets -> function)"
off=$(llvm-objdump --macho --full-contents -j __init_offsets "$bundle" | awk '/^[0-9a-f]+\t/ && !d {print $2; d=1}')
addr=$(printf '%x' $((0x$off)))
sym=$(llvm-nm -m "$bundle" | awk -v a="$(printf '%016x' $((0x$off)))" '$1==a && /__text/ && !d {print $NF; d=1}')
echo "  init offset 0x$addr = $sym"
llvm-objdump --macho -d --no-show-raw-insn "$bundle" | awk -v s="$sym:" '$0==s{p=1} p&&/^_/&&$0!=s{exit} p' | head -40 || true
echo "  ..."
exit $fail
