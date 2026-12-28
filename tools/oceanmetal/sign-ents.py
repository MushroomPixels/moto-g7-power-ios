#!/usr/bin/env python3
"""Re-sign an ld64.lld ad-hoc signed arm64 Mach-O with an XML entitlements blob.

There is no ldid or codesign on the build machine. lld's -adhoc_codesign writes a
signature with only a CodeDirectory (flags adhoc | linker-signed). This replaces it
with a SuperBlob of
  - a CodeDirectory (lld's version, page size, exec segment and identifier; flags 0x2
    adhoc, since a linker-signed signature may carry no entitlements), with special
    slots -2 (requirements) and -5 (entitlements) hashed and every code page rehashed;
  - an empty requirement set (0xfade0c01);
  - the entitlements plist as an XML blob (0xfade7171, special slot 5), which is what
    SWEET AMFI reads (docs/gpu-uapi.md, "Entitlements for ad-hoc signatures").
The LC_CODE_SIGNATURE size and __LINKEDIT's file/vm sizes grow to fit.

  sign-ents.py IN OUT ENTITLEMENTS.plist      re-sign (OUT may be IN)
  sign-ents.py --verify FILE [ENTITLEMENTS]   check the hashes (and the blob's contents)
SPDX-License-Identifier: MIT
"""
import hashlib
import struct
import sys

LC_SEGMENT_64 = 0x19
LC_CODE_SIGNATURE = 0x1d
CSMAGIC_EMBEDDED_SIGNATURE = 0xfade0cc0
CSMAGIC_CODEDIRECTORY = 0xfade0c02
CSMAGIC_REQUIREMENTS = 0xfade0c01
CSMAGIC_EMBEDDED_ENTITLEMENTS = 0xfade7171
CS_ADHOC = 0x2
NSPECIAL = 5                     # -1 Info.plist .. -5 entitlements


def die(msg):
    sys.exit('sign-ents: ' + msg)


def load_commands(d):
    magic, _cpu, _sub, _ft, ncmds, _size, _flags, _res = struct.unpack_from('<8I', d, 0)
    if magic != 0xfeedfacf:
        die('not a thin 64-bit Mach-O')
    off = 32
    for _ in range(ncmds):
        cmd, size = struct.unpack_from('<2I', d, off)
        yield off, cmd, size
        off += size


def find(d):
    sig = linkedit = None
    for off, cmd, _size in load_commands(d):
        if cmd == LC_CODE_SIGNATURE:
            sig = off
        elif cmd == LC_SEGMENT_64 and d[off + 8:off + 24].rstrip(b'\0') == b'__LINKEDIT':
            linkedit = off
    if sig is None or linkedit is None:
        die('no LC_CODE_SIGNATURE or __LINKEDIT (link with -adhoc_codesign)')
    return sig, linkedit


def blobs(d, dataoff):
    magic, _length, count = struct.unpack_from('>3I', d, dataoff)
    if magic != CSMAGIC_EMBEDDED_SIGNATURE:
        die('no embedded signature SuperBlob')
    out = {}
    for i in range(count):
        typ, off = struct.unpack_from('>2I', d, dataoff + 12 + 8 * i)
        bm, bl = struct.unpack_from('>2I', d, dataoff + off)
        out[typ] = (bm, d[dataoff + off:dataoff + off + bl])
    return out


def cd_fields(cd):
    (magic, length, version, flags, hash_off, ident_off, nspecial, ncode, code_limit, hash_size, hash_type,
     platform, page_log) = struct.unpack_from('>9I4B', cd, 0)
    if magic != CSMAGIC_CODEDIRECTORY or hash_type != 2 or hash_size != 32:
        die('expected a SHA-256 CodeDirectory')
    ident = cd[ident_off:cd.index(b'\0', ident_off)]
    return dict(length=length, version=version, flags=flags, hash_off=hash_off, ident_off=ident_off,
                nspecial=nspecial, ncode=ncode, code_limit=code_limit, page=1 << page_log, ident=ident,
                platform=platform)


def page_hashes(body, page):
    return b''.join(hashlib.sha256(body[i:i + page]).digest() for i in range(0, len(body), page))


def sign(src, dst, ents_path):
    d = bytearray(open(src, 'rb').read())
    ents = open(ents_path, 'rb').read()
    if b'<plist' not in ents:
        die(ents_path + ': not an XML plist')
    sig_lc, le_lc = find(d)
    dataoff, _datasize = struct.unpack_from('<2I', d, sig_lc + 8)
    old = blobs(d, dataoff)
    if 0 not in old:
        die('no CodeDirectory')
    cd_old = old[0][1]
    f = cd_fields(cd_old)
    if f['code_limit'] != dataoff:
        die('the CodeDirectory does not end at the signature (codeLimit %#x, signature at %#x)' %
            (f['code_limit'], dataoff))
    hdr_len = f['ident_off']            # lld: the identifier follows the fixed header
    page = f['page']
    ncode = (dataoff + page - 1) // page
    req = struct.pack('>3I', CSMAGIC_REQUIREMENTS, 12, 0)
    ent = struct.pack('>2I', CSMAGIC_EMBEDDED_ENTITLEMENTS, 8 + len(ents)) + ents
    ident = f['ident'] + b'\0'
    hash_off = hdr_len + len(ident) + NSPECIAL * 32
    cd_len = hash_off + ncode * 32
    n = 3
    sb_hdr = 12 + 8 * n
    total = sb_hdr + cd_len + len(req) + len(ent)
    total = (total + 15) & ~15
    # header: LC_CODE_SIGNATURE size, __LINKEDIT sizes
    struct.pack_into('<I', d, sig_lc + 12, total)
    seg_fileoff, = struct.unpack_from('<Q', d, le_lc + 40)
    filesize = dataoff + total - seg_fileoff
    struct.pack_into('<Q', d, le_lc + 48, filesize)                 # filesize
    struct.pack_into('<Q', d, le_lc + 32, (filesize + 0x3fff) & ~0x3fff)  # vmsize
    body = bytes(d[:dataoff])
    special = [b'\0' * 32] * NSPECIAL                               # index k-1 = slot -k
    special[2 - 1] = hashlib.sha256(req).digest()
    special[5 - 1] = hashlib.sha256(ent).digest()
    hdr = bytearray(cd_old[:hdr_len])
    struct.pack_into('>9I', hdr, 0, CSMAGIC_CODEDIRECTORY, cd_len, f['version'], CS_ADHOC, hash_off, hdr_len,
                     NSPECIAL, ncode, dataoff)
    cd = bytes(hdr) + ident + b''.join(reversed(special)) + page_hashes(body, page)
    assert len(cd) == cd_len
    sb = struct.pack('>3I', CSMAGIC_EMBEDDED_SIGNATURE, total, n)
    off = sb_hdr
    for typ, blob in ((0, cd), (2, req), (5, ent)):
        sb += struct.pack('>2I', typ, off)
        off += len(blob)
    sig = sb + cd + req + ent
    sig += b'\0' * (total - len(sig))
    open(dst, 'wb').write(body + sig)
    print('sign-ents: %s: identifier %s, %d code pages, entitlements %d bytes (%s)' %
          (dst, f['ident'].decode(), ncode, len(ents), ents_path))


def verify(path, ents_path=None):
    d = open(path, 'rb').read()
    sig_lc, le_lc = find(d)
    dataoff, datasize = struct.unpack_from('<2I', d, sig_lc + 8)
    if dataoff + datasize != len(d):
        die('the signature is not at the end of the file')
    seg_fileoff, seg_filesize = struct.unpack_from('<2Q', d, le_lc + 40)
    if seg_fileoff + seg_filesize != len(d):
        die('__LINKEDIT does not end at the end of the file')
    b = blobs(d, dataoff)
    f = cd_fields(b[0][1])
    cd = b[0][1]
    bad = 0
    body = d[:f['code_limit']]
    want = page_hashes(body, f['page'])
    got = cd[f['hash_off']:f['hash_off'] + 32 * f['ncode']]
    if got != want:
        bad += 1
        print('sign-ents: %s: code page hashes WRONG' % path)
    for slot, typ in ((2, 2), (5, 5)):
        if typ not in b:
            bad += 1
            print('sign-ents: %s: blob %d missing' % (path, typ))
            continue
        h = cd[f['hash_off'] - 32 * slot:f['hash_off'] - 32 * (slot - 1)]
        if h != hashlib.sha256(b[typ][1]).digest():
            bad += 1
            print('sign-ents: %s: special slot -%d hash WRONG' % (path, slot))
    if f['flags'] & 0x20000:
        bad += 1
        print('sign-ents: %s: still linker-signed (no entitlements allowed)' % path)
    if ents_path and 5 in b and b[5][1][8:] != open(ents_path, 'rb').read():
        bad += 1
        print('sign-ents: %s: entitlements differ from %s' % (path, ents_path))
    print('sign-ents: %s: identifier %s, flags %#x, %d pages, special slots %d: %s' %
          (path, f['ident'].decode(), f['flags'], f['ncode'], f['nspecial'], 'ok' if bad == 0 else 'FAILED'))
    return bad == 0


def main():
    a = sys.argv[1:]
    if len(a) in (2, 3) and a[0] == '--verify':
        sys.exit(0 if verify(*a[1:]) else 1)
    if len(a) != 3:
        die('usage: sign-ents.py IN OUT ENTITLEMENTS.plist | --verify FILE [ENTITLEMENTS]')
    sign(*a)


if __name__ == '__main__':
    main()
