// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The RadioFoundry Authors
// AT-D878UVII Plus radio: the AT1846S on its 3-wire bus (PB5 enable, PB3 clock, PB4 data; measured), through the
// shared driver (drivers/rf/at1846s) and its rfbus adapter. Receive only: tx() refuses, and every band is receive only
// (board.c). PA7 high turns the speaker amplifier on (measured). The RSSI scale
// is the DM-1701's field calibration until this radio's is measured
#include "d878uv.h"
#include "config.h"
#include "pins.h"
#include "mcu_io.h"
#include "hal_time.h"
#include "rf/rfbus/rfbus.h"
#include "rf/at1846s/at1846s.h"
#include "rf/at1846s/at1846s_rfbus.h"

// ---- the 3-wire bus

static void bus_cs(bool level)
{
	mcu_pin_write(PIN_RF_SEN, level);
}

static void bus_clk(bool level)
{
	mcu_pin_write(PIN_RF_SCLK, level);
}

static void bus_data_out(bool level)
{
	mcu_pin_out(PIN_RF_SDIO, level, false);
}

static void bus_data_release(void)
{
	mcu_pin_in(PIN_RF_SDIO, MCU_PULL_NONE);
}

static bool bus_data_in(void)
{
	return mcu_pin_read(PIN_RF_SDIO);
}

static const rfbus_3w_pins_t pins = {
	.cs = bus_cs,
	.clk = bus_clk,
	.data_out = bus_data_out,
	.data_release = bus_data_release,
	.data_in = bus_data_in,
	.delay_us = hal_delay_us,
	.delay_ms = hal_delay_ms,
	.fast = false,		// not checked at speed on this radio
};

static rfbus_3w_t bus3w;
static at1846s_bus_t chip_bus;
static at1846s_t rf;
static bool rf_ok;
static radio_mode_t mode;
static bool uhf;
static at1846s_tone_t rx_tone_type;
static uint16_t last_flags;	// reg 0x1C as the last status read it (diag)

// The 26 MHz reference (hardware-anytone.md 1): reg 0x05's special word at its harmonics
static const at1846s_spur_cfg_t spur = { .step_hz = 6500000u, .step_r05 = AT1846S_R05_26M };

static void init(void)
{
	mcu_pin_out(PIN_RF_SEN, true, false);
	mcu_pin_out(PIN_RF_SCLK, false, false);
	mcu_pin_in(PIN_RF_SDIO, MCU_PULL_NONE);
	mcu_pin_out(PIN_SPK_MUTE, !D878UV_SPK_ON_LEVEL, false);	// speaker off until audio(true)
	rfbus_3w_attach(&bus3w, &pins);
	at1846s_bus_from_rfbus(&chip_bus, &bus3w.bus);
	at1846s_attach(&rf, &chip_bus);
	at1846s_set_spurs(&rf, &spur);
	uint16_t id = 0;
	rf_ok = at1846s_read(&rf, 0, 0x00, &id) && id == 0x1846 && at1846s_init(&rf) && at1846s_init_finish(&rf) &&
		at1846s_set_mode(&rf, AT1846S_MODE_FM);
}

static void set_mode(radio_mode_t m)
{
	mode = m;
	if (rf_ok) {
		(void)at1846s_set_mode(&rf, m == RADIO_MODE_DMR ? AT1846S_MODE_DMR : AT1846S_MODE_FM);
	}
}

static at1846s_tone_t tone_of(const subtone_t *t, uint16_t *value)
{
	*value = 0;
	if (t == NULL || t->value == 0) {
		return AT1846S_TONE_NONE;
	}
	*value = t->value;
	switch (t->type) {
	case TONE_CTCSS: return AT1846S_TONE_CTCSS;
	case TONE_DCS: return AT1846S_TONE_DCS;
	case TONE_DCS_INV: return AT1846S_TONE_DCS_INV;
	default: return AT1846S_TONE_NONE;
	}
}

static bool rx(uint32_t hz, radio_bw_t bw, const subtone_t *rx_tone)
{
	if (!rf_ok) {
		return false;
	}
	uint16_t value;
	rx_tone_type = tone_of(rx_tone, &value);
	uhf = hz >= 300000000u;
	bool ok = at1846s_set_bandwidth(&rf, bw == RADIO_BW_25K ? AT1846S_BW_25K : AT1846S_BW_12K5) &&
		  at1846s_set_mode(&rf, mode == RADIO_MODE_DMR ? AT1846S_MODE_DMR : AT1846S_MODE_FM) &&
		  at1846s_set_freq(&rf, hz, hz) && at1846s_set_rx_tone(&rf, rx_tone_type, value) &&
		  at1846s_set_state(&rf, AT1846S_STATE_RX);
	return ok;
}

// Transmit isn't written: the transmit path isn't measured (docs/testing/d878uv-bringup.md 4.2)
static bool tx(uint32_t hz, radio_bw_t bw, uint8_t power, const subtone_t *tx_tone)
{
	(void)hz;
	(void)bw;
	(void)power;
	(void)tx_tone;
	return false;
}

static void tx_off(void)
{
	board_rf_safe();
}

static void status(radio_status_t *st)
{
	uint8_t rssi, noise;
	uint16_t flags;
	if (!rf_ok || !at1846s_read_signal(&rf, &rssi, &noise) || !at1846s_read_flags(&rf, &flags)) {
		st->rssi_dbm = -140;
		st->noise = 255;
		st->carrier = false;
		st->tone_ok = rx_tone_type == AT1846S_TONE_NONE;
		return;
	}
	st->rssi_dbm = uhf ? (int16_t)(rssi - 151) : (int16_t)(-164 + rssi * 32 / 27);
	st->noise = noise;
	st->tone_ok = at1846s_tone_match(flags, rx_tone_type);
	last_flags = flags;
	if (mode == RADIO_MODE_DMR) {
		// DMR: a signal level over the floor, as the family's other GD32 board decides it (the chip's squelch flag
		// stayed clear at -42 dBm in DMR, measured)
		st->carrier = st->rssi_dbm >= D878UV_DMR_CARRIER_DBM;
#if CONFIG_DMR
		d878uv_modem_carrier(st->carrier);	// the baseband's sync search follows the receiver
#endif
	} else {
		st->carrier = (flags & AT1846S_FLAG_SQ) != 0;
	}
}

static void audio(bool on)
{
	mcu_pin_write(PIN_SPK_MUTE, on ? D878UV_SPK_ON_LEVEL : !D878UV_SPK_ON_LEVEL);
}

// board.chip_reg: chip 0 is the AT1846S (page 0 or 1), for the debug link's register access. Writes go through the
// driver's cache so it stays true
bool d878uv_chip_reg(uint8_t chip, uint8_t page, uint8_t reg, uint32_t *val, bool write)
{
	if (chip != 0 || !rf_ok || page > 1u || reg > 0x7Fu) {
		return false;
	}
	if (write) {
		return *val <= 0xFFFFu && at1846s_write_force(&rf, page, reg, (uint16_t)*val);
	}
	uint16_t v = 0;
	if (!at1846s_read(&rf, page, reg, &v)) {
		return false;
	}
	*val = v;
	return true;
}

bool d878uv_rf_ok(void)
{
	return rf_ok;
}

uint16_t d878uv_rf_flags(void)
{
	return last_flags;
}

const hal_radio_t d878uv_radio = {
	.init = init,
	.set_mode = set_mode,
	.rx = rx,
	.tx = tx,
	.tx_off = tx_off,
	.status = status,
	.audio = audio,
};
