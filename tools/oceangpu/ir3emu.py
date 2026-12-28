#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""ir3emu: run a cached A5xx fragment shader (ir3 disassembly) on the CPU for one 2x2 quad.

A debugging aid for the shader sweep (docs/metal-shader-sweep.md): it separates "the compiled
code is wrong" from "the hardware behaves differently from what the ISA says". It executes the
disassembly air2ir3 writes next to each cache entry (build/metalsh/cache-work/<lib>/<fn>.asm) with
the inputs of a sweep scene, as the instruction set is documented (Mesa's isaspec XML), and prints
the colour outputs as RGBA8 like ogpu-sweep's log, next to the CPU reference's value.

  ir3emu.py SCENE X,Y [--asm FILE] [--sweepref BIN] [--cache FILE] [--emu A,B] [--trace]

The varyings at the pixel come from the CPU reference (sweepref with SWEEPREF_TRACE prints them);
constants are rebuilt from the scene's buffers and the cache entry's .json (UBO pushes,
immediates); textures and samplers from the scene. Single-level textures: getsize at LOD k
returns max(1, size >> k), sampling uses level 0. Quads run in lockstep (min-PC reconvergence),
so dsx/dsy and helper lanes work. Framebuffer fetch (isam.s2en at the [[color(n)]] slot 30 - n:
the target's init pattern) and SSBO loads (ldgb) are emulated. Not covered: texel offsets (.o), 3D
textures, images, kill, flat varyings (sweepref does not dump them): such shaders stop with
NotImplementedError.

With no X,Y every covered pixel of the scene's record (SCENE minus .scene plus .rec, kept by
gen-sweep.py --keep) is compared, and one line "emu cov N bad N max N" printed: on the boot 96
sweep 297 of the 459 tests ran and every one agreed with the reference (ISA-level check of the
compiled code; docs/metal-shader-sweep.md section 12).

--emu: hardware hypotheses, for matching a phone mismatch (comma list): nojp (a branch target
without (jp) is not a reconvergence point: lanes parked by a divergent br stay parked until the
next (jp)), hlog2=0|op (hlog2 returns 0 / its operand), latetex (texture instructions read their
source registers late: at the next (sy); latetex=ss: at the next (ss) or (sy); latetex=cN: N
cycles after issue, or at the next (sy)); f16rtz=fold|cov|all (float32 -> half rounds toward zero
for a full-precision op writing a half register / a cov.f32f16 with round mode 0 / every half
write; '+' combines: boot 102 edr_scale_lpf matched fold, docs/metal-shader-sweep.md section 13),
fbrtz (fb fetch to half toward zero), hcround=rne|rtz (half const reads rounded to half),
helper=big|inf|nan|zero|VALUE with helperlanes=MASK (quad lanes) and helperloc=MASK (varying
locations): what helper lanes read instead of the extrapolated varyings (pl213), varoff=LOC:D (add D
to varying location LOC: interpolation error).
"""
import argparse
import json
import math
import os
import re
import struct
import subprocess
import sys

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), '../..'))


def f32(x):
    return struct.unpack('<f', struct.pack('<f', x))[0] if math.isfinite(x) else x


def bits_f32(u):
    return struct.unpack('<f', struct.pack('<I', u & 0xffffffff))[0]


def f32_bits(x):
    return struct.unpack('<I', struct.pack('<f', x))[0]


def bits_f16(u):
    return struct.unpack('<e', struct.pack('<H', u & 0xffff))[0]


def f16_bits(x):
    try:
        return struct.unpack('<H', struct.pack('<e', x))[0]
    except OverflowError:
        return 0x7c00 if x > 0 else 0xfc00


def f16_bits_rtz(x):
    """float -> half, rounding toward zero (overflow gives the largest finite half)"""
    if not math.isfinite(x):
        return f16_bits(x)
    h = f16_bits(x)
    if abs(bits_f16(h)) > abs(x):
        h -= 1
    return h


HALF_RTZ = set()    # --emu f16rtz=fold|cov|all: which float32 -> half conversions round toward zero


def pattern(i, seed):
    """the render-target init pattern (sweepref.cpp / ogpu-sweep.c)"""
    m = 0xffffffff
    h = (i * 0x9e3779b1 + seed * 0x85ebca77) & m
    h ^= h >> 15
    h = (h * 0x2c1b3c6d) & m
    h ^= h >> 12
    h = (h * 0x297a2d39) & m
    h ^= h >> 15
    return h


def fdiv(a, b):
    try:
        return a / b
    except ZeroDivisionError:
        return math.nan if a == 0 or math.isnan(a) else math.copysign(math.inf, a) * math.copysign(1, b)


# ------------------------------------------------------------------ scene / inputs
def load_scene(path):
    sc = {'buffers': {}, 'textures': {}, 'samplers': {}}
    for line in open(path):
        f = line.split()
        if not f:
            continue
        if f[0] == 'name':
            sc['name'] = f[1]
        elif f[0] == 'target':
            sc['target'] = tuple(int(v) for v in f[1:5])     # W H nrt seed
        elif f[0] == 'fs':
            sc['fs'] = (f[1], f[2], f[3])
        elif f[0] == 'buffer' and f[1] == 'fs':
            sc['buffers'][int(f[2])] = bytes.fromhex(f[3]) if len(f) > 3 else b''
        elif f[0] == 'texture' and f[1] == 'fs':
            sc['textures'][int(f[2])] = (int(f[3]), int(f[4]), int(f[5]), bytes.fromhex(f[6]))
        elif f[0] == 'sampler' and f[1] == 'fs':
            v = [int(x) for x in f[3:10]]
            sc['samplers'][int(f[2])] = dict(minf=v[0], magf=v[1], mipf=v[2], s=v[3], t=v[4], r=v[5], unnorm=v[6])
    return sc


def decode_csamp(packed):
    lo, hi = packed & 0xffffffff, packed >> 32
    addr = [4, 0, 2, 3, 5]
    return dict(s=addr[lo & 7], t=addr[(lo >> 3) & 7], r=addr[(lo >> 6) & 7], magf=(lo >> 9) & 3,
                minf=(lo >> 11) & 3, mipf=(lo >> 13) & 3, unnorm=(lo >> 15) & 1)


def wrap(mode, i, n):
    if mode == 0:
        return min(max(i, 0), n - 1)
    if mode == 2:
        return i % n
    if mode == 3:
        p = i % (2 * n)
        return p if p < n else 2 * n - 1 - p
    if mode == 1:
        m = -1 - i if i < 0 else i
        return min(m, n - 1)
    return i if 0 <= i < n else None


def texel(tex, smp, x, y):
    fmt, w, h, data = tex
    xx, yy = wrap(smp['s'], x, w), wrap(smp['t'], y, h)
    if xx is None or yy is None:
        return [0.0] * 4
    p = data[(yy * w + xx) * 4:(yy * w + xx) * 4 + 4]
    c = [v / 255.0 for v in p]
    return [c[2], c[1], c[0], c[3]] if fmt == 80 else c


def sample(tex, smp, u, v):
    fmt, w, h, data = tex
    fu, fv = (u, v) if smp['unnorm'] else (u * w, v * h)
    if not smp['magf']:
        return texel(tex, smp, math.floor(fu), math.floor(fv))
    x, y = fu - 0.5, fv - 0.5
    x0, y0 = math.floor(x), math.floor(y)
    ax, ay = x - x0, y - y0
    c = [texel(tex, smp, x0 + dx, y0 + dy) for dy in (0, 1) for dx in (0, 1)]
    return [(c[0][i] * (1 - ax) + c[1][i] * ax) * (1 - ay) + (c[2][i] * (1 - ax) + c[3][i] * ax) * ay
            for i in range(4)]


# ------------------------------------------------------------------ disassembly
REG = re.compile(r'^(h?)(r|c|p)(\d+)\.([xyzw])$')


class Src:
    def __init__(self, text):
        self.neg = self.abs = self.rpt = False
        t = text.strip()
        while t.startswith('('):
            m = re.match(r'^\((neg|abs|absneg|r)\)', t)
            if not m:
                break
            k = m.group(1)
            if k == 'r':
                self.rpt = True
            elif k == 'absneg':
                self.abs = self.neg = True
            elif k == 'neg':
                self.neg = True
            else:
                self.abs = True
            t = t[m.end():]
        self.text = t
        self.kind = None
        m = REG.match(t)
        if m:
            self.half = m.group(1) == 'h'
            self.kind = m.group(2)
            self.num = int(m.group(3)) * 4 + 'xyzw'.index(m.group(4))
            return
        m = re.match(r'^(h?)\((-?[\d.e+-]+|-?inf|nan)\)$', t)
        if m:
            self.kind, self.half, self.fimm = 'fimm', m.group(1) == 'h', float(m.group(2))
            return
        m = re.match(r'^(h?)(-?0x[0-9a-f]+|-?\d+)$', t)
        if m:
            self.kind, self.half, self.iimm = 'iimm', m.group(1) == 'h', int(m.group(2), 0)
            return
        m = re.match(r'^[st]#(\d+)$', t)
        if m:
            self.kind, self.slot = t[0], int(m.group(1))
            return
        m = re.match(r'^l\[(\d+)\]$', t)
        if m:
            self.kind, self.loc = 'l', int(m.group(1))
            return
        m = re.match(r'^#(l\d+)$', t)
        if m:
            self.kind, self.label = 'label', m.group(1)
            return
        m = re.match(r'^(!?)p0\.([xyzw])$', t)
        if m:
            self.kind, self.inv, self.half = 'pred', m.group(1) == '!', False
            self.num = 'xyzw'.index(m.group(2))
            return
        self.kind = 'other'     # g[n], a0.x, ...: not emulated


class Instr:
    def __init__(self, line, idx):
        self.line = line.strip()
        t = self.line
        self.flags = set()
        self.rpt = 0
        self.wrmask = 0xf
        self.ttype = None
        while True:
            m = re.match(r'^\((sy|ss|jp|ei|sat|eq|nop\d*|rpt(\d))\)', t)
            if not m:
                break
            if m.group(2):
                self.rpt = int(m.group(2))
            else:
                self.flags.add(m.group(1))
            t = t[m.end():]
        sp = t.split(None, 1)
        self.opc = sp[0]
        rest = sp[1] if len(sp) > 1 else ''
        m = re.match(r'^\((f32|f16|u32|s32|u16|s16)\)', rest)
        if m:
            self.ttype = m.group(1)
            rest = rest[m.end():]
        m = re.match(r'^\(([xyzw]+)\)', rest)
        if m:
            self.wrmask = sum(1 << 'xyzw'.index(c) for c in m.group(1))
            rest = rest[m.end():]
        ops = [o for o in (x.strip() for x in rest.split(',')) if o]
        self.dst = None
        self.dsat = False
        self.round = None   # cat1 round mode: None (0), 'even', 'pos_infinity', 'neg_infinity'
        if ops and self.opc not in ('br', 'jump', 'end', 'nop', 'kill'):
            d = ops[0]
            while d.startswith('('):
                m = re.match(r'^\((sat|ei|r|even|pos_infinity|neg_infinity)\)', d)
                if not m:
                    break
                if m.group(1) == 'sat':
                    self.dsat = True
                elif m.group(1) in ('even', 'pos_infinity', 'neg_infinity'):
                    self.round = m.group(1)
                d = d[m.end():]
            self.dst = Src(d)
            ops = ops[1:]
        self.srcs = [Src(o) for o in ops]
        self.dsat |= 'sat' in self.flags


def parse_asm(path):
    prog, labels = [], {}
    for line in open(path):
        line = line.split(';')[0].strip()
        if not line:
            continue
        m = re.match(r'^(l\d+):$', line)
        if m:
            labels[m.group(1)] = len(prog)
            continue
        prog.append(Instr(line, len(prog)))
    return prog, labels


# ------------------------------------------------------------------ machine
class Quad:
    def __init__(self, consts, ubos):
        self.r = [[0] * 256 for _ in range(4)]
        self.h = [[0] * 256 for _ in range(4)]
        self.p = [[0] * 4 for _ in range(4)]
        self.c = consts
        self.ubos = ubos


SFU = {'rcp', 'rsq', 'sqrt', 'log2', 'exp2', 'sin', 'cos', 'hlog2', 'hexp2', 'hrsq', 'hrcp'}


def run(prog, labels, quad, lanes_in, sc, js, emu, trace=False):
    """lanes_in[l] = dict(varyings by inloc -> float, fragcoord (x, y) in pixels, flat by inloc)"""
    # texture / sampler slots
    csamps = [b for b in js['bindings'] if 'constexpr_sampler' in b]
    api = set(sc['samplers'])
    smp_slot = {}
    for k in api:
        smp_slot[k] = sc['samplers'][k]
    free = [s for s in range(16) if s not in api]
    for i, b in enumerate(sorted(csamps, key=lambda b: b['constexpr_sampler'])):
        smp_slot[free[i]] = decode_csamp(int(b['packed_state'], 16))
    pc = [0] * 4
    active = [True] * 4       # not finished
    parked = [False] * 4      # 'nojp' emulation: waiting for a (jp)
    steps = 0
    pending = []    # 'latetex': cat5 instructions whose sources are read at the next (sy)
    late_cycles = 0
    texno = [0]     # texture instructions issued (latetex=onlyK: only the K-th reads late)
    for k in emu:
        if k.startswith('latetex=c'):
            late_cycles = int(k[9:])

    def flush(pend):
        for pins, pl, _ in pend:
            for i in range(pins.rpt + 1):
                for l in range(4):
                    if pl[l]:
                        v = execute(pins, i, quad, l, lanes_in[l], sc, js, smp_slot, emu)
                        if v is not None:
                            v(l)
        pend.clear()

    while any(active):
        steps += 1
        if steps > 200000:
            raise RuntimeError('runaway')
        cur = min(pc[l] for l in range(4) if active[l])
        ins = prog[cur]
        exe = [active[l] and pc[l] == cur for l in range(4)]
        if 'nojp' in emu and 'jp' in ins.flags:
            for l in range(4):
                if parked[l] and active[l]:
                    parked[l] = False
        run_l = [exe[l] and not parked[l] for l in range(4)]
        if trace:
            print(f'{cur:4d} {"".join("x" if e else "." for e in run_l)} {ins.line}')
        nxt = cur + 1
        op = ins.opc
        if pending and ('sy' in ins.flags or op == 'end' or ('ss' in ins.flags and 'latetex=ss' in emu)):
            flush(pending)
        if pending and late_cycles:
            due = [p for p in pending if p[2] <= 0]
            if due:
                flush(due)
                pending[:] = [p for p in pending if p[2] > 0]
            for p in pending:
                p[2] -= ins.rpt + 1
        if op == 'end':
            for l in range(4):
                if exe[l]:
                    active[l] = False
            continue
        if op in ('br', 'jump'):
            tgt = labels[ins.srcs[-1].label]
            for l in range(4):
                if not exe[l]:
                    continue
                if parked[l]:
                    pc[l] = nxt
                    continue
                take = True
                if op == 'br':
                    s = ins.srcs[0]
                    take = bool(quad.p[l][s.num]) != s.inv
                pc[l] = tgt if take else nxt
            if 'nojp' in emu and op == 'br':
                # a divergent branch: lanes that fall through run first; the others wait at the
                # target for a (jp); without one they stay parked (simplified model)
                taken = [l for l in range(4) if run_l[l] and pc[l] == tgt]
                fall = [l for l in range(4) if run_l[l] and pc[l] == nxt]
                if taken and fall and 'jp' not in prog[tgt].flags:
                    for l in taken:
                        parked[l] = True
            continue
        for l in range(4):
            if exe[l]:
                pc[l] = nxt
        if op == 'nop':
            continue
        if op.split('.')[0] in ('sam', 'samb', 'saml', 'getsize'):
            texno[0] += 1
            late = any(k.startswith('latetex') and not k.startswith('latetex=only') for k in emu) or \
                f'latetex=only{texno[0] - 1}' in emu
            if late:
                pending.append([ins, list(run_l), late_cycles])
                continue
        for i in range(ins.rpt + 1):
            vals = {}
            for l in range(4):
                if run_l[l]:
                    vals[l] = execute(ins, i, quad, l, lanes_in[l], sc, js, smp_slot, emu)
            for l, v in vals.items():
                if v is not None:
                    v(l)
    flush(pending)
    return quad


def rd(quad, l, s, i, ftype):
    """read operand s (repeat index i) as a Python number; ftype: 'f' float, 'u'/'s' integer"""
    k = s.kind
    off = i if s.rpt else 0
    if k == 'r':
        if s.half:
            raw, bits = quad.h[l][s.num + off], 16
        else:
            raw, bits = quad.r[l][s.num + off], 32
    elif k == 'c':
        raw32 = quad.c[s.num + off] if s.num + off < len(quad.c) else 0
        if s.half:
            # a3xx-a5xx half-precision const reads convert the float32 constant
            if ftype == 'f':
                v = bits_f32(raw32)
                if 'hcrne' in HALF_RTZ:     # --emu hcround=rne|rtz: the conversion rounds to half
                    v = bits_f16(f16_bits(v))
                elif 'hcrtz' in HALF_RTZ:
                    v = bits_f16(f16_bits_rtz(v))
                return mod(s, v)
            raw, bits = raw32 & 0xffff, 16
        else:
            raw, bits = raw32, 32
    elif k == 'fimm':
        if ftype != 'f':    # h(1) in an integer instruction: an integer immediate
            v = int(s.fimm)
            return -v if s.neg else v
        return mod(s, s.fimm)
    elif k == 'iimm':
        v = s.iimm
        return -v if s.neg else v
    elif k == 'pred':
        return quad.p[l][s.num]
    else:
        raise ValueError(f'read {s.text}')
    if ftype == 'f':
        v = bits_f16(raw) if bits == 16 else bits_f32(raw)
        return mod(s, v)
    if ftype == 's':
        v = raw - (1 << bits) if raw >> (bits - 1) else raw
    else:
        v = raw
    if s.abs:
        v = abs(v)
    if s.neg:
        v = -v
    return v


def mod(s, v):
    if s.abs:
        v = abs(v)
    if s.neg:
        v = -v
    return v


def wr(quad, l, d, i, value, ftype, sat=False, rtz=False):
    n = d.num + i
    if d.kind == 'pred':
        quad.p[l][d.num] = 1 if value else 0
        return
    if d.kind == 'p':
        quad.p[l][d.num % 4] = 1 if value else 0
        return
    if ftype == 'f':
        if sat and not math.isnan(value):
            value = min(max(value, 0.0), 1.0)
        if d.half:
            quad.h[l][n] = f16_bits_rtz(value) if rtz else f16_bits(value)
        else:
            quad.r[l][n] = f32_bits(f32(value)) if math.isfinite(value) else f32_bits(value)
    else:
        if d.half:
            quad.h[l][n] = int(value) & 0xffff
        else:
            quad.r[l][n] = int(value) & 0xffffffff


def is_half(s):
    return s.kind in ('r', 'c', 'fimm', 'iimm') and s.half


def execute(ins, i, quad, l, lin, sc, js, smp_slot, emu):
    op, d, S = ins.opc, ins.dst, ins.srcs
    base = op.split('.')[0]

    # a float32 result written to a half register: ir3_cf folded a cov.f32f16 into this ALU op
    folded = d is not None and d.kind == 'r' and d.half and S and not any(is_half(s) for s in S
                                                                         if s.kind in ('r', 'c'))
    rtz = (('all' in HALF_RTZ) or (folded and 'fold' in HALF_RTZ)) and base not in ('cov', 'mov')

    def W(v, ft='f'):
        return lambda lane: wr(quad, lane, d, i, v, ft, ins.dsat, rtz)

    def F(k):
        return rd(quad, l, S[k], i, 'f')

    def U(k):
        return rd(quad, l, S[k], i, 'u')

    def I(k):
        return rd(quad, l, S[k], i, 's')

    half_op = (S and is_half(S[0])) or op == 'mad.f16'

    def rnd(v):
        if isinstance(v, float) and math.isfinite(v):
            return bits_f16(f16_bits(v)) if half_op else f32(v)
        return v

    if op == 'bary.f':
        loc = S[0].iimm + i
        return W(lin['vary'].get(loc, 0.0))
    if op.startswith('ldlv'):
        loc = S[0].loc
        n = S[1].iimm
        vals = [lin['flat'].get(loc + k, 0) for k in range(n)]

        def w_ldlv(lane):
            for k, v in enumerate(vals):
                wr(quad, lane, d, i + k, v, 'u')
        return w_ldlv
    if op in ('add.f', 'mul.f', 'max.f', 'min.f'):
        a, b = F(0), F(1)
        if op == 'add.f':
            v = a + b
        elif op == 'mul.f':
            v = a * b
        elif op == 'max.f':
            v = b if math.isnan(a) else a if math.isnan(b) else max(a, b)
        else:
            v = b if math.isnan(a) else a if math.isnan(b) else min(a, b)
        return W(rnd(v))
    if op == 'absneg.f':
        return W(F(0))
    if op in ('floor.f', 'ceil.f', 'rndne.f', 'trunc.f'):
        a = F(0)
        if not math.isfinite(a):
            return W(a)
        return W(float({'floor.f': math.floor, 'ceil.f': math.ceil, 'trunc.f': math.trunc,
                        'rndne.f': lambda x: round(x)}[op](a)))
    if op == 'sign.f':
        a = F(0)
        return W(1.0 if a > 0 else -1.0 if a < 0 else 0.0)
    if op in ('mad.f32', 'mad.f16'):
        return W(rnd(rnd(F(0) * F(1)) + F(2)))
    if base == 'cmps' or base == 'cmpv':
        ty, cond = op.split('.')[1], op.split('.')[2]
        if ty == 'f':
            a, b = F(0), F(1)
        elif ty == 's':
            a, b = I(0), I(1)
        else:
            a, b = U(0), U(1)
        r = {'lt': a < b, 'le': a <= b, 'gt': a > b, 'ge': a >= b, 'eq': a == b, 'ne': a != b}[cond]
        if ty == 'f' and cond == 'ne' and (math.isnan(a) or math.isnan(b)):
            r = True
        return W(1 if r else 0, 'u')
    if base == 'sel':
        c = U(1)
        ft = 'f' if op.endswith(('f32', 'f16')) else 'u'
        v = rd(quad, l, S[0] if c else S[2], i, ft)
        return W(v, ft)
    if op in ('add.u', 'add.s', 'sub.u', 'sub.s', 'and.b', 'or.b', 'xor.b', 'shl.b', 'shr.b', 'ashr.b',
              'max.u', 'min.u', 'max.s', 'min.s', 'mul.u24', 'mul.s24', 'mull.u', 'not.b', 'absneg.s'):
        if op == 'not.b':
            return W(~U(0), 'u')
        if op == 'absneg.s':
            return W(I(0), 'u')
        a, b = (I(0), I(1)) if op.endswith('.s') or op == 'mul.s24' else (U(0), U(1))
        v = {'add': lambda: a + b, 'sub': lambda: a - b, 'and': lambda: a & b, 'or': lambda: a | b,
             'xor': lambda: a ^ b, 'shl': lambda: a << (b & 31), 'shr': lambda: (a & 0xffffffff) >> (b & 31),
             'ashr': lambda: I(0) >> (b & 31), 'max': lambda: max(a, b), 'min': lambda: min(a, b),
             'mul': lambda: (a & 0xffffff) * (b & 0xffffff), 'mull': lambda: a * b}[base]()
        return W(v, 'u')
    if op in ('shrm', 'shlm', 'andg', 'shlg', 'mad.u24', 'mad.s24', 'madsh.m16', 'mad.u16', 'mad.s16'):
        a, b, c = U(0), U(1), U(2)
        v = {'shrm': lambda: ((b >> (a & 31)) & c), 'shlm': lambda: ((b << (a & 31)) & c),
             'andg': lambda: ((a & b) | c), 'shlg': lambda: ((b << (a & 31)) | c),
             'mad': lambda: (a & 0xffffff) * (b & 0xffffff) + c,
             'madsh': lambda: (((a & 0xffff) * (b >> 16)) << 16) + c}[base]()
        return W(v, 'u')
    if base in ('cov', 'mov'):
        t = op.split('.')[1]
        m = re.match(r'^([fsu])(\d+)([fsu])(\d+)$', t)
        st, sb, dt, db = m.group(1), int(m.group(2)), m.group(3), int(m.group(4))
        s = S[0]
        if st == 'f':
            v = rd(quad, l, s, i, 'f')
        elif st == 's':
            v = rd(quad, l, s, i, 's')
            if sb < 32 and s.kind == 'r' and not s.half:
                v = v & ((1 << sb) - 1)
                v = v - (1 << sb) if v >> (sb - 1) else v
        else:
            v = rd(quad, l, s, i, 'u')
            if sb < 32:
                v &= (1 << sb) - 1
        if dt == 'f':
            v = float(v)
            if db == 16:
                # round mode 0 (Mesa's ROUND_ZERO); (even) is round to nearest even
                cv_rtz = st == 'f' and sb == 32 and ins.round is None and HALF_RTZ & {'cov', 'all'}
                v = bits_f16(f16_bits_rtz(v) if cv_rtz else f16_bits(v))
            return W(v)
        if st == 'f':
            if math.isnan(v):
                v = 0
            elif math.isinf(v):
                v = (1 << (db - 1)) - 1 if v > 0 else -(1 << (db - 1))
            else:
                v = math.trunc(v)
            lo, hi = (-(1 << (db - 1)), (1 << (db - 1)) - 1) if dt == 's' else (0, (1 << db) - 1)
            v = min(max(v, lo), hi)
        return W(v, 'u')
    if op in SFU:
        a = F(0)
        if op == 'hlog2' and 'hlog2=0' in emu:
            return W(0.0)
        if op == 'hlog2' and 'hlog2=op' in emu:
            return W(a)
        try:
            if op == 'rcp' or op == 'hrcp':
                v = fdiv(1.0, a)
            elif op in ('rsq', 'hrsq'):
                v = math.nan if a < 0 else math.inf if a == 0 else 1 / math.sqrt(a)
            elif op == 'sqrt':
                v = math.nan if a < 0 else math.sqrt(a)
            elif op in ('log2', 'hlog2'):
                v = math.nan if a < 0 else -math.inf if a == 0 else math.log2(a)
            elif op in ('exp2', 'hexp2'):
                v = 0.0 if a == -math.inf else math.inf if a > 1000 else 2.0 ** a
            elif op == 'sin':
                v = math.sin(a)
            else:
                v = math.cos(a)
        except (ValueError, OverflowError):
            v = math.nan
        return W(rnd(v))
    if op.startswith('isam.s2en'):
        # framebuffer fetch: texture index (last source) = the render target's fb_fetch_texture slot;
        # integer pixel coordinates in src0, src0 + 1; RGBA8 unorm from the target's init pattern
        tidx = U(len(S) - 1)
        rt = [b for b in js['bindings'] if b.get('fb_fetch_texture') == tidx]
        if not rt:
            raise NotImplementedError(ins.line)
        rtn = 30 - tidx     # air2ir3: [[color(n)]] reads texture slot 30 - n (gen-sweep.py)
        x = rd(quad, l, S[0], 0, 'u')
        cc = Src(S[0].text)
        cc.num += 1
        y = rd(quad, l, cc, 0, 'u')
        tw, th, _, seed = sc['target']
        pitch_px = ((tw * 4 + 63) & ~63) // 4
        p = pattern(y * pitch_px + x, seed + rtn) if 0 <= x < tw and 0 <= y < th else 0
        vals = [float(struct.unpack('<f', struct.pack('<f', (p >> (8 * k) & 255) / 255.0))[0]) for k in range(4)]

        def w_fb(lane):     # component k at dst + k, as sam (the printed dst is component x's)
            for k in range(4):
                if ins.wrmask >> k & 1:
                    h = (f16_bits_rtz if 'fbrtz' in emu else f16_bits)(vals[k])
                    wr(quad, lane, d, k, bits_f16(h) if ins.ttype == 'f16' else vals[k], 'f')
        return w_fb
    if op.startswith('ldgb'):
        # ldgb.untyped.4d.u32.N dst, g[ssbo], byte offset (+ 0), dword offset
        ssbo = int(re.match(r'^g\[(\d+)\]$', S[0].text).group(1))
        n = int(op.split('.')[-1])
        at = rd(quad, l, S[1], 0, 'u')
        data = sc['buffers'].get(ssbo, b'')
        vals = [struct.unpack_from('<I', data, at + 4 * k)[0] if at + 4 * k + 4 <= len(data) else 0
                for k in range(n)]

        def w_ldgb(lane):
            for k, v in enumerate(vals):
                wr(quad, lane, d, k, v, 'u')
        return w_ldgb
    if base in ('sam', 'samb', 'saml', 'getsize') and op.split('.')[-1] in ('o', 's2en') or '.3d' in op:
        raise NotImplementedError(ins.line)    # texel offsets, bindless, 3D: not emulated
    if base in ('sam', 'samb', 'saml', 'getsize'):
        tslot = [s for s in S if s.kind == 't'][0].slot
        tex = sc['textures'][tslot]
        if base == 'getsize':
            lod = rd(quad, l, S[0], 0, 'u')
            vals = [max(1, tex[1] >> lod), max(1, tex[2] >> lod), 0, 0]
            ft = 'u'
        else:
            sslot = [s for s in S if s.kind == 's'][0].slot
            smp = smp_slot.get(sslot, dict(minf=0, magf=0, mipf=0, s=2, t=2, r=2, unnorm=0))
            c = S[0]
            u = rd(quad, l, c, 0, 'f')
            cc = Src(c.text)
            cc.num += 1
            v = rd(quad, l, cc, 0, 'f')
            vals = sample(tex, smp, u, v)
            ft = 'f'
        dd = d

        def w_sam(lane):
            for k in range(4):
                if ins.wrmask >> k & 1:
                    wr(quad, lane, dd, k, vals[k] if ft == 'u' else
                       (bits_f16(f16_bits(vals[k])) if ins.ttype == 'f16' else vals[k]), ft)
        return w_sam
    if op.startswith('ldc'):
        m = re.match(r'^ldc\.offset(\d)\.(\d)\.imm$', op)
        coff, n = int(m.group(1)), int(m.group(2))
        vec = rd(quad, l, S[0], 0, 'u')
        ubo = S[1].iimm
        data = quad.ubos.get(ubo, b'')
        vals = []
        for k in range(n):
            at = vec * 16 + (coff + k) * 4
            vals.append(struct.unpack_from('<I', data, at)[0] if at + 4 <= len(data) else 0)

        def w_ldc(lane):
            for k, v in enumerate(vals):
                wr(quad, lane, d, k, v, 'u')
        return w_ldc
    if op in ('dsx', 'dsy'):
        # coarse: lane 1 - lane 0 (x), lane 2 - lane 0 (y), as in the quad
        x = 1 if op == 'dsx' else 2
        vals = [rd(quad, k, S[0], i, 'f') for k in range(4)]
        base0 = l & ~x
        v = vals[base0 | x] - vals[base0]
        return W(rnd(v))
    raise NotImplementedError(ins.line)




# ------------------------------------------------------------------ driver
def read_rec(path):
    d = open(path, 'rb').read()
    tol = struct.unpack_from('<I', d, 12)[0]
    nrt, w, h = struct.unpack_from('<3I', d, 112 + 8 * 4)
    rts = []
    for r in range(nrt):
        _, cm, eo, _ = struct.unpack_from('<4I', d, 160 + 16 * r)
        rts.append((cm, struct.unpack_from(f'<{w * h}I', d, eo)))
    mo = struct.unpack_from('<I', d, 224)[0]
    return tol, w, h, rts, d[mo:mo + w * h]


def ref_inputs(a, scene):
    env = dict(os.environ, SWEEPREF_DUMPIN='1', SWEEPREF_NO_PERTURB='1')
    env.pop('SWEEPREF_TRACE', None)
    out = subprocess.run([a.sweepref, a.cache, scene, '/dev/null'], env=env, capture_output=True, text=True).stdout
    vals = {}
    for line in out.splitlines():
        if line.startswith('trace input '):
            f = line.split()
            vals.setdefault((int(f[2]), int(f[3])), {}).setdefault(f[4], [float(v) for v in f[5:9]])
    return vals


def setup(a, scene):
    sc = load_scene(scene)
    stem = sc['fs'][2][:-3]
    js = json.load(open(stem + '.json'))
    prog, labels = parse_asm(a.asm or stem + '.asm')
    c = [0] * (4 * max(js['constlen'], 1) + 64)
    for u in js['bindings']:
        if 'ubo_push' in u:
            data = sc['buffers'].get(u['block'], b'')
            for k in range(u['start'], u['end'], 4):
                at = u['const_offset'] // 4 + (k - u['start']) // 4
                if at < len(c):
                    c[at] = struct.unpack_from('<I', data, k)[0] if k + 4 <= len(data) else 0
        if 'immediates_at_vec4' in u:
            for k, v in enumerate(u['values']):
                c[4 * u['immediates_at_vec4'] + k] = int(v, 16)
    return sc, js, prog, labels, c


def run_quad(sc, js, prog, labels, c, inputs, qx, qy, emu, trace=False):
    b = js['bindings']
    quad = Quad(c, sc['buffers'])
    ins = [bb for bb in b if 'hw_input' in bb]
    args = {bb['slot']: bb['varying'] for bb in b if bb.get('kind') == 'air.fragment_input' and 'slot' in bb}

    lanes = []
    for l in range(4):
        px, py = qx + (l & 1), qy + (l >> 1)
        vals = inputs.get((px, py), {})
        vary, flat = {}, {}
        for hi in ins:
            if hi['sysval']:
                if hi['slot'] == 19:    # frag coord: x, y in 1/16 pixel (u32)
                    quad.r[l][hi['regid']] = int((px + 0.5) * 16)
                    quad.r[l][hi['regid'] + 1] = int((py + 0.5) * 16)
                continue
            if vals and hi['flat'] and args.get(f'VAR{hi["slot"] - 32}') not in vals:
                raise NotImplementedError('flat varying: sweepref does not dump those')
            v = vals.get(args.get(f'VAR{hi["slot"] - 32}'), [0.0] * 4)
            hv = [k[7:] for k in emu if k.startswith('helper=')]
            hl = [int(k[12:], 0) for k in emu if k.startswith('helperlanes=')]
            hc = [int(k[10:], 0) for k in emu if k.startswith('helperloc=')]
            helper = sc.get('mask') and sc['mask'][py * 32 + px] == 0 and (not hl or hl[0] >> l & 1)
            comps = [k for k in range(4) if hi['compmask'] >> k & 1]
            for j, k in enumerate(comps):
                vary[hi['inloc'] + j] = v[k]
                if hv and helper and (not hc or hc[0] >> (hi['inloc'] + j) & 1):
                    # helper lane (pixel outside the triangle): hypothesis for its varyings
                    vary[hi['inloc'] + j] = {'inf': math.inf, 'nan': math.nan, 'zero': 0.0,
                                             'big': 65504.0}.get(hv[0]) if hv[0] in ('inf', 'nan', 'zero', 'big') \
                        else float(hv[0])
                flat[hi['inloc'] + j] = f32_bits(v[k])
        for k in emu:     # varoff=LOC:D: add D to varying component LOC (interpolation error)
            if k.startswith('varoff='):
                loc, dv = k[7:].split(':')
                vary[int(loc)] = vary.get(int(loc), 0.0) + float(dv)
        lanes.append(dict(vary=vary, flat=flat))
    run(prog, labels, quad, lanes, sc, js, emu, trace)
    res = []
    for l in range(4):
        outs = {}
        for o in (bb for bb in b if 'hw_output' in bb):
            r = o['regid']
            vals = [bits_f16(quad.h[l][r + k]) if o['half'] else bits_f32(quad.r[l][r + k]) for k in range(4)]
            px = 0
            for k, v in enumerate(vals):
                q = 0 if math.isnan(v) else int(math.floor(min(max(v, 0.0), 1.0) * 255 + 0.5))
                px |= q << (8 * k)
            outs[o['slot'] - 4] = (px, vals)
        res.append(outs)
    return res


def maxdiff(p, q, cm):
    return max(abs((p >> (8 * k) & 255) - (q >> (8 * k) & 255)) for k in range(4) if cm >> k & 1)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('scene')
    ap.add_argument('pixel', nargs='?', help='X,Y (default: every covered pixel, against SCENE.rec)')
    ap.add_argument('--asm')
    ap.add_argument('--sweepref', default=os.path.join(REPO, 'build/oceangpu/sweep/sweepref'))
    ap.add_argument('--cache', default=os.path.join(REPO, 'build/metalsh/ocean-shaders.cache'))
    ap.add_argument('--emu', default='')
    ap.add_argument('--trace', action='store_true')
    a = ap.parse_args()
    emu = set(a.emu.split(',')) if a.emu else set()
    for k in emu:
        if k.startswith('hcround='):
            HALF_RTZ.add('hc' + k[8:])
        if k.startswith('f16rtz'):
            HALF_RTZ.update(k.split('=')[1].split('+') if '=' in k else ['all'])
    sc, js, prog, labels, c = setup(a, a.scene)
    inputs = ref_inputs(a, a.scene)
    rec = a.scene[:-6] + '.rec'
    tol, w, h, rts, mask = read_rec(rec) if os.path.exists(rec) else (1, 32, 32, [], b'')
    sc['mask'] = mask
    if a.pixel:
        x, y = (int(v) for v in a.pixel.split(','))
        res = run_quad(sc, js, prog, labels, c, inputs, x & ~1, y & ~1, emu, a.trace)
        l = (x & 1) | ((y & 1) << 1)
        for rt, (px, vals) in sorted(res[l].items()):
            exp = f' expected {rts[rt][1][y * w + x]:#x} mask {mask[y * w + x]}' if rt < len(rts) else ''
            print(f'emu rt {rt} x {x} y {y} got {px:#x}{exp}  ({", ".join(f"{v:.6g}" for v in vals)})')
        return
    bad, cov, first, mx = 0, 0, None, 0
    for qy in range(0, h, 2):
        for qx in range(0, w, 2):
            ls = [(qx + (l & 1), qy + (l >> 1)) for l in range(4)]
            if not any(mask[y * w + x] == 1 for x, y in ls):
                continue
            res = run_quad(sc, js, prog, labels, c, inputs, qx, qy, emu)
            for l, (x, y) in enumerate(ls):
                if mask[y * w + x] != 1:
                    continue
                cov += 1
                for rt, (cm, exp) in enumerate(rts):
                    if rt not in res[l]:
                        continue
                    dd = maxdiff(res[l][rt][0], exp[y * w + x], cm)
                    mx = max(mx, dd)
                    if dd > tol:
                        bad += 1
                        if first is None:
                            first = f'rt {rt} x {x} y {y} expected {exp[y * w + x]:#x} got {res[l][rt][0]:#x}'
    print(f'{sc["name"]}: emu cov {cov} bad {bad} max {mx}' + (f' first {first}' if first else ''))


if __name__ == '__main__':
    main()
