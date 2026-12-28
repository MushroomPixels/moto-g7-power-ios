#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline checks of the A5xx state emitter (tools/metalsh/ocean_a5xx_emit.c).

    python3 -I tools/metalsh/check-emit.py [CACHE]

1. Builds build/metalsh/emit-test (host C) and regenerates ocean_a5xx_regs.h
   (every register / field / enum name of the emitter checked against Mesa's
   a5xx.xml).
2. Runs tools/oceangpu/gen-pipe.py (M7) into build/metalsh/emit-check/ and
   requires the emitter, fed from the AOT cache, to reproduce both M7 streams
   (grad, tex) dword for dword and relocation for relocation (OA5_COMPAT_* on).
3. Prints the register-level differences of the Mesa-faithful variant
   (no compat flags) against gen-pipe.
4. Emits a full stream for every cached fragment function paired with a
   cached vertex function that writes its varyings, and re-parses each with
   gen-pipe's XML-checked decoder (packet parity, every register named in
   a5xx.xml). Constexpr samplers come from the cache records.
5. Every vertex function that reads [[vertex_id]] (zero-based register + the
   vtxid_base driver param): a draw with vertexStart 6 and an indexed draw with
   baseVertex 9 load 6 / 9 into its constants, REGID4VTX is set.
"""
import importlib.util
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
MESA = os.path.join(REPO, 'build/mesa')
OUT = os.path.join(REPO, 'build/metalsh/emit-check')
TEST = os.path.join(REPO, 'build/metalsh/emit-test')


def run(args, **kw):
    p = subprocess.run(args, capture_output=True, text=True, **kw)
    if p.returncode:
        sys.exit(f'{" ".join(args)} failed:\n{p.stdout}{p.stderr}')
    return p.stdout


def parse_test(text):
    """emit-test output; relocated dwords hold (0 + offset) | orv there, gen-pipe keeps
    only orv in-band (the offset is in its table): check, then normalise to orv"""
    dw, rel = [], []
    for ln in text.splitlines():
        if ln.startswith('dw '):
            dw.append(int(ln[3:], 16))
        elif ln.startswith('reloc '):
            i, bo, hi, off, orv = ln.split()[1:]
            rel.append((int(i), int(bo), int(hi), int(off, 16), int(orv, 16)))
    for i, bo, hi, off, orv in rel:
        want = ((off >> 32) if hi else (off & 0xffffffff)) | orv
        if dw[i] != want:
            sys.exit(f'emit-test: dword {i} = {dw[i]:#x}, relocation says {want:#x}')
        dw[i] = orv
    return dw, rel


def parse_header(path, name):
    h = open(path).read()
    m = re.search(rf'm7_{name}_stream\[\d+\] = \{{(.*?)\}};', h, re.S)
    words = [int(x, 16) for x in re.findall(r'0x([0-9a-f]+)', m[1])]
    m = re.search(rf'm7_{name}_relocs\[\d+\] = \{{(.*?)\n\}};', h, re.S)
    rel = [tuple(int(x, 0) for x in t) for t in re.findall(r'\{ (\d+), (\d+), (\d+), (0x[0-9a-f]+), (0x[0-9a-f]+) \}', m[1])]
    return words, rel


def regs(db, words):
    """dword stream -> list of (register name, value) for pkt4 writes, packet names for pkt7"""
    byoff = {}
    for name, (off, node) in db.regs.items():
        byoff.setdefault(off, name)
    out, i = [], 0
    while i < len(words):
        h = words[i]
        if h >> 28 == 4:
            n, reg = h & 0x7f, (h >> 8) & 0x3ffff
            for k in range(n):
                out.append((byoff.get(reg + k, hex(reg + k)), words[i + 1 + k]))
            i += 1 + n
        else:
            n = h & 0x3fff
            out.append((f'pkt7 {(h >> 16) & 0x7f:#x}', tuple(words[i + 1:i + 1 + n])))
            i += 1 + n
    return out


def main():
    cache = sys.argv[1] if len(sys.argv) > 1 else os.path.join(REPO, 'build/metalsh/ocean-shaders.cache')
    run([sys.executable, '-I', os.path.join(HERE, 'gen-a5xx-regs.py'), MESA, os.path.join(HERE, 'ocean_a5xx_regs.h'),
         os.path.join(HERE, 'ocean_a5xx_emit.c')])
    run(['cc', '-std=c11', '-O1', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-o', TEST,
         os.path.join(HERE, 'emit-test.c'), os.path.join(HERE, 'ocean_a5xx_emit.c')])
    os.makedirs(OUT, exist_ok=True)
    run([sys.executable, '-I', os.path.join(REPO, 'tools/oceangpu/gen-pipe.py'), MESA,
         os.path.join(REPO, 'build/oceangpu/m7/sh'), OUT])
    spec = importlib.util.spec_from_file_location('genpipe', os.path.join(REPO, 'tools/oceangpu/gen-pipe.py'))
    gp = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(gp)
    db = gp.Db(MESA)
    ok = True
    for pipe in ('grad', 'tex'):
        want_w, want_r = parse_header(os.path.join(OUT, 'ogpu_pipe.h'), pipe)
        got_w, got_r = parse_test(run([TEST, cache, 'm7', pipe]))
        same = want_w == got_w and sorted(want_r) == sorted(got_r)
        print(f'M7 {pipe}: gen-pipe {len(want_w)} dwords / {len(want_r)} relocs, emitter {len(got_w)} / {len(got_r)}: '
              f'{"IDENTICAL" if same else "DIFFERENT"}')
        if not same:
            ok = False
            a, b = regs(db, want_w), regs(db, got_w)
            for k, (x, y) in enumerate(zip(a, b)):
                if x != y:
                    print(f'  first difference at write {k}: gen-pipe {x} emitter {y}')
                    break
        gp.dump(db, got_w, [r for r in got_r], os.path.join(OUT, f'{pipe}.emitter.dump'))
        mesa_w, _ = parse_test(run([TEST, cache, 'm7mesa', pipe]))
        a, b = regs(db, want_w), regs(db, mesa_w)
        diffs = [(x, y) for x, y in zip(a, b) if x != y]
        print(f'  Mesa-faithful variant differs from gen-pipe in {len(diffs)} register writes:')
        for x, y in diffs:
            print(f'    {x[0]}: gen-pipe {x[1]:#010x} -> Mesa {y[1]:#010x}' if isinstance(x[1], int) else f'    {x} -> {y}')
    text = run([TEST, cache, 'pairs'])
    n, pairs = 0, []
    cur = None
    for ln in text.splitlines():
        if ln.startswith('pair '):
            cur = [ln, []]
            pairs.append(cur)
        elif ln.startswith('dw ') and cur:
            cur[1].append(int(ln[3:], 16))
        elif ln.startswith(('skip', 'reject', 'error')):
            print('  ' + ln)
    for hdr, words in pairs:
        gp.dump(db, words, [], os.path.join(OUT, 'pair.dump'))   # exits on a bad packet / unknown register
        n += 1
    print(f'pairs: {n} VS+FS streams emitted and re-parsed against a5xx.xml')
    text = run([TEST, cache, 'vtxid'])
    for ln in text.splitlines():
        if ln.startswith(('skip', 'reject', 'error')) or ln.endswith('WRONG'):
            print('  ' + ln)
    last = text.strip().splitlines()[-1] if text.strip() else 'vtxid: no output'
    print(last)
    m = re.match(r'vtxid: (\d+) of (\d+) ', last)
    ok &= bool(m) and m.group(1) == m.group(2)
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
