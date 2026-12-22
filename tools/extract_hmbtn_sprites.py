#!/usr/bin/env python3
"""
Extrai sprites e paletas dos pacotes 0x0D de A_FILE.BIN (Harvest Moon: Back to Nature USA)
e calcula o hash FNV-1a 64-bit exato (texpack_key) compatível com HMBTN-ReFarmed.

Uso:
  python3 tools/extract_hmbtn_sprites.py [--out DIR] [--subfiles 0 1 7 12] [--verify-dumps DIR]
"""
import argparse
import json
import os
import re
import struct
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def texpack_key(w: int, h: int, px16: list[int]) -> int:
    k = 0xCBF29CE484222325
    mask = 0xFFFFFFFFFFFFFFFF
    k = ((k ^ (w & 0xFFFFFFFF)) * 0x100000001B3) & mask
    k = ((k ^ (h & 0xFFFFFFFF)) * 0x100000001B3) & mask
    for v in px16:
        k = ((k ^ v) * 0x100000001B3) & mask
    return k


def write_png_rgba(path: Path, w: int, h: int, rgba_bytes: bytes) -> None:
    raw = bytearray()
    stride = w * 4
    for y in range(h):
        raw.append(0)
        raw.extend(rgba_bytes[y * stride : (y + 1) * stride])

    def chunk(tag: bytes, data: bytes) -> bytes:
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    ihdr = struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)
    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(bytes(raw), 6)) + chunk(b"IEND", b"")
    path.write_bytes(png)


def bgr555_to_rgba(c: int) -> tuple[int, int, int, int]:
    if c == 0:
        return (0, 0, 0, 0)
    r = (c & 31) << 3
    g = ((c >> 5) & 31) << 3
    b = ((c >> 10) & 31) << 3
    r |= r >> 5
    g |= g >> 5
    b |= b >> 5
    return (r, g, b, 255)


def decompress_rle_rows(src: bytes, off: int, w_hw: int, h: int) -> bytes:
    row_bytes = w_hw * 2
    out = bytearray(row_bytes * h)
    pos = off
    s1 = 0
    fp = 0
    t2 = 0
    o = 0
    end = len(src)
    for _ in range(row_bytes * h):
        if s1 <= 0:
            if pos >= end:
                raise EOFError
            ctrl = src[pos]
            if ctrl >= 128:
                ctrl -= 256
            pos += 1
            if ctrl < 0:
                fp = 0
                s1 = -ctrl
            else:
                fp = 1
                if pos >= end:
                    raise EOFError
                t2 = src[pos]
                pos += 1
                s1 = ctrl
        if fp:
            out[o] = t2
        else:
            if pos >= end:
                raise EOFError
            out[o] = src[pos]
            pos += 1
        o += 1
        s1 -= 1
    return bytes(out)


def decompress_rle_cols(src: bytes, off: int, w_hw: int, h: int) -> bytes:
    """Modo flags & 8: RLE gravado coluna-a-coluna (cada coluna tem 2*h bytes = 1 halfword x h linhas)."""
    col_bytes = h * 2
    out = bytearray(w_hw * 2 * h)
    pos = off
    s1 = 0
    fp = 0
    t2 = 0
    end = len(src)
    for col in range(w_hw):
        for y in range(h):
            for b in range(2):
                if s1 <= 0:
                    if pos >= end:
                        raise EOFError
                    ctrl = src[pos]
                    if ctrl >= 128:
                        ctrl -= 256
                    pos += 1
                    if ctrl < 0:
                        fp = 0
                        s1 = -ctrl
                    else:
                        fp = 1
                        if pos >= end:
                            raise EOFError
                        t2 = src[pos]
                        pos += 1
                        s1 = ctrl
                if fp:
                    val = t2
                else:
                    if pos >= end:
                        raise EOFError
                    val = src[pos]
                    pos += 1
                out[(y * w_hw + col) * 2 + b] = val
                s1 -= 1
    return bytes(out)


def parse_0d(data: bytes, off: int):
    if off + 4 > len(data) or data[off] != 0x0D:
        return None
    count = struct.unpack_from("<H", data, off + 2)[0]
    if count == 0 or count > 200:
        return None
    p = off + 4
    entries = []
    for _ in range(count):
        if p + 12 > len(data):
            return None
        w0, vx, vy, w_hw, h = struct.unpack_from("<IHHHH", data, p)
        flags = w0 >> 24
        sz = w0 & 0x00FFFFFF
        if w_hw == 0 or h == 0 or w_hw > 1024 or h > 512 or p + 12 + sz > len(data):
            return None
        mode = flags & 0x0C
        try:
            if mode == 0:
                dec = decompress_rle_rows(data, p + 12, w_hw, h)
            elif mode == 4:
                dec = data[p + 12 : p + 12 + w_hw * 2 * h]
                if len(dec) < w_hw * 2 * h:
                    return None
            elif mode == 8:
                dec = decompress_rle_cols(data, p + 12, w_hw, h)
            else:
                return None
        except Exception:
            return None
        entries.append((flags, vx, vy, w_hw, h, dec))
        p += 12 + ((sz + 3) & ~3)
    return entries


def decode_image(flags: int, w_hw: int, h: int, raw: bytes, clut16: list[int] | None, clut256: list[int] | None):
    kind = flags & 0x03
    if kind == 0:
        # 4bpp: 4 pixels per halfword (2 pixels per byte, low nibble first)
        if not clut16:
            return None
        w = w_hw * 4
        px16 = []
        rgba = bytearray(w * h * 4)
        o = 0
        for byte in raw[: w_hw * 2 * h]:
            c0 = clut16[byte & 0x0F]
            c1 = clut16[(byte >> 4) & 0x0F]
            px16.append(c0)
            px16.append(c1)
            rgba[o : o + 4] = bgr555_to_rgba(c0)
            o += 4
            rgba[o : o + 4] = bgr555_to_rgba(c1)
            o += 4
        return w, h, px16, bytes(rgba)
    elif kind == 1:
        # 8bpp: 2 pixels per halfword (1 pixel per byte)
        if not clut256:
            return None
        w = w_hw * 2
        px16 = []
        rgba = bytearray(w * h * 4)
        o = 0
        for byte in raw[: w_hw * 2 * h]:
            c = clut256[byte]
            px16.append(c)
            rgba[o : o + 4] = bgr555_to_rgba(c)
            o += 4
        return w, h, px16, bytes(rgba)
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default=str(ROOT / "extract" / "sprites_all"))
    ap.add_argument("--subfiles", nargs="+", type=int, default=[0, 1, 7, 12])
    ap.add_argument("--verify-dumps", default=str(ROOT / "build" / "release" / "textures" / "dump"))
    ap.add_argument("--write-pngs", action="store_true", help="Escreve todos os PNGs extraídos em --out")
    args = ap.parse_args()

    a_bin = (ROOT / "extract" / "A_FILE.BIN").read_bytes()
    hdt = struct.unpack("<33I", (ROOT / "extract" / "A_FILE.HDT").read_bytes())

    dump_keys = set()
    dump_dir = Path(args.verify_dumps)
    if dump_dir.exists():
        dump_keys = {p.stem.lower() for p in dump_dir.glob("*.png")}

    out_dir = Path(args.out)
    if args.write_pngs:
        out_dir.mkdir(parents=True, exist_ok=True)

    unique_keys = {}
    matched_dumps = set()
    total_packs = 0
    total_imgs = 0

    for sf in args.subfiles:
        sf_off, sf_end = hdt[sf], hdt[sf + 1]
        sf_data = a_bin[sf_off:sf_end]
        sf_packs = 0
        sf_imgs = 0
        for m in re.finditer(b"\x0d\x10[\x01-\xc8]\x00", sf_data):
            ent = parse_0d(a_bin, sf_off + m.start())
            if not ent:
                continue
            sf_packs += 1
            total_packs += 1
            clut16 = None
            clut256 = None
            for idx, (flags, vx, vy, w_hw, h, raw) in enumerate(ent):
                kind = flags & 0x03
                if kind == 2:
                    pal = list(struct.unpack(f"<{w_hw * h}H", raw[: w_hw * 2 * h]))
                    if len(pal) <= 16:
                        clut16 = pal + [0] * (16 - len(pal))
                    else:
                        clut256 = pal + [0] * max(0, 256 - len(pal))
                elif kind in (0, 1):
                    dec = decode_image(flags, w_hw, h, raw, clut16, clut256)
                    if not dec:
                        continue
                    w, hh, px16, rgba = dec
                    key = f"{texpack_key(w, hh, px16):016x}"
                    sf_imgs += 1
                    total_imgs += 1
                    if key in dump_keys:
                        matched_dumps.add(key)
                    if key not in unique_keys:
                        unique_keys[key] = {
                            "subfile": sf,
                            "pack_off": hex(m.start()),
                            "idx": idx,
                            "w": w,
                            "h": hh,
                            "bpp": 4 if kind == 0 else 8,
                            "vx": vx,
                            "vy": vy,
                        }
                        if args.write_pngs:
                            sub_out = out_dir / f"sf{sf:02d}"
                            sub_out.mkdir(parents=True, exist_ok=True)
                            write_png_rgba(sub_out / f"{key}.png", w, hh, rgba)
        print(f"subfile {sf:2d}: {sf_packs:4d} packs, {sf_imgs:5d} images")

    print(f"TOTAL: {total_packs} packs, {total_imgs} images ({len(unique_keys)} unique hashes)")
    if dump_keys:
        print(f"VERIFY vs {len(dump_keys)} dumps: {len(matched_dumps)} exact FNV-1a hash matches!")
        if matched_dumps:
            print("  sample matches:", sorted(matched_dumps)[:10])

    if args.write_pngs:
        (out_dir / "index.json").write_text(json.dumps(unique_keys, indent=2))
        print(f"Saved PNGs + index.json to {out_dir}")


if __name__ == "__main__":
    main()
