// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The RadioFoundry Authors
// AT-D878UVII Plus radio: the AT1846S on its 3-wire bus (PB5 enable, PB3 clock, PB4 data; measured), through the
// shared driver (drivers/rf/at1846s) and its rfbus adapter. Receive only: tx() refuses, and every band is receive only
// (board.c). PA7 high turns the speaker amplifier on (measured). The RSSI scale
// is another AT1846S board's field calibration until this radio's is measured
#include "d878uv.h"
#include "config.h"
#include "pins.h"
#include "mcu_io.h"
#include "hal_time.h"
#include "rf/rfbus/rfbus.h"
#include "rf/at1846s/at1846s.h"
#include "rf/at1846s/at1846s_rfbus.h"
#include "rxtune.h"
#include "volume.h"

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

// Each register frame with interrupts masked: the radio task and the debug link's task both use the bus, and a task
// switch inside a frame corrupted the other's read (measured: 1 read in 400 of 0x30 came back 0xFFFF)
static uint32_t bus_crit_enter(void)
{
	uint32_t primask = __get_PRIMASK();
	__disable_irq();
	return primask;
}

static void bus_crit_exit(uint32_t saved)
{
	__set_PRIMASK(saved);
}

static const rfbus_3w_pins_t pins = {
	.cs = bus_cs,
	.clk = bus_clk,
	.data_out = bus_data_out,
	.data_release = bus_data_release,
	.data_in = bus_data_in,
	.delay_us = hal_delay_us,
	.crit_enter = bus_crit_enter,
	.crit_exit = bus_crit_exit,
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

// The AT1846S's GPIO wiring on this radio, for receive: the front end gives about 70 dB more with GPIO0 driven high
// (about 48 dB alone) and GPIO7 driven low (about 15 dB alone) than with the shared init's word (GPIO0 on its internal
// function), measured on the hotspot's signal on 432.775 MHz (docs/testing/d878uv-bringup.md session 43). GPIO6 keeps
// its squelch output; GPIO4, the receive switch, stays released. Their transmit states aren't measured
#define D878UV_RF_GPIO_RX	(AT1846S_GPIO(0, AT1846S_GPIO_OUT_HIGH) | AT1846S_GPIO(6, AT1846S_GPIO_FUNC) | \
				 AT1846S_GPIO(7, AT1846S_GPIO_OUT_LOW))
// In DMR GPIO3 is driven high too: it keeps the AT1846S's own audio, the demodulated 4FSK, off the speaker (a steady
// tone otherwise), and the baseband's voice reaches it through PE0 instead (audio()). In FM GPIO3 stays released: the
// FM voice is the AT1846S's audio (session 45)
#define D878UV_RF_GPIO_DMR	(D878UV_RF_GPIO_RX | AT1846S_GPIO(3, AT1846S_GPIO_OUT_HIGH))

// FM through the codec too (D878UV_FM_VIA_CODEC): on the direct path FM gave the same steady tone as DMR (owner,
// 2026-12-02); the AT1846S's audio reaches the speaker through the codec (IN2R, the baseband, HPL, PE0) in both modes
#ifndef D878UV_FM_VIA_CODEC
#define D878UV_FM_VIA_CODEC	1
#endif
#define VIA_CODEC(m)	((m) == RADIO_MODE_DMR || D878UV_FM_VIA_CODEC)

// GPIO3 high in both modes: on its own function the pin's clock reached the speaker as a steady tone in DMR and in FM
// alike (D878UV_GPIO3_FN=1 for the bench)
#ifndef D878UV_GPIO3_FN
#define D878UV_GPIO3_FN		0
#endif
static bool rf_gpio_for(radio_mode_t m)
{
	(void)m;
	return at1846s_write(&rf, 0, AT1846S_REG_GPIO, D878UV_GPIO3_FN ? D878UV_RF_GPIO_RX : D878UV_RF_GPIO_DMR);
}

// The 26 MHz reference (hardware-anytone.md 1): reg 0x05's special word at its harmonics
static const at1846s_spur_cfg_t spur = { .step_hz = 6500000u, .step_r05 = AT1846S_R05_26M };

static void init(void)
{
	mcu_pin_out(PIN_RF_SEN, true, false);
	mcu_pin_out(PIN_RF_SCLK, false, false);
	mcu_pin_in(PIN_RF_SDIO, MCU_PULL_NONE);
	mcu_pin_out(PIN_SPK_MUTE, !D878UV_SPK_ON_LEVEL, false);	// speaker off until audio(true)
	mcu_pin_out(PIN_VOICE_SPK, false, false);			// the baseband's voice off until a DMR call plays
	rfbus_3w_attach(&bus3w, &pins);
	at1846s_bus_from_rfbus(&chip_bus, &bus3w.bus);
	at1846s_attach(&rf, &chip_bus);
	at1846s_set_spurs(&rf, &spur);
	uint16_t id = 0;
	rf_ok = at1846s_read(&rf, 0, 0x00, &id) && id == 0x1846 && at1846s_init(&rf) && at1846s_init_finish(&rf) &&
		at1846s_write(&rf, 0, AT1846S_REG_GPIO, D878UV_RF_GPIO_RX) && at1846s_set_mode(&rf, AT1846S_MODE_FM);
}

static void vol_apply(void);

static void set_mode(radio_mode_t m)
{
	mode = m;
	if (rf_ok) {
		(void)at1846s_set_mode(&rf, m == RADIO_MODE_DMR ? AT1846S_MODE_DMR : AT1846S_MODE_FM);
		(void)rf_gpio_for(m);
	}
	vol_apply();	// the AT1846S's level differs by mode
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

static void tune_set(uint32_t duty);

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
		  rf_gpio_for(mode) &&
		  at1846s_set_freq(&rf, hz, hz) && at1846s_set_rx_tone(&rf, rx_tone_type, value) &&
		  at1846s_set_state(&rf, AT1846S_STATE_RX);
	tune_set(rxtune_duty(hz));	// the front end's tuning voltage (rxtune.h)
	vol_apply();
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

#if CONFIG_DMR
// The baseband's analog mode follows the radio's (d878uv_modem_analog): set on entering FM and after each baseband
// boot, undone on going back to DMR. From the status poll, so a field the chip didn't answer is tried again
static bool analog_on;
static void analog_service(void)
{
	if (d878uv_modem_analog_lost()) {
		analog_on = false;
	}
	bool want = mode != RADIO_MODE_DMR;
	if (want != analog_on && d878uv_modem_analog(want)) {
		analog_on = want;
	}
}
#endif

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
#if CONFIG_DMR
	analog_service();
#endif
}

// The volume (volume.h): the codec's HPL gain for DMR's voice, sent when its step changes and again after the
// baseband's boot (its codec set-up writes the factory level); the AT1846S's voice volume for FM, applied after each
// retune too
static uint8_t vol_pct = 100;
static int16_t hpl_sent = -1;

static void vol_apply(void)
{
#if CONFIG_DMR
	uint8_t code = vol_hpl_code(vol_pct);
	if (hpl_sent != code && d878uv_modem_codec_write(1, 0x10, code)) {
		hpl_sent = code;
	}
#endif
	// In DMR the AT1846S's output is the 4FSK the baseband decodes (on the codec's IN2R): kept at full, or the knob
	// turned down starves the decoder (calls broke up, measured). FM: the knob's level
	if (rf_ok) {
		(void)at1846s_modify(&rf, 0, 0x44, 0xFFF0u, mode == RADIO_MODE_DMR ? 15u : VIA_CODEC(mode) ? 8u : vol_fm_nibble(vol_pct));
	}
}

static void volume(uint8_t percent)
{
	vol_pct = percent > 100u ? 100u : percent;
	vol_apply();
}

// The baseband booted again: its codec set-up put HPL back to the factory level (modem_d878uv.c)
void d878uv_volume_resend(void)
{
	hpl_sent = -1;
#if CONFIG_DMR
	uint8_t code = vol_hpl_code(vol_pct);
	if (d878uv_modem_codec_write(1, 0x10, code)) {
		hpl_sent = code;
	}
#endif
}

// The speaker: the amplifier (PA7) and, in DMR, the baseband's voice through PE0 (the AT1846S's audio is kept off it by
// GPIO3, rf_gpio_for); in FM the voice is the AT1846S's audio. The voice switch goes on before the amplifier and off
// after it
static void audio(bool on)
{
	if (on) {
		mcu_pin_write(PIN_VOICE_SPK, VIA_CODEC(mode));
		mcu_pin_write(PIN_SPK_MUTE, D878UV_SPK_ON_LEVEL);
	} else {
		mcu_pin_write(PIN_SPK_MUTE, !D878UV_SPK_ON_LEVEL);
		mcu_pin_write(PIN_VOICE_SPK, false);
	}
}

// board.chip_reg: chip 0 is the AT1846S (page 0 or 1), for the debug link's register access. Writes go through the
// driver's cache so it stays true
// Chip 1, a bring-up aid: one MCU pin, page = port (0 PA .. 4 PE), reg = pin. A read gives the pin's input level in
// bit 0 and its mode nibble in bits 11:8; a write sets 0 output low, 1 output high, 2 input floating, 3 input pull-up,
// 4 input pull-down. Refused: the transmit path's pins (board_rf_safe), USB, SWD, the USB pull-up, and the baseband's
// host port, supply and strap. PC6, PC7, PD1 and PD7 (set in the baseband's power-up on the family's other board, roles
// unknown) are allowed: the baseband restarts itself if one upsets it
// A transmit-path bench build (below) also allows PD0 (kept floating by board_rf_safe; the stock firmware's receive
// may drive it) and PA13 (SWDIO), the last MCU lines not yet tried for the receiver's missing gain
#ifndef D878UV_BENCH_TXPATH
#define D878UV_BENCH_TXPATH	0
#endif
#if D878UV_BENCH_TXPATH
#define BENCH_PA_EXTRA		(1u << 13)
#define BENCH_PD_EXTRA		(1u << 0)
#else
#define BENCH_PA_EXTRA		0u
#define BENCH_PD_EXTRA		0u
#endif

static bool bench_pin_allowed(uint8_t port, uint8_t pin)
{
	static const uint16_t denied[5] = {
		(uint16_t)(((1u << 4) | (1u << 5) | (1u << 8) | (1u << 11) | (1u << 12) | (1u << 13) | (1u << 14)) &
			~BENCH_PA_EXTRA),							// PA4 PA5 PA8 USB SWD
		0,
		(1u << 4) | (1u << 12),								// PC4, the baseband's strap PC12
		(uint16_t)(~((1u << 1) | (1u << 7)) & ~BENCH_PD_EXTRA),			// PD but PD1, PD7: the host port and PD0
		(1u << 2) | (1u << 6),								// PE2 (USB pull-up), PE6
	};
	return port < 5u && pin < 16u && !(denied[port] >> pin & 1u);
}

static gd32_gpio_t *const bench_ports[5] = { GPIOA, GPIOB, GPIOC, GPIOD, GPIOE };

// The transmit-enable lines PC4 and PE6: low is the transmitter's off state on the family's radios (the AT-D868UV's
// firmware drives them high only per transmitted burst; the other GD32 board's rf_safe drives PE6 low). A bench session
// may set them low or floating, never high
static bool bench_tx_line(uint8_t port, uint8_t pin)
{
	return (port == 2u && pin == 4u) || (port == 4u && pin == 6u);
}

// A bench build with D878UV_BENCH_TXPATH=1 (never a release) may also set PC4/PE6 high and drive PA4's DAC (chip 4),
// to look for the receive path's switching on the transmit-path lines. The RF chip's tx_on stays clear and tx() refuses,
// so nothing is modulated; the bench script checks tx_on on every sample

static bool bench_pin(uint8_t port, uint8_t pin, uint32_t *val, bool write)
{
	if (bench_tx_line(port, pin) && (!write || *val == 0u || *val == 2u || (D878UV_BENCH_TXPATH && *val == 1u))) {
		gd32_gpio_t *t = port == 2u ? GPIOC : GPIOE;
		uint16_t tm = (uint16_t)(1u << pin);
		if (write) {
			if (*val == 0u || *val == 1u) {
				mcu_pin_out(t, tm, *val == 1u, false);
			} else {
				mcu_pin_in(t, tm, MCU_PULL_NONE);
			}
		}
		uint32_t tctl = pin < 8u ? t->CTL0 : t->CTL1;
		*val = (mcu_pin_read(t, tm) ? 1u : 0u) | ((tctl >> ((pin & 7u) * 4u)) & 0xFu) << 8;
		return true;
	}
	if (!bench_pin_allowed(port, pin)) {
		return false;
	}
	gd32_gpio_t *g = bench_ports[port];
	uint16_t m = (uint16_t)(1u << pin);
	if (write) {
		switch (*val) {
		case 0: mcu_pin_out(g, m, false, false); break;
		case 1: mcu_pin_out(g, m, true, false); break;
		case 2: mcu_pin_in(g, m, MCU_PULL_NONE); break;
		case 3: mcu_pin_in(g, m, MCU_PULL_UP); break;
		case 4: mcu_pin_in(g, m, MCU_PULL_DOWN); break;
		default: return false;
		}
	}
	uint32_t ctl = pin < 8u ? g->CTL0 : g->CTL1;
	*val = (mcu_pin_read(g, m) ? 1u : 0u) | ((ctl >> ((pin & 7u) * 4u)) & 0xFu) << 8;
	return true;
}

// PA6 as TIMER2 channel 0's PWM, 12 bits at about 29 kHz: the receive front end's tuning voltage, set by rx() from
// rxtune.h. Chip 2 on the debug link reads it and, for bench work, overrides it until the next retune: a write sets
// the duty 0..4095, 0xFFFF releases PA6 to an input; a read gives the duty, or 0xFFFF when released
#define TUNE_TIMER		TIMER_BASE(2)	// GD32 TIMER2 (the STM32's TIM3), on APB1
#define TUNE_TOP		4095u
#define TIMER_CHCTL0_REG(b)	GD32_REG((b) + 0x18u)
#define TIMER_CH0CV_REG(b)	GD32_REG((b) + 0x34u)
static uint32_t tune_duty = 0xFFFFu;

static void tune_set(uint32_t duty)
{
	if (duty > TUNE_TOP) {
		mcu_pin_in(GPIOA, MCU_PIN(6), MCU_PULL_NONE);
		TIMER_CTL0(TUNE_TIMER) = 0;
		tune_duty = 0xFFFFu;
		return;
	}
	if (tune_duty == 0xFFFFu) {
		RCU_APB1EN |= 1u << 1;		// TIMER2
		(void)RCU_APB1EN;
		TIMER_CTL0(TUNE_TIMER) = 0;
		TIMER_PSC(TUNE_TIMER) = 0;
		TIMER_CAR(TUNE_TIMER) = TUNE_TOP;
		TIMER_CHCTL0_REG(TUNE_TIMER) = (6u << 4) | (1u << 3);	// CH0: PWM mode 0, shadowed compare
		TIMER_CHCTL2(TUNE_TIMER) = 1u << 0;			// CH0 output on
		TIMER_SWEVG(TUNE_TIMER) = TIMER_SWEVG_UPG;
		TIMER_CTL0(TUNE_TIMER) = TIMER_CTL0_CEN | (1u << 7);	// running, auto-reload shadowed
		mcu_pin_af(GPIOA, MCU_PIN(6), 2, false);
	}
	TIMER_CH0CV_REG(TUNE_TIMER) = duty;
	tune_duty = duty;
}

// Chip 3, a bring-up aid: PA5 as DAC channel 1 (12 bits; the AT-D868UV's "DAC channel 2, configured, use not seen",
// hardware-anytone.md 4.3). A write sets 0..4095; 0xFFFF switches the channel off and makes PA5 an input again. A read
// gives the value, or 0xFFFF when off. Nothing keys the transmitter: tx() refuses and the PA lines stay off
static uint32_t dac5_value = 0xFFFFu;

static void dac5_set(uint32_t v)
{
	if (v > 4095u) {
		if (mcu_dac_clocked()) {
			DAC_CTL &= ~DAC_CTL_DEN1;
		}
		mcu_pin_in(GPIOA, MCU_PIN(5), MCU_PULL_NONE);
		dac5_value = 0xFFFFu;
		return;
	}
	if (dac5_value == 0xFFFFu) {
		mcu_dac_init(1);
	}
	mcu_dac_write(1, (uint16_t)v);
	dac5_value = v;
}

#if D878UV_BENCH_TXPATH
// Chip 4 (bench builds only): PA4 as DAC channel 0, the AT-D868UV's transmit power DAC. A write sets 0..4095; 0xFFFF
// switches it off and makes PA4 an input
static uint32_t dac4_value = 0xFFFFu;

static void dac4_set(uint32_t v)
{
	if (v > 4095u) {
		if (mcu_dac_clocked()) {
			DAC_CTL &= ~DAC_CTL_DEN0;
		}
		mcu_pin_in(GPIOA, MCU_PIN(4), MCU_PULL_NONE);
		dac4_value = 0xFFFFu;
		return;
	}
	if (dac4_value == 0xFFFFu) {
		mcu_dac_init(0);
	}
	mcu_dac_write(0, (uint16_t)v);
	dac4_value = v;
}
#endif

bool d878uv_chip_reg(uint8_t chip, uint8_t page, uint8_t reg, uint32_t *val, bool write)
{
#if D878UV_BENCH_TXPATH
	if (chip == 4) {
		if (write) {
			dac4_set(*val);
		}
		*val = dac4_value;
		return true;
	}
#endif
	if (chip == 3) {
		if (write) {
			dac5_set(*val);
		}
		*val = dac5_value;
		return true;
	}
#if CONFIG_DMR
#if D878UV_AUDIO_HUNT
	if (chip == 7) {
		d878uv_hunt_start(write ? (uint8_t)*val : 1u);	// the audio hunt's start: 1 DMR, 2 FM (audiohunt_d878uv.c)
		*val = 1;
		return true;
	}
#endif
	// Chip 8, a bring-up aid: an ADC channel's reading (reg = channel 0..17, 12 bits), read only: finding the volume
	// knob's and the battery's inputs
	if (chip == 8) {
		if (write || reg > 17u) {
			return false;
		}
		*val = mcu_adc_read(reg);
		return true;
	}
	// Chip 6, a bring-up aid: a TLV320AIC3204 register written through the modem (page, register, value); write only
	// Chip 5: the baseband's fields of up to 4 bytes (page = the packet TYPE), the longer ones through chip_reg_bytes
	if (chip == 5) {
		return d878uv_modem_field(page, reg, val, write);
	}
	if (chip == 6) {
		return write && *val <= 0xFFu && d878uv_modem_codec_write(page, reg, (uint8_t)*val);
	}
#endif
	if (chip == 2) {
		if (write) {
			tune_set(*val);
		}
		*val = tune_duty;
		return true;
	}
	if (chip == 1) {
		return bench_pin(page, reg, val, write);
	}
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
	.volume = volume,
	.volume_pcm = true,	// DMR's voice and its beeps go through the codec's HPL
};

// board.chip_reg_bytes (debuglink.md 3.24): chip 5 is the baseband's fields of any length (page = the packet TYPE,
// reg = the field ID), as on the family's other board
int d878uv_chip_reg_bytes(uint8_t chip, uint8_t pg, uint8_t reg, const uint8_t *data, uint8_t n, uint8_t *out,
			  uint8_t cap)
{
#if CONFIG_DMR
	if (chip == 5) {
		return d878uv_modem_field_bytes(pg, reg, data, n, out, cap);
	}
#else
	(void)chip, (void)pg, (void)reg, (void)data, (void)n, (void)out, (void)cap;
#endif
	return -1;
}
