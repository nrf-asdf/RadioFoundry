// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The RadioFoundry Authors
// AT-D878UVII Plus bring-up stand-ins: the interfaces not written yet (docs/testing/d878uv-bringup.md). Each goes when
// its driver comes; the radio refuses to transmit and receives nothing
#include "d878uv.h"

static void nothing(void)
{
}

static void flush_none(const void *fb, uint16_t y0, uint16_t y1)
{
	(void)fb;
	(void)y0;
	(void)y1;
}

static void backlight_none(uint8_t percent)
{
	(void)percent;
}

const hal_display_t d878uv_display = {
	.width = 160,
	.height = 128,
	.init = nothing,
	.flush = flush_none,
	.set_backlight = backlight_none,
};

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

const hal_power_t d878uv_power = {
	.init = nothing,
	.latch = latch_none,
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
