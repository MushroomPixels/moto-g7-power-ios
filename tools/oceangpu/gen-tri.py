#!/usr/bin/env python3
"""Generate the A506 command stream for the first triangle (GPU milestone M5).

    python3 -I tools/oceangpu/gen-tri.py MESA_DIR VS.bin FS.bin OUT.h

VS.bin / FS.bin come from tools/oceangpu/shaders/tri-*.asm through ir3asm;
the first 16 instructions (one instrlen unit) of each are embedded.

Every register write names its register AND gives the offset expected for
it; both are checked against Mesa's src/freedreno/registers/adreno/a5xx.xml
(MIT), so a typo in either fails the build. The sequence follows Mesa's
freedreno a5xx driver (MIT): fd5_emit_restore, fd5_emit_sysmem_prep,
fd5_emit_state / fd5_program_emit for a program with no varyings, the draw,
fd5_emit_sysmem_fini. Values are for: sysmem (bypass) rendering into one
W x H RGBA8 linear target, no depth/stencil/blend, the vertex shader making
its positions from the vertex id (VFD_CONTROL_1 REGID4VTX = r1.x, no vertex
buffers), the fragment shader writing a constant color from r0.

The output header holds two streams (ot_: the 256 x 256 RGBA check buffer;
op_: 720 x 720 BGRA rows of the panel) with address placeholders
(OT_A(n, hi, off)) the kernel patches in, and CP_SCRATCH_REG6 progress
markers 1..7.
"""
import struct
import sys
import xml.etree.ElementTree as ET

# two targets: the 256 x 256 RGBA check buffer, and the panel (720 wide BGRA,
# 720 rows from row 384; swap WXYZ = 1 is Mesa's B8G8R8A8_UNORM)
TARGETS = {'ot': (256, 256, 256 * 4, 0), 'op': (720, 720, 720 * 4, 1)}
W = H = PITCH = BR = SWAP = None


def target(name):
    global W, H, PITCH, BR, SWAP
    W, H, PITCH, SWAP = TARGETS[name]
    BR = (W - 1) | (H - 1) << 16

NS = '{http://nouveau.freedesktop.org/}'
ADDR = {'RT': 0, 'VS': 1, 'FS': 2, 'SCRATCH': 3}       # buffers the kernel fills in


def registers(mesa):
    root = ET.parse(f'{mesa}/src/freedreno/registers/adreno/a5xx.xml').getroot()
    regs = {}
    for d in root.iter(NS + 'domain'):
        if d.get('name') != 'A5XX':
            continue

        def walk(node, prefix, base, stride, length):
            for c in node:
                t = c.tag.replace(NS, '')
                if t in ('reg32', 'reg64'):
                    off = base + int(c.get('offset'), 0)
                    if stride is None:
                        regs[prefix + c.get('name')] = off
                    else:
                        for i in range(int(length)):
                            regs[f'{prefix}[{i}].{c.get("name")}'] = off + i * stride
                elif t == 'array':
                    walk(c, c.get('name'), base + int(c.get('offset'), 0), int(c.get('stride'), 0),
                         c.get('length'))
        walk(d, '', 0, None, None)
    return regs


def f32(x):
    return struct.unpack('<I', struct.pack('<f', x))[0]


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


class Stream:
    def __init__(self, regs):
        self.regs = regs
        self.dw = []            # ints, or ('A', buffer, hi) placeholders

    def r(self, name, off, *vals):
        got = self.regs.get(name)
        if got is None:
            sys.exit(f'register {name} not in a5xx.xml')
        if got != off:
            sys.exit(f'register {name}: a5xx.xml says {got:#x}, stream says {off:#x}')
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


def A(buf, hi=False, off=0):
    return ('A', ADDR[buf], hi, off)


def build(regs):
    s = Stream(regs)
    s.mark(1)
    # --- A. fd5_emit_restore
    s.p7(CP_SET_RENDER_MODE, 1, 0, 0, 0, 0)                    # BYPASS
    s.r('UCHE_CACHE_INVALIDATE_MIN', 0xe91, 0, 0, 0, 0, 0x12)  # MIN lo/hi, MAX lo/hi, INVALIDATE
    s.wfi()
    s.r('HLSQ_UPDATE_CNTL', 0xe78a, 0x000fffff)
    s.r('PC_RESTART_INDEX', 0xe38c, 0xffffffff)
    s.r('PC_RASTER_CNTL', 0xe388, 0x12)
    s.r('GRAS_SU_POINT_MINMAX', 0xe091, 0xffc00010, 0x8)       # + GRAS_SU_POINT_SIZE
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
    s.p7(CP_SET_DRAW_STATE, 0x00040000, 0, 0)                  # disable all groups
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

    # --- B. fd5_emit_sysmem_prep
    s.lrz_flush()
    s.p7(CP_SKIP_IB2_ENABLE_GLOBAL, 0)
    s.p7(CP_EVENT_WRITE, PC_CCU_INVALIDATE_COLOR)
    s.r('PC_POWER_CNTL', 0xe3b0, 0)
    s.r('VFD_POWER_CNTL', 0xe4f0, 0)
    s.wfi()
    s.r('RB_CCU_CNTL', 0xcc7, 0x04000000)
    s.r('RB_CNTL', 0xe140, 0x00020000)                          # BYPASS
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
        if i == 0:      # RGBA8 linear, swap WZYX; pitches in 64-byte units
            if PITCH % 64:
                sys.exit('pitch must be a multiple of 64 bytes')
            s.r('RB_MRT[0].BUF_INFO', 0xe152, 0x30 | SWAP << 13, PITCH >> 6, (PITCH * H) >> 6, A('RT'),
                A('RT', True))
            s.r('SP_FS_MRT[0].REG', 0xe5d3, 0x30)
        else:
            s.r(f'RB_MRT[{i}].BUF_INFO', 0xe152 + 7 * i, 0, 0, 0, 0, 0)
            s.r(f'SP_FS_MRT[{i}].REG', 0xe5d3 + i, 0)
        s.r(f'RB_MRT_FLAG_BUFFER[{i}].ADDR', 0xe243 + 4 * i, 0, 0, 0, 0)
    s.r('TPL1_TP_RAS_MSAA_CNTL', 0xe704, 0, 0x4)
    s.r('RB_RAS_MSAA_CNTL', 0xe142, 0, 0x4)
    s.r('GRAS_SC_RAS_MSAA_CNTL', 0xe0a2, 0, 0x4)
    s.mark(3)

    # --- C. fd5_emit_state
    s.r('RB_RENDER_COMPONENTS', 0xe147, 0xf)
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

    # program (fd5_program_emit): VS and FS one 16-instruction unit each, no consts, no varyings
    s.r('HLSQ_VS_CONFIG', 0xe78b, 0x1, 0x3f01, 0x3f00, 0x3f00, 0x3f00)    # VS FS HS DS GS
    s.r('HLSQ_CS_CONFIG', 0xe790, 0)
    s.r('HLSQ_VS_CNTL', 0xe791, 0x2, 0x2, 0, 0, 0)
    s.r('SP_VS_CONFIG', 0xe584, 0x1, 0x3f01, 0x3f00, 0x3f00, 0x3f00)
    s.r('SP_CS_CONFIG', 0xe589, 0)
    s.r('HLSQ_VS_CONSTLEN', 0xe7c3, 0, 1)
    s.r('HLSQ_FS_CONSTLEN', 0xe7d7, 0, 1)
    for name, off in (('HS', 0xe7c8), ('DS', 0xe7cd), ('GS', 0xe7d2), ('CS', 0xe7dc)):
        s.r(f'HLSQ_{name}_CONSTLEN', off, 0, 0)
    s.r('SP_VS_CTRL_REG0', 0xe590, 0x00000806)                  # FULLREGFOOTPRINT 2 (r0, r1), BUFFER
    s.r('VPC_VAR[0].DISABLE', 0xe294, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff)
    s.r('SP_VS_OUT[0].REG', 0xe593, 0x00000f00)                 # position = r0.xyzw
    s.r('SP_VS_VPC_DST[0].REG', 0xe5a3, 0)
    s.r('SP_VS_OBJ_START', 0xe5ac, A('VS'), A('VS', True), 0, 0, 0, 0)
    s.p7(CP_LOAD_STATE4, 0x00620000, A('VS'), A('VS', True))    # SB4_VS_SHADER, indirect, 1 unit
    s.r('PC_PRIM_VTX_CNTL', 0xe385, 0)
    s.r('SP_PRIMITIVE_CNTL', 0xe592, 1)
    s.r('VPC_CNTL_0', 0xe280, 0x00010004)
    s.r('SP_FS_OBJ_START', 0xe5c3, A('FS'), A('FS', True), 0, 0, 0, 0)
    s.r('HLSQ_CONTROL_0_REG', 0xe784, 0x880, 0x3f, 0xfcfcfcfc, 0xfcfcfcfc, 0xfcfcfcfc)
    s.r('SP_FS_CTRL_REG0', 0xe5c0, 0x00040406)                  # FULLREGFOOTPRINT 1, two quads
    s.r('HLSQ_UPDATE_CNTL', 0xe78a, 0x020fffff)
    s.r('VPC_GS_SIV_CNTL', 0xe298, 0x0000ffff)
    s.r('SP_SP_CNTL', 0xe580, 0x10)
    s.r('GRAS_CNTL', 0xe005, 0)
    s.r('RB_RENDER_CONTROL0', 0xe144, 0, 0)
    s.r('SP_FS_OUTPUT[0].REG', 0xe5cb, 0x00, *([0xfc] * 7))    # color = r0
    s.r('VPC_PACK', 0xe29d, 0x0000ff00)
    s.r('VPC_VARYING_INTERP[0].MODE', 0xe282, *([0] * 8))
    s.r('VPC_VARYING_PS_REPL[0].MODE', 0xe28a, *([0] * 8))
    s.r('GRAS_VS_CL_CNTL', 0xe001, 0)
    s.r('VPC_CLIP_CNTL', 0xe29a, 0x00ffff00)
    s.r('PC_CLIP_CNTL', 0xe389, 0)
    s.p7(CP_LOAD_STATE4, 0x00720000, A('FS'), A('FS', True))    # SB4_FS_SHADER
    s.r('VFD_CONTROL_1', 0xe401, 0x00fcfc04, 0x0000fcfc, 0x0000fcfc, 0x000000fc, 0)  # vertex id -> r1.x
    s.mark(4)

    # rasterizer, outputs, blend, vertex fetch, render control
    s.r('GRAS_SU_CNTL', 0xe090, 0x10)                           # line half width 0.5, no culling
    s.r('GRAS_SU_POINT_MINMAX', 0xe091, 0xffc00010, 0x8)
    s.r('GRAS_SU_POLY_OFFSET_SCALE', 0xe095, 0, 0, 0)
    s.r('PC_RASTER_CNTL', 0xe388, 0x12)
    s.r('PC_PRIMITIVE_CNTL', 0xe384, 0x404)                     # stride 4 = VPC_CNTL_0, provoking last
    s.r('GRAS_CL_CNTL', 0xe000, 0)
    s.r('GRAS_CL_GUARDBAND_CLIP_ADJ', 0xe006, 0)
    s.r('RB_FS_OUTPUT_CNTL', 0xe146, 1)
    s.r('SP_FS_OUTPUT_CNTL', 0xe5ca, 0x001f9f81)
    for i in range(8):
        s.r(f'RB_MRT[{i}].CONTROL', 0xe150 + 7 * i, 0x7e0, 0x00010001)  # ROP copy, RGBA; ONE/ZERO
    s.r('SP_BLEND_CNTL', 0xe5c9, 0x100)
    s.r('RB_BLEND_CNTL', 0xe1a9, 0xffff0000)
    s.r('TPL1_FS_TEX_COUNT', 0xe750, 0, 0)
    s.r('TPL1_VS_TEX_COUNT', 0xe700, 0)
    s.r('VFD_CONTROL_0', 0xe400, 0)                             # no fetched attributes
    s.r('VFD_INDEX_OFFSET', 0xe408, 0, 0)
    s.r('PC_RESTART_INDEX', 0xe38c, 0xffffffff)
    s.r('RB_RENDER_CNTL', 0xe141, 0x8)
    s.r('GRAS_SC_CNTL', 0xe0a0, 0x8)
    s.mark(5)
    s.p7(CP_DRAW_INDX_OFFSET, 0x00000884, 1, 3)                 # TRILIST, auto index, 3 vertices
    s.mark(6)

    # --- D. fd5_emit_sysmem_fini
    s.p7(CP_SKIP_IB2_ENABLE_GLOBAL, 0)
    s.lrz_flush()
    s.p7(CP_EVENT_WRITE, (1 << 30) | PC_CCU_FLUSH_COLOR_TS, A('SCRATCH'), A('SCRATCH', True), 0)
    s.p7(CP_EVENT_WRITE, (1 << 30) | PC_CCU_FLUSH_DEPTH_TS, A('SCRATCH', off=8), A('SCRATCH', True, 8), 0)
    s.wfi()
    s.mark(7)
    return s.dw


def main():
    if len(sys.argv) != 5:
        sys.exit(__doc__)
    mesa, vs_bin, fs_bin, out_h = sys.argv[1:]
    shaders = {}
    for name, path in (('vs', vs_bin), ('fs', fs_bin)):
        data = open(path, 'rb').read()
        if len(data) < 128:
            sys.exit(f'{path}: shorter than one 16-instruction unit')
        shaders[name] = struct.unpack('<32I', data[:128])
    regs = registers(mesa)
    with open(out_h, 'w') as f:
        f.write('/* generated by tools/oceangpu/gen-tri.py from Mesa a5xx.xml / freedreno a5xx (MIT); do not edit */\n')
        f.write('/* placeholder: 0xadd0 | buffer << 12 | hi << 11 | byte offset (< 2048) */\n')
        f.write('#define OT_A(buf, hi, off) (0xadd00000u | (buf) << 12 | (hi) << 11 | (off))\n')
        f.write('enum { OT_RT, OT_VS, OT_FS, OT_SCRATCH };\n')
        for name in TARGETS:
            target(name)
            dw = build(regs)
            for x in dw:
                if isinstance(x, int) and (x >> 16) == 0xadd0:
                    sys.exit(f'literal {x:#x} collides with the address placeholders')
            out = []
            for x in dw:
                if isinstance(x, tuple):
                    _, buf, hi, off = x
                    out.append(f'OT_A({buf}, {1 if hi else 0}, {off})')
                else:
                    out.append(f'0x{x:08x}')
            up = name.upper()
            f.write(f'#define {up}_W {W}\n#define {up}_H {H}\n#define {up}_PITCH {PITCH}\n')
            f.write(f'static const uint32_t {name}_stream[{len(out)}] = {{\n')
            for i in range(0, len(out), 6):
                f.write('\t' + ', '.join(out[i:i + 6]) + ',\n')
            f.write('};\n')
            print(f'{name}: {W}x{H} pitch {PITCH} swap {SWAP}: {len(out)} dwords')
        for name, words in shaders.items():
            f.write(f'static const uint32_t ot_{name}[32] = {{\n')
            for i in range(0, 32, 8):
                f.write('\t' + ', '.join(f'0x{w:08x}' for w in words[i:i + 8]) + ',\n')
            f.write('};\n')
    print(out_h)


if __name__ == '__main__':
    main()
