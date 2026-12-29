#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline check of the constexpr sampler path (docs/metal-constexpr-samplers.md).

    python3 -I tools/metalsh/check-csamp.py [--apple DIR] [--cache FILE] [--mesa DIR]

1. Decoding (mkcache.decode_csamp) of the AIR sampler words of known shaders, from
   the metallibs under DIR (default build/metalre-sh: QuartzCore's default.metallib,
   and, when present, the other system metallibs under DIR/all/iOSRoot): the fields
   expected from what the shaders do, and every word of every library decodes (the
   use of compare samplers by sample_compare is reported, not checked).
2. The shader cache's CSAMP records (FILE, default build/metalsh/ocean-shaders.cache)
   hold what decode_csamp gives for their word.
3. The driver's words (tools/metalsh/csamp-host.c: ocean_a5xx_emit.c's
   oa5_const_sampler + oa5_sampler_words + oa5_border_entry) for every cached record,
   a sweep of synthetic records and a few MTLSamplerDescriptor samplers, against an
   independent encoding: fd5_sampler_state_create transcribed here with every value
   packed from the named a5xx.xml fields (tools/oceangpu/gen-pipe.py's Db, Mesa from
   build/mesa), and fd5 setup_border_colors for the border colour entries.
4. CoreAnimation's words against tools/oceangpu/sweep-emit.c's decoder (inferred
   independently from the 7 values CA uses).
Exit status 1 on a mismatch. Apple's shaders are read, not copied.
"""
import argparse
import importlib.util
import itertools
import os
import re
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, HERE)
import metallib  # noqa: E402
import mkcache  # noqa: E402

NONE = mkcache.CS_NO_COMPARE
# MTLSamplerAddressMode
EDGE, MIRROR_EDGE, REPEAT, MIRROR, ZERO, BORDER = range(6)


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


# ---------------------------------------------------------------- 1. known shaders
def S(addr, filt, mip=0, norm=1, cmp=None, aniso=1, t=None):
    d = dict(s=addr, t=addr if t is None else t, r=addr if t is None else t, min=filt, mag=filt, mip=mip, normalized=norm,
             compare=0 if cmp is None else cmp, max_anisotropy=aniso, border=0, reduction=0, lod_min=0.0,
             lod_max=65504.0)
    return d


# (library under --apple, function, [sampler per !air.sampler_states entry], why)
KNOWN = [
    ('QuartzCore-default.metallib', 'compute_apl_fast', [S(BORDER, 1, norm=0)],
     'samples pixel coordinates 16x+1+2i, 2y+1: a bilinear 2x2 average per tap; past the edge reads zero'),
    ('QuartzCore-default.metallib', 'asg_75_frag_lpf', [S(EDGE, 0, norm=0)],
     'offsets coordinates by half texels: pixel coordinates, nearest'),
    ('QuartzCore-default.metallib', 'alpha_threshold_lpf', [S(EDGE, 1)], 'plain normalized bilinear lookup'),
    ('QuartzCore-default.metallib', 'variable_blur_frag_lpf',
     [S(REPEAT, 0), S(BORDER, 1, mip=1), S(EDGE, 1, mip=1)],
     'repeat/nearest: the tiled noise texture; the blur levels are sampled with an explicit LOD'),
    ('all/iOSRoot/System/Library/Frameworks/SceneKit.framework/default.metallib', 'compute_cube_from_equi',
     [S(REPEAT, 1, t=EDGE)],
     'an equirectangular map wraps in longitude (s) and clamps in latitude (t)'),
    ('all/iOSRoot/System/Library/Frameworks/SceneKit.framework/default.metallib', 'deferredShadow_frag',
     None, 'shadow map lookups: compare samplers'),
    ('all/iOSRoot/System/Library/PrivateFrameworks/CoreRE.framework/default.metallib', 'fsDocumentImage',
     None, 'document texture with trilinear anisotropic filtering'),
    ('all/iOSRoot/System/Library/Frameworks/CoreImage.framework/default.metallib', 'CIPortraitBlur_preproc',
     None, 'bicubic filtering (Core Image)'),
]
# extra conditions for the entries without a full list: (function, predicate on the decoded list)
KNOWN_PRED = {
    'deferredShadow_frag': lambda ds: any(d['compare'] not in (0, NONE) for d in ds),
    'fsDocumentImage': lambda ds: any(d['max_anisotropy'] == 4 and d['mip'] == 2 for d in ds),
    'CIPortraitBlur_preproc': lambda ds: any(d['min'] == 2 and d['mag'] == 2 for d in ds),
}

RX_SS = re.compile(r'!"air\.sampler_state", ptr addrspace\(2\) @([\w.$]+)\}')


def samplers_of(ll):
    """[(global, word, [intrinsics using it])] in !air.sampler_states order"""
    out = []
    for g in RX_SS.findall(ll):
        m = re.search(r'^@' + re.escape(g) + r' = .*?constant i64 (-?\d+)', ll, re.M)
        uses = set(re.findall(r'@(air\.[\w.]+)\([^\n]*@' + re.escape(g) + r'\b', ll))
        out.append((g, int(m.group(1)) & (2 ** 64 - 1) if m else None, sorted(uses)))
    return out


def lib_functions(path):
    b, h = metallib.parse(path)
    for f in h['functions']:
        o, n = f['bitcode_file_offset'], f['bitcode_size']
        bc, _ = metallib.raw_bitcode(b[o:o + n])
        if b'sampler_state' in bc:
            yield f['NAME'], bc


def dis(bc):
    p = subprocess.run(['llvm-dis', '-o', '-', '-'], input=bc, capture_output=True)
    return p.stdout.decode('latin1')


def check_decode(apple):
    bad = 0
    libs = {}
    for rel, fn, exp, why in KNOWN:
        path = os.path.join(apple, rel)
        if not os.path.isfile(path):
            print(f'  ({rel} not present: {fn} skipped)')
            continue
        if path not in libs:
            libs[path] = dict(lib_functions(path))
        bc = libs[path].get(fn)
        if bc is None:
            print(f'  {fn}: not in {rel} or without constexpr samplers: FAIL')
            bad += 1
            continue
        got = [mkcache.decode_csamp(w) for _, w, _ in samplers_of(dis(bc))]
        ok = all(d['decoded'] for d in got)
        if exp is not None:
            ok &= [{k: d[k] for k in e} for d, e in zip(got, exp)] == exp and len(got) == len(exp)
        if fn in KNOWN_PRED:
            ok &= KNOWN_PRED[fn](got)
        desc = '; '.join(describe(d) for d in got)
        print(f'  {fn}: {desc} ({why}): {"ok" if ok else "FAIL"}')
        bad += not ok
    # every word of every library present, and the compare / sample usage rule
    words, nsamp, ncmp, cmp_direct, cmp_used, never_cmp = {}, 0, 0, 0, 0, set()
    paths = []
    for d, _, fs in os.walk(apple):
        paths += [os.path.join(d, f) for f in fs if f.endswith('.metallib')]
    seen = set()
    for path in sorted(paths):
        try:
            raw = open(path, 'rb').read()
            if raw[:4] != b'MTLB' or raw in seen:
                continue
            seen.add(raw)
            fns = list(lib_functions(path))
        except Exception:
            continue
        for fn, bc in fns:
            for g, w, uses in samplers_of(dis(bc)):
                nsamp += 1
                words.setdefault(w, []).append(fn)
                d = mkcache.decode_csamp(w)
                cmp_uses = [u for u in uses if 'sample_compare' in u or 'gather_compare' in u]
                if d['compare'] not in (0, NONE):
                    ncmp += 1
                    cmp_direct += bool(uses)
                    cmp_used += bool(cmp_uses)
                elif cmp_uses:
                    never_cmp.add(fn)
    und = [hex(w) for w in words if not mkcache.decode_csamp(w)['decoded']]
    print(f'  {nsamp} constexpr samplers in {len(seen)} metallibs, {len(words)} distinct words, '
          f'{len(und)} not decoded{": " + ", ".join(und) if und else ""}: {"ok" if not und else "FAIL"}')
    # usage is not a rule (functions select between samplers): reported only
    print(f'  (usage: {ncmp} samplers with a compare function, {cmp_direct} passed straight to a sample call, '
          f'{cmp_used} of these to sample_compare / gather_compare; {len(never_cmp)} functions pass a sampler '
          f'with AIR compare 8 to sample_compare)')
    return bad + (len(und) > 0), words


def describe(d):
    a = {EDGE: 'edge', MIRROR_EDGE: 'mirror_edge', REPEAT: 'repeat', MIRROR: 'mirror', ZERO: 'zero',
         BORDER: 'border'}
    f = {0: 'nearest', 1: 'linear', 2: 'bicubic'}
    m = {0: '', 1: ' mip nearest', 2: ' mip linear'}
    st = a[d['s']] if d['s'] == d['t'] == d['r'] else '/'.join(a[d[k]] for k in 'str')
    c = {NONE: '', 0: ''}.get(d['compare'], f' compare {d["compare"]}')
    return (f'{st} {f[d["mag"]] if d["mag"] == d["min"] else f[d["mag"]] + "/" + f[d["min"]]}{m[d["mip"]]}'
            f'{"" if d["normalized"] else " pixel"}{c}'
            f'{" aniso %d" % d["max_anisotropy"] if d["max_anisotropy"] > 1 else ""}')


# ---------------------------------------------------------------- 2. the cache's records
def cache_records(path):
    b = open(path, 'rb').read()
    h = struct.unpack_from(mkcache.HEADER_FMT, b, 0)
    if h[0] != mkcache.MAGIC or h[1] != mkcache.VERSION:
        sys.exit(f'{path}: not a version {mkcache.VERSION} shader cache')
    count, _, eoff = h[5:8]
    strings_off, data_off = h[14], h[16]
    out = []
    for i in range(count):
        v = struct.unpack_from(mkcache.ENTRY_FMT, b, eoff + i * mkcache.ENTRY_SIZE)
        name = b[strings_off + v[2]:].split(b'\0', 1)[0].decode()
        arr = v[-24:]
        off, cnt, sz = arr[3 * mkcache.A_CSAMP:3 * mkcache.A_CSAMP + 3]
        for k in range(cnt):
            out.append((name, b[data_off + off + k * sz:data_off + off + (k + 1) * sz]))
    return out


def slot_clashes(path):
    """entries whose constexpr sampler hw_index is also the slot of one of their [[sampler(n)]] arguments
    (air2ir3 before 2026-12-28 missed function-constant arguments: fixed_frag's img_samp_0/1, boot 150)"""
    b = open(path, 'rb').read()
    h = struct.unpack_from(mkcache.HEADER_FMT, b, 0)
    count, _, eoff = h[5:8]
    strings_off, data_off = h[14], h[16]
    out = []
    for i in range(count):
        v = struct.unpack_from(mkcache.ENTRY_FMT, b, eoff + i * mkcache.ENTRY_SIZE)
        name = b[strings_off + v[2]:].split(b'\0', 1)[0].decode()
        arr = v[-24:]
        off, cnt, sz = arr[3 * mkcache.A_CSAMP:3 * mkcache.A_CSAMP + 3]
        cs = {struct.unpack_from('<H', b, data_off + off + k * sz)[0] for k in range(cnt)}
        if not cs:
            continue
        off, cnt, sz = arr[3 * mkcache.A_BIND:3 * mkcache.A_BIND + 3]
        args = set()
        for k in range(cnt):
            kind, flags, _, index = struct.unpack_from('<BBHh', b, data_off + off + k * sz)
            if kind == 5 and not flags & 3 and index >= 0:      # OSC_B_SAMPLER, not unused / output
                args.add(index)
        if cs & args:
            out.append((name, sorted(cs & args)))
    return out


# ---------------------------------------------------------------- 3. reference words
class Ref:
    """fd5_sampler_state_create (fd5_texture.c) for a Metal sampler, from a5xx.xml fields"""
    WRAP = {EDGE: 'A5XX_TEX_CLAMP_TO_EDGE', MIRROR_EDGE: 'A5XX_TEX_MIRROR_CLAMP', REPEAT: 'A5XX_TEX_REPEAT',
            MIRROR: 'A5XX_TEX_MIRROR_REPEAT', ZERO: 'A5XX_TEX_CLAMP_TO_BORDER', BORDER: 'A5XX_TEX_CLAMP_TO_BORDER'}
    # MTLCompareFunction -> adreno_compare_func (by name)
    CMP = {0: 'FUNC_NEVER', 1: 'FUNC_LESS', 2: 'FUNC_EQUAL', 3: 'FUNC_LEQUAL', 4: 'FUNC_GREATER',
           5: 'FUNC_NOTEQUAL', 6: 'FUNC_GEQUAL', 7: 'FUNC_ALWAYS'}
    ANISO = ['A5XX_TEX_ANISO_1', 'A5XX_TEX_ANISO_2', 'A5XX_TEX_ANISO_4', 'A5XX_TEX_ANISO_8', 'A5XX_TEX_ANISO_16']
    LOD_MAX = 4095 / 256      # 12-bit ufixed, radix 8

    def __init__(self, db):
        self.db = db

    def words(self, m, bcolor):
        """m: Metal sampler dict (min, mag, mip, s, t, r, max_anisotropy, compare (MTL, None), unnorm,
        seamless, lod_min, lod_max)"""
        D = self.db.D
        aniso = min(m['max_anisotropy'] >> 1, 8).bit_length()    # util_last_bit(MIN2(max_anisotropy >> 1, 8))

        def filt(f):
            return 'A5XX_TEX_NEAREST' if not f else ('A5XX_TEX_ANISO' if aniso else 'A5XX_TEX_LINEAR')
        d0 = D('A5XX_TEX_SAMP', 0, XY_MAG=filt(m['mag']), XY_MIN=filt(m['min']), ANISO=self.ANISO[aniso],
               WRAP_S=self.WRAP[m['s']], WRAP_T=self.WRAP[m['t']], WRAP_R=self.WRAP[m['r']], LOD_BIAS=0.0,
               MIPFILTER_LINEAR_NEAR=m['mip'] == 2)
        lmin = min(max(m['lod_min'], 0.0), self.LOD_MAX)
        lmax = min(max(m['lod_max'], 0.0), self.LOD_MAX)
        if not m['mip']:
            lmin, lmax = min(lmin, 0.125), min(lmax, 0.125)
        kw = dict(CUBEMAPSEAMLESSFILTOFF=not m['seamless'], UNNORM_COORDS=m['unnorm'], MIN_LOD=lmin, MAX_LOD=lmax)
        if m['compare']:                     # never (0) is fd5's no compare mode
            kw['COMPARE_FUNC'] = self.CMP[m['compare']]
        d1 = D('A5XX_TEX_SAMP', 1, **kw)
        d2 = D('A5XX_TEX_SAMP', 2, BCOLOR_OFFSET=bcolor)
        return [d0, d1, d2, 0]


def half_bits(x):
    return struct.unpack('<H', struct.pack('<e', x))[0]


def border_entry(m):
    """fd5_emit.c setup_border_colors for a float border colour, identity swizzle (RGBA8)"""
    if not any(m[k] in (ZERO, BORDER) for k in 'str'):
        return bytes(128)
    color = (0.0, 0.0, 0.0, 0.0)
    if any(m[k] == BORDER for k in 'str'):
        color = {0: (0.0, 0.0, 0.0, 0.0), 1: (0.0, 0.0, 0.0, 1.0), 2: (1.0, 1.0, 1.0, 1.0)}[m['border']]
    fp32, ui16, si16, fp16, srgb, ui8, si8 = [0] * 4, [0] * 4, [0] * 4, [0] * 4, [0] * 4, [0] * 4, [0] * 4
    rgb565 = rgb5a1 = rgba4 = rgb10a2 = z24 = 0
    for c, f in enumerate(color):
        fu, fs = min(max(f, 0.0), 1.0), min(max(f, -1.0), 1.0)
        fp32[c] = struct.unpack('<I', struct.pack('<f', f))[0]
        fp16[c] = half_bits(f)
        srgb[c] = half_bits(fu)
        ui16[c] = int(fu * 0xffff)
        si16[c] = int(fs * 0x7fff)
        ui8[c] = int(fu * 0xff)
        si8[c] = int(fs * 0x7f)
        if c == 1:
            rgb565 |= int(fu * 0x3f) << 5
        elif c < 3:
            rgb565 |= int(fu * 0x1f) << (11 if c else 0)
        rgb5a1 |= (0x8000 if fu > 0.5 else 0) if c == 3 else int(fu * 0x1f) << (c * 5)
        rgb10a2 |= int(fu * 0x3) << 30 if c == 3 else int(fu * 0x3ff) << (c * 10)
        rgba4 |= int(fu * 0xf) << (c * 4)
        if c == 0:
            z24 = int(fu * 0xffffff)
    e = struct.pack('<4I4H4h4HHHH2x4B4bII4H', *fp32, *ui16, *si16, *fp16, rgb565, rgb5a1, rgba4, *ui8, *si8,
                    rgb10a2, z24, *srgb)
    return e + bytes(128 - len(e))


def metal_of_record(d):
    """decode_csamp dict -> the Metal sampler the driver should build (or None: refused)"""
    if not d['decoded'] or d['min'] > 1 or d['mag'] > 1 or d['reduction']:
        return None
    return dict(min=d['min'], mag=d['mag'], mip=d['mip'], s=d['s'], t=d['t'], r=d['r'],
                max_anisotropy=d['max_anisotropy'], compare=0 if d['compare'] == NONE else d['compare'],
                unnorm=not d['normalized'], seamless=True, lod_min=d['lod_min'], lod_max=d['lod_max'],
                border=d['border'])


def synth_words():
    """AIR words covering every field value (and some outside the known encoding)"""
    base = 0x807bff0000000000
    out = set()
    for a, f, mip, px, cmp, an in itertools.product(range(5), range(3), range(3), range(2), (0, 1, 3, 8, 9),
                                                    (0, 1, 3, 15)):
        out.add(base | a | (a ^ 1) % 4 << 3 | (3 - a % 4) << 6 | f << 9 | (f ^ 1) % 3 << 11 | mip << 13 |
                px << 15 | cmp << 16 | an << 20)
    for border in range(4):
        out.add(base | border << 56 | 0x0a00)
    out.add(base | 1 << 58 | 0x0a49)                       # min reduction
    out.add(0x0000000000080a49)                            # bit 63 clear (extended format)
    lods = [(0.0, 0.5), (1.0, 4.0), (2.5, 15.0), (0.0, 16.0), (3.0, 65504.0)]
    for lmin, lmax in lods:
        out.add(1 << 63 | half_bits(lmax) << 40 | half_bits(lmin) << 24 | 0x84a49)
    return sorted(out)


API = [  # MTLSamplerDescriptor: min mag mip s t r aniso compare normalized border lod_min lod_max
    (0, 0, 0, 0, 0, 0, 1, 0, 1, 0, 0.0, 3.40282347e38),       # defaults
    (1, 1, 2, 2, 2, 2, 1, 0, 1, 0, 0.0, 3.40282347e38),       # trilinear repeat, default lod clamp
    (1, 1, 1, 5, 5, 5, 8, 3, 1, 1, 1.0, 6.0),                 # opaque black border, compare less_equal
    (1, 1, 0, 5, 4, 0, 16, 0, 0, 2, 0.0, 1.0),                # opaque white border, pixel coordinates
    (1, 0, 2, 3, 1, 3, 2, 6, 1, 0, 0.5, 20.0),
]


def check_words(db, host, records, words):
    ref = Ref(db)
    bad = n = refused = 0
    items = []
    for i, (name, rec) in enumerate(records):
        items.append((name, rec, i % 32))
    for w in synth_words():
        items.append((f'synthetic {w:#018x}', struct.pack(mkcache.CSAMP_FMT, *mkcache.csamp_record(16, w)), 3))
    args = []
    for _, rec, bc in items:
        args += ['rec', rec.hex(), str(bc)]
    for a in API:
        args += ['api'] + [str(x) for x in a] + ['5']
    lines = []
    for k in range(0, len(args), 3000):    # argv size
        lines += subprocess.run([host] + args[k:k + 3000], capture_output=True, text=True, check=True).stdout.splitlines()
    exp_lines = []
    for name, rec, bc in items:
        v = struct.unpack(mkcache.CSAMP_FMT, rec)
        d = mkcache.decode_csamp(v[4])
        m = metal_of_record(d)
        exp_lines.append((name, None if m is None else (ref.words(m, bc), border_entry(m))))
    for a in API:
        m = dict(min=a[0], mag=a[1], mip=a[2], s=a[3], t=a[4], r=a[5], max_anisotropy=a[6], compare=a[7],
                 unnorm=not a[8], seamless=False, border=a[9], lod_min=a[10], lod_max=a[11])
        exp_lines.append((f'api {a}', (ref.words(m, 5), border_entry(m))))
    for (name, exp), got in zip(exp_lines, lines):
        n += 1
        if exp is None:
            refused += 1
            if not got.startswith('error'):
                print(f'  {name}: driver accepted a sampler it cannot represent: {got}')
                bad += 1
            continue
        p = got.split()
        if p[0] != 'words':
            print(f'  {name}: driver: {got}')
            bad += 1
            continue
        gw = [int(x, 16) for x in p[1:5]]
        gb = bytes.fromhex(p[7])
        if gw != exp[0] or gb != exp[1]:
            print(f'  {name}: driver {" ".join("%08x" % x for x in gw)}, reference '
                  f'{" ".join("%08x" % x for x in exp[0])}{"" if gb == exp[1] else " (border entry differs)"}')
            bad += 1
    if len(lines) != len(exp_lines):
        print(f'  host printed {len(lines)} lines for {len(exp_lines)} samplers')
        bad += 1
    print(f'  {n} samplers ({len(records)} cache records, {len(synth_words())} synthetic AIR words, {len(API)} '
          f'MTLSamplerDescriptors): TEX_SAMP_0..3 and border entries {"identical" if not bad else "DIFFER"}; '
          f'{refused} refused as expected (undecoded bits, bicubic, reduction)')
    return bad


def check_sweep(host, ca_words):
    bad = 0
    out = subprocess.run([host] + sum((['sweep', '%016x' % w] for w in ca_words), []), capture_output=True,
                         text=True, check=True).stdout.splitlines()
    for w, line in zip(ca_words, out):
        d = mkcache.decode_csamp(w)
        p = line.split()
        if p[1] == 'undecoded':
            print(f'  {w:#018x}: sweep-emit.c does not decode it: FAIL')
            bad += 1
            continue
        s, t, r, mag, mn, mip, unnorm = map(int, p[1:])
        norm4 = lambda x: BORDER if x == ZERO else x  # noqa: E731  (clamp_to_zero = border, transparent black)
        mine = (d['s'], d['t'], d['r'], d['mag'], d['min'], d['mip'], 1 - d['normalized'])
        theirs = (norm4(s), norm4(t), norm4(r), mag, mn, mip, unnorm)
        if mine != theirs or d['border']:
            print(f'  {w:#018x}: decode_csamp {mine}, sweep-emit.c {theirs}: FAIL')
            bad += 1
    print(f'  CoreAnimation\'s {len(ca_words)} words: decode_csamp and sweep-emit.c\'s decoder '
          f'{"agree" if not bad else "DISAGREE"}')
    return bad


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--apple', default=os.path.join(REPO, 'build/metalre-sh'))
    ap.add_argument('--cache', default=os.path.join(REPO, 'build/metalsh/ocean-shaders.cache'))
    ap.add_argument('--mesa', default=os.path.join(REPO, 'build/mesa'))
    a = ap.parse_args()
    bad = 0
    print('decode (mkcache.decode_csamp) of known shaders and of every constexpr sampler:')
    if os.path.isdir(a.apple):
        b, _ = check_decode(a.apple)
        bad += b
    else:
        print(f'  (no {a.apple}: skipped)')
    records = []
    if os.path.isfile(a.cache):
        records = cache_records(a.cache)
        wrong = [n for n, rec in records
                 if rec != struct.pack(mkcache.CSAMP_FMT, *mkcache.csamp_record(struct.unpack_from('<H', rec)[0],
                                                                                struct.unpack_from('<Q', rec, 8)[0]))]
        ca = sorted({struct.unpack_from('<Q', rec, 8)[0] for _, rec in records})
        print(f'cache: {len(records)} CSAMP records ({len(ca)} distinct words) as decode_csamp makes them: '
              f'{"ok" if not wrong else "FAIL " + ", ".join(wrong[:5])}')
        bad += len(wrong) > 0
        clash = slot_clashes(a.cache)
        # reported, not failed: the emitter keeps the bound sampler there (oa5_stage_samplers)
        print('cache: constexpr samplers in the slot of a [[sampler(n)]] argument: '
              + ('none' if not clash else f'WARNING {len(clash)} entries (e.g. {clash[0][0]} slots {clash[0][1]}): '
                 'a cache from an air2ir3 before 2026-12-28, rebuild it (tools/metalsh/build.sh, '
                 'tools/oceanmetal/mkcache-m11.sh)'))
    else:
        print(f'cache: no {a.cache}: skipped the record and CoreAnimation checks')
        ca = []
    if not os.path.isdir(os.path.join(a.mesa, 'src/freedreno/registers')):
        print(f'(no Mesa at {a.mesa}: skipped the sampler word check)')
        return 1 if bad else 0
    gp = load('genpipe', os.path.join(REPO, 'tools/oceangpu/gen-pipe.py'))
    db = gp.Db(a.mesa)
    with tempfile.TemporaryDirectory() as td:
        host = os.path.join(td, 'csamp-host')
        subprocess.run(['cc', '-std=c11', '-O1', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
                        '-I', HERE, '-I', os.path.join(REPO, 'tools/oceanmetal'), '-I', os.path.join(REPO, 'tools/oceangpu'),
                        '-o', host, os.path.join(HERE, 'csamp-host.c'), os.path.join(HERE, 'ocean_a5xx_emit.c'),
                        os.path.join(REPO, 'tools/oceanmetal/m8core.c'), os.path.join(REPO, 'tools/oceangpu/sweep-emit.c')],
                       check=True)
        print('driver sampler words (ocean_a5xx_emit.c) against fd5_sampler_state_create from a5xx.xml:')
        bad += check_words(db, host, records, ca)
        if ca:
            print('CoreAnimation words against tools/oceangpu/sweep-emit.c:')
            bad += check_sweep(host, ca)
    print('constexpr sampler check ' + ('FAILED' if bad else 'passed'))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
