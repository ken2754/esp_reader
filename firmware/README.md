# epaper-news-reader Firmware (ESP32-S3 + SSD1677 3.97" 1bpp)

Offline-first Japanese news digest reader targeting the **Waveshare ESP32-S3-WROOM-1-N16R8 + 3.97" e-Paper (SSD1677, 800x480, strictly 1bpp)**, aligned with `ken2754/ESPresso` hardware wiring.

## Hardware Architecture Highlights

- **Display (`components/epd_hal`)**: SSD1677 1bpp-only SPI driver on `SPI2_HOST` (`10 MHz`, Mode 0, manual GPIO CS).
  - Full refresh: `SW_RESET (0x12)` -> write `0x24` & `0x26` -> `0x22 = 0xF7` -> `0x20` Master Activation.
  - Partial refresh: border `0x3C = 0x80` -> write `0x24` -> `0x22 = 0xFF` -> `0x20` Master Activation -> reset RAM counters & sync `0x26`.
  - Auto ghosting cleanup: automatically promotes to a full refresh every `10` partial/fast refreshes (`EPD_FULL_REFRESH_INTERVAL`).
  - Deep sleep: `0x10 0x01` (wakes cleanly via hardware reset + `0x12` on next flush).
- **Fonts (`components/font_renderer`, `tools/gen_jp_fonts.py`)**: Memory-mapped **EPDF v1** 1bpp Japanese bitmap pack (`jp_16_reg` + `jp_24_reg`) in the 2 MB `fonts` partition (`0x310000`, subtype `0x40`).
- **Storage (`components/storage`)**: FAT32 microSD card mounted at `/sdcard` via SDSPI on `SPI3_HOST` (`MISO=GPIO15, CLK=GPIO16, MOSI=GPIO17, CS=GPIO18`) storing `digest_latest.json` (including article `category` metadata) and `device_state.json` with atomic write+rename.
- **Power & Battery (`components/power_pmic`)**: AXP2101 PMIC (`0x34`) on `I2C_NUM_0` (`SDA=GPIO41, SCL=GPIO42, 100 kHz`) matching `ken2754/ESPresso`. Reads fuel gauge `0xA4` with 14-bit VBAT ADC `0x34` fallback (`3300–4200 mV`) and charging/VBUS state (`0x00`/`0x01`). Top-right header bar renders ASCII 1bpp status (`85%`, `CHG 85%`, `85% SYNC`, `85% SLP`, or `--% SLP` when PMIC is unavailable). Before deep sleep, disables ADC (`0x30=0x00`) and clears IRQs (`0x44..0x49`).
- **UI (`components/ui_state`)**: 3-level category-tree navigation so browsing 20–50 articles never requires flat scrolling:
  1. **Categories (`UI_SCREEN_CATEGORIES`, default initial screen after boot / sync)**: Lists non-empty categories in canonical order (`[物理] 理論・量子・素粒子`, `[工作] ZMK・ESP32`, `[横浜] 観光・イベント`, `[AI] Gemini・Antigravity`, `[追跡] スター連動`, plus `[他] その他` fallback) with article and starred counts (e.g. `[物理] 理論・量子・素粒子 (8) ★1`).
  2. **Article List (`UI_SCREEN_LIST`)**: Row `0` is always `..  (カテゴリ一覧へ戻る)`; rows `1..N` list articles in the selected category with `★`/`☆` indicators and 1bpp Star badges. Entering a category places the cursor on row `1` (first article) when non-empty.
  3. **Reader (`UI_SCREEN_READER`)**: Paginated Japanese text with kinsoku line breaking (up to `1024` lines / `64` pages per article, `50` articles / `30` paragraphs per article in BSS/heap).
- **Input & Power (`components/input_driver`, `components/wifi_sync`)**:
  - 50 Hz (20 ms) debounced poller on Active-Low jog switch + BOOT button (`GPIO4/5/6/0`), Audio PA (`GPIO39`) held LOW across deep sleep.
  - Auto-sleeps after **60 s idle** (first drawing **`SLP`** in the header bar via partial refresh on any screen) with EXT0 wakeup on `GPIO0` (`BOOT`) and timer wakeup at the next **04:30 JST** (8 h fallback if RTC time is unsynced).
  - Automatic Wi-Fi + Cloud Run Sync API synchronization (showing **`SYNC`** in the header bar while active) runs on:
    1. **Scheduled 04:30 JST timer wake**: uploads dirty state (`PUT /v1/state`), fetches latest digest (`GET /v1/digest?since_revision=<rev>`, handling `304 Not Modified`), calls `ui_handle_digest_reloaded()` to render the fresh Categories screen, shows `SLP`, and immediately returns to deep sleep so the fresh morning digest is already displayed when you wake up.
    2. **Cold boot with empty SD card**: fetches initial digest automatically.
    3. **Manual `BOOT` 2 s long-press**: on-demand sync.

## Button Controls

All buttons are Active-Low with internal pull-ups (`UP=GPIO4`, `PUSH=GPIO5`, `DOWN=GPIO6`, `BOOT=GPIO0`).

| Button | GPIO | Short Press (Categories) | Short Press (List) | Short Press (Reader) | Long Press (1 s / 2 s, all screens) |
| --- | --- | --- | --- | --- | --- |
| **UP** | `GPIO4` | Previous category (`UI_EV_PREV`) | Previous row incl. `..` (`UI_EV_PREV`) | Previous page (`UI_EV_PREV`) | **1 s**: Toggle Portrait / Landscape (`UI_EV_TOGGLE_ORIENT`) |
| **DOWN** | `GPIO6` | Next category (`UI_EV_NEXT`) | Next row (`UI_EV_NEXT`) | Next page (`UI_EV_NEXT`) | **1 s**: Toggle Font Size 16 px / 24 px (`UI_EV_TOGGLE_FONT`) |
| **PUSH** | `GPIO5` | Enter category (`UI_EV_SELECT`) | `..`: Back to Categories / article: Open Reader (`UI_EV_SELECT`) | Back to List (`UI_EV_BACK`) | **1 s**: Toggle Star (`UI_EV_STAR`, no-op on Categories / `..`) |
| **BOOT** | `GPIO0` | No-op (`UI_EV_NONE`) | Toggle Star (`UI_EV_STAR`, no-op on `..`) | Toggle Star (`UI_EV_STAR`) | **2 s**: Manual Wi-Fi + Sync API sync (also wakes from deep sleep) |

## 1. Host Unit Tests (No ESP-IDF Required)

```bash
make -C firmware/tests clean test
```

## 2. Generate & Flash Japanese Font Pack (`fonts` partition)

See [`tools/README.md`](tools/README.md) for full details:

```bash
python3 firmware/tools/gen_jp_fonts.py --out firmware/build/jp_fonts.bin
esptool.py --chip esp32s3 --port /dev/ttyACM0 --baud 921600 \
  write_flash 0x310000 firmware/build/jp_fonts.bin
```

## 3. NVS Secrets Provisioning (4 Keys Only — No OAuth2)

Wi-Fi credentials and Cloud Run Sync API settings are stored in the `nvs` partition (`0x9000`, size `0x6000` in `partitions.csv`) under namespace `secrets` and **must never be committed to Git**. Both `nvs_secrets.csv` and `nvs_secrets.bin` are gitignored.

All NVS keys are strictly `<= 15` characters (ESP-IDF `NVS_KEY_NAME_MAX_SIZE - 1` limit):

| NVS Key | Namespace | Value |
| --- | --- | --- |
| `wifi_ssid` | `secrets` | Your 2.4 GHz Wi-Fi SSID |
| `wifi_pass` | `secrets` | Your Wi-Fi password |
| `api_base_url` | `secrets` | Cloud Run Sync API base URL (e.g. `https://esp-reader-sync-xxxxx.a.run.app`, trailing `/` stripped automatically) |
| `api_token` | `secrets` | Device Bearer token stored in GCP Secret Manager (`esp-reader-device-token`) |

1. Copy the template to a local untracked file:
   ```bash
   cp firmware/nvs_secrets.csv.example firmware/nvs_secrets.csv
   ```
2. Edit `firmware/nvs_secrets.csv` and fill in your Wi-Fi credentials, `api_base_url`, and `api_token`.
3. Generate the NVS partition binary (`0x6000` bytes matching `partitions.csv`):
   ```bash
   python3 "$IDF_PATH/components/nvs_flash/nvs_partition_generator/nvs_partition_gen.py" \
     generate firmware/nvs_secrets.csv firmware/nvs_secrets.bin 0x6000
   ```
4. Flash the `nvs` partition to the ESP32-S3:
   ```bash
   esptool.py --chip esp32s3 --port /dev/ttyACM0 --baud 921600 \
     write_flash 0x9000 firmware/nvs_secrets.bin
   ```

## 4. Build & Flash Firmware (ESP-IDF v5.x)

Insert a FAT32-formatted microSD card into the Waveshare board, then build and flash:

```bash
cd firmware
idf.py set-target esp32s3 && idf.py build flash monitor
```

*(Pass `-p /dev/ttyACM0` or `-p COMx` if multiple serial ports are attached. On first boot with an empty SD card, the reader automatically connects to Wi-Fi, downloads `digest_latest.json` from the Sync API, and renders the article list.)*
