// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The RadioFoundry Authors
// The AT-D878UVII Plus calibration block parser (cal878.h): a synthetic block (built here, never a radio's) with the
// layout of docs/spec/hardware-anytone.md 4.4, a valid and an invalid marker, and a short read
#include <stdio.h>
#include <string.h>
#include "cal878.h"

static int failures;

#define CHECK(cond) do { if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static uint8_t blk[CAL878_HEAD_LEN];
static const uint8_t valid_mark[4] = { 0x55, 0x55, 0xAA, 0xAA };

static void make_block(void)
{
	memset(blk, 0xFF, sizeof(blk));
	for (unsigned t = 0; t < CAL878_LEVELS; t++) {
		for (unsigned i = 0; i < CAL878_UHF_LEN; i++) {
			blk[0x200 + 0x80 * t + i] = (uint8_t)(0x10 * (t + 1) + i % 7);
		}
		for (unsigned i = 0; i < CAL878_VHF_LEN; i++) {
			blk[0x400 + 0x40 * t + i] = (uint8_t)(0x20 * (t + 1) + i % 5);
		}
	}
	// The band points at 0x140 and 0x180: 440.12500 and 155.12500 MHz as 8 BCD digits in 10 Hz units
	static const uint8_t pt[4] = { 0x44, 0x01, 0x25, 0x00 }, vpt[4] = { 0x15, 0x51, 0x25, 0x00 };
	memcpy(&blk[0x140], pt, sizeof(pt));
	memcpy(&blk[0x180], vpt, sizeof(vpt));
}

static void test_valid(void)
{
	cal878_t c;
	make_block();
	CHECK(cal878_parse(blk, sizeof(blk), valid_mark, &c));
	CHECK(c.valid);
	CHECK(c.uhf[0][0] == 0x10 && c.uhf[3][120] == (uint8_t)(0x40 + 120 % 7));
	CHECK(c.vhf[0][0] == 0x20 && c.vhf[3][38] == (uint8_t)(0x80 + 38 % 5));
	CHECK(c.uhf_hz[0] == 440125000u);
}

static void test_wrong_marker(void)
{
	static const uint8_t obsolete[4] = { 0xAA, 0xAA, 0x55, 0x55 };
	static const uint8_t erased[4] = { 0xFF, 0xFF, 0xFF, 0xFF };
	cal878_t c;
	make_block();
	CHECK(cal878_parse(blk, sizeof(blk), obsolete, &c));
	CHECK(!c.valid);
	CHECK(cal878_parse(blk, sizeof(blk), erased, &c));
	CHECK(!c.valid);
}

// The transmit frequency correction, Hz, big-endian at 0x099 (UHF) and 0x0D9 (VHF): the radio's own 0x0546 and 0, with
// the neighbors the radio has (0x07D0, then 3000 at 0x09D), so a misplaced read shows
static void test_freq_corr(void)
{
	cal878_t c;
	make_block();
	static const uint8_t uhf[8] = { 0x05, 0x46, 0x07, 0xD0, 0x0B, 0xB8, 0x0A, 0x8C };
	static const uint8_t vhf[8] = { 0x00, 0x00, 0x00, 0x00, 0x0B, 0xB8, 0x0A, 0x8C };
	memcpy(&blk[0x99], uhf, sizeof(uhf));
	memcpy(&blk[0xD9], vhf, sizeof(vhf));
	CHECK(cal878_parse(blk, sizeof(blk), valid_mark, &c));
	CHECK(c.uhf_freq_corr == 1350 && c.vhf_freq_corr == 0);
	// As a fraction of the reference (radio-features.md 6.1): 1350 Hz high at the UHF point, 440.125 MHz, is 3067 ppb
	// high, so the trim is -3067 ppb. 432.775 MHz then moves down 1327 Hz; VHF, whose own value is 0, takes the same
	// fraction (one reference: measured 4.0 ppm at UHF and 4.1 at VHF on the bring-up radio)
	CHECK(cal878_ref_ppb(&c, 432775000u) == -3067);
	CHECK(cal878_ref_ppb(&c, 146500000u) == -3067);
	// A band with a value of its own uses it, at its own point (155.125 MHz): 450 Hz is 2901 ppb
	blk[0xD9] = 0x01;
	blk[0xDA] = 0xC2;
	CHECK(cal878_parse(blk, sizeof(blk), valid_mark, &c));
	CHECK(cal878_ref_ppb(&c, 146500000u) == -2901);
	CHECK(cal878_ref_ppb(&c, 432775000u) == -3067);
	blk[0xD9] = 0x00;
	blk[0xDA] = 0x00;
	// Signed: a radio that runs low is moved up
	blk[0x99] = 0xFF;
	blk[0x9A] = 0x38;	// -200 Hz: +454 ppb
	CHECK(cal878_parse(blk, sizeof(blk), valid_mark, &c));
	CHECK(cal878_ref_ppb(&c, 432775000u) == 454);
	// Beyond 5 kHz (12 ppm at 433 MHz) the value isn't a correction: none. Nor without a valid block, a block, or the
	// band's reference point
	blk[0x99] = 0x20;
	blk[0x9A] = 0x00;
	CHECK(cal878_parse(blk, sizeof(blk), valid_mark, &c));
	CHECK(cal878_ref_ppb(&c, 432775000u) == 0);
	blk[0x99] = 0x05;
	blk[0x9A] = 0x46;
	static const uint8_t erased[4] = { 0xFF, 0xFF, 0xFF, 0xFF };
	CHECK(cal878_parse(blk, sizeof(blk), erased, &c));
	CHECK(cal878_ref_ppb(&c, 432775000u) == 0);
	CHECK(cal878_ref_ppb(NULL, 432775000u) == 0);
	CHECK(cal878_parse(blk, sizeof(blk), valid_mark, &c));
	c.uhf_hz[0] = 0;
	CHECK(cal878_ref_ppb(&c, 432775000u) == 0);
	// A point outside its band (a garbled BCD point) gives no correction: 10 Hz would make 1350 Hz about 1.3e11 ppb
	CHECK(cal878_parse(blk, sizeof(blk), valid_mark, &c));
	c.vhf_freq_corr = 0;
	c.uhf_hz[0] = 10u;
	CHECK(cal878_ref_ppb(&c, 432775000u) == 0);
	c.uhf_hz[0] = 155125000u;				// a VHF point in the UHF slot
	CHECK(cal878_ref_ppb(&c, 432775000u) == 0);
	c.uhf_hz[0] = 400255000u;				// the band's low point: in
	CHECK(cal878_ref_ppb(&c, 432775000u) != 0);
	c.vhf_freq_corr = 450;
	c.vhf_hz[0] = 440125000u;				// a UHF point in the VHF slot
	CHECK(cal878_ref_ppb(&c, 146500000u) == cal878_ref_ppb(&c, 432775000u));	// VHF falls back to UHF's
	// Past CAL878_PPB_MAX (a crystal that far off is broken, and the sum with the user's trim must stay in 32 bits at
	// 480 MHz): no correction
	CHECK(cal878_band_ppb(5000, 136255000u) == 0);		// 36.7 ppm
	CHECK(cal878_band_ppb(-2000, 136255000u) == 14678);	// 14.7 ppm: in
	CHECK(cal878_band_ppb(5000, 400255000u) == -12492);	// 12.5 ppm: in
}

static void test_short(void)
{
	cal878_t c;
	make_block();
	CHECK(!cal878_parse(blk, CAL878_HEAD_LEN - 1, valid_mark, &c));
	CHECK(!c.valid);
}

int main(void)
{
	test_valid();
	test_wrong_marker();
	test_short();
	test_freq_corr();
	if (failures) {
		printf("d878uvCalTest: %d failures\n", failures);
		return 1;
	}
	printf("d878uvCalTest: passed\n");
	return 0;
}
