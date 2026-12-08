# SPDX-License-Identifier: Apache-2.0
# Host build: core unit tests, foxsim (offline render / rtl_tcp simulator) and
# the portable on-device UI (docs/UI.md §12.1, §15).
CC ?= cc
CFLAGS ?= -O2 -g -std=c11 -Wall -Wextra -Wno-unused-parameter
CPPFLAGS += -I../foxcore/include -I.
LDLIBS += -lm -lpthread
BUILD := build

CORE_SRC := $(wildcard ../foxcore/src/*.c)
CORE_OBJ := $(patsubst ../foxcore/src/%.c,$(BUILD)/core_%.o,$(CORE_SRC))

# Portable UI files, compiled exactly as the firmware has them.
UI_DIR := ../firmware/main
QR_DIR := ../firmware/components/qrcodegen
UI_NAMES := settings_rules ui_button ui ui_view ui_raster ui_fb ui_wifi
UI_SRC := $(addprefix $(UI_DIR)/,$(addsuffix .c,$(UI_NAMES))) $(QR_DIR)/qrcodegen.c
UI_OBJ := $(patsubst %,$(BUILD)/fw_%.o,$(UI_NAMES)) $(BUILD)/fw_qrcodegen.o
UI_HDR := $(wildcard $(UI_DIR)/ui*.h) $(UI_DIR)/settings_types.h $(UI_DIR)/settings_rules.h \
          $(wildcard $(UI_DIR)/fonts/*.h) $(QR_DIR)/qrcodegen.h
UI_CPPFLAGS := -I$(UI_DIR) -I$(QR_DIR) -Itests
UI_CFLAGS := -O2 -g -std=c11 -Wall -Wextra
UI_TESTS := test_ui_button test_settings_rules test_ui test_ui_render

all: $(BUILD)/foxsim $(BUILD)/test_core $(BUILD)/test_lr20xx $(addprefix $(BUILD)/,$(UI_TESTS)) $(BUILD)/uisim

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/core_%.o: ../foxcore/src/%.c | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

$(BUILD)/%.o: %.c | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

$(BUILD)/test_%.o: tests/test_%.c | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

$(BUILD)/foxsim: $(BUILD)/foxsim.o $(BUILD)/sx_emul.o $(CORE_OBJ)
	$(CC) $^ $(LDLIBS) -o $@

$(BUILD)/test_core: $(BUILD)/test_core.o $(CORE_OBJ)
	$(CC) $^ $(LDLIBS) -o $@

# The LR20xx command layer is plain C; test it against a mock chip.
$(BUILD)/lr20xx.o: ../firmware/main/lr20xx.c ../firmware/main/lr20xx.h | $(BUILD)
	$(CC) $(CPPFLAGS) -I../firmware/main $(CFLAGS) -c $< -o $@

$(BUILD)/test_lr20xx.o: tests/test_lr20xx.c | $(BUILD)
	$(CC) $(CPPFLAGS) -I../firmware/main $(CFLAGS) -c $< -o $@

$(BUILD)/test_lr20xx: $(BUILD)/test_lr20xx.o $(BUILD)/lr20xx.o
	$(CC) $^ $(LDLIBS) -o $@

# ---- on-device UI ----------------------------------------------------------

$(BUILD)/fw_%.o: $(UI_DIR)/%.c $(UI_HDR) | $(BUILD)
	$(CC) $(UI_CPPFLAGS) $(UI_CFLAGS) -c $< -o $@

$(BUILD)/fw_qrcodegen.o: $(QR_DIR)/qrcodegen.c $(QR_DIR)/qrcodegen.h | $(BUILD)
	$(CC) $(UI_CPPFLAGS) $(UI_CFLAGS) -c $< -o $@

$(BUILD)/ui_test_%.o: tests/test_%.c tests/ui_fixtures.h $(UI_HDR) | $(BUILD)
	$(CC) $(UI_CPPFLAGS) $(UI_CFLAGS) -c $< -o $@

$(BUILD)/test_ui_button: $(BUILD)/ui_test_ui_button.o $(BUILD)/fw_ui_button.o $(BUILD)/fw_ui_fb.o
	$(CC) $^ $(LDLIBS) -o $@

$(BUILD)/test_settings_rules: $(BUILD)/ui_test_settings_rules.o $(BUILD)/fw_settings_rules.o
	$(CC) $^ $(LDLIBS) -o $@

$(BUILD)/test_ui: $(BUILD)/ui_test_ui.o $(UI_OBJ)
	$(CC) $^ $(LDLIBS) -o $@

$(BUILD)/test_ui_render: $(BUILD)/ui_test_ui_render.o $(UI_OBJ)
	$(CC) $^ $(LDLIBS) -o $@

# Interactive simulator (§15.6): the fixtures, view and raster of
# test_ui_render, with the simulator as its default mode.
$(BUILD)/ui_uisim.o: tests/test_ui_render.c tests/ui_fixtures.h $(UI_HDR) | $(BUILD)
	$(CC) $(UI_CPPFLAGS) $(UI_CFLAGS) -DUI_UISIM -c $< -o $@

$(BUILD)/uisim: $(BUILD)/ui_uisim.o $(UI_OBJ)
	$(CC) $^ $(LDLIBS) -o $@

# Short names for the UI binaries (make test_ui, make uisim, ...).
$(UI_TESTS) uisim: %: $(BUILD)/%

test: $(BUILD)/test_core $(BUILD)/test_lr20xx $(addprefix $(BUILD)/,$(UI_TESTS)) $(BUILD)/uisim
	./$(BUILD)/test_core
	./$(BUILD)/test_lr20xx
	./$(BUILD)/test_ui_button
	./$(BUILD)/test_settings_rules
	./$(BUILD)/test_ui
	./$(BUILD)/test_ui_render
	@$(MAKE) --no-print-directory uisim-smoke
	@$(MAKE) --no-print-directory qr-zbar
	@sh ../tools/check_licence.sh

# uisim scripted: tap to WI-FI, hold into its menu, walk away 31 s, then a
# 2 s press shown while still held (row 1: let go: Wi-Fi setup).
uisim-smoke: $(BUILD)/uisim
	@cd $(BUILD) && printf 's\nl\nt 31000\nd 2000\nq\n' | ./uisim --no-raster > uisim_smoke.txt
	@grep -q '^t=35.550 s  page:wifi  (button down)$$' $(BUILD)/uisim_smoke.txt && \
	  grep -q '^|let go: Wi-Fi setup  |$$' $(BUILD)/uisim_smoke.txt && test -s $(BUILD)/frame.pbm && \
	  echo "ok   uisim smoke (tap, hold, 31 s idle, held press; frame.pbm written)" || \
	  { echo "FAIL uisim smoke: see $(BUILD)/uisim_smoke.txt"; exit 1; }

# PBM of every golden screen (lit pixels white, as on the panel) for review,
# plus the expected payload next to each QR screen.
screens: $(BUILD)/test_ui_render
	mkdir -p $(BUILD)/screens
	./$(BUILD)/test_ui_render --screens $(BUILD)/screens

# Decode the QR screens with zbarimg when it is installed (optional).
qr-zbar: screens
	@if command -v zbarimg >/dev/null 2>&1; then \
	  for f in $(BUILD)/screens/qr_*.pbm; do \
	    want=$$(cat $${f%.pbm}.payload); \
	    got=$$(zbarimg -q --raw $$f | head -n 1); \
	    if [ "$$got" = "$$want" ]; then echo "ok   zbarimg $$f"; \
	    else echo "FAIL zbarimg $$f: got '$$got' want '$$want'"; exit 1; fi; \
	  done; \
	else echo "skip zbarimg not installed (tools/qr_decode_check.py decodes with zxing-cpp)"; fi

# Long monkey test: 100k timelines of 10 simulated minutes.
soak: $(BUILD)/test_ui
	./$(BUILD)/test_ui --soak

clean:
	rm -rf $(BUILD)

.PHONY: all test screens qr-zbar soak clean uisim-smoke $(UI_TESTS) uisim
