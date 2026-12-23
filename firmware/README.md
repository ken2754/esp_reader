# epaper-news-reader Firmware (ESP32-S3 + SSD1677 3.97" 1bpp)

Offline-first Japanese news digest reader targeting the **Waveshare ESP32-S3-WROOM-1-N16R8 + 3.97" e-Paper (SSD1677, 800x480, strictly 1bpp)**.

## Hardware Architecture Highlights

- **Display (`components/epd_hal`)**: SSD1677 1bpp-only SPI driver on `SPI2_HOST` (`10 MHz`, Mode 0, manual GPIO CS).
  - Full refresh: `SW_RESET (0x12)` -> write `0x24` & `0x26` -> `0x22 = 0xF7` -> `0x20` Master Activation.
  - Partial refresh: border `0x3C = 0x80` -> write `0x24` -> `0x22 = 0xFF` -> `0x20` Master Activation -> reset RAM counters & sync `0x26`.
  - Auto ghosting cleanup: automatically promotes to a full refresh every `10` partial/fast refreshes (`EPD_FULL_REFRESH_INTERVAL`).
  - Deep sleep: `0x10 0x01` (wakes cleanly via hardware reset + `0x12` on next flush).
- **Fonts (`components/font_renderer`, `tools/gen_jp_fonts.py`)**: Memory-mapped **EPDF v1** 1bpp Japanese bitmap pack (`jp_16_reg` + `jp_24_reg`) in the 2 MB `fonts` partition (`0x310000`).
- **Storage (`components/storage`)**: Local JSON digest & device state (`digest_latest.json`, `device_state.json`) with atomic writes.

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

## 3. NVS Secrets Provisioning (Never Commit Secrets)

Wi-Fi credentials, Google OAuth2 credentials, and Google Drive file IDs are provisioned locally via the `nvs` partition (`0x9000`, size `0x6000` in `partitions.csv`) and **must never be committed to Git**. Both `nvs_secrets.csv` and `nvs_secrets.bin` are ignored by `firmware/.gitignore`.

1. Copy the template to a local untracked file:
   ```bash
   cp firmware/nvs_secrets.csv.example firmware/nvs_secrets.csv
   ```
2. Edit `firmware/nvs_secrets.csv` and fill in your values for:
   - `wifi_ssid`
   - `wifi_pass`
   - `oauth_client_id`
   - `oauth_client_secret`
   - `oauth_refresh_token`
   - `drive_digest_file_id`
   - `drive_state_file_id`

   > **ESP-IDF NVS key-length note:** ESP-IDF's NVS engine enforces a 15-character maximum key length (`NVS_KEY_NAME_MAX_SIZE - 1`). When running `nvs_partition_gen.py` against ESP-IDF, ensure keys match the <=15-character keys read by your firmware's NVS loader (for example: `wifi_ssid`, `wifi_pass`, `oauth_client_id`, `oauth_secret`, `oauth_refresh`, `drv_digest_id`, `drv_state_id`).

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
5. Optionally remove `firmware/nvs_secrets.bin` after flashing (or keep it locally — it is gitignored).

## 4. Build & Flash Firmware (ESP-IDF v5.x)

```bash
cd firmware
idf.py set-target esp32s3
idf.py build
idf.py -p /dev/ttyACM0 flash monitor
```
