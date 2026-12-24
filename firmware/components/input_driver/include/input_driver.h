#ifndef EPAPER_INPUT_DRIVER_H
#define EPAPER_INPUT_DRIVER_H

#include <stdbool.h>
#include <stdint.h>
#include "ui_state.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Waveshare ESP32-S3-ePaper-3.97 / ken2754/ESPresso Hardware Pin Mapping
 * All buttons are Active Low with internal pull-ups enabled.
 */
#define INPUT_GPIO_UP        4   /**< 3-way jog switch UP (RTC_GPIO4, Active Low) */
#define INPUT_GPIO_PUSH      5   /**< 3-way jog switch PUSH (RTC_GPIO5, Active Low) */
#define INPUT_GPIO_DOWN      6   /**< 3-way jog switch DOWN (RTC_GPIO6, Active Low) */
#define INPUT_GPIO_BOOT      0   /**< BOOT button (RTC_GPIO0, Active Low, EXT0 wake) */
#define INPUT_GPIO_AUDIO_PA  39  /**< Audio PA_EN (driven LOW and held across deep sleep) */

/* Polling & Debounce Timing (aligned with ESPresso 50 Hz poller) */
#define INPUT_POLL_INTERVAL_MS  20u    /**< 50 Hz poll period (20 ms) */
#define INPUT_DEBOUNCE_MS       50u    /**< Press debounce threshold (50 ms) */
#define INPUT_LONG_PRESS_MS     1000u  /**< UP / DOWN / PUSH long-press threshold (1 s) */
#define INPUT_BOOT_SYNC_MS      2000u  /**< BOOT long-press manual Wi-Fi sync threshold (2 s) */

/*
 * Bitmask flags for `raw_mask` passed to input_driver_step().
 * Bit = 1 means the physical button is currently pressed (GPIO level == 0).
 */
#define INPUT_BTN_UP    (1u << 0)
#define INPUT_BTN_PUSH  (1u << 1)
#define INPUT_BTN_DOWN  (1u << 2)
#define INPUT_BTN_BOOT  (1u << 3)
#define INPUT_BTN_COUNT 4u

/*
 * Ergonomic Button-to-UI Event Mapping (Categories, List & Reader screens):
 *
 *   Button | Short Press (>=50 ms, released)                                | Long Press (held)
 *   -------+----------------------------------------------------------------+----------------------------------------
 *   UP     | UI_EV_PREV                                                     | 1s -> UI_EV_TOGGLE_ORIENT
 *   DOWN   | UI_EV_NEXT                                                     | 1s -> UI_EV_TOGGLE_FONT
 *   PUSH   | Categories/List: UI_EV_SELECT / Reader: UI_EV_BACK             | 1s -> UI_EV_STAR
 *   BOOT   | Categories: UI_EV_NONE / List & Reader: UI_EV_STAR             | 2s -> latches manual Wi-Fi sync flag
 *          |                                                                |       (check input_driver_sync_requested())
 */

typedef struct {
    bool stable_pressed;
    uint32_t debounce_ms;
    uint32_t hold_ms;
    bool long_fired;
} input_btn_state_t;

typedef struct {
    input_btn_state_t buttons[INPUT_BTN_COUNT];
    bool sync_requested;
} input_driver_t;

/**
 * Release RTC GPIO holds and deinit RTC pads on GPIO4/5/6 and GPIO0 after
 * waking from deep sleep. Call early in app_main() before input_driver_init().
 * No-op on Linux host builds.
 */
void input_driver_prepare_boot(void);

/**
 * Prepare button and audio PA GPIOs for deep sleep:
 *   - Ensures Audio PA (GPIO39) is driven LOW and held across deep sleep.
 *   - Isolates non-wakeup rotary RTC GPIOs (GPIO4/5/6) to minimize leakage.
 * (GPIO0 is left for caller's EXT0 wakeup setup.)
 * No-op on Linux host builds.
 */
void input_driver_prepare_sleep(void);

/**
 * Initialize input_driver_t state and configure hardware GPIOs (under ESP_PLATFORM):
 *   - GPIO4/5/6 and GPIO0 as INPUT with internal pull-up.
 *   - GPIO39 (Audio PA) as OUTPUT driven LOW with gpio_hold_en() + gpio_deep_sleep_hold_en().
 */
bool input_driver_init(input_driver_t *drv);

/**
 * Pure-C debounce and short/long-press state machine step.
 * Suitable for deterministic host unit tests without ESP-IDF.
 *
 * @param drv      Driver state struct.
 * @param raw_mask Bitmask of currently pressed buttons (INPUT_BTN_*; 1 = pressed).
 * @param dt_ms    Elapsed time since previous step in milliseconds (e.g. 20 ms at 50 Hz).
 * @param screen   Current active UI screen (UI_SCREEN_CATEGORIES, UI_SCREEN_LIST, or UI_SCREEN_READER).
 * @return Logical ui_event_t emitted on this step, or UI_EV_NONE.
 */
ui_event_t input_driver_step(input_driver_t *drv,
                             uint8_t raw_mask,
                             uint32_t dt_ms,
                             ui_screen_t screen);

/**
 * Sample physical Active-Low GPIOs and return an INPUT_BTN_* bitmask (1 = pressed).
 * Returns 0 on Linux host builds.
 */
uint8_t input_driver_read_raw_mask(void);

/**
 * Convenience 50 Hz poll helper: reads hardware GPIOs and advances input_driver_step()
 * by INPUT_POLL_INTERVAL_MS (20 ms).
 */
ui_event_t input_driver_poll(input_driver_t *drv, ui_screen_t screen);

/**
 * Returns true if a BOOT 2-second long-press requested a manual Wi-Fi sync,
 * and clears the latched flag so each long-press triggers at most once.
 */
bool input_driver_sync_requested(input_driver_t *drv);

#ifdef __cplusplus
}
#endif

#endif /* EPAPER_INPUT_DRIVER_H */
