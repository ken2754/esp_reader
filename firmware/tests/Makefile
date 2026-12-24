CC      := gcc
CFLAGS  := -std=c11 -Wall -Wextra -Werror -O2 -g \
           -I../components/epd_hal/include \
           -I../components/font_renderer/include \
           -I../components/input_driver/include \
           -I../components/kinsoku_layout/include \
           -I../components/power_pmic/include \
           -I../components/storage/include \
           -I../components/ui_state/include \
           -I../components/wifi_sync/include

COMP_SRCS := \
	../components/epd_hal/epd_hal.c \
	../components/font_renderer/font_renderer.c \
	../components/input_driver/input_driver.c \
	../components/kinsoku_layout/kinsoku.c \
	../components/kinsoku_layout/layout_engine.c \
	../components/power_pmic/power_pmic.c \
	../components/storage/storage.c \
	../components/ui_state/ui_state.c \
	../components/wifi_sync/wifi_sync.c

TEST_SRCS := \
	test_kinsoku.c \
	test_layout.c \
	test_font_renderer.c \
	test_ui_state.c \
	test_storage.c \
	test_input_driver.c \
	test_wifi_sync.c \
	test_main.c

OBJ_DIR    := .obj
COMP_OBJS  := $(patsubst %.c,$(OBJ_DIR)/%.o,$(notdir $(COMP_SRCS)))
TEST_OBJS  := $(patsubst %.c,$(OBJ_DIR)/%.o,$(notdir $(TEST_SRCS)))
STACK_FLAG := -Wstack-usage=2048

TARGET := run_tests

.PHONY: all test clean check-app-main

all: $(TARGET) check-app-main

$(OBJ_DIR):
	mkdir -p $(OBJ_DIR)

$(OBJ_DIR)/epd_hal.o: ../components/epd_hal/epd_hal.c | $(OBJ_DIR)
	$(CC) $(CFLAGS) $(STACK_FLAG) -c $< -o $@

$(OBJ_DIR)/font_renderer.o: ../components/font_renderer/font_renderer.c | $(OBJ_DIR)
	$(CC) $(CFLAGS) $(STACK_FLAG) -c $< -o $@

$(OBJ_DIR)/input_driver.o: ../components/input_driver/input_driver.c | $(OBJ_DIR)
	$(CC) $(CFLAGS) $(STACK_FLAG) -c $< -o $@

$(OBJ_DIR)/kinsoku.o: ../components/kinsoku_layout/kinsoku.c | $(OBJ_DIR)
	$(CC) $(CFLAGS) $(STACK_FLAG) -c $< -o $@

$(OBJ_DIR)/layout_engine.o: ../components/kinsoku_layout/layout_engine.c | $(OBJ_DIR)
	$(CC) $(CFLAGS) $(STACK_FLAG) -c $< -o $@

$(OBJ_DIR)/power_pmic.o: ../components/power_pmic/power_pmic.c | $(OBJ_DIR)
	$(CC) $(CFLAGS) $(STACK_FLAG) -c $< -o $@

$(OBJ_DIR)/storage.o: ../components/storage/storage.c | $(OBJ_DIR)
	$(CC) $(CFLAGS) $(STACK_FLAG) -c $< -o $@

$(OBJ_DIR)/ui_state.o: ../components/ui_state/ui_state.c | $(OBJ_DIR)
	$(CC) $(CFLAGS) $(STACK_FLAG) -c $< -o $@

$(OBJ_DIR)/wifi_sync.o: ../components/wifi_sync/wifi_sync.c | $(OBJ_DIR)
	$(CC) $(CFLAGS) $(STACK_FLAG) -c $< -o $@

$(OBJ_DIR)/%.o: %.c | $(OBJ_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

check-app-main: ../main/app_main.c | $(OBJ_DIR)
	$(CC) $(CFLAGS) $(STACK_FLAG) -c $< -o $(OBJ_DIR)/app_main.o

$(TARGET): $(COMP_OBJS) $(TEST_OBJS) check-app-main
	$(CC) $(CFLAGS) -o $@ $(COMP_OBJS) $(TEST_OBJS)

test: $(TARGET)
	./$(TARGET)

clean:
	rm -rf $(TARGET) $(OBJ_DIR)
