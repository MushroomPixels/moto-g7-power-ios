#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""The function-constant sets CoreAnimation (iOS 16.7.16) asks for, as an mkcache.py variants file.

    python3 -I tools/metalsh/cavariants.py [--desc PIPELINES.DESC] [--metallib DEFAULT.METALLIB]
                                           [--set adreno|pipelinelib|all] [-o OUT] [--dump]

Written from observation (docs/metal-ca-variants.md); contains no Apple code or data. Inputs,
both from the iOS root image, never committed:
  pipelines.desc   QuartzCore.framework/default.pipelinelib/pipelines.desc (the descriptors of
                   the 451 precompiled functions and 1079 render pipelines)
  default.metallib QuartzCore.framework/default.metallib (its CNST tables give each
                   function-constant name its index and type)

CA only specialises its uber shaders (fixed_vert_lph_{gen,spc}, fixed_frag_lph_{cph,cpf}; the
lpf forms without native FP16). It always sets constants by name with
setConstantValue:type:withName:, and a fixed list per shader kind:
  vertex  generic: fc_generic fc_vertex_layout fc_base_color
          specific: fc_generic fc_vertex_layout fc_texcoord_count0 fc_texcoord_count1
  fragment generic (26): 16 common + 5 per image (x2)
  fragment specific (58): 16 common + 14 + 14 per image (x2)
Every other function is loaded without constant values (fc digest 0).

Sets (--set):
  pipelinelib  the 451 function descriptors of pipelines.desc as recorded (what CA asks for on an
               Apple GPU with memoryless render targets: fc_attachment_count 2 or 3)
  adreno       what CA asks for on a device without memoryless render targets (OceanMetal):
               - the generic shaders CA falls back to while a specialised pipeline compiles
                 (Pipeline::Spec::get_generic): fixed_vert_lph_gen {generic 1, layout 0,
                 base_color 0} and fixed_frag_lph_cpf generic with fc_attachment_count 1;
               - every pipelinelib fragment descriptor with fc_attachment_count 1 (no memoryless
                 attachments), except those that write or read a memoryless attachment
                 (fc_dest_index != 0 or fc_memoryless_index0/1 != 0);
               - the whole vertex space: fixed_vert_lph_spc with fc_vertex_layout 0..2 x
                 fc_texcoord_count0/1 0..3, fixed_vert_lph_gen with layout 0..2 x base_color 0/1.
  all          both (default)

Output lines (mkcache.py --variants): `<function> <name>:<type>=<value> ...  # <spec label>`,
type being the MTLDataType name CA passes (bool, uchar, uint).
"""
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, HERE)
import metallib  # noqa: E402

QC = 'System/Library/Frameworks/QuartzCore.framework'
DESC_CANDIDATES = [os.path.join(REPO, 'build/metalre-sh/pl/iOSRoot', QC, 'default.pipelinelib/pipelines.desc'),
                   os.path.join(REPO, 'build/metalre-ca/root/iOSRoot', QC, 'default.pipelinelib/pipelines.desc')]
METALLIB = os.path.join(REPO, 'build/metalre-sh/QuartzCore-default.metallib')
TYPE_NAMES = {53: 'bool', 45: 'char', 49: 'uchar', 50: 'uchar2', 51: 'uchar3', 52: 'uchar4', 37: 'short',
              41: 'ushort', 29: 'int', 33: 'uint', 16: 'half', 3: 'float'}   # MTLDataType
TYPE_IDS = {v: k for k, v in TYPE_NAMES.items()}


# ---------------------------------------------------------------- pipelines.desc
class Desc:
    """pipelines.desc: u32 n, then n u32 section offsets. Each section is a list (u32 count, then
    count u32 offsets relative to the list). Records are either lists (a tuple of offsets) or
    tagged structs: u8 field count, then per field u8 tag, u8 size, size bytes little endian
    (offsets of sub-objects are relative to the struct). Sections seen: 0 metallibs,
    1 function names, 3 pipeline names, 5 function descriptors, 7 render pipeline descriptors
    (the others are empty lists)."""

    def __init__(self, path):
        self.b = open(path, 'rb').read()
        n = self.u32(0)
        if not 4 <= n <= 64 or 4 + 4 * n > len(self.b):
            raise ValueError(f'{path}: not a pipelines.desc')
        self.sec = [self.u32(4 + 4 * i) for i in range(n)]

    def u32(self, o):
        return struct.unpack_from('<I', self.b, o)[0]

    def lst(self, o):
        return [o + self.u32(o + 4 + 4 * i) for i in range(self.u32(o))]

    def cstr(self, o):
        return self.b[o:self.b.index(b'\0', o)].decode()

    def tagged(self, o):
        out, p = {}, o + 1
        for _ in range(self.b[o]):
            tag, sz = self.b[p], self.b[p + 1]
            out[tag] = (sz, int.from_bytes(self.b[p + 2:p + 2 + sz], 'little'))
            p += 2 + sz
        return out

    def labelled(self, sec):
        """(u32 index, string) tuples"""
        out = []
        for e in self.lst(self.sec[sec]):
            a, s = self.lst(e)
            out.append((self.u32(a), self.cstr(s)))
        return out

    def functions(self):
        """[(label, function name, [(constant name, MTLDataType, value)])] in pipelinelib order"""
        labels = [s for _, s in self.labelled(1)]
        out = []
        for i, e in enumerate(self.lst(self.sec[5])):
            f = self.tagged(e)
            name = self.cstr(self.lst(e + f[0][1])[0])
            cs = []
            if 1 in f:
                for ce in self.lst(e + f[1][1]):
                    g = self.tagged(ce)
                    cs.append((self.cstr(ce + g[1][1]), g[2][1], g[3][1]))
            out.append((labels[i], name, cs))
        return out

    def pipelines(self):
        """[(label, vertex label, fragment label, [(attachment, MTLPixelFormat)])]"""
        out = []
        for e in self.lst(self.sec[7]):
            f = self.tagged(e)
            ref = lambda t: self.cstr(self.lst(e + f[t][1])[0]) if t in f else ''
            atts = []
            if 8 in f:
                for ae in self.lst(e + f[8][1]):
                    g = self.tagged(ae)
                    atts.append((g.get(0, (0, 0))[1], g.get(1, (0, 0))[1]))
            out.append((self.cstr(e + f[0][1]), ref(1), ref(2), atts))
        return out


# ---------------------------------------------------------------- sets
GEN_FRAG = 'fixed_frag_lph_cpf'


def adreno_set(funcs):
    """[(label, function, {name: (type, value)})]"""
    out = []
    generic = [f for f in funcs if f[1] == GEN_FRAG and dict((n, v) for n, t, v in f[2]).get('fc_generic') == 1]
    if not generic:
        raise SystemExit('pipelines.desc: no generic fragment descriptor')
    # get_generic keeps fc_attachment_count; without memoryless attachments it is 1
    g = {n: (t, v) for n, t, v in generic[0][2]}
    g['fc_attachment_count'] = (g['fc_attachment_count'][0], 1)
    out.append(('generic-A1', GEN_FRAG, g))
    for label, fn, cs in funcs:
        d = {n: (t, v) for n, t, v in cs}
        if not fn.startswith('fixed_frag_') or d['fc_generic'][1]:
            continue
        if d['fc_dest_index'][1] or d['fc_memoryless_index0'][1] or d['fc_memoryless_index1'][1]:
            continue
        d['fc_attachment_count'] = (d['fc_attachment_count'][0], 1)
        out.append((label.split('.')[-1] + '/A1', fn, d))
    B, U = TYPE_IDS['bool'], TYPE_IDS['uchar']
    for layout in range(3):
        for base in range(2):
            out.append((f'vert generic layout {layout}', 'fixed_vert_lph_gen',
                        {'fc_generic': (B, 1), 'fc_vertex_layout': (U, layout), 'fc_base_color': (B, base)}))
        for t0 in range(4):
            for t1 in range(4):
                out.append((f'vert layout {layout}', 'fixed_vert_lph_spc',
                            {'fc_generic': (B, 0), 'fc_vertex_layout': (U, layout),
                             'fc_texcoord_count0': (U, t0), 'fc_texcoord_count1': (U, t1)}))
    return out


def variants(desc, which='all'):
    funcs = desc.functions()
    out = []
    if which in ('pipelinelib', 'all'):
        out += [(label.split('.', 3)[-1], fn, {n: (t, v) for n, t, v in cs}) for label, fn, cs in funcs]
    if which in ('adreno', 'all'):
        out += adreno_set(funcs)
    seen, uniq = set(), []
    for label, fn, d in out:
        key = (fn, tuple(sorted((n, v) for n, (t, v) in d.items())))
        if key not in seen:
            seen.add(key)
            uniq.append((label, fn, d))
    return uniq


def check_names(var, metallib_path):
    """every constant name CA sets must be declared by the function (OceanMetal's
    newFunctionWithDescriptor: rejects undeclared names); returns {function: {name: (type, index)}}"""
    _, h = metallib.parse(metallib_path)
    cn = {f['NAME']: {n: (t, i) for n, t, i, _ in f['constants']} for f in h['functions']}
    for label, fn, d in var:
        if fn not in cn:
            raise SystemExit(f'{metallib_path}: no function {fn}')
        for n, (t, v) in d.items():
            if n not in cn[fn]:
                raise SystemExit(f'{fn}: constant {n} is not declared by the function')
    return cn


def format_line(label, fn, d):
    """one variants-file line: vectors in hex (uchar3 0x060105 = {5, 1, 6})"""
    def val(t, v):
        return hex(v) if TYPE_NAMES[t][-1].isdigit() else str(v)
    kv = ' '.join(f'{n}:{TYPE_NAMES[t]}={val(t, v)}' for n, (t, v) in sorted(d.items()))
    return f'{fn} {kv}  # {label}\n'


def find_desc():
    return next((p for p in DESC_CANDIDATES if os.path.exists(p)), None)


def main(argv):
    desc_path, lib, which, out, dump = find_desc(), METALLIB, 'all', None, False
    i = 1
    while i < len(argv):
        a = argv[i]
        if a in ('--desc', '--metallib', '--set', '-o'):
            v = argv[i + 1]
            if a == '--desc':
                desc_path = v
            elif a == '--metallib':
                lib = v
            elif a == '--set':
                which = v
            else:
                out = v
            i += 2
        elif a == '--dump':
            dump, i = True, i + 1
        else:
            print(__doc__)
            return 0 if a in ('-h', '--help') else 2
    if not desc_path:
        sys.exit('pipelines.desc not found (--desc)')
    d = Desc(desc_path)
    if dump:
        for label, fn, cs in d.functions():
            print(label, fn, ' '.join(f'{n}={v}' for n, t, v in cs))
        for label, v, f, atts in d.pipelines():
            print(label, v, f, ' '.join(f'{a}:{p}' for a, p in atts))
        return 0
    var = variants(d, which)
    check_names(var, lib)
    lines = [f'# CoreAnimation function-constant sets ({which}) from {os.path.relpath(desc_path, REPO)}\n']
    lines += [format_line(label, fn, dd) for label, fn, dd in var]
    if out:
        open(out, 'w').write(''.join(lines))
        print(f'{out}: {len(var)} variants', file=sys.stderr)
    else:
        sys.stdout.write(''.join(lines))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
