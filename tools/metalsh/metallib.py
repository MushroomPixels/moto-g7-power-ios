#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# metallib.py - parse Apple .metallib containers (MTLB) and extract per-function
# AIR bitcode. Written from observation of the file format (see
# docs/metal-shader-path.md); no Apple code.
#
#   metallib.py info  LIB.metallib            # header + function table
#   metallib.py json  LIB.metallib            # same, as JSON
#   metallib.py extract LIB.metallib OUTDIR   # OUTDIR/<name>.bc (raw LLVM bitcode,
#                                             #  wrapper stripped) + index.json
import json
import os
import re
import struct
import sys

FUNC_TYPES = {0: "vertex", 1: "fragment", 2: "kernel", 3: "unqualified", 4: "visible",
              5: "extern", 6: "intersection",
              7: "mesh", 8: "object"}
OS_NAMES = {0x81: "macOS", 0x82: "iOS", 0x83: "tvOS", 0x84: "watchOS",
            0x85: "bridgeOS", 0x86: "macCatalyst", 0x87: "iOS-simulator",
            0x88: "tvOS-simulator", 0x89: "watchOS-simulator"}


def u16(b, o): return struct.unpack_from("<H", b, o)[0]
def u32(b, o): return struct.unpack_from("<I", b, o)[0]
def u64(b, o): return struct.unpack_from("<Q", b, o)[0]


def parse_tags(b, o, end=None):
    """Tag stream: 4-char tag, u16 length, payload; terminated by ENDT."""
    tags = []
    while True:
        t = b[o:o + 4].decode("latin1")
        o += 4
        if t == "ENDT":
            return tags, o
        n = u16(b, o)
        o += 2
        tags.append((t, b[o:o + n]))
        o += n
        if end is not None and o > end:
            raise ValueError("tag stream overruns its group")


def decode_tag(t, v):
    if t == "NAME":
        return v.rstrip(b"\0").decode()
    if t == "TYPE":
        return FUNC_TYPES.get(v[0], v[0])
    if t == "HASH":
        return v.hex()
    if t == "OFFT":   # public-md, private-md, bitcode offsets (relative to sections)
        return dict(zip(("public_md", "private_md", "bitcode"), struct.unpack("<3Q", v)))
    if t == "VERS":   # AIR major/minor, Metal language major/minor
        a, b_, c, d = struct.unpack("<4H", v)
        return {"air": f"{a}.{b_}", "metal": f"{c}.{d}"}
    if t in ("MDSZ",):
        return u64(v, 0)
    if t in ("RLST", "ICST", "IRST", "SARC", "DYNS", "VLST", "LAYR", "TESS"):
        if len(v) == 16:
            return dict(offset=u64(v, 0), size=u64(v, 8))
    if t == "UUID":
        return v.hex()
    if len(v) in (1, 2, 4, 8):
        return int.from_bytes(v, "little")
    return v.hex()


def parse(path):
    b = open(path, "rb").read()
    if b[:4] != b"MTLB":
        raise ValueError(f"{path}: not a metallib (magic {b[:4]!r})")
    platform, fmaj, fmin = struct.unpack_from("<HHH", b, 4)
    libtype, osbyte = b[10], b[11]
    osmaj, osmin = struct.unpack_from("<HH", b, 12)
    (fsize, fl_off, fl_sz, pub_off, pub_sz, priv_off, priv_sz, bc_off, bc_sz) = \
        struct.unpack_from("<9Q", b, 16)
    hdr = dict(file=os.path.basename(path), size=len(b), size_field=fsize,
               platform=platform, file_version=f"{fmaj}.{fmin}",
               library_type={0: "executable", 1: "coreimage", 2: "dynamic",
                             3: "symbol-companion"}.get(libtype, libtype),
               target_os=OS_NAMES.get(osbyte, hex(osbyte)), os_version=f"{osmaj}.{osmin}",
               function_list=(fl_off, fl_sz), public_md=(pub_off, pub_sz),
               private_md=(priv_off, priv_sz), bitcode=(bc_off, bc_sz))
    n = u32(b, fl_off)
    o = fl_off + 4
    funcs = []
    for _ in range(n):
        gsz = u32(b, o)
        tags, _ = parse_tags(b, o + 4, o + gsz)
        o += gsz
        f = {t: decode_tag(t, v) for t, v in tags}
        f["_tags"] = [t for t, _ in tags]
        off = f.get("OFFT", {})
        if "bitcode" in off:
            f["bitcode_file_offset"] = bc_off + off["bitcode"]
            f["bitcode_size"] = f.get("MDSZ")
        funcs.append(f)
    # header extension tags follow the function list (file version >= 1.2)
    ext = []
    if o < pub_off:
        tags, _ = parse_tags(b, o)
        ext = [(t, decode_tag(t, v)) for t, v in tags]
    for f in funcs:
        try:
            f["constants"] = function_constants(b, pub_off, pub_sz, f)
        except (ValueError, IndexError, struct.error):
            f["constants"] = []   # malformed public metadata: as if there were no constants
    hdr["functions"] = funcs
    hdr["header_ext"] = ext
    return b, hdr


def function_constants(b, pub_off, pub_sz, f):
    """The function's CNST tag in the public metadata (as tools/oceanmetal/m8core.c
    reads it): u16 count, then per constant name NUL, u8 MTLDataType, u16 index,
    u8 flags. Returns [(name, MTLDataType, index, flags)]."""
    po = f.get("OFFT", {}).get("public_md")
    if po is None or po + 4 > pub_sz:
        return []
    psz = u32(b, pub_off + po)
    if psz < 4 or po + psz > pub_sz:
        return []
    tags, _ = parse_tags(b, pub_off + po + 4, pub_off + po + psz)
    c = next((v for t, v in tags if t == "CNST"), None)
    if not c or len(c) < 2:
        return []
    out, i = [], 2
    for _ in range(u16(c, 0)):
        e = c.index(b"\0", i)
        if e + 5 > len(c):
            raise ValueError(f"{f.get('NAME')}: truncated CNST")
        out.append((c[i:e].decode(), c[e + 1], u16(c, e + 2), c[e + 4]))
        i = e + 5
    return out


def raw_bitcode(blob):
    """Strip the 0x0B17C0DE bitcode wrapper if present; return (bitcode, wrapper-info)."""
    if blob[:4] == b"\xde\xc0\x17\x0b":
        magic, ver, off, size, cpu = struct.unpack_from("<5I", blob, 0)
        return blob[off:off + size], dict(wrapper_version=ver, offset=off, size=size,
                                         cputype=hex(cpu))
    return blob, None


def main(argv):
    if len(argv) < 3:
        print(__doc__ or "usage: metallib.py info|json|extract LIB [OUTDIR]")
        return 2
    cmd, path = argv[1], argv[2]
    b, h = parse(path)
    if cmd == "json":
        print(json.dumps(h, indent=1, default=str))
    elif cmd == "info":
        print(f"{h['file']}: {h['size']} bytes, MTLB v{h['file_version']} platform={h['platform']} "
              f"type={h['library_type']} os={h['target_os']} {h['os_version']}")
        for k in ("function_list", "public_md", "private_md", "bitcode"):
            print(f"  {k:14s} off=0x{h[k][0]:x} size=0x{h[k][1]:x}")
        for t, v in h["header_ext"]:
            print(f"  ext {t}: {v}")
        print(f"  {len(h['functions'])} functions:")
        for f in h["functions"]:
            v = f.get("VERS", {})
            print(f"    {f.get('TYPE')!s:10s} {f.get('NAME')}  air={v.get('air')} metal={v.get('metal')}"
                  f" bc@0x{f.get('bitcode_file_offset', 0):x}+{f.get('bitcode_size')} tags={','.join(f['_tags'])}")
    elif cmd == "extract":
        out = argv[3]
        os.makedirs(out, exist_ok=True)
        idx = []
        for f in h["functions"]:
            o, n = f["bitcode_file_offset"], f["bitcode_size"]
            bc, wrap = raw_bitcode(b[o:o + n])
            name = re.sub(r"[^A-Za-z0-9_.-]", "_", f["NAME"])
            open(os.path.join(out, name + ".bc"), "wb").write(bc)
            idx.append(dict(name=f["NAME"], type=f.get("TYPE"), file=name + ".bc",
                            wrapper=wrap, vers=f.get("VERS")))
        json.dump(idx, open(os.path.join(out, "index.json"), "w"), indent=1)
        print(f"extracted {len(idx)} functions to {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
