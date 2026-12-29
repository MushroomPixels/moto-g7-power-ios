#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Turn OceanMetal's function-constant cache misses into a variants file for
the next tools/metalsh/mkcache.py run (docs/metal-ca-variants.md section 8).

    python3 -I tools/metalsh/fc-misses.py [-o OUT] [--exclude VARIANTS]... [--check METALLIB] [--keep-probe] LOG...

LOG is the miss file the driver appends to (/private/var/tmp/oceanmetal-fc-misses.txt
on the phone, or $OCEANMETAL_FC_MISS_LOG), or a console/boot log: every line that holds
"fc-miss: " is cut after it, so the "oceanmetal[pid name]: fc-miss: ..." lines of
/dev/console work as they are. "-" reads stdin. A miss line is a variants line plus a
comment:

    fixed_frag_lph_cph fc_attachment_count:uchar=1 ...  # fc-miss digest=<16 hex> <outcome> proc=<name>

The sets are deduplicated (by function and constant values; the processes and outcomes
of the repeats are kept in the comment), sets already in an --exclude file (for example
build/metalsh/ocean-shaders.cache.ca-variants) are dropped, and the rest is written
sorted to OUT (default stdout), ready for mkcache.py --variants OUT.

Lines from mtl-probe (proc=mtl-probe) are left out unless --keep-probe is given: the probe
makes misses on purpose (its generic-fallback test) and they must stay misses. Boots 141-150
ran that test against a cached shader because its set reached the cache this way.

--check METALLIB resolves every set against that metallib's CNST tables with
mkcache.py's own parser (parse_variant_line, resolve_variant, fc_digest) and fails
unless it gives the digest the driver logged, so the next cache will hold exactly
the entry that was missing.
"""
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

KV = re.compile(r'^([A-Za-z_][A-Za-z0-9_]*|\d+)(:[a-z]+[0-9]?)?=(0x[0-9a-fA-F]+|\d+)$')


def parse(line):
    """miss line -> (function, ((key, value), ...) sorted, [type tokens], comment) or None"""
    if 'fc-miss: ' in line:
        line = line.split('fc-miss: ', 1)[1]
    body, _, comment = line.partition('#')
    tok = body.split()
    if len(tok) < 2 or not re.match(r'^[A-Za-z_][A-Za-z0-9_]*$', tok[0]):
        return None
    kvs, toks = [], []
    for t in tok[1:]:
        m = KV.match(t)
        if not m:
            return None
        kvs.append((m[1], int(m[3], 0) & 0xffffffff))
        toks.append(t)
    return tok[0], tuple(sorted(kvs)), toks, comment.strip()


def key_of(fn, kvs):
    return fn, kvs


def main(argv):
    out, excl, check, logs, keep_probe = None, [], None, [], False
    i = 1
    while i < len(argv):
        a = argv[i]
        if a == '-o':
            out, i = argv[i + 1], i + 2
        elif a == '--exclude':
            excl.append(argv[i + 1])
            i += 2
        elif a == '--keep-probe':
            keep_probe, i = True, i + 1
        elif a == '--check':
            check, i = argv[i + 1], i + 2
        elif a in ('-h', '--help'):
            print(__doc__)
            return 0
        else:
            logs.append(a)
            i += 1
    if not logs:
        print(__doc__, file=sys.stderr)
        return 2
    have = set()
    for p in excl:
        for ln in open(p):
            r = parse(ln)
            if r:
                have.add(key_of(r[0], r[1]))
    sets, order = {}, []
    nlines = nprobe = 0
    for p in logs:
        f = sys.stdin if p == '-' else open(p, errors='replace')
        for ln in f:
            if 'fc-miss' not in ln:
                continue
            r = parse(ln)
            if not r:
                continue
            nlines += 1
            fn, kvs, toks, comment = r
            k = key_of(fn, kvs)
            m = re.search(r'digest=([0-9a-f]{16})', comment)
            proc = re.search(r'proc=(\S+)', comment)
            if proc and proc[1] == 'mtl-probe' and not keep_probe:
                nprobe += 1
                continue
            outcome = re.sub(r'\s*(digest=\S+|proc=\S+|fc-miss)\s*', ' ', comment).strip()
            if k not in sets:
                sets[k] = dict(fn=fn, toks=sorted(toks, key=lambda t: t.split(':')[0].split('=')[0]),
                               digest=m[1] if m else None, procs=set(), outcomes=set(), n=0)
                order.append(k)
            s = sets[k]
            s['n'] += 1
            if proc:
                s['procs'].add(proc[1])
            if outcome:
                s['outcomes'].add(outcome)
    new = [k for k in sorted(order) if k not in have]
    bad = 0
    if check:
        import metallib
        import mkcache
        _, h = metallib.parse(check)
        fns = {}
        for f in h['functions']:
            fns.setdefault(f['NAME'], f)
        for k in new:
            s = sets[k]
            v = mkcache.parse_variant_line(s['fn'] + ' ' + ' '.join(s['toks']), 'fc-misses')
            f = fns.get(v[0])
            fcs = mkcache.resolve_variant(f, v[1]) if f else None
            d = f'{mkcache.fc_digest(fcs):016x}' if fcs is not None else None
            if d is None or (s['digest'] and d != s['digest']):
                print(f'fc-misses: {s["fn"]} digest {s["digest"]}: mkcache.py resolves it to {d}', file=sys.stderr)
                bad += 1
    lines = [f'# OceanMetal function-constant cache misses ({len(new)} sets) from {", ".join(logs)}\n']
    for k in new:
        s = sets[k]
        info = [f'fc-miss digest={s["digest"]}' if s['digest'] else 'fc-miss']
        info.append(f'seen {s["n"]}x')
        if s['procs']:
            info.append('procs=' + ','.join(sorted(s['procs'])))
        if s['outcomes']:
            info.append('; '.join(sorted(s['outcomes'])))
        lines.append(f'{s["fn"]} {" ".join(s["toks"])}  # {" ".join(info)}\n')
    if out:
        open(out, 'w').write(''.join(lines))
    else:
        sys.stdout.write(''.join(lines))
    print(f'fc-misses: {nlines} miss lines, {len(sets)} distinct sets, {len(sets) - len(new)} already in '
          f'{len(excl)} exclude file(s), {len(new)} written{" to " + out if out else ""}'
          f'{f", {nprobe} mtl-probe lines left out (--keep-probe)" if nprobe else ""}'
          f'{f", {len(new) - bad} digests checked against " + os.path.basename(check) if check else ""}',
          file=sys.stderr)
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
