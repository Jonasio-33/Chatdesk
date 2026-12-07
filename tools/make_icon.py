"""Generate src/app.ico (rounded chat bubble) with no external dependencies."""
import os
import struct
import math

OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "src", "app.ico")

SS = 4  # supersampling per axis

BG_TOP = (79, 70, 229)     # indigo  #4F46E5
BG_BOT = (124, 58, 237)    # violet  #7C3AED
INK = (255, 255, 255)


def lerp(a, b, t):
    return a + (b - a) * t


def inside_round_rect(px, py, x0, y0, x1, y1, r):
    if px < x0 or px > x1 or py < y0 or py > y1:
        return False
    cx = min(max(px, x0 + r), x1 - r)
    cy = min(max(py, y0 + r), y1 - r)
    dx, dy = px - cx, py - cy
    return dx * dx + dy * dy <= r * r + 1e-9


def inside_bubble(px, py, s):
    """Rounded rectangle bubble with a small tail on the lower left."""
    x0, y0 = s * 0.17, s * 0.20
    x1, y1 = s * 0.83, s * 0.64
    r = s * 0.16
    if inside_round_rect(px, py, x0, y0, x1, y1, r):
        return True
    # tail: triangle under the left part of the bubble
    tx, ty = s * 0.29, s * 0.62
    ax, ay = s * 0.17, s * 0.62
    bx, by = s * 0.30, s * 0.79
    d1 = (px - bx) * (ay - by) - (py - by) * (ax - bx)
    d2 = (px - ax) * (ty - ay) - (py - ay) * (tx - ax)
    d3 = (px - tx) * (by - ty) - (py - ty) * (bx - tx)
    neg = (d1 < 0) or (d2 < 0) or (d3 < 0)
    pos = (d1 > 0) or (d2 > 0) or (d3 > 0)
    return not (neg and pos)


def dot(px, py, cx, cy, r):
    return (px - cx) ** 2 + (py - cy) ** 2 <= r * r


def render(size):
    px = bytearray()
    rows = []
    for y in range(size):
        row = bytearray()
        for x in range(size):
            acc_r = acc_g = acc_b = acc_a = 0.0
            for sy in range(SS):
                for sx in range(SS):
                    fx = x + (sx + 0.5) / SS
                    fy = y + (sy + 0.5) / SS
                    if not inside_round_rect(fx, fy, 0, 0, size, size, size * 0.23):
                        continue
                    t = fy / size
                    r = lerp(BG_TOP[0], BG_BOT[0], t)
                    g = lerp(BG_TOP[1], BG_BOT[1], t)
                    b = lerp(BG_TOP[2], BG_BOT[2], t)
                    if inside_bubble(fx, fy, size) and not (
                        dot(fx, fy, size * 0.35, size * 0.42, size * 0.048)
                        or dot(fx, fy, size * 0.50, size * 0.42, size * 0.048)
                        or dot(fx, fy, size * 0.65, size * 0.42, size * 0.048)
                    ):
                        r, g, b = INK
                    acc_r += r
                    acc_g += g
                    acc_b += b
                    acc_a += 1.0
            n = SS * SS
            a = acc_a / n
            if a <= 0:
                row += bytes((0, 0, 0, 0))
            else:
                row += bytes((
                    int(round(acc_b / acc_a)),
                    int(round(acc_g / acc_a)),
                    int(round(acc_r / acc_a)),
                    int(round(a * 255)),
                ))
        rows.append(row)

    # BMP entries are bottom-up
    for row in reversed(rows):
        px += row
    # AND mask: fully transparent pixels marked, rows padded to 32 bits
    mask_row = ((size + 31) // 32) * 4
    mask = bytes(mask_row * size)
    header = struct.pack("<IiiHHIIiiII", 40, size, size * 2, 1, 32, 0, len(px), 0, 0, 0, 0)
    return header + px + mask


def main():
    sizes = [16, 24, 32, 48, 64, 128, 256]
    images = [(s, render(s)) for s in sizes]
    offset = 6 + 16 * len(images)
    dir_entries = b""
    blob = b""
    for s, data in images:
        w = 0 if s >= 256 else s
        dir_entries += struct.pack("<BBBBHHII", w, w, 0, 0, 1, 32, len(data), offset + len(blob))
        blob += data
    ico = struct.pack("<HHH", 0, 1, len(images)) + dir_entries + blob
    with open(OUT, "wb") as f:
        f.write(ico)
    print("wrote", os.path.normpath(OUT), len(ico), "bytes")


if __name__ == "__main__":
    main()
