"""Draws icon.png (512) and icon-192.png: the browser's pointer ring over a page, on Kodi blue.
Pure Python (no PIL). usage: python make_icons.py"""
import math, os, struct, zlib

HERE = os.path.dirname(os.path.abspath(__file__))


def png(path, size, pixel):
    rows = b"".join(b"\0" + b"".join(bytes(pixel(x, y)) for x in range(size)) for y in range(size))
    chunk = lambda t, d: struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & 0xFFFFFFFF)
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", size, size, 8, 6, 0, 0, 0))
                + chunk(b"IDAT", zlib.compress(rows, 9)) + chunk(b"IEND", b""))


def mix(a, b, t):
    return tuple(round(a[i] + (b[i] - a[i]) * t) for i in range(4))


def icon(size):
    s = size / 512.0
    bg, page, bar, ring = (23, 112, 194, 255), (245, 247, 250, 255), (205, 212, 222, 255), (20, 22, 26, 255)

    def pixel(x, y):
        px, py = (x + 0.5) / s, (y + 0.5) / s  # in 512 units
        c = bg
        # page: rounded rect 96..416 x 120..392, with an address bar
        dx, dy = max(96 + 24 - px, 0, px - (416 - 24)), max(120 + 24 - py, 0, py - (392 - 24))
        d = math.hypot(dx, dy) - 24
        if d < 1:
            c = mix(page, c, max(0.0, d))
            if 120 <= py <= 168 and 96 <= px <= 416:
                c = bar if d < 0 else c
        # pointer ring at the lower right
        r = math.hypot(px - 330, py - 318)
        a = 1 - min(1.0, max(0.0, abs(r - 44) - 13))
        if a > 0:
            c = mix(c, ring, a)
        return c

    return pixel


png(os.path.join(HERE, "icon.png"), 512, icon(512))
png(os.path.join(HERE, "icon-192.png"), 192, icon(192))
print("wrote icon.png, icon-192.png")
