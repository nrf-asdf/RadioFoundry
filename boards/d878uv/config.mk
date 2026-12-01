# SPDX-License-Identifier: MIT
# Copyright (c) 2026 The RadioFoundry Authors
# AT-D878UVII Plus feature defaults (config/features.mk lists them all). Bring-up state: docs/testing/d878uv-bringup.md.
# Receive only; RAM is the limit (96 KB, no CCM)
# What the hardware can't do
BOARD_UNSUPPORTED += FONT_XL	# the 160x128 panel is too small for the large font (it is for 240 px and wider)
# What the hardware can do but this radio's driver or glue doesn't yet (the bring-up plan's later tasks)
BOARD_NOT_WRITTEN += DMR	# the SCT3258 glue comes after the display, keys and NAND
BOARD_NOT_WRITTEN += GPS	# the GPS supply and port aren't measured on this radio
BOARD_NOT_WRITTEN += BCAST_FM	# the RDA5807-family receiver answers on I2C; its driver isn't wired up yet
# The core's storage in RadioFoundry's own NAND range (nand_store_cfg.h: measured erased on the radio)
CONFIG_NAND_STORAGE ?= y
BOARD_NOT_WRITTEN += GPS_SKY	# needs GPS (above)
BOARD_NOT_WRITTEN += BT_PTT	# the Bluetooth/APRS daughter board's link isn't measured on this radio
