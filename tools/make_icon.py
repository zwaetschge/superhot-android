#!/usr/bin/env python3
"""Generate an original geometric red-crystal-on-white launcher icon (zero game assets)."""
import math
import os
import struct
import zlib

OUT_ROOT = os.path.join(os.path.dirname(__file__), "..", "android", "app", "src", "main", "res")
SIZES = {
    "mipmap-mdpi": 48,
    "mipmap-hdpi": 72,
    "mipmap-xhdpi": 96,
    "mipmap-xxhdpi": 144,
    "mipmap-xxxhdpi": 192,
}


def write_png(path: str, w: int, h: int, rgba: bytes) -> None:
    def chunk(tag: bytes, data: bytes) -> bytes:
        crc = zlib.crc32(tag + data) & 0xFFFFFFFF
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", crc)

    raw = bytearray()
    row_bytes = w * 4
    for y in range(h):
        raw.append(0)
        raw.extend(rgba[y * row_bytes : (y + 1) * row_bytes])
    png = b"\x89PNG\r\n\x1a\n"
    png += chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(bytes(raw), 9))
    png += chunk(b"IEND", b"")
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(png)


def render_icon(size: int) -> bytes:
    buf = bytearray(size * size * 4)
    cx = cy = (size - 1) * 0.5
    r_bg = size * 0.46
    for y in range(size):
        for x in range(size):
            nx = (x - cx) / (size * 0.5)
            ny = (y - cy) / (size * 0.5)
            # Rounded square mask
            ax, ay = abs(nx), abs(ny)
            d_box = max(ax - 0.72, 0.0) ** 2 + max(ay - 0.72, 0.0) ** 2
            alpha = 255
            if d_box > 0.22 * 0.22:
                edge = (math.sqrt(d_box) - 0.22) * size * 0.5
                alpha = max(0, min(255, int(255 * (1.0 - edge))))
            if alpha == 0:
                continue

            # Crisp off-white studio backdrop with subtle angular facets
            shade = 246 - int(14 * (0.5 * nx + 0.5 * ny + 1.0) * 0.5)
            cr, cg, cb = shade, shade, shade + 2 if shade < 253 else 255

            # Sharp faceted crimson crystal diamond in center
            # Facet test: diamond |nx|*1.15 + |ny|*0.88 < 0.62
            dist = abs(nx) * 1.15 + abs(ny) * 0.88
            if dist < 0.62:
                # 4 low-poly crystal facets for crisp geometric shading
                if nx < 0 and ny < 0:
                    cr, cg, cb = 235, 36, 36
                elif nx >= 0 and ny < 0:
                    cr, cg, cb = 198, 18, 22
                elif nx < 0 and ny >= 0:
                    cr, cg, cb = 172, 12, 18
                else:
                    cr, cg, cb = 128, 8, 14
                # Inner bright shard highlight
                if abs(nx) * 1.6 + abs(ny) * 1.25 < 0.34:
                    if nx < 0:
                        cr, cg, cb = 255, 72, 68
                    else:
                        cr, cg, cb = 220, 26, 30
            elif dist < 0.67:
                # Crisp dark hairline outline
                cr, cg, cb = 30, 30, 34

            idx = (y * size + x) * 4
            buf[idx] = cr
            buf[idx + 1] = cg
            buf[idx + 2] = cb
            buf[idx + 3] = alpha
    return bytes(buf)


if __name__ == "__main__":
    for folder, sz in SIZES.items():
        p = os.path.join(OUT_ROOT, folder, "ic_launcher.png")
        write_png(p, sz, sz, render_icon(sz))
    print("Generated launcher icons in", OUT_ROOT)
