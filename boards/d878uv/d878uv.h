// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The RadioFoundry Authors
// AT-D878UVII Plus board internals shared between its files
#ifndef D878UV_H
#define D878UV_H

#include <stdint.h>
#include <stdbool.h>
#include "board.h"
#include "config.h"

extern const hal_display_t d878uv_display;
extern const hal_input_t d878uv_input;
extern const hal_power_t d878uv_power;
extern const hal_radio_t d878uv_radio;

// The panel's MADCTL correction on top of its type's landscape (display_d878uv.c): 0x08 the BGR order; the orientation
// bits as checked on the radio. A bench build can try others: make BOARD=d878uv D878UV_DEFS=-DD878UV_MADCTL_XOR=0xC8
#ifndef D878UV_MADCTL_XOR
#define D878UV_MADCTL_XOR	0x08u
// --- SPI NAND (nand_d878uv.c), read only ---
// The block range RadioFoundry's storage is to use (the ID database's 224 blocks, then the sectors' 32), surveyed page
// by page at start before any write code is enabled
#define D878UV_NAND_RFOUNDRY_FIRST	1024u	// 0x08000000: inside the erased run 680-1367 (bring-up record 4.0)
#define D878UV_NAND_RFOUNDRY_COUNT	256u
typedef struct {
	uint16_t first, count;		// the range surveyed
	uint16_t erased, written, unread;	// blocks: first and last page all 0xFF, not, not readable
	uint16_t first_written;		// the first block not erased, 0xFFFF for none
	uint16_t run_first, run_len;	// the longest run of erased blocks
	uint32_t pages_erased, pages_unread, page_first_used;	// the storage range, page by page (0xFFFFFFFF: none used)
	uint16_t bad_blocks;		// the storage range's blocks marked bad (or whose mark didn't read)
} d878uv_nand_survey_t;
bool d878uv_nand_init(void);
bool d878uv_nand_read(uint32_t addr, void *buf, uint32_t len);
uint16_t d878uv_nand_id(void);	// manufacturer << 8 | device, 0 before the probe answered
const d878uv_nand_survey_t *d878uv_nand_survey(void);
#include "cal878.h"
const cal878_t *d878uv_cal(void);
uint32_t d878uv_cal_ecc_fails(void);	// pages of the calibration read that failed ECC
void d878uv_nand_evidence(uint8_t feat[3], uint8_t *ecc, uint8_t raw_iddb[8], uint8_t raw_cal[8], uint32_t fails[2]);	// the calibration block as read at start, NULL if unread (valid inside says if usable)

#endif
// The display and the keypad share PE7-PE14: a flush and a key scan each hold this (display_d878uv.c)
void d878uv_display_lock(void);
void d878uv_display_unlock(void);

#include "keypad.h"	// the key codes

bool d878uv_diag_line(uint8_t i, char *buf, uint8_t len);	// diag_d878uv.c

#endif
