#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""PNG copies of a layered wallpaper's HEIC layers (docs/wallpaper-statusbar.md section 8).

The phone has no HEVC decoder. The stock layered wallpapers keep their layers as tiled HEIC
images (512x512 tiles) in WALLPAPER.wallpaper/NAME.ca/assets/, and the software decode on the
phone leaves tile-shaped holes. This decodes each HEIC once on the PC with libheif's
heif-convert, at full size and with its alpha channel, into a lossless PNG next to it, and
points the layer's main.caml at the PNG. The HEIC files are kept.

  python3 -I tools/wallpaper-heic2png.py [--out DIR] PATH...

PATH is a NAME.ca directory, a .wallpaper bundle, or a directory holding either (searched
recursively). Without --out the PNGs and the edited main.caml are written into PATH itself.
With --out each NAME.ca gets DIR/NAME.ca/main.caml and DIR/NAME.ca/assets/*.png and PATH is
only read (the form tools/ocean-devpayload.sh --wallpaper-png takes).

Only the src="..." of <contents> elements that name a .HEIC file in assets/ is changed (the
layer names stay). Every PNG is checked against heif-info: same width and height, and an
alpha channel whenever the HEIC has one. The edited main.caml must still parse as XML.

Apple's files and everything made from them stay under build/ (not in git).
"""
import argparse
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import urllib.parse
import xml.etree.ElementTree as ET

HEIF_CONVERT = "heif-convert"
HEIF_INFO = "heif-info"
SRC_RE = re.compile(rb'(<contents\b[^>]*?\bsrc=")(assets/[^"/]+\.(?:HEIC|heic))(")')


def die(msg):
    sys.exit("wallpaper-heic2png: " + msg)


def find_ca_dirs(path):
    path = os.path.abspath(path)
    if not os.path.isdir(path):
        die(f"{path}: not a directory")
    if path.endswith(".ca"):
        return [path]
    found = []
    for d, subdirs, _ in os.walk(path):
        subdirs.sort()
        for s in list(subdirs):
            if s.endswith(".ca"):
                found.append(os.path.join(d, s))
                subdirs.remove(s)
    return found


def heif_size(heic):
    """(width, height, has_alpha) of the primary image, from heif-info."""
    out = subprocess.run([HEIF_INFO, heic], capture_output=True, text=True, check=True).stdout
    m = re.search(r"^image: (\d+)x(\d+) \(id=\d+\), primary", out, re.M)
    if not m:
        die(f"{heic}: no primary image in heif-info's output")
    # the alpha line of the primary image comes before the next "image:" line
    rest = out[m.end():].split("\nimage:", 1)[0]
    a = re.search(r"alpha channel: (yes|no)", rest)
    return int(m.group(1)), int(m.group(2)), bool(a and a.group(1) == "yes")


def png_size(png):
    """(width, height, has_alpha) from the PNG's IHDR."""
    with open(png, "rb") as f:
        head = f.read(33)
    if len(head) < 33 or head[:8] != b"\x89PNG\r\n\x1a\n" or head[12:16] != b"IHDR":
        die(f"{png}: not a PNG")
    w, h, depth, ctype = struct.unpack(">IIBB", head[16:26])
    if depth != 8:
        die(f"{png}: {depth}-bit, expected 8")
    return w, h, ctype in (4, 6)


def convert(heic, png):
    w, h, alpha = heif_size(heic)
    tmpd = tempfile.mkdtemp(prefix="heic2png.")
    try:
        tmp = os.path.join(tmpd, "out.png")
        # lossless PNG of libheif's decode, smallest zlib level; no --with-aux: one file only
        subprocess.run([HEIF_CONVERT, "--quiet", "--png-compression-level", "9", heic, tmp], check=True)
        pw, ph, palpha = png_size(tmp)
        if (pw, ph) != (w, h):
            die(f"{heic}: HEIC is {w}x{h}, PNG is {pw}x{ph}")
        if alpha and not palpha:
            die(f"{heic}: HEIC has alpha, PNG has none")
        os.makedirs(os.path.dirname(png), exist_ok=True)
        shutil.move(tmp, png)
    finally:
        shutil.rmtree(tmpd, ignore_errors=True)
    return w, h, alpha


def do_ca(ca, out_root):
    caml_path = os.path.join(ca, "main.caml")
    if not os.path.isfile(caml_path):
        die(f"{ca}: no main.caml")
    with open(caml_path, "rb") as f:
        caml = f.read()
    dest = os.path.join(out_root, os.path.basename(ca)) if out_root else ca
    refs = []

    def repl(m):
        rel = urllib.parse.unquote(m.group(2).decode("utf-8"))   # "assets/Head%20Mask.HEIC"
        refs.append(rel)
        new = m.group(2)[: m.group(2).rfind(b".")] + b".png"
        return m.group(1) + new + m.group(3)

    new_caml = SRC_RE.sub(repl, caml)
    if not refs:
        print(f"  {os.path.basename(ca)}: no HEIC references in main.caml, nothing to do")
        return 0, 0
    total = 0
    for rel in dict.fromkeys(refs):
        heic = os.path.join(ca, rel)
        if not os.path.isfile(heic):
            die(f"{caml_path} names {rel}, which is missing")
        png = os.path.join(dest, os.path.splitext(rel)[0] + ".png")
        w, h, alpha = convert(heic, png)
        size = os.path.getsize(png)
        total += size
        print(f"  {os.path.basename(ca)}/{rel} -> {os.path.relpath(png, dest)}: "
              f"{w}x{h}{' alpha' if alpha else ''}, {size} bytes (HEIC {os.path.getsize(heic)})")
    if re.search(rb'\bsrc="[^"]*\.(?:HEIC|heic)"', new_caml):
        die(f"{caml_path}: a HEIC src is left that this tool does not handle")
    try:
        ET.fromstring(new_caml)
    except ET.ParseError as e:
        die(f"{caml_path}: edited file does not parse: {e}")
    os.makedirs(dest, exist_ok=True)
    tmp = os.path.join(dest, "main.caml.heic2png-new")
    with open(tmp, "wb") as f:
        f.write(new_caml)
    os.replace(tmp, os.path.join(dest, "main.caml"))
    print(f"  {os.path.basename(ca)}/main.caml: {len(refs)} src changed to .png")
    return len(refs), total


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--out", help="write NAME.ca/main.caml and NAME.ca/assets/*.png here (PATH only read)")
    ap.add_argument("paths", nargs="+")
    a = ap.parse_args()
    for tool in (HEIF_CONVERT, HEIF_INFO):
        if not shutil.which(tool):
            die(f"{tool} not found (libheif)")
    cas = []
    for p in a.paths:
        cas += find_ca_dirs(p)
    if not cas:
        die("no NAME.ca directory found")
    names = [os.path.basename(c) for c in cas]
    if a.out and len(set(names)) != len(names):
        die("two .ca directories with the same name: give them to --out separately")
    if a.out:
        os.makedirs(a.out, exist_ok=True)
    nref = total = 0
    for ca in cas:
        n, t = do_ca(ca, a.out)
        nref += n
        total += t
    print(f"wallpaper-heic2png: {len(cas)} .ca, {nref} layers to PNG, {total} bytes of PNG")


if __name__ == "__main__":
    main()
