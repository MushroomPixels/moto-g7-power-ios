#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""The function-constant sets CoreAnimation (iOS 16.7.16) asks for, as an mkcache.py variants file.

    python3 -I tools/metalsh/cavariants.py [--desc PIPELINES.DESC] [--metallib DEFAULT.METALLIB]
                                           [--set all|recorded|predicted|adreno|pipelinelib] [-o OUT] [--dump]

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
  predicted    what CA asks for on OceanMetal beyond the recorded sets (predicted_set): from every
               recorded specialised fragment set that writes attachment 0, the fixed_frag_lph_cpf form
               (backboardd on OceanMetal asks for cpf only), memoryless inputs as sampled textures,
               then at most one substitution of an analytic shape, a source kind or a texture
               function by another of its family, in a BGRA8Unorm and an RGBA16Float form
               (docs/metal-ca-variants.md section 9)
  recorded     pipelinelib + adreno (the cache before the predicted sets)
  all          recorded + predicted (default)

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


# ---------------------------------------------------------------- predicted sets
# What CA asks for on OceanMetal beyond the recorded sets, from the misses of boots
# 105-106 (docs/metal-ca-variants.md section 9). Image-slot kinds by fc_image_function:
SAMPLED = (0, 1, 2, 3, 6, 16, 17, 28, 29, 32, 33)   # one plane, one texcoord: src xrg sar sxr ara red alp sr1 srg grn blu
SHAPES = (9, 10, 11)                                # analytic coverage, one texcoord: sqr cir sup
SHAPE_LIKE = SHAPES + (13,)                         # + uec
COLOUR = 15                                         # clr: no texture, no texcoord
DEST = 36                                           # dst: the destination (framebuffer fetch)
# substitution families (one member replaced by another)
SOURCE_FAMILY = (0, 29, 1, 17, COLOUR)              # src srg xrg alp clr: what a layer's contents are
TF_FAMILIES = ((1, 3),                              # img cim: an image, with or without layer opacity / colour
               (5, 6, 7),                           # mua m1a lrp: two images, masked or cross-faded
               (17, 18, 19, 20, 21, 23, 45, 49))    # c33 c3b c4b c4p c3a c4x vcm mpc: colour matrices (materials)
TF_READS_DEST = (14, 45, 48, 67)                    # bds vcm map aup read the destination themselves
SLOT_KEYS = ('image_function', 'coord_function', 'plane_count', 'texcoord_count', 'filter', 'color_inputs',
             'color_opcodes', 'color_opaque', 'memoryless_index', 'has_color_trc', 'has_color_cube')


def _finish(d):
    """the constants CA derives from the others (they hold for all 411 recorded specialised
    fragment sets without memoryless inputs): fc_has_lod_bias = any image plane is sampled, fc_dest_count = the
    shader reads the destination (a blend function, a destination-reading texture function, or a
    dst image); unused image slots are all zero"""
    def g(k):
        return d[k][1]

    def s(k, v):
        d[k] = (d[k][0], v)
    n = g('fc_image_count')
    for i in range(n, 2):
        for k in SLOT_KEYS:
            s(f'fc_{k}{i}', 0)
        for c in 'ABC':
            s(f'fc_has_image_{i}{c}', 0)
    s('fc_has_lod_bias', int(any(g(f'fc_has_image_{i}{c}') for i in range(2) for c in 'ABC')))
    s('fc_dest_count', int(g('fc_blend_function') != 54 or g('fc_texture_function') in TF_READS_DEST or
                           any(g(f'fc_image_function{i}') == DEST for i in range(n))))
    return d


def _set_slot(d, i, f):
    """slot I becomes image function F (a SAMPLED, SHAPE or COLOUR kind), keeping its coordinate
    function and filter, and its colour operations when it stays sampled; None if not applicable"""
    old = d[f'fc_image_function{i}'][1]
    if old == f:
        return None
    d = dict(d)

    def s(k, v):
        d[k] = (d[k][0], v)
    sampled = f in SAMPLED
    s(f'fc_image_function{i}', f)
    s(f'fc_plane_count{i}', 1 if sampled else 0)
    s(f'fc_texcoord_count{i}', 0 if f == COLOUR else 1)
    s(f'fc_has_image_{i}A', 1 if sampled else 0)
    s(f'fc_has_image_{i}B', 0)
    s(f'fc_has_image_{i}C', 0)
    if f == COLOUR:
        s(f'fc_coord_function{i}', 0)
        s(f'fc_filter{i}', 0)
    if not (sampled and old in SAMPLED):
        for k in ('color_inputs', 'color_opcodes', 'color_opaque', 'has_color_trc', 'has_color_cube'):
            s(f'fc_{k}{i}', 0)
    return d


def predicted_set(funcs):
    """[(label, function, {name: (type, value)})]: CA's sets for OceanMetal (fc_attachment_count 1),
    beyond the recorded ones. From every recorded specialised fragment set that does not write
    attachment 1 (fc_dest_index 0):
      - fixed_frag_lph_cpf: backboardd on OceanMetal asks for the float-colour form only (boots 105-106);
      - a memoryless input (fc_memoryless_index, Apple's backdrop attachment) becomes a sampled
        texture: without memoryless targets CA hands the backdrop over as a texture (the Tc4p miss);
      - then at most one substitution: an analytic shape for another (sqr/cir/sup), a source kind for
        another (src/srg/xrg/alp/clr), a texture function for another of its family (img/cim;
        mua/m1a/lrp; the colour matrices);
      - each in two target forms: BGRA8Unorm (fc_extended_range 0, fc_unbounded_range 0, Apple's
        "Xhfc") and RGBA16Float (fc_unbounded_range 1, Apple's "Xhfcu"); the XR10 form ("x") is dropped.
    fc_has_lod_bias and fc_dest_count are then derived (_finish)."""
    base = {}
    for label, fn, cs in funcs:
        d = {n: (t, v) for n, t, v in cs}
        if not fn.startswith('fixed_frag_') or d['fc_generic'][1] or d['fc_dest_index'][1]:
            continue
        lab = label.split('.')[-1]
        d['fc_attachment_count'] = (d['fc_attachment_count'][0], 1)
        for i in range(2):
            if d[f'fc_memoryless_index{i}'][1]:
                d[f'fc_memoryless_index{i}'] = (d[f'fc_memoryless_index{i}'][0], 0)
                d[f'fc_has_image_{i}A'] = (d[f'fc_has_image_{i}A'][0], 1)
        base.setdefault(_key(d), (lab, d))
    cands = dict(base)
    for lab, d in base.values():
        n = d['fc_image_count'][1]
        for i in range(n):
            f = d[f'fc_image_function{i}'][1]
            if d[f'fc_memoryless_index{i}'][1] or d[f'fc_plane_count{i}'][1] > 1:
                continue
            fam = SHAPES if f in SHAPES else SOURCE_FAMILY if f in SOURCE_FAMILY else ()
            for g in fam:
                e = _set_slot(d, i, g)
                if e:
                    cands.setdefault(_key(e), (f'{lab}~I{i}={g}', e))
        tf = d['fc_texture_function'][1]
        for fam in TF_FAMILIES:
            if tf in fam:
                for g in fam:
                    if g != tf:
                        e = dict(d)
                        e['fc_texture_function'] = (e['fc_texture_function'][0], g)
                        cands.setdefault(_key(e), (f'{lab}~T={g}', e))
    out, seen = [], set()
    for lab, d in cands.values():
        for form, unb in (('bgra8', 0), ('rgba16f', 1)):
            e = dict(d)
            e['fc_extended_range'] = (e['fc_extended_range'][0], 0)
            e['fc_unbounded_range'] = (e['fc_unbounded_range'][0], unb)
            e = _finish(e)
            k = _key(e)
            if k not in seen:
                seen.add(k)
                out.append((f'predicted {lab}/A1/{form}', GEN_FRAG, e))
    return out


def _key(d):
    return tuple(sorted((n, v) for n, (t, v) in d.items()))


# the spec-label codes of pipelines.desc (docs/metal-ca-variants.md section 4)
TF_CODES = {1: 'img', 2: 'ida', 3: 'cim', 5: 'mua', 6: 'm1a', 7: 'lrp', 11: 'spl', 12: 's1a', 13: 'cma', 14: 'bds',
            16: 'bim', 17: 'c33', 18: 'c3b', 19: 'c4b', 20: 'c4p', 21: 'c3a', 23: 'c4x', 45: 'vcm', 48: 'map',
            49: 'mpc', 51: 'hue', 54: 'opa', 67: 'aup', 88: '3dl'}
BLEND_CODES = {0: 'clr', 1: 'cpy', 26: 'pld', 27: 'mpy', 28: 'ovl', 31: 'cdg', 32: 'cbn', 33: 'slt', 39: 'llt',
               41: 'vcm', 42: 'vds', 46: 'dso', 47: 'lso'}
IMG_CODES = {0: 'src', 1: 'xrg', 2: 'sar', 3: 'sxr', 6: 'ara', 9: 'sqr', 10: 'cir', 11: 'sup', 13: 'uec', 15: 'clr',
             16: 'red', 17: 'alp', 20: 'ybr', 28: 'sr1', 29: 'srg', 32: 'grn', 33: 'blu', 35: 'y3p', 36: 'dst'}


def short_label(fn, v):
    """a pipelines.desc-like label of a fragment set {name: value} (an approximation, for reports):
    T<texture function> B<blend> A<attachments> L<layout> X<c: cpf, x: XR, u: unbounded, n: noise>
    _I<image function>... ; a vertex set as its function and counts"""
    g = v.get
    if not fn.startswith('fixed_frag_'):
        return f'{fn} layout {g("fc_vertex_layout", 0)}' + (
            f' base {g("fc_base_color", 0)}' if 'fc_base_color' in v else
            f' texcoords {g("fc_texcoord_count0", 0)}/{g("fc_texcoord_count1", 0)}')
    if g('fc_generic'):
        return f'generic-A{g("fc_attachment_count", 0)}' + ('' if fn.endswith('cpf') else ' cph')
    tf, bl = g('fc_texture_function', 0), g('fc_blend_function', 54)
    s = (f'T{TF_CODES.get(tf, tf)}' if tf else '') + (f'B{BLEND_CODES.get(bl, bl)}' if bl != 54 else '')
    s += f'A{g("fc_attachment_count", 0)}' + ('Lln' if g('fc_vertex_layout') == 1 else '')
    s += 'X' + 'c' * fn.endswith('cpf') + 'x' * bool(g('fc_extended_range')) + 'u' * bool(g('fc_unbounded_range')) + \
        'n' * bool(g('fc_has_noise_tex'))
    for i in range(g('fc_image_count', 0)):
        f = g(f'fc_image_function{i}', 0)
        s += f'_I{IMG_CODES.get(f, f)}'
        if g(f'fc_coord_function{i}'):
            s += f'C{g(f"fc_coord_function{i}")}'
    return s


def variants(desc, which='all'):
    funcs = desc.functions()
    out = []
    if which in ('pipelinelib', 'all', 'recorded'):
        out += [(label.split('.', 3)[-1], fn, {n: (t, v) for n, t, v in cs}) for label, fn, cs in funcs]
    if which in ('adreno', 'all', 'recorded'):
        out += adreno_set(funcs)
    if which in ('predicted', 'all'):
        out += predicted_set(funcs)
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
