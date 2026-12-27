#!/usr/bin/env python3
"""Check that every symbol a Mach-O imports exists in the real iOS image.

    python3 tools/oceanmetal/check-cache.py BINARY...

For each undefined symbol (llvm-nm -m -u, which names the dylib it binds
to), look it up in the export trie of that dylib in the 20H392 dyld shared
cache (build/dyld/..., read with build/glre/dsc.py and build/metalre/ann.py,
both local and git-ignored). libSystem.B.dylib only re-exports, so its
symbols are looked up in the libsystem_* / libdyld images it re-exports.
Exit status 1 if any symbol is missing.

SPDX-License-Identifier: MIT
"""
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, 'build/metalre'))
import ann  # noqa: E402  (local RE helper on the dyld cache)

IMAGES = {
    'libobjc': ['/usr/lib/libobjc.A.dylib'],
    'CoreFoundation': ['/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation'],
    'IOKit': ['/System/Library/Frameworks/IOKit.framework/Versions/A/IOKit'],
    'Metal': ['/System/Library/Frameworks/Metal.framework/Metal'],
    'libSystem': ['/usr/lib/system/' + n for n in (
        'libdyld.dylib', 'libsystem_kernel.dylib', 'libsystem_c.dylib', 'libsystem_trace.dylib',
        'libsystem_platform.dylib', 'libsystem_pthread.dylib', 'libsystem_malloc.dylib',
        'libdispatch.dylib', 'libsystem_info.dylib', 'libsystem_blocks.dylib')],
}
_cache = {}


def exports(lib):
    if lib not in _cache:
        names = set()
        for path in IMAGES.get(lib, []):
            if path in ann.IM:
                names.update(n for _, n in ann.exports(ann.IM[path]))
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
