#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""om_blit2d.h's register offsets (#define OM_B2D_REG_<NAME> 0x...) against Mesa's a5xx.xml.

    python3 -I tools/oceanmetal/b2d-check.py [BUILD_MESA]   (default build/mesa)
"""
import os
import re
import sys

here = os.path.dirname(os.path.abspath(__file__))
mesa = sys.argv[1] if len(sys.argv) > 1 else os.path.join(here, '..', '..', 'build', 'mesa')
xml = os.path.join(mesa, 'src/freedreno/registers/adreno/a5xx.xml')
if not os.path.exists(xml):
    print(f'  (no {xml}: skipped)')
    sys.exit(0)
regs = {}
for m in re.finditer(r'<reg(?:32|64) offset="(0x[0-9a-fA-F]+)" name="([A-Z0-9_]+)"', open(xml).read()):
    regs.setdefault(m[2], int(m[1], 16))
bad = n = 0
for m in re.finditer(r'#define OM_B2D_REG_([A-Z0-9_]+)\s+(0x[0-9a-fA-F]+)u', open(os.path.join(here, 'om_blit2d.h')).read()):
    n += 1
    want = regs.get(m[1])
    if want != int(m[2], 16):
        print(f'  WRONG: {m[1]} = {m[2]}, a5xx.xml: {hex(want) if want is not None else "missing"}')
        bad += 1
print(f'om_blit2d.h registers: {n - bad} of {n} as a5xx.xml has them')
sys.exit(1 if bad or n == 0 else 0)
