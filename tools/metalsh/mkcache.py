#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build the ahead-of-time Adreno 506 shader cache (format: docs/metal-shader-cache.md,
C view: tools/metalsh/ocean_shader_cache.h).

    python3 -I tools/metalsh/mkcache.py [-o OUT.cache] [-j N] [--variants FILE]... [--tile-fallback]
                                        [--ca-set all|recorded|predicted|adreno|pipelinelib|none]
                                        [--desc PIPELINES.DESC]
                                        [--ubo-speculate all|used|none] [--air2ir3-flag FLAG]...
                                        [--air2ir3 PATH] [--work DIR] [LIB.metallib | LIBDIR]...

Defaults: QuartzCore's default.metallib (build/metalre-sh/QuartzCore-default.metallib)
and the 451 pipelinelib metallibs (build/metalre-sh/pl/libs/*.metallib), output
build/metalsh/ocean-shaders.cache plus a text report next to it (.txt).

Every vertex/fragment/kernel function of every library is extracted (metallib.py),
its HASH tag checked against SHA-256 of the wrapped bitcode, and compiled with
build/metalsh/air2ir3 for gpu id 506. Each function is compiled once with no
function-constant values (as newFunctionWithName: without constantValues), plus
one entry per function-constant variant:

- CoreAnimation's sets (cavariants.py, docs/metal-ca-variants.md), generated from
  QuartzCore's default.pipelinelib/pipelines.desc when it is found (--desc), set
  chosen with --ca-set: all (default) = recorded + predicted; recorded = pipelinelib +
  adreno (the cache before the predicted sets); predicted = cavariants.py's
  predicted_set, the cpf / non-XR / one-substitution sets CA asks for on OceanMetal;
  none turns them off;
- variants files (--variants, repeatable), one specialisation per line:

    <function name> KEY=VALUE [KEY=VALUE]...       # '#' starts a comment

  KEY is a constant index or a name, optionally with the MTLDataType name CA passes
  (fc_blend_function:uchar=54); names are resolved with the function's CNST table.
  VALUE is the bit pattern (decimal or 0x hex; float bits; vector element i at bit
  i * width, so uchar3 {5, 1, 6} is 0x060105).
  Lines of CA's uber shaders with every constant typed (fc-misses.py's output) are
  also written to <cache>.ca-variants once they compiled, for fc-host.

A variant applies to every library function of that name that declares all its
constants (the 451 pipelinelib functions are already specialised: none). --tile-fallback
retries functions that fail on an imageblock argument with air2ir3 -tile-fallback
(imageblock reads become texel fetches of the render target, entry flag
TILE_FALLBACK). Functions that do not
compile are listed in the report, not in the cache.

air2ir3 options for every compile:
- --ubo-speculate: which constant-buffer reads behind branches go to the const file
  (docs/metal-shader-perf.md 3.1). all (default, air2ir3 -ubo-speculate-all): every
  constant buffer, the draw's emitter uploads zeros for an unbound pushed buffer and
  clamps pushes to the bound length (ocean_a5xx_emit.c emit_consts); used: only
  buffers the shader also reads unconditionally (air2ir3's own default); none:
  -no-ubo-speculate (the old code);
- --air2ir3-flag FLAG (repeatable): passed through as is;
- --air2ir3 PATH (default build/metalsh/air2ir3), --work DIR (default
  build/metalsh/cache-work): e.g. a git worktree using the main checkout's compiler.
The flags are part of the header's tool id (SHA-256 of the binary and the flags) and
of the report's first line. The cache holds output of
Apple's shaders: it stays under build/ and is never committed.
"""
import concurrent.futures as cf
import hashlib
import json
import os
import re
import struct
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, HERE)
import metallib  # noqa: E402

AIR2IR3 = os.path.join(REPO, 'build/metalsh/air2ir3')
WORK = os.path.join(REPO, 'build/metalsh/cache-work')

# ---------------------------------------------------------------- format constants
# (keep in sync with ocean_shader_cache.h / docs/metal-shader-cache.md)
MAGIC = 0x4348534f          # 'OSHC'
VERSION = 2                 # 2: decoded constexpr samplers (CSAMP records of 40 bytes)
HEADER_FMT = '<IHHII' + 'I' * 15 + '16s'
HEADER_SIZE = struct.calcsize(HEADER_FMT)
assert HEADER_SIZE == 92, HEADER_SIZE
HEADER_PAD = 96
ALIAS_FMT = '<IIII'         # library, function index, fc_digest low 32 bits (0 = none), entry index
ALIAS_SIZE = struct.calcsize(ALIAS_FMT)
LIB_FMT = '<III16sI'        # name, path, function count, uuid, flags
LIB_SIZE = struct.calcsize(LIB_FMT)
assert LIB_SIZE == 32
ENTRY_FMT = ('<32sQ'        # func_hash, fc_digest
             'IIII'         # name, library, function index in library, flags
             'BBBB'         # stage, metal function type, fb_fetch_tex (0xff none), branchstack_hw
             'bbHHH'        # max_reg, max_half_reg, constlen (vec4), instrlen (16-instr units), total_in
             'IIII'         # code_off, code_dwords, instrs_count, constant_data_size
             'II'           # pvtmem_size, shared_size
             'BBBB'         # num_samp, fragcoord_compmask, num_ubos, num_driver_params
             'IIIIII'       # tex_mask, samp_mask, image_mask, ssbo_mask, ldc_ubo_mask, reserved
             'HHI'          # imm_base_vec4, imm_count, imm_off
             + 'IHH' * 8)   # arrays: (off, count, record size)
ENTRY_SIZE = struct.calcsize(ENTRY_FMT)
assert ENTRY_SIZE == 192, ENTRY_SIZE
NARRAYS = 8
A_FC, A_HWIN, A_HWOUT, A_BIND, A_UBO, A_CALLOC, A_CSAMP = range(7)
FC_FMT = '<HBBI'            # id, type, flags(bit0 defined), value bits
HWIN_FMT = '<BBBBBBBB'      # slot, regid, compmask, inloc, flags, pad*3
HWOUT_FMT = '<BBBB'         # slot, regid, half, pad
BIND_FMT = '<BBHhBBBBBBIIIII'  # kind, flags, argno, index, varying_slot, interp, sampling, raster_order_group,
                               # 2 pad, name, type, varying, size, reserved
UBO_FMT = '<HHIII'          # buffer (Metal index), pad, start, end, const_offset (bytes)
CALLOC_FMT = '<BBHHH'       # type, pad, offset_vec4, size_vec4, pad
CSAMP_FMT = ('<HBBIQ'       # hw sampler index, flags (1 decoded), pad, pad, packed AIR sampler state
             'BBBBBBBBBBBB'  # s, t, r, min, mag, mip, compare, max_anisotropy, border, normalized, reduction, pad
             'ffI')          # lod_min, lod_max, reserved
SUB = {A_FC: FC_FMT, A_HWIN: HWIN_FMT, A_HWOUT: HWOUT_FMT, A_BIND: BIND_FMT, A_UBO: UBO_FMT,
       A_CALLOC: CALLOC_FMT, A_CSAMP: CSAMP_FMT}
assert [struct.calcsize(SUB[i]) for i in range(7)] == [8, 8, 4, 32, 16, 8, 40]

STAGES = {'MESA_SHADER_VERTEX': 0, 'MESA_SHADER_FRAGMENT': 1, 'MESA_SHADER_COMPUTE': 2}
FUNC_TYPE = {'vertex': 0, 'fragment': 1, 'kernel': 2}

# entry flags
EF = dict(DOUBLE_THREADSIZE=1 << 0, NEED_PIXLOD=1 << 1, NEED_FULL_QUAD=1 << 2, HAS_KILL=1 << 3,
          NO_EARLYZ=1 << 4, HAS_SSBO=1 << 5, FRAG_FACE=1 << 6, MERGEDREGS=1 << 7,
          NEED_DRIVER_PARAMS=1 << 8, HAS_BRANCH=1 << 9, USES_LDC=1 << 10, USES_GLOBAL_MEM=1 << 11,
          USES_PRIVATE_MEM=1 << 12, USES_INDIRECT_TEX=1 << 13, WRITES_PSIZE=1 << 14, WRITES_DEPTH=1 << 15,
          USES_IMAGE=1 << 16, USES_SHARED=1 << 17, FB_FETCH=1 << 18, USES_RASTER_ORDER=1 << 19,
          TILE_FALLBACK=1 << 20, FB_UNREAD=1 << 21)

# binding kinds
BK = {k: i for i, k in enumerate([
    'other', 'buffer_constant', 'buffer_device', 'texture', 'image', 'sampler', 'vertex_input',
    'fragment_input', 'position_in', 'front_facing', 'point_coord', 'render_target_in', 'vertex_id',
    'instance_id', 'compute_builtin', 'out_position', 'out_point_size', 'out_varying', 'out_render_target',
    'out_depth', 'imageblock', 'threadgroup'])}
BF_UNUSED, BF_OUTPUT, BF_PREDICATED_OFF, BF_READ_WRITE = 1, 2, 4, 8
HWIN_SYSVAL, HWIN_BARY, HWIN_FLAT, HWIN_RASTERFLAT, HWIN_HALF = 1, 2, 4, 8, 16
INTERP = {'perspective': 0, 'no_perspective': 1, 'flat': 2}
SAMPLING = {'center': 0, 'centroid': 1, 'sample': 2}
FC_TYPES = {'bool': 53, 'char': 45, 'uchar': 49, 'short': 37, 'ushort': 41, 'int': 29, 'uint': 33,
            'half': 16, 'float': 3}   # MTLDataType numbering (llvm-dis type names)


# ---------------------------------------------------------------- constexpr samplers
# The AIR word (docs/metal-constexpr-samplers.md), decoded into Metal API numbering.
CS_DECODED = 1
CS_NO_COMPARE = 0xff
CS_ADDR = {0: 5, 1: 0, 2: 2, 3: 3}   # AIR clamp_to_border (clamp_to_zero), clamp_to_edge, repeat, mirrored_repeat
                                     # -> MTLSamplerAddressMode ClampToBorderColor, ClampToEdge, Repeat, MirrorRepeat
CS_COMPARE = {0: CS_NO_COMPARE, 1: 1, 2: 3, 3: 4, 4: 6, 5: 2, 6: 5, 7: 7, 8: 0}
# AIR none, less, less_equal, greater, greater_equal, equal, not_equal, always, never -> MTLCompareFunction


def decode_csamp(w):
    """AIR constexpr sampler i64 -> dict of Metal-numbered fields; 'decoded' is False when a field holds a
    value outside the known encoding (the other fields are then best effort)."""
    def half(h):
        return struct.unpack('<e', struct.pack('<H', h))[0]
    f = lambda lo, n: (w >> lo) & ((1 << n) - 1)  # noqa: E731
    ok = bool(w >> 63 & 1) and f(60, 3) == 0
    addr = []
    for lo in (0, 3, 6):
        ok &= f(lo, 3) in CS_ADDR
        addr.append(CS_ADDR.get(f(lo, 3), 0xff))
    filt = [f(9, 2), f(11, 2)]               # mag, min: 0 nearest, 1 linear, 2 bicubic
    ok &= all(x <= 2 for x in filt) and f(13, 2) <= 2 and f(16, 4) in CS_COMPARE and f(56, 2) <= 2 and f(58, 2) <= 2
    return dict(decoded=ok, s=addr[0], t=addr[1], r=addr[2], mag=filt[0], min=filt[1], mip=f(13, 2),
                normalized=1 - f(15, 1), compare=CS_COMPARE.get(f(16, 4), CS_NO_COMPARE),
                max_anisotropy=f(20, 4) + 1, lod_min=half(f(24, 16)), lod_max=half(f(40, 16)),
                border=f(56, 2), reduction=f(58, 2))


def csamp_record(hw_index, w):
    d = decode_csamp(w)
    return (hw_index, CS_DECODED if d['decoded'] else 0, 0, 0, w, d['s'], d['t'], d['r'], d['min'], d['mag'],
            d['mip'], d['compare'], d['max_anisotropy'], d['border'], d['normalized'], d['reduction'], 0,
            d['lod_min'], d['lod_max'], 0)


def fc_digest(fcs):
    """FNV-1a 64 over the sorted (u16 id, u16 0, u32 value) records; 0 when there are none."""
    if not fcs:
        return 0
    h = 0xcbf29ce484222325
    for fid, val in sorted(fcs):
        for byte in struct.pack('<HHI', fid, 0, val & 0xffffffff):
            h ^= byte
            h = (h * 0x100000001b3) & 0xffffffffffffffff
    return h or 1


class Strings:
    def __init__(self):
        self.buf = bytearray(b'\0')
        self.idx = {'': 0}

    def __call__(self, s):
        if s is None:
            s = ''
        if s not in self.idx:
            self.idx[s] = len(self.buf)
            self.buf += s.encode() + b'\0'
        return self.idx[s]


# ---------------------------------------------------------------- compile
TILE_FALLBACK = False


def compile_one(job):
    bc, out, fcs = job
    job, ok, err = compile_with(job, [])
    if not ok and TILE_FALLBACK and 'air.imageblock' in err:
        job, ok, err = compile_with(job, ['-tile-fallback'])
    return job, ok, err


# air2ir3 options for every compile (--ubo-speculate, --air2ir3-flag)
UBO_SPECULATE = {'all': ['-ubo-speculate-all'], 'used': [], 'none': ['-no-ubo-speculate']}
AIR2IR3_FLAGS = list(UBO_SPECULATE['all'])


def compile_with(job, extra):
    bc, out, fcs = job
    args = [AIR2IR3, '-o', out + '.bin', '-r', out + '.json'] + AIR2IR3_FLAGS + extra
    for fid, val in fcs:
        args += ['-fc', f'{fid}={val}']
    args.append(bc)
    try:
        p = subprocess.run(args, capture_output=True, text=True, timeout=300)
    except subprocess.TimeoutExpired:
        return job, False, 'timeout'
    open(out + '.asm', 'w').write(p.stdout)
    if p.returncode:
        err = (p.stderr.strip().splitlines() or [f'exit {p.returncode}'])[-1]
        return job, False, err.replace(bc + ': ', '')
    return job, True, ''


ASM_TEX = re.compile(r'\bt#(\d+)')
ASM_SAMP = re.compile(r'\bs#(\d+)')
ASM_BRANCH = re.compile(r'^\s*(?:\([^)]*\))*\s*(br|brac|brax|bany|ball|jump|call|ret|shps|getone|predt|predf|prede)\b')


def asm_facts(asm):
    instrs = [ln for ln in asm.splitlines() if ln.strip() and not ln.startswith(';')]
    f = dict(tex=0, samp=0, ldc=0, flags=0)
    for ln in instrs:
        for m in ASM_TEX.finditer(ln):
            f['tex'] |= 1 << int(m[1])
        for m in ASM_SAMP.finditer(ln):
            f['samp'] |= 1 << int(m[1])
        body = re.sub(r'^\s*(?:\([^)]*\)\s*)*', '', ln)
        op = body.split(None, 1)[0] if body else ''
        if ASM_BRANCH.match(ln):
            f['flags'] |= EF['HAS_BRANCH']
        if op.startswith('ldc'):
            f['flags'] |= EF['USES_LDC']
            m = re.search(r',\s*(\d+)\s*$', body)       # ldc dst, vec4 offset, UBO index (imm)
            if not m or '.imm' not in op:
                raise SystemExit(f'unexpected ldc form: {ln.strip()}')
            f['ldc'] |= 1 << int(m[1])
        if op.startswith(('ldg', 'stg')) and not op.startswith(('ldgb', 'stgb')):
            f['flags'] |= EF['USES_GLOBAL_MEM']
        if op.startswith(('ldp', 'stp')):
            f['flags'] |= EF['USES_PRIVATE_MEM']
        if op.startswith(('ldl.', 'stl.', 'ldlw', 'stlw')):
            f['flags'] |= EF['USES_SHARED']
        if '.s2en' in op or '.bindless' in op:
            f['flags'] |= EF['USES_INDIRECT_TEX']
        if op.startswith(('ldib', 'stib', 'atomic')):
            f['flags'] |= EF['USES_IMAGE']
    return f


ASM_MOVI = re.compile(r'^\s*(?:\([^)]*\)\s*)*mov\.[us]\d+[us]\d+\s+(h?r\d+\.[xyzw]),\s*(-?\d+|0x[0-9a-f]+)\s*$')
ASM_DST = re.compile(r'^\s*(?:\([^)]*\)\s*)*[a-z][\w.]*\s+(?:\([^)]*\)\s*)*(h?r\d+\.[xyzw])')


def fb_reads(asm, slots):
    """Can the code sample a [[color(n)]] slot (SLOTS: hw texture slots 30 - n)? True for a
    plain t#<slot>, and for a sam.s2en / .bindless whose index register is not a known
    immediate or is one of SLOTS (air2ir3 reads [[color(0)]] as `mov.u16u16 hr0.x, 30` +
    `isam.s2en ... hr0.x`). False sets FB_UNREAD: the specialised CoreAnimation shaders
    declare [[color(0)]] and many never read it, and the driver drains the GPU before every
    draw whose FS reads it (oa5_fs_reads_fb). Straight-line tracking of mov immediates;
    any branch makes an unknown index (True)."""
    known = {}
    for ln in asm.splitlines():
        if not ln.strip() or ln.startswith(';'):
            continue
        if any(int(m[1]) in slots for m in ASM_TEX.finditer(ln)):
            return True
        if ASM_BRANCH.match(ln):
            known = {}
            continue
        body = re.sub(r'^\s*(?:\([^)]*\)\s*)*', '', ln)
        op = body.split(None, 1)[0] if body else ''
        if '.s2en' in op or '.bindless' in op:
            v = known.get(body.rstrip().split(',')[-1].strip())
            if v is None or (v & 0xff) in slots:
                return True
        m = ASM_MOVI.match(ln)
        if m:
            known[m[1]] = int(m[2], 0)
            continue
        m = ASM_DST.match(ln)
        if m:
            known.pop(m[1], None)
    return False


def fb_fetch_slots(j):
    """the hw texture slots a work file's [[color(n)]] arguments are read through (air2ir3 JSON
    J); empty when the FS has none (no FB_FETCH). shstats.py --fb uses it too."""
    hw = j['hw']
    if hw.get('fb_fetch_tex', -1) < 0:
        return set()
    return {hw['fb_fetch_tex']} | {x['fb_fetch_texture'] for x in j['bindings']
                                   if x.get('kind') == 'air.render_target' and 'arg' in x
                                   and 'fb_fetch_texture' in x}


def fb_reads_self_test():
    """tools/oceanmetal/check.sh: the air2ir3 forms of boot 115's shaders"""
    image_layer = 'bary.f r0.x, 0, r0.x\nsam (f16)(xyzw)hr0.x, r0.x, s#0, t#3\nend\n'
    fetch = ('mov.u16u16 hr0.x, 30\nbary.f r0.z, 0, r0.x\n'
             'isam.s2en.uniform.1d (f32)(xyzw)r1.z, r1.x, hr0.x\nend\n')
    other = 'mov.u16u16 hr0.x, 2\nisam.s2en.uniform.1d (f32)(xyzw)r1.z, r1.x, hr0.x\nend\n'
    clobbered = 'mov.u16u16 hr0.x, 2\nadd.u hr0.x, hr0.x, hr1.x\nisam.s2en.uniform.1d (f32)(xyzw)r1.z, r1.x, hr0.x\n'
    cases = [(image_layer, False), (fetch, True), (other, False), (clobbered, True),
             ('sam (f32)(xyzw)r0.x, r0.x, s#0, t#30\n', True)]
    bad = [i for i, (a, want) in enumerate(cases) if fb_reads(a, {30}) != want]
    print(f"mkcache.py fb_reads: {len(cases) - len(bad)} of {len(cases)} forms as expected"
          f"{'' if not bad else ': WRONG ' + str(bad)}")
    return not bad


def binding_record(x, strings):
    """one Metal-side argument/output of the reflection JSON -> BIND_FMT tuple"""
    flags = 0
    kind = x.get('kind', '')
    is_out = 'out' in x
    if is_out:
        flags |= BF_OUTPUT
        k = {'air.position': 'out_position', 'air.point_size': 'out_point_size',
             'air.vertex_output': 'out_varying', 'air.render_target': 'out_render_target',
             'air.depth': 'out_depth'}.get(kind, 'other')
        if x.get('predicated') is False:
            flags |= BF_PREDICATED_OFF
        argno = x['out']
    else:
        argno = x['arg']
        if kind == 'air.buffer':
            k = 'buffer_constant' if x.get('maps_to') == 'ubo' else 'buffer_device'
            if x.get('as') == 3:
                k = 'threadgroup'
        elif kind == 'air.texture':
            k = 'image' if 'image' in x else 'texture'
        elif kind == 'air.render_target':
            k = 'render_target_in'
        else:
            k = {'air.sampler': 'sampler', 'air.vertex_input': 'vertex_input', 'air.fragment_input': 'fragment_input',
                 'air.position': 'position_in', 'air.front_facing': 'front_facing', 'air.point_coord': 'point_coord',
                 'air.vertex_id': 'vertex_id', 'air.instance_id': 'instance_id', 'air.imageblock': 'imageblock'
                 }.get(kind, 'compute_builtin' if kind.startswith(('air.thread', 'air.simd', 'air.threadgroup'))
                       else 'other')
    if x.get('unused'):
        flags |= BF_UNUSED
    if x.get('access') == 'read_write':
        flags |= BF_READ_WRITE
    index = -1
    for key in ('index', 'image', 'attribute', 'rt', 'fb_fetch_texture'):
        if key in x:
            index = x[key]
            break
    if kind == 'air.render_target' and not is_out:
        index = 30 - x['fb_fetch_texture'] if 'fb_fetch_texture' in x else -1
    slot = x.get('slot', '')
    vslot = int(slot[3:]) if slot.startswith('VAR') else 0xff
    rog = x.get('raster_order_group', 0xff)
    size = x.get('buffer_size', x.get('type_size', 0))
    hw_kind = 0
    if k == 'out_render_target' or k == 'render_target_in':
        hw_kind = 0
    return (BK[k], flags, argno, index, vslot, INTERP.get(x.get('interp', 'perspective'), 0),
            SAMPLING.get(x.get('sampling', 'center'), 0), rog, hw_kind, 0, strings(x.get('name', '')),
            strings(x.get('type', '')), strings(x.get('varying', '')), size, 0)


# A506 occupancy (Mesa freedreno_devices.py / ir3.c): 32-fibre waves (TWO_QUADS), 64 with
# double thread size (FOUR_QUADS); register file 64 vec4 per wave slot unit, at most 16 waves,
# branch stack 256 entries shared by the waves.
A506_THREADSIZE, A506_REG_VEC4, A506_MAX_WAVES, A506_BRANCHSTACK = 32, 64, 16, 256


def a506_fibres(regs, bs_hw, double):
    """fibres in flight on the A506 SP for a shader of REGS vec4 (full + half / 2)"""
    waves = A506_MAX_WAVES
    if bs_hw:
        waves = min(waves, A506_BRANCHSTACK // bs_hw)
    if regs:
        waves = min(waves, A506_REG_VEC4 // (regs * (2 if double else 1)))
    return waves * A506_THREADSIZE * (2 if double else 1)


def a506_double_threadsize(j):
    """The FS thread size the cache records (docs/metal-shader-perf.md §4). ir3 decides with
    its a6xx-tuned heuristic (ir3_should_double_threadsize: any FS that fits twice in the
    register file when it is mostly fp16, else up to 8 vec4). The code does not depend on it:
    it only sets HLSQ/SP_FS THREADSIZE. A FOUR_QUADS wave holds twice the fibres and twice the
    registers, so for 7, 9, 11-12, 14-15 and 17-21 vec4 it leaves fewer fibres in flight than
    TWO_QUADS (rounding of 64 / regs). Those go back to TWO_QUADS; everything else keeps ir3's
    choice (FOUR_QUADS doubles the fibres for <= 3 vec4, the hot CA shaders). Vertex and compute
    entries keep ir3's value (VS has no double mode on a5xx; for CS it is the SIMD-group width)."""
    hw = j['hw']
    dbl = bool(hw['double_threadsize'])
    if not dbl or j['stage'] != 'MESA_SHADER_FRAGMENT':
        return dbl
    regs = j['max_reg'] + 1 + (hw['max_half_reg'] + 2) // 2   # ir3_collect_info regs_count
    bs_hw = (min(hw['branchstack'], 64) + 1) & ~1
    return a506_fibres(regs, bs_hw, True) >= a506_fibres(regs, bs_hw, False)


def build_entry(r, strings, data):
    j, hw = r['json'], r['json']['hw']
    b = j['bindings']
    flags = 0
    if a506_double_threadsize(j):
        flags |= EF['DOUBLE_THREADSIZE']
    for name in ('need_pixlod', 'need_full_quad', 'has_kill', 'no_earlyz', 'has_ssbo',
                 'frag_face', 'mergedregs', 'need_driver_params'):
        if hw[name]:
            flags |= EF[name.upper()]
    facts = asm_facts(r['asm'])
    flags |= facts['flags']
    if hw['pvtmem_size']:
        flags |= EF['USES_PRIVATE_MEM']
    if hw['shared_size']:
        flags |= EF['USES_SHARED']
    if hw['fb_fetch_tex'] >= 0:
        flags |= EF['FB_FETCH']
        if not fb_reads(r['asm'], fb_fetch_slots(j)):
            flags |= EF['FB_UNREAD']
    if any(x.get('imageblock_fallback') for x in b):
        flags |= EF['TILE_FALLBACK']
    hwin = [x for x in b if 'hw_input' in x]
    hwout = [x for x in b if 'hw_output' in x]
    binds = [x for x in b if 'arg' in x or 'out' in x]
    if any(x['slot'] == 12 for x in hwout) and j['stage'] == 'MESA_SHADER_VERTEX':   # VARYING_SLOT_PSIZ
        flags |= EF['WRITES_PSIZE']
    if any(x['slot'] == 0 for x in hwout) and j['stage'] == 'MESA_SHADER_FRAGMENT':
        flags |= EF['WRITES_DEPTH']         # FRAG_RESULT_DEPTH = 0
    if any('raster_order_group' in x for x in binds):
        flags |= EF['USES_RASTER_ORDER']
    # a constexpr sampler must not share a slot with a [[sampler(n)]] argument (the emitter would have to
    # drop one of the two; air2ir3 before 2026-12-28 missed function-constant arguments: boot 150)
    arg_smp = {x['index'] for x in binds if x.get('kind') == 'air.sampler' and 'index' in x}
    clash = sorted(arg_smp & {x['constexpr_sampler'] for x in b if 'constexpr_sampler' in x})
    if clash:
        sys.exit('%s: constexpr sampler(s) in the slot(s) %s of [[sampler(n)]] arguments (old air2ir3? '
                 'tools/metalsh/build.sh)' % (r['out'], clash))
    image_mask = ssbo_mask = 0
    for x in binds:
        if 'image' in x:
            image_mask |= 1 << x['image']
        if x.get('maps_to') == 'ssbo' and not x.get('unused'):
            ssbo_mask |= 1 << x['index']
    arrays = {
        A_FC: [(fid, r['fc_types'].get(fid, 29), 1, val & 0xffffffff) for fid, val in r['fcs']],
        A_HWIN: [(x['slot'], x['regid'], x['compmask'], x['inloc'],
                  (HWIN_SYSVAL if x['sysval'] else 0) | (HWIN_BARY if x.get('bary') else 0) |
                  (HWIN_FLAT if x.get('flat') else 0) | (HWIN_RASTERFLAT if x.get('rasterflat') else 0) |
                  (HWIN_HALF if x.get('half') else 0), 0, 0, 0) for x in hwin],
        A_HWOUT: [(x['slot'], x['regid'], 1 if x.get('half') else 0, 0) for x in hwout],
        A_BIND: [binding_record(x, strings) for x in binds],
        A_UBO: [(x['block'], 0, x['start'], x['end'], x['const_offset']) for x in b if 'ubo_push' in x],
        A_CALLOC: [(x['const_alloc'], 0, x['offset_vec4'], x['size_vec4'], 0) for x in b if 'const_alloc' in x],
        A_CSAMP: [csamp_record(x['constexpr_sampler'], int(x['packed_state'], 16)) for x in b
                  if 'constexpr_sampler' in x],
    }
    arr_desc = []
    for i in range(NARRAYS):
        items = arrays.get(i, [])
        if not items:
            arr_desc += [0, 0, 0]
            continue
        fmt = SUB[i]
        data.align(8)
        off = len(data.buf)
        for it in items:
            data.buf += struct.pack(fmt, *it)
        arr_desc += [off, len(items), struct.calcsize(fmt)]
    imm = [x for x in b if 'immediates_at_vec4' in x]
    imm_base, imm_vals = (imm[0]['immediates_at_vec4'], [int(v, 16) for v in imm[0]['values']]) if imm else (0, [])
    imm_off = 0
    if imm_vals:
        data.align(8)
        imm_off = len(data.buf)
        data.buf += struct.pack(f'<{len(imm_vals)}I', *imm_vals)
    data.align(64)
    code_off = len(data.buf)
    data.buf += r['bin']
    if len(r['bin']) != 4 * j['dwords']:
        raise SystemExit(f'{r["name"]}: .bin size does not match the reflection')
    bs = hw['branchstack']
    bs_hw = (min(bs, 64) + 1) & ~1               # ir3_shader_branchstack_hw (gen >= 5)
    instrlen = hw['instrlen']        # ir3: DIV_ROUND_UP(instrs, 16); the code may carry >= 4 nops past it
    if instrlen * 32 > j['dwords']:
        raise SystemExit(f'{r["name"]}: instrlen {instrlen} beyond the code ({j["dwords"]} dwords)')
    return struct.pack(
        ENTRY_FMT, r['hash'], fc_digest(r['fcs']), strings(r['name']), r['lib'], r['fidx'], flags,
        STAGES[j['stage']], FUNC_TYPE[r['type']], hw['fb_fetch_tex'] & 0xff, bs_hw,
        j['max_reg'], hw['max_half_reg'], j['constlen'], instrlen, hw['total_in'],
        code_off, j['dwords'], hw['instrs'], hw['constant_data_size'],
        hw['pvtmem_size'], hw['shared_size'],
        max(hw['num_samp'], 0) & 0xff, hw['fragcoord_compmask'], hw['num_ubos'], hw['num_driver_params'],
        facts['tex'] & 0xffffffff, facts['samp'] & 0xffffffff, image_mask, ssbo_mask, facts['ldc'], 0,
        imm_base, len(imm_vals), imm_off, *arr_desc)


class Blob:
    def __init__(self):
        self.buf = bytearray()

    def align(self, n):
        self.buf += bytes(-len(self.buf) % n)


def fc_types_of(bc_path):
    """function-constant id -> MTLDataType, from the disassembled module if llvm-dis exists
    (for functions without a CNST table)"""
    try:
        p = subprocess.run(['llvm-dis', '-o', '-', bc_path], capture_output=True, text=True, timeout=60)
    except (OSError, subprocess.TimeoutExpired):
        return {}
    out = {}
    for m in re.finditer(r'MTL_FC_INIT_(\d+)_\w*",?\s*!"(\w+)"', p.stdout):
        out[int(m[1])] = FC_TYPES.get(m[2], 29)
    for m in re.finditer(r'!\{ptr addrspace\(2\) @\S+MTL_FC_INIT_\w+, !"(\w+)", !"[^"]*", i32 (\d+)', p.stdout):
        out[int(m[2])] = FC_TYPES.get(m[1], 29)
    return out


def parse_variant_line(ln, where):
    """'<function> KEY=VALUE...' -> (function, [(key, value)]), key an int index or a name"""
    ln = ln.split('#')[0].split()
    if not ln:
        return None
    kvs = []
    for kv in ln[1:]:
        k, eq, v = kv.partition('=')
        if not eq:
            sys.exit(f'{where}: {kv}: expected KEY=VALUE')
        k = k.split(':')[0]
        kvs.append((int(k, 0) if k[0].isdigit() else k, int(v, 0) & 0xffffffff))
    return ln[0], kvs


def resolve_variant(f, kvs):
    """[(key, value)] -> sorted [(id, value)] for function F (metallib.py record), or None when
    F does not declare every constant (index or name) of the variant"""
    by_name = {n: i for n, t, i, fl in f.get('constants', [])}
    ids = set(by_name.values())
    if not ids:
        return None
    out = {}
    for k, v in kvs:
        fid = by_name.get(k) if isinstance(k, str) else k
        if fid not in ids:
            return None
        out[fid] = v
    return sorted(out.items())


CA_UBER = ('fixed_frag_lph_cph', 'fixed_frag_lph_cpf', 'fixed_vert_lph_gen', 'fixed_vert_lph_spc')


def main(argv):
    global TILE_FALLBACK, AIR2IR3, WORK, AIR2IR3_FLAGS
    speculate, extra_flags = 'all', []
    out = os.path.join(REPO, 'build/metalsh/ocean-shaders.cache')
    jobs_n = os.cpu_count() or 4
    variants = []
    file_ca = []     # --variants lines of CA's uber shaders with CA's types (miss logs): also into .ca-variants
    ca_set, desc_path = 'all', None
    libs = []
    i = 1
    while i < len(argv):
        a = argv[i]
        if a == '-o':
            out, i = argv[i + 1], i + 2
        elif a == '-j':
            jobs_n, i = int(argv[i + 1]), i + 2
        elif a == '--tile-fallback':
            TILE_FALLBACK, i = True, i + 1
        elif a == '--variants':
            for n, ln in enumerate(open(argv[i + 1])):
                v = parse_variant_line(ln, f'{argv[i + 1]}:{n + 1}')
                if v:
                    variants.append(v)
                    if v[0] in CA_UBER and all(':' in t for t in ln.split('#')[0].split()[1:]):
                        file_ca.append((v, ln.split('#')[0].strip(), ln.partition('#')[2].strip()))
            i += 2
        elif a == '--ca-set':
            ca_set, i = argv[i + 1], i + 2
        elif a == '--desc':
            desc_path, i = argv[i + 1], i + 2
        elif a == '--ubo-speculate':
            speculate, i = argv[i + 1], i + 2
            if speculate not in UBO_SPECULATE:
                sys.exit(f'--ubo-speculate {speculate}: all, used or none')
        elif a == '--air2ir3-flag':
            extra_flags.append(argv[i + 1])
            i += 2
        elif a == '--air2ir3':
            AIR2IR3, i = os.path.abspath(argv[i + 1]), i + 2
        elif a == '--work':
            WORK, i = os.path.abspath(argv[i + 1]), i + 2
        elif a in ('-h', '--help'):
            print(__doc__)
            return 0
        else:
            libs.append(a)
            i += 1
    if not libs:
        libs = [os.path.join(REPO, 'build/metalre-sh/QuartzCore-default.metallib'),
                os.path.join(REPO, 'build/metalre-sh/pl/libs')]
    paths = []
    for p in libs:
        if os.path.isdir(p):
            paths += sorted(os.path.join(p, f) for f in os.listdir(p) if f.endswith('.metallib'))
        else:
            paths.append(p)
    if not os.access(AIR2IR3, os.X_OK):
        sys.exit(f'{AIR2IR3} missing: run tools/metalsh/build.sh')
    AIR2IR3_FLAGS = UBO_SPECULATE[speculate] + extra_flags
    print(f'air2ir3 {" ".join(AIR2IR3_FLAGS) or "(no options)"} (--ubo-speculate {speculate})', file=sys.stderr)
    ca = []
    if ca_set != 'none':
        import cavariants
        desc_path = desc_path or cavariants.find_desc()
        if desc_path:
            ca = cavariants.variants(cavariants.Desc(desc_path), ca_set)
            variants += [(fn, [(n, v) for n, (t, v) in sorted(d_.items())]) for label, fn, d_ in ca]
            print(f'{len(ca)} CoreAnimation variants ({ca_set}) from {os.path.relpath(desc_path, REPO)}',
                  file=sys.stderr)
        else:
            print('pipelines.desc not found: no CoreAnimation variants (--desc)', file=sys.stderr)

    strings = Strings()
    lib_recs, work = [], []
    for li, path in enumerate(paths):
        blob, h = metallib.parse(path)
        rel = os.path.relpath(path, REPO)
        libname = os.path.splitext(os.path.basename(path))[0]
        if os.path.basename(os.path.dirname(path)) == 'libs':
            libname = 'pipelinelib/' + libname
        uuid = next((bytes.fromhex(v) for t, v in h['header_ext'] if t == 'UUID'), bytes(16))
        lib_recs.append((strings(libname), strings(rel), len(h['functions']), uuid, 0))
        wdir = os.path.join(WORK, re.sub(r'[^A-Za-z0-9_.-]', '_', libname))
        os.makedirs(wdir, exist_ok=True)
        for fi, f in enumerate(h['functions']):
            if f.get('TYPE') not in FUNC_TYPE:
                continue
            o, n = f['bitcode_file_offset'], f['bitcode_size']
            wrapped = blob[o:o + n]
            fh = bytes.fromhex(f['HASH'])
            if hashlib.sha256(wrapped).digest() != fh:
                sys.exit(f'{path}: {f["NAME"]}: HASH tag is not SHA-256 of the bitcode')
            bc, _ = metallib.raw_bitcode(wrapped)
            safe = re.sub(r'[^A-Za-z0-9_.-]', '_', f['NAME'])
            bcp = os.path.join(wdir, safe + '.bc')
            if not os.path.exists(bcp) or open(bcp, 'rb').read() != bc:
                open(bcp, 'wb').write(bc)
            vlist = [[]]
            for name, kvs in variants:
                if name == f['NAME']:
                    fcs = resolve_variant(f, kvs)
                    if fcs is not None and fcs not in vlist:
                        vlist.append(fcs)
            ctypes = {i: t for n, t, i, fl in f.get('constants', [])}
            for vi, fcs in enumerate(vlist):
                tag = safe if not fcs else f'{safe}.fc{fc_digest(fcs):016x}'
                work.append(dict(lib=li, libname=libname, fidx=fi, name=f['NAME'], type=f['TYPE'], hash=fh,
                                 bc=bcp, out=os.path.join(wdir, tag), fcs=fcs, ctypes=ctypes,
                                 cnst={n: i for n, t, i, fl in f.get('constants', [])}))
    print(f'{len(paths)} libraries, {len(work)} compile jobs, {jobs_n} in parallel', file=sys.stderr)
    with cf.ThreadPoolExecutor(jobs_n) as ex:
        res = list(ex.map(compile_one, [(w['bc'], w['out'], w['fcs']) for w in work]))

    ok, failed = [], []
    for w, (_, good, err) in zip(work, res):
        if not good:
            failed.append((w, err))
            continue
        w['json'] = json.load(open(w['out'] + '.json'))
        w['bin'] = open(w['out'] + '.bin', 'rb').read()
        w['asm'] = open(w['out'] + '.asm').read()
        w['fc_types'] = (w['ctypes'] or fc_types_of(w['bc'])) if w['fcs'] else {}
        ok.append(w)
    # duplicate keys (same bitcode in two libraries): keep the first, the code is identical
    seen, uniq, dups = {}, [], 0
    for w in ok:
        key = (w['hash'], fc_digest(w['fcs']))
        if key in seen:
            if seen[key]['bin'] != w['bin']:
                sys.exit(f'{w["name"]}: same key, different code')
            dups += 1
            continue
        seen[key] = w
        uniq.append(w)
    uniq.sort(key=lambda w: (w['hash'], fc_digest(w['fcs'])))
    index_of = {(w['hash'], fc_digest(w['fcs'])): i for i, w in enumerate(uniq)}
    aliases = sorted((w['lib'], w['fidx'], fc_digest(w['fcs']) & 0xffffffff,
                      index_of[(w['hash'], fc_digest(w['fcs']))]) for w in ok)
    aliases_b = b''.join(struct.pack(ALIAS_FMT, *a) for a in aliases)
    data = Blob()
    entries = b''.join(build_entry(w, strings, data) for w in uniq)
    strings_b = bytes(strings.buf) + bytes(-len(strings.buf) % 8)
    libs_b = b''.join(struct.pack(LIB_FMT, *r) for r in lib_recs)
    off = HEADER_PAD
    libs_off = off
    off += len(libs_b)
    aliases_off = off
    off += len(aliases_b)
    off += -off % 8
    entries_off = off
    off += len(entries)
    strings_off = off
    off += len(strings_b)
    off += -off % 64
    data_off = off
    file_size = data_off + len(data.buf)
    tool = hashlib.sha256(open(AIR2IR3, 'rb').read() +
                          ''.join('\0' + f for f in AIR2IR3_FLAGS).encode()).digest()[:16]
    hdr = struct.pack(HEADER_FMT, MAGIC, VERSION, HEADER_PAD, 506, 0x05000600, len(uniq), ENTRY_SIZE, entries_off,
                      len(lib_recs), LIB_SIZE, libs_off, len(aliases), ALIAS_SIZE, aliases_off,
                      strings_off, len(strings_b), data_off, len(data.buf), file_size, 0, tool)
    img = bytearray(hdr + bytes(HEADER_PAD - len(hdr)))
    img += libs_b + aliases_b
    img += bytes(entries_off - len(img))
    img += entries + strings_b
    img += bytes(data_off - len(img))
    img += data.buf
    assert len(img) == file_size
    os.makedirs(os.path.dirname(os.path.abspath(out)), exist_ok=True)
    open(out, 'wb').write(img)

    code = sum(len(w['bin']) for w in uniq)
    with open(out + '.txt', 'w') as rep:
        rep.write(f'{out}: {len(uniq)} entries ({dups} duplicate keys dropped), {file_size} bytes, '
                  f'code {code} bytes, {len(failed)} failed; air2ir3 {" ".join(AIR2IR3_FLAGS) or "(no options)"}\n')
        for w, err in failed:
            rep.write(f'FAIL {w["libname"]}:{w["name"]} {" ".join(f"{a}={b}" for a, b in w["fcs"])}: {err}\n')
        for w in uniq:
            j = w['json']
            rep.write(f'{w["hash"].hex()} {fc_digest(w["fcs"]):016x} {w["libname"]}:{w["name"]} '
                      f'{j["stage"][12:].lower()} dwords={j["dwords"]} constlen={j["constlen"]}'
                      + (f' threads={"FOUR" if a506_double_threadsize(j) else "TWO"}_QUADS'
                         if j['stage'] == 'MESA_SHADER_FRAGMENT' else '') + '\n')
    # the CoreAnimation sets that made it into the cache, by name and CA's types, for
    # tools/oceanmetal/fc-host.c (library.c's digest of them must find these entries)
    have = {(w['name'], fc_digest(w['fcs'])) for w in ok}
    cnst = {w['name']: w['cnst'] for w in ok if w['cnst']}
    ca_ok, ca_keys = 0, set()
    with open(out + '.ca-variants', 'w') as cv:
        cv.write(f'# CoreAnimation function-constant sets ({ca_set}) compiled into {os.path.basename(out)}\n')
        for label, fn, d_ in ca:
            ids = cnst.get(fn, {})
            fcs = sorted((ids[n], v) for n, (t, v) in d_.items() if n in ids)
            if len(fcs) == len(d_) and (fn, fc_digest(fcs)) in have:
                cv.write(cavariants.format_line(label, fn, d_))
                ca_ok += 1
                ca_keys.add((fn, fc_digest(fcs)))
        # --variants sets of the uber shaders (e.g. tools/ocean-variants-update.py's accumulated misses),
        # once each, so that fc-host checks library.c's digest of them too
        file_ok = 0
        for (fn, kvs), body, comment in file_ca:
            ids = cnst.get(fn, {})
            fcs = sorted((ids[k], v) for k, v in kvs if k in ids)
            key = (fn, fc_digest(fcs))
            if len(fcs) == len(kvs) and key in have and key not in ca_keys:
                cv.write(f'{body}  # variants file{": " + comment if comment else ""}\n')
                ca_keys.add(key)
                file_ok += 1
    print(f'{out}: {len(uniq)} entries, {file_size} bytes (code {code}), {len(failed)} failed, '
          f'{dups} duplicates; {ca_ok} of {len(ca)} CoreAnimation variants, {file_ok} more from --variants files',
          file=sys.stderr)
    for w, err in failed:
        print(f'  FAIL {w["libname"]}:{w["name"]}: {err}', file=sys.stderr)
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
