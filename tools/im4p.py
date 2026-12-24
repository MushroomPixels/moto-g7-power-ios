#!/usr/bin/env python3
"""Unwrap an IM4P (IMG4 payload) file: write its raw payload.

    tools/im4p.py IN.im4p OUT

Handles uncompressed, unencrypted payloads only (DeviceTree and restore
ramdisks of iOS 16 are both); refuses KBAG-encrypted or compressed ones.
Apple firmware stays out of git: write OUT under build/.
"""
import sys


def der(b, o):
    """(tag, length, offset of value) of the DER element at o."""
    t, n = b[o], b[o + 1]
    o += 2
    if n & 0x80:
        k = n & 0x7f
        n = int.from_bytes(b[o:o + k], 'big')
        o += k
    return t, n, o


def unwrap(b):
    t, n, o = der(b, 0)
    if t != 0x30:
        raise SystemExit('not a DER sequence')
    end = o + n
    fields = []
    while o < end:
        t, n, v = der(b, o)
        fields.append((t, b[v:v + n]))
        o = v + n
    if len(fields) < 4 or fields[0] != (0x16, b'IM4P'):
        raise SystemExit('not an IM4P')
    kind, payload = fields[1][1].decode(), fields[3][1]
    for t, v in fields[4:]:
        if t == 0x04:
            raise SystemExit(f'{kind}: encrypted (KBAG present), not handled')
        if t == 0x30:
            raise SystemExit(f'{kind}: compressed payload, not handled')
    if payload[:4] in (b'bvx2', b'bvx1', b'bvxn'):
        raise SystemExit(f'{kind}: LZFSE-compressed payload, not handled')
    return kind, payload


if __name__ == '__main__':
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    kind, payload = unwrap(open(sys.argv[1], 'rb').read())
    open(sys.argv[2], 'wb').write(payload)
    print(f'{sys.argv[2]}: {kind}, {len(payload)} bytes', file=sys.stderr)
