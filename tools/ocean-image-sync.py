#!/usr/bin/env python3
"""Write only the blocks that differ between two iOS root images to the phone.

    python3 -I tools/ocean-image-sync.py ORIG.img NEW.img [--dry-run]

ORIG must be exactly what /data/iosroot.img holds now (pulled from the
phone), NEW the changed copy. Compares in 4 KiB blocks, merges neighbours
(gaps under 64 KiB), and for each range pushes the bytes to
/data/local/tmp and dd's them into /data/iosroot.img in place
(conv=notrunc: the pinned file keeps its extents). Then drops the page
cache and checks the SHA-256 of every range read back from the phone.
Needs adb root (Android running, the phone's iOS not booted).
"""
import hashlib
import os
import subprocess
import sys

BLK = 4096
GAP = 16            # blocks
TARGET = '/data/iosroot.img'
TMP = '/data/local/tmp/ocean-sync.bin'


def ranges(a, b):
    size = os.path.getsize(a)
    if os.path.getsize(b) != size:
        sys.exit('images differ in size')
    out = []
    with open(a, 'rb') as fa, open(b, 'rb') as fb:
        blk = 0
        while True:
            ca = fa.read(1 << 20)
            cb = fb.read(1 << 20)
            if not ca:
                break
            if ca != cb:
                for i in range(0, len(ca), BLK):
                    if ca[i:i + BLK] != cb[i:i + BLK]:
                        n = blk + i // BLK
                        if out and n - out[-1][1] <= GAP:
                            out[-1][1] = n + 1
                        else:
                            out.append([n, n + 1])
            blk += len(ca) // BLK
    return out


def adb(*args, **kw):
    return subprocess.run(['adb', *args], check=True, capture_output=True, text=True, **kw).stdout


def main():
    args = [a for a in sys.argv[1:] if a != '--dry-run']
    dry = '--dry-run' in sys.argv
    if len(args) != 2:
        sys.exit(__doc__)
    orig, new = args
    rs = ranges(orig, new)
    total = sum(e - s for s, e in rs)
    print(f'{len(rs)} ranges, {total} blocks ({total * BLK // 1024} KiB) differ')
    for s, e in rs:
        print(f'  blocks {s}-{e - 1} ({(e - s) * BLK // 1024} KiB)')
    if dry or not rs:
        return
    if adb('shell', 'id -u').strip() != '0':
        sys.exit('adb is not root')
    want = []
    with open(new, 'rb') as f:
        for s, e in rs:
            f.seek(s * BLK)
            data = f.read((e - s) * BLK)
            want.append(hashlib.sha256(data).hexdigest())
            local = os.path.join(os.path.dirname(os.path.abspath(new)), '.ocean-sync.bin')
            with open(local, 'wb') as t:
                t.write(data)
            adb('push', local, TMP)
            adb('shell', f'dd if={TMP} of={TARGET} bs={BLK} seek={s} count={e - s} conv=notrunc 2>&1')
            os.unlink(local)
    adb('shell', f'rm -f {TMP}; sync; echo 3 > /proc/sys/vm/drop_caches')
    bad = 0
    for (s, e), h in zip(rs, want):
        got = adb('shell', f'dd if={TARGET} bs={BLK} skip={s} count={e - s} 2>/dev/null | sha256sum').split()[0]
        if got != h:
            bad += 1
            print(f'  MISMATCH blocks {s}-{e - 1}')
    print('verified: all ranges match' if bad == 0 else f'{bad} ranges do not match')
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()
