#!/usr/bin/env python3
"""Screenshot of the phone's screen over the USB live-log link (xnu patch 2025).

    tools/ocean-screenshot.py [OUT.png] [--scale N] [--every SECONDS]
    tools/ocean-screenshot.py [OUT.png] --grab [--skip F] [--count K] [--scale N]

Sends "shotN" to the phone (192.168.7.2, UDP 5141) and assembles the RGB
datagrams it sends back to this socket's port into a PNG. Scale N (1..4)
keeps every Nth pixel; 2 (540x1170 on ocean, about 1.9 MB) is the default.
With --every, it keeps taking one and writes OUT with a time stamp in its
name. tools/ocean-usblog.sh must have set up 192.168.7.1 on the interface.
Missing pieces (lost datagrams) show as magenta and are counted.

"shot" reads the live panel memory while it sends (0.27 s at scale 4, 0.9 s at
scale 2), so during an animation it mixes frames. --grab (xnu patch 2150) asks
for whole frames, each copied by the kernel right after it was presented:
after F presented frames, K consecutive ones (at most 64 and 16 MiB: K <= 4 at
scale 1, 5 at scale 2, 21 at scale 3, 64 at scale 4). With K > 1 they are
written as OUT-00.png, OUT-01.png, ... Per frame it prints the swap id, the
time since the request and since the frame's SwapEnd, and flags (torn: kept
after 30 torn copies; still: nothing was presented, copied as it was).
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


def grab(scale, skip, count, timeout=20.0):
    """[(w, h, rgb, lost, meta)] of the frames "grab" sends (meta: dict, or None from an old kernel)"""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 32 << 20)
    s.bind((LOCAL, 0))
    s.settimeout(12.0)
    s.sendto(b"grab%d %d %d" % (scale, skip, count), PHONE)
    frames = {}     # id -> [w, h, buf, got, meta]
    order = []
    want = None
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        try:
            d, _ = s.recvfrom(2048)
        except socket.timeout:
            break
        if d.startswith(b"ERR"):
            s.close()
            raise RuntimeError("the phone says: " + d.decode(errors="replace"))
        if len(d) < 16 or d[:4] != b"SHOT":
            continue
        i, sc, kind, w, h, off = struct.unpack("<HBBHHI", d[4:16])
        f = frames.get(i)
        if f is None:
            f = frames[i] = [w, h, bytearray(b"\xff\x00\xff" * (w * h)), set(), None]
            order.append(i)
        if kind == 1:
            if f[4] is None and len(d) >= 48 and d[16:20] == b"GRAB":
                idx, cnt, swap, flags, torn, copy_us, age_us, at_us = struct.unpack("<HHIHHIIQ", d[20:48])
                f[4] = dict(index=idx, count=cnt, swap=swap, flags=flags, torn=torn, copy_us=copy_us,
                            age_us=age_us, at_us=at_us)
                want = cnt
            elif f[4] is None:
                f[4] = {}
            if want is not None and sum(1 for g in frames.values() if g[4] is not None) >= want:
                break
            continue
        f[2][off:off + len(d) - 16] = d[16:]
        f[3].add(off)
    s.close()
    if not frames:
        raise RuntimeError("no answer from the phone (a kernel without patch 2150, or the link is down)")
    out = []
    per = 468 * 3
    for i in order:
        w, h, buf, got, meta = frames[i]
        out.append((w, h, bytes(buf), (w * h * 3 + per - 1) // per - len(got), meta))
    out.sort(key=lambda x: (x[4] or {}).get("index", 0))
    return out


def main_grab(a):
    t = time.monotonic()
    try:
        frames = grab(a.scale, a.skip, a.count)
    except (OSError, RuntimeError) as e:
        print("grab failed: %s" % e, file=sys.stderr, flush=True)
        return 1
    base, ext = os.path.splitext(a.out)
    for k, (w, h, rgb, lost, meta) in enumerate(frames):
        out = a.out if len(frames) == 1 else "%s-%02d%s" % (base, k, ext)
        png(out, w, h, rgb)
        m = meta or {}
        fl = m.get("flags", 0)
        print("%s: %dx%d, %d pieces lost; swap %s, %.1f ms after the request, %.1f ms after its SwapEnd, "
              "copy %.1f ms%s%s" % (out, w, h, lost, m.get("swap", "?"), m.get("at_us", 0) / 1000.0,
                                    m.get("age_us", 0) / 1000.0, m.get("copy_us", 0) / 1000.0,
                                    "; %d torn copies dropped" % m["torn"] if m.get("torn") else "",
                                    (" TORN" if fl & 1 else "") + (" (still screen: nothing presented)" if fl & 2 else "")),
              flush=True)
    print("%d frame(s) in %.1f s" % (len(frames), time.monotonic() - t), flush=True)
    return 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("out", nargs="?", default="device-info/screen.png")
    ap.add_argument("--scale", type=int, default=2, choices=(1, 2, 3, 4))
    ap.add_argument("--every", type=float, default=0)
    ap.add_argument("--grab", action="store_true", help="whole presented frames (xnu patch 2150)")
    ap.add_argument("--skip", type=int, default=0, help="--grab: presented frames to skip first")
    ap.add_argument("--count", type=int, default=1, help="--grab: consecutive presented frames")
    a = ap.parse_args()
    if a.grab:
        return main_grab(a)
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
