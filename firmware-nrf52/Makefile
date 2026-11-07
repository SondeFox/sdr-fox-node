# SPDX-License-Identifier: MIT OR Apache-2.0
#
# sdr-fox-node for the Seeed SenseCAP MeshTracker X1 (nRF52840 + LR2021).
# Bare metal: nrfx MDK registers, TinyUSB (CDC-NCM + CDC-ACM), lwIP NO_SYS.
#
#   make deps                fetch TinyUSB, lwIP, nrfx and CMSIS at pinned commits
#   make                     build/sdr-fox-node-x1.{elf,hex,uf2,zip}
#   make flash [PORT=/dev/cu.usbmodemXXXX]
#                            1200-baud touch, then adafruit-nrfutil serial DFU
#   make USB_CONSOLE=0       network device only (no CDC-ACM console)
#
# Toolchain: arm-none-eabi-gcc (PlatformIO's GCC 12.3 is used when present).

TOP := ..
DEPS := deps
TUSB := $(DEPS)/tinyusb
LWIP := $(DEPS)/lwip
NRFX := $(DEPS)/nrfx
BUILD := build
NAME := sdr-fox-node-x1
USB_CONSOLE ?= 1

PIO_GCC := $(HOME)/.platformio/packages/toolchain-gccarmnoneeabi/bin
CROSS ?= $(if $(wildcard $(PIO_GCC)/arm-none-eabi-gcc),$(PIO_GCC)/arm-none-eabi-,arm-none-eabi-)
CC := $(CROSS)gcc
OBJCOPY := $(CROSS)objcopy
SIZE := $(CROSS)size
PYTHON ?= python3
PIO_NRFUTIL := $(HOME)/.platformio/packages/tool-adafruit-nrfutil/adafruit-nrfutil.py
NRFUTIL ?= $(if $(wildcard $(PIO_NRFUTIL)),$(PYTHON) $(PIO_NRFUTIL),adafruit-nrfutil)

ARCH := -mcpu=cortex-m4 -mthumb -mfloat-abi=hard -mfpu=fpv4-sp-d16
DEFS := -DNRF52840_XXAA -DCFG_TUSB_MCU=OPT_MCU_NRF5X -D__STARTUP_CLEAR_BSS -D__START=main \
        -D__STACK_SIZE=8192 -D__HEAP_SIZE=4096 -DUSB_CONSOLE=$(USB_CONSOLE)
INC := -Isrc -I$(TOP)/foxcore/include -I$(TOP)/firmware/main \
       -I$(TUSB)/src -I$(TUSB)/hw/bsp/nrf/nrfx_config \
       -I$(NRFX) -I$(NRFX)/mdk -I$(NRFX)/hal -I$(NRFX)/drivers/include -I$(NRFX)/drivers -I$(NRFX)/soc \
       -I$(LWIP)/src/include -I$(NRFX)/templates -I$(DEPS)/cmsis/CMSIS/Core/Include
OPT := -O2 -g -ffunction-sections -fdata-sections -fno-common
CFLAGS_OWN := $(ARCH) $(OPT) $(DEFS) $(INC) -std=gnu11 -Wall -Wextra -Wno-unused-parameter
CFLAGS_DEP := $(ARCH) $(OPT) $(DEFS) $(INC) -std=gnu11 -w
LDFLAGS := $(ARCH) -T ld/x1_app.ld -L$(NRFX)/mdk -nostartfiles -Wl,--gc-sections \
           --specs=nano.specs --specs=nosys.specs -u _printf_float -Wl,-Map=$(BUILD)/$(NAME).map \
           -Wl,--print-memory-usage -Wl,--no-warn-rwx-segments
LDLIBS := -lm

OWN_SRC := $(wildcard src/*.c) \
           $(TOP)/foxcore/src/rtltcp.c $(TOP)/foxcore/src/iqpass.c $(TOP)/foxcore/src/iqconv.c \
           $(TOP)/firmware/main/lr20xx.c $(TOP)/firmware/main/settings_rules.c

LWIPDIR := $(LWIP)/src
-include $(LWIP)/src/Filelists.mk # absent until `make deps`
DEP_SRC := $(TUSB)/src/tusb.c $(TUSB)/src/common/tusb_fifo.c $(TUSB)/src/device/usbd.c \
           $(TUSB)/src/class/cdc/cdc_device.c \
           $(TUSB)/src/class/net/ncm_device.c $(TUSB)/src/portable/nordic/nrf5x/dcd_nrf5x.c \
           $(COREFILES) $(CORE4FILES) $(LWIPDIR)/netif/ethernet.c $(MDNSFILES) \
           $(NRFX)/mdk/system_nrf52840.c
ASM_SRC := $(NRFX)/mdk/gcc_startup_nrf52840.S

obj = $(BUILD)/obj/$(subst ..,_,$(basename $(1))).o
OWN_OBJ := $(foreach s,$(OWN_SRC),$(call obj,$(s)))
DEP_OBJ := $(foreach s,$(DEP_SRC),$(call obj,$(s)))
ASM_OBJ := $(foreach s,$(ASM_SRC),$(call obj,$(s)))

all: $(BUILD)/$(NAME).hex $(BUILD)/$(NAME).uf2 $(BUILD)/$(NAME).zip

deps:
	./tools/fetch_deps.sh

define own_rule
$(call obj,$(1)): $(1)
	@mkdir -p $$(dir $$@)
	@echo "  CC  $(1)"
	@$(CC) $(CFLAGS_OWN) -MMD -MP -c $$< -o $$@
endef
define dep_rule
$(call obj,$(1)): $(1)
	@mkdir -p $$(dir $$@)
	@echo "  CC  $(1)"
	@$(CC) $(CFLAGS_DEP) -MMD -MP -c $$< -o $$@
endef
define asm_rule
$(call obj,$(1)): $(1)
	@mkdir -p $$(dir $$@)
	@echo "  AS  $(1)"
	@$(CC) $(ARCH) $(DEFS) -x assembler-with-cpp -c $$< -o $$@
endef
$(foreach s,$(OWN_SRC),$(eval $(call own_rule,$(s))))
$(foreach s,$(DEP_SRC),$(eval $(call dep_rule,$(s))))
$(foreach s,$(ASM_SRC),$(eval $(call asm_rule,$(s))))

$(BUILD)/$(NAME).elf: $(OWN_OBJ) $(DEP_OBJ) $(ASM_OBJ) ld/x1_app.ld
	@echo "  LD  $@"
	@$(CC) $(LDFLAGS) $(OWN_OBJ) $(DEP_OBJ) $(ASM_OBJ) $(LDLIBS) -o $@
	@$(SIZE) $@

$(BUILD)/$(NAME).hex: $(BUILD)/$(NAME).elf
	@$(OBJCOPY) -O ihex $< $@

$(BUILD)/$(NAME).uf2: $(BUILD)/$(NAME).hex tools/uf2conv.py
	@$(PYTHON) tools/uf2conv.py $< -o $@

# Serial DFU package for adafruit-nrfutil (any SoftDevice: 0xFFFE).
$(BUILD)/$(NAME).zip: $(BUILD)/$(NAME).hex
	@$(NRFUTIL) dfu genpkg --dev-type 0x0052 --sd-req 0xFFFE --application $< $@ >/dev/null
	@echo "  PKG $@"

# 1200-baud touch, then serial DFU on whichever port the bootloader comes up as.
flash: $(BUILD)/$(NAME).zip
	NRFUTIL="$(NRFUTIL)" ./tools/flash.sh $< $(PORT)

clean:
	rm -r -f build

-include $(OWN_OBJ:.o=.d) $(DEP_OBJ:.o=.d)

.PHONY: all deps flash clean
