// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The RadioFoundry Authors
// AT-D878UVII Plus volume: the knob is a pot on PC2 (ADC channel 12, the pin in analog mode), turned into a position
// by the core's curve (measured, docs/testing/d878uv-bringup.md session 46). In DMR the voice comes from the codec's
// HPL output (muting it silenced a played call), in FM from the AT1846S. Pure: power_d878uv.c and radio_d878uv.c
// apply it, d878uvVolumeTest checks it
#ifndef D878UV_VOLUME_H
#define D878UV_VOLUME_H

#include <stdint.h>

#define VOL_ADC_CH		12u	// PC2
// The knob's readings for the core's curve (core/radio/volume_pot.h): bottom, mid-rotation and top, measured on one radio
// with the pin in analog mode. The first quarter turn reads 0-2: silent
#define VOL_POT_CAL		{ .min = 0, .mid = 2657, .max = 4095, .mute = 3 }

// The codec's HPL gain word (TLV320AIC3204 page 1 register 0x10): bit 6 mutes, bits 5:0 the gain in dB, two's
// complement, -6..+29. 1..100 spans -6 dB to +20 dB, the factory's level (the baseband's set-up writes 0x14)
static inline uint8_t vol_hpl_code(uint8_t percent)
{
	if (percent == 0u) {
		return 0x40u;
	}
	int32_t db = -6 + (int32_t)((percent - 1u) * 26u + 49u) / 99;
	return (uint8_t)(db & 0x3F);
}

// The AT1846S's voice volume (register 0x44 bits 3:0), 0..15
static inline uint8_t vol_fm_nibble(uint8_t percent)
{
	return (uint8_t)((percent * 15u + 50u) / 100u);
}

#endif
