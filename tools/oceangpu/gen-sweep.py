#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""CoreAnimation shader sweep: M7 (docs/metal-m7-validation.md) for every pairing the
AOT shader cache can draw (docs/metal-shader-sweep.md).

    python3 -I tools/oceangpu/gen-sweep.py [--inputs BUILD] [-o OUT] [-j N] [--only REGEX]
                                           [--mesa] [--selfcheck N] [--keep] [--tex-pitch-align B]

For every fragment entry of build/metalsh/ocean-shaders.cache (QuartzCore's
default.metallib + the pipelinelib functions, tools/metalsh/mkcache.py) it picks a
cached vertex entry that writes all the varyings the fragment function reads (by
Metal varying name, with the same type), builds deterministic inputs (one
triangle in a 32 x 32 RGBA8 target, a vertex buffer, every constant/device buffer
filled field by field from the AIR struct_type_info with sane values, 32 x 32
textures with smooth patterns, samplers) and runs tools/oceangpu/sweepref, which
JIT-runs the two AIR functions for the expected image and emits the GPU stream with
tools/metalsh/ocean_a5xx_emit.c. The records are packed into
build/oceangpu/sweep/ocean-sweep.bin (read by tools/oceangpu/ogpu-sweep.c on the
phone) with a text report next to it. The file holds Apple-derived code and data:
it stays in build/, never in git.

Offline checks: every stream is decoded again with gen-pipe.py's a5xx.xml-checked
decoder (packet parity, every register named); --selfcheck N re-runs N tests and
requires bit-identical records (the reference against itself).

--inputs BUILD reads ocean-shaders.cache, cache-work/ and mesa/ under BUILD
(default: this checkout's build/, or $OCEAN_BUILD).
"""
import argparse
import concurrent.futures as cf
import hashlib
import importlib.util
import json
import os
import re
import struct
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))

W = H = 32
MAGIC_FILE = 0x5057534f     # 'OSWP'
MAGIC_REC = 0x5457534f      # 'OSWT'
VERSION = 1
HEADER = 64

# record flags (sweepref.cpp)
FLAGS = ['fbfetch', 'deriv', 'vs_ssbo', 'linear', 'transc', 'flat', 'branch', 'ldc', 'indirect', 'mrt', 'kill',
         'vertex_id']

# diagnostic variants of a test (name suffix, Mesa's emitter choices, extra OA5_COMPAT_* bits):
# pl213 (boot 102: half of the expected value at the quad holding a triangle vertex, 29 pixels)
# with all helper invocations of a quad (LODPIXMASK, 4) and with Mesa's FOUR_QUADS FS threads,
# as the driver runs it (docs/metal-shader-sweep.md section 13)
DIAG = {'pl213:fixed_frag_lph_cpf<pl005:fixed_vert_lph_spc': [('+lodpix', 0, 4), ('+mesa', 1, 0),
                                                              ('+mesa+lodpix', 1, 4)]}

# geometry: pixel coordinates (window y down), on a 1/4 grid
TRI = [(1.75, 1.25), (30.25, 3.75), (4.75, 30.25)]
TC0 = [(0.125, 0.0625), (1.1875, 0.1875), (0.1875, 1.25)]      # crosses |tc| = 1 (circle masks)
TC1 = [(0.8125, 0.875), (-0.125, 0.6875), (0.625, -0.1875)]
COL = [(240, 60, 30, 255), (40, 200, 80, 200), (30, 70, 230, 144)]
MVP = [1 / 16, 0, 0, 0, 0, -1 / 16, 0, 0, 0, 0, 1, 0, -1, 1, 0, 1]   # column major: pixel -> Metal NDC


# ---------------------------------------------------------------- inputs
def h32(*parts):
    return int.from_bytes(hashlib.sha256('/'.join(map(str, parts)).encode()).digest()[:4], 'little')


def frac_value(*key):
    """deterministic value in [0.2, 0.8], a multiple of 1/256 (exact in half and float)"""
    return (51 + h32(*key) % 154) / 256


TEXALIGN = [0]   # --tex-pitch-align: texture row alignment in bytes (0: sweep-emit's, Mesa's fd5 layout)
ATTEMPT = [0]     # vertex-pulling scenes are retried with other data when the reference rejects the geometry


def pixel_value(*key):
    """deterministic value in [4, 28] (narrower on retries), a multiple of 1/4"""
    a = ATTEMPT[0]
    half = max(2.0, 12.0 - 2.5 * a)
    return 16 - half + (h32(*key, a) % (int(8 * half) + 1)) / 4


def half_bits(x):
    return struct.unpack('<H', struct.pack('<e', x))[0]


SCALARS = {'float': ('f', 4), 'half': ('e', 2), 'int': ('i', 4), 'uint': ('I', 4), 'short': ('h', 2),
           'ushort': ('H', 2), 'char': ('b', 1), 'uchar': ('B', 1), 'bool': ('B', 1)}


def parse_type(t):
    """'float4x4' -> ('float', cols 4, rows 4); 'half2' -> ('half', 1, 2); None if unknown"""
    t = t.replace('packed_', '')
    m = re.fullmatch(r'(float|half|int|uint|short|ushort|char|uchar|bool)(\d)?(?:x(\d))?', t)
    if not m:
        return None
    base, a, b = m.group(1), m.group(2), m.group(3)
    if b:
        return base, int(a), int(b)
    return base, 1, int(a) if a else 1


def fill_value(name, typ, size, buf, off, key, device):
    """write one (non-struct) field; size = bytes of the field"""
    pt = parse_type(typ)
    if pt is None:
        return
    base, cols, rows = pt
    fmt, esz = SCALARS[base]
    lname = name.lower()
    col_stride = size // cols if cols else size
    if rows == 3 and cols == 1:
        col_stride = size
    vals = []
    for c in range(cols):
        for r in range(rows):
            vals.append((c, r))
    for c, r in vals:
        at = off + c * col_stride + r * esz
        if at + esz > len(buf):
            continue
        if fmt in 'fe':
            if 'mvp' in lname and cols == 4 and rows == 4:
                v = MVP[c * 4 + r]
            elif cols > 1:              # other matrices: near identity (colour matrices stay in range)
                v = 0.75 if c == r else 0.0625
            elif 'lod_bias' in lname:
                v = 0.0
            elif lname in ('texture_matrix', 'texmat', 'texmat0', 'texmat1', 'chroma_matrix'):
                v = (1.0, 1.0, 0.0, 0.0)[r]
            elif rows == 4 and re.search(r'rect|clamp|coord|bound', lname) and not device:
                v = (0.25, 0.3125, 0.75, 0.8125)[r]     # (min.xy, max.xy): a clamp rectangle
            elif rows == 2 and re.search(r'range|clamp', lname) and not device:
                v = (0.0625, 0.9375)[r]                 # (lo, hi)
            elif device:                # vertex-pulling data: pixel coordinates
                v = pixel_value(*key, name, c, r)
            else:
                v = frac_value(*key, name, c, r)
            struct.pack_into('<' + fmt, buf, at, v)
        else:
            struct.pack_into('<' + fmt, buf, at, 1)


def fill_struct(fields, buf, base, key, device):
    for f in fields:
        off, size, count, typ, name, sub = f
        n = max(count, 1)
        for k in range(n):
            at = base + off + k * size
            if sub is not None:
                fill_struct(sub, buf, at, key + (name, k), device)
            else:
                fill_value(name, typ, size, buf, at, key + (k,), device)


# ---------------------------------------------------------------- .ll metadata
def md_nodes(ll):
    nodes = {}
    for m in re.finditer(r'^!(\d+) = (?:distinct )?!\{(.*)\}$', ll, re.M):
        nodes[int(m.group(1))] = split_md(m.group(2))
    named = {m.group(1): split_md(m.group(2)) for m in re.finditer(r'^!([a-z][\w.]*) = !\{(.*)\}$', ll, re.M)}
    return nodes, named


def split_md(s):
    out, cur, depth, q = [], '', 0, False
    for ch in s:
        if ch == '"':
            q = not q
        if not q and ch in '({[<':
            depth += 1
        if not q and ch in ')}]>':
            depth -= 1
        if ch == ',' and depth == 0 and not q:
            out.append(cur.strip())
            cur = ''
        else:
            cur += ch
    if cur.strip():
        out.append(cur.strip())
    return out


def md_int(t):
    m = re.fullmatch(r'i\d+ (-?\d+)', t)
    return int(m.group(1)) if m else None


def md_str(t):
    m = re.fullmatch(r'!"(.*)"', t)
    return m.group(1) if m else None


def md_ref(t):
    m = re.fullmatch(r'!(\d+)', t)
    return int(m.group(1)) if m else None


def parse_struct(nodes, n, depth=0):
    toks = nodes[n]
    out, i = [], 0
    while i < len(toks):
        sub = None
        if md_str(toks[i]) == 'air.struct_type_info':
            sub = parse_struct(nodes, md_ref(toks[i + 1]), depth + 1) if depth < 8 else []
            i += 2
        off, size, count = md_int(toks[i]), md_int(toks[i + 1]), md_int(toks[i + 2])
        typ, name = md_str(toks[i + 3]), md_str(toks[i + 4])
        out.append((off, size, count, typ, name, sub))
        i += 5
    return out


def arg_structs(ll):
    """argument number -> struct field list (from air.struct_type_info), for the entry point"""
    nodes, named = md_nodes(ll)
    ent = named.get('air.vertex') or named.get('air.fragment')
    if not ent:
        return {}
    fn = nodes[md_ref(ent[0])]
    args = nodes[md_ref(fn[2])]
    out = {}
    for a in args:
        toks = nodes[md_ref(a)]
        no = md_int(toks[0])
        for k, t in enumerate(toks):
            if md_str(t) == 'air.struct_type_info':
                out[no] = parse_struct(nodes, md_ref(toks[k + 1]))
    return out


# ---------------------------------------------------------------- the cache's entries
class Fn:
    def __init__(self, lib, name, work):
        self.lib, self.name = lib, name
        d = os.path.join(work, lib.replace('/', '_'))
        self.bc = os.path.join(d, name + '.bc')
        self.json = json.load(open(os.path.join(d, name + '.json')))
        self.b = self.json['bindings']
        self.args = [b for b in self.b if 'arg' in b]
        self.outs = [b for b in self.b if 'out' in b]
        self.stage = self.json['stage']
        self._ll = None

    @property
    def short(self):
        lib = self.lib.replace('pipelinelib/', 'pl').replace('QuartzCore-default', 'qc')
        return f'{lib}:{self.name}'

    def ll(self, tmp):
        if self._ll is None:
            path = os.path.join(tmp, self.lib.replace('/', '_') + '__' + self.name + '.ll')
            if not os.path.exists(path):
                subprocess.run(['llvm-dis', self.bc, '-o', path], check=True)
            self._ll = open(path).read()
        return self._ll

    def varyings_out(self):
        return {b['varying']: None for b in self.outs if b['kind'] == 'air.vertex_output' and 'varying' in b}

    def has_fc_outputs(self):
        return any(b['kind'] == 'air.vertex_output' and 'varying' not in b for b in self.outs)

    def uses_vertex_id(self):
        return any(b['kind'] in ('air.vertex_id', 'air.instance_id') for b in self.args)


def vs_out_types(vs, tmp):
    """varying name -> MSL type of the VS output (from the .ll return struct)"""
    ll = vs.ll(tmp)
    nodes, named = md_nodes(ll)
    fn = nodes[md_ref(named['air.vertex'][0])]
    outs = nodes[md_ref(fn[1])]
    res = {}
    for o in outs:
        toks = nodes[md_ref(o)]
        if md_str(toks[0]) == 'air.vertex_output':
            name = md_str(toks[1])
            for k, t in enumerate(toks):
                if md_str(t) == 'air.arg_type_name':
                    res[name] = md_str(toks[k + 1])
    return res


def vs_written(vs, tmp):
    """indices of the VS return struct that the function writes (None: all / unknown). Some CA
    vertex functions declare an output and leave it undef (std_vert0_lph's texcoord0_0): ir3
    writes 0 there and the CPU reference whatever its stack held, so such a varying must not
    feed a fragment function."""
    ll = vs.ll(tmp)
    m = re.search(r'^define [^\n]*@' + re.escape(vs.name) + r'\(.*?^}', ll, re.M | re.S)
    if not m:
        return None
    body = m.group(0)
    r = re.search(r'^\s*ret \S.* (%[\w.]+)$', body, re.M)
    if not r:
        return None
    ins = {}
    for q in re.finditer(r'^\s*(%[\w.]+) = insertvalue (<?\{.*?\}>?) (\S+), .*, (\d+)$', body, re.M):
        ins[q.group(1)] = (q.group(3), int(q.group(4)))
    cur, written = r.group(1), set()
    while cur in ins:
        cur, k = ins[cur]
        written.add(k)
    return written if cur in ('undef', 'poison') else None


SPECIALISED = [0]


def load_entries(cache_txt, work):
    """one Fn per unspecialised cache entry (its first library), from the cache report;
    entries with function-constant values (mkcache.py's CA sets) are counted, not swept"""
    fns = []
    for ln in open(cache_txt):
        p = ln.split()
        if len(p) < 4 or p[0] == 'FAIL' or ':' not in p[2]:
            continue
        if p[1] != '0' * 16:
            SPECIALISED[0] += 1
            continue
        lib, name = p[2].split(':', 1)
        if lib.replace('/', '_') != re.sub(r'[^A-Za-z0-9_.-]', '_', lib):
            continue
        try:
            fns.append(Fn(lib, name, work))
        except FileNotFoundError:
            print(f'gen-sweep: no cache-work files for {p[2]}', file=sys.stderr)
    return fns


# ---------------------------------------------------------------- pairing
def pick_vs(fs, vss, tmp):
    need = {b['varying']: b['type'] for b in fs.args if b['kind'] == 'air.fragment_input'}
    cands = []
    for vs in vss:
        if vs.has_fc_outputs():
            continue
        types = vs_out_types(vs, tmp)
        if any(v not in types or types[v] != t for v, t in need.items()):
            continue
        written = vs_written(vs, tmp)
        if written is not None and any(o['out'] not in written for o in vs.outs
                                       if o.get('varying') in need):
            continue
        extra = len(types) - len(need)
        same_family = vs.lib.startswith('pipelinelib') == fs.lib.startswith('pipelinelib')
        cands.append((vs.uses_vertex_id(), not same_family, extra, vs.lib, vs.name, vs))
    if not cands:
        return None
    cands.sort(key=lambda c: c[:5])
    return cands[0][-1]


VFMT = {'float4': (31, 16), 'float2': (29, 8), 'float': (28, 4), 'half4': (9, 4), 'float3': (30, 12)}


def scene_text(idx, vs, fs, tmp, nrt):
    key = (fs.lib, fs.name)
    L = [f'name {fs.short}<{vs.short}',
         f'vs {vs.lib} {vs.name} {vs.bc}',
         f'fs {fs.lib} {fs.name} {fs.bc}',
         f'target {W} {H} {nrt} {idx * 16 + 1}',
         f'viewport 0 0 {W} {H} 0 1',
         'tol 1',
         'timeout 1000'] + ([f'texalign {TEXALIGN[0]}'] if TEXALIGN[0] else [])
    # vertex buffer; texture coordinates in texels (32 x 32 textures) when the fragment function
    # samples with a coord::pixel constexpr sampler (asg_*), else most taps clamp to the edge
    tcscale = 32 if any(int(b['packed_state'], 16) >> 15 & 1 for b in fs.b if 'constexpr_sampler' in b) else 1
    attrs = [b for b in vs.args if b['kind'] == 'air.vertex_input']
    off, lay = 0, []
    for b in attrs:
        if b['type'] not in VFMT:
            raise ValueError(f'vertex input type {b["type"]}')
        f, sz = VFMT[b['type']]
        lay.append((b, f, off))
        off += sz
    stride = (off + 3) & ~3
    vb = bytearray(stride * 3)
    for v in range(3):
        for b, f, o in lay:
            at = v * stride + o
            n = b['name']
            if n == 'position':
                struct.pack_into('<4f', vb, at, TRI[v][0], TRI[v][1], 0.25, 1.0)
            elif n == 'color' and f == 9:
                struct.pack_into('<4B', vb, at, *COL[v])
            elif n == 'color':      # float colour (the _lpf vertex functions): the same values
                cnt = {31: 4, 30: 3, 29: 2, 28: 1}[f]
                struct.pack_into(f'<{cnt}f', vb, at, *(c / 255 for c in COL[v][:cnt]))
            elif n.startswith('texcoord'):
                tc = TC1 if n.endswith('1') else TC0
                struct.pack_into('<2f', vb, at, *(x * tcscale for x in tc[v]))
            elif n == 'point_size':
                struct.pack_into('<f', vb, at, 1.0)
            elif f == 9:
                struct.pack_into('<4B', vb, at, *(h32(*key, n, v, c) & 255 for c in range(4)))
            else:
                cnt = {31: 4, 30: 3, 29: 2, 28: 1}[f]
                struct.pack_into(f'<{cnt}f', vb, at, *(frac_value(*key, n, v, c) for c in range(cnt)))
    if attrs:
        L.append(f'vbuf {stride} 3 {vb.hex()}')
        for b, f, o in lay:
            L.append(f'attr {b["attribute"]} {f} {o}')
    else:
        L.append('vbuf 0 3')
    # buffers, textures, samplers
    for st, fn in (('vs', vs), ('fs', fs)):
        structs = arg_structs(fn.ll(tmp))
        seen_t, seen_s = set(), set()
        for b in fn.args:
            if b['kind'] == 'air.buffer':
                size = b.get('buffer_size') or b.get('type_size') or 0
                device = b.get('as') == 1 or (st == 'vs' and vs.uses_vertex_id() and parse_type(b.get('type', '')) is None
                                              and 'Uniforms' not in b.get('type', ''))   # vertex-pulling data: pixels
                if not size or b.get('type') == 'void':
                    size = 4096
                if not b.get('buffer_size') and b.get('as') == 2:
                    # a constant pointer without a dereferenceable size can be an array (CA's
                    # colorP colour programs index up to 44 vec4 of a 'float4'/'half4' argument):
                    # fill as far as the push range reaches when that is past the minimum range
                    # (64 bytes). Bytes past the type were zeros before, so the transfer functions
                    # only ran powr(0, 0) (NaN on the GPU, 1 in the reference).
                    ends = [u['end'] for u in fn.b if 'ubo_push' in u and u.get('block') == b['index']]
                    if ends and max(ends) > 64:
                        size = max(size, max(ends))
                size = (size + 15) & ~15
                buf = bytearray(size)
                if b['arg'] in structs:
                    fill_struct(structs[b['arg']], buf, 0, (fs.lib, fs.name, st, b['index']), device)
                else:
                    typ = b.get('type', 'float')
                    pt = parse_type(typ)
                    esz = b.get('type_size') or 4
                    if pt is None:          # raw / unknown element: floats
                        typ, esz = 'float', 4
                    for k in range(size // esz):
                        fill_value(b['name'], typ, esz, buf, k * esz, (fs.lib, fs.name, st, b['index'], k), device)
                L.append(f'buffer {st} {b["index"]} {buf.hex()}')
            elif b['kind'] == 'air.texture' and b['index'] not in seen_t:
                seen_t.add(b['index'])
                if not b['type'].startswith('texture2d<') or 'sample' not in b['type'] and 'read' not in b['type']:
                    raise ValueError(f'texture type {b["type"]}')
                fmt = 80 if (idx + b['index']) % 2 else 70
                L.append(f'texture {st} {b["index"]} {fmt} 32 32 {texture(idx, b["index"], fmt).hex()}')
            elif b['kind'] == 'air.sampler' and b['index'] not in seen_s:
                seen_s.add(b['index'])
                lin = (idx + b['index']) % 2
                L.append(f'sampler {st} {b["index"]} {lin} {lin} 0 0 0 0 0')
    return '\n'.join(L) + '\n'


def texture(idx, slot, fmt):
    """32 x 32, smooth (neighbouring texels differ by <= 8/255 per channel), alpha varies"""
    t = bytearray(32 * 32 * 4)
    s = (idx * 7 + slot * 13) % 32
    for y in range(32):
        for x in range(32):
            r = 24 + 6 * x + s
            g = 32 + 5 * y + 2 * s
            b = 200 - 3 * x - 2 * y
            a = 255 - 4 * ((x + y + s) % 32)
            px = [min(255, max(0, v)) for v in (r, g, b, a)]
            if fmt == 80:
                px = [px[2], px[1], px[0], px[3]]
            t[(y * 32 + x) * 4:(y * 32 + x) * 4 + 4] = bytes(px)
    return t


def skip_reason(fs):
    for b in fs.args:
        if b['kind'] == 'air.texture' and not b['type'].startswith('texture2d<'):
            return f'texture type {b["type"]}'
        if b['kind'] == 'air.texture' and 'write' in b['type']:
            return 'writable texture'
        if b['kind'] in ('air.point_coord', 'air.front_facing', 'air.sample_id'):
            return f'argument {b["kind"]}'
    if any(b['kind'] != 'air.render_target' for b in fs.outs):
        return 'non-colour output'
    if not fs.outs:
        return 'no colour output'
    return None


# ---------------------------------------------------------------- records / file
def parse_record(b):
    v = struct.unpack_from('<4I', b, 0)
    if v[0] != MAGIC_REC or v[1] != len(b):
        raise ValueError('bad record')
    r = {'flags': v[2], 'tol': v[3], 'name': b[16:112].split(b'\0')[0].decode()}
    (r['buf_size'], r['ib_off'], r['ib_ndw'], r['timeout'], r['nchunks'], r['chunks_off'], r['nrel'], r['rel_off'],
     r['nrt'], r['w'], r['h'], r['pitch']) = struct.unpack_from('<12I', b, 112)
    r['rt'] = [struct.unpack_from('<4I', b, 160 + 16 * i) for i in range(r['nrt'])]
    r['mask_off'], r['covered'], r['dontcare'], r['distinct'] = struct.unpack_from('<4I', b, 224)
    r['chunks'] = [struct.unpack_from('<4I', b, r['chunks_off'] + 16 * i) for i in range(r['nchunks'])]
    # the IB as the client builds it: a zero fill, then the data chunks (sweepref drops zero
    # runs of 256 bytes and more, so an IB with inline zero constants spans several chunks)
    lo, hi = r['ib_off'], r['ib_off'] + 4 * r['ib_ndw']
    ib = bytearray(hi - lo)
    for at, size, src, kind in r['chunks']:
        if kind == 0 and at < hi and at + size > lo:
            s0, s1 = max(at, lo), min(at + size, hi)
            ib[s0 - lo:s1 - lo] = b[src + s0 - at:src + s1 - at]
    r['ib'] = list(struct.unpack(f'<{r["ib_ndw"]}I', ib))
    return r


def pack(records, path, ident):
    n = len(records)
    index_off = HEADER
    at = (index_off + 8 * n + 63) & ~63
    index, body = [], bytearray()
    for rec in records:
        index.append((at + len(body), len(rec)))
        body += rec
        body += bytes((-len(body)) % 64)
    total = at + len(body)
    hdr = struct.pack('<6I', MAGIC_FILE, VERSION, n, HEADER, index_off, total) + struct.pack('<2I', W, H)
    hdr += ident.encode()[:31].ljust(32, b'\0')
    hdr = hdr.ljust(HEADER, b'\0')
    out = bytearray(hdr) + b''.join(struct.pack('<2I', *x) for x in index)
    out += bytes(at - len(out))
    out += body
    assert len(out) == total
    with open(path, 'wb') as f:
        f.write(out)
    return total


def run_one(args):
    sweepref, cache, scene, rec, mesa = args
    cmd = [sweepref, cache, scene, rec] + (['--mesa'] if mesa else [])
    t = time.time()
    p = subprocess.run(cmd, capture_output=True, text=True)
    return p.returncode, p.stdout, p.stderr, time.time() - t


def risk_order(r):
    f = r['flags']
    risky = 0
    for bit, w in ((4, 64), (2048, 64), (1024, 16), (64, 16), (128, 8), (256, 4), (1, 2), (512, 2), (2, 1)):
        if f & bit:
            risky += w
    return risky


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--inputs', default=os.environ.get('OCEAN_BUILD', os.path.join(REPO, 'build')))
    ap.add_argument('-o', '--out', default=os.path.join(REPO, 'build/oceangpu/sweep/ocean-sweep.bin'))
    ap.add_argument('-j', type=int, default=os.cpu_count() or 4)
    ap.add_argument('--only', help='regex on the fragment function (lib:name)')
    ap.add_argument('--mesa', action='store_true', help="Mesa's FS thread size / varying mask instead of M7's")
    ap.add_argument('--selfcheck', type=int, default=8, help='re-run N tests, records must be identical')
    ap.add_argument('--keep', action='store_true', help='keep the per-test scene/record/log files')
    ap.add_argument('--tex-pitch-align', type=int, default=0,
                    help='texture row alignment in bytes, a multiple of 64 (default: Mesa layout, 256)')
    a = ap.parse_args()
    if a.tex_pitch_align % 64:
        sys.exit('gen-sweep: --tex-pitch-align must be a multiple of 64')
    TEXALIGN[0] = a.tex_pitch_align
    cache = os.path.join(a.inputs, 'metalsh/ocean-shaders.cache')
    work = os.path.join(a.inputs, 'metalsh/cache-work')
    mesa_dir = os.path.join(a.inputs, 'mesa')
    outdir = os.path.dirname(os.path.abspath(a.out))
    tmp = os.path.join(outdir, 'work')
    os.makedirs(tmp, exist_ok=True)
    sweepref = os.path.join(REPO, 'build/oceangpu/sweep/sweepref')
    for p in (cache, work, sweepref):
        if not os.path.exists(p):
            sys.exit(f'gen-sweep: {p} missing (tools/metalsh/mkcache.py, tools/oceangpu/build-sweep.sh)')

    fns = load_entries(cache + '.txt', work)
    vss = [f for f in fns if f.stage == 'MESA_SHADER_VERTEX']
    fss = [f for f in fns if f.stage == 'MESA_SHADER_FRAGMENT']
    if a.only:
        fss = [f for f in fss if re.search(a.only, f'{f.lib}:{f.name}')]
    print(f'gen-sweep: {len(fns)} unspecialised cache entries, {len(vss)} vertex, {len(fss)} fragment'
          f'{f" ({SPECIALISED[0]} function-constant variants not swept)" if SPECIALISED[0] else ""}')

    report, jobs, skipped = [], [], []
    for idx, fs in enumerate(sorted(fss, key=lambda f: (f.lib, f.name))):
        why = skip_reason(fs)
        if why:
            skipped.append((fs.short, '-', why))
            continue
        vs = pick_vs(fs, vss, tmp)
        if not vs:
            skipped.append((fs.short, '-', 'no cached vertex function writes its varyings'))
            continue
        nrt = 1 + max([b.get('rt', 0) for b in fs.outs] + [30 - b['fb_fetch_texture'] for b in fs.args
                                                             if b['kind'] == 'air.render_target'])
        jobs.append((idx, fs, vs, os.path.join(tmp, f'{idx:03d}'), nrt))

    # vertex functions no fragment pairing picked: one extra test each, with the simplest
    # fragment function whose varyings they write
    used = {id(j[2]) for j in jobs}
    for k, vs in enumerate(sorted(vss, key=lambda f: (f.lib, f.name))):
        if id(vs) in used or vs.has_fc_outputs() or a.only:
            continue
        types = vs_out_types(vs, tmp)
        best = None
        for fs in fss:
            if skip_reason(fs):
                continue
            need = {b['varying']: b['type'] for b in fs.args if b['kind'] == 'air.fragment_input'}
            if any(v not in types or types[v] != t for v, t in need.items()):
                continue
            if any(b['kind'] == 'air.render_target' for b in fs.args):
                continue
            cost = (-len(need), len(fs.args), fs.lib, fs.name)
            if best is None or cost < best[0]:
                best = (cost, fs)
        if not best:
            skipped.append(('-', vs.short, 'vertex function: no cached fragment function reads only its varyings'))
            continue
        fs = best[1]
        nrt = 1 + max(b.get('rt', 0) for b in fs.outs)
        idx = 1000 + k
        jobs.append((idx, fs, vs, os.path.join(tmp, f'{idx:04d}'), nrt))

    t0 = time.time()
    results, pending = {}, jobs
    retry = re.compile(r'outside the clip volume|only \d+ comparable|degenerate triangle')
    for attempt in range(6):
        ATTEMPT[0] = attempt
        todo = []
        for i, fs, vs, b, nrt in pending:
            try:
                text = scene_text(i, vs, fs, tmp, nrt)
            except ValueError as e:
                skipped.append((fs.short, vs.short, str(e)))
                continue
            with open(b + '.scene', 'w') as f:
                f.write(text)
            todo.append((i, fs, vs, b, nrt))
        with cf.ThreadPoolExecutor(a.j) as ex:
            futs = {ex.submit(run_one, (sweepref, cache, b + '.scene', b + '.rec', a.mesa)): (i, fs, vs, b, nrt)
                    for i, fs, vs, b, nrt in todo}
            for fu in cf.as_completed(futs):
                i = futs[fu][0]
                results[i] = fu.result() + (attempt,)
                with open(futs[fu][3] + '.log', 'w') as f:
                    f.write(results[i][1] + results[i][2])
        pending = [j for j in todo if results[j[0]][0] == 3 and j[2].uses_vertex_id() and retry.search(results[j[0]][1])]
        if not pending:
            break
    # diagnostic variants: the same scene with other emitter choices (diag MESA COMPAT), for
    # telling hardware behaviours apart on the phone (docs/metal-shader-sweep.md section 13)
    if not a.only:
        dj = []
        for i, fs, vs, b, nrt in list(jobs):
            for k, (suffix, mesa, compat) in enumerate(DIAG.get(f'{fs.short}<{vs.short}', [])):
                if i not in results or results[i][0] != 0:
                    continue
                L = open(b + '.scene').read().splitlines()
                L = [f'name {fs.short}<{vs.short}{suffix}' if ln.startswith('name ') else ln for ln in L]
                L.append(f'diag {mesa} {compat}')
                db = os.path.join(tmp, f'{2000 + 10 * i + k:05d}')
                with open(db + '.scene', 'w') as f:
                    f.write('\n'.join(L) + '\n')
                dj.append((2000 + 10 * i + k, fs, vs, db, nrt))
        for j in dj:
            results[j[0]] = run_one((sweepref, cache, j[3] + '.scene', j[3] + '.rec', a.mesa)) + (0,)
            with open(j[3] + '.log', 'w') as f:
                f.write(results[j[0]][1] + results[j[0]][2])
        jobs += dj
    t_ref = time.time() - t0

    records, errors = [], []
    for i, fs, vs, b, nrt in jobs:
        if i not in results:
            continue
        rc, so, se, dt, attempt = results[i]
        if rc == 0:
            rec = open(b + '.rec', 'rb').read()
            records.append((i, fs, vs, rec, parse_record(rec), dt))
        elif rc == 3:
            why = next((ln[6:] for ln in so.splitlines() if ln.startswith('skip: ')), 'skipped')
            skipped.append((fs.short, vs.short, why + (f' (after {attempt + 1} input sets)' if attempt else '')))
        else:
            errors.append((fs.short, vs.short, (se.strip().splitlines() or ['exit %d' % rc])[-1]))

    # offline check 1: decode every stream with gen-pipe's XML-checked decoder
    decode_ok = None
    if os.path.isdir(mesa_dir):
        spec = importlib.util.spec_from_file_location('genpipe', os.path.join(HERE, 'gen-pipe.py'))
        gp = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(gp)
        db = gp.Db(mesa_dir)
        decode_ok = 0
        for i, fs, vs, rec, r, dt in records:
            try:
                gp.dump(db, r['ib'], [], os.path.join(tmp, 'decode.dump'))
                decode_ok += 1
            except SystemExit as e:
                errors.append((fs.short, vs.short, f'stream decode: {e}'))
        bad = {e[0] for e in errors}
        records = [x for x in records if x[1].short not in bad]

    # offline check 2: the reference against itself
    same = 0
    chk = records[:: max(1, len(records) // a.selfcheck)][:a.selfcheck] if a.selfcheck else []
    for i, fs, vs, rec, r, dt in chk:
        b = os.path.join(tmp, f'{i:03d}')
        rc, so, se, _ = run_one((sweepref, cache, b + '.scene', b + '.again', a.mesa))
        if rc == 0 and open(b + '.again', 'rb').read() == rec:
            same += 1
        else:
            errors.append((fs.short, vs.short, 'record differs when the reference runs again'))

    records.sort(key=lambda x: (risk_order(x[4]), x[1].lib, x[1].name))
    git = subprocess.run(['git', '-C', REPO, 'rev-parse', '--short', 'HEAD'], capture_output=True, text=True)
    ident = f'{time.strftime("%Y-%m-%d", time.gmtime())} {git.stdout.strip() or "nogit"}'
    total = pack([x[3] for x in records], a.out, ident)

    # report
    lines = [f'# {a.out}: {len(records)} tests, {total} bytes, {ident}',
             f'# {len(fss)} fragment entries, {len(vss)} vertex entries: {len(records)} tests '
             f'({sum(1 for x in records if x[0] < 1000)} fragment pairings + '
             f'{sum(1 for x in records if 1000 <= x[0] < 2000)} for otherwise unused vertex functions + '
             f'{sum(1 for x in records if x[0] >= 2000)} diagnostic variants), '
             f'{len(skipped)} skipped, {len(errors)} errors; reference + emitter {t_ref:.1f} s with -j {a.j}',
             f'# stream decode (a5xx.xml): {decode_ok} ok; reference self-check: {same}/{len(chk)} identical',
             '# n  flags  covered dontcare distinct  ib_dw  buf  name']
    flagcount = {f: 0 for f in FLAGS}
    for n, (i, fs, vs, rec, r, dt) in enumerate(records):
        fl = ','.join(f for k, f in enumerate(FLAGS) if r['flags'] >> k & 1) or '-'
        for k, f in enumerate(FLAGS):
            flagcount[f] += r['flags'] >> k & 1
        lines.append(f'{n:3d} {r["flags"]:#06x} {r["covered"]:4d} {r["dontcare"]:4d} {r["distinct"]:4d} '
                     f'{r["ib_ndw"]:5d} {r["buf_size"]:6d}  {r["name"]}  [{fl}]')
    lines.append('# flags: ' + ', '.join(f'{f} {c}' for f, c in flagcount.items()))
    for s in sorted(skipped):
        lines.append(f'SKIP {s[0]} <{s[1]}: {s[2]}')
    for e in sorted(errors):
        lines.append(f'ERROR {e[0]} <{e[1]}: {e[2]}')
    with open(os.path.splitext(a.out)[0] + '.txt', 'w') as f:
        f.write('\n'.join(lines) + '\n')
    reasons = {}
    for s in skipped:
        k = re.sub(r'\d+', 'N', s[2])[:70]
        reasons[k] = reasons.get(k, 0) + 1
    print('\n'.join(lines[:3]))
    print('# flags: ' + ', '.join(f'{f} {c}' for f, c in flagcount.items()))
    for k, v in sorted(reasons.items(), key=lambda x: -x[1]):
        print(f'  skipped {v:3d}: {k}')
    for e in errors[:20]:
        print(f'  ERROR {e[0]} <{e[1]}: {e[2]}')
    if not a.keep:
        for fn in os.listdir(tmp):
            if fn.endswith(('.rec', '.again', '.dump')):
                os.remove(os.path.join(tmp, fn))
    return 0 if records else 1


if __name__ == '__main__':
    sys.exit(main())
