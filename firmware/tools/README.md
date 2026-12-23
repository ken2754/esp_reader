# Firmware Font Tools

## `gen_jp_fonts.py`

Generates a 1bpp, anti-aliasing-free Japanese bitmap font pack (`jp_fonts.bin`) in **EPDF v1** format compatible with `firmware/components/font_renderer/font_renderer.c`.

It packs the two font sizes used by the firmware:
- `jp_16_reg` (16px Regular — `FONT_ID_SMALL`)
- `jp_24_reg` (24px Regular — `FONT_ID_LARGE`)

Codepoint coverage: printable ASCII, Japanese Kana & punctuation, JIS X 0208 Level 1 & Level 2 Kanji, CP932 common symbols, and UI symbols (`★`/`☆`).

### Prerequisites

```bash
pip install pillow
# Debian / Ubuntu:
sudo apt-get install -y fonts-noto-cjk
```

### Usage

```bash
# Auto-detect system NotoSansCJK-Regular.ttc -> firmware/build/jp_fonts.bin
python3 firmware/tools/gen_jp_fonts.py

# Or specify a custom font file and output path
python3 firmware/tools/gen_jp_fonts.py \
  --font /usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc \
  --out firmware/build/jp_fonts.bin
```

### Flashing to the `fonts` Partition

`firmware/partitions.csv` allocates a dedicated 2 MB `fonts` data partition (`subtype 0x40`, offset `0x310000`, size `0x200000`).

Flash `jp_fonts.bin` once (it does not need to be re-flashed on normal app updates):

```bash
# Option A: Using ESP-IDF parttool.py (by partition name)
parttool.py --port /dev/ttyACM0 write_partition \
  --partition-name=fonts \
  --input firmware/build/jp_fonts.bin

# Option B: Using esptool.py (direct flash offset from partitions.csv)
esptool.py --chip esp32s3 --port /dev/ttyACM0 --baud 921600 \
  write_flash 0x310000 firmware/build/jp_fonts.bin
```
