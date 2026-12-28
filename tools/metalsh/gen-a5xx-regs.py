#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Generate tools/metalsh/ocean_a5xx_regs.h from Mesa's register database.

    python3 -I tools/metalsh/gen-a5xx-regs.py MESA_DIR OUT.h SOURCE.c...

Every REG5_* / F5_* / A5E_* identifier used in the SOURCE files must name a
register, bitfield or enum value of a5xx.xml / adreno_common.xml /
adreno_pm4.xml (src/freedreno/registers/adreno, MIT); only those are written,
so a misspelt register, a wrong array, a field that does not exist in that
register or an enum value of another generation fails the build. Naming:

  REG5_<REG>                  A5XX register offset      (reg32 or reg64 by its XML name)
  REG5_<ARRAY>_<REG>(i)       register in an <array>    (base + i * stride)
  F5_<REG>_<FIELD>(v)         bitfield of a register    (v: integer, or float for
                              fixed/ufixed/32-bit float fields; shr applied)
  F5_<REG>(v)                 a register without bitfields but with a type
  F5_<DOMAIN>_<N>_<FIELD>(v)  bitfield of dword N of a non-register domain
                              (CP_LOAD_STATE4, A5XX_TEX_SAMP, A5XX_TEX_CONST, ...)
  A5E_<VALUE>                 enum value (for A5XX when the value has variants)
"""
import os
import re
import sys
import xml.etree.ElementTree as ET

NS = '{http://nouveau.freedesktop.org/}'
GEN = 5


def variant_ok(v):
    """does an XML variants="A4XX-A5XX" / "A5XX-" / "A6XX" attribute include A5XX?"""
    if not v:
        return True
    for part in v.split(','):
        part = part.strip()
        m = re.fullmatch(r'A(\d)XX(-)?(?:A(\d)XX)?', part)
        if not m:
            continue
        lo = int(m[1])
        hi = int(m[3]) if m[3] else (99 if m[2] else lo)
        if lo <= GEN <= hi:
            return True
    return False


class Db:
    def __init__(self, mesa):
        d = f'{mesa}/src/freedreno/registers/adreno'
        self.roots = [ET.parse(f'{d}/{f}').getroot() for f in ('adreno_common.xml', 'adreno_pm4.xml', 'a5xx.xml')]
        self.enums, self.bitsets = {}, {}
        self.values = {}     # value name -> (value, enum)
        for root in self.roots:
            for e in root.iter(NS + 'enum'):
                vals = self.enums.setdefault(e.get('name'), {})
                for v in e.iter(NS + 'value'):
                    if v.get('value') is None or not variant_ok(v.get('variants')):
                        continue
                    val = int(v.get('value'), 0)
                    vals[v.get('name')] = val
                    old = self.values.get(v.get('name'))
                    if old is not None and old[0] != val:
                        self.values[v.get('name')] = (None, f'ambiguous: {old[1]}={old[0]} / {e.get("name")}={val}')
                    else:
                        self.values[v.get('name')] = (val, e.get('name'))
            for b in root.iter(NS + 'bitset'):
                self.bitsets[b.get('name')] = b
        self.regs = {}       # key -> (kind, offset, stride, node, xml name)
        self.fields = {}     # key -> (node of bitfield or register, where)
        for root in self.roots:
            for dom in root.iter(NS + 'domain'):
                name = dom.get('name')
                if name == 'A5XX':
                    self._walk(dom, None, 0)
                else:
                    for c in dom:
                        if c.tag in (NS + 'reg32', NS + 'reg64') and variant_ok(c.get('variants')):
                            self._fields_of(f'{name}_{c.get("name")}', c, f'{name}.{c.get("name")}')

    def _walk(self, node, arr, base):
        for c in node:
            t = c.tag.replace(NS, '')
            if t in ('reg32', 'reg64'):
                if not variant_ok(c.get('variants')):
                    continue
                off = base + int(c.get('offset'), 0)
                if arr is None:
                    key, where = c.get('name'), c.get('name')
                    self._add_reg(key, (t, off, None, c, where))
                else:
                    key = f'{arr[0]}_{c.get("name")}'
                    where = f'{arr[0]}[i].{c.get("name")}'
                    self._add_reg(key, (t, off, arr[1], c, where, arr[2]))
                self._fields_of(key, c, where)
            elif t == 'array' and variant_ok(c.get('variants')):
                self._walk(c, (c.get('name'), int(c.get('stride'), 0), int(c.get('length'), 0)),
                           base + int(c.get('offset'), 0))

    def _add_reg(self, key, val):
        if key in self.regs and self.regs[key][1:3] != val[1:3]:
            self.regs[key] = ('ambiguous', self.regs[key][4], val[4])
        else:
            self.regs[key] = val

    def _fields_of(self, key, node, where):
        srcs = [node]
        typ = node.get('type')
        if typ in self.bitsets:
            srcs.insert(0, self.bitsets[typ])
        n = 0
        for s in srcs:
            for b in s.findall(NS + 'bitfield'):
                if variant_ok(b.get('variants')):
                    self.fields[f'{key}_{b.get("name")}'] = (b, f'{where}.{b.get("name")}')
                    n += 1
        if not n and (node.get('type') or node.get('shr')) and node.tag == NS + 'reg32':
            self.fields[key] = (node, where)      # whole-register value


def field_macro(db, key, node, where):
    if node.tag == NS + 'bitfield':
        if node.get('pos') is not None:
            lo = hi = int(node.get('pos'))
        else:
            lo, hi = int(node.get('low')), int(node.get('high'))
    else:
        lo, hi = 0, 31
    width = hi - lo + 1
    mask = ((1 << width) - 1) << lo
    typ = node.get('type') or 'uint'
    shr = int(node.get('shr', '0'))
    radix = node.get('radix')
    if typ in ('fixed', 'ufixed'):
        val = f'(uint32_t)oa5__fixed((float)(v), {int(radix)})'
    elif typ == 'float' and width == 32:
        val = 'oa5__fui((float)(v))'
    elif typ == 'int':
        val = '(uint32_t)(int32_t)(v)'
    else:            # uint, hex, boolean, enum, float < 32 bits (raw half bits), address
        val = '(uint32_t)(v)'
    if shr:
        val = f'({val} >> {shr})'
    t = f'{typ}' + (f' radix {radix}' if radix else '') + (f' shr {shr}' if shr else '')
    return f'#define F5_{key}(v) (({val} << {lo}) & 0x{mask:08x}u) /* {where} [{hi}:{lo}] {t} */'


def main():
    if len(sys.argv) < 4:
        sys.exit(__doc__)
    mesa, out = sys.argv[1], sys.argv[2]
    db = Db(mesa)
    used = set()
    for src in sys.argv[3:]:
        text = re.sub(r'/\*.*?\*/', '', open(src).read(), flags=re.S)
        used |= set(re.findall(r'\b((?:REG5|F5|A5E)_[A-Za-z0-9_]+)', text))
    lines, errs = [], []
    for ident in sorted(used):
        pre, key = ident.split('_', 1)
        if pre == 'REG5':
            r = db.regs.get(key)
            if r is None:
                errs.append(f'{ident}: no such register in a5xx.xml')
            elif r[0] == 'ambiguous':
                errs.append(f'{ident}: ambiguous ({r[1]} / {r[2]})')
            elif r[2] is None:
                lines.append(f'#define {ident} 0x{r[1]:04x}u /* {r[4]} ({r[0]}) */')
            else:
                lines.append(f'#define {ident}(i) (0x{r[1]:04x}u + 0x{r[2]:x}u * (i)) /* {r[4]}, i < {r[5]} ({r[0]}) */')
        elif pre == 'F5':
            f = db.fields.get(key)
            if f is None:
                errs.append(f'{ident}: no such bitfield')
            else:
                lines.append(field_macro(db, key, f[0], f[1]))
        else:
            v = db.values.get(key)
            if v is None:
                errs.append(f'{ident}: no such enum value (for A5XX)')
            elif v[0] is None:
                errs.append(f'{ident}: {v[1]}')
            else:
                lines.append(f'#define {ident} 0x{v[0]:x}u /* enum {v[1]} */')
    if errs:
        sys.exit('gen-a5xx-regs: ' + '\n  '.join(errs))
    srcs = ', '.join(os.path.basename(s) for s in sys.argv[3:])
    with open(out, 'w') as f:
        f.write(f'''/* SPDX-License-Identifier: MIT */
/*
 * Generated by tools/metalsh/gen-a5xx-regs.py from Mesa's freedreno register
 * database (src/freedreno/registers/adreno/a5xx.xml, adreno_common.xml,
 * adreno_pm4.xml; MIT, Copyright Rob Clark and the freedreno contributors).
 * Only the names used by {srcs}. Do not edit.
 */
#ifndef OCEAN_A5XX_REGS_H
#define OCEAN_A5XX_REGS_H

#include <stdint.h>
#include <string.h>

static inline uint32_t oa5__fui(float f) {{ uint32_t u; memcpy(&u, &f, 4); return u; }}
static inline int32_t oa5__fixed(float f, int radix) {{ float s = f * (float)(1 << radix); return (int32_t)(s >= 0 ? s + 0.5f : s - 0.5f); }}

''')
        f.write('\n'.join(lines) + '\n\n#endif\n')
    print(f'{out}: {len(lines)} definitions')


if __name__ == '__main__':
    main()
