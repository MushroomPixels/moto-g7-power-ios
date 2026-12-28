#!/usr/bin/env python3
"""Check that every symbol a Mach-O imports exists in the real iOS image.

    python3 tools/oceanmetal/check-cache.py BINARY...

For each undefined symbol (llvm-nm -m -u, which names the dylib it binds
to), look it up in the export trie of that dylib in the 20H392 dyld shared
cache (build/dyld/..., read with build/glre/dsc.py and build/metalre/ann.py,
both local and git-ignored). libSystem.B.dylib only re-exports, so its
symbols are looked up in the libsystem_* / libdyld images it re-exports.
Re-exported names count (memcpy & co. are re-exports in libsystem_c).
Exit status 1 if any symbol is missing.

SPDX-License-Identifier: MIT
"""
import os
import re
import struct
import subprocess
import sys

# OM_RE_ROOT: a checkout whose build/ has the local RE tools (e.g. the main one, from a worktree)
ROOT = os.environ.get('OM_RE_ROOT') or os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, 'build/metalre'))
import ann  # noqa: E402  (local RE helper on the dyld cache)

IMAGES = {
    'libobjc': ['/usr/lib/libobjc.A.dylib'],
    'CoreFoundation': ['/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation'],
    'IOKit': ['/System/Library/Frameworks/IOKit.framework/Versions/A/IOKit'],
    'Metal': ['/System/Library/Frameworks/Metal.framework/Metal'],
    'IOSurface': ['/System/Library/Frameworks/IOSurface.framework/IOSurface'],
    'IOMobileFramebuffer': ['/System/Library/PrivateFrameworks/IOMobileFramebuffer.framework/IOMobileFramebuffer'],
    'libSystem': ['/usr/lib/system/' + n for n in (
        'libdyld.dylib', 'libsystem_kernel.dylib', 'libsystem_c.dylib', 'libsystem_trace.dylib',
        'libsystem_platform.dylib', 'libsystem_pthread.dylib', 'libsystem_malloc.dylib',
        'libdispatch.dylib', 'libsystem_info.dylib', 'libsystem_blocks.dylib')],
}
_cache = {}


def trie_names(base):
    """every name in the image's export trie, re-exports included (ann.exports
    skips EXPORT_SYMBOL_FLAGS_REEXPORT entries; libsystem_c re-exports
    memcpy/memset/memcmp/strcmp/strlen from libsystem_platform that way)"""
    h = ann.dsc.rd(base, 32)
    ncmds, sz = struct.unpack_from('<II', h, 16)
    lc = ann.dsc.rd(base + 32, sz)
    off, le, tri = 0, None, None
    for _ in range(ncmds):
        cmd, cs = struct.unpack_from('<II', lc, off)
        if cmd == 0x19 and lc[off + 8:off + 24].split(b'\0')[0] == b'__LINKEDIT':
            le = struct.unpack_from('<QQQ', lc, off + 24)
        if cmd == 0x80000033:
            tri = struct.unpack_from('<II', lc, off + 8)
        if cmd == 0x80000022:
            tri = struct.unpack_from('<II', lc, off + 40)
        off += cs
    if not tri or not tri[1] or not le:
        return set()
    d = ann.dsc.rd(le[0] + (tri[0] - le[2]), tri[1])
    out, stack = set(), [(0, '')]
    while stack:
        i, pre = stack.pop()
        ts, j = ann.uleb(d, i)
        if ts:
            out.add(pre)
        j += ts
        nc = d[j]
        j += 1
        for _ in range(nc):
            e = d.index(b'\0', j)
            s = d[j:e].decode('latin1')
            o, j = ann.uleb(d, e + 1)
            stack.append((o, pre + s))
    return out


def exports(lib):
    if lib not in _cache:
        names = set()
        for path in IMAGES.get(lib, []):
            if path in ann.IM:
                names.update(trie_names(ann.IM[path]))
        _cache[lib] = names
    return _cache[lib]


def main():
    bad = 0
    for binary in sys.argv[1:]:
        out = subprocess.run(['llvm-nm', '-m', '-u', binary], capture_output=True, text=True, check=True).stdout
        print('==', binary)
        for line in out.splitlines():
            m = re.search(r'external (\S+) \(from (\S+)\)', line)
            if not m:
                continue
            sym, lib = m.groups()
            if sym == 'dyld_stub_binder':
                ok = sym in exports('libSystem')
            else:
                ok = sym in exports(lib)
            print('  %-4s %-40s %s' % ('ok' if ok else 'MISS', sym, lib))
            bad += not ok
    print('all imports present in the cache' if not bad else '%d import(s) MISSING' % bad)
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()
