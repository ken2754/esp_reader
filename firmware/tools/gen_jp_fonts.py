#!/usr/bin/env python3
"""
Generate 1bpp Japanese bitmap font pack (jp_fonts.bin) in EPDF v1 format
for the epaper-news-reader ESP32-S3 firmware's `fonts` partition (0x310000).

Generates the 2 MVP font sizes expected by `font_renderer.c`:
  - jp_16_reg : 16px Regular (FONT_ID_SMALL)
  - jp_24_reg : 24px Regular (FONT_ID_LARGE)

Binary format ("EPDF" v1, little-endian, 4-byte aligned):
  Header (8 bytes):
    magic[4]      = "EPDF"
    version       = uint16 (1)
    font_count    = uint16 (2)
  Font entry table (36 bytes * font_count):
    name[16]      (null-padded ASCII: "jp_16_reg", "jp_24_reg")
    line_height   (uint8)
    ascent        (uint8)
    descent       (uint8)
    reserved      (uint8)
    glyph_count   (uint32)
    glyphs_offset (uint32, from file start)
    bitmap_offset (uint32, from file start)
    bitmap_size   (uint32)
  Glyph table (sorted ascending by codepoint, 16 bytes each):
    codepoint     (uint32)
    bitmap_offset (uint32, relative to font entry's bitmap_offset)
    width         (uint8)
    height        (uint8)
    x_offset      (int8)
    y_offset      (int8)
    x_advance     (uint8)
    reserved[3]   (uint8[3])
"""

import argparse
import os
import struct
from PIL import Image, ImageDraw, ImageFont

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
FIRMWARE_DIR = os.path.abspath(os.path.join(SCRIPT_DIR, ".."))
DEFAULT_OUT = os.path.join(FIRMWARE_DIR, "build", "jp_fonts.bin")

FONT_MAX_GLYPH_BYTES = 128  # Matches FONT_MAX_GLYPH_BYTES in font_renderer.h

FONT_REG_CANDIDATES = [
    "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
    "/usr/share/fonts/truetype/noto/NotoSansCJK-Regular.ttc",
    "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc",
    "/System/Library/Fonts/ヒラギノ角ゴシック W3.ttc",
]


def pick_font(candidates):
    for path in candidates:
        if os.path.exists(path):
            return path
    raise FileNotFoundError(
        "NotoSansCJK-Regular.ttc not found. Install fonts-noto-cjk or pass --font /path/to/font.ttc"
    )


def collect_codepoints():
    cps = set()

    # Printable ASCII (U+0020..U+007E)
    for c in range(0x20, 0x7F):
        cps.add(c)

    # Common punctuation & UI symbols (including Star icons ★/☆)
    extra = [
        0x00A5,  # Yen sign
        0x00B0,  # Degree
        0x00D7,  # Multiplication
        0x00F7,  # Division
        0x2010, 0x2013, 0x2014, 0x2015,  # Hyphens / dashes
        0x2018, 0x2019, 0x201C, 0x201D,  # Curly quotes
        0x2022,  # Bullet
        0x2026,  # Horizontal ellipsis
        0x203B,  # Reference mark
        0x2212,  # Minus sign
        0x2605, 0x2606,  # Stars (★ / ☆)
        0x2610, 0x2611,  # Checkboxes
        0x2713, 0x2714,  # Checkmarks
        0x3000,  # Ideographic space
        0xFF5E,  # Fullwidth tilde
    ]
    cps.update(extra)

    # Halfwidth Katakana (U+FF61..U+FF9F)
    for c in range(0xFF61, 0xFFA0):
        cps.add(c)

    # JIS X 0208 via EUC-JP (Kana, Japanese punctuation, JIS Level 1 & 2 Kanji)
    for b1 in range(0xA1, 0xFF):
        for b2 in range(0xA1, 0xFF):
            try:
                ch = bytes([b1, b2]).decode("euc_jp")
                if len(ch) == 1:
                    cps.add(ord(ch))
            except UnicodeDecodeError:
                pass

    # CP932 extensions (circled numbers, NEC special chars, common news symbols)
    for lead in (0x87, 0xED, 0xEE, 0xFA, 0xFB, 0xFC):
        for trail in range(0x40, 0xFD):
            if trail == 0x7F:
                continue
            try:
                ch = bytes([lead, trail]).decode("cp932")
                if len(ch) == 1:
                    cps.add(ord(ch))
            except UnicodeDecodeError:
                pass

    return sorted(cps)


def rasterize_font(ttf_path: str, size_px: int, font_index: int, codepoints):
    font = ImageFont.truetype(ttf_path, size_px, index=font_index)
    asc, desc = font.getmetrics()
    line_height = min(255, max(1, asc + desc))
    asc = min(255, max(0, asc))
    desc = min(255, max(0, desc))

    pad = max(8, size_px // 2)
    glyphs = []
    packed_bytes = bytearray()

    for cp in codepoints:
        ch = chr(cp)
        advance = max(1, min(255, int(round(font.getlength(ch)))))

        cw = max(size_px * 3, advance + pad * 2)
        ch_h = max(line_height + pad * 2, size_px * 2)
        img = Image.new("1", (cw, ch_h), 1)
        draw = ImageDraw.Draw(img)
        draw.fontmode = "1"  # Strictly 1bpp, no anti-aliasing
        draw.text((pad, pad), ch, font=font, fill=0)

        inv = img.point(lambda p: 255 if p == 0 else 0, mode="L")
        bbox = inv.getbbox()

        if bbox is None:
            glyphs.append((cp, 0, 0, 0, 0, 0, advance))
            continue

        x0, y0, x1, y1 = bbox
        gw = min(32, x1 - x0)
        gh = min(32, y1 - y0)
        row_bytes = (gw + 7) // 8
        if row_bytes * gh > FONT_MAX_GLYPH_BYTES:
            gh = FONT_MAX_GLYPH_BYTES // max(1, row_bytes)

        x_off = max(-128, min(127, x0 - pad))
        y_off = max(-128, min(127, y0 - pad))
        offset = len(packed_bytes)

        for py in range(y0, y0 + gh):
            for bx in range(row_bytes):
                byte_val = 0
                for bit in range(8):
                    px = x0 + bx * 8 + bit
                    if px < x0 + gw and img.getpixel((px, py)) == 0:
                        byte_val |= (0x80 >> bit)
                packed_bytes.append(byte_val)

        glyphs.append((cp, offset, gw, gh, x_off, y_off, advance))

    return {
        "line_height": line_height,
        "ascent": asc,
        "descent": desc,
        "glyphs": glyphs,
        "bitmap": bytes(packed_bytes),
    }


def align4(n: int) -> int:
    return (n + 3) & ~3


def build_pack(specs, font_index: int, out_path: str):
    codepoints = collect_codepoints()
    print(f"Collected {len(codepoints)} codepoints.")

    rendered = []
    for name, ttf_path, size_px in specs:
        print(f"Rasterizing {name} ({os.path.basename(ttf_path)}, {size_px}px)...")
        data = rasterize_font(ttf_path, size_px, font_index, codepoints)
        rendered.append((name, data))
        print(f"  -> {len(data['glyphs'])} glyphs, {len(data['bitmap'])} bitmap bytes")

    header_size = 8  # magic[4] + uint16 version + uint16 font_count
    entry_size = 36  # name[16] + metrics[4] + 4*uint32
    cursor = align4(header_size + entry_size * len(rendered))
    payload_pad = cursor - (header_size + entry_size * len(rendered))

    entries_bin = bytearray()
    payload_bin = bytearray()

    for name, data in rendered:
        glyphs = data["glyphs"]
        bitmap = data["bitmap"]

        glyphs_offset = cursor
        glyphs_bytes = bytearray()
        for cp, boff, gw, gh, xoff, yoff, xadv in glyphs:
            glyphs_bytes += struct.pack("<IIBBbbB3x", cp, boff, gw, gh, xoff, yoff, xadv)
        cursor = align4(glyphs_offset + len(glyphs_bytes))
        pad_g = cursor - (glyphs_offset + len(glyphs_bytes))

        bitmap_offset = cursor
        cursor = align4(bitmap_offset + len(bitmap))
        pad_b = cursor - (bitmap_offset + len(bitmap))

        name_bytes = name.encode("ascii")[:15].ljust(16, b"\x00")
        entries_bin += struct.pack(
            "<16sBBBBIIII",
            name_bytes,
            data["line_height"],
            data["ascent"],
            data["descent"],
            0,
            len(glyphs),
            glyphs_offset,
            bitmap_offset,
            len(bitmap),
        )

        payload_bin += glyphs_bytes + (b"\x00" * pad_g) + bitmap + (b"\x00" * pad_b)

    header_bin = struct.pack("<4sHH", b"EPDF", 1, len(rendered))

    out_dir = os.path.dirname(os.path.abspath(out_path))
    if out_dir:
        os.makedirs(out_dir, exist_ok=True)
    with open(out_path, "wb") as f:
        f.write(header_bin)
        f.write(entries_bin)
        if payload_pad:
            f.write(b"\x00" * payload_pad)
        f.write(payload_bin)

    total_kb = os.path.getsize(out_path) / 1024.0
    print(f"Wrote {out_path} ({total_kb:.1f} KB)")


def main():
    parser = argparse.ArgumentParser(
        description="Generate 1bpp Japanese EPDF v1 font pack (jp_16_reg, jp_24_reg)"
    )
    parser.add_argument(
        "-o", "--out", default=DEFAULT_OUT, help="Output EPDF v1 binary path"
    )
    parser.add_argument(
        "--font",
        default=None,
        help="Path to NotoSansCJK-Regular.ttc (or compatible Japanese TTF/OTF/TTC)",
    )
    parser.add_argument(
        "--index",
        type=int,
        default=0,
        help="Font face index inside a .ttc collection (default: 0 = Noto Sans CJK JP)",
    )
    args = parser.parse_args()

    reg_ttf = args.font if args.font else pick_font(FONT_REG_CANDIDATES)
    specs = [
        ("jp_16_reg", reg_ttf, 16),
        ("jp_24_reg", reg_ttf, 24),
    ]
    build_pack(specs, args.index, args.out)


if __name__ == "__main__":
    main()
