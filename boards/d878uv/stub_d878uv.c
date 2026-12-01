// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The RadioFoundry Authors
// AT-D878UVII Plus bring-up stand-ins: the interfaces not written yet (docs/testing/d878uv-bringup.md). Each goes when
// its driver comes; the radio refuses to transmit and receives nothing
#include "d878uv.h"

static void nothing(void)
{
}

static uint32_t no_keys(void)
{
	return 0;
}

const hal_input_t d878uv_input = {
	.init = nothing,
	.scan = no_keys,
};

static void latch_none(bool on)
{
	(void)on;
}

static void led_none(uint8_t which, bool on)
{
	(void)which;
	(void)on;
}

// The power switch is the volume knob's, a mechanical switch: the MCU loses power with it, so the radio is on while this
// runs
static bool switch_on(void)
{
	return true;
}

// The volume knob isn't read yet
static int8_t no_knob(void)
{
	return -1;
}

const hal_power_t d878uv_power = {
	.init = nothing,
	.latch = latch_none,
	.volume = no_knob,
	.switch_on = switch_on,	// required: the main loop calls it every pass (core/app/app.c)
	.led = led_none,
};

static void mode_none(radio_mode_t mode)
{
	(void)mode;
}

static bool rx_none(uint32_t hz, radio_bw_t bw, const subtone_t *rx_tone)
{
	(void)hz;
	(void)bw;
	(void)rx_tone;
	return false;
}

// Transmit isn't written: refused (every band is receive only too, board.c)
static bool tx_refused(uint32_t hz, radio_bw_t bw, uint8_t power, const subtone_t *tx_tone)
{
	(void)hz;
	(void)bw;
	(void)power;
	(void)tx_tone;
	return false;
}

static void status_none(radio_status_t *st)
{
	(void)st;
}

static void audio_none(bool on)
{
	(void)on;
}

const hal_radio_t d878uv_radio = {
	.init = nothing,
	.set_mode = mode_none,
	.rx = rx_none,
	.tx = tx_refused,
	.tx_off = nothing,
	.status = status_none,
	.audio = audio_none,
};
