#ifndef EPAPER_POWER_PMIC_H
#define EPAPER_POWER_PMIC_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Waveshare ESP32-S3-ePaper-3.97 / ken2754/ESPresso AXP2101 PMIC mapping:
 *   I2C_NUM_0, SDA=GPIO41, SCL=GPIO42, 100 kHz, 7-bit address 0x34.
 */
#define POWER_PMIC_I2C_PORT      0
#define POWER_PMIC_I2C_SDA_GPIO  41
#define POWER_PMIC_I2C_SCL_GPIO  42
#define POWER_PMIC_I2C_FREQ_HZ   100000u
#define POWER_PMIC_I2C_ADDR      0x34u

typedef struct {
    bool available;      /**< True if AXP2101 responded on I2C */
    int battery_pct;     /**< 0..100, or -1 if unavailable */
    uint16_t vbat_mv;    /**< Battery voltage in mV (14-bit ADC reg 0x34), 0 if unavailable */
    bool charging;       /**< True if actively charging or VBUS good and not discharging */
    bool vbus_present;   /**< True if VBUS good (reg 0x00 bit 5) */
} power_status_t;

/**
 * Initialize AXP2101 PMIC over I2C_NUM_0 (SDA=GPIO41, SCL=GPIO42, 100 kHz)
 * and enable ADC channels (0x30=0x37) + fuel gauge (0xA1=0x01).
 * Returns false on Linux host builds or if the PMIC is unreachable.
 */
bool power_pmic_init(void);

/**
 * Read current battery percentage (fuel gauge 0xA4 with 3300-4200 mV 14-bit
 * VBAT ADC 0x34 fallback), voltage, charging state, and VBUS presence.
 * On host builds or when PMIC is unavailable, fills `out` with safe defaults
 * (`available = false`, `battery_pct = -1`) and returns false.
 */
bool power_pmic_read(power_status_t *out);

/**
 * Prepare AXP2101 for ESP32-S3 deep sleep:
 *   - Disables ADC channels (reg 0x30 = 0x00) to reduce quiescent current.
 *   - Clears pending IRQ status registers (regs 0x44..0x49 = 0xFF).
 * Never issues a power-off command (reg 0x10).
 * No-op on Linux host builds or when PMIC is unavailable.
 */
void power_pmic_prepare_deep_sleep(void);

#ifdef __cplusplus
}
#endif

#endif /* EPAPER_POWER_PMIC_H */
