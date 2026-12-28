#!/usr/bin/env python3
"""Symbolicate the kernel's CRASH lines (osfmk/kern/exception.c sweet_crash_log) against
the dyld shared cache.

    ocean-symbolicate.py LOG [PROCESS] [--table=A2S.txt] [--cache=DIR]

LOG is a live log (device-info/logs/live-*.txt). Every "CRASH name[pid] ... slide S"
header starts a crash; its "pc/lr" and "bt" lines are symbolicated with that slide
(unslid = address - slide). Identical backtraces are printed once with a count. PROCESS limits the output to one p_comm (16 characters, as the kernel prints it).

A2S.txt is a sorted "hexaddr name" table of the cache's symbols (default
build/dyld/a2s.txt). Make it once from ipsw's address-to-symbol cache
(build/dyld/a2s.cache, a Go gob of map[uint64]string) with a few lines of Go:
gob-decode the map, sort the keys, print "%x %s". DIR is the extracted cache
(default build/dyld/20H392__iPhone10,3_6); its header gives the image of each
address. Both stay in build/ (Apple data, never committed).

Addresses outside the cache (the main binary: mh in the header line) are printed as
"main+0xOFF".

SPDX-License-Identifier: MIT
"""
import bisect
import glob
import os
import re
import struct
import sys
from collections import Counter

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def cache_images(d):
    files = sorted(f for f in glob.glob(os.path.join(d, 'dyld_shared_cache_arm64*'))
                   if not f.endswith('.symbols'))
    if not files:
        return []
    with open(files[0], 'rb') as f:
        h = f.read(0x400)
        if h[:4] != b'dyld':
            return []
        off, count = struct.unpack_from('<II', h, 0x1c0)
        f.seek(off)
        info = f.read(count * 32)
        out = []
        for i in range(count):
            addr, _, _, path_off, _ = struct.unpack_from('<QQQII', info, i * 32)
            f.seek(path_off)
            out.append((addr, f.read(300).split(b'\0')[0].decode()))
    return sorted(out)


def load_table(path, wanted):
    """Best symbol <= each wanted address, in one pass over the table."""
    want = sorted(set(wanted))
    best = {a: None for a in want}
    with open(path) as f:
        for line in f:
            sp = line.find(' ')
            try:
                v = int(line[:sp], 16)
            except ValueError:
                continue
            i = bisect.bisect_left(want, v)
            # every wanted address >= v may take v; the table is sorted, so the last wins
            for a in want[i:i + 64]:
                if a - v > 0x100000:
                    break
                best[a] = (v, line[sp + 1:].strip())
    return best


def main(argv):
    args = [a for a in argv if not a.startswith('--')]
    opts = dict(a[2:].split('=', 1) if '=' in a else (a[2:], '1') for a in argv if a.startswith('--'))
    if not args:
        sys.exit(__doc__)
    log = args[0]
    only = args[1] if len(args) > 1 else None
    table = opts.get('table', os.path.join(ROOT, 'build/dyld/a2s.txt'))
    cdir = opts.get('cache', os.path.join(ROOT, 'build/dyld/20H392__iPhone10,3_6'))

    crashes = []
    cur = None
    for line in open(log, errors='replace'):
        m = re.match(r'CRASH (.{1,16}?)\[(\d+)\] sig (\d+) .* slide (0x[0-9a-f]+) mh (0x[0-9a-f]+)', line)
        if m:
            cur = dict(name=m.group(1), pid=int(m.group(2)), sig=int(m.group(3)),
                       slide=int(m.group(4), 16), mh=int(m.group(5), 16), addrs=[], reason='')
            crashes.append(cur)
            continue
        if cur is None:
            continue
        m = re.match(r'CRASH (.{1,16}?) pc (0x[0-9a-f]+) lr (0x[0-9a-f]+)', line)
        if m and m.group(1) == cur['name']:
            cur['addrs'][:0] = [int(m.group(2), 16), int(m.group(3), 16)]
            continue
        m = re.match(r'CRASH (.{1,16}?) bt((?: 0x[0-9a-f]+)*)', line)
        if m and m.group(1) == cur['name']:
            cur['addrs'] += [int(x, 16) for x in m.group(2).split()]
            continue
        m = re.match(r'CRASH (.{1,16}?) reason (.*)', line)
        if m and m.group(1) == cur['name']:
            cur['reason'] = m.group(2).strip()
    if only:
        crashes = [c for c in crashes if c['name'] == only]
    if not crashes:
        sys.exit('no CRASH lines' + (f' for {only}' if only else ''))

    imgs = cache_images(cdir)
    img_addrs = [a for a, _ in imgs]
    cache_lo = img_addrs[0] if imgs else 0
    wanted = [a - c['slide'] for c in crashes for a in c['addrs'] if a - c['slide'] >= cache_lo]
    best = load_table(table, wanted) if os.path.exists(table) else {}

    def sym(a, c):
        u = a - c['slide']
        if imgs and u >= cache_lo:
            i = bisect.bisect_right(img_addrs, u) - 1
            image = imgs[i][1].rsplit('/', 1)[-1] if i >= 0 else '?'
            b = best.get(u)
            name = f'{b[1]} +0x{u - b[0]:x}' if b else '?'
            return f'0x{u:x}  {image:28s} {name}'
        return f'main+0x{a - c["mh"]:x}'

    groups = Counter()
    first = {}
    for c in crashes:
        key = (c['name'], c['sig'], tuple(a - c['slide'] for a in c['addrs']), c['reason'])
        groups[key] += 1
        first.setdefault(key, c)
    for key, n in groups.items():
        c = first[key]
        print(f"== {c['name']} sig {c['sig']} x{n}  (first pid {c['pid']}, slide 0x{c['slide']:x}) reason {c['reason']}")
        for i, a in enumerate(c['addrs']):
            tag = 'pc' if i == 0 else 'lr' if i == 1 else f'{i - 2:2d}'
            print(f'  {tag:>2}  {sym(a, c)}')


if __name__ == '__main__':
    main(sys.argv[1:])
