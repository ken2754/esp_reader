#include "epd_hal.h"

#include <string.h>

#ifdef ESP_PLATFORM
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "epd_hal";
static spi_device_handle_t s_spi_dev = NULL;

/*
 * TODO(verify-ssd1677-init-sequence):
 *   Verify exact SSD1677 LUT / command bytes against the Waveshare 3.97" e-Paper
 *   HAT+ reference driver (EPD_3in97.c) before flashing hardware:
 *   - 0x12 SWRESET
 *   - 0x01 Driver output control (480 lines: 0xDF, 0x01, 0x00)
 *   - 0x11 Data entry mode
 *   - 0x44 / 0x45 Set RAM X/Y address start/end
 *   - 0x3C Border waveform
 *   - 0x18 Temperature sensor control (internal 0x80)
 *   - 0x24 Write RAM (B/W 1bpp only — never write 0x26 grayscale/red RAM except baseline)
 *   - 0x22 Display Update Control 2 (full vs fast vs partial)
 *   - 0x20 Master Activation
 *   - 0x10 Deep Sleep Mode (0x01)
 */
static void epd_hw_write_cmd(uint8_t cmd)
{
    gpio_set_level(EPD_PIN_CS, 0);
    gpio_set_level(EPD_PIN_DC, 0);
    spi_transaction_t t = {
        .length = 8,
        .tx_buffer = &cmd,
    };
    spi_device_polling_transmit(s_spi_dev, &t);
    gpio_set_level(EPD_PIN_CS, 1);
}

static void epd_hw_write_data(const uint8_t *data, size_t len)
{
    if (len == 0) return;
    gpio_set_level(EPD_PIN_CS, 0);
    gpio_set_level(EPD_PIN_DC, 1);
    size_t offset = 0;
    while (offset < len) {
        size_t chunk = len - offset;
        if (chunk > EPD_SPI_CHUNK_BYTES) chunk = EPD_SPI_CHUNK_BYTES;
        spi_transaction_t t = {
            .length = chunk * 8u,
            .tx_buffer = data + offset,
        };
        spi_device_polling_transmit(s_spi_dev, &t);
        offset += chunk;
    }
    gpio_set_level(EPD_PIN_CS, 1);
}

static void epd_hw_wait_busy(uint32_t timeout_ms)
{
    uint32_t elapsed = 0;
    while (gpio_get_level(EPD_PIN_BUSY) == 1 && elapsed < timeout_ms) {
        vTaskDelay(pdMS_TO_TICKS(10));
        elapsed += 10;
    }
    if (elapsed >= timeout_ms) {
        ESP_LOGW(TAG, "SSD1677 BUSY timeout after %lu ms", (unsigned long)timeout_ms);
    }
}

static bool epd_hw_init_bus(void)
{
    if (EPD_PIN_PWR >= 0) {
        gpio_set_direction(EPD_PIN_PWR, GPIO_MODE_OUTPUT);
        gpio_set_level(EPD_PIN_PWR, 1);
    }
    gpio_set_direction(EPD_PIN_CS, GPIO_MODE_OUTPUT);
    gpio_set_level(EPD_PIN_CS, 1);
    gpio_set_direction(EPD_PIN_DC, GPIO_MODE_OUTPUT);
    gpio_set_direction(EPD_PIN_RST, GPIO_MODE_OUTPUT);
    gpio_set_direction(EPD_PIN_BUSY, GPIO_MODE_INPUT);
    gpio_set_pull_mode(EPD_PIN_BUSY, GPIO_PULLUP_ONLY);

    /* EPD uses SPI2_HOST (FSPI); SD card uses separate SPI3_HOST (no SPI conflict) */
    spi_bus_config_t buscfg = {
        .mosi_io_num = EPD_PIN_MOSI,
        .miso_io_num = -1,
        .sclk_io_num = EPD_PIN_SCLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = EPD_FRAMEBUFFER_BYTES + 8,
    };
    esp_err_t err = spi_bus_initialize(SPI2_HOST, &buscfg, SPI_DMA_CH_AUTO);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "spi_bus_initialize failed: %d", (int)err);
        return false;
    }

    spi_device_interface_config_t devcfg = {
        .clock_speed_hz = EPD_SPI_CLOCK_HZ,
        .mode = 0,
        .spics_io_num = -1, /* Manual GPIO CS per ESPresso convention */
        .queue_size = 4,
    };
    err = spi_bus_add_device(SPI2_HOST, &devcfg, &s_spi_dev);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "spi_bus_add_device failed: %d", (int)err);
        return false;
    }

    /* Hardware reset pulse */
    gpio_set_level(EPD_PIN_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(EPD_PIN_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(10));
    epd_hw_wait_busy(2000);

    /* Minimal SSD1677 SWRESET — TODO(verify-ssd1677-init-sequence): add full Waveshare 3.97" init LUT */
    epd_hw_write_cmd(0x12);
    epd_hw_wait_busy(2000);
    return true;
}
#endif /* ESP_PLATFORM */

bool epd_hal_init(epd_hal_t *epd)
{
    if (!epd) {
        return false;
    }
    memset(epd, 0, sizeof(*epd));
    memset(epd->framebuffer, 0xFF, sizeof(epd->framebuffer)); /* 1bpp white */

#ifdef ESP_PLATFORM
    if (!epd_hw_init_bus()) {
        return false;
    }
#endif

    epd->initialized = true;
    return true;
}

void epd_hal_clear(epd_hal_t *epd, bool white)
{
    if (!epd) {
        return;
    }
    memset(epd->framebuffer, white ? 0xFF : 0x00, sizeof(epd->framebuffer));
}

static bool map_to_physical(uint16_t lx, uint16_t ly, bool landscape,
                            uint16_t *px, uint16_t *py)
{
    if (landscape) {
        if (lx >= EPD_PANEL_WIDTH_PX || ly >= EPD_PANEL_HEIGHT_PX) {
            return false;
        }
        *px = lx;
        *py = ly;
    } else {
        /* Portrait logical 480x800 rotated 90 deg CW onto physical 800x480 */
        if (lx >= EPD_PANEL_HEIGHT_PX || ly >= EPD_PANEL_WIDTH_PX) {
            return false;
        }
        *px = ly;
        *py = (uint16_t)(EPD_PANEL_HEIGHT_PX - 1u - lx);
    }
    return true;
}

void epd_hal_set_pixel(epd_hal_t *epd, uint16_t x, uint16_t y, bool black, bool landscape)
{
    if (!epd) {
        return;
    }
    uint16_t px = 0, py = 0;
    if (!map_to_physical(x, y, landscape, &px, &py)) {
        return;
    }
    const size_t byte_idx = (size_t)py * (EPD_PANEL_WIDTH_PX / 8u) + (px / 8u);
    const uint8_t mask = (uint8_t)(0x80u >> (px & 7u));
    if (black) {
        epd->framebuffer[byte_idx] &= (uint8_t)(~mask);
    } else {
        epd->framebuffer[byte_idx] |= mask;
    }
}

void epd_hal_fill_rect(epd_hal_t *epd, epd_rect_t rect, bool black, bool landscape)
{
    if (!epd) {
        return;
    }
    for (uint16_t dy = 0; dy < rect.h; dy++) {
        for (uint16_t dx = 0; dx < rect.w; dx++) {
            epd_hal_set_pixel(epd, (uint16_t)(rect.x + dx), (uint16_t)(rect.y + dy), black, landscape);
        }
    }
}

void epd_hal_blit_1bpp(epd_hal_t *epd,
                       uint16_t dst_x, uint16_t dst_y,
                       const uint8_t *bitmap,
                       uint16_t bmp_w, uint16_t bmp_h,
                       uint16_t stride_bytes,
                       bool landscape)
{
    if (!epd || !bitmap || stride_bytes == 0) {
        return;
    }
    for (uint16_t row = 0; row < bmp_h; row++) {
        const uint8_t *row_ptr = bitmap + (size_t)row * stride_bytes;
        for (uint16_t col = 0; col < bmp_w; col++) {
            if (row_ptr[col >> 3] & (uint8_t)(0x80u >> (col & 7u))) {
                epd_hal_set_pixel(epd, (uint16_t)(dst_x + col), (uint16_t)(dst_y + row), true, landscape);
            }
        }
    }
}

bool epd_hal_flush(epd_hal_t *epd, epd_refresh_mode_t mode)
{
    if (!epd || !epd->initialized) {
        return false;
    }

#ifdef ESP_PLATFORM
    /* TODO(verify-ssd1677-init-sequence): configure RAM window + mode-specific LUT before 0x24 */
    epd_hw_write_cmd(0x24); /* Write 1bpp B/W RAM */
    epd_hw_write_data(epd->framebuffer, sizeof(epd->framebuffer));
    uint8_t ctrl = (mode == EPD_REFRESH_FAST) ? 0xC7u : 0xF7u; /* TODO: verify SSD1677 update sequence codes */
    epd_hw_write_cmd(0x22);
    epd_hw_write_data(&ctrl, 1);
    epd_hw_write_cmd(0x20);
    epd_hw_wait_busy(5000);
#endif

    if (mode == EPD_REFRESH_FULL) {
        epd->full_refresh_count++;
    } else if (mode == EPD_REFRESH_FAST) {
        epd->fast_refresh_count++;
    } else {
        epd->partial_refresh_count++;
    }
    return true;
}

bool epd_hal_flush_region(epd_hal_t *epd, epd_rect_t region, bool landscape)
{
    if (!epd || !epd->initialized || region.w == 0 || region.h == 0) {
        return false;
    }

    (void)landscape;

#ifdef ESP_PLATFORM
    /*
     * TODO(verify-ssd1677-partial-refresh):
     *   1. Map `region` (x, y, w, h) to physical SSD1677 RAM window aligned to 8px on X.
     *   2. Send 0x44 (Set RAM X), 0x45 (Set RAM Y), 0x4E/0x4F (Set RAM counters).
     *   3. Stream only the 1bpp sub-rectangle bytes via 0x24.
     *   4. Trigger partial update (0x22 -> 0xFF / 0x0F per Waveshare SSD1677 partial LUT, then 0x20).
     */
    epd_hw_write_cmd(0x24);
    epd_hw_write_data(epd->framebuffer, sizeof(epd->framebuffer));
    uint8_t ctrl = 0xFFu;
    epd_hw_write_cmd(0x22);
    epd_hw_write_data(&ctrl, 1);
    epd_hw_write_cmd(0x20);
    epd_hw_wait_busy(2000);
#endif

    epd->partial_refresh_count++;
    epd->last_partial_rect = region;
    return true;
}

void epd_hal_sleep(epd_hal_t *epd)
{
    if (!epd || !epd->initialized) {
        return;
    }
#ifdef ESP_PLATFORM
    uint8_t sleep_mode = 0x01;
    epd_hw_write_cmd(0x10); /* SSD1677 Deep Sleep */
    epd_hw_write_data(&sleep_mode, 1);
    if (EPD_PIN_PWR >= 0) {
        gpio_set_level(EPD_PIN_PWR, 0);
    }
#endif
}
