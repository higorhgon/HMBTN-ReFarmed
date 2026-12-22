#!/usr/bin/env python3
"""The program's icon and HOME menu banner, made from the player's own disc (they are the game's art, so they
are never in the repository): the cow's head of the game's balloons, and the title screen's logo.
From Nerqs/HMBTN-ReFarmed-3ds (3ds/make_art.py, MIT, (c) 2026 Gabriel Bigardi); here it writes into
runtime/3ds/cia/, where the Makefile takes the icon from, and keeps this port's own banner.wav.

usage: python3 tools/make_art_3ds.py [EXTRACT_DIR [OUT_DIR]]   (extract-pt, runtime/3ds/cia)
       -> icon.png (48 x 48), banner.png (256 x 128)
"""
import os, struct, sys, zlib

COMMON_PACK = 0x263DC           # in A_FILE.BIN, as in ui_art.c
COW = (882, 17, 6, 24)          # where it goes in VRAM: x, y, halfwords, rows
TITLE_PACK = 0x2D1C
LOGO = (576, 256, 128, 136)     # the title screen's logo, 8-bit


def unpack(b, p):
    """a packed-image list at p -> [(x, y, halfwords, rows, bytes)]; the same format as unpack() in ui_art.c"""
    out = []
    n, = struct.unpack_from('<H', b, p + 2)
    p += 4
    for _ in range(n):
        size, x, y, w, h = struct.unpack_from('<IHHHH', b, p)
        flags, size, q = size >> 24, size & 0xFFFFFF, p + 12
        end, total, raw = q + size, w * 2 * h, bytearray()
        p = q + (size + 3 & ~3)
        if flags & 4:
            raw += b[q:q + total]
        while len(raw) < total and q < end and not flags & 4:
            c = b[q]
            if c < 128:
                raw += b[q + 1:q + 2] * c
                q += 2
            else:
                raw += b[q + 1:q + 257 - c]
                q += 257 - c
        raw = bytes(raw[:total]).ljust(total, b'\0')
        if flags & 8:                                           # stored column by column
            o = bytearray(total)
            for i, v in enumerate(raw):
                o[i % h * w * 2 + i // h] = v
            raw = bytes(o)
        out.append((x, y, w, h, raw))
    return out


def picture(item, palette):
    """-> rows of (r, g, b, a)"""
    _, _, w, h, raw = item
    pal = []
    for c in struct.unpack('<%dH' % (len(palette) // 2), palette):
        pal.append(tuple((c >> s & 31) * 255 // 31 for s in (0, 5, 10)) + (255,) if c else (0, 0, 0, 0))
    dots = raw if len(pal) >= 256 else [v >> s & 15 for v in raw for s in (0, 4)]
    wide = len(dots) // h
    return [[pal[v] for v in dots[y * wide:(y + 1) * wide]] for y in range(h)]


def crop(px):
    rows = [y for y, r in enumerate(px) if any(c[3] for c in r)]
    cols = [x for x in range(len(px[0])) if any(r[x][3] for r in px)]
    return [r[cols[0]:cols[-1] + 1] for r in px[rows[0]:rows[-1] + 1]]


def scale(px, n):
    return [[c for c in r for _ in range(n)] for r in px for _ in range(n)]


def paste(to, px, x0, y0):
    for y, r in enumerate(px):
        for x, c in enumerate(r):
            if c[3] and 0 <= y0 + y < len(to) and 0 <= x0 + x < len(to[0]):
                to[y0 + y][x0 + x] = c


def outline(px, n, colour):
    """px with a border of n dots round its shape"""
    h, w = len(px), len(px[0])
    out = [[(0, 0, 0, 0)] * (w + 2 * n) for _ in range(h + 2 * n)]
    for y in range(h):
        for x in range(w):
            if px[y][x][3]:
                for j in range(-n, n + 1):
                    for i in range(-n, n + 1):
                        if i * i + j * j <= n * n + 1:
                            out[y + n + j][x + n + i] = colour
    paste(out, px, n, n)
    return out


def write_png(path, px):
    raw = b''.join(b'\0' + bytes(v for c in r for v in c) for r in px)
    chunk = lambda t, d: struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d))
    with open(path, 'wb') as f:
        f.write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', len(px[0]), len(px), 8, 6, 0, 0, 0)) +
                chunk(b'IDAT', zlib.compress(raw, 9)) + chunk(b'IEND', b''))


def find_cow(b):
    palette = None
    for it in unpack(b, COMMON_PACK):
        if it[3] == 1 and it[2] == 16:
            palette = it[4]
        elif it[:4] == COW:
            return crop(picture(it, palette))
    sys.exit("make_art: the cow's picture is not where it should be")


def find_logo(b):
    palette = None
    for it in unpack(b, TITLE_PACK):
        if it[3] == 1 and it[2] >= 16:
            palette = it[4][:512].ljust(512, b'\0')
        elif it[:4] == LOGO:
            return crop(picture(it, palette))
    sys.exit("make_art: the title's logo is not where it should be")


def icon(cow):
    """the head at twice its size on a field and a sky"""
    px = [[((150, 214, 250, 255) if y < 30 else (124, 196, 72, 255)) for _ in range(48)] for y in range(48)]
    for y in range(48):
        for x in range(48):
            if min(x, y, 47 - x, 47 - y) < 2:
                px[y][x] = (92, 58, 30, 255)
    big = outline(scale(cow, 2), 1, (255, 255, 255, 255))
    paste(px, big, (48 - len(big[0])) // 2, (48 - len(big)) // 2)
    return px


def banner(logo):
    px = [[(0, 0, 0, 0)] * 256 for _ in range(128)]
    paste(px, logo, (256 - len(logo[0])) // 2, (128 - len(logo)) // 2)
    return px


def main():
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    extract = sys.argv[1] if len(sys.argv) > 1 else os.path.join(root, 'extract-pt')
    out = sys.argv[2] if len(sys.argv) > 2 else os.path.join(root, 'runtime', '3ds', 'cia')
    with open(os.path.join(extract, 'A_FILE.BIN'), 'rb') as f:
        b = f.read()
    cow, logo = find_cow(b), find_logo(b)
    os.makedirs(out, exist_ok=True)
    write_png(os.path.join(out, 'icon.png'), icon(cow))
    write_png(os.path.join(out, 'banner.png'), banner(logo))
    wav = os.path.join(out, 'banner.wav')
    if not os.path.exists(wav):                                 # the banner needs a sound: half a second of silence
        data = bytes(22050 * 2)
        with open(wav, 'wb') as f:
            f.write(b'RIFF' + struct.pack('<I', 36 + len(data)) + b'WAVEfmt ' +
                    struct.pack('<IHHIIHH', 16, 1, 2, 22050, 22050 * 4, 4, 16) + b'data' + struct.pack('<I', len(data)) + data)


if __name__ == '__main__':
    main()
