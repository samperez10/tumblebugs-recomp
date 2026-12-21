#!/usr/bin/env python3
"""Extract the highest-resolution RT_ICON from Tumblebugs.exe into Android mipmap PNGs.

Supports 32bpp, 24bpp, 8bpp, and 4bpp Windows DIB icons (plus embedded PNG icons)
using only pefile + Python stdlib (no Pillow required). Also supports `--fallback`
to generate a clean programmatic Tumblebugs-themed fallback icon.
"""

from __future__ import annotations

import argparse
import math
import os
import struct
import zlib

MIPMAP_SIZES = [
    ("mipmap-mdpi", 48),
    ("mipmap-hdpi", 72),
    ("mipmap-xhdpi", 96),
    ("mipmap-xxhdpi", 144),
    ("mipmap-xxxhdpi", 192),
]


def encode_png_rgba(width: int, height: int, rgba: bytes) -> bytes:
    def chunk(tag: bytes, data: bytes) -> bytes:
        return (
            struct.pack(">I", len(data))
            + tag
            + data
            + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)
        )

    raw = bytearray()
    stride = width * 4
    for y in range(height):
        raw.append(0)
        raw.extend(rgba[y * stride : (y + 1) * stride])

    ihdr = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    return (
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", ihdr)
        + chunk(b"IDAT", zlib.compress(bytes(raw), 9))
        + chunk(b"IEND", b"")
    )


def resize_rgba_bilinear(src: bytes, sw: int, sh: int, dw: int, dh: int) -> bytes:
    if sw == dw and sh == dh:
        return src
    out = bytearray(dw * dh * 4)

    def sample(x: int, y: int):
        x = max(0, min(sw - 1, x))
        y = max(0, min(sh - 1, y))
        i = (y * sw + x) * 4
        r, g, b, a = src[i], src[i + 1], src[i + 2], src[i + 3]
        af = a / 255.0
        return r * af, g * af, b * af, a

    for dy in range(dh):
        fy = (dy + 0.5) * sh / dh - 0.5
        y0 = int(math.floor(fy))
        wy = fy - y0
        y1 = y0 + 1
        for dx in range(dw):
            fx = (dx + 0.5) * sw / dw - 0.5
            x0 = int(math.floor(fx))
            wx = fx - x0
            x1 = x0 + 1

            p00 = sample(x0, y0)
            p10 = sample(x1, y0)
            p01 = sample(x0, y1)
            p11 = sample(x1, y1)

            w00 = (1.0 - wx) * (1.0 - wy)
            w10 = wx * (1.0 - wy)
            w01 = (1.0 - wx) * wy
            w11 = wx * wy

            pr = p00[0] * w00 + p10[0] * w10 + p01[0] * w01 + p11[0] * w11
            pg = p00[1] * w00 + p10[1] * w10 + p01[1] * w01 + p11[1] * w11
            pb = p00[2] * w00 + p10[2] * w10 + p01[2] * w01 + p11[2] * w11
            a = p00[3] * w00 + p10[3] * w10 + p01[3] * w01 + p11[3] * w11

            ai = max(0, min(255, int(round(a))))
            if ai > 0:
                af = a / 255.0
                ri = max(0, min(255, int(round(pr / af))))
                gi = max(0, min(255, int(round(pg / af))))
                bi = max(0, min(255, int(round(pb / af))))
            else:
                ri = gi = bi = 0

            oi = (dy * dw + dx) * 4
            out[oi] = ri
            out[oi + 1] = gi
            out[oi + 2] = bi
            out[oi + 3] = ai
    return bytes(out)


def decode_ico_dib(raw: bytes):
    hdr_size, w, h2, _planes, bpp, _comp, _imgsz, _xppm, _yppm, clr_used = struct.unpack_from(
        "<IiiHHIIiiI", raw, 0
    )
    h = abs(h2) // 2
    if w <= 0 or h <= 0:
        raise ValueError(f"Invalid DIB dimensions: {w}x{h2}")

    pal_count = 0
    if bpp <= 8:
        pal_count = clr_used if clr_used > 0 else (1 << bpp)
    pal_off = hdr_size
    xor_off = pal_off + pal_count * 4
    xor_stride = ((w * bpp + 31) // 32) * 4
    and_off = xor_off + xor_stride * h
    and_stride = ((w + 31) // 32) * 4

    has_alpha = False
    if bpp == 32:
        has_alpha = any(raw[xor_off + row * xor_stride + x * 4 + 3] != 0
                        for row in range(h) for x in range(w))

    rgba = bytearray(w * h * 4)
    for y in range(h):
        src_row = (h - 1 - y) if h2 > 0 else y
        for x in range(w):
            a = 255
            if bpp == 32:
                si = xor_off + src_row * xor_stride + x * 4
                b, g, r, a = raw[si], raw[si + 1], raw[si + 2], raw[si + 3]
            elif bpp == 24:
                si = xor_off + src_row * xor_stride + x * 3
                b, g, r = raw[si], raw[si + 1], raw[si + 2]
            elif bpp == 8:
                idx = raw[xor_off + src_row * xor_stride + x]
                pi = pal_off + idx * 4
                b, g, r = raw[pi], raw[pi + 1], raw[pi + 2]
            elif bpp == 4:
                byte = raw[xor_off + src_row * xor_stride + (x // 2)]
                idx = (byte >> 4) if (x % 2 == 0) else (byte & 0x0F)
                pi = pal_off + idx * 4
                b, g, r = raw[pi], raw[pi + 1], raw[pi + 2]
            else:
                raise ValueError(f"Unsupported icon bpp: {bpp}")

            if not has_alpha and and_off + src_row * and_stride + (x // 8) < len(raw):
                mask_byte = raw[and_off + src_row * and_stride + (x // 8)]
                if (mask_byte & (0x80 >> (x % 8))) != 0:
                    a = 0

            di = (y * w + x) * 4
            rgba[di] = r
            rgba[di + 1] = g
            rgba[di + 2] = b
            rgba[di + 3] = a
    return w, h, bytes(rgba)


def extract_best_icon_from_pe(pe_path: str):
    import pefile

    pe = pefile.PE(pe_path, fast_load=False)
    best = None
    for entry in getattr(pe, "DIRECTORY_ENTRY_RESOURCE", None).entries:
        if entry.id != 3:  # RT_ICON
            continue
        for item in entry.directory.entries:
            data_struct = item.directory.entries[0].data.struct
            raw = pe.get_data(data_struct.OffsetToData, data_struct.Size)
            if len(raw) < 40 or raw[:8] == b"\x89PNG\r\n\x1a\n":
                continue
            _hdr, w, h2, _planes, bpp = struct.unpack_from("<IiiHH", raw, 0)
            if bpp in (4, 8, 24, 32) and w > 0 and abs(h2) >= 2:
                score = (bpp, w * (abs(h2) // 2))
                if best is None or score > best[0]:
                    best = (score, raw)
    if best is None:
        raise RuntimeError(f"No supported RT_ICON found in {pe_path}")
    return decode_ico_dib(best[1])


def generate_fallback_icon(size: int = 192) -> bytes:
    """Clean programmatic garden ladybug fallback icon (no copyrighted art)."""
    rgba = bytearray(size * size * 4)
    cx = cy = (size - 1) / 2.0
    rad = size * 0.44
    for y in range(size):
        for x in range(size):
            dx = (x - cx) / rad
            dy = (y - cy) / rad
            d = math.hypot(dx, dy)
            i = (y * size + x) * 4
            if d > 1.0:
                continue
            # Warm leaf-green medallion with scarlet beetle shell + spots
            if d > 0.86:
                r, g, b = 34, 92, 48
            elif dy < -0.35 and d < 0.78:
                r, g, b = 38, 34, 42  # head
            else:
                r, g, b = 216, 48, 38  # shell
                if abs(dx) < 0.045 and dy > -0.35:
                    r, g, b = 34, 24, 28
                for sx, sy in ((-0.36, -0.05), (0.36, -0.05), (-0.28, 0.34), (0.28, 0.34)):
                    if math.hypot(dx - sx, dy - sy) < 0.14:
                        r, g, b = 30, 26, 30
            alpha = 255 if d < 0.95 else int(max(0.0, (1.0 - d) / 0.05) * 255)
            rgba[i : i + 4] = bytes((r, g, b, alpha))
    return bytes(rgba)


def write_mipmaps(out_dir: str, sw: int, sh: int, rgba: bytes, sizes=MIPMAP_SIZES):
    for folder, sz in sizes:
        dst_dir = os.path.join(out_dir, folder)
        os.makedirs(dst_dir, exist_ok=True)
        scaled = resize_rgba_bilinear(rgba, sw, sh, sz, sz)
        png = encode_png_rgba(sz, sz, scaled)
        out_path = os.path.join(dst_dir, "ic_launcher.png")
        with open(out_path, "wb") as f:
            f.write(png)
        print(f"wrote {out_path} ({sz}x{sz}, {len(png)} B)")


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("exe", nargs="?", help="Path to Tumblebugs.exe")
    ap.add_argument("-o", "--out", required=True, help="Output Android res directory")
    ap.add_argument("--fallback", action="store_true", help="Generate clean fallback icon only")
    args = ap.parse_args()

    if args.fallback:
        rgba = generate_fallback_icon(192)
        write_mipmaps(args.out, 192, 192, rgba)
        return

    if not args.exe:
        ap.error("exe path is required unless --fallback is set")

    w, h, rgba = extract_best_icon_from_pe(args.exe)
    print(f"Extracted {w}x{h} icon from {args.exe}")
    write_mipmaps(args.out, w, h, rgba)


if __name__ == "__main__":
    main()
