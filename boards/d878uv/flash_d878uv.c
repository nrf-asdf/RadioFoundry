// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The RadioFoundry Authors
// AT-D878UVII Plus: the core's storage map on the NAND. The same layout as the AT-D578UV's (2 Gbit NAND, RadioFoundry's
// own block range at the top); not in use until NAND_STORAGE is written and the range is confirmed erased on this radio
// (config.mk; docs/testing/d878uv-bringup.md)
#include "d878uv.h"

const hal_flash_map_t d878uv_flash_map = {
	.settings_addr = 0x011000u,
	.settings_size = 0x008000u,	// 8 sectors
	.journal_addr = 0x019000u,	// 2 sectors
	.openfw_eeprom = 0x000000u,
	.openfw_flash = 0x020000u,
	.openfw_end = 0x1920000u,
	.calibration_addr = 0,
	.calibration_size = 0,
	.native_addr = 0x1920000u,
	.native_size = 0x100000u,
	.staging_addr = 0x1A20000u,
	.staging_size = 0x040000u,
};
