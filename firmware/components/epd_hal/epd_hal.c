#include "epd_hal.h"

#include <string.h>

#ifdef ESP_PLATFORM
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "epd_hal";
static spi_device_handle_t s_spi_dev = NULL;
static bool s_spi_initialized = false;
/* Internal DMA bounce buffer so epd_hal_t.framebuffer can live in PSRAM. */
DMA_ATTR static uint8_t s_dma_chunk[EPD_SPI_CHUNK_BYTES];

/*
 * SSD1677 1bpp command subset (Waveshare 3.97" 800x480 e-Paper).
 * Ported from ken2754/ESPresso main/epd_3in97.c (strictly 1bpp: NO 2bpp/grayscale).
 */
#define SSD1677_CMD_DEEP_SLEEP            0x10u
#define SSD1677_CMD_SW_RESET              0x12u
#define SSD1677_CMD_MASTER_ACTIVATION     0x20u
#define SSD1677_CMD_DISPLAY_UPDATE_CTRL2  0x22u
#define SSD1677_CMD_WRITE_RAM_BW          0x24u /* Current 1bpp B/W RAM */
#define SSD1677_CMD_WRITE_RAM_PREV        0x26u /* Previous 1bpp RAM (differential baseline) */
#define SSD1677_CMD_BORDER_WAVEFORM       0x3Cu
#define SSD1677_CMD_SET_RAM_X_COUNT       0x4Eu
#define SSD1677_CMD_SET_RAM_Y_COUNT       0x4Fu

#define SSD1677_UPDATE_FULL_1BPP          0xF7u /* Mode 1 full 1bpp refresh */
#define SSD1677_UPDATE_PARTIAL_1BPP       0xFFu /* Mode 2 differential 1bpp partial refresh */
#define SSD1677_BORDER_PARTIAL_NO_FLICKER 0x80u
#define SSD1677_DEEP_SLEEP_MODE_1         0x01u
#define SSD1677_BUSY_TIMEOUT_MS           8000u

static bool epd_hw_write_cmd(uint8_t cmd)
{
    spi_transaction_t t;
    memset(&t, 0, sizeof(t));
    t.length = 8;
    t.tx_buffer = &cmd;

    gpio_set_level(EPD_PIN_DC, 0);
    gpio_set_level(EPD_PIN_CS, 0);
    esp_err_t ret = spi_device_polling_transmit(s_spi_dev, &t);
    gpio_set_level(EPD_PIN_CS, 1);

    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "SSD1677 cmd 0x%02X failed: %d", cmd, (int)ret);
        return false;
    }
    return true;
}

static bool epd_hw_write_data(const uint8_t *data, size_t len)
{
    if (len == 0) {
        return true;
    }
    size_t offset = 0;
    while (offset < len) {
        size_t chunk = len - offset;
        if (chunk > EPD_SPI_CHUNK_BYTES) {
            chunk = EPD_SPI_CHUNK_BYTES;
        }
        memcpy(s_dma_chunk, data + offset, chunk);
        spi_transaction_t t;
        memset(&t, 0, sizeof(t));
        t.length = chunk * 8u;
        t.tx_buffer = s_dma_chunk;

        gpio_set_level(EPD_PIN_DC, 1);
        gpio_set_level(EPD_PIN_CS, 0);
        esp_err_t ret = spi_device_polling_transmit(s_spi_dev, &t);
        gpio_set_level(EPD_PIN_CS, 1);

        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "SSD1677 data (%u bytes) failed: %d", (unsigned)chunk, (int)ret);
            return false;
        }
        offset += chunk;
    }
    return true;
}

static bool epd_hw_wait_busy(uint32_t timeout_ms)
{
    /* Allow hardware to assert BUSY high after issuing a command */
    vTaskDelay(pdMS_TO_TICKS(50));

    uint32_t elapsed = 0;
    while (gpio_get_level(EPD_PIN_BUSY) == 1) {
        if (elapsed >= timeout_ms) {
            ESP_LOGE(TAG, "SSD1677 BUSY timeout after %lu ms", (unsigned long)timeout_ms);
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
        elapsed += 20;
    }
    return true;
}

static void epd_hw_reset(void)
{
    gpio_set_level(EPD_PIN_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(50));
    gpio_set_level(EPD_PIN_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(100));
    gpio_set_level(EPD_PIN_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(100));
}

static bool epd_hw_setup_panel(void)
{
    epd_hw_reset();
    vTaskDelay(pdMS_TO_TICKS(50));
    if (!epd_hw_wait_busy(SSD1677_BUSY_TIMEOUT_MS)) {
        return false;
    }

    /* Software Reset auto-loads OTP 800x480 mapping */
    if (!epd_hw_write_cmd(SSD1677_CMD_SW_RESET)) {
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(50));
    return epd_hw_wait_busy(SSD1677_BUSY_TIMEOUT_MS);
}

static bool epd_hw_reset_ram_counters(void)
{
    static const uint8_t zero_xy[2] = {0x00u, 0x00u};
    return epd_hw_write_cmd(SSD1677_CMD_SET_RAM_X_COUNT) &&
           epd_hw_write_data(zero_xy, sizeof(zero_xy)) &&
           epd_hw_write_cmd(SSD1677_CMD_SET_RAM_Y_COUNT) &&
           epd_hw_write_data(zero_xy, sizeof(zero_xy));
}

static bool epd_hw_write_ram_full(uint8_t ram_cmd, const uint8_t *fb, size_t len)
{
    return epd_hw_reset_ram_counters() &&
           epd_hw_write_cmd(ram_cmd) &&
           epd_hw_write_data(fb, len);
}

static bool epd_hw_flush_full(epd_hal_t *epd)
{
    if (epd->sleeping) {
        if (!epd_hw_setup_panel()) {
            return false;
        }
        epd->sleeping = false;
    }

    if (!epd_hw_write_cmd(SSD1677_CMD_SW_RESET)) {
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(20));
    if (!epd_hw_wait_busy(SSD1677_BUSY_TIMEOUT_MS)) {
        return false;
    }

    /* Write 1bpp framebuffer to both Current (0x24) and Previous (0x26) RAM */
    if (!epd_hw_write_ram_full(SSD1677_CMD_WRITE_RAM_BW,
                               epd->framebuffer, sizeof(epd->framebuffer))) {
        return false;
    }
    if (!epd_hw_write_ram_full(SSD1677_CMD_WRITE_RAM_PREV,
                               epd->framebuffer, sizeof(epd->framebuffer))) {
        return false;
    }

    const uint8_t ctrl = SSD1677_UPDATE_FULL_1BPP;
    return epd_hw_write_cmd(SSD1677_CMD_DISPLAY_UPDATE_CTRL2) &&
           epd_hw_write_data(&ctrl, 1) &&
           epd_hw_write_cmd(SSD1677_CMD_MASTER_ACTIVATION) &&
           epd_hw_wait_busy(SSD1677_BUSY_TIMEOUT_MS);
}

static bool epd_hw_flush_partial(epd_hal_t *epd)
{
    if (epd->sleeping) {
        if (!epd_hw_setup_panel()) {
            return false;
        }
        epd->sleeping = false;
    }

    /* Prevent border flicker during partial updates */
    const uint8_t border = SSD1677_BORDER_PARTIAL_NO_FLICKER;
    if (!epd_hw_write_cmd(SSD1677_CMD_BORDER_WAVEFORM) ||
        !epd_hw_write_data(&border, 1)) {
        return false;
    }

    /* 1. Write new 1bpp frame to Current RAM (0x24) */
    if (!epd_hw_write_ram_full(SSD1677_CMD_WRITE_RAM_BW,
                               epd->framebuffer, sizeof(epd->framebuffer))) {
        return false;
    }

    /* 2. Execute differential partial update (0x22 = 0xFF -> Master Activation) */
    const uint8_t ctrl = SSD1677_UPDATE_PARTIAL_1BPP;
    if (!epd_hw_write_cmd(SSD1677_CMD_DISPLAY_UPDATE_CTRL2) ||
        !epd_hw_write_data(&ctrl, 1) ||
        !epd_hw_write_cmd(SSD1677_CMD_MASTER_ACTIVATION) ||
        !epd_hw_wait_busy(SSD1677_BUSY_TIMEOUT_MS)) {
        return false;
    }

    /* 3. Sync Previous RAM (0x26) after Master Activation (counters reset to 0,0 first) */
    return epd_hw_write_ram_full(SSD1677_CMD_WRITE_RAM_PREV,
                                 epd->framebuffer, sizeof(epd->framebuffer));
}

static bool epd_hw_init_bus(void)
{
    if (EPD_PIN_PWR >= 0) {
        gpio_set_direction(EPD_PIN_PWR, GPIO_MODE_OUTPUT);
        gpio_set_level(EPD_PIN_PWR, 1);
    }

    gpio_config_t out_conf = {
        .pin_bit_mask = (1ULL << EPD_PIN_CS) | (1ULL << EPD_PIN_DC) | (1ULL << EPD_PIN_RST),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&out_conf);
    gpio_set_level(EPD_PIN_CS, 1);
    gpio_set_level(EPD_PIN_RST, 1);

    gpio_config_t in_conf = {
        .pin_bit_mask = (1ULL << EPD_PIN_BUSY),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&in_conf);

    /* EPD uses SPI2_HOST (FSPI); SD card uses separate SPI3_HOST (no SPI conflict) */
    if (!s_spi_initialized) {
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
            .queue_size = 7,
        };
        err = spi_bus_add_device(SPI2_HOST, &devcfg, &s_spi_dev);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "spi_bus_add_device failed: %d", (int)err);
            spi_bus_free(SPI2_HOST);
            return false;
        }
        s_spi_initialized = true;
    }

    return epd_hw_setup_panel();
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
        /* Landscape logical 800x480 rotated 90 deg CCW from portrait (no mirroring) */
        if (lx >= EPD_PANEL_WIDTH_PX || ly >= EPD_PANEL_HEIGHT_PX) {
            return false;
        }
        *px = lx;
        *py = (uint16_t)(EPD_PANEL_HEIGHT_PX - 1u - ly);
    } else {
        /* Portrait logical 480x800 onto physical 800x480 (verified on SSD1677 panel) */
        if (lx >= EPD_PANEL_HEIGHT_PX || ly >= EPD_PANEL_WIDTH_PX) {
            return false;
        }
        *px = ly;
        *py = lx;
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
                       int32_t dst_x, int32_t dst_y,
                       const uint8_t *bitmap,
                       uint16_t bmp_w, uint16_t bmp_h,
                       uint16_t stride_bytes,
                       bool landscape)
{
    if (!epd || !bitmap || bmp_w == 0 || bmp_h == 0 || stride_bytes == 0) {
        return;
    }
    const int32_t max_w = landscape ? (int32_t)EPD_PANEL_WIDTH_PX : (int32_t)EPD_PANEL_HEIGHT_PX;
    const int32_t max_h = landscape ? (int32_t)EPD_PANEL_HEIGHT_PX : (int32_t)EPD_PANEL_WIDTH_PX;

    for (uint16_t row = 0; row < bmp_h; row++) {
        const int32_t py = dst_y + (int32_t)row;
        if (py < 0 || py >= max_h) {
            continue;
        }
        const uint8_t *row_ptr = bitmap + (size_t)row * stride_bytes;
        for (uint16_t col = 0; col < bmp_w; col++) {
            const int32_t px = dst_x + (int32_t)col;
            if (px < 0 || px >= max_w) {
                continue;
            }
            if (row_ptr[col >> 3] & (uint8_t)(0x80u >> (col & 7u))) {
                epd_hal_set_pixel(epd, (uint16_t)px, (uint16_t)py, true, landscape);
            }
        }
    }
}

bool epd_hal_flush(epd_hal_t *epd, epd_refresh_mode_t mode)
{
    if (!epd || !epd->initialized) {
        return false;
    }

    const bool do_full = (mode == EPD_REFRESH_FULL) ||
                         (epd->partials_since_full >= EPD_FULL_REFRESH_INTERVAL);

#ifdef ESP_PLATFORM
    bool ok = do_full ? epd_hw_flush_full(epd) : epd_hw_flush_partial(epd);
    if (!ok) {
        return false;
    }
#else
    epd->sleeping = false;
#endif

    if (do_full) {
        epd->partials_since_full = 0;
        epd->full_refresh_count++;
    } else {
        epd->partials_since_full++;
        if (mode == EPD_REFRESH_FAST) {
            epd->fast_refresh_count++;
        } else {
            epd->partial_refresh_count++;
        }
    }
    return true;
}

bool epd_hal_flush_region(epd_hal_t *epd, epd_rect_t region, bool landscape)
{
    if (!epd || !epd->initialized || region.w == 0 || region.h == 0) {
        return false;
    }

    (void)landscape;

    const bool do_full = (epd->partials_since_full >= EPD_FULL_REFRESH_INTERVAL);

#ifdef ESP_PLATFORM
    /*
     * SSD1677 3.97" differential partial refresh updates only changed pixels
     * by comparing Current RAM (0x24) vs Previous RAM (0x26) with border
     * waveform 0x3C=0x80 and update sequence 0x22=0xFF, then syncing 0x26.
     * After EPD_FULL_REFRESH_INTERVAL (10) partials, auto-promotes to a full
     * refresh (0x22=0xF7) to clear ghosting.
     */
    bool ok = do_full ? epd_hw_flush_full(epd) : epd_hw_flush_partial(epd);
    if (!ok) {
        return false;
    }
#else
    epd->sleeping = false;
#endif

    if (do_full) {
        epd->partials_since_full = 0;
        epd->full_refresh_count++;
    } else {
        epd->partials_since_full++;
        epd->partial_refresh_count++;
    }
    epd->last_partial_rect = region;
    return true;
}

void epd_hal_sleep(epd_hal_t *epd)
{
    if (!epd || !epd->initialized || epd->sleeping) {
        return;
    }
#ifdef ESP_PLATFORM
    if (s_spi_initialized && s_spi_dev != NULL) {
        const uint8_t sleep_mode = SSD1677_DEEP_SLEEP_MODE_1;
        epd_hw_write_cmd(SSD1677_CMD_DEEP_SLEEP); /* 0x10 0x01 */
        epd_hw_write_data(&sleep_mode, 1);
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (EPD_PIN_PWR >= 0) {
        gpio_set_level(EPD_PIN_PWR, 0);
    }
#endif
    epd->sleeping = true;
}
