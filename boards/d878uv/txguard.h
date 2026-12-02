// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The RadioFoundry Authors
// AT-D878UVII Plus transmit guard, for the bring-up (the transmit plan's Task 2): transmit only in a bench build
// (D878UV_TX_BENCH=1) until the transmit path is proven, only in a band the board marks for transmit, and never longer
// than the bench limit, whatever the core asks: the radio task ends the key-up at the limit. Pure: radio_d878uv.c
// applies it, d878uvTxGuardTest checks it
#ifndef D878UV_TXGUARD_H
#define D878UV_TXGUARD_H

#include <stdbool.h>
#include <stdint.h>

#ifndef D878UV_TX_BENCH
#define D878UV_TX_BENCH		0
#endif
#define TXG_BENCH_LIMIT_MS	3000u

// The key-up made at keyed_ms has run its limit by now_ms (the millisecond counter may wrap between them)
static inline bool txg_expired(uint32_t keyed_ms, uint32_t now_ms, uint32_t limit_ms)
{
	return now_ms - keyed_ms >= limit_ms;
}

// Whether a key-up may go on: a bench build, a band whose .tx is set, the frequency inside it
static inline bool txg_may_key(bool bench, bool band_tx, bool in_band)
{
	return bench && band_tx && in_band;
}

#endif
