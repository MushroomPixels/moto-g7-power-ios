#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Per-shader statistics of an air2ir3 / mkcache build (docs/metal-shader-perf.md).

    python3 -I tools/metalsh/shstats.py [--work DIR] [--variants FILE] [--base DIR]
                                        [--top N] [--all] [--csv OUT] [--fb [LABEL ...]]

Reads the per-function outputs mkcache.py leaves in its work directory
(default build/metalsh/cache-work: <lib>/<fn>[.fc<digest>].{asm,json}) and reports for
each: issue slots (instructions with (rptN) expanded), nops, (sy)/(ss) syncs, full and
half register footprint (vec4), the thread size the cache records, the A506 waves and
fibres in flight for TWO_QUADS / FOUR_QUADS, branches, ldc, texture and bary counts.

Ranking: the shaders backboardd runs for normal UI (docs/metal-ca-variants.md §5
table, the matching vertex sets, the generic fallback and a few non-uber helpers) come
first, labelled by their CoreAnimation spec. --base DIR adds before/after columns
against another work directory. Nothing here reads Apple data beyond the work files.

--fb (docs/60fps-plan.md section 13): which fragment shaders really read the render target
(framebuffer fetch). Every work file whose FS declares a [[color(n)]] argument
(hw.fb_fetch_tex) is classified with mkcache.py's fb_reads on its .asm: "reads" ones get the
driver's framebuffer-fetch barrier (CCU flush + WFI + UCHE invalidate + WFI, render.c), "never
reads" ones are cached with OSC_F_FB_UNREAD and draw without it. Prints the UI table's shaders,
any CoreAnimation labels given after --fb (as in the .ca-variants file, e.g. BpldA2Xhf/A1), and
the corpus counts.
"""
import json
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, HERE)

# A506 (Mesa freedreno_devices.py): threadsize_base 32, reg_size_vec4 64, max_waves 16,
# wave_granularity 1. Waves in flight = min(16, 64 / (regs * (2 if FOUR_QUADS))).
A506 = dict(threadsize=32, reg_vec4=64, max_waves=16, gran=1)

# what backboardd draws for normal UI, in rough order of pixels (docs/metal-ca-variants.md §5)
UI = [
    ('frag', 'TimgA2Xhf_Isrc/A1', 'image layer'),
    ('frag', 'A2Xhf/A1', 'colour fill / gradient mesh'),
    ('frag', 'TcimA2Xhf_Isrc/A1', 'image x opacity'),
    ('frag', 'TimgA2Xhf_Icir/A1', 'rounded corner (circle)'),
    ('frag', 'TimgA2Xhf_Isup/A1', 'continuous corner'),
    ('frag', 'TmuaA2Xhf_Isrc_Icir/A1', 'image x corner mask'),
    ('frag', 'TcimA2Xhf_Ialp/A1', 'A8 mask x colour'),
    ('frag', 'TlrpA2Xhf_Isrc_Isrc/A1', 'cross-fade'),
    ('frag', 'TcmaA2LlnXhf/A1', 'lines'),
    ('frag', 'TimgA2Xhf_IsrcN3Oc3mtc4/A1', 'colour-matched image'),
    ('frag', 'TcimA2Xhf_IsrcN3Oc3mtc4/A1', 'colour-matched image x opacity'),
    ('frag', 'generic-A1', 'generic fallback'),
    ('vert', ('fixed_vert_lph_spc', 0, 1, 0), 'VS 1 texcoord'),
    ('vert', ('fixed_vert_lph_spc', 0, 0, 0), 'VS colour only'),
    ('vert', ('fixed_vert_lph_spc', 0, 1, 1), 'VS 2 texcoords'),
    ('vert', ('fixed_vert_lph_spc', 1, 0, 0), 'VS lines'),
    ('vert', ('fixed_vert_lph_gen', 0, 0), 'VS generic'),
    ('plain', 'attachment_clear_frag_lph', 'clear'),
    ('plain', 'path_rect_frag_lph', 'path rect'),
    ('plain', 'downsample_blur_4_frag_lph', 'blur downsample'),
    ('plain', 'downsample_blur_vert_lph', 'blur VS'),
    ('plain', 'upsample_frag_lph', 'blur upsample'),
    ('plain', 'narrow_blur_11_frag_lph', 'blur 11 tap'),
    ('plain', 'variable_blur_frag_lph', 'variable blur'),
    # the rest of what backboardd compiled on boot 115 (device-info/logs/live-20261228-072639.txt
    # newFunction lines; docs/metal-ca-gpu-cost.md section 1)
    ('plain', 'downsample_4_frag_lph', 'blur x4 step'),
    ('plain', 'downsample_8_frag_lph', 'blur x8 step'),
    ('plain', 'narrow_blur_7_frag_lph', 'blur 7 tap'),
    ('plain', 'narrow_blur_15_frag_lph', 'blur 15 tap'),
    ('plain', 'narrow_blur_19_frag_lph', 'blur 19 tap'),
    ('plain', 'narrow_blur_23_frag_lph', 'blur 23 tap'),
    ('plain', 'narrow_blur_27_frag_lph', 'blur 27 tap'),
    ('plain', 'single_pass_blur_3_lph', 'small blur'),
    ('plain', 'p3_clamp_lph', 'P3 clamp'),
    ('plain', 'luma_boost_lph', 'luma boost'),
    ('plain', 'home_affordance_base_lph', 'home indicator'),
    ('plain', 'std_vert0_lph', 'std VS'),
    ('plain', 'std_vert1_lph', 'std VS 1 texcoord'),
    ('plain', 'path_blit_vert_lph', 'path blit VS'),
]

RPT = re.compile(r'\(rpt(\d)\)')
NOPN = re.compile(r'\(nop(\d)\)')


def asm_stats(path):
    s = dict(slots=0, lines=0, nops=0, sy=0, ss=0, br=0, ldc=0, tex=0, bary=0, half_alu=0, full_alu=0)
    for ln in open(path):
        ln = ln.strip()
        if not ln or ln.startswith(';') or re.match(r'^[A-Za-z_][\w.]*:$', ln):
            continue                  # comments and branch labels (l78:)
        body = re.sub(r'^(?:\([^)]*\)\s*)*', '', ln)
        op = body.split(None, 1)[0] if body else ''
        if op == 'end':
            s['lines'] += 1
            s['slots'] += 1
            break                     # the padding nops after end are not executed
        r = RPT.search(ln)
        n = 1 + (int(r[1]) if r else 0)
        s['lines'] += 1
        s['slots'] += n
        nn = NOPN.search(ln)          # (nopN) on cat2/cat3 adds N delay slots
        if op == 'nop':
            s['nops'] += n
        elif nn:
            s['nops'] += int(nn[1])
            s['slots'] += int(nn[1])
        s['sy'] += '(sy)' in ln
        s['ss'] += '(ss)' in ln
        if op.split('.')[0] in ('br', 'brac', 'brax', 'bany', 'ball', 'jump', 'call', 'ret', 'getone', 'shps',
                                'predt', 'predf', 'prede'):
            s['br'] += 1
        elif op.startswith('ldc'):
            s['ldc'] += 1
        elif op.split('.')[0] in ('sam', 'samb', 'saml', 'samgq', 'isam', 'isaml', 'isamm', 'getlod', 'gather4',
                                  'ldt', 'sampb'):   # noqa
            s['tex'] += 1
        elif op.startswith('bary'):
            s['bary'] += 1
        if op and op != 'nop' and not op.startswith(('sam', 'isam', 'ldc', 'bary', 'br', 'end', 'ld', 'st')):
            dst = body.split(None, 1)[1] if ' ' in body else ''
            if re.match(r'(?:\([^)]*\))*h[rc]', dst):
                s['half_alu'] += 1
            else:
                s['full_alu'] += 1
    return s


def occupancy(full, half, dbl):
    regs = full + (half + 1) // 2
    if regs == 0:
        return A506['max_waves'], A506['max_waves'] * A506['threadsize'] * (2 if dbl else 1)
    w = min(A506['max_waves'], A506['reg_vec4'] // (regs * (2 if dbl else 1)) * A506['gran'])
    return w, w * A506['threadsize'] * (2 if dbl else 1)


def entry_stats(work, rel, policy=True):
    j = json.load(open(os.path.join(work, rel + '.json')))
    s = asm_stats(os.path.join(work, rel + '.asm'))
    hw = j['hw']
    s['full'] = j['max_reg'] + 1
    s['half'] = hw['max_half_reg'] + 1
    # the thread size the cache records: mkcache's A506 policy (docs/metal-shader-perf.md §4),
    # or ir3's raw choice (what mkcache wrote before the policy) with policy=False
    import mkcache
    s['dbl'] = int(mkcache.a506_double_threadsize(j)) if policy else hw['double_threadsize']
    s['constlen'] = j['constlen']
    s['instrs'] = hw['instrs']
    s['stage'] = j['stage'][12:].lower()
    s['w1'], s['f1'] = occupancy(s['full'], s['half'], False)
    s['w2'], s['f2'] = occupancy(s['full'], s['half'], True)
    return s


def label_map(variants_path):
    """CoreAnimation label -> work-file stem, from the cache's .ca-variants file"""
    import metallib
    import mkcache
    _, h = metallib.parse(os.path.join(REPO, 'build/metalre-sh/QuartzCore-default.metallib'))
    fns = {f['NAME']: f for f in h['functions']}
    out = {}
    for ln in open(variants_path):
        if ln.startswith('#') or not ln.strip():
            continue
        label = ln.split('#', 1)[1].strip()
        fn, kvs = mkcache.parse_variant_line(ln, variants_path)
        fcs = mkcache.resolve_variant(fns[fn], kvs)
        stem = f'QuartzCore-default/{fn}.fc{mkcache.fc_digest(fcs):016x}'
        d = dict(kvs)
        out.setdefault(label.removeprefix('frag.'), stem)
        if fn.startswith('fixed_vert_lph_spc'):
            out[('fixed_vert_lph_spc', d['fc_vertex_layout'], d['fc_texcoord_count0'], d['fc_texcoord_count1'])] = stem
        if fn.startswith('fixed_vert_lph_gen'):
            out[('fixed_vert_lph_gen', d['fc_vertex_layout'], d['fc_base_color'])] = stem
    return out


COLS = ('slots', 'nops', 'sy', 'ss', 'full', 'half', 'dbl', 'br', 'ldc', 'tex', 'bary')


def fmt_row(name, role, s, b):
    def c(k):
        if b is None or b[k] == s[k]:
            return str(s[k])
        return f'{b[k]}→{s[k]}'
    ts = 'FOUR' if s['dbl'] else 'TWO'
    fib = s['f2'] if s['dbl'] else s['f1']
    if b is not None:
        bfib = b['f2'] if b['dbl'] else b['f1']
        fibs = f'{bfib}→{fib}' if bfib != fib else str(fib)
        ts = (('FOUR' if b['dbl'] else 'TWO') + '→' + ts) if b['dbl'] != s['dbl'] else ts
    else:
        fibs = str(fib)
    return (f'| {name} | {role} | {s["stage"][:4]} | {c("slots")} | {c("nops")} | {c("sy")}/{c("ss")} | '
            f'{c("full")} | {c("half")} | {ts} | {fibs} | {c("br")} | {c("ldc")} | {c("tex")} | {c("bary")} |')


HEAD = ('| shader | role | stage | issue slots | nops | (sy)/(ss) | full vec4 | half vec4 | threads | '
        'fibres | br | ldc | tex | bary |\n|---|---|---|---|---|---|---|---|---|---|---|---|---|---|')


def fb_class(work, stem):
    """'reads' / 'never reads' / None (no [[color(n)]] argument) for work file STEM"""
    import mkcache
    j = json.load(open(os.path.join(work, stem + '.json')))
    slots = mkcache.fb_fetch_slots(j)
    if not slots:
        return None
    return 'reads' if mkcache.fb_reads(open(os.path.join(work, stem + '.asm')).read(), slots) else 'never reads'


def fb_report(work, lm, rows, labels):
    print('| shader | role | framebuffer fetch |\n|---|---|---|')
    for name, role, stem in rows + [(lab, 'asked for', lm.get(lab)) for lab in labels]:
        if not stem or not os.path.exists(os.path.join(work, stem + '.json')):
            print(f'| {name} | {role} | (no work file) |')
            continue
        print(f'| {name} | {role} | {fb_class(work, stem) or "no [[color(n)]]"} |')
    n = {}
    for lib in sorted(os.listdir(work)):
        d = os.path.join(work, lib)
        if not os.path.isdir(d):
            continue
        for f in sorted(os.listdir(d)):
            if f.endswith('.json') and os.path.exists(os.path.join(d, f[:-5] + '.asm')):
                try:
                    c = fb_class(work, f'{lib}/{f[:-5]}')
                except (OSError, KeyError, ValueError):
                    continue
                if c:
                    n[c] = n.get(c, 0) + 1
    tot = sum(n.values())
    print(f'\n{tot} work files declare [[color(n)]]: {n.get("reads", 0)} read the render target (barrier), '
          f'{n.get("never reads", 0)} never do (OSC_F_FB_UNREAD, no barrier)')


def main(argv):
    work = os.path.join(REPO, 'build/metalsh/cache-work')
    variants = os.path.join(REPO, 'build/metalsh/ocean-shaders.cache.ca-variants')
    base, top, allrows, csv, fb = None, 20, False, None, None
    i = 1
    while i < len(argv):
        a = argv[i]
        if a in ('--work', '--variants', '--base', '--top', '--csv'):
            v = argv[i + 1]
            i += 2
            if a == '--work':
                work = v
            elif a == '--variants':
                variants = v
            elif a == '--base':
                base = v
            elif a == '--top':
                top = int(v)
            else:
                csv = v
        elif a == '--all':
            allrows, i = True, i + 1
        elif a == '--fb':
            fb, i = [], i + 1
            while i < len(argv) and not argv[i].startswith('--'):
                fb.append(argv[i])
                i += 1
        else:
            print(__doc__)
            return 2
    lm = label_map(variants)
    rows = []
    for kind, key, role in UI:
        stem = lm.get(key) if kind != 'plain' else f'QuartzCore-default/{key}'
        if not stem or not os.path.exists(os.path.join(work, stem + '.json')):
            print(f'missing: {key}', file=sys.stderr)
            continue
        name = key if isinstance(key, str) else '{}({})'.format(key[0].replace('fixed_vert_lph_', 'vert_'),
                                                              ','.join(map(str, key[1:])))
        rows.append((name, role, stem))
    if fb is not None:
        fb_report(work, lm, rows, fb)
        return 0
    print(HEAD)
    for name, role, stem in rows[:top]:
        s = entry_stats(work, stem)
        b = entry_stats(base, stem, False) if base and os.path.exists(os.path.join(base, stem + '.json')) else None
        print(fmt_row(name, role, s, b))
    # corpus summary over every compiled work file
    tot, btot, n, nb = {}, {}, 0, 0
    per = []
    for lib in sorted(os.listdir(work)):
        d = os.path.join(work, lib)
        if not os.path.isdir(d):
            continue
        for f in sorted(os.listdir(d)):
            if not f.endswith('.json') or not os.path.exists(os.path.join(d, f[:-5] + '.bin')):
                continue
            stem = f'{lib}/{f[:-5]}'
            try:
                s = entry_stats(work, stem)
            except (OSError, KeyError, ValueError):
                continue
            n += 1
            for k in COLS + ('f1', 'f2'):
                tot[k] = tot.get(k, 0) + s[k]
            b = None
            if base and os.path.exists(os.path.join(base, stem + '.json')):
                b = entry_stats(base, stem, False)
                nb += 1
                for k in COLS:
                    btot[k] = btot.get(k, 0) + b[k]
            per.append((stem, s, b))
    print(f'\n{n} work files: ' + ', '.join(f'{k} {tot.get(k, 0)}' for k in COLS))
    if base:
        print(f'{nb} also in base:  ' + ', '.join(f'{k} {btot.get(k, 0)}' for k in COLS))
        changed = sum(1 for _, s, b in per if b and (s['slots'], s['full'], s['half'], s['dbl']) !=
                      (b['slots'], b['full'], b['half'], b['dbl']))
        better = sum(1 for _, s, b in per if b and s['slots'] < b['slots'])
        worse = sum(1 for _, s, b in per if b and s['slots'] > b['slots'])
        print(f'changed {changed}, fewer slots {better}, more slots {worse}')
    if allrows:
        print('\n' + HEAD)
        for stem, s, b in per:
            print(fmt_row(stem, '', s, b))
    if csv:
        with open(csv, 'w') as fo:
            fo.write('stem,' + ','.join(COLS + ('constlen', 'instrs', 'half_alu', 'full_alu')) + '\n')
            for stem, s, b in per:
                fo.write(stem + ',' + ','.join(str(s[k]) for k in COLS + ('constlen', 'instrs', 'half_alu',
                                                                          'full_alu')) + '\n')
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
