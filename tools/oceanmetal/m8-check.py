#!/usr/bin/env python3
"""Offline check of OceanMetal's M8 draw path against tools/oceangpu/gen-pipe.py (M7).

    python3 -I tools/oceanmetal/m8-check.py [--build DIR]      (default: the repository's build/)

Needs, in DIR (all made on the PC, none committed):
  metalsh/ocean-shaders.cache                      tools/metalsh/mkcache.py
  metalre-sh/pl/iOSRoot/System/Library/Frameworks/QuartzCore.framework/default.pipelinelib/functions
  mesa/src/freedreno/registers/adreno/a5xx.xml     Mesa checkout (gen-pipe.py's register database)
  oceangpu/m7/sh/                                  tools/oceangpu/build-m7.sh (air2ir3 output for gen-pipe.py)
and skips (exit 0) when one is missing.

1. Builds m8-host.c + m8core.c + tools/metalsh/ocean_a5xx_emit.c for the host.
2. Runs gen-pipe.py (read only, into a temporary directory) for the M7 streams.
3. For grad and tex: m8-host cuts the pipelinelib metallibs out of the LPPM
   container as mtl-probe does, binds the functions to cache entries by HASH
   as the driver does, and emits the draw for the probe's Metal calls. The
   stream must equal gen-pipe's dword for dword and relocation for
   relocation (no set*Bytes arena address may appear: those buffers are
   pushed in-band). The driver's default state (FS thread size from the
   cache entry, FOUR_QUADS for double-threadsize code) must differ from it
   only in HLSQ_CONTROL_0_REG.FSTHREADSIZE and SP_FS_CTRL_REG0.THREADSIZE;
   the Mesa-faithful variant (OCEANMETAL_MESA_STATE=1) is listed as
   register differences.
4. Re-parses the driver's streams with gen-pipe's XML-checked decoder.

SPDX-License-Identifier: MIT
"""
import importlib.util
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
FUNCTIONS = 'metalre-sh/pl/iOSRoot/System/Library/Frameworks/QuartzCore.framework/default.pipelinelib/functions'


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


def run(args):
    p = subprocess.run(args, capture_output=True, text=True)
    if p.returncode:
        sys.exit(f'{" ".join(args)} failed:\n{p.stdout}{p.stderr}')
    return p.stdout


def main():
    build = os.path.join(REPO, 'build')
    if len(sys.argv) > 2 and sys.argv[1] == '--build':
        build = os.path.abspath(sys.argv[2])
    cache = os.path.join(build, 'metalsh/ocean-shaders.cache')
    functions = os.path.join(build, FUNCTIONS)
    mesa = os.path.join(build, 'mesa')
    sh = os.path.join(build, 'oceangpu/m7/sh')
    for need in (cache, functions, os.path.join(mesa, 'src/freedreno/registers/adreno/a5xx.xml'), sh):
        if not os.path.exists(need):
            print(f'(no {need}: skipped the M8 stream check)')
            return 0
    ce = load('checkemit', os.path.join(REPO, 'tools/metalsh/check-emit.py'))
    gp = load('genpipe', os.path.join(REPO, 'tools/oceangpu/gen-pipe.py'))
    db = gp.Db(mesa)
    bad = 0
    with tempfile.TemporaryDirectory() as td:
        exe = os.path.join(td, 'm8-host')
        run(['cc', '-std=c11', '-O1', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
             '-I', HERE, '-I', os.path.join(REPO, 'tools/metalsh'), '-o', exe,
             os.path.join(HERE, 'm8-host.c'), os.path.join(HERE, 'm8core.c'),
             os.path.join(REPO, 'tools/metalsh/ocean_a5xx_emit.c')])
        run([sys.executable, '-I', os.path.join(REPO, 'tools/oceangpu/gen-pipe.py'), mesa, sh, td])
        for pipe in ('grad', 'tex'):
            want_w, want_r = ce.parse_header(os.path.join(td, 'ogpu_pipe.h'), pipe)
            out = run([exe, cache, functions, pipe])
            entry = next(ln for ln in out.splitlines() if ln.startswith('entry '))
            got_w, got_r = ce.parse_test(out)
            arena = [r for r in got_r if r[1] == 6]
            same = want_w == got_w and sorted(want_r) == sorted(got_r)
            print(f'M8 {pipe}: cache {entry}; gen-pipe {len(want_w)} dwords / {len(want_r)} relocs, '
                  f'driver (OCEANMETAL_FS_TWO_QUADS=1) {len(got_w)} / {len(got_r)}: '
                  f'{"IDENTICAL" if same and not arena else "DIFFERENT"}')
            if not same or arena:
                bad += 1
                a, b = ce.regs(db, want_w), ce.regs(db, got_w)
                diffs = [(x, y) for x, y in zip(a, b) if x != y]
                for x, y in diffs[:12]:
                    print(f'  gen-pipe {x} driver {y}')
                if len(a) != len(b):
                    print(f'  {len(a)} vs {len(b)} register writes')
                if arena:
                    print(f'  arena relocations: {arena}')
            gp.dump(db, got_w, got_r, os.path.join(td, f'{pipe}.m8.dump'))   # exits on a malformed packet
            # the driver's default state (render.c g_compat): gen-pipe's stream with the FS thread size
            # of the cache entry (FOUR_QUADS for OSC_F_DOUBLE_THREADSIZE, docs/metal-shader-perf.md 4);
            # OCEANMETAL_FS_TWO_QUADS=1 gives gen-pipe's stream (checked above)
            drv_w, drv_r = ce.parse_test(run([exe, cache, functions, pipe, 'driver']))
            a, b = ce.regs(db, want_w), ce.regs(db, drv_w)
            diffs = [(x, y) for x, y in zip(a, b) if x != y]
            allowed = {'HLSQ_CONTROL_0_REG': 0x1, 'SP_FS_CTRL_REG0': 0x8}   # FSTHREADSIZE, THREADSIZE
            thr = len(a) == len(b) and len(drv_w) == len(want_w) and sorted(drv_r) == sorted(want_r) and \
                all(x[0] == y[0] and x[0] in allowed and x[1] ^ y[1] == allowed[x[0]] for x, y in diffs) and \
                len(diffs) in (0, 2)
            dl = ', '.join(f'{x[0]} {x[1]:#010x} -> {y[1]:#010x}' for x, y in diffs) or 'none'
            print(f'  driver default (FS thread size from the cache): {len(diffs)} register writes differ from '
                  f'gen-pipe ({dl}): {"only the thread size: ok" if thr else "UNEXPECTED"}')
            if not thr:
                bad += 1
            mesa_w, _ = ce.parse_test(run([exe, cache, functions, pipe, 'mesa']))
            a, b = ce.regs(db, want_w), ce.regs(db, mesa_w)
            diffs = [(x, y) for x, y in zip(a, b) if x != y]
            print(f'  OCEANMETAL_MESA_STATE=1 variant: {len(diffs)} register writes differ from gen-pipe:')
            for x, y in diffs:
                print(f'    {x[0]}: gen-pipe {x[1]:#010x} -> Mesa {y[1]:#010x}' if isinstance(x[1], int)
                      else f'    {x} -> {y}')
        # render.c's multi-draw path: prebaked program, draws continuing the pass (m8-host.c "pass")
        p = subprocess.run([exe, cache, functions, 'pass'], capture_output=True, text=True)
        for ln in p.stdout.splitlines():
            print(f'  {ln}' if ln.startswith('pass ') else ln)
        if p.returncode or not p.stdout.rstrip().endswith('pass: ok'):
            print(p.stderr, end='')
            bad += 1
        # render.c OCEANMETAL_EMIT_SCRATCH: a draw emitted into scratch and copied is the same stream
        p = subprocess.run([exe, cache, functions, 'bench', '200'], capture_output=True, text=True)
        for ln in p.stdout.splitlines():
            if ln.startswith('bench scratch'):
                print(f'  {ln}')
        if p.returncode or 'FAILED' in p.stdout:
            print(p.stdout + p.stderr, end='')
            bad += 1
    print('M8 stream check passed' if not bad else 'M8 stream check FAILED')
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
