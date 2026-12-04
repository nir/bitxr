"""Draws src/ui/oxring.ico: the binocular mask as the settings app shows it
(yellow 2x2 background, green 1x2 rings, dark 1x1 centres stretched towards
the nose). Standard library only. Run: python tools/make_icon.py"""
import math
import os
import struct
import zlib

YELLOW = (236, 206, 60)
GREEN = (70, 186, 92)
DARK = (70, 74, 72)
CREAM = (250, 248, 240)
SIZES = [16, 20, 24, 32, 40, 48, 64, 256]
SS = 4  # supersampling per axis


def colour_at(x, y, n):
    """Colour and coverage (0/1) of a sample at (x, y) in an n x n icon."""
    rr = 0.2 * n  # corner radius of the rounded square
    qx, qy = min(x, n - x), min(y, n - y)
    if qx < rr and qy < rr and math.hypot(rr - qx, rr - qy) > rr:
        return None
    if n >= 32 and abs(x - n / 2) < n * 0.012:
        return CREAM  # the gap between the eyes, as in the preview
    eye = 0 if x < n / 2 else 1
    cx = n * (0.29 if eye == 0 else 0.71)
    cy = n * 0.5
    s = 1 if eye == 0 else -1  # +: towards the nose
    margin = n * 0.035
    a = s * (x - cx)
    a -= min(max(a, 0.0), margin)
    r = math.hypot(a, y - cy)
    if r < n * 0.13:
        return DARK
    if r < n * 0.215:
        return GREEN
    return YELLOW


def render(n):
    rows = []
    for py in range(n):
        row = bytearray()
        for px in range(n):
            acc = [0, 0, 0]
            cov = 0
            for j in range(SS):
                for i in range(SS):
                    c = colour_at(px + (i + 0.5) / SS, py + (j + 0.5) / SS, n)
                    if c:
                        cov += 1
                        for k in range(3):
                            acc[k] += c[k]
            if cov:
                row += bytes([acc[0] // cov, acc[1] // cov, acc[2] // cov, 255 * cov // (SS * SS)])
            else:
                row += b"\0\0\0\0"
        rows.append(bytes(row))
    return rows


def png(rows, n):
    raw = b"".join(b"\0" + r for r in rows)

    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", n, n, 8, 6, 0, 0, 0)) +
            chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b""))


def main():
    images = [png(render(n), n) for n in SIZES]
    header = struct.pack("<HHH", 0, 1, len(images))
    offset = 6 + 16 * len(images)
    entries = b""
    for n, data in zip(SIZES, images):
        entries += struct.pack("<BBBBHHII", n % 256, n % 256, 0, 0, 1, 32, len(data), offset)
        offset += len(data)
    out = os.path.join(os.path.dirname(__file__), "..", "src", "ui", "oxring.ico")
    with open(out, "wb") as f:
        f.write(header + entries + b"".join(images))
    preview = os.path.join(os.path.dirname(__file__), "..", "build", "icon_preview.png")
    os.makedirs(os.path.dirname(preview), exist_ok=True)
    with open(preview, "wb") as f:
        f.write(images[-1])
    print("wrote", os.path.normpath(out))


if __name__ == "__main__":
    main()
