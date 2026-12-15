CC = gcc
CFLAGS = -Wall -Wextra -O2 -g
LDFLAGS = -lm -lwayland-client -lcairo -levdev -ludev -ljson-c -pthread

SRC_DIR = src
BUILD_DIR = build

SRCS = $(addprefix $(SRC_DIR)/,main.c trail.c input.c capture.c desktop-sensor.c \
       focus-source.c focus-watch.c wlr-focus.c wlr-foreign-toplevel-client-protocol.c \
       wlr-layer-shell-client-protocol.c xdg-shell-client-protocol.c xdg-output-client-protocol.c)
OBJS = $(patsubst $(SRC_DIR)/%.c,$(BUILD_DIR)/%.o,$(SRCS))
TARGET = mouse-trail

WAYLAND_CFLAGS = $(shell pkg-config --cflags wayland-client 2>/dev/null || echo "")
CAIRO_CFLAGS = $(shell pkg-config --cflags cairo 2>/dev/null || echo "")
EVDEV_CFLAGS = $(shell pkg-config --cflags libevdev 2>/dev/null || echo "")
UDEV_CFLAGS = $(shell pkg-config --cflags libudev 2>/dev/null || echo "")
JSON_CFLAGS = $(shell pkg-config --cflags json-c)
INCLUDES = -I$(SRC_DIR) $(WAYLAND_CFLAGS) $(CAIRO_CFLAGS) $(EVDEV_CFLAGS) $(UDEV_CFLAGS) $(JSON_CFLAGS)

.PHONY: all clean test input-probe

all: $(TARGET)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/%.o: $(SRC_DIR)/%.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) -MMD -MP $(INCLUDES) -c $< -o $@

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

-include $(OBJS:.o=.d)

test: $(filter-out $(BUILD_DIR)/main.o,$(OBJS)) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -DTRAIL_TEST -I$(SRC_DIR) $(SRC_DIR)/trail.c -o $(BUILD_DIR)/trail_test -lm
	$(BUILD_DIR)/trail_test
	$(CC) $(CFLAGS) -DINPUT_TEST $(INCLUDES) $(SRC_DIR)/input.c -o $(BUILD_DIR)/input_test -levdev -ludev -pthread
	$(BUILD_DIR)/input_test
	$(CC) $(CFLAGS) -DCAPTURE_TEST -I$(SRC_DIR) $(SRC_DIR)/capture.c -o $(BUILD_DIR)/capture_test
	$(BUILD_DIR)/capture_test
	$(CC) $(CFLAGS) $(INCLUDES) tests/render-dirty.c $^ -o $(BUILD_DIR)/render_dirty $(LDFLAGS)
	$(BUILD_DIR)/render_dirty
	$(CC) $(CFLAGS) $(INCLUDES) tests/layer-surfaces.c $(filter-out $(BUILD_DIR)/desktop-sensor.o,$^) -o $(BUILD_DIR)/layer_surfaces $(LDFLAGS)
	$(BUILD_DIR)/layer_surfaces
	$(CC) $(CFLAGS) $(INCLUDES) -DFOCUS_SOURCE_TEST $(SRC_DIR)/focus-source.c -o $(BUILD_DIR)/focus_source_test
	$(BUILD_DIR)/focus_source_test
	$(CC) $(CFLAGS) $(INCLUDES) tests/niri-watch.c $(BUILD_DIR)/focus-watch.o -o $(BUILD_DIR)/niri_watch_test -ljson-c
	$(BUILD_DIR)/niri_watch_test
	$(CC) $(CFLAGS) $(INCLUDES) tests/native-focus.c $(BUILD_DIR)/focus-watch.o -o $(BUILD_DIR)/native_focus_test -ljson-c
	$(BUILD_DIR)/native_focus_test
	$(CC) $(CFLAGS) $(INCLUDES) tests/wlr-focus.c $(BUILD_DIR)/wlr-focus.o $(BUILD_DIR)/wlr-foreign-toplevel-client-protocol.o -o $(BUILD_DIR)/wlr_focus_test -lwayland-client
	$(BUILD_DIR)/wlr_focus_test

# Read-only live-input probe; not part of sandboxed unit tests.
input-probe: | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(INCLUDES) tests/input-probe.c $(SRC_DIR)/input.c -o $(BUILD_DIR)/input_probe -levdev -ludev -pthread
	$(BUILD_DIR)/input_probe

clean:
	remove-without-permission -rf $(BUILD_DIR) $(TARGET)
