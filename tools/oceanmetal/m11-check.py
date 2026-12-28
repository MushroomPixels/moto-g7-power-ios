#!/usr/bin/env python3
"""Offline check of OceanMetal's compute emitter (compute_emit.c, M11) against Mesa.

    python3 -I tools/oceanmetal/m11-check.py [--build DIR]     (default: the repository's build/)
    (environment: OM_SHADER_CACHE, OM_MESA_DIR override DIR's cache and Mesa checkout)

Needs, in DIR (made on the PC, none committed): metalsh/ocean-shaders.cache
(tools/oceanmetal/mkcache-m11.sh for the M11 kernels; the 3 CoreAnimation
kernels are in every cache) and mesa/ (a Mesa checkout: a5xx.xml). Skips (exit 0)
when one is missing; a scene whose kernel is not in the cache is skipped.

1. compute_regs.h must equal what tools/metalsh/gen-a5xx-regs.py generates from
   a5xx.xml for compute_emit.c (every register / field / enum name checked).
2. compute-host.c (+ compute_emit.c, tools/metalsh/ocean_a5xx_emit.c) emits one
   dispatch per scene: the M11 probe's dispatches (m11-scene.h) and the
   CoreAnimation kernels sum_apl_and_compute_dimming_factor, compute_apl and
   compute_apl_fast (a constexpr sampler: the indirect texture / sampler table
   and the border colours it fills are compared too).
3. This script builds the same dispatch the way Mesa's freedreno a5xx driver
   would for an equivalent ir3 variant: a transcription of fd5_launch_grid,
   cs_program_emit, fd5_emit_shader[_obj], fd5_emit_cs_state, emit_textures,
   emit_ubos, emit_ssbos, fd5_emit_images, ir3_emit_cs_consts (user consts,
   immediates, ir3_build_driver_params_cs) with every value encoded from
   named a5xx.xml fields (tools/oceangpu/gen-pipe.py's Db), and compares
   dword for dword and relocation for relocation. The driver's own choices
   (where Mesa's behaviour depends on gallium state Metal does not have) are
   applied to the reference as well and listed as DEVIATIONS.
4. Re-parses the driver's streams: pkt4/pkt7 parity, every register written
   named in a5xx.xml, every opcode known (dump in the temporary directory).
5. Checks the pipeline-level answers: the tile shader is refused,
   maxTotalThreadsPerThreadgroup / threadExecutionWidth as fd5_get_compute_state_info.

SPDX-License-Identifier: MIT
"""
import importlib.util
import os
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))

DEVIATIONS = [
    'CP_WAIT_FOR_IDLE before the constants: Mesa\'s ring_wfi emits it only when the batch needs one',
    'CACHE_FLUSH_TS (timestamp to the scratch page) + CP_WAIT_FOR_IDLE after CP_EXEC_CS: Mesa flushes at the '
    'end of the batch; the driver flushes after every dispatch so that the next one, a draw or the CPU sees the writes',
    'driver param work_dim = 3 (Metal has no work_dim; gallium passes info->work_dim)',
    'texture / sampler counts come from the kernel (tex_mask, bindings), not from the bound views',
    'oa5_emit_restore (fd5_emit_restore) starts every dispatch, as a sysmem batch does',
]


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


# ---------------------------------------------------------------- the cache (format: docs/metal-shader-cache.md)
class Cache:
    def __init__(self, path, mk):
        self.b = open(path, 'rb').read()
        h = struct.unpack_from(mk.HEADER_FMT, self.b, 0)
        (self.entry_count, _, self.entries_off) = h[5:8]
        self.strings_off, self.data_off = h[14], h[16]
        self.mk = mk

    def entry(self, i):
        mk = self.mk
        v = struct.unpack_from(mk.ENTRY_FMT, self.b, self.entries_off + i * mk.ENTRY_SIZE)
        keys = ('hash fc name library function flags stage metal_type fb_fetch_tex branchstack_hw max_reg '
                'max_half_reg constlen instrlen total_in code_off code_dwords instrs_count constant_data_size '
                'pvtmem_size shared_size num_samp fragcoord_compmask num_ubos num_driver_params tex_mask samp_mask '
                'image_mask ssbo_mask ldc_ubo_mask reserved imm_base imm_count imm_off').split()
        e = dict(zip(keys, v))
        arr = v[len(keys):]
        e['arr'] = {}
        for a in range(7):
            off, cnt, sz = arr[3 * a:3 * a + 3]
            fmt = mk.SUB[a]
            e['arr'][a] = [struct.unpack_from(fmt, self.b, self.data_off + off + k * sz) for k in range(cnt)]
        e['imm'] = list(struct.unpack_from(f'<{e["imm_count"]}I', self.b, self.data_off + e['imm_off']))
        e['name_s'] = self.b[self.strings_off + e['name']:].split(b'\0', 1)[0].decode()
        return e


# ---------------------------------------------------------------- the reference stream
def A(bo, hi=False, off=0, orv=0):
    return ('A', bo, hi, off, orv)


class Ref:
    """a stream with relocations as gen-pipe.py's Stream, registers by a5xx.xml name"""

    def __init__(self, gp, db):
        self.gp, self.db, self.dw = gp, db, []

    def r(self, name, *vals):
        got = self.db.regs.get(name)
        if got is None:
            sys.exit(f'register {name} not in a5xx.xml')
        self.dw += [self.gp.pkt4(got[0], len(vals)), *vals]

    def p7(self, opname, *payload):
        self.dw += [self.gp.pkt7(self.db.E('adreno_pm4_type3_packets', opname), len(payload)), *payload]

    def F(self, reg, **kw):
        return self.db.F(reg, **kw)

    def D(self, dom, n, **kw):
        return self.db.D(dom, n, **kw)

    def ls4(self, block, stype, num_unit, payload, dst_off=0, ext=None):
        d0 = self.D('CP_LOAD_STATE4', 0, DST_OFF=dst_off, STATE_SRC='SS4_INDIRECT' if ext else 'SS4_DIRECT',
                    STATE_BLOCK=block, NUM_UNIT=num_unit)
        if ext is None:
            self.p7('CP_LOAD_STATE4', d0, self.D('CP_LOAD_STATE4', 1, STATE_TYPE=stype, EXT_SRC_ADDR=0),
                    self.D('CP_LOAD_STATE4', 2, EXT_SRC_ADDR_HI=0), *payload)
        else:
            bo, off = ext
            self.p7('CP_LOAD_STATE4', d0, A(bo, False, off, self.D('CP_LOAD_STATE4', 1, STATE_TYPE=stype)),
                    A(bo, True, off))


# fd5_format.c, for the formats the scenes use: tex format, swizzle (fd5_tex_swiz), swap (fd5_pipe2swap), cpp
FORMATS = {70: ('TFMT5_8_8_8_8_UNORM', ('A5XX_TEX_X', 'A5XX_TEX_Y', 'A5XX_TEX_Z', 'A5XX_TEX_W'), 'WZYX', 4),
           80: ('TFMT5_8_8_8_8_UNORM', ('A5XX_TEX_Z', 'A5XX_TEX_Y', 'A5XX_TEX_X', 'A5XX_TEX_W'), 'WXYZ', 4)}
BK_DEVICE, BK_TEXTURE, BK_IMAGE, BK_SAMPLER, BK_THREADGROUP, BK_CONSTANT = 2, 3, 4, 5, 21, 1


def last_bit(m):
    return m.bit_length()


def scene(name):
    """the bindings compute-host.c makes for SCENE: buffers {index: (bo, size, bytes or None)},
    textures {index: (fmt, w, h, bo)}, samplers {index: 'default'}, grid"""
    M = {}
    for ln in open(os.path.join(HERE, 'm11-scene.h')):
        p = ln.split()
        if len(p) >= 3 and p[0] == '#define' and p[2][0].isdigit():
            M[p[1]] = int(p[2].rstrip('u'), 0)
    pat_n, red_n = M['M11_PAT_GROUPS'] * M['M11_PAT_LOCAL'], M['M11_RED_GROUPS'] * M['M11_RED_LOCAL']
    zero48 = bytes(48)
    if name in ('pattern', 'pattern-threads'):
        s = dict(buffers={0: (2, pat_n * 4, None), 1: (3, 4, struct.pack('<I', M['M11_PAT_K'])), 2: (4, pat_n * 4, None)},
                 groups=(M['M11_PAT_GROUPS'], 1, 1), local=(M['M11_PAT_LOCAL'], 1, 1))
        if name == 'pattern-threads':
            loc = M['M11_PAT_LOCAL']
            s['groups'] = ((M['M11_PAT_THREADS'] + loc - 1) // loc, 1, 1)
            s['threads'] = (M['M11_PAT_THREADS'], 1, 1)
        return s
    if name == 'reduce':
        return dict(buffers={0: (2, red_n * 4, None), 1: (3, M['M11_RED_GROUPS'] * 4, None)},
                    groups=(M['M11_RED_GROUPS'], 1, 1), local=(M['M11_RED_LOCAL'], 1, 1))
    if name == 'image':
        w, h, l = M['M11_IMG_W'], M['M11_IMG_H'], M['M11_IMG_LOCAL']
        return dict(textures={0: (70, w, h, 2), 1: (80, w, h, 3)}, groups=(w // l, h // l, 1), local=(l, l, 1))
    if name == 'sample':
        w, h, l = M['M11_SMP_W'], M['M11_SMP_H'], M['M11_SMP_LOCAL']
        dim = struct.pack('<4f', 1.0 / w, 1.0 / h, float(w), 0.0)
        return dict(textures={0: (70, w, h, 2)}, samplers={0: 'default'},
                    buffers={0: (3, w * h * 16, None), 1: (4, 16, dim)}, groups=(w // l, h // l, 1), local=(l, l, 1))
    if name == 'sum_apl':
        return dict(buffers={0: (2, 48, zero48), 1: (3, 64 * 16, None), 2: (4, 48, None), 3: (5, 131072, None)},
                    groups=(1, 1, 1), local=(64, 1, 1))
    if name == 'compute_apl':
        return dict(textures={0: (80, 720, 1520, 2)},
                    buffers={0: (3, 48, zero48), 2: (4, 64 * 16, None), 3: (5, 131072, None)},
                    groups=(8, 8, 1), local=(8, 8, 1))
    if name == 'compute_apl_fast':                  # constexpr sampler s#0 (linear, pixel, clamp to zero): border colours
        return dict(textures={0: (70, M['M11_APL_W'], M['M11_APL_H'], 2)},
                    buffers={0: (3, 48, zero48), 2: (4, M['M11_APL_GROUPS'] * 16, None), 3: (5, M['M11_APL_LUT'], None)},
                    groups=(M['M11_APL_GROUPS'], 1, 1), local=(M['M11_APL_LOCAL'], M['M11_APL_LOCAL'], 1))
    raise SystemExit(f'scene {name}')


def tex_layout(fmt, w, h):
    cpp = FORMATS[fmt][3]
    pitch = ((w + 63) & ~63) * cpp
    return pitch, pitch * ((h + 31) & ~31)


def reference(gp, db, e, s, restore):
    """what fd5_launch_grid emits for this variant and these bindings (see module doc)"""
    R = Ref(gp, db)
    F, D = R.F, R.D
    R.dw += restore
    EF_DBL, EF_SSBO, EF_INDIRECT, EF_FB_FETCH = 1 << 0, 1 << 5, 1 << 13, 1 << 18
    dbl = bool(e['flags'] & EF_DBL)
    binds = e['arr'][3]
    hwin = e['arr'][1]

    def bmask(kind, used=True):
        m = 0
        for b in binds:
            if b[0] == kind and not (b[1] & 2) and b[3] >= 0 and (not used or not (b[1] & 1)):
                m |= 1 << b[3]
        return m

    def sysval(sv):
        for x in hwin:
            if x[4] & 1 and x[0] == sv and x[2]:
                return x[1]
        return 0xfc

    # ---- cs_program_emit
    thrsz = 'FOUR_QUADS' if dbl else 'TWO_QUADS'
    instrlen = e['instrlen'] if e['instrlen'] <= 32 else 0
    R.r('SP_SP_CNTL', 0)
    R.r('HLSQ_CONTROL_0_REG', F('HLSQ_CONTROL_0_REG', FSTHREADSIZE='TWO_QUADS', CSTHREADSIZE=thrsz, _raw=0x880))
    R.r('SP_CS_CTRL_REG0', F('SP_CS_CTRL_REG0', THREADSIZE=thrsz, HALFREGFOOTPRINT=e['max_half_reg'] + 1,
                             FULLREGFOOTPRINT=e['max_reg'] + 1, BRANCHSTACK=e['branchstack_hw'],
                             BUFFER=instrlen != 0, _raw=0x2))
    R.r('HLSQ_CS_CONFIG', F('HLSQ_CS_CONFIG', CONSTOBJECTOFFSET=0, SHADEROBJOFFSET=0, ENABLED=True))
    R.r('HLSQ_CS_CNTL', F('HLSQ_CS_CNTL', INSTRLEN=instrlen, SSBO_ENABLE=bool(e['flags'] & EF_SSBO)))
    R.r('SP_CS_CONFIG', F('SP_CS_CONFIG', CONSTOBJECTOFFSET=0, SHADEROBJOFFSET=0, ENABLED=True))
    R.r('HLSQ_CS_CONSTLEN', e['constlen'] // 4, instrlen)
    # fd5_emit_shader_obj (pvtmem 0)
    R.r('SP_CS_OBJ_START', A(1), A(1, True), F('SP_CS_PVT_MEM_PARAM', MEMSIZEPERITEM=0, HWSTACKOFFSET=0), 0, 0,
        F('SP_CS_PVT_MEM_SIZE', TOTALPVTMEMSIZE=0))
    R.r('HLSQ_UPDATE_CNTL', 0x1f00000)
    R.r('HLSQ_CS_CNTL_0', F('HLSQ_CS_CNTL_0', WGIDCONSTID=sysval(47), UNK0=0xfc, UNK1=0xfc, LOCALIDREGID=sysval(42)),
        F('HLSQ_CS_CNTL_1', WORKITEMRASTORDER='WORKITEMRASTORDER_LINEAR'))
    if instrlen:
        R.ls4('SB4_CS_SHADER', 'ST4_SHADER', e['instrlen'], [], ext=(1, 0))

    # ---- fd5_emit_cs_state: emit_textures(SB4_CS_TEX), direct, or the indirect (s2en) table in memory
    tex = s.get('textures', {})
    images = bmask(BK_IMAGE)
    nt = last_bit(e['tex_mask'] | bmask(BK_TEXTURE))
    ns = last_bit(e['samp_mask'] | bmask(BK_SAMPLER))
    csamp = {c[0]: c for c in e['arr'][6]}           # constexpr samplers by hw slot (free slots below 16)
    if csamp:
        ns = max(ns, max(csamp) + 1)
    indirect = bool(e['flags'] & (EF_INDIRECT | EF_FB_FETCH)) or e['tex_mask'] >> 16 or e['samp_mask'] >> 16
    if not indirect:
        nt, ns = min(nt, 16), min(ns, 16)
    CS = load('checkcsamp', os.path.join(REPO, 'tools/metalsh/check-csamp.py'))
    samp, border, uses_border = [], [], []
    for i in range(ns):
        if s.get('samplers', {}).get(i) == 'default':     # fd5_sampler_state_create(default MTLSamplerDescriptor)
            samp += [D('A5XX_TEX_SAMP', 0, XY_MAG='A5XX_TEX_NEAREST', XY_MIN='A5XX_TEX_NEAREST', ANISO='A5XX_TEX_ANISO_1',
                       WRAP_S='A5XX_TEX_CLAMP_TO_EDGE', WRAP_T='A5XX_TEX_CLAMP_TO_EDGE',
                       WRAP_R='A5XX_TEX_CLAMP_TO_EDGE', LOD_BIAS=0.0),
                     D('A5XX_TEX_SAMP', 1, CUBEMAPSEAMLESSFILTOFF=True, MIN_LOD=0.0, MAX_LOD=0.125),
                     D('A5XX_TEX_SAMP', 2, BCOLOR_OFFSET=i), 0]
            border.append(bytes(128))
            uses_border.append(False)
        elif i in csamp:                                    # the decoded AIR state (check-csamp.py's Ref)
            m = CS.metal_of_record(CS.mkcache.decode_csamp(csamp[i][4]))
            samp += CS.Ref(db).words(m, i)
            border.append(CS.border_entry(m))
            uses_border.append(any(m[k] in (CS.ZERO, CS.BORDER) for k in 'str'))
        else:                                               # dummy_sampler
            samp += [0, 0, D('A5XX_TEX_SAMP', 2, BCOLOR_OFFSET=i), 0]
            border.append(bytes(128))
            uses_border.append(False)
    views = []
    for i in range(nt):
        t = tex.get(i) if not (images >> i & 1) else None
        if t is None:                                       # dummy_view
            views.append([0] * 12)
            continue
        fmt, w, h, bo = t
        tf, sw, _, cpp = FORMATS[fmt]
        pitch, layer = tex_layout(fmt, w, h)
        d5 = D('A5XX_TEX_CONST', 5, DEPTH=1)
        views.append([D('A5XX_TEX_CONST', 0, FMT=tf, SAMPLES='MSAA_ONE', SWIZ_X=sw[0], SWIZ_Y=sw[1], SWIZ_Z=sw[2],
                        SWIZ_W=sw[3], MIPLVLS=0, TILE_MODE='TILE5_LINEAR'),
                      D('A5XX_TEX_CONST', 1, WIDTH=w, HEIGHT=h),
                      D('A5XX_TEX_CONST', 2, PITCHALIGN=(cpp.bit_length() - 1 + 6) - 6, PITCH=pitch, TYPE='A5XX_TEX_2D'),
                      D('A5XX_TEX_CONST', 3, ARRAY_PITCH=layer), A(bo), A(bo, True, 0, d5), 0, 0, 0, 0, 0, 0])
    R.table, R.border = [], b''
    if not indirect:
        if ns:
            R.ls4('SB4_CS_TEX', 'ST4_SHADER', ns, samp)
        if nt:
            R.ls4('SB4_CS_TEX', 'ST4_CONSTANTS', nt, sum(views, []))
    else:                                                   # 16-dword stride; addresses written as 0 + offset
        con = (nt * 64 + 63) & ~63

        def plain(x):
            if not isinstance(x, tuple):
                return x
            _, _, hi, off, orv = x
            return ((off >> 32) if hi else (off & 0xffffffff)) | orv
        for v in views:
            R.table += [plain(x) for x in v] + [0] * 4
        R.table += [0] * ((con - nt * 64) // 4)
        R.table += samp + [0] * ((((ns or 1) * 16 + 63) & ~63) // 4 - len(samp))
        R.r('TPL1_CS_TEX_CONST', A(6), A(6, True))
        R.r('TPL1_CS_TEX_SAMP', A(6, False, con), A(6, True, con))
    if any(uses_border):                                    # emit_border_color(is_compute)
        R.border = b''.join(border)
        R.r('TPL1_CS_BORDER_COLOR_BASE', A(7), A(7, True))
    for st in ('VS', 'HS', 'DS', 'GS', 'FS'):
        R.r(f'TPL1_{st}_TEX_COUNT', 0)
    R.r('TPL1_CS_TEX_COUNT', 0xffffffff if images else nt)
    # emit_ubos(SB4_CS_UBO, 0, 0): only for ldc (num_ubos)
    count = max(e['num_ubos'], last_bit(e['ldc_ubo_mask']))
    bufs = s.get('buffers', {})
    if count:
        R.ls4('SB4_CS_UBO', 'ST4_UBO', count, sum(([A(bufs[i][0]), A(bufs[i][0], True)] if i in bufs else [0, 0]
                                                    for i in range(count)), []))
        units = (count + 3) // 4
        pl = []
        for i in range(units * 2):
            dw = 0
            for j in range(2):
                u = i * 2 + j
                if u < count and u in bufs:
                    dw |= min((bufs[u][1] + 15) // 16, 0xffff) << (16 * j)
            pl.append(dw)
        R.ls4('SB4_CS_UBO', 'ST4_CONSTANTS', units, pl)
    # emit_ssbos(SB4_CS_SSBO)
    count = last_bit(bmask(BK_DEVICE))
    if count:
        pl = []
        for i in range(count):
            sz = (bufs[i][1] + 3) // 4 if i in bufs else 0
            pl += [D('A5XX_SSBO_1', 0, WIDTH=sz & 0xffff), D('A5XX_SSBO_1', 1, HEIGHT=sz >> 16)]
        R.ls4('SB4_CS_SSBO', 'ST4_CONSTANTS', count, pl)
        R.ls4('SB4_CS_SSBO', 'ST4_UBO', count, sum(([A(bufs[i][0]), A(bufs[i][0], True)] if i in bufs else [0, 0]
                                                     for i in range(count)), []))
    # fd5_emit_images: emit_image_ssbo(v->num_ssbos + index)
    num_ssbos = last_bit(bmask(BK_DEVICE, used=False))
    for n in range(32):
        if not images >> n & 1:
            continue
        fmt, w, h, bo = tex[n]
        tf, _, swap, cpp = FORMATS[fmt]
        pitch, layer = tex_layout(fmt, w, h)
        slot = num_ssbos + n
        R.ls4('SB4_CS_SSBO', 'ST4_SHADER', 1, [D('A5XX_SSBO_0', 0, BASE_LO=0), D('A5XX_SSBO_0', 1, PITCH=pitch),
                                               D('A5XX_SSBO_0', 2, ARRAY_PITCH=layer), D('A5XX_SSBO_0', 3, CPP=cpp)],
              dst_off=slot)
        R.ls4('SB4_CS_SSBO', 'ST4_CONSTANTS', 1, [D('A5XX_SSBO_1', 0, FMT=tf, SWAP=swap, WIDTH=w),
                                                  D('A5XX_SSBO_1', 1, HEIGHT=h, DEPTH=1)], dst_off=slot)
        R.ls4('SB4_CS_SSBO', 'ST4_UBO', 1, [A(bo), A(bo, True)], dst_off=slot)

    # ---- fd5_emit_cs_consts = ir3_emit_cs_consts
    R.p7('CP_WAIT_FOR_IDLE')                                    # deviation 1
    limit = 16 * e['constlen']
    for (block, _, start, end, off) in e['arr'][4]:             # ir3_emit_user_consts
        size = min(end - start, limit - off) if limit > off else 0
        if not size:
            continue
        bo, bsize, cpu = bufs[block]
        if cpu is not None:                                     # cb->user_buffer (setBytes): padded copy
            p = (cpu[start:] + bytes(size))[:size]
            R.ls4('SB4_CS_SHADER', 'ST4_CONSTANTS', size // 16, list(struct.unpack(f'<{size // 4}I', p)), dst_off=off // 16)
        else:                                                   # emit_const_prsc -> fd5_emit_const_bo
            R.ls4('SB4_CS_SHADER', 'ST4_CONSTANTS', size // 16, [], dst_off=off // 16, ext=(bo, start))
    if e['imm_count']:                                          # ir3_emit_immediates
        base = e['imm_base']
        size = min((e['imm_count'] + 3) // 4 + base, e['constlen']) - base
        if size > 0:
            vals = (e['imm'] + [0] * 4 * size)[:4 * size]
            R.ls4('SB4_CS_SHADER', 'ST4_CONSTANTS', size, vals, dst_off=base)
    for (typ, _, off, _sz, _) in e['arr'][5]:                   # ir3_emit_cs_driver_params
        if typ != 3 or off >= e['constlen']:
            continue
        size = min(e['num_driver_params'], (e['constlen'] - off) * 4)
        size = (size + 15) & ~15
        sg = 32 * (2 if dbl else 1)
        g, l = s['groups'], s['local']
        params = [g[0], g[1], g[2], 3, 0, 0, 0, sg, l[0], l[1], l[2], sg.bit_length() - 1, 0, 0, 0, 0]
        if size:
            R.ls4('SB4_CS_SHADER', 'ST4_CONSTANTS', size // 4, (params + [0] * size)[:size], dst_off=off)

    # ---- fd5_launch_grid
    g, l = s['groups'], s['local']
    gs = s.get('threads', tuple(l[i] * g[i] for i in range(3)))
    R.r('HLSQ_CS_NDRANGE_0', F('HLSQ_CS_NDRANGE_0', KERNELDIM=3, LOCALSIZEX=l[0] - 1, LOCALSIZEY=l[1] - 1,
                               LOCALSIZEZ=l[2] - 1),
        F('HLSQ_CS_NDRANGE_1', GLOBALSIZE_X=gs[0]), 0, F('HLSQ_CS_NDRANGE_3', GLOBALSIZE_Y=gs[1]), 0,
        F('HLSQ_CS_NDRANGE_5', GLOBALSIZE_Z=gs[2]), 0)
    R.r('HLSQ_CS_KERNEL_GROUP_X', 1, 1, 1)
    R.p7('CP_EXEC_CS', 0, D('CP_EXEC_CS', 1, NGROUPS_X=g[0]), D('CP_EXEC_CS', 2, NGROUPS_Y=g[1]),
         D('CP_EXEC_CS', 3, NGROUPS_Z=g[2]))
    # deviation 2: fd5_emit_flush
    R.p7('CP_EVENT_WRITE', D('CP_EVENT_WRITE', 0, EVENT='CACHE_FLUSH_TS', TIMESTAMP=True), A(9), A(9, True), 0)
    R.p7('CP_WAIT_FOR_IDLE')
    words, relocs = [], []
    for i, x in enumerate(R.dw):
        if isinstance(x, tuple):
            _, bo, hi, off, orv = x
            relocs.append((i, bo, 1 if hi else 0, off, orv))
            words.append(((off >> 32) if hi else (off & 0xffffffff)) | orv)
        else:
            words.append(x)
    return words, relocs, R.table, R.border


# ---------------------------------------------------------------- stream re-parse
def decode(gp, db, words, path):
    byoff = {}
    for name, (off, node) in db.regs.items():
        byoff.setdefault(off, name)
        if node.tag.endswith('reg64'):
            byoff.setdefault(off + 1, name + '+HI')
    ops = {v: k for k, v in db.enums['adreno_pm4_type3_packets'].items()}
    lines, i = [], 0
    while i < len(words):
        h = words[i]
        if h >> 28 == 4:
            n, reg = h & 0x7f, (h >> 8) & 0x3ffff
            if h != gp.pkt4(reg, n):
                return f'dword {i}: bad pkt4 header {h:#x}'
            if reg not in byoff:
                return f'dword {i}: pkt4 writes {reg:#x}, which a5xx.xml does not name'
            for k in range(n):
                lines.append(f'{i + 1 + k:4d}  {byoff.get(reg + k, "(burst)"):34s} = {words[i + 1 + k]:#010x}')
            i += 1 + n
        elif h >> 28 == 7:
            n, op = h & 0x3fff, (h >> 16) & 0x7f
            if h != gp.pkt7(op, n):
                return f'dword {i}: bad pkt7 header {h:#x}'
            if op not in ops:
                return f'dword {i}: unknown opcode {op:#x}'
            lines.append(f'{i:4d}  {ops[op]} ({n}) ' + ' '.join(f'{x:08x}' for x in words[i + 1:i + 1 + min(n, 16)]))
            i += 1 + n
        else:
            return f'dword {i}: not a pkt4/pkt7 header: {h:#x}'
    if i != len(words):
        return 'the last packet runs past the end'
    open(path, 'w').write('\n'.join(lines) + '\n')
    return None


def limits(e):
    """fd5_get_compute_state_info for gpu 506 (threadsize_base 32, max_wg_waves 16, reg_size_vec4 64)"""
    dbl = e['flags'] & 1
    ts = 32 << dbl
    mx = ts * 16
    regs = e['max_reg'] + 1 + (e['max_half_reg'] + 2) // 2
    if regs:
        mx = min(mx, 64 // (regs * (2 if dbl else 1)) * 32)
    return max(min(mx, 1024), ts), ts


def main():
    build = os.path.join(REPO, 'build')
    if len(sys.argv) > 2 and sys.argv[1] == '--build':
        build = os.path.abspath(sys.argv[2])
    cache = os.environ.get('OM_SHADER_CACHE') or os.path.join(build, 'metalsh/ocean-shaders.cache')
    mesa = os.environ.get('OM_MESA_DIR') or os.path.join(build, 'mesa')
    for need in (cache, os.path.join(mesa, 'src/freedreno/registers/adreno/a5xx.xml')):
        if not os.path.exists(need):
            print(f'(no {need}: skipped the M11 compute stream check)')
            return 0
    mk = load('mkcache', os.path.join(REPO, 'tools/metalsh/mkcache.py'))
    gp = load('genpipe', os.path.join(REPO, 'tools/oceangpu/gen-pipe.py'))
    db = gp.Db(mesa)
    c = Cache(cache, mk)
    bad = 0
    with tempfile.TemporaryDirectory() as td:
        regs = os.path.join(td, 'compute_regs.h')
        run([sys.executable, '-I', os.path.join(REPO, 'tools/metalsh/gen-a5xx-regs.py'), mesa, regs,
             os.path.join(HERE, 'compute_emit.c')])
        same = open(regs).read() == open(os.path.join(HERE, 'compute_regs.h')).read()
        print(f'compute_regs.h: {"matches" if same else "DIFFERS from"} gen-a5xx-regs.py output for compute_emit.c')
        bad += not same
        exe = os.path.join(td, 'compute-host')
        run(['cc', '-std=c11', '-O1', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-I', HERE,
             '-I', os.path.join(REPO, 'tools/metalsh'), '-o', exe, os.path.join(HERE, 'compute-host.c'),
             os.path.join(HERE, 'compute_emit.c'), os.path.join(REPO, 'tools/metalsh/ocean_a5xx_emit.c')])
        for name in ('pattern', 'pattern-threads', 'reduce', 'image', 'sample', 'sum_apl', 'compute_apl',
                     'compute_apl_fast'):
            outp = run([exe, cache, name])
            first = outp.splitlines()[0] if outp else ''
            if first.startswith('error no cache entry'):
                print(f'M11 {name}: {first[6:]}: skipped (tools/oceanmetal/mkcache-m11.sh)')
                continue
            if any(ln.startswith('error') for ln in outp.splitlines()):
                print(f'M11 {name}: driver refused: {outp.strip().splitlines()[-1]}')
                bad += 1
                continue
            ent = int(next(ln for ln in outp.splitlines() if ln.startswith('entry '))[6:])
            rn = int(next(ln for ln in outp.splitlines() if ln.startswith('restore '))[8:])
            lim = tuple(int(x) for x in next(ln for ln in outp.splitlines() if ln.startswith('limits ')).split()[1:])
            got_w = [int(ln[3:], 16) for ln in outp.splitlines() if ln.startswith('dw ')]
            got_r = [tuple(int(x, 16) if k >= 3 else int(x) for k, x in enumerate(ln.split()[1:]))
                     for ln in outp.splitlines() if ln.startswith('reloc ')]
            got_t = [int(ln[6:], 16) for ln in outp.splitlines() if ln.startswith('table ')]
            got_b = b''.join(struct.pack('<I', int(ln[7:], 16)) for ln in outp.splitlines() if ln.startswith('border '))
            e = c.entry(ent)
            want_w, want_r, want_t, want_b = reference(gp, db, e, scene(name), got_w[:rn])
            mem_ok = want_t == got_t and want_b == got_b
            ok = want_w == got_w and sorted(want_r) == sorted(got_r) and mem_ok
            err = decode(gp, db, got_w, os.path.join(td, f'{name}.dump'))
            lim_ok = lim == limits(e)
            print(f'M11 {name}: {e["name_s"]} (entry {ent}, instrlen {e["instrlen"]}, constlen {e["constlen"]}): '
                  f'Mesa-equivalent {len(want_w)} dwords / {len(want_r)} relocs, driver {len(got_w)} / {len(got_r)}: '
                  f'{"IDENTICAL" if ok else "DIFFERENT"}'
                  f'{"" if not want_t and not want_b else "; texture/sampler table %d dwords, border colours %d bytes %s" % (len(want_t), len(want_b), "identical" if mem_ok else "DIFFERENT")}'
                  f'; re-parse {"ok" if not err else err}; '
                  f'maxTotalThreadsPerThreadgroup {lim[0]} threadExecutionWidth {lim[1]} '
                  f'{"ok" if lim_ok else "(fd5_get_compute_state_info: %d %d)" % limits(e)}')
            if not ok:
                bad += 1
                a, b = gp_regs(gp, db, want_w), gp_regs(gp, db, got_w)
                for x, y in [(x, y) for x, y in zip(a, b) if x != y][:10]:
                    print(f'  Mesa {x}\n  ours {y}')
                if len(a) != len(b):
                    print(f'  {len(a)} vs {len(b)} writes')
                if sorted(want_r) != sorted(got_r):
                    print(f'  relocations: {sorted(set(want_r) ^ set(got_r))[:8]}')
                if want_t != got_t:
                    print(f'  table: Mesa {" ".join("%08x" % x for x in want_t[:40])}\n  ours {" ".join("%08x" % x for x in got_t[:40])}')
                if want_b != got_b:
                    print(f'  border: Mesa {want_b[:64].hex()} ({len(want_b)})\n  ours {got_b[:64].hex()} ({len(got_b)})')
            bad += bool(err) + (not lim_ok)
        outp = run([exe, cache, 'tile_downsample_2'])
        refused = 'tile shader' in outp
        print(f'M11 tile_downsample_2 (-tile-fallback entry): '
              f'{"refused at pipeline creation (no tile dispatch): ok" if refused else outp.strip().splitlines()[-1:]}')
        if 'no cache entry' not in outp:
            bad += not refused
    print('deviations from Mesa applied to the reference:')
    for d in DEVIATIONS:
        print(f'  - {d}')
    print('M11 compute stream check passed' if not bad else 'M11 compute stream check FAILED')
    return 1 if bad else 0


def gp_regs(gp, db, words):
    byoff = {}
    for name, (off, node) in db.regs.items():
        byoff.setdefault(off, name)
    out, i = [], 0
    while i < len(words):
        h = words[i]
        if h >> 28 == 4:
            n, reg = h & 0x7f, (h >> 8) & 0x3ffff
            for k in range(n):
                out.append((byoff.get(reg + k, hex(reg + k)), hex(words[i + 1 + k])))
            i += 1 + n
        else:
            n = h & 0x3fff
            out.append((f'pkt7 {(h >> 16) & 0x7f:#x}', tuple(hex(x) for x in words[i + 1:i + 1 + n])))
            i += 1 + n
    return out


if __name__ == '__main__':
    sys.exit(main())
