"""d20_spin_hd.tga: ONE upright 256px die for the roll reveal's spin.

The reveal used to page through d20_spin.tga, sixteen 128px frames that are
nothing but this same die rotated in 22.5 degree steps (build_art.py, step 4).
Stepping 22.5 degrees at a time is what made the spin judder, worst at the end
where the ease-out slows it to a few frames a second, and 128px drawn at 205
blurred it. The addon now turns this single frame continuously with a rotated
SetTexCoord quad (rvFX.Spin), which is smooth at any frame rate.

A rotated quad samples outside 0..1 at its corners and the client clamps those
to the edge pixels, so the outermost ring of pixels is forced transparent.

Pure Python (zlib only), so it runs without Pillow:
    python3 build_spin_hd.py
Source: mystery_die_rare.png (8-bit RGBA, non-interlaced), as build_art.py.
"""
import os, struct, zlib, io

SRC = os.path.dirname(os.path.abspath(__file__))
ART = os.path.join(SRC, os.pardir, "ClasslessWildcard")
SIZE = 256


def read_png_rgba(path):
    data = open(path, "rb").read()
    assert data[:8] == b"\x89PNG\r\n\x1a\n"
    pos, idat = 8, b""
    while pos < len(data):
        n, kind = struct.unpack(">I4s", data[pos:pos + 8])
        body = data[pos + 8:pos + 8 + n]
        if kind == b"IHDR":
            w, h, depth, ctype, _, _, interlace = struct.unpack(">IIBBBBB", body)
            assert depth == 8 and ctype == 6 and interlace == 0, "needs 8-bit RGBA, non-interlaced"
        elif kind == b"IDAT":
            idat += body
        pos += 12 + n
    raw = zlib.decompress(idat)
    stride, bpp = w * 4, 4
    out, prev, i = [], bytearray(stride), 0
    for _ in range(h):
        f = raw[i]; line = bytearray(raw[i + 1:i + 1 + stride]); i += 1 + stride
        for x in range(stride):
            a = line[x - bpp] if x >= bpp else 0
            b = prev[x]
            c = prev[x - bpp] if x >= bpp else 0
            if f == 1: line[x] = (line[x] + a) & 255
            elif f == 2: line[x] = (line[x] + b) & 255
            elif f == 3: line[x] = (line[x] + ((a + b) >> 1)) & 255
            elif f == 4:
                p = a + b - c; pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                line[x] = (line[x] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        out.append(bytes(line)); prev = line
    return w, h, out


def main():
    w, h, rows = read_png_rgba(os.path.join(SRC, "mystery_die_rare.png"))
    # square_trim: crop to the alpha bounds, centre on a square
    xs = [x for row in rows for x in range(w) if row[x * 4 + 3]]
    x0, x1 = min(xs), max(xs) + 1
    ys = [y for y in range(h) if any(rows[y][x * 4 + 3] for x in range(w))]
    y0, y1 = min(ys), max(ys) + 1
    side = max(x1 - x0, y1 - y0)
    ox, oy = x0 - (side - (x1 - x0)) // 2, y0 - (side - (y1 - y0)) // 2

    def px(x, y):
        x += ox; y += oy
        if 0 <= x < w and 0 <= y < h:
            r = rows[y]; k = x * 4
            return r[k], r[k + 1], r[k + 2], r[k + 3]
        return 0, 0, 0, 0

    # area-average downscale, premultiplied so edges do not pick up black
    scale = side / SIZE
    img = []
    for ty in range(SIZE):
        sy0, sy1 = int(ty * scale), max(int(ty * scale) + 1, int((ty + 1) * scale))
        line = []
        for tx in range(SIZE):
            sx0, sx1 = int(tx * scale), max(int(tx * scale) + 1, int((tx + 1) * scale))
            r = g = b = a = 0; n = 0
            for y in range(sy0, sy1):
                for x in range(sx0, sx1):
                    pr, pg, pb, pa = px(x, y)
                    r += pr * pa; g += pg * pa; b += pb * pa; a += pa; n += 1
            if a == 0 or tx in (0, SIZE - 1) or ty in (0, SIZE - 1):
                line.append((0, 0, 0, 0))
            else:
                line.append((r // a, g // a, b // a, a // n))
        img.append(line)

    hdr = bytes([0, 0, 2, 0, 0, 0, 0, 0]) + struct.pack("<HHHH", 0, 0, SIZE, SIZE) + bytes([32, 0x08])
    body = bytearray()
    for y in range(SIZE - 1, -1, -1):          # bottom-up, BGRA, like build_art.py
        for r, g, b, a in img[y]:
            body += bytes((b, g, r, a))
    io.open(os.path.join(ART, "d20_spin_hd.tga"), "wb").write(hdr + bytes(body))
    print("wrote d20_spin_hd.tga %dx%d" % (SIZE, SIZE))


if __name__ == "__main__":
    main()
