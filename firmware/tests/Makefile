CC      := gcc
CFLAGS  := -std=c11 -Wall -Wextra -Werror -O2 -g \
           -I../components/epd_hal/include \
           -I../components/font_renderer/include \
           -I../components/input_driver/include \
           -I../components/kinsoku_layout/include \
           -I../components/storage/include \
           -I../components/ui_state/include \
           -I../components/wifi_sync/include

SRCS := \
	../components/epd_hal/epd_hal.c \
	../components/font_renderer/font_renderer.c \
	../components/input_driver/input_driver.c \
	../components/kinsoku_layout/kinsoku.c \
	../components/kinsoku_layout/layout_engine.c \
	../components/storage/storage.c \
	../components/ui_state/ui_state.c \
	../components/wifi_sync/wifi_sync.c \
	test_kinsoku.c \
	test_layout.c \
	test_font_renderer.c \
	test_ui_state.c \
	test_storage.c \
	test_input_driver.c \
	test_wifi_sync.c \
	test_main.c

TARGET := run_tests

.PHONY: all test clean

all: $(TARGET)

$(TARGET): $(SRCS)
	$(CC) $(CFLAGS) -o $@ $(SRCS)

test: $(TARGET)
	./$(TARGET)

clean:
	rm -f $(TARGET)
