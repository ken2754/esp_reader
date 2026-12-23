# epaper-news-reader Firmware (ESP32-S3 + SSD1677 3.97" 1bpp)

Offline-first Japanese news digest reader targeting the **Waveshare ESP32-S3-WROOM-1-N16R8 + 3.97" e-Paper (SSD1677, 800x480, strictly 1bpp)**, aligned with `ken2754/ESPresso` hardware wiring.

## Hardware Architecture Highlights

- **Display (`components/epd_hal`)**: SSD1677 1bpp-only SPI driver on `SPI2_HOST` (`10 MHz`, Mode 0, manual GPIO CS).
  - Full refresh: `SW_RESET (0x12)` -> write `0x24` & `0x26` -> `0x22 = 0xF7` -> `0x20` Master Activation.
  - Partial refresh: border `0x3C = 0x80` -> write `0x24` -> `0x22 = 0xFF` -> `0x20` Master Activation -> reset RAM counters & sync `0x26`.
  - Auto ghosting cleanup: automatically promotes to a full refresh every `10` partial/fast refreshes (`EPD_FULL_REFRESH_INTERVAL`).
  - Deep sleep: `0x10 0x01` (wakes cleanly via hardware reset + `0x12` on next flush).
- **Fonts (`components/font_renderer`, `tools/gen_jp_fonts.py`)**: Memory-mapped **EPDF v1** 1bpp Japanese bitmap pack (`jp_16_reg` + `jp_24_reg`) in the 2 MB `fonts` partition (`0x310000`, subtype `0x40`).
- **Storage (`components/storage`)**: FAT32 microSD card mounted at `/sdcard` via SDSPI on `SPI3_HOST` (`MISO=GPIO15, CLK=GPIO16, MOSI=GPIO17, CS=GPIO18`) storing `digest_latest.json` and `device_state.json` with atomic write+rename.
- **Input & Power (`components/input_driver`, `components/wifi_sync`)**:
  - 50 Hz (20 ms) debounced poller on Active-Low jog switch + BOOT button (`GPIO4/5/6/0`), Audio PA (`GPIO39`) held LOW across deep sleep.
  - Auto-sleeps after **60 s idle** with EXT0 wakeup on `GPIO0` (`BOOT`) and timer wakeup at the next **04:05 JST** (8 h fallback if RTC time is unsynced).
  - Automatic Wi-Fi + Google Drive sync runs on: (a) scheduled 04:05 JST timer wake, (b) cold boot when no local `digest_latest.json` exists on the SD card, or (c) manual `BOOT` 2 s long-press.

## Button Controls

All buttons are Active-Low with internal pull-ups (`UP=GPIO4`, `PUSH=GPIO5`, `DOWN=GPIO6`, `BOOT=GPIO0`).

| Button | GPIO | Short Press (List) | Short Press (Reader) | Long Press (1 s / 2 s) |
| --- | --- | --- | --- | --- |
| **UP** | `GPIO4` | Previous article (`UI_EV_PREV`) | Previous page (`UI_EV_PREV`) | **1 s**: Toggle Portrait / Landscape (`UI_EV_TOGGLE_ORIENT`) |
| **DOWN** | `GPIO6` | Next article (`UI_EV_NEXT`) | Next page (`UI_EV_NEXT`) | **1 s**: Toggle Font Size 16 px / 24 px (`UI_EV_TOGGLE_FONT`) |
| **PUSH** | `GPIO5` | Open article (`UI_EV_SELECT`) | Toggle Star (`UI_EV_STAR`) | **1 s**: Toggle Star (`UI_EV_STAR`) |
| **BOOT** | `GPIO0` | Toggle Star (`UI_EV_STAR`) | Back to List (`UI_EV_BACK`) | **2 s**: Manual Wi-Fi + Google Drive sync (also wakes from deep sleep) |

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

## 3. Google OAuth2 Desktop Client & Refresh Token Quick Guide

The device exchanges a long-lived Google OAuth2 **refresh token** for short-lived access tokens over HTTPS (`https://oauth2.googleapis.com/token`) to read `digest_latest.json` and update `device_state.json` on Google Drive.

1. In [Google Cloud Console](https://console.cloud.google.com/), select your project and enable the **Google Drive API**.
2. Configure **APIs & Services -> OAuth consent screen** (External, Testing mode; add your Google account under **Test users**).
3. Go to **APIs & Services -> Credentials -> Create Credentials -> OAuth client ID**, choose **Desktop app**, and copy the **Client ID** (`oauth_cid`) and **Client Secret** (`oauth_csec`).
4. Obtain a one-time refresh token (`oauth_rtok`) on your PC with scope `https://www.googleapis.com/auth/drive`:
   - **Important**: Do **not** use `drive.file` — Google Drive API returns **HTTP 404** under `drive.file` for files created by another OAuth client or batch job (such as the daily digest generator).
   - Open in your browser (replace `YOUR_CLIENT_ID`):
     ```text
     https://accounts.google.com/o/oauth2/v2/auth?client_id=YOUR_CLIENT_ID&redirect_uri=http://localhost&response_type=code&scope=https://www.googleapis.com/auth/drive&access_type=offline&prompt=consent
     ```
   - After approving, copy the `code=...` query parameter from the redirected `http://localhost/?code=...` URL.
   - Exchange `code` for `refresh_token`:
     ```bash
     curl -s -X POST https://oauth2.googleapis.com/token \
       -d client_id="YOUR_CLIENT_ID" \
       -d client_secret="YOUR_CLIENT_SECRET" \
       -d code="PASTE_AUTH_CODE" \
       -d grant_type="authorization_code" \
       -d redirect_uri="http://localhost"
     ```
   - Copy the returned `"refresh_token"` value into `oauth_rtok` in `firmware/nvs_secrets.csv`.

## 4. NVS Secrets Provisioning (Never Commit Secrets)

Wi-Fi credentials, Google OAuth2 credentials, and Google Drive file IDs are stored in the `nvs` partition (`0x9000`, size `0x6000` in `partitions.csv`) under namespace `secrets` and **must never be committed to Git**. Both `nvs_secrets.csv` and `nvs_secrets.bin` are gitignored.

All NVS keys are strictly `<= 15` characters (ESP-IDF `NVS_KEY_NAME_MAX_SIZE - 1` limit):

| NVS Key | Namespace | Value |
| --- | --- | --- |
| `wifi_ssid` | `secrets` | Your 2.4 GHz Wi-Fi SSID |
| `wifi_pass` | `secrets` | Your Wi-Fi password |
| `oauth_cid` | `secrets` | Google OAuth2 Desktop Client ID (`*.apps.googleusercontent.com`) |
| `oauth_csec` | `secrets` | Google OAuth2 Desktop Client Secret |
| `oauth_rtok` | `secrets` | Google OAuth2 Refresh Token |
| `drv_digest_id` | `secrets` | `1LcCY_1rzwS4su9N_t79HF820HpM6oeQD` (`digest_latest.json`) |
| `drv_state_id` | `secrets` | `1inGxTT6vPAjW4IOXcBsK7oW4mm9ygZ0u` (`device_state.json`) |

1. Copy the template to a local untracked file:
   ```bash
   cp firmware/nvs_secrets.csv.example firmware/nvs_secrets.csv
   ```
2. Edit `firmware/nvs_secrets.csv` and fill in your Wi-Fi and OAuth2 values (the Drive file IDs `1LcCY_1rzwS4su9N_t79HF820HpM6oeQD` and `1inGxTT6vPAjW4IOXcBsK7oW4mm9ygZ0u` are already pre-filled in the template).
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

## 5. Build & Flash Firmware (ESP-IDF v5.x)

Insert a FAT32-formatted microSD card into the Waveshare board, then build and flash:

```bash
cd firmware
idf.py set-target esp32s3 && idf.py build flash monitor
```

*(Pass `-p /dev/ttyACM0` or `-p COMx` if multiple serial ports are attached. On first boot with an empty SD card, the reader automatically connects to Wi-Fi, downloads `digest_latest.json` from Google Drive, and renders the article list.)*
