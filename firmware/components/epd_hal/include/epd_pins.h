#ifndef EPAPER_EPD_PINS_H
#define EPAPER_EPD_PINS_H

/**
 * Waveshare ESP32-S3-WROOM-1-N16R8 + 3.97" EPD (SSD1677, 800x480, 1bpp)
 * Hardware Pin Assignments — aligned with ken2754/ESPresso (main/board_pins.h).
 *
 * Physical panel: 800 x 480 px (~235 PPI), SSD1677 controller, strictly 1bpp
 * (48,000 bytes; 1 = white, 0 = black, MSB-first). Ignore 2bpp/4-gray modes.
 *
 * Explicit Verification TODOs (hardware/wiring conflicts to confirm on board):
 *   1. TODO(verify-strapping-pins):
 *      GPIO0 (BOOT / EXT0 wake), GPIO3 (EPD_BUSY), and GPIO46 (EPD_RST, internal
 *      pull-down at reset) are ESP32-S3 strapping pins. Verify pull-ups/pull-downs
 *      do not interfere with boot or EPD reset on your board revision.
 *      Also keep clear of Octal PSRAM pins (GPIO33..37), Flash (GPIO26..32),
 *      native USB (GPIO19..20), and UART0 (GPIO43..44).
 *   2. TODO(verify-switch-type):
 *      ESPresso uses a 3-way jog switch (GPIO4 UP / GPIO5 PUSH / GPIO6 DOWN,
 *      polled at 50 Hz, 50 ms debounce, 1000 ms long-press) rather than a
 *      quadrature rotary encoder. Confirm your Waveshare board matches.
 *   3. TODO(verify-sd-mode):
 *      No SPI bus conflict with EPD (EPD uses SPI2_HOST, SD uses SPI3_HOST).
 *      Confirm whether your board revision prefers SDSPI (GPIO15/16/17/18) or
 *      1-bit SDMMC mode.
 *   4. TODO(verify-wake-pins):
 *      GPIO38 (PWR_IRQ) is NOT an RTC GPIO on ESP32-S3 (only GPIO0..21 are RTC
 *      GPIOs) and cannot trigger EXT0/EXT1 deep-sleep wake. Default wake uses
 *      EXT0 on GPIO0 (BOOT, Active Low) + timer wakeup. If jog-switch wake is
 *      desired, configure EXT1 on RTC GPIOs GPIO4/5/6.
 *   5. TODO(verify-power-rails):
 *      There is no dedicated EPD_PWR GPIO; ESPresso relies on AXP2101 default
 *      DCDC/LDO rails at cold boot. Verify EPD & SD rails come up by default.
 */

/* Physical display panel geometry (SSD1677 3.97" 800x480, 1bpp only) */
#define EPD_PANEL_WIDTH_PX        800u
#define EPD_PANEL_HEIGHT_PX       480u
#define EPD_PANEL_SHORT_PX        480u
#define EPD_PANEL_LONG_PX         800u
#define EPD_FRAMEBUFFER_BYTES     ((EPD_PANEL_WIDTH_PX * EPD_PANEL_HEIGHT_PX) / 8u) /* 48,000 bytes */
#define EPD_FULL_REFRESH_INTERVAL 10u /* Auto full refresh after 10 partial refreshes to clear ghosting */

/* EPD 4-wire SPI on SPI2_HOST (FSPI), 10 MHz, Mode 0, manual GPIO CS */
#define EPD_SPI_HOST_ID           1        /* SPI2_HOST */
#define EPD_SPI_CLOCK_HZ          10000000 /* 10 MHz */
#define EPD_SPI_CHUNK_BYTES       4096u

#ifndef EPD_PIN_SCLK
#define EPD_PIN_SCLK              11
#endif
#ifndef EPD_PIN_MOSI
#define EPD_PIN_MOSI              12
#endif
#ifndef EPD_PIN_CS
#define EPD_PIN_CS                10
#endif
#ifndef EPD_PIN_DC
#define EPD_PIN_DC                9
#endif
#ifndef EPD_PIN_RST
#define EPD_PIN_RST               46 /* TODO(verify-strapping-pins): ESP32-S3 strapping pin */
#endif
#ifndef EPD_PIN_BUSY
#define EPD_PIN_BUSY              3  /* Input w/ internal pull-up (1=busy, 0=idle); TODO(verify-strapping-pins) */
#endif
#ifndef EPD_PIN_PWR
#define EPD_PIN_PWR               (-1) /* Unused on ESPresso (AXP2101 default rails) */
#endif

/* SD Card on separate SPI3_HOST (no bus conflict with EPD SPI2_HOST) */
#define SD_SPI_HOST_ID            2  /* SPI3_HOST */
#ifndef SD_PIN_MISO
#define SD_PIN_MISO               15 /* DAT0 */
#endif
#ifndef SD_PIN_SCLK
#define SD_PIN_SCLK               16 /* CLK */
#endif
#ifndef SD_PIN_MOSI
#define SD_PIN_MOSI               17 /* CMD */
#endif
#ifndef SD_PIN_CS
#define SD_PIN_CS                 18 /* DAT3 */
#endif

/* Inputs: 3-way jog switch + BOOT + PWR_IRQ (Active Low, internal pull-ups) */
#ifndef INPUT_PIN_BOOT
#define INPUT_PIN_BOOT            0  /* RTC GPIO0: EXT0 deep-sleep wake (Active Low) */
#endif
#ifndef INPUT_PIN_JOG_UP
#define INPUT_PIN_JOG_UP          4  /* RTC GPIO4 (isolate before deep sleep) */
#endif
#ifndef INPUT_PIN_JOG_PUSH
#define INPUT_PIN_JOG_PUSH        5  /* RTC GPIO5 (isolate before deep sleep) */
#endif
#ifndef INPUT_PIN_JOG_DOWN
#define INPUT_PIN_JOG_DOWN        6  /* RTC GPIO6 (isolate before deep sleep) */
#endif
#ifndef INPUT_PIN_PWR_IRQ
#define INPUT_PIN_PWR_IRQ         38 /* Non-RTC GPIO: runtime PEK IRQ only, NOT EXT0/EXT1 wake */
#endif

#define INPUT_POLL_HZ             50u
#define INPUT_DEBOUNCE_MS         50u
#define INPUT_LONG_PRESS_MS       1000u

/* Shared I2C bus (I2C_NUM_0, 100 kHz, mutex-guarded): AXP2101 PMIC + PCF85063 RTC */
#define BOARD_I2C_PORT            0
#define BOARD_I2C_FREQ_HZ         100000
#ifndef BOARD_I2C_SDA_PIN
#define BOARD_I2C_SDA_PIN         41
#endif
#ifndef BOARD_I2C_SCL_PIN
#define BOARD_I2C_SCL_PIN         42
#endif
#define PMIC_AXP2101_ADDR         0x34u
#define RTC_PCF85063_ADDR         0x51u

/* Audio PA enable — must be driven LOW + gpio_hold_en even when audio is unused */
#ifndef GPIO_AUDIO_PA_EN
#define GPIO_AUDIO_PA_EN          39
#endif

#endif /* EPAPER_EPD_PINS_H */
