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
#endif
// The display and the keypad share PE7-PE14: a flush and a key scan each hold this (display_d878uv.c)
void d878uv_display_lock(void);
void d878uv_display_unlock(void);

#include "keypad.h"	// the key codes

#endif
