"""Draws resources/icon.png (512): a globe on Kodi blue, the same style as the phone remote's
icon (webinterface.cefbrowser/make_icons.py). Pure Python (no PIL).
usage: python make_icon.py"""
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


def ellipse_dist(px, py, rx, ry):
    """Approximate distance from (px, py) to the ellipse x^2/rx^2 + y^2/ry^2 = 1."""
    f = (px / rx) ** 2 + (py / ry) ** 2 - 1
    g = math.hypot(2 * px / rx ** 2, 2 * py / ry ** 2)
    return abs(f) / g if g else abs(f)


def icon(size):
    s = size / 512.0
    bg, line = (23, 112, 194, 255), (245, 247, 250, 255)
    R, W = 168, 9  # globe radius and half stroke width, in 512 units

    def pixel(x, y):
        px, py = (x + 0.5) / s - 256, (y + 0.5) / s - 256  # 512 units, from the centre
        r = math.hypot(px, py)
        d = abs(r - R)  # the rim
        if r < R:
            d = min(d,
                    abs(px),                       # central meridian
                    ellipse_dist(px, py, 78, R),   # two meridians
                    abs(py),                       # equator
                    abs(abs(py) - 92))             # two parallels
        a = 1 - min(1.0, max(0.0, (d - W) * s + 0.5))
        return mix(bg, line, a) if a > 0 else bg

    return pixel


png(os.path.join(HERE, "resources", "icon.png"), 512, icon(512))
print("wrote resources/icon.png")
