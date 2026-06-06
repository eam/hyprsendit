# hyprsendit — build via wayland-scanner + cc, no external libs beyond libwayland.

WAYLAND_PROTOCOLS := $(shell pkg-config --variable=pkgdatadir wayland-protocols)
WLR_PROTOCOLS     := $(shell pkg-config --variable=pkgdatadir wlr-protocols)
SCANNER           := $(shell pkg-config --variable=wayland_scanner wayland-scanner)
ifeq ($(SCANNER),)
SCANNER := wayland-scanner
endif

CC      ?= cc
CFLAGS  ?= -O2 -Wall -Wextra
CFLAGS  += -Ibuild $(shell pkg-config --cflags wayland-client jansson)
LDLIBS  := $(shell pkg-config --libs wayland-client jansson)

PROTO_XML := \
	$(WLR_PROTOCOLS)/unstable/wlr-layer-shell-unstable-v1.xml \
	$(WAYLAND_PROTOCOLS)/stable/xdg-shell/xdg-shell.xml \
	$(WAYLAND_PROTOCOLS)/unstable/xdg-output/xdg-output-unstable-v1.xml

# Map each XML to generated header + source under build/.
PROTO_NAMES := wlr-layer-shell-unstable-v1 xdg-shell xdg-output-unstable-v1
PROTO_HDR := $(addprefix build/,$(addsuffix -client-protocol.h,$(PROTO_NAMES)))
PROTO_SRC := $(addprefix build/,$(addsuffix -protocol.c,$(PROTO_NAMES)))

SRC := src/main.c src/hypr.c src/picker.c
OBJ := $(SRC:src/%.c=build/%.o) $(PROTO_SRC:build/%.c=build/%.o)

all: hyprsendit

# --- protocol code generation ---
build/wlr-layer-shell-unstable-v1-client-protocol.h: $(WLR_PROTOCOLS)/unstable/wlr-layer-shell-unstable-v1.xml | build
	$(SCANNER) client-header $< $@
build/wlr-layer-shell-unstable-v1-protocol.c: $(WLR_PROTOCOLS)/unstable/wlr-layer-shell-unstable-v1.xml | build
	$(SCANNER) private-code $< $@

build/xdg-shell-client-protocol.h: $(WAYLAND_PROTOCOLS)/stable/xdg-shell/xdg-shell.xml | build
	$(SCANNER) client-header $< $@
build/xdg-shell-protocol.c: $(WAYLAND_PROTOCOLS)/stable/xdg-shell/xdg-shell.xml | build
	$(SCANNER) private-code $< $@

build/xdg-output-unstable-v1-client-protocol.h: $(WAYLAND_PROTOCOLS)/unstable/xdg-output/xdg-output-unstable-v1.xml | build
	$(SCANNER) client-header $< $@
build/xdg-output-unstable-v1-protocol.c: $(WAYLAND_PROTOCOLS)/unstable/xdg-output/xdg-output-unstable-v1.xml | build
	$(SCANNER) private-code $< $@

# --- compilation ---
# Source objects depend on generated headers being present first.
build/%.o: src/%.c $(PROTO_HDR) | build
	$(CC) $(CFLAGS) -c $< -o $@

build/%.o: build/%.c $(PROTO_HDR) | build
	$(CC) $(CFLAGS) -c $< -o $@

hyprsendit: $(OBJ)
	$(CC) $(CFLAGS) -o $@ $(OBJ) $(LDLIBS)

build:
	mkdir -p build

clean:
	rm -rf build hyprsendit

.PHONY: all clean
