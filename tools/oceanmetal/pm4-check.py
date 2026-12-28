#!/usr/bin/env python3
"""Check tools/oceanmetal/om_pm4.h against tools/oceangpu/gen-tri.py (M5).

    python3 -I tools/oceanmetal/pm4-check.py [MESA_DIR]     (default build/mesa)

Builds pm4-host.c for the host, and for both gen-tri.py targets (256x256
RGBA8 'ot', 720x720 BGRA8 'op') compares the C emitter's stream word for
word with gen-tri.py's (its address placeholders resolved to the same test
addresses). Also checks that the cover viewport differs from the normal one
only in the GRAS_CL_VPORT values, and that the shader words embedded in
om_pm4.h equal build/oceangpu/tri-vs.bin / tri-fs.bin when those exist.
gen-tri.py is loaded read-only from tools/oceangpu. Exit 1 on a mismatch.

SPDX-License-Identifier: MIT
"""
import importlib.util
import os
import re
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
ADDR = [0x1_2340_0000, 0x1_2341_0000, 0x1_2342_0000, 0x1_2343_0000]     # RT VS FS SCRATCH


def main():
    mesa = sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, 'build/mesa')
    xml = os.path.join(mesa, 'src/freedreno/registers/adreno/a5xx.xml')
    if not os.path.exists(xml):
        print(f'(no {xml}: skipped the PM4 check)')
        return 0
    spec = importlib.util.spec_from_file_location('gentri', os.path.join(ROOT, 'tools/oceangpu/gen-tri.py'))
    gt = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(gt)
    regs = gt.registers(mesa)
    bad = 0
    with tempfile.TemporaryDirectory() as td:
        exe = os.path.join(td, 'pm4-host')
        subprocess.run(['cc', '-O1', '-Wall', '-Wextra', '-Werror', '-o', exe, os.path.join(HERE, 'pm4-host.c')],
                       check=True)

        def host(name, vp):
            w, h, pitch, swap = gt.TARGETS[name]
            r = subprocess.run([exe, str(w), str(h), str(pitch), str(swap)] + ['%x' % a for a in ADDR] + [str(vp)],
                               capture_output=True, text=True, check=True)
            return [int(x, 16) for x in r.stdout.split()], r.stderr.split('\n')

        for name in gt.TARGETS:
            gt.target(name)
            ref = []
            for x in gt.build(regs):
                if isinstance(x, tuple):
                    _, buf, hi, off = x
                    a = ADDR[buf] + off
                    ref.append((a >> 32) if hi else (a & 0xffffffff))
                else:
                    ref.append(x)
            got, shaders = host(name, 0)
            diff = [i for i in range(max(len(ref), len(got)))
                    if i >= len(ref) or i >= len(got) or ref[i] != got[i]]
            print(f'{name}: gen-tri.py {len(ref)} dwords, om_pm4.h {len(got)} dwords, {len(diff)} differ')
            for i in diff[:10]:
                print(f'  [{i}] gen-tri {ref[i] if i < len(ref) else None!r:>12} om {got[i] if i < len(got) else None!r}')
            bad += bool(diff)
            cover, _ = host(name, 1)
            vp = [i for i in range(len(got)) if got[i] != cover[i]] if len(cover) == len(got) else None
            vp_reg = next(i for i in range(len(got)) if got[i] == gt.pkt4(0xe010, 6))
            ok = vp is not None and all(vp_reg < i <= vp_reg + 6 for i in vp)
            print(f'{name}: cover viewport differs in dwords {vp} (GRAS_CL_VPORT values at {vp_reg + 1}..{vp_reg + 6}):',
                  'ok' if ok else 'WRONG')
            bad += not ok
        # other colour formats (the render-pass clear of CoreAnimation's RGBA16Float / sRGB targets):
        # the same stream as RGBA8 but RB_MRT[0].BUF_INFO (COLOR_FORMAT, COLOR_SRGB) and
        # SP_FS_MRT[0].REG (COLOR_FORMAT, COLOR_SRGB), with a5xx.xml's a5xx_color_fmt values
        enum = dict((m.group(2), int(m.group(1), 0)) for m in
                    re.finditer(r'<value value="(0x[0-9a-f]+|\d+)" name="(RB5_[A-Z0-9_]+)"', open(xml).read()))
        w, h, pitch = 776, 24, 6656

        def fmt_stream(fmt, cpp, srgb, swap=0):
            r = subprocess.run([exe, str(w), str(h), str(pitch), str(swap)] + ['%x' % a for a in ADDR] +
                               ['1', str(fmt), str(cpp), str(srgb)], capture_output=True, text=True, check=True)
            return [int(x, 16) for x in r.stdout.split()]

        base = fmt_stream(0, 0, 0)
        mrt = base.index(gt.pkt4(0xe152, 5)) + 1
        spm = base.index(gt.pkt4(0xe5d3, 1)) + 1
        for name, cpp, srgb, swap in (('RB5_R16G16B16A16_FLOAT', 8, 0, 0), ('RB5_R8G8B8A8_UNORM', 4, 1, 1),
                                      ('RB5_R5G5B5A1_UNORM', 2, 0, 1)):
            v = enum[name]
            got = fmt_stream(v, cpp, srgb, swap)
            diff = [i for i in range(len(base)) if base[i] != got[i]] if len(got) == len(base) else None
            ok = (diff is not None and set(diff) <= {mrt, spm} and got[mrt] == v | swap << 13 | srgb << 15 and
                  got[spm] == v | srgb << 10)
            print(f'{name} cpp {cpp} srgb {srgb} swap {swap}: differs from RGBA8 in dwords {diff} '
                  f'(BUF_INFO {got[mrt]:#x}, SP_FS_MRT {got[spm]:#x}):', 'ok' if ok else 'WRONG')
            bad += not ok
        for n, line in (('vs', shaders[0]), ('fs', shaders[1])):
            path = os.path.join(ROOT, f'build/oceangpu/tri-{n}.bin')
            if not os.path.exists(path):
                print(f'(no {path}: skipped the {n} shader check)')
                continue
            want = struct.unpack('<32I', open(path, 'rb').read()[:128])
            have = tuple(int(x, 16) for x in line.split())
            print(f'om_tri_{n} == {os.path.relpath(path, ROOT)}[0:128]:', 'ok' if want == have else 'MISMATCH')
            bad += want != have
    print('PM4 check passed' if not bad else 'PM4 check FAILED')
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
