// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The RadioFoundry Authors
// AT-D878UVII Plus factory calibration: the block at NAND 0x02F60000 (docs/spec/hardware-anytone.md 4.4, measured on a
// radio). Read only, never written. Pure: the board reads the bytes, d878uvCalTest checks the parse. The tables' roles
// (one per TX power level) are inferred; the parser only places them
#ifndef D878UV_CAL878_H
#define D878UV_CAL878_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>

#define CAL878_ADDR		0x02F60000u	// the block's NAND byte address
#define CAL878_MARK_OFFSET	0x1FFFCu	// its last word: 55 55 AA AA when valid
#define CAL878_HEAD_LEN		0x600u		// the bytes read from the block's start (the tables end at 0x5CA)
#define CAL878_LEVELS		4u
#define CAL878_UHF_LEN		121u		// one byte per MHz, 400-520 MHz (I)
#define CAL878_VHF_LEN		39u		// one byte per MHz, 136-174 MHz (I)

typedef struct {
	bool valid;
	uint8_t uhf[CAL878_LEVELS][CAL878_UHF_LEN];
	uint8_t vhf[CAL878_LEVELS][CAL878_VHF_LEN];
	uint32_t uhf_hz[3], vhf_hz[3];	// the band points at 0x140 and 0x180 (I: edges and mid-band)
	int16_t uhf_freq_corr, vhf_freq_corr;	// the reference frequency correction, Hz, at 0x099 and 0x0D9
} cal878_t;

#define CAL878_FREQ_CORR_MAX	5000	// Hz: beyond this (12 ppm at 433 MHz) a value isn't taken as a correction
#define CAL878_PPB_MAX		15000	// and beyond 15 ppm: a crystal that far off is broken, and with the user's trim
					// (REF_TRIM_MAX_PPB) the sum stays inside ref_trim_tune_hz's 32 bits at 480 MHz

// 8 BCD digits, most significant first, in 10 Hz units; 0 if a digit isn't decimal
static inline uint32_t cal878_bcd_hz(const uint8_t *b)
{
	uint32_t v = 0;
	for (unsigned i = 0; i < 4u; i++) {
		uint8_t hi = b[i] >> 4, lo = b[i] & 0x0Fu;
		if (hi > 9u || lo > 9u) {
			return 0;
		}
		v = v * 100u + hi * 10u + lo;
	}
	return v * 10u;
}

// head: the block's first len bytes; mark: its last word. False if len is short. out->valid only with the valid mark
static inline bool cal878_parse(const uint8_t *head, uint32_t len, const uint8_t mark[4], cal878_t *out)
{
	static const uint8_t valid_mark[4] = { 0x55, 0x55, 0xAA, 0xAA };
	memset(out, 0, sizeof(*out));
	if (len < CAL878_HEAD_LEN) {
		return false;
	}
	for (unsigned t = 0; t < CAL878_LEVELS; t++) {
		memcpy(out->uhf[t], &head[0x200u + 0x80u * t], CAL878_UHF_LEN);
		memcpy(out->vhf[t], &head[0x400u + 0x40u * t], CAL878_VHF_LEN);
	}
	for (unsigned i = 0; i < 3u; i++) {
		out->uhf_hz[i] = cal878_bcd_hz(&head[0x140u + 4u * i]);
		out->vhf_hz[i] = cal878_bcd_hz(&head[0x180u + 4u * i]);
	}
	out->uhf_freq_corr = (int16_t)(head[0x99u] << 8 | head[0x9Au]);
	out->vhf_freq_corr = (int16_t)(head[0xD9u] << 8 | head[0xDAu]);
	out->valid = memcmp(mark, valid_mark, sizeof(valid_mark)) == 0;
	return true;
}

// PA4's DAC for a transmit power level (0 Low .. 3 Turbo) at hz: the level's table byte at hz's MHz, << 4 (the DAC is
// 12 bits, the table 8; the scaling the family's other board uses, and the Low level at 433 MHz, 0x3C << 4 = 960, is
// where the PA's output measured as expected, transmit session 52). UHF 400-520 MHz, VHF 136-174 MHz; 0 when the block
// is missing or invalid, the level unknown or hz outside both tables: the caller doesn't transmit then
static inline uint16_t cal878_dac(const cal878_t *c, uint32_t hz, uint8_t level)
{
	if (c == NULL || !c->valid || level >= CAL878_LEVELS) {
		return 0;
	}
	const uint8_t *t[CAL878_LEVELS];
	unsigned i;
	if (hz >= 400000000u && hz < 400000000u + CAL878_UHF_LEN * 1000000u) {
		i = (hz - 400000000u) / 1000000u;
		for (unsigned l = 0; l < CAL878_LEVELS; l++) {
			t[l] = c->uhf[l];
		}
	} else if (hz >= 136000000u && hz < 136000000u + CAL878_VHF_LEN * 1000000u) {
		i = (hz - 136000000u) / 1000000u;
		for (unsigned l = 0; l < CAL878_LEVELS; l++) {
			t[l] = c->vhf[l];
		}
	} else {
		return 0;
	}
	// The levels must rise (or stay) at this entry: the block is read without ECC, so a flipped byte would otherwise
	// key at a wrong drive (0xFF << 4 at Low). Out of order: no level here
	for (unsigned l = 1; l < CAL878_LEVELS; l++) {
		if (t[l][i] < t[l - 1u][i]) {
			return 0;
		}
	}
	return (uint16_t)(t[level][i] << 4);
}

// One band's correction as a reference trim, ppb (core/radio/ref_trim.h): its value (Hz high at its first point, -)
// over that point's frequency. 0 when the value is 0, past CAL878_FREQ_CORR_MAX or CAL878_PPB_MAX, or the point
// unreadable
static inline int32_t cal878_band_ppb(int32_t corr_hz, uint32_t point_hz)
{
	if (corr_hz == 0 || corr_hz > CAL878_FREQ_CORR_MAX || corr_hz < -CAL878_FREQ_CORR_MAX || point_hz == 0u) {
		return 0;
	}
	int64_t n = -(int64_t)corr_hz * 1000000000;
	int64_t half = (int64_t)(point_hz / 2u);
	int64_t ppb = (n + (n < 0 ? -half : half)) / (int64_t)point_hz;
	return ppb > CAL878_PPB_MAX || ppb < -CAL878_PPB_MAX ? 0 : (int32_t)ppb;
}

// The reference trim, ppb, the calibration gives for tuning hz, receive or transmit: programmed at
// ref_trim_tune_hz(hz, this + the user's Freq trim), as radio-features.md 6.1's synthesizer-only boards do. The value
// at 0x099 (UHF; 0x0D9 VHF) is the transmitter's error in Hz at the band's first calibration point (0x0546 = 1350 on
// the bring-up radio: subtracted at 432.775 MHz, the carrier measured where the stock firmware puts it, bring-up
// session 58). The error is the reference's, the same fraction on both bands (4.0 ppm at UHF, 4.1 at VHF, measured):
// hz's band uses its own value, or the other band's when its own is 0 (the bring-up radio's VHF). 0 without a valid
// block
static inline int32_t cal878_ref_ppb(const cal878_t *c, uint32_t hz)
{
	if (c == NULL || !c->valid) {
		return 0;
	}
	// Each band's point inside its band, or that band gives nothing (a garbled point would scale the value wildly)
	uint32_t up = c->uhf_hz[0], vp = c->vhf_hz[0];
	int32_t uhf = up >= 400000000u && up < 520000000u ? cal878_band_ppb(c->uhf_freq_corr, up) : 0;
	int32_t vhf = vp >= 136000000u && vp < 175000000u ? cal878_band_ppb(c->vhf_freq_corr, vp) : 0;
	bool is_vhf = hz < 300000000u;
	int32_t own = is_vhf ? vhf : uhf, other = is_vhf ? uhf : vhf;
	return own != 0 ? own : other;
}

#endif
