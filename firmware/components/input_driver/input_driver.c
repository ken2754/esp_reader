#include "input_driver.h"

#include <string.h>

#ifdef ESP_PLATFORM
#include "driver/gpio.h"
#include "driver/rtc_io.h"
#include "esp_log.h"

static const char *TAG = "input_driver";
#endif

enum {
    BTN_IDX_UP   = 0,
    BTN_IDX_PUSH = 1,
    BTN_IDX_DOWN = 2,
    BTN_IDX_BOOT = 3
};

static const uint8_t k_btn_masks[INPUT_BTN_COUNT] = {
    INPUT_BTN_UP,
    INPUT_BTN_PUSH,
    INPUT_BTN_DOWN,
    INPUT_BTN_BOOT
};

static uint32_t long_press_threshold_ms(unsigned idx)
{
    return (idx == BTN_IDX_BOOT) ? INPUT_BOOT_SYNC_MS : INPUT_LONG_PRESS_MS;
}

static ui_event_t map_short_press(unsigned idx, ui_screen_t screen)
{
    switch (idx) {
    case BTN_IDX_UP:
        return UI_EV_PREV;
    case BTN_IDX_DOWN:
        return UI_EV_NEXT;
    case BTN_IDX_PUSH:
        return (screen == UI_SCREEN_READER) ? UI_EV_BACK : UI_EV_SELECT;
    case BTN_IDX_BOOT:
        return (screen == UI_SCREEN_CATEGORIES) ? UI_EV_NONE : UI_EV_STAR;
    default:
        return UI_EV_NONE;
    }
}

static ui_event_t map_long_press(input_driver_t *drv, unsigned idx)
{
    switch (idx) {
    case BTN_IDX_UP:
        return UI_EV_TOGGLE_ORIENT;
    case BTN_IDX_DOWN:
        return UI_EV_TOGGLE_FONT;
    case BTN_IDX_PUSH:
        return UI_EV_STAR;
    case BTN_IDX_BOOT:
        drv->sync_requested = true;
        return UI_EV_NONE;
    default:
        return UI_EV_NONE;
    }
}

void input_driver_prepare_boot(void)
{
#ifdef ESP_PLATFORM
    /* Release RTC GPIO holds/isolation from previous deep sleep before gpio_config */
    rtc_gpio_hold_dis((gpio_num_t)INPUT_GPIO_UP);
    rtc_gpio_hold_dis((gpio_num_t)INPUT_GPIO_PUSH);
    rtc_gpio_hold_dis((gpio_num_t)INPUT_GPIO_DOWN);
    rtc_gpio_hold_dis((gpio_num_t)INPUT_GPIO_BOOT);

    rtc_gpio_deinit((gpio_num_t)INPUT_GPIO_UP);
    rtc_gpio_deinit((gpio_num_t)INPUT_GPIO_PUSH);
    rtc_gpio_deinit((gpio_num_t)INPUT_GPIO_DOWN);
    rtc_gpio_deinit((gpio_num_t)INPUT_GPIO_BOOT);
#endif
}

void input_driver_prepare_sleep(void)
{
#ifdef ESP_PLATFORM
    /* Keep Audio PA (GPIO39) driven LOW and held across deep sleep */
    gpio_set_level((gpio_num_t)INPUT_GPIO_AUDIO_PA, 0);
    gpio_hold_en((gpio_num_t)INPUT_GPIO_AUDIO_PA);
    gpio_deep_sleep_hold_en();

    /* Isolate non-wakeup rotary RTC GPIOs to minimize deep sleep leakage */
    rtc_gpio_isolate((gpio_num_t)INPUT_GPIO_UP);
    rtc_gpio_isolate((gpio_num_t)INPUT_GPIO_PUSH);
    rtc_gpio_isolate((gpio_num_t)INPUT_GPIO_DOWN);
#endif
}

bool input_driver_init(input_driver_t *drv)
{
    if (!drv) {
        return false;
    }
    memset(drv, 0, sizeof(*drv));

#ifdef ESP_PLATFORM
    /* Configure Active-Low jog switch (GPIO4/5/6) + BOOT (GPIO0) with internal pull-ups */
    gpio_config_t btn_conf = {
        .pin_bit_mask = (1ULL << INPUT_GPIO_UP) |
                        (1ULL << INPUT_GPIO_PUSH) |
                        (1ULL << INPUT_GPIO_DOWN) |
                        (1ULL << INPUT_GPIO_BOOT),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t err = gpio_config(&btn_conf);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to configure input GPIOs: %s", esp_err_to_name(err));
        return false;
    }

    /* Drive Audio PA (GPIO39) LOW and hold LOW (silent news reader; prevents pop/leakage) */
    gpio_hold_dis((gpio_num_t)INPUT_GPIO_AUDIO_PA);
    gpio_config_t pa_conf = {
        .pin_bit_mask = (1ULL << INPUT_GPIO_AUDIO_PA),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    err = gpio_config(&pa_conf);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to configure Audio PA GPIO%d: %s",
                 INPUT_GPIO_AUDIO_PA, esp_err_to_name(err));
        return false;
    }
    gpio_set_level((gpio_num_t)INPUT_GPIO_AUDIO_PA, 0);
    gpio_hold_en((gpio_num_t)INPUT_GPIO_AUDIO_PA);
    gpio_deep_sleep_hold_en();

    ESP_LOGI(TAG, "Input driver initialized (UP=%d PUSH=%d DOWN=%d BOOT=%d, PA_EN=%d held LOW)",
             INPUT_GPIO_UP, INPUT_GPIO_PUSH, INPUT_GPIO_DOWN, INPUT_GPIO_BOOT, INPUT_GPIO_AUDIO_PA);
#endif
    return true;
}

ui_event_t input_driver_step(input_driver_t *drv,
                             uint8_t raw_mask,
                             uint32_t dt_ms,
                             ui_screen_t screen)
{
    if (!drv) {
        return UI_EV_NONE;
    }

    ui_event_t emitted = UI_EV_NONE;

    for (unsigned i = 0; i < INPUT_BTN_COUNT; i++) {
        input_btn_state_t *b = &drv->buttons[i];
        const bool raw_pressed = (raw_mask & k_btn_masks[i]) != 0;
        const uint32_t long_ms = long_press_threshold_ms(i);

        if (raw_pressed) {
            if (!b->stable_pressed) {
                b->debounce_ms += dt_ms;
                if (b->debounce_ms >= INPUT_DEBOUNCE_MS) {
                    b->stable_pressed = true;
                    b->hold_ms = b->debounce_ms;
                    b->debounce_ms = 0;
                    b->long_fired = false;

                    if (b->hold_ms >= long_ms) {
                        b->long_fired = true;
                        ui_event_t ev = map_long_press(drv, i);
                        if (emitted == UI_EV_NONE && ev != UI_EV_NONE) {
                            emitted = ev;
                        }
                    }
                }
            } else {
                b->hold_ms += dt_ms;
                if (!b->long_fired && b->hold_ms >= long_ms) {
                    b->long_fired = true;
                    ui_event_t ev = map_long_press(drv, i);
                    if (emitted == UI_EV_NONE && ev != UI_EV_NONE) {
                        emitted = ev;
                    }
                }
            }
        } else {
            if (b->stable_pressed) {
                if (!b->long_fired) {
                    ui_event_t ev = map_short_press(i, screen);
                    if (emitted == UI_EV_NONE && ev != UI_EV_NONE) {
                        emitted = ev;
                    }
                }
                b->stable_pressed = false;
                b->hold_ms = 0;
                b->long_fired = false;
            }
            b->debounce_ms = 0;
        }
    }

    return emitted;
}

uint8_t input_driver_read_raw_mask(void)
{
#ifdef ESP_PLATFORM
    uint8_t mask = 0;
    if (gpio_get_level((gpio_num_t)INPUT_GPIO_UP) == 0)   mask |= INPUT_BTN_UP;
    if (gpio_get_level((gpio_num_t)INPUT_GPIO_PUSH) == 0) mask |= INPUT_BTN_PUSH;
    if (gpio_get_level((gpio_num_t)INPUT_GPIO_DOWN) == 0) mask |= INPUT_BTN_DOWN;
    if (gpio_get_level((gpio_num_t)INPUT_GPIO_BOOT) == 0) mask |= INPUT_BTN_BOOT;
    return mask;
#else
    return 0;
#endif
}

ui_event_t input_driver_poll(input_driver_t *drv, ui_screen_t screen)
{
    return input_driver_step(drv, input_driver_read_raw_mask(), INPUT_POLL_INTERVAL_MS, screen);
}

bool input_driver_sync_requested(input_driver_t *drv)
{
    if (!drv) {
        return false;
    }
    bool req = drv->sync_requested;
    drv->sync_requested = false;
    return req;
}
