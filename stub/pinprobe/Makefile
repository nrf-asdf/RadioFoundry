# SPDX-License-Identifier: MIT
# Copyright (c) 2026 The RadioFoundry Authors
# The GD32F30x pin probe (docs/spec/pin-probe.md): an application image with no board knowledge, driven by
# tools/pinprobe.py. APP_BASE is where the radio's vendor bootloader starts the application; there is no default.
#
#   make -C stub/pinprobe APP_BASE=0x08004000          build/pinprobe/pinprobe_<APP_BASE>.bin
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

all: $(OUT)

$(BUILD)/%.o: %.c ../gd32f30x/gd32stub_usb.h Makefile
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
