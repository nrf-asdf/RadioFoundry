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
	if (hz >= 400000000u && hz < 400000000u + CAL878_UHF_LEN * 1000000u) {
		return (uint16_t)(c->uhf[level][(hz - 400000000u) / 1000000u] << 4);
	}
	if (hz >= 136000000u && hz < 136000000u + CAL878_VHF_LEN * 1000000u) {
		return (uint16_t)(c->vhf[level][(hz - 136000000u) / 1000000u] << 4);
	}
	return 0;
}

// The frequency to tune the RF chip to for hz, receive or transmit: hz less its band's correction. The value at 0x099
// (0x0546 = 1350 on the bring-up radio) is the reference's error in Hz: subtracted, the carrier measured where the stock
// firmware puts it (bring-up session 58, a HackRF against an FT-7900), FM and DMR alike. The synthesizer tunes receive
// from the same reference, so receive takes it too. Signed (inferred: a radio that runs low); fixed Hz across the band
// (inferred: only 432.775 MHz measured). hz unchanged without a valid block, outside both bands, or past
// CAL878_FREQ_CORR_MAX
static inline uint32_t cal878_tune_hz(const cal878_t *c, uint32_t hz)
{
	if (c == NULL || !c->valid) {
		return hz;
	}
	int32_t corr;
	if (hz >= 400000000u && hz < 400000000u + CAL878_UHF_LEN * 1000000u) {
		corr = c->uhf_freq_corr;
	} else if (hz >= 136000000u && hz < 136000000u + CAL878_VHF_LEN * 1000000u) {
		corr = c->vhf_freq_corr;
	} else {
		return hz;
	}
	if (corr > CAL878_FREQ_CORR_MAX || corr < -CAL878_FREQ_CORR_MAX) {
		return hz;
	}
	return (uint32_t)((int32_t)hz - corr);
}

#endif
