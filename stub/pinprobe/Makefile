# SPDX-License-Identifier: MIT
# Copyright (c) 2026 The RadioFoundry Authors
# The GD32F30x pin probe (docs/spec/pin-probe.md): an application image with no board knowledge, driven by
# tools/pinprobe.py. APP_BASE is where the radio's vendor bootloader starts the application; there is no default.
#
#   make -C stub/pinprobe APP_BASE=0x08004000 [USB_PULLUP=PE2:1]    build/pinprobe/pinprobe_<APP_BASE>[_<pin>].bin
#
# USB_PULLUP: the pin that switches the board's D+ pull-up and its active level, when the board has one. Without it
# the host never sees a probe on such a board
ROOT := ../..
TP_ROOT := $(ROOT)
include $(ROOT)/platform/third_party.mk
$(TP_CHECK)
ARM_GCC_DIR ?= $(firstword $(wildcard $(HOME)/opt/arm-gnu-toolchain-*-arm-none-eabi/bin/) /usr/bin/)
CROSS ?= $(ARM_GCC_DIR)arm-none-eabi-
CC := $(CROSS)gcc
OBJCOPY := $(CROSS)objcopy
BUILD ?= $(ROOT)/build/pinprobe
ifeq ($(APP_BASE),)
$(error APP_BASE is required: the address the radio's vendor bootloader starts the application at)
endif

CFLAGS := -mcpu=cortex-m4 -mthumb -mfloat-abi=soft -Os -std=gnu11 -ffreestanding -fno-builtin -ffunction-sections \
	-fdata-sections -fno-common -Wall -Wextra -Wshadow -Wstrict-prototypes \
	-I../gd32f30x -I$(ROOT)/platform/gd32f30x $(call TP_INCLUDES,-I$(ROOT)/third_party/cmsis-core/Include) \
	$(TP_PREFIX_MAP)
LDFLAGS := -mcpu=cortex-m4 -mthumb -mfloat-abi=soft -Os -nostdlib -nostartfiles -Wl,--gc-sections -T pinprobe.ld \
	-Wl,--defsym=APP_BASE=$(APP_BASE) -Wl,-Map=$(BUILD)/pinprobe.map -Wl,--print-memory-usage -Wl,--no-warn-rwx-segments

SRC := pinprobe_main.c gd32stub_usb.c
OBJ := $(patsubst %.c,$(BUILD)/%.o,$(SRC))
vpath gd32stub_usb.c ../gd32f30x
OUT := $(BUILD)/pinprobe_$(APP_BASE).bin
ifneq ($(USB_PULLUP),)
PU_PORT := $(shell echo '$(USB_PULLUP)' | sed -n 's/^P\([A-E]\)[0-9]*:[01]$$/\1/p' | tr ABCDE 01234)
PU_PIN := $(shell echo '$(USB_PULLUP)' | sed -n 's/^P[A-E]\([0-9]*\):[01]$$/\1/p')
PU_LEVEL := $(shell echo '$(USB_PULLUP)' | sed -n 's/^P[A-E][0-9]*:\([01]\)$$/\1/p')
ifeq ($(PU_LEVEL),)
$(error USB_PULLUP is a pin and its active level, like PE2:1)
endif
CFLAGS += -DPP_PULLUP_PORT=$(PU_PORT) -DPP_PULLUP_PIN=$(PU_PIN) -DPP_PULLUP_LEVEL=$(PU_LEVEL)
OUT := $(BUILD)/pinprobe_$(APP_BASE)_$(firstword $(subst :, ,$(USB_PULLUP))).bin
endif

all: $(OUT)

$(BUILD)/%.o: %.c ../gd32f30x/gd32stub_usb.h Makefile FORCE
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD)/pinprobe.elf: $(OBJ) pinprobe.ld FORCE
	$(CC) $(LDFLAGS) -o $@ $(OBJ) -lgcc

$(OUT): $(BUILD)/pinprobe.elf
	$(OBJCOPY) -O binary $< $@
	@echo "pin probe $@: $$(wc -c < $@ | tr -d ' ') bytes at $(APP_BASE)"

clean:
	rm -rf $(BUILD)

FORCE:
.PHONY: all clean FORCE
