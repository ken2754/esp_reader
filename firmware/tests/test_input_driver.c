#include "test_harness.h"
#include "input_driver.h"

/* Helper: step N times at 20 ms (50 Hz) and return the first non-NONE event */
static ui_event_t step_n(input_driver_t *drv, uint8_t mask, int steps, ui_screen_t screen)
{
    ui_event_t got = UI_EV_NONE;
    for (int i = 0; i < steps; i++) {
        ui_event_t ev = input_driver_step(drv, mask, INPUT_POLL_INTERVAL_MS, screen);
        if (got == UI_EV_NONE && ev != UI_EV_NONE) {
            got = ev;
        }
    }
    return got;
}

static void test_input_debounce_rejects_glitch(void)
{
    input_driver_t drv;
    ASSERT_TRUE(input_driver_init(&drv));

    /* 40 ms pulse (< 50 ms INPUT_DEBOUNCE_MS) must be ignored on release */
    ASSERT_EQ(input_driver_step(&drv, INPUT_BTN_DOWN, 20, UI_SCREEN_LIST), UI_EV_NONE);
    ASSERT_EQ(input_driver_step(&drv, INPUT_BTN_DOWN, 20, UI_SCREEN_LIST), UI_EV_NONE);
    ASSERT_EQ(input_driver_step(&drv, 0, 20, UI_SCREEN_LIST), UI_EV_NONE);

    /* 60 ms pulse (>= 50 ms) emits UI_EV_NEXT on release */
    ASSERT_EQ(step_n(&drv, INPUT_BTN_DOWN, 3, UI_SCREEN_LIST), UI_EV_NONE);
    ASSERT_EQ(input_driver_step(&drv, 0, 20, UI_SCREEN_LIST), UI_EV_NEXT);
}

static void test_input_short_press_categories_list_and_reader(void)
{
    input_driver_t drv;
    ASSERT_TRUE(input_driver_init(&drv));

    /* Categories screen: UP -> PREV, DOWN -> NEXT, PUSH -> SELECT, BOOT -> NONE */
    ASSERT_EQ(step_n(&drv, INPUT_BTN_UP, 3, UI_SCREEN_CATEGORIES), UI_EV_NONE);
    ASSERT_EQ(input_driver_step(&drv, 0, 20, UI_SCREEN_CATEGORIES), UI_EV_PREV);

    ASSERT_EQ(step_n(&drv, INPUT_BTN_DOWN, 3, UI_SCREEN_CATEGORIES), UI_EV_NONE);
    ASSERT_EQ(input_driver_step(&drv, 0, 20, UI_SCREEN_CATEGORIES), UI_EV_NEXT);

    ASSERT_EQ(step_n(&drv, INPUT_BTN_PUSH, 3, UI_SCREEN_CATEGORIES), UI_EV_NONE);
    ASSERT_EQ(input_driver_step(&drv, 0, 20, UI_SCREEN_CATEGORIES), UI_EV_SELECT);

    ASSERT_EQ(step_n(&drv, INPUT_BTN_BOOT, 3, UI_SCREEN_CATEGORIES), UI_EV_NONE);
    ASSERT_EQ(input_driver_step(&drv, 0, 20, UI_SCREEN_CATEGORIES), UI_EV_NONE);

    /* List screen: UP -> PREV, DOWN -> NEXT, PUSH -> SELECT, BOOT -> STAR */
    ASSERT_EQ(step_n(&drv, INPUT_BTN_UP, 3, UI_SCREEN_LIST), UI_EV_NONE);
    ASSERT_EQ(input_driver_step(&drv, 0, 20, UI_SCREEN_LIST), UI_EV_PREV);

    ASSERT_EQ(step_n(&drv, INPUT_BTN_DOWN, 3, UI_SCREEN_LIST), UI_EV_NONE);
    ASSERT_EQ(input_driver_step(&drv, 0, 20, UI_SCREEN_LIST), UI_EV_NEXT);

    ASSERT_EQ(step_n(&drv, INPUT_BTN_PUSH, 3, UI_SCREEN_LIST), UI_EV_NONE);
    ASSERT_EQ(input_driver_step(&drv, 0, 20, UI_SCREEN_LIST), UI_EV_SELECT);

    ASSERT_EQ(step_n(&drv, INPUT_BTN_BOOT, 3, UI_SCREEN_LIST), UI_EV_NONE);
    ASSERT_EQ(input_driver_step(&drv, 0, 20, UI_SCREEN_LIST), UI_EV_STAR);

    /* Reader screen: UP -> PREV, DOWN -> NEXT, PUSH -> BACK, BOOT -> STAR */
    ASSERT_EQ(step_n(&drv, INPUT_BTN_UP, 3, UI_SCREEN_READER), UI_EV_NONE);
    ASSERT_EQ(input_driver_step(&drv, 0, 20, UI_SCREEN_READER), UI_EV_PREV);

    ASSERT_EQ(step_n(&drv, INPUT_BTN_DOWN, 3, UI_SCREEN_READER), UI_EV_NONE);
    ASSERT_EQ(input_driver_step(&drv, 0, 20, UI_SCREEN_READER), UI_EV_NEXT);

    ASSERT_EQ(step_n(&drv, INPUT_BTN_PUSH, 3, UI_SCREEN_READER), UI_EV_NONE);
    ASSERT_EQ(input_driver_step(&drv, 0, 20, UI_SCREEN_READER), UI_EV_BACK);

    ASSERT_EQ(step_n(&drv, INPUT_BTN_BOOT, 3, UI_SCREEN_READER), UI_EV_NONE);
    ASSERT_EQ(input_driver_step(&drv, 0, 20, UI_SCREEN_READER), UI_EV_STAR);
}

static void test_input_long_press_orient_font_star(void)
{
    input_driver_t drv;
    ASSERT_TRUE(input_driver_init(&drv));

    /* UP held 980 ms (49 * 20ms) -> no event yet; 50th step (1000 ms) -> TOGGLE_ORIENT */
    ASSERT_EQ(step_n(&drv, INPUT_BTN_UP, 49, UI_SCREEN_LIST), UI_EV_NONE);
    ASSERT_EQ(input_driver_step(&drv, INPUT_BTN_UP, 20, UI_SCREEN_LIST), UI_EV_TOGGLE_ORIENT);
    /* Holding further and releasing must NOT fire again or emit short press */
    ASSERT_EQ(step_n(&drv, INPUT_BTN_UP, 10, UI_SCREEN_LIST), UI_EV_NONE);
    ASSERT_EQ(input_driver_step(&drv, 0, 20, UI_SCREEN_LIST), UI_EV_NONE);

    /* DOWN held 1000 ms -> TOGGLE_FONT */
    ASSERT_EQ(step_n(&drv, INPUT_BTN_DOWN, 49, UI_SCREEN_READER), UI_EV_NONE);
    ASSERT_EQ(input_driver_step(&drv, INPUT_BTN_DOWN, 20, UI_SCREEN_READER), UI_EV_TOGGLE_FONT);
    ASSERT_EQ(input_driver_step(&drv, 0, 20, UI_SCREEN_READER), UI_EV_NONE);

    /* PUSH held 1000 ms -> STAR (in List screen) */
    ASSERT_EQ(step_n(&drv, INPUT_BTN_PUSH, 49, UI_SCREEN_LIST), UI_EV_NONE);
    ASSERT_EQ(input_driver_step(&drv, INPUT_BTN_PUSH, 20, UI_SCREEN_LIST), UI_EV_STAR);
    ASSERT_EQ(input_driver_step(&drv, 0, 20, UI_SCREEN_LIST), UI_EV_NONE);
    /* UP held 1000 ms on Categories -> TOGGLE_ORIENT */
    ASSERT_EQ(step_n(&drv, INPUT_BTN_UP, 49, UI_SCREEN_CATEGORIES), UI_EV_NONE);
    ASSERT_EQ(input_driver_step(&drv, INPUT_BTN_UP, 20, UI_SCREEN_CATEGORIES), UI_EV_TOGGLE_ORIENT);
    ASSERT_EQ(input_driver_step(&drv, 0, 20, UI_SCREEN_CATEGORIES), UI_EV_NONE);

    /* DOWN held 1000 ms on Categories -> TOGGLE_FONT */
    ASSERT_EQ(step_n(&drv, INPUT_BTN_DOWN, 49, UI_SCREEN_CATEGORIES), UI_EV_NONE);
    ASSERT_EQ(input_driver_step(&drv, INPUT_BTN_DOWN, 20, UI_SCREEN_CATEGORIES), UI_EV_TOGGLE_FONT);
    ASSERT_EQ(input_driver_step(&drv, 0, 20, UI_SCREEN_CATEGORIES), UI_EV_NONE);
}

static void test_input_boot_long_press_manual_sync(void)
{
    input_driver_t drv;
    ASSERT_TRUE(input_driver_init(&drv));

    ASSERT_TRUE(!input_driver_sync_requested(&drv));

    /* Hold BOOT for 1980 ms (99 * 20 ms) -> not yet triggered */
    ASSERT_EQ(step_n(&drv, INPUT_BTN_BOOT, 99, UI_SCREEN_READER), UI_EV_NONE);
    ASSERT_TRUE(!input_driver_sync_requested(&drv));

    /* 100th step reaches 2000 ms -> latches sync_requested, returns UI_EV_NONE */
    ASSERT_EQ(input_driver_step(&drv, INPUT_BTN_BOOT, 20, UI_SCREEN_READER), UI_EV_NONE);
    ASSERT_TRUE(input_driver_sync_requested(&drv));
    /* Flag must clear after being read once */
    ASSERT_TRUE(!input_driver_sync_requested(&drv));

    /* Releasing BOOT after 2s hold must NOT trigger UI_EV_BACK or re-latch sync */
    ASSERT_EQ(step_n(&drv, INPUT_BTN_BOOT, 5, UI_SCREEN_READER), UI_EV_NONE);
    ASSERT_EQ(input_driver_step(&drv, 0, 20, UI_SCREEN_READER), UI_EV_NONE);
    ASSERT_TRUE(!input_driver_sync_requested(&drv));

    /* BOOT 2s long-press also triggers manual sync from Categories screen */
    ASSERT_EQ(step_n(&drv, INPUT_BTN_BOOT, 99, UI_SCREEN_CATEGORIES), UI_EV_NONE);
    ASSERT_EQ(input_driver_step(&drv, INPUT_BTN_BOOT, 20, UI_SCREEN_CATEGORIES), UI_EV_NONE);
    ASSERT_TRUE(input_driver_sync_requested(&drv));
    ASSERT_EQ(input_driver_step(&drv, 0, 20, UI_SCREEN_CATEGORIES), UI_EV_NONE);
}

void run_input_driver_tests(void)
{
    RUN_TEST(test_input_debounce_rejects_glitch);
    RUN_TEST(test_input_short_press_categories_list_and_reader);
    RUN_TEST(test_input_long_press_orient_font_star);
    RUN_TEST(test_input_boot_long_press_manual_sync);
}
