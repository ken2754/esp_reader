#include "test_harness.h"

int g_tests_run = 0;
int g_tests_failed = 0;

int main(void)
{
    printf("=== Running epaper-news-reader firmware host unit tests ===\n");
    run_kinsoku_tests();
    run_layout_tests();
    run_font_renderer_tests();
    run_ui_state_tests();
    run_storage_tests();
    run_input_driver_tests();
    run_wifi_sync_tests();

    printf("=== Summary: %d tests run, %d failed ===\n", g_tests_run, g_tests_failed);
    return (g_tests_failed == 0) ? 0 : 1;
}
