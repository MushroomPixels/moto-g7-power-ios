#!/usr/bin/env python3
"""Build an Android boot image (header v0 or v1) for `fastboot boot` on ocean.

Takes the stock boot image as a template, keeps its header fields, ramdisk,
cmdline and the DTB(s) appended to the stock kernel, and swaps in our own
raw arm64 Image (gzip-compressed, as the stock kernel is).

    tools/mkboot-v1.py STOCK_BOOT.img Image OUT.img [RAMDISK]

RAMDISK (optional) replaces the stock ramdisk, e.g. an xnu payload.
"""
import gzip
import hashlib
import struct
import sys

DTB_MAGIC = b"\xd0\x0d\xfe\xed"


def main(stock_path, image_path, out_path, ramdisk_path=None):
    b = open(stock_path, "rb").read()
    if b[:8] != b"ANDROID!":
        sys.exit("not an Android boot image")
    ksize, _, rsize, _, ssize, _, _, page, hv = struct.unpack_from("<9I", b, 8)
    if hv not in (0, 1):
        sys.exit(f"header v{hv} not handled (only v0/v1)")

    up = lambda n: (n + page - 1) // page * page
    off = page
    kernel = b[off:off + ksize]; off += up(ksize)
    ramdisk = b[off:off + rsize]; off += up(rsize)
    second = b[off:off + ssize]; off += up(ssize)
    rdtbo = b""
    if hv == 1:
        rd_size, rd_off, hdr_size = struct.unpack_from("<IQI", b, 1632)
        if rd_size:
            rdtbo = b[rd_off:rd_off + rd_size]

    i = kernel.find(DTB_MAGIC)
    if i < 0:
        sys.exit("stock kernel has no appended DTB")
    dtbs = kernel[i:]

    if ramdisk_path:
        ramdisk = open(ramdisk_path, "rb").read()
    image = open(image_path, "rb").read()
    if image[56:60] != b"ARM\x64":
        sys.exit("payload is not an arm64 Image (missing ARM\\x64 magic)")
    new_kernel = gzip.compress(image, compresslevel=9, mtime=0) + dtbs

    h = bytearray(b[:page])
    struct.pack_into("<I", h, 8, len(new_kernel))
    struct.pack_into("<I", h, 16, len(ramdisk))     # ramdisk_size (changes with RAMDISK)
    sha = hashlib.sha1()
    parts = [new_kernel, ramdisk, second] + ([rdtbo] if hv == 1 else [])
    for p in parts:
        sha.update(p)
        sha.update(struct.pack("<I", len(p)))
    h[576:608] = sha.digest().ljust(32, b"\0")
    if hv == 1 and rdtbo:
        # recovery_dtbo moves when the kernel size changes; this tool keeps it simple
        sys.exit("stock image carries a recovery_dtbo; not handled")

    pad = lambda d: d + b"\0" * (up(len(d)) - len(d))
    with open(out_path, "wb") as f:
        f.write(bytes(h) + pad(new_kernel) + pad(ramdisk) + pad(second))
    print(f"{out_path}: header v{hv}, page {page}, kernel {len(new_kernel)} "
          f"(payload {len(image)} + {len(dtbs)} DTB), ramdisk {len(ramdisk)}")


if __name__ == "__main__":
    if len(sys.argv) not in (4, 5):
        sys.exit(__doc__)
    main(*sys.argv[1:])
