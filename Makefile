CC              ?= cc
PREFIX          ?= /usr/local
SRC_DIR         := src
BUILD_DIR       := build
PROTO_DIR       := protocols
BIN_NAME        := fast-crop
TARGET          := $(BUILD_DIR)/$(BIN_NAME)

PKGS            := libsystemd libpng wayland-client wayland-cursor
PKG_CFLAGS      := $(shell pkg-config --cflags $(PKGS))
PKG_LIBS        := $(shell pkg-config --libs $(PKGS)) -lm

WL_SCANNER      := $(shell pkg-config --variable=wayland_scanner wayland-scanner)
WL_PROTO_DIR    := $(shell pkg-config --variable=pkgdatadir wayland-protocols)

VIEWPORTER_XML  := $(WL_PROTO_DIR)/stable/viewporter/viewporter.xml
XDG_SHELL_XML   := $(WL_PROTO_DIR)/stable/xdg-shell/xdg-shell.xml
XDG_OUTPUT_XML  := $(WL_PROTO_DIR)/unstable/xdg-output/xdg-output-unstable-v1.xml

SYS_LAYER_XML   := /usr/share/wlr-protocols/unstable/wlr-layer-shell-unstable-v1.xml
LOCAL_LAYER_XML := $(PROTO_DIR)/wlr-layer-shell-unstable-v1.xml
LAYER_SHELL_XML := $(if $(wildcard $(SYS_LAYER_XML)),$(SYS_LAYER_XML),$(LOCAL_LAYER_XML))

CFLAGS          := -std=c11 -O2 -Wall -Wextra -Wpedantic -Wshadow -I$(SRC_DIR) -I$(BUILD_DIR) $(PKG_CFLAGS)
PROTO_CFLAGS    := -std=c11 -O2 -I$(BUILD_DIR) $(PKG_CFLAGS)

APP_SRCS        := main.c capture.c image.c overlay.c
APP_OBJS        := $(patsubst %.c,$(BUILD_DIR)/%.o,$(APP_SRCS))

PROTO_NAMES     := viewporter xdg-shell xdg-output-unstable-v1 wlr-layer-shell-unstable-v1
PROTO_HDRS      := $(patsubst %,$(BUILD_DIR)/%-client-protocol.h,$(PROTO_NAMES))
PROTO_OBJS      := $(patsubst %,$(BUILD_DIR)/%-protocol.o,$(PROTO_NAMES))

.PHONY: all install clean

all: $(TARGET)

$(BUILD_DIR):
	mkdir -p $@

$(BUILD_DIR)/viewporter-client-protocol.h: $(VIEWPORTER_XML) | $(BUILD_DIR)
	$(WL_SCANNER) client-header $< $@
$(BUILD_DIR)/viewporter-protocol.c: $(VIEWPORTER_XML) | $(BUILD_DIR)
	$(WL_SCANNER) private-code $< $@

$(BUILD_DIR)/xdg-shell-client-protocol.h: $(XDG_SHELL_XML) | $(BUILD_DIR)
	$(WL_SCANNER) client-header $< $@
$(BUILD_DIR)/xdg-shell-protocol.c: $(XDG_SHELL_XML) | $(BUILD_DIR)
	$(WL_SCANNER) private-code $< $@

$(BUILD_DIR)/xdg-output-unstable-v1-client-protocol.h: $(XDG_OUTPUT_XML) | $(BUILD_DIR)
	$(WL_SCANNER) client-header $< $@
$(BUILD_DIR)/xdg-output-unstable-v1-protocol.c: $(XDG_OUTPUT_XML) | $(BUILD_DIR)
	$(WL_SCANNER) private-code $< $@

$(BUILD_DIR)/wlr-layer-shell-unstable-v1-client-protocol.h: $(LAYER_SHELL_XML) | $(BUILD_DIR)
	$(WL_SCANNER) client-header $< $@
$(BUILD_DIR)/wlr-layer-shell-unstable-v1-protocol.c: $(LAYER_SHELL_XML) | $(BUILD_DIR)
	$(WL_SCANNER) private-code $< $@

$(BUILD_DIR)/%-protocol.o: $(BUILD_DIR)/%-protocol.c $(PROTO_HDRS)
	$(CC) $(PROTO_CFLAGS) -c $< -o $@

$(BUILD_DIR)/%.o: $(SRC_DIR)/%.c $(SRC_DIR)/fast_crop.h $(PROTO_HDRS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(TARGET): $(APP_OBJS) $(PROTO_OBJS)
	$(CC) -O2 $^ -o $@ $(PKG_LIBS)

# KWin restricts ScreenShot2 to root-owned binaries paired with a root-owned
# .desktop file in /usr/local/share/applications (not shadowed in ~/.local).
install: $(TARGET)
	install -Dm755 -o root -g root $(TARGET) $(PREFIX)/bin/$(BIN_NAME)
	@if [ -f net.local.fast-crop.desktop ]; then \
		install -Dm644 -o root -g root net.local.fast-crop.desktop \
			$(PREFIX)/share/applications/net.local.fast-crop.desktop; \
	fi
	@echo "Installed. Now run (without sudo): kbuildsycoca6 --noincremental"

clean:
	rm -rf $(BUILD_DIR)
