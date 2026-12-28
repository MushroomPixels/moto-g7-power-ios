#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Generate A506 draw streams for real CoreAnimation shader pairs (GPU milestone M7).

    python3 -I tools/oceangpu/gen-pipe.py MESA_DIR SHADER_DIR OUT_DIR

SHADER_DIR holds what tools/metalsh/air2ir3 made of the pipelinelib functions
named in PIPES below (<fn>.bin / <fn>.json / <fn>.asm, see build-m7.sh). For
every pipeline this writes, into OUT_DIR:

  ogpu_pipe.h      the command stream (with a relocation table instead of
                   in-band address placeholders), shader code, vertex buffer
                   and texture contents, for tools/oceangpu/ogpu-pipe.c
  <pipe>.scene     the same vertex/constant/texture data as plain text, the
                   input of the CPU reference (tools/oceangpu/airref.cpp)

gen-tri.py (M5) is the base: every register write names its register AND its
offset and both are checked against Mesa's a5xx.xml (MIT). New here: register
values are built from named bitfields (checked against a5xx.xml /
adreno_common.xml / adreno_pm4.xml: field name, width, enum value names,
fixed-point radix, shr alignment), so a wrong field fails the build too.

The sequence follows Mesa's freedreno a5xx gallium driver (MIT):
  fd5_emit_restore, fd5_emit_sysmem_prep               (as gen-tri.py)
  fd5_program_emit (fd5_program.c) incl. link_vs/ir3_link_shaders for the
      varyings (VPC_VAR, SP_VS_OUT, SP_VS_VPC_DST, VPC_CNTL_0, VPC_PACK,
      HLSQ_CONTROL_x IJ regs, GRAS_CNTL / RB_RENDER_CONTROL0)
  fd5_emit_state (fd5_emit.c): after the program (its HLSQ_UPDATE_CNTL write
      drops state loaded before it), ir3_emit_user_consts / ir3_emit_immediates
      (ir3_const.h) as CP_LOAD_STATE4 ST4_CONSTANTS, then emit_textures:
      SB4_FS_TEX ST4_SHADER = samplers (fd5_sampler_state_create), SB4_FS_TEX
      ST4_CONSTANTS = 12-dword texture descriptors (fd5_sampler_view_create,
      fill_tex_const), TPL1_FS_TEX_COUNT
  fd5_emit_vertex_bufs (VFD_FETCH / VFD_DECODE / VFD_DEST_CNTL, VFD_CONTROL_0)
  draw_impl / fd5_draw_emit, fd5_emit_sysmem_fini   (as gen-tri.py)
"""
import json
import os
import re
import struct
import sys
import xml.etree.ElementTree as ET

NS = '{http://nouveau.freedesktop.org/}'
W, H = 64, 64
PITCH = W * 4
BR = (W - 1) | (H - 1) << 16
SENTINEL = 0x55555555

# ---------------------------------------------------------------- buffers
# one GPU buffer per pipeline in ogpu-pipe.c, regions at these offsets
REGIONS = [('RT', 0x10000, PITCH * H), ('VS', 0x4000, 0x1000), ('FS', 0x5000, 0x1000),
           ('SCRATCH', 0x6000, 0x100), ('VBUF', 0x7000, 0x1000), ('TEX', 0x8000, 0x2000)]
BUF = {name: i for i, (name, _, _) in enumerate(REGIONS)}
IB_OFF, IB_MAX = 0x0000, 0x4000
BUF_SIZE = 0x10000 + PITCH * H


# ---------------------------------------------------------------- scenes
def f32(x):
    return struct.unpack('<I', struct.pack('<f', x))[0]


# pixel-space positions -> NDC: x/32 - 1, 1 - y/32 (column-major float4x4, Metal layout);
# every entry is a power of two, so the CPU and GPU products are exact
MVP = [1 / 32, 0, 0, 0,   0, -1 / 32, 0, 0,   0, 0, 1, 0,   -1, 1, 0, 1]


def tex16():
    """16 x 16 RGBA8, Mesa's linear a5xx layout: pitch 256 (fd5_layout.c pitchalign
    cpp_shift + 6), rows padded to 32 (last-level over-fetch), layer 8 KB."""
    tw, th, tp = 16, 16, 256
    data = bytearray(tp * 32)
    for j in range(th):
        for i in range(tw):
            px = (17 * i, 17 * j, 255 if (i + j) & 1 else 40, 255 - 8 * i)
            data[j * tp + 4 * i:j * tp + 4 * i + 4] = bytes(px)
    return dict(w=tw, h=th, pitch=tp, layer=8192, data=bytes(data))


PIPES = [
    # Gouraud fill: CA's "solid colour" pipeline, per-vertex colour (vertex
    # function: position * mvp, colour passed through; fragment: colour)
    dict(name='grad', vs='003-fixed_vert_lph_spc', fs='004-fixed_frag_lph_cph',
         attrs=[(0, 'f32x4'), (3, 'unorm8x4')],
         verts=[((4.25, 3.5, 0.5, 1.0), (255, 0, 0, 255)),
                ((60.75, 10.25, 0.5, 1.0), (0, 255, 0, 160)),
                ((20.5, 61.75, 0.5, 1.0), (0, 0, 255, 64))],
         vs_bufs={2: MVP}, fs_bufs={}, fs_tex={}, fs_samp={}),
    # textured: texcoord = tc * texture_matrix.xy + texture_matrix.zw in the
    # vertex function; the fragment function samples img_tex_0A (t#3) with
    # img_samp_0 (s#0), lod_bias from buffer 2, and multiplies by colour.a
    # (mix(0, tex, colour.a))
    dict(name='tex', vs='005-fixed_vert_lph_spc', fs='070-fixed_frag_lph_cph',
         attrs=[(0, 'f32x4'), (1, 'f32x2'), (3, 'unorm8x4')],
         verts=[((2.25, 2.25, 0.5, 1.0), (2.25 / 16, 2.25 / 16), (255, 255, 255, 255)),
                ((62.5, 4.75, 0.5, 1.0), (62.5 / 16, 4.75 / 16), (255, 255, 255, 191)),
                ((6.75, 61.5, 0.5, 1.0), (6.75 / 16, 61.5 / 16), (255, 255, 255, 96))],
         vs_bufs={2: MVP, 3: [0.25, 0.25, 1 / 32, 0.0]},
         fs_bufs={2: [0.0]},
         fs_tex={3: tex16()},
         fs_samp={0: 'nearest_clamp'}),
]

ATTR_FMT = {'f32x4': (16, 'VFMT5_32_32_32_32_FLOAT'), 'f32x2': (8, 'VFMT5_32_32_FLOAT'),
            'unorm8x4': (4, 'VFMT5_8_8_8_8_UNORM')}


# ---------------------------------------------------------------- register database
class Db:
    def __init__(self, mesa):
        d = f'{mesa}/src/freedreno/registers/adreno'
        self.enums, self.bitsets, self.domains = {}, {}, {}
        roots = [ET.parse(f'{d}/{f}').getroot() for f in ('adreno_common.xml', 'adreno_pm4.xml', 'a5xx.xml')]
        for root in roots:
            for e in root.iter(NS + 'enum'):
                vals = self.enums.setdefault(e.get('name'), {})
                for v in e.iter(NS + 'value'):
                    if v.get('value') is not None:
                        vals[v.get('name')] = int(v.get('value'), 0)
            for b in root.iter(NS + 'bitset'):
                self.bitsets[b.get('name')] = b
        for root in roots:
            for dom in root.iter(NS + 'domain'):
                regs = self.domains.setdefault(dom.get('name'), {})
                self._walk(dom, '', 0, None, None, regs)
        self.regs = self.domains['A5XX']

    def _walk(self, node, prefix, base, stride, length, regs):
        for c in node:
            t = c.tag.replace(NS, '')
            if t in ('reg32', 'reg64'):
                off = base + int(c.get('offset'), 0)
                if stride is None:
                    regs[prefix + c.get('name')] = (off, c)
                else:
                    for i in range(int(length)):
                        regs[f'{prefix}[{i}].{c.get("name")}'] = (off + i * stride, c)
            elif t == 'array':
                self._walk(c, c.get('name'), base + int(c.get('offset'), 0), int(c.get('stride'), 0),
                           c.get('length'), regs)

    def fields(self, node):
        out = {}
        typ = node.get('type')
        srcs = [node]
        if typ in self.bitsets:
            srcs.insert(0, self.bitsets[typ])
        for s in srcs:
            for b in s.findall(NS + 'bitfield'):
                out[b.get('name')] = b
        return out

    def enc(self, where, node, kw):
        """value of a register / descriptor dword from named bitfields"""
        fields = self.fields(node)
        v = kw.pop('_raw', 0)
        for name, val in kw.items():
            b = fields.get(name)
            if b is None:
                sys.exit(f'{where}: no bitfield {name} (has {", ".join(fields)})')
            if b.get('pos') is not None:
                lo = hi = int(b.get('pos'))
            else:
                lo, hi = int(b.get('low')), int(b.get('high'))
            width = hi - lo + 1
            typ = b.get('type')
            shr = int(b.get('shr', '0'))
            if typ == 'boolean':
                val = 1 if val else 0
            elif typ in self.enums and isinstance(val, str):
                if val not in self.enums[typ]:
                    sys.exit(f'{where}.{name}: {val} is not in enum {typ}')
                val = self.enums[typ][val]
            elif typ in ('fixed', 'ufixed'):
                r = int(b.get('radix'))
                val = int(round(val * (1 << r)))
                if typ == 'fixed' and val < 0:
                    val &= (1 << width) - 1
            elif typ == 'float':
                val = f32(val)
            if isinstance(val, str):
                sys.exit(f'{where}.{name}: symbolic value {val} for a field of type {typ}')
            if shr:
                if val & ((1 << shr) - 1):
                    sys.exit(f'{where}.{name}: {val:#x} not aligned to {1 << shr}')
                val >>= shr
            if val < 0 or val >= (1 << width):
                sys.exit(f'{where}.{name}: {val:#x} does not fit {width} bits')
            v |= val << lo
        return v

    def F(self, reg, **kw):
        if reg not in self.regs:
            sys.exit(f'register {reg} not in a5xx.xml')
        return self.enc(reg, self.regs[reg][1], kw)

    def D(self, domain, dword, **kw):
        regs = self.domains[domain]
        if str(dword) not in regs:
            sys.exit(f'{domain} has no dword {dword}')
        return self.enc(f'{domain}.{dword}', regs[str(dword)][1], kw)

    def E(self, enum, name):
        return self.enums[enum][name]


def parity(v):
    return (0x9669 >> (0xf & (v ^ v >> 4 ^ v >> 8 ^ v >> 12 ^ v >> 16 ^ v >> 20 ^ v >> 24 ^ v >> 28))) & 1


def pkt4(reg, n):
    return 0x40000000 | n | parity(n) << 7 | (reg & 0x3ffff) << 8 | parity(reg) << 27


def pkt7(op, n):
    return 0x70000000 | n | parity(n) << 15 | (op & 0x7f) << 16 | parity(op) << 23


CP_NOP, CP_SKIP_IB2_ENABLE_GLOBAL, CP_WAIT_FOR_IDLE = 0x10, 0x1d, 0x26
CP_LOAD_STATE4, CP_DRAW_INDX_OFFSET, CP_SET_DRAW_STATE = 0x30, 0x38, 0x43
CP_EVENT_WRITE, CP_SET_VISIBILITY_OVERRIDE, CP_SET_RENDER_MODE = 0x46, 0x64, 0x6c
LRZ_FLUSH_INVALIDATE, PC_CCU_INVALIDATE_COLOR = 0x26, 0x19
PC_CCU_FLUSH_COLOR_TS, PC_CCU_FLUSH_DEPTH_TS = 0x1d, 0x1c
NOREG = 0xfc       # regid(63, 0)


def A(buf, hi=False, off=0, orv=0):
    return ('A', BUF[buf], hi, off, orv)


class Stream:
    def __init__(self, db):
        self.db = db
        self.dw = []

    def r(self, name, off, *vals):
        got = self.db.regs.get(name)
        if got is None:
            sys.exit(f'register {name} not in a5xx.xml')
        if got[0] != off:
            sys.exit(f'register {name}: a5xx.xml says {got[0]:#x}, stream says {off:#x}')
        self.dw += [pkt4(off, len(vals)), *vals]

    def p7(self, op, *payload):
        self.dw += [pkt7(op, len(payload)), *payload]

    def wfi(self):
        self.p7(CP_WAIT_FOR_IDLE)

    def mark(self, n):
        self.r('CP_SCRATCH[6].REG', 0xb7e, n)

    def lrz_flush(self):
        self.r('GRAS_LRZ_CNTL', 0xe100, 1)
        self.p7(CP_EVENT_WRITE, LRZ_FLUSH_INVALIDATE)
        self.r('GRAS_LRZ_CNTL', 0xe100, 0)

    def load_state4(self, block, stype, num_unit, payload, dst_off=0, src='SS4_DIRECT', ext=None):
        db = self.db
        d0 = db.D('CP_LOAD_STATE4', 0, DST_OFF=dst_off, STATE_SRC=src, STATE_BLOCK=block, NUM_UNIT=num_unit)
        if ext is None:
            d1 = db.D('CP_LOAD_STATE4', 1, STATE_TYPE=stype)
            self.p7(CP_LOAD_STATE4, d0, d1, 0, *payload)
        else:       # indirect: EXT_SRC_ADDR (relocation) | STATE_TYPE
            self.p7(CP_LOAD_STATE4, d0, A(ext, orv=db.D('CP_LOAD_STATE4', 1, STATE_TYPE=stype)), A(ext, True))


# ---------------------------------------------------------------- shaders
class Shader:
    def __init__(self, sdir, fn):
        self.fn = fn
        self.bin = open(f'{sdir}/{fn}.bin', 'rb').read()
        self.j = json.load(open(f'{sdir}/{fn}.json'))
        self.asm = open(f'{sdir}/{fn}.asm').read()
        if len(self.bin) % 4:
            sys.exit(f'{fn}.bin: not a whole number of dwords')
        self.dwords = len(self.bin) // 4
        if self.dwords != self.j['dwords']:
            sys.exit(f'{fn}: .bin has {self.dwords} dwords, reflection says {self.j["dwords"]}')
        self.instrlen = (self.dwords + 31) // 32           # units of 16 instructions (a5xx)
        m = re.search(r'max_reg=(-?\d+) max_half_reg=(-?\d+) constlen=(\d+)', self.asm)
        self.max_reg, self.max_half_reg, self.constlen = int(m[1]), int(m[2]), int(m[3])
        if self.constlen % 4:
            sys.exit(f'{fn}: constlen {self.constlen} is not a multiple of 4 vec4')
        b = self.j['bindings']
        self.args = [x for x in b if 'arg' in x]
        self.outs = [x for x in b if 'out' in x]
        self.hw_in = [x for x in b if 'hw_input' in x]
        self.hw_out = [x for x in b if 'hw_output' in x]
        self.ubo = [x for x in b if 'ubo_push' in x]
        self.imm = [x for x in b if 'immediates_at_vec4' in x]
        self.instrs = [ln.strip() for ln in self.asm.splitlines() if ln.strip() and not ln.startswith(';')]
        # what this stream generator handles: straight-line code, no memory
        # access other than the const file and textures
        bad = [i for i in self.instrs if re.search(r'\b(ldc|ldg|stg|ldib|stib|ldl|stl|ldlv|ldp|stp|br|jump|'
                                                   r'call|ret|kill|getone|shps|prede|resinfo)\b', i)]
        if bad:
            sys.exit(f'{fn}: unsupported instructions for gen-pipe: {bad[:4]}')
        self.bary = [int(m[1]) for m in (re.search(r'bary\.f\s+\S+,\s*(\d+),', i) for i in self.instrs) if m]
        self.tex = sorted({int(m[1]) for m in (re.search(r't#(\d+)', i) for i in self.instrs) if m})
        self.samp = sorted({int(m[1]) for m in (re.search(r's#(\d+)', i) for i in self.instrs) if m})
        # the stream programs every varying as smooth (perspective, pixel centre):
        # check the AIR interpolation qualifiers when the disassembly is there
        ll = f'{sdir}/{fn}.ll'
        if os.path.exists(ll):
            for ln in open(ll):
                if '!"air.fragment_input"' in ln and not ('!"air.center"' in ln and '!"air.perspective"' in ln):
                    sys.exit(f'{fn}: fragment input with non-default interpolation: {ln.strip()}')

    def sysval_regid(self, slot):
        for x in self.hw_in:
            if x['sysval'] and x['slot'] == slot and x['compmask']:
                return x['regid']
        return NOREG

    def out_regid(self, slot):
        for x in self.hw_out:
            if x['slot'] == slot:
                return x['regid']
        return NOREG

    def written_half(self, regid):
        """Was output regid last written as a half register? (the reflection
        lists regids without ir3's HALF_REG_ID bit)"""
        last = None
        for ins in self.instrs:
            rpt = re.match(r'(?:\([^)]*\))*', ins)
            m = re.search(r'\(rpt(\d)\)', ins)
            n = int(m[1]) + 1 if m else 1
            body = ins[rpt.end():].strip()
            parts = body.split(None, 1)
            if len(parts) < 2:
                continue
            dst = parts[1].split(',')[0].strip()
            wrm = re.findall(r'\((x?y?z?w?)\)', dst)
            dst = re.sub(r'\([^)]*\)', '', dst)
            d = re.match(r'(h?)r(\d+)\.([xyzw])$', dst)
            if not d:
                continue
            base = int(d[2]) * 4 + 'xyzw'.index(d[3])
            if wrm and wrm[-1]:
                comps = [base + 'xyzw'.index(c) for c in wrm[-1]]
            else:
                comps = range(base, base + n)
            if regid in comps:
                last = d[1] == 'h'
        if last is None:
            sys.exit(f'{self.fn}: output r{regid >> 2}.{"xyzw"[regid & 3]} is never written')
        return last


VAR0, POS_SLOT, PSIZ_SLOT, CLIP0, CLIP1 = 32, 0, 1, 17, 18   # gl_varying_slot (shader_enums.h)
DATA0 = 4                                                     # FRAG_RESULT_DATA0
GENERIC0 = 15                                                 # VERT_ATTRIB_GENERIC0
SV_VERTEX_ID_ZERO_BASE, SV_FRAG_COORD, SV_BARY_PERSP_PIXEL = 12, 19, 59   # gl_system_value
IJ_NAMES = ['IJ_PERSP_PIXEL', 'IJ_PERSP_SAMPLE', 'IJ_PERSP_CENTROID', 'IJ_PERSP_CENTER_RHW',
            'IJ_LINEAR_PIXEL', 'IJ_LINEAR_CENTROID', 'IJ_LINEAR_SAMPLE']


def link(vs, fs):
    """fd5_program.c link_vs() + ir3_link_shaders(pack_vs_out = true).
    air2ir3 numbers VARn per function in order of first use, so VS outputs and
    FS inputs are matched by their Metal generated(...) names, as a Metal
    driver links them, and then by hardware slot."""
    vs_slot_of = {o['varying']: VAR0 + int(o['slot'][3:]) for o in vs.outs if o['kind'] == 'air.vertex_output'}
    fs_name_of = {VAR0 + int(a['slot'][3:]): a['varying'] for a in fs.args if a['kind'] == 'air.fragment_input'}
    total_in = max(fs.bary) + 1 if fs.bary else 0
    var, varmask, max_loc = [], [0, 0, 0, 0], 0

    def add(slot, regid, compmask, loc):
        nonlocal max_loc
        last = compmask.bit_length()
        for j in range(last):
            varmask[(loc + j) // 32] |= 1 << ((loc + j) % 32)
        max_loc = max(max_loc, loc + last)
        if regid != NOREG:
            var.append(dict(slot=slot, regid=regid, compmask=compmask, loc=loc))

    for x in fs.hw_in:
        if x['sysval'] or not x['compmask']:          # ir3_next_varying: compmask && bary
            continue
        if x['inloc'] >= total_in:
            continue
        name = fs_name_of.get(x['slot'])
        if name is None:
            sys.exit(f'{fs.fn}: FS input slot {x["slot"]} has no Metal varying name')
        if name not in vs_slot_of:
            sys.exit(f'{fs.fn}: varying {name} is not written by {vs.fn}')
        add(x['slot'], vs.out_regid(vs_slot_of[name]), x['compmask'], x['inloc'])
    pos_loc = max_loc
    pos = vs.out_regid(POS_SLOT)
    if pos == NOREG:
        sys.exit(f'{vs.fn}: no position output')
    add(POS_SLOT, pos, 0xf, max_loc)
    psize_loc = 0xff
    if vs.out_regid(PSIZ_SLOT) != NOREG:
        psize_loc = max_loc
        add(PSIZ_SLOT, vs.out_regid(PSIZ_SLOT), 0x1, max_loc)
    return dict(var=var, varmask=varmask, max_loc=max_loc, pos_loc=pos_loc, psize_loc=psize_loc,
                total_in=total_in)


# ---------------------------------------------------------------- the stream
def build(db, p, vs, fs):
    s = Stream(db)
    F, D = db.F, db.D
    s.mark(1)
    # --- A. fd5_emit_restore (as gen-tri.py)
    s.p7(CP_SET_RENDER_MODE, 1, 0, 0, 0, 0)                    # BYPASS
    s.r('UCHE_CACHE_INVALIDATE_MIN', 0xe91, 0, 0, 0, 0, 0x12)
    s.wfi()
    s.r('HLSQ_UPDATE_CNTL', 0xe78a, 0x000fffff)
    s.r('PC_RESTART_INDEX', 0xe38c, 0xffffffff)
    s.r('PC_RASTER_CNTL', 0xe388, 0x12)
    s.r('GRAS_SU_POINT_MINMAX', 0xe091, 0xffc00010, 0x8)
    s.r('GRAS_SU_CONSERVATIVE_RAS_CNTL', 0xe099, 0)
    s.r('GRAS_SC_SCREEN_SCISSOR_CNTL', 0xe0a4, 0)
    s.r('SP_VS_CONFIG_MAX_CONST', 0xe58a, 0)
    s.r('SP_FS_CONFIG_MAX_CONST', 0xe58b, 0)
    s.r('UNKNOWN_E292', 0xe292, 0, 0)
    s.r('RB_MODE_CNTL', 0xcc6, 0x42)
    s.r('RB_DBG_ECO_CNTL', 0xcc4, 0x00100200)
    s.r('VFD_MODE_CNTL', 0xe42, 0)
    s.r('PC_MODE_CNTL', 0xd02, 0x1f)
    s.r('SP_MODE_CNTL', 0xec2, 0x1c)
    s.r('SP_DBG_ECO_CNTL', 0xec0, 0x800)
    s.r('TPL1_MODE_CNTL', 0xf02, 0x4c4)
    s.r('HLSQ_TIMEOUT_THRESHOLD_0', 0xe00, 0x80, 0)
    s.r('VPC_DBG_ECO_CNTL', 0xe60, 0x00800400)
    s.r('HLSQ_MODE_CNTL', 0xe06, 1)
    s.r('VPC_MODE_CNTL', 0xe62, 0)
    s.p7(CP_SET_DRAW_STATE, 0x00040000, 0, 0)
    s.r('GRAS_SU_CONSERVATIVE_RAS_CNTL', 0xe099, 0)
    s.r('GRAS_SC_BIN_CNTL', 0xe0a1, 0)
    s.r('VPC_FS_PRIMITIVEID_CNTL', 0xe2a0, 0xff)
    s.r('VPC_SO_OVERRIDE', 0xe2a2, 1)
    s.r('VPC_SO[0].BUFFER_BASE', 0xe2a7, 0, 0, 0)
    s.r('VPC_SO[0].FLUSH_BASE', 0xe2ac, 0, 0)
    s.r('PC_GS_PARAM', 0xe38e, 0)
    s.r('PC_HS_PARAM', 0xe38f, 0)
    s.r('TPL1_TP_FS_ROTATION_CNTL', 0xe764, 0)
    s.r('GRAS_CL_ARRAY_SIZE', 0xe004, 0)
    s.r('GRAS_SU_LAYERED', 0xe093, 0)
    s.r('VPC_SO_BUF_CNTL', 0xe2a1, 0)
    s.r('VPC_SO[0].BUFFER_OFFSET', 0xe2ab, 0)
    s.r('PC_GS_LAYERED', 0xe38d, 0)
    s.r('UNKNOWN_E5AB', 0xe5ab, 0)
    s.r('UNKNOWN_E5C2', 0xe5c2, 0)
    for i in (1, 2, 3):
        s.r(f'VPC_SO[{i}].BUFFER_BASE', 0xe2a7 + 7 * i, 0, 0, 0)
    s.r('UNKNOWN_E5DB', 0xe5db, 0)
    s.r('SP_HS_CTRL_REG0', 0xe600, 0)
    s.r('SP_GS_CTRL_REG0', 0xe640, 0)
    s.r('TPL1_VS_TEX_COUNT', 0xe700, 0, 0, 0, 0)
    s.r('TPL1_FS_TEX_COUNT', 0xe750, 0, 0)
    for off in (0xe7c0, 0xe7c5, 0xe7ca, 0xe7cf, 0xe7d4, 0xe7d9):
        s.r(f'UNKNOWN_{off:X}', off, 0, 0, 0)
    s.r('RB_CLEAR_CNTL', 0xe21c, 0)
    s.mark(2)

    # --- B. fd5_emit_sysmem_prep (as gen-tri.py), one W x H RGBA8 linear target
    s.lrz_flush()
    s.p7(CP_SKIP_IB2_ENABLE_GLOBAL, 0)
    s.p7(CP_EVENT_WRITE, PC_CCU_INVALIDATE_COLOR)
    s.r('PC_POWER_CNTL', 0xe3b0, 0)
    s.r('VFD_POWER_CNTL', 0xe4f0, 0)
    s.wfi()
    s.r('RB_CCU_CNTL', 0xcc7, 0x04000000)
    s.r('RB_CNTL', 0xe140, 0x00020000)
    s.r('GRAS_SC_WINDOW_SCISSOR_TL', 0xe0ea, 0, BR)
    s.r('RB_RESOLVE_CNTL_1', 0xe211, 0, BR)
    s.r('RB_WINDOW_OFFSET', 0xe1d0, 0)
    s.r('VPC_SO_OVERRIDE', 0xe2a2, 0)
    s.p7(CP_SET_VISIBILITY_OVERRIDE, 1)
    s.r('RB_DEPTH_BUFFER_INFO', 0xe1b2, 0, 0, 0, 0, 0)
    s.r('GRAS_SU_DEPTH_BUFFER_INFO', 0xe098, 0)
    s.r('RB_DEPTH_FLAG_BUFFER_BASE', 0xe240, 0, 0, 0)
    s.r('RB_STENCIL_INFO', 0xe1c1, 0)
    for i in range(8):
        if i == 0:
            s.r('RB_MRT[0].BUF_INFO', 0xe152, F('RB_MRT[0].BUF_INFO', COLOR_FORMAT='RB5_R8G8B8A8_UNORM',
                                                 COLOR_SWAP='WZYX'),
                PITCH >> 6, (PITCH * H) >> 6, A('RT'), A('RT', True))
            s.r('SP_FS_MRT[0].REG', 0xe5d3, F('SP_FS_MRT[0].REG', COLOR_FORMAT='RB5_R8G8B8A8_UNORM'))
        else:
            s.r(f'RB_MRT[{i}].BUF_INFO', 0xe152 + 7 * i, 0, 0, 0, 0, 0)
            s.r(f'SP_FS_MRT[{i}].REG', 0xe5d3 + i, 0)
        s.r(f'RB_MRT_FLAG_BUFFER[{i}].ADDR', 0xe243 + 4 * i, 0, 0, 0, 0)
    s.r('TPL1_TP_RAS_MSAA_CNTL', 0xe704, 0, 0x4)
    s.r('RB_RAS_MSAA_CNTL', 0xe142, 0, 0x4)
    s.r('GRAS_SC_RAS_MSAA_CNTL', 0xe0a2, 0, 0x4)
    s.mark(3)

    # --- C. fd5_emit_state
    s.r('RB_RENDER_COMPONENTS', 0xe147, F('RB_RENDER_COMPONENTS', RT0=0xf))
    s.r('RB_ALPHA_CONTROL', 0xe1a8, 0)
    s.r('RB_STENCIL_CONTROL', 0xe1c0, 0)
    s.r('RB_STENCILREFMASK', 0xe1c6, 0, 0)
    s.r('RB_DEPTH_CNTL', 0xe1b1, 0)
    s.r('RB_DEPTH_PLANE_CNTL', 0xe1b0, 0)
    s.r('GRAS_SU_DEPTH_PLANE_CNTL', 0xe094, 0)
    s.r('GRAS_SC_SCREEN_SCISSOR_TL_0', 0xe0aa, 0, BR)
    s.wfi()
    s.r('GRAS_CL_VPORT_XOFFSET_0', 0xe010, f32(W / 2), f32(W / 2), f32(H / 2), f32(-H / 2), f32(0.5), f32(0.5))
    s.r('GRAS_SC_VIEWPORT_SCISSOR_TL_0', 0xe0ca, 0, BR)

    # ---- fd5_program_emit
    st = {'VS': vs, 'FS': fs}
    constlen = {k: v.constlen // 4 for k, v in st.items()}       # units of 4 vec4
    instrlen = {k: v.instrlen for k, v in st.items()}
    if instrlen['VS'] + instrlen['FS'] > 64:
        sys.exit('shaders too long for on-chip instruction memory (gen-pipe does not do external)')
    constoff = {'VS': 0, 'FS': constlen['VS'], 'HS': constlen['VS'] + constlen['FS']}
    instroff = {'VS': 0, 'FS': 64 - instrlen['FS'], 'HS': 64 - instrlen['FS']}

    def cfg(reg, stage):
        on = stage in st
        k = stage if stage in constoff else 'HS'
        return F(reg, CONSTOBJECTOFFSET=constoff[k], SHADEROBJOFFSET=instroff[k], ENABLED=on)

    stages = ('VS', 'FS', 'HS', 'DS', 'GS')
    s.r('HLSQ_VS_CONFIG', 0xe78b, *[cfg(f'HLSQ_{x}_CONFIG', x) for x in stages])
    s.r('HLSQ_CS_CONFIG', 0xe790, 0)
    s.r('HLSQ_VS_CNTL', 0xe791, *[F(f'HLSQ_{x}_CNTL', INSTRLEN=instrlen.get(x, 0)) for x in stages])
    s.r('SP_VS_CONFIG', 0xe584, *[cfg(f'SP_{x}_CONFIG', x) for x in stages])
    s.r('SP_CS_CONFIG', 0xe589, 0)
    s.r('HLSQ_VS_CONSTLEN', 0xe7c3, constlen['VS'], instrlen['VS'])
    s.r('HLSQ_FS_CONSTLEN', 0xe7d7, constlen['FS'], instrlen['FS'])
    for name, off in (('HS', 0xe7c8), ('DS', 0xe7cd), ('GS', 0xe7d2), ('CS', 0xe7dc)):
        s.r(f'HLSQ_{name}_CONSTLEN', off, 0, 0)
    s.r('SP_VS_CTRL_REG0', 0xe590, F('SP_VS_CTRL_REG0', HALFREGFOOTPRINT=vs.max_half_reg + 1,
                                     FULLREGFOOTPRINT=vs.max_reg + 1, BUFFER=True, BRANCHSTACK=0, _raw=0x2))

    lk = link(vs, fs)
    s.r('VPC_VAR[0].DISABLE', 0xe294, *[~m & 0xffffffff for m in lk['varmask']])
    var = lk['var'] + [dict(regid=0, compmask=0, loc=0)] * 8      # Mesa reads past cnt into zeroed entries
    cnt = len(lk['var'])
    j = 0
    for i in range(16):
        if j >= cnt:
            break
        s.r(f'SP_VS_OUT[{i}].REG', 0xe593 + i, F(f'SP_VS_OUT[{i}].REG', A_REGID=var[j]['regid'],
                                                 A_COMPMASK=var[j]['compmask'], B_REGID=var[j + 1]['regid'],
                                                 B_COMPMASK=var[j + 1]['compmask']))
        j += 2
    j = 0
    for i in range(8):
        if j >= cnt:
            break
        s.r(f'SP_VS_VPC_DST[{i}].REG', 0xe5a3 + i, F(f'SP_VS_VPC_DST[{i}].REG', OUTLOC0=var[j]['loc'],
                                                     OUTLOC1=var[j + 1]['loc'], OUTLOC2=var[j + 2]['loc'],
                                                     OUTLOC3=var[j + 3]['loc']))
        j += 4
    s.r('SP_VS_OBJ_START', 0xe5ac, A('VS'), A('VS', True), 0, 0, 0, 0)    # + PVT_MEM_*: no private memory
    s.load_state4('SB4_VS_SHADER', 'ST4_SHADER', instrlen['VS'], [], src='SS4_INDIRECT', ext='VS')
    s.r('PC_PRIM_VTX_CNTL', 0xe385, F('PC_PRIM_VTX_CNTL', PSIZE=lk['psize_loc'] != 0xff))
    s.r('SP_PRIMITIVE_CNTL', 0xe592, F('SP_PRIMITIVE_CNTL', VSOUT=cnt))
    s.r('VPC_CNTL_0', 0xe280, F('VPC_CNTL_0', STRIDE_IN_VPC=lk['max_loc'], VARYING=lk['total_in'] > 0,
                                _raw=0x10000))
    s.r('SP_FS_OBJ_START', 0xe5c3, A('FS'), A('FS', True), 0, 0, 0, 0)

    ij = [fs.sysval_regid(SV_BARY_PERSP_PIXEL + i) for i in range(7)]
    ijn = dict(zip(IJ_NAMES, ij))
    coord = fs.sysval_regid(SV_FRAG_COORD)
    zw = coord + 2 if coord != NOREG else NOREG
    s.r('HLSQ_CONTROL_0_REG', 0xe784,
        F('HLSQ_CONTROL_0_REG', FSTHREADSIZE='TWO_QUADS', CSTHREADSIZE='TWO_QUADS', _raw=0x880),
        F('HLSQ_CONTROL_1_REG', PRIMALLOCTHRESHOLD=63),
        F('HLSQ_CONTROL_2_REG', FACEREGID=NOREG, SAMPLEID=NOREG, SAMPLEMASK=NOREG,
          CENTERRHW=ijn['IJ_PERSP_CENTER_RHW']),
        F('HLSQ_CONTROL_3_REG', IJ_PERSP_PIXEL=ijn['IJ_PERSP_PIXEL'], IJ_LINEAR_PIXEL=ijn['IJ_LINEAR_PIXEL'],
          IJ_PERSP_CENTROID=ijn['IJ_PERSP_CENTROID'], IJ_LINEAR_CENTROID=ijn['IJ_LINEAR_CENTROID']),
        F('HLSQ_CONTROL_4_REG', XYCOORDREGID=coord, ZWCOORDREGID=zw, IJ_PERSP_SAMPLE=ijn['IJ_PERSP_SAMPLE'],
          IJ_LINEAR_SAMPLE=ijn['IJ_LINEAR_SAMPLE']))
    if any(r != NOREG for n, r in ijn.items() if n != 'IJ_PERSP_PIXEL') or coord != NOREG:
        sys.exit(f'{fs.fn}: only IJ_PERSP_PIXEL is handled so far')
    s.r('SP_FS_CTRL_REG0', 0xe5c0, F('SP_FS_CTRL_REG0', VARYING=lk['total_in'] > 0, BUFFER=True,
                                     THREADSIZE='TWO_QUADS', HALFREGFOOTPRINT=fs.max_half_reg + 1,
                                     FULLREGFOOTPRINT=fs.max_reg + 1, BRANCHSTACK=0,
                                     PIXLODENABLE=bool(fs.j['hw'].get('need_pixlod')),
                                     _raw=0x40002))
    s.r('HLSQ_UPDATE_CNTL', 0xe78a, 0x020fffff)
    s.r('VPC_GS_SIV_CNTL', 0xe298, 0x0000ffff)
    s.r('SP_SP_CNTL', 0xe580, 0x10)
    persp = ij[0] != NOREG
    s.r('GRAS_CNTL', 0xe005, F('GRAS_CNTL', IJ_PERSP_PIXEL=persp))
    s.r('RB_RENDER_CONTROL0', 0xe144, F('RB_RENDER_CONTROL0', IJ_PERSP_PIXEL=persp), 0)
    outs = []
    for i in range(8):
        rid = fs.out_regid(DATA0 + i)
        half = rid != NOREG and fs.written_half(rid)
        outs.append(F(f'SP_FS_OUTPUT[{i}].REG', REGID=rid, HALF_PRECISION=half))
    s.r('SP_FS_OUTPUT[0].REG', 0xe5cb, *outs)
    s.r('VPC_PACK', 0xe29d, F('VPC_PACK', NUMNONPOSVAR=lk['pos_loc'], PSIZELOC=lk['psize_loc']))
    s.r('VPC_VARYING_INTERP[0].MODE', 0xe282, *([0] * 8))       # all smooth (checked below)
    s.r('VPC_VARYING_PS_REPL[0].MODE', 0xe28a, *([0] * 8))
    s.r('GRAS_VS_CL_CNTL', 0xe001, 0)
    s.r('VPC_CLIP_CNTL', 0xe29a, F('VPC_CLIP_CNTL', CLIP_MASK=0, CLIP_DIST_03_LOC=0xff, CLIP_DIST_47_LOC=0xff))
    s.r('PC_CLIP_CNTL', 0xe389, 0)
    s.load_state4('SB4_FS_SHADER', 'ST4_SHADER', instrlen['FS'], [], src='SS4_INDIRECT', ext='FS')
    vid = vs.sysval_regid(SV_VERTEX_ID_ZERO_BASE)
    s.r('VFD_CONTROL_1', 0xe401, F('VFD_CONTROL_1', REGID4VTX=vid, REGID4INST=NOREG, _raw=0xfc0000),
        0x0000fcfc, 0x0000fcfc, 0x000000fc, 0)
    s.mark(4)

    # ---- rest of fd5_emit_state: rasterizer, outputs, blend
    s.r('GRAS_SU_CNTL', 0xe090, 0x10)
    s.r('GRAS_SU_POINT_MINMAX', 0xe091, 0xffc00010, 0x8)
    s.r('GRAS_SU_POLY_OFFSET_SCALE', 0xe095, 0, 0, 0)
    s.r('PC_RASTER_CNTL', 0xe388, 0x12)
    s.r('PC_PRIMITIVE_CNTL', 0xe384, F('PC_PRIMITIVE_CNTL', STRIDE_IN_VPC=lk['max_loc'], PROVOKING_VTX_LAST=True))
    s.r('GRAS_CL_CNTL', 0xe000, 0)
    s.r('GRAS_CL_GUARDBAND_CLIP_ADJ', 0xe006, 0)
    nmrt = 1
    s.r('RB_FS_OUTPUT_CNTL', 0xe146, F('RB_FS_OUTPUT_CNTL', MRT=nmrt))
    s.r('SP_FS_OUTPUT_CNTL', 0xe5ca, F('SP_FS_OUTPUT_CNTL', MRT=nmrt, DEPTH_REGID=NOREG, SAMPLEMASK_REGID=NOREG))
    for i in range(8):
        s.r(f'RB_MRT[{i}].CONTROL', 0xe150 + 7 * i, 0x7e0, 0x00010001)  # ROP copy, RGBA; ONE/ZERO
    s.r('SP_BLEND_CNTL', 0xe5c9, 0x100)
    s.r('RB_BLEND_CNTL', 0xe1a9, 0xffff0000)

    # ---- constants (ir3_emit_user_consts + ir3_emit_immediates), after the program
    for stage, sh, bufs in (('VS', vs, p['vs_bufs']), ('FS', fs, p['fs_bufs'])):
        block = f'SB4_{stage}_SHADER'
        limit = 16 * sh.constlen
        for u in sh.ubo:
            if u['block'] not in bufs:
                sys.exit(f'{sh.fn}: pushes buffer {u["block"]}, the scene does not bind it')
            raw = b''.join(struct.pack('<f', x) for x in bufs[u['block']])
            off, size = u['const_offset'], u['end'] - u['start']
            if limit <= off:
                continue
            size = min(size, limit - off)
            if off % 16 or size % 16 or u['start'] % 16:
                sys.exit(f'{sh.fn}: unaligned push range {u}')
            data = (raw + bytes(u['end']))[u['start']:u['start'] + size]
            s.load_state4(block, 'ST4_CONSTANTS', size // 16, struct.unpack(f'<{size // 4}I', data),
                          dst_off=off // 16)
        for im in sh.imm:
            base = im['immediates_at_vec4']
            vals = [int(v, 16) for v in im['values']]
            vals += [0] * (-len(vals) % 4)
            n = min(len(vals) // 4 + base, sh.constlen) - base
            if n > 0:
                s.load_state4(block, 'ST4_CONSTANTS', n, vals[:4 * n], dst_off=base)

    # ---- textures (emit_textures, direct)
    s.r('TPL1_VS_TEX_COUNT', 0xe700, 0)
    ntex = (max(fs.tex) + 1) if fs.tex else 0
    nsamp = (max(fs.samp) + 1) if fs.samp else 0
    for t in fs.tex:
        if t not in p['fs_tex']:
            sys.exit(f'{fs.fn}: samples t#{t}, the scene binds {sorted(p["fs_tex"])}')
    for t in fs.samp:
        if t not in p['fs_samp']:
            sys.exit(f'{fs.fn}: uses s#{t}, the scene binds {sorted(p["fs_samp"])}')
    if nsamp:
        pl = []
        for i in range(nsamp):
            if i in p['fs_samp']:
                assert p['fs_samp'][i] == 'nearest_clamp'
                pl += [D('A5XX_TEX_SAMP', 0, XY_MAG='A5XX_TEX_NEAREST', XY_MIN='A5XX_TEX_NEAREST',
                         WRAP_S='A5XX_TEX_CLAMP_TO_EDGE', WRAP_T='A5XX_TEX_CLAMP_TO_EDGE',
                         WRAP_R='A5XX_TEX_CLAMP_TO_EDGE', ANISO='A5XX_TEX_ANISO_1', LOD_BIAS=0.0),
                       # no mip filtering: LOD clamp min(lod, 0.125) as fd5_sampler_state_create
                       D('A5XX_TEX_SAMP', 1, CUBEMAPSEAMLESSFILTOFF=True, MIN_LOD=0.0, MAX_LOD=0.125),
                       D('A5XX_TEX_SAMP', 2, BCOLOR_OFFSET=i), 0]
            else:
                pl += [0, 0, 0, 0]
        s.load_state4('SB4_FS_TEX', 'ST4_SHADER', nsamp, pl)
    if ntex:
        pl = []
        for i in range(ntex):
            t = p['fs_tex'].get(i)
            if t is None:
                pl += [0] * 12                           # fd5 dummy_view
                continue
            pl += [D('A5XX_TEX_CONST', 0, TILE_MODE='TILE5_LINEAR', SWIZ_X='A5XX_TEX_X', SWIZ_Y='A5XX_TEX_Y',
                     SWIZ_Z='A5XX_TEX_Z', SWIZ_W='A5XX_TEX_W', MIPLVLS=0, SAMPLES='MSAA_ONE',
                     FMT='TFMT5_8_8_8_8_UNORM', SWAP='WZYX'),
                   D('A5XX_TEX_CONST', 1, WIDTH=t['w'], HEIGHT=t['h']),
                   D('A5XX_TEX_CONST', 2, PITCHALIGN=(t['pitch'].bit_length() - 1) - 6, PITCH=t['pitch'],
                     TYPE='A5XX_TEX_2D'),
                   D('A5XX_TEX_CONST', 3, ARRAY_PITCH=t['layer']),
                   A('TEX'), A('TEX', True, orv=D('A5XX_TEX_CONST', 5, DEPTH=1)),
                   D('A5XX_TEX_CONST', 6, MIN_LOD_CLAMP=0.0), 0, 0, 0, 0, 0]
        s.load_state4('SB4_FS_TEX', 'ST4_CONSTANTS', ntex, pl)
    s.r('TPL1_FS_TEX_COUNT', 0xe750, ntex)
    s.r('TPL1_CS_TEX_COUNT', 0xe751, 0)
    s.mark(5)

    # ---- fd5_emit_vertex_bufs
    stride = sum(ATTR_FMT[f][0] for _, f in p['attrs'])
    attr_off, o = {}, 0
    for loc, fmt in p['attrs']:
        attr_off[loc] = (o, fmt)
        o += ATTR_FMT[fmt][0]
    vsize = stride * len(p['verts'])
    loc_of = {a['attribute']: a for a in vs.args if a['kind'] == 'air.vertex_input'}
    j = 0
    for x in vs.hw_in:
        if x['sysval'] or not x['compmask']:
            continue
        loc = x['slot'] - GENERIC0
        if loc not in attr_off:
            sys.exit(f'{vs.fn}: reads attribute {loc} ({loc_of.get(loc, {}).get("name")}), the scene has none')
        off, fmt = attr_off[loc]
        s.r(f'VFD_FETCH[{j}].BASE', 0xe40a + 4 * j, A('VBUF', off=off), A('VBUF', True, off=off), vsize - off,
            stride)
        s.r(f'VFD_DECODE[{j}].INSTR', 0xe48a + 2 * j,
            F(f'VFD_DECODE[{j}].INSTR', IDX=j, FORMAT=ATTR_FMT[fmt][1], SWAP='WZYX', UNK30=True, FLOAT=True), 1)
        s.r(f'VFD_DEST_CNTL[{j}].INSTR', 0xe4ca + j,
            F(f'VFD_DEST_CNTL[{j}].INSTR', WRITEMASK=x['compmask'], REGID=x['regid']))
        j += 1
    s.r('VFD_CONTROL_0', 0xe400, F('VFD_CONTROL_0', VTXCNT=j))
    s.r('VFD_INDEX_OFFSET', 0xe408, 0, 0)
    s.r('PC_RESTART_INDEX', 0xe38c, 0xffffffff)
    s.r('RB_RENDER_CNTL', 0xe141, 0x8)
    s.r('GRAS_SC_CNTL', 0xe0a0, 0x8)
    s.mark(6)
    di = D('CP_DRAW_INDX_OFFSET', 0, PRIM_TYPE='DI_PT_TRILIST', SOURCE_SELECT='DI_SRC_SEL_AUTO_INDEX',
           VIS_CULL='IGNORE_VISIBILITY', INDEX_SIZE=2)
    assert di == 0x884, hex(di)      # the M5 value, validated on the phone
    s.p7(CP_DRAW_INDX_OFFSET, di, 1, len(p['verts']))
    s.mark(7)

    # --- D. fd5_emit_sysmem_fini
    s.p7(CP_SKIP_IB2_ENABLE_GLOBAL, 0)
    s.lrz_flush()
    s.p7(CP_EVENT_WRITE, (1 << 30) | PC_CCU_FLUSH_COLOR_TS, A('SCRATCH'), A('SCRATCH', True), 0)
    s.p7(CP_EVENT_WRITE, (1 << 30) | PC_CCU_FLUSH_DEPTH_TS, A('SCRATCH', off=8), A('SCRATCH', True, 8), 0)
    s.wfi()
    s.mark(8)
    return s.dw, lk


# ---------------------------------------------------------------- data
def vbuf_bytes(p):
    out = bytearray()
    for v in p['verts']:
        for (loc, fmt), val in zip(p['attrs'], v):
            if fmt.startswith('f32'):
                out += struct.pack(f'<{len(val)}f', *val)
            else:
                out += bytes(val)
    return bytes(out)


def dwords(b):
    b = b + bytes(-len(b) % 4)
    return list(struct.unpack(f'<{len(b) // 4}I', b))


def write_scene(path, p):
    vb = vbuf_bytes(p)
    stride = len(vb) // len(p['verts'])
    with open(path, 'w') as f:
        f.write(f'# M7 scene {p["name"]}: {p["vs"]} + {p["fs"]} (gen-pipe.py)\n')
        f.write(f'target {W} {H} {SENTINEL:08x}\n')
        f.write(f'viewport {W / 2} {W / 2} {H / 2} {-H / 2} 0.5 0.5\n')
        f.write(f'vbuf {stride} {len(p["verts"])} ' + ' '.join(f'{x:08x}' for x in dwords(vb)) + '\n')
        o = 0
        for loc, fmt in p['attrs']:
            f.write(f'attr {loc} {o} {fmt}\n')
            o += ATTR_FMT[fmt][0]
        for stage, bufs in (('vs', p['vs_bufs']), ('fs', p['fs_bufs'])):
            for idx, vals in sorted(bufs.items()):
                f.write(f'buffer {stage} {idx} ' + ' '.join(f'{f32(x):08x}' for x in vals) + '\n')
        for idx, t in sorted(p['fs_tex'].items()):
            f.write(f'texture fs {idx} {t["w"]} {t["h"]} {t["pitch"]} ' +
                    ' '.join(f'{x:08x}' for x in dwords(t['data'])) + '\n')
        for idx, kind in sorted(p['fs_samp'].items()):
            f.write(f'sampler fs {idx} {kind}\n')
        f.write(f'draw {len(p["verts"])}\n')


def carray(f, ctype, name, words, per=8):
    f.write(f'static const {ctype} {name}[{max(len(words), 1)}] = {{\n')
    for i in range(0, len(words), per):
        f.write('\t' + ', '.join(f'0x{w:08x}' for w in words[i:i + per]) + ',\n')
    if not words:
        f.write('\t0\n')
    f.write('};\n')


PKT7_NAMES = {CP_NOP: 'CP_NOP', CP_SKIP_IB2_ENABLE_GLOBAL: 'CP_SKIP_IB2_ENABLE_GLOBAL',
              CP_WAIT_FOR_IDLE: 'CP_WAIT_FOR_IDLE', CP_LOAD_STATE4: 'CP_LOAD_STATE4',
              CP_DRAW_INDX_OFFSET: 'CP_DRAW_INDX_OFFSET', CP_SET_DRAW_STATE: 'CP_SET_DRAW_STATE',
              CP_EVENT_WRITE: 'CP_EVENT_WRITE', CP_SET_VISIBILITY_OVERRIDE: 'CP_SET_VISIBILITY_OVERRIDE',
              CP_SET_RENDER_MODE: 'CP_SET_RENDER_MODE'}


def decode_fields(db, node, v):
    out = []
    for name, b in db.fields(node).items():
        if b.get('pos') is not None:
            lo = hi = int(b.get('pos'))
        else:
            lo, hi = int(b.get('low')), int(b.get('high'))
        x = (v >> lo) & ((1 << (hi - lo + 1)) - 1)
        x <<= int(b.get('shr', '0'))
        if x == 0 and b.get('type') == 'boolean':
            continue
        typ = b.get('type')
        if typ in db.enums:
            rev = {val: n for n, val in db.enums[typ].items()}
            x = rev.get(x, x)
        out.append(f'{name}={x if isinstance(x, str) else hex(x)}')
    return ' '.join(out)


def dump(db, words, relocs, path):
    """Re-parse the finished stream: every header must have correct parity and
    every pkt4 register must exist in a5xx.xml; print it with decoded fields."""
    byoff = {}
    for name, (off, node) in db.regs.items():
        byoff.setdefault(off, (name, node))
        if node.tag == NS + 'reg64':
            byoff.setdefault(off + 1, (name + '+HI', None))
    rel = {r[0]: r for r in relocs}
    i, lines = 0, []
    while i < len(words):
        h = words[i]
        t = h >> 28
        if t == 4:
            n, reg = h & 0x7f, (h >> 8) & 0x3ffff
            if h != pkt4(reg, n):
                sys.exit(f'dword {i}: bad pkt4 header {h:#x}')
            for k in range(n):
                name, node = byoff.get(reg + k, (None, None))
                if name is None and k == 0:
                    sys.exit(f'dword {i}: pkt4 writes {reg + k:#x}, which a5xx.xml does not name')
                if name is None:        # burst continuation into an unnamed dword, as Mesa's restore does
                    name = f'(unnamed, burst from {reg:#x})'
                v = words[i + 1 + k]
                tag = f' [reloc {REGIONS[rel[i + 1 + k][1]][0]}{" hi" if rel[i + 1 + k][2] else ""}' \
                      f'+{rel[i + 1 + k][3]:#x}]' if i + 1 + k in rel else ''
                lines.append(f'{i + 1 + k:4d}  {name:34s} {reg + k:#07x} = {v:#010x}{tag}  '
                             f'{decode_fields(db, node, v) if node is not None else ""}')
            i += 1 + n
        elif t == 7:
            n, op = h & 0x3fff, (h >> 16) & 0x7f
            if h != pkt7(op, n):
                sys.exit(f'dword {i}: bad pkt7 header {h:#x}')
            if op not in PKT7_NAMES:
                sys.exit(f'dword {i}: unexpected opcode {op:#x}')
            pl = words[i + 1:i + 1 + n]
            extra = ''
            if op == CP_LOAD_STATE4:
                extra = '  ' + decode_fields(db, db.domains['CP_LOAD_STATE4']['0'][1], pl[0]) + ' ' + \
                        decode_fields(db, db.domains['CP_LOAD_STATE4']['1'][1], pl[1])
            lines.append(f'{i:4d}  {PKT7_NAMES[op]} ({n})' + extra + ('  ' + ' '.join(f'{x:08x}' for x in pl[:16])
                                                                      if pl else ''))
            i += 1 + n
        else:
            sys.exit(f'dword {i}: not a pkt4/pkt7 header: {h:#x}')
    with open(path, 'w') as f:
        f.write('\n'.join(lines) + '\n')


def main():
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    mesa, sdir, odir = sys.argv[1:]
    os.makedirs(odir, exist_ok=True)
    db = Db(mesa)
    hdr = os.path.join(odir, 'ogpu_pipe.h')
    with open(hdr, 'w') as f:
        f.write('/* generated by tools/oceangpu/gen-pipe.py from Mesa a5xx.xml / freedreno a5xx (MIT) and\n'
                ' * air2ir3 output of CoreAnimation pipelinelib functions; do not edit */\n')
        f.write(f'#define M7_W {W}\n#define M7_H {H}\n#define M7_PITCH {PITCH}\n#define M7_SENTINEL 0x{SENTINEL:08x}u\n')
        f.write(f'#define M7_BUF_SIZE 0x{BUF_SIZE:x}\n#define M7_IB_OFF 0x{IB_OFF:x}\n')
        f.write('enum { ' + ', '.join(f'M7_{n}' for n, _, _ in REGIONS) + ', M7_NREGION };\n')
        f.write('static const uint32_t m7_region_off[M7_NREGION] = { ' +
                ', '.join(f'0x{o:x}' for _, o, _ in REGIONS) + ' };\n')
        f.write('static const uint32_t m7_region_size[M7_NREGION] = { ' +
                ', '.join(f'0x{sz:x}' for _, _, sz in REGIONS) + ' };\n')
        f.write('/* stream dword idx = (address of region buf + off) >> (hi ? 32 : 0), | orv */\n')
        f.write('struct m7_reloc { uint16_t idx; uint8_t buf; uint8_t hi; uint32_t off; uint32_t orv; };\n')
        for p in PIPES:
            vs, fs = Shader(sdir, p['vs']), Shader(sdir, p['fs'])
            if vs.j['stage'] != 'MESA_SHADER_VERTEX' or fs.j['stage'] != 'MESA_SHADER_FRAGMENT':
                sys.exit(f'{p["name"]}: stages are {vs.j["stage"]} / {fs.j["stage"]}')
            dw, lk = build(db, p, vs, fs)
            words, relocs = [], []
            for x in dw:
                if isinstance(x, tuple):
                    _, buf, hi, off, orv = x
                    relocs.append((len(words), buf, int(hi), off, orv))
                    words.append(orv)
                else:
                    words.append(x)
            if len(words) * 4 > IB_MAX:
                sys.exit(f'{p["name"]}: stream too long')
            vb, tex = vbuf_bytes(p), (next(iter(p['fs_tex'].values()))['data'] if p['fs_tex'] else b'')
            for n, data in (('VS', vs.bin), ('FS', fs.bin), ('VBUF', vb), ('TEX', tex)):
                if len(data) > REGIONS[BUF[n]][2]:
                    sys.exit(f'{p["name"]}: {n} data does not fit its region')
            nm = p['name']
            f.write(f'\n/* {nm}: VS {p["vs"]} ({vs.dwords} dwords, constlen {vs.constlen}), '
                    f'FS {p["fs"]} ({fs.dwords} dwords, constlen {fs.constlen});\n'
                    f' * varyings: ' + ', '.join(f'slot {v["slot"]} r{v["regid"] >> 2}.{"xyzw"[v["regid"] & 3]}'
                                                 f' mask {v["compmask"]:x} -> loc {v["loc"]}' for v in lk['var']) +
                    f'; stride {lk["max_loc"]} */\n')
            carray(f, 'uint32_t', f'm7_{nm}_stream', words, 6)
            f.write(f'static const struct m7_reloc m7_{nm}_relocs[{len(relocs)}] = {{\n')
            for r in relocs:
                f.write(f'\t{{ {r[0]}, {r[1]}, {r[2]}, 0x{r[3]:x}, 0x{r[4]:08x} }},\n')
            f.write('};\n')
            carray(f, 'uint32_t', f'm7_{nm}_vs', dwords(vs.bin))
            carray(f, 'uint32_t', f'm7_{nm}_fs', dwords(fs.bin))
            carray(f, 'uint32_t', f'm7_{nm}_vbuf', dwords(vb))
            carray(f, 'uint32_t', f'm7_{nm}_tex', dwords(tex))
            f.write(f'#define M7_{nm.upper()}_TEX_BYTES {len(tex)}\n')
            write_scene(os.path.join(odir, f'{nm}.scene'), p)
            dump(db, words, relocs, os.path.join(odir, f'{nm}.dump'))
            print(f'{nm}: {len(words)} dwords, {len(relocs)} relocations; VS {p["vs"]} FS {p["fs"]}; '
                  f'{len(lk["var"])} VS outputs, VPC stride {lk["max_loc"]}, total_in {lk["total_in"]}, '
                  f'{len(fs.tex)} texture(s)')
    print(hdr)


if __name__ == '__main__':
    main()
