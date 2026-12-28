#!/usr/bin/env python3
"""Screenshot of the phone's screen over the USB live-log link (xnu patch 2025).

    tools/ocean-screenshot.py [OUT.png] [--scale N] [--every SECONDS]

Sends "shotN" to the phone (192.168.7.2, UDP 5141) and assembles the RGB
datagrams it sends back to this socket's port into a PNG. Scale N (1..4)
keeps every Nth pixel; 2 (540x1170 on ocean, about 1.9 MB) is the default.
With --every, it keeps taking one and writes OUT with a time stamp in its
name. tools/ocean-usblog.sh must have set up 192.168.7.1 on the interface.
Missing pieces (lost datagrams) show as magenta and are counted.
"""
import argparse
import os
import socket
import struct
import sys
import time
import zlib

PHONE = ("192.168.7.2", 5141)
LOCAL = "192.168.7.1"     # this PC on the phone's USB link (tools/ocean-ui.py may change both)


def png(path, w, h, rgb):
    raw = b"".join(b"\0" + rgb[y * w * 3:(y + 1) * w * 3] for y in range(h))

    def chunk(t, d):
        return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))

    tmp = path + ".tmp"
    with open(tmp, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n")
        f.write(chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)))
        f.write(chunk(b"IDAT", zlib.compress(raw, 6)))
        f.write(chunk(b"IEND", b""))
    os.replace(tmp, path)


def shot(scale, timeout=30.0):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 8 << 20)
    s.bind((LOCAL, 0))
    s.settimeout(5.0)
    s.sendto(b"shot%d" % scale, PHONE)
    buf = None
    got = set()
    sid = None
    end = time.monotonic() + timeout
    w = h = 0
    while time.monotonic() < end:
        try:
            d, _ = s.recvfrom(2048)
        except socket.timeout:
            break
        if len(d) < 16 or d[:4] != b"SHOT":
            continue
        i, sc, kind, w, h, off = struct.unpack("<HBBHHI", d[4:16])
        if sid is None:
            sid = i
            buf = bytearray(b"\xff\x00\xff" * (w * h))
        if i != sid:
            continue
        if kind == 1:
            break
        buf[off:off + len(d) - 16] = d[16:]
        got.add(off)
    s.close()
    if sid is None:
        raise RuntimeError("no answer from the phone (old kernel, or the link is down)")
    if w == 0:
        raise RuntimeError("the phone has no framebuffer to send")
    per = 468 * 3
    want = (w * h * 3 + per - 1) // per
    return w, h, bytes(buf), want - len(got)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("out", nargs="?", default="device-info/screen.png")
    ap.add_argument("--scale", type=int, default=2, choices=(1, 2, 3, 4))
    ap.add_argument("--every", type=float, default=0)
    a = ap.parse_args()
    while True:
        out = a.out
        if a.every:
            base, ext = os.path.splitext(a.out)
            out = "%s-%s%s" % (base, time.strftime("%Y%m%d-%H%M%S"), ext)
        t = time.monotonic()
        try:
            w, h, rgb, lost = shot(a.scale)
            png(out, w, h, rgb)
            print("%s: %dx%d in %.1f s, %d pieces lost" % (out, w, h, time.monotonic() - t, lost), flush=True)
        except (OSError, RuntimeError) as e:
            print("screenshot failed: %s" % e, file=sys.stderr, flush=True)
            if not a.every:
                return 1
        if not a.every:
            return 0
        time.sleep(a.every)


if __name__ == "__main__":
    sys.exit(main())
