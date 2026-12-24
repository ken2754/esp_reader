#include "power_pmic.h"

#include <string.h>

#ifdef ESP_PLATFORM
#include "driver/i2c_master.h"
#include "esp_log.h"

static const char *TAG = "power_pmic";

static i2c_master_bus_handle_t s_i2c_bus = NULL;
static i2c_master_dev_handle_t s_axp_dev = NULL;
static bool s_pmic_ready = false;

static esp_err_t axp_write_reg(uint8_t reg, uint8_t val)
{
    if (!s_axp_dev) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t buf[2] = { reg, val };
    return i2c_master_transmit(s_axp_dev, buf, sizeof(buf), 100);
}

static esp_err_t axp_read_regs(uint8_t reg, uint8_t *buf, size_t len)
{
    if (!s_axp_dev) {
        return ESP_ERR_INVALID_STATE;
    }
    return i2c_master_transmit_receive(s_axp_dev, &reg, 1, buf, len, 100);
}

static esp_err_t axp_read_reg(uint8_t reg, uint8_t *val)
{
    return axp_read_regs(reg, val, 1);
}
#endif

bool power_pmic_init(void)
{
#ifdef ESP_PLATFORM
    if (s_pmic_ready && s_axp_dev != NULL) {
        return true;
    }

    if (s_i2c_bus == NULL) {
        i2c_master_bus_config_t bus_cfg = {
            .i2c_port = (i2c_port_num_t)POWER_PMIC_I2C_PORT,
            .sda_io_num = POWER_PMIC_I2C_SDA_GPIO,
            .scl_io_num = POWER_PMIC_I2C_SCL_GPIO,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .flags.enable_internal_pullup = true,
        };
        esp_err_t err = i2c_new_master_bus(&bus_cfg, &s_i2c_bus);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "i2c_new_master_bus failed: %s", esp_err_to_name(err));
            return false;
        }
    }

    if (s_axp_dev == NULL) {
        i2c_device_config_t dev_cfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address = POWER_PMIC_I2C_ADDR,
            .scl_speed_hz = POWER_PMIC_I2C_FREQ_HZ,
        };
        esp_err_t err = i2c_master_bus_add_device(s_i2c_bus, &dev_cfg, &s_axp_dev);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "i2c_master_bus_add_device(0x%02X) failed: %s",
                     (unsigned)POWER_PMIC_I2C_ADDR, esp_err_to_name(err));
            return false;
        }
    }

    /* Enable AXP2101 ADC channels (VBAT/VSYS/VBUS/TS) and fuel gauge */
    esp_err_t err = axp_write_reg(0x30, 0x37);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "AXP2101 reg 0x30 write failed (PMIC unavailable?): %s",
                 esp_err_to_name(err));
        s_pmic_ready = false;
        return false;
    }
    axp_write_reg(0xA1, 0x01);

    s_pmic_ready = true;
    ESP_LOGI(TAG, "AXP2101 PMIC initialized on I2C%d (SDA=%d SCL=%d addr=0x%02X)",
             POWER_PMIC_I2C_PORT, POWER_PMIC_I2C_SDA_GPIO,
             POWER_PMIC_I2C_SCL_GPIO, (unsigned)POWER_PMIC_I2C_ADDR);
    return true;
#else
    return false;
#endif
}

bool power_pmic_read(power_status_t *out)
{
    if (!out) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    out->available = false;
    out->battery_pct = -1;

#ifdef ESP_PLATFORM
    if (!s_pmic_ready || s_axp_dev == NULL) {
        return false;
    }

    /* Read 14-bit VBAT ADC (AXP2101 reg 0x34: [5:0]=bits[13:8], reg 0x35: [7:0]=bits[7:0]) */
    uint8_t vbuf[2] = { 0, 0 };
    uint16_t vbat_mv = 0;
    if (axp_read_regs(0x34, vbuf, sizeof(vbuf)) == ESP_OK) {
        vbat_mv = (uint16_t)(((uint16_t)(vbuf[0] & 0x3Fu) << 8) | (uint16_t)vbuf[1]);
    }

    /* Read fuel gauge percentage (reg 0xA4 bits [6:0]: 0..100%) */
    uint8_t fg_val = 0;
    int pct = -1;
    esp_err_t fg_err = axp_read_reg(0xA4, &fg_val);
    if (fg_err == ESP_OK) {
        int raw_pct = (int)(fg_val & 0x7F);
        if (raw_pct > 0 && raw_pct <= 100) {
            pct = raw_pct;
        }
    }

    /* Fallback to linear interpolation from VBAT (3300 mV = 0%, 4200 mV = 100%) */
    if (pct <= 0 && vbat_mv > 0) {
        if (vbat_mv >= 4200u) {
            pct = 100;
        } else if (vbat_mv <= 3300u) {
            pct = 0;
        } else {
            pct = (int)((uint32_t)(vbat_mv - 3300u) * 100u / (4200u - 3300u));
        }
    }

    /* Read power status registers (0x00 bit 5: VBUS good; 0x01 [6:5]: current dir) */
    uint8_t val0 = 0;
    uint8_t val1 = 0;
    bool vbus_good = false;
    bool charging = false;
    if (axp_read_reg(0x00, &val0) == ESP_OK && axp_read_reg(0x01, &val1) == ESP_OK) {
        vbus_good = (val0 & (1u << 5)) != 0;
        uint8_t current_dir = (uint8_t)((val1 >> 5) & 0x03u); /* 01=charging, 10=discharging */
        charging = (current_dir == 0x01u) || (vbus_good && current_dir != 0x02u);
    } else if (fg_err != ESP_OK && vbat_mv == 0) {
        return false;
    }

    out->available = true;
    out->battery_pct = pct;
    out->vbat_mv = vbat_mv;
    out->charging = charging;
    out->vbus_present = vbus_good;

    ESP_LOGI(TAG, "PMIC: %d%% (%u mV) chg=%d vbus=%d raw_0xA4=0x%02X",
             out->battery_pct, (unsigned)out->vbat_mv,
             out->charging, out->vbus_present, fg_val);
    return true;
#else
    return false;
#endif
}

void power_pmic_prepare_deep_sleep(void)
{
#ifdef ESP_PLATFORM
    if (!s_pmic_ready || s_axp_dev == NULL) {
        return;
    }
    /* Disable AXP2101 ADC channels (reg 0x30) to minimize quiescent current;
     * never touch power-off (reg 0x10) or DCDC/LDO rails. */
    axp_write_reg(0x30, 0x00);

    /* Clear all pending IRQ status flags (regs 0x44..0x49) */
    for (uint8_t reg = 0x44; reg <= 0x49; reg++) {
        axp_write_reg(reg, 0xFF);
    }
    ESP_LOGI(TAG, "AXP2101 prepared for deep sleep (ADC off, IRQs 0x44..0x49 cleared)");
#endif
}
