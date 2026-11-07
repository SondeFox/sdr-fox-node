# SPDX-License-Identifier: MIT OR Apache-2.0
#
# Host test of the X1 firmware's network side (see test_net.c):
#   make -C firmware-nrf52/host_test test
# Needs the lwIP checkout from ../tools/fetch_deps.sh.

TOP := ../..
FW := ..
LWIP := $(FW)/deps/lwip
LWIPDIR := $(LWIP)/src
-include $(LWIP)/src/Filelists.mk

CC ?= cc
BUILD := build
CPPFLAGS := -DHOST_TEST -Iinclude -I$(FW)/src -I$(TOP)/foxcore/include -I$(TOP)/firmware/main -I$(LWIP)/src/include
CFLAGS := -O1 -g -std=gnu11 -fsanitize=address,undefined -fno-omit-frame-pointer
WARN := -Wall -Wextra -Wno-unused-parameter
LDFLAGS := -fsanitize=address,undefined

OWN := $(FW)/src/dhcpd.c $(FW)/src/web.c $(FW)/src/rtltcp_srv.c $(FW)/src/iqengine.c $(FW)/src/store.c \
       $(FW)/src/log.c $(TOP)/foxcore/src/rtltcp.c $(TOP)/foxcore/src/iqpass.c $(TOP)/foxcore/src/iqconv.c \
       $(TOP)/firmware/main/settings_rules.c test_net.c
DEP := $(COREFILES) $(CORE4FILES) $(LWIPDIR)/netif/ethernet.c

obj = $(BUILD)/$(subst /,_,$(subst ..,_,$(basename $(1)))).o
OWN_OBJ := $(foreach s,$(OWN),$(call obj,$(s)))
DEP_OBJ := $(foreach s,$(DEP),$(call obj,$(s)))

define own_rule
$(call obj,$(1)): $(1) $(wildcard $(FW)/src/*.h) $(wildcard include/*.h)
	@mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) -c $$< -o $$@
endef
define dep_rule
$(call obj,$(1)): $(1)
	@mkdir -p $(BUILD)
	@$(CC) $(CPPFLAGS) $(CFLAGS) -w -c $$< -o $$@
endef
$(foreach s,$(OWN),$(eval $(call own_rule,$(s))))
$(foreach s,$(DEP),$(eval $(call dep_rule,$(s))))

$(BUILD)/test_net: $(OWN_OBJ) $(DEP_OBJ)
	$(CC) $(LDFLAGS) $^ -lm -o $@

test: $(BUILD)/test_net
	./$(BUILD)/test_net
	@python3 -m json.tool $(BUILD)/status.json >/dev/null && python3 -m json.tool $(BUILD)/config.json >/dev/null && \
	  echo "ok   status.json and config.json parse as JSON"

.PHONY: test
