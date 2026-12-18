#!/usr/bin/env python3
"""Builds the app icons from packaging/linux/icon.tcx: packaging/windows/tech-comper.ico (the exe)
and packaging/macos/tech-comper.icns (the bundle), plus the Linux PNG at 256.

Needs tc-render (release build) and oiiotool (OpenImageIO) on the PATH or given with --tc-render.
Usage: python3 packaging/icons.py [--tc-render build/release-native/bin/tc-render] [--work DIR]
"""
import argparse, os, shutil, struct, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
SCRIPT = os.path.join(HERE, "linux", "icon.tcx")
PNG_SIG = b"\x89PNG\r\n\x1a\n"


def strip_png(data):
    """Drop the gAMA/pHYs/text chunks OIIO adds: viewers apply gAMA and wash the colours out."""
    out = bytearray(PNG_SIG)
    i = 8
    while i < len(data):
        n = struct.unpack(">I", data[i:i + 4])[0]
        t = data[i + 4:i + 8]
        if t not in (b"gAMA", b"pHYs", b"tEXt", b"iTXt", b"zTXt"):
            out += data[i:i + 12 + n]
        i += 12 + n
    return bytes(out)


def render(tc_render, oiio, size, work):
    stem = os.path.join(work, f"icon{size}")
    subprocess.run([tc_render, "--script", SCRIPT, "--format", f"{size},{size}",
                    "--out", stem + ".####.exr"], check=True, stdout=subprocess.DEVNULL)
    png = stem + ".png"
    subprocess.run([oiio, stem + ".0001.exr", "--ch", "R,G,B,A", "-d", "uint8", "-o", png], check=True)
    with open(png, "rb") as f:
        data = f.read()
    assert data[:8] == PNG_SIG
    return strip_png(data)


def ico(pngs):
    """pngs: {size: png bytes}. An ICO with PNG entries (Windows Vista and later)."""
    sizes = sorted(pngs)
    head = struct.pack("<HHH", 0, 1, len(sizes))
    entries, blobs, offset = b"", b"", 6 + 16 * len(sizes)
    for s in sizes:
        w = 0 if s >= 256 else s
        entries += struct.pack("<BBBBHHII", w, w, 0, 0, 1, 32, len(pngs[s]), offset)
        blobs += pngs[s]
        offset += len(pngs[s])
    return head + entries + blobs


def icns(pngs):
    """pngs: {size: png bytes}. Standard PNG types for each size and its @2x."""
    types = [("icp4", 16), ("icp5", 32), ("icp6", 64), ("ic07", 128), ("ic08", 256),
             ("ic09", 512), ("ic10", 1024), ("ic11", 32), ("ic12", 64), ("ic13", 256), ("ic14", 512)]
    body = b""
    for code, s in types:
        data = pngs[s]
        body += code.encode() + struct.pack(">I", len(data) + 8) + data
    return b"icns" + struct.pack(">I", len(body) + 8) + body


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--tc-render", default=os.path.join(HERE, "..", "build", "release-native", "bin", "tc-render"))
    ap.add_argument("--oiiotool", default="oiiotool")
    ap.add_argument("--work", default=None)
    args = ap.parse_args()
    work = args.work or tempfile.mkdtemp(prefix="tc-icons-")
    os.makedirs(work, exist_ok=True)
    sizes = [16, 32, 48, 64, 128, 256, 512, 1024]
    pngs = {s: render(args.tc_render, args.oiiotool, s, work) for s in sizes}

    os.makedirs(os.path.join(HERE, "windows"), exist_ok=True)
    os.makedirs(os.path.join(HERE, "macos"), exist_ok=True)
    with open(os.path.join(HERE, "windows", "tech-comper.ico"), "wb") as f:
        f.write(ico({s: pngs[s] for s in (16, 32, 48, 256)}))
    with open(os.path.join(HERE, "macos", "tech-comper.icns"), "wb") as f:
        f.write(icns(pngs))
    with open(os.path.join(HERE, "linux", "tech-comper.png"), "wb") as f:
        f.write(pngs[256])
    print("wrote packaging/windows/tech-comper.ico, packaging/macos/tech-comper.icns, packaging/linux/tech-comper.png")


if __name__ == "__main__":
    sys.exit(main())
