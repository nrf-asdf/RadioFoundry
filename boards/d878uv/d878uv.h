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
// --- Radio (radio_d878uv.c) ---
// The speaker amplifier line's level that turns it on (PIN_SPK_MUTE): high, measured (low at idle is quiet, high plays).
// The opposite of the family's other GD32 board, where the same pin mutes
#ifndef D878UV_SPK_ON_LEVEL
#define D878UV_SPK_ON_LEVEL	1
#endif

bool d878uv_chip_reg(uint8_t chip, uint8_t page, uint8_t reg, uint32_t *val, bool write);	// chip 0: the AT1846S
bool d878uv_rf_ok(void);	// the AT1846S answered its ID and took its init

// --- DMR baseband (modem_d878uv.c) ---
// CARRIER_READY's "ready" value: 1, or 2 when the RF chip's demodulated phase is reversed. To be found on the air; a
// bench build can try the other: make BOARD=d878uv D878UV_DEFS=-DD878UV_CR_READY=2
#ifndef D878UV_CR_READY
#define D878UV_CR_READY		1u
#endif
#if CONFIG_DMR
bool d878uv_modem_init(void);
void d878uv_modem_carrier(bool carrier);
const char *d878uv_modem_codec(void);
bool d878uv_modem_booting(void);
uint8_t d878uv_modem_boot_result(void);	// sct_boot_result_t
#endif

// --- SPI NAND (nand_d878uv.c) ---
bool d878uv_nand_init(void);
uint16_t d878uv_nand_id(void);	// manufacturer << 8 | device, 0 before the probe answered
#include "cal878.h"
const cal878_t *d878uv_cal(void);	// the calibration block as read at start, NULL if unread (valid inside says if usable)
uint32_t d878uv_cal_ecc_fails(void);	// pages of the calibration read that failed ECC

#endif
// The display and the keypad share PE7-PE14: a flush and a key scan each hold this (display_d878uv.c)
void d878uv_display_lock(void);
void d878uv_display_unlock(void);

#include "keypad.h"	// the key codes

bool d878uv_diag_line(uint8_t i, char *buf, uint8_t len);	// diag_d878uv.c

#endif
