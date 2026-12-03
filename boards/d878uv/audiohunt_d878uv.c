// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The RadioFoundry Authors
// AT-D878UVII Plus bench build only (D878UV_AUDIO_HUNT=1): the search for the DMR voice's way to the speaker. The USB
// cable plugs into the speaker jack and cuts the speaker, so nothing can be changed while someone listens: this task
// steps through the candidate settings by itself and shows the step's number large on the screen, so the listener
// notes the numbers where voice plays. Started by the debug link (chip 7, any write) once the radio is set up.
// Each step holds until a played call has kept the speaker amplifier on for HUNT_HEARD_MS, or HUNT_MAX_MS passes; the
// number shows green while the amplifier is on. Every step puts its line back before the next. The task holds the
// display's lock, so the screen and the keys stop: power off to end it. The transmit path's lines (PC4, PE6, PA4,
// PA5, PD0) are never touched
#include "config.h"

#if D878UV_AUDIO_HUNT && CONFIG_DMR

#include "d878uv.h"
#include "pins.h"
#include "mcu_io.h"
#include "hal_time.h"
#include "FreeRTOS.h"
#include "task.h"

#define HUNT_HEARD_MS	10000u
#define HUNT_MAX_MS	60000u
#define RF_GPIO_BASE	0x90C3u		// GPIO0 high, GPIO3 high (the 4FSK kept off the speaker), GPIO6 squelch, GPIO7 low

enum { K_BASE, K_GATE_OPEN, K_PIN, K_RFGPIO };

typedef struct {
	uint8_t kind;
	uint8_t port;		// K_PIN: 0 PA .. 4 PE; K_RFGPIO: the AT1846S GPIO
	uint8_t pin;		// K_PIN: the pin; K_RFGPIO: the code (2 low, 3 high)
	uint8_t level;		// K_PIN: the level driven
} step_t;

// Every MCU line not yet tied to a role, but the transmit path's (PD0 among them: the baseband's burst line, an input),
// SWD, USB, the baseband's strap and PA0 (held low by the board: not driven high)
static const uint8_t pins[][2] = {
	{ 4, 0 }, { 2, 3 }, { 0, 1 }, { 2, 13 }, { 1, 9 }, { 2, 10 }, { 2, 11 }, { 0, 9 }, { 0, 2 }, { 0, 3 },
	{ 2, 0 }, { 2, 1 }, { 2, 2 }, { 2, 14 }, { 2, 15 }, { 2, 6 }, { 2, 7 }, { 3, 1 }, { 3, 7 },
};
static const uint8_t rf_gpios[] = { 1, 2, 5 };

#define N_STEPS		(2u + 2u * (sizeof(pins) / sizeof(pins[0])) + 2u * sizeof(rf_gpios))

static gd32_gpio_t *const ports[5] = { GPIOA, GPIOB, GPIOC, GPIOD, GPIOE };
static volatile uint8_t started;	// 1: the DMR voice hunt; 2: the FM hunt (fm_hunt); 3: the mic power hunt


static step_t step_at(uint32_t i)
{
	step_t s = { K_BASE, 0, 0, 0 };
	if (i == 1) {
		s.kind = K_GATE_OPEN;
	} else if (i >= 2 && i < 2u + 2u * (sizeof(pins) / sizeof(pins[0]))) {
		uint32_t k = (i - 2u) / 2u;
		s.kind = K_PIN;
		s.port = pins[k][0];
		s.pin = pins[k][1];
		s.level = (i - 2u) % 2u == 0u;	// high first, then low
	} else if (i >= 2u + 2u * (sizeof(pins) / sizeof(pins[0]))) {
		uint32_t k = i - 2u - 2u * (sizeof(pins) / sizeof(pins[0]));
		s.kind = K_RFGPIO;
		s.port = rf_gpios[k / 2u];
		s.pin = k % 2u == 0u ? 3u : 2u;
	}
	return s;
}

static void rf_gpio(uint16_t word)
{
	uint32_t v = word;
	(void)d878uv_chip_reg(0, 0, 0x1F, &v, true);
}

// Seven segments, a-g, per digit
static const uint8_t seg[10] = { 0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F };

static void digit(uint16_t x, uint16_t y, uint8_t d, uint16_t color)
{
	const uint16_t w = 50, h = 90, t = 10;
	uint8_t m = seg[d % 10u];
	d878uv_display_fill(x, y, x + w, y + h, 0x0000);
	if (m & 0x01) d878uv_display_fill(x, y, x + w, y + t, color);			// a
	if (m & 0x02) d878uv_display_fill(x + w - t, y, x + w, y + h / 2u, color);		// b
	if (m & 0x04) d878uv_display_fill(x + w - t, y + h / 2u, x + w, y + h, color);	// c
	if (m & 0x08) d878uv_display_fill(x, y + h - t, x + w, y + h, color);		// d
	if (m & 0x10) d878uv_display_fill(x, y + h / 2u, x + t, y + h, color);		// e
	if (m & 0x20) d878uv_display_fill(x, y, x + t, y + h / 2u, color);			// f
	if (m & 0x40) d878uv_display_fill(x, y + h / 2u - t / 2u, x + w, y + h / 2u + t / 2u, color);	// g
}

static void show(uint32_t n, bool amp)
{
	uint16_t color = amp ? 0x07E0 : 0xFFFF;
	digit(22, 19, (uint8_t)(n / 10u), color);
	digit(88, 19, (uint8_t)(n % 10u), color);
}

static void reg_write(uint8_t reg, uint16_t v)
{
	uint32_t w = v;
	(void)d878uv_chip_reg(0, 0, reg, &w, true);
}

// The FM hunt: the AT1846S's voice path select (0x3A bits 14:12) through its eight values with the direct path open
// (GPIO3 released, the AT1846S's own audio path; it gave only the GPIO3 tone, session 47). Each step holds until the squelch has kept the amplifier on for
// FM_HEARD_MS: the listener keys the other radio a few seconds at a time
#define FM_HEARD_MS	3000u
static void fm_hunt(void)
{
	for (uint32_t v = 0; v < 8u; v++) {
		rf_gpio(0x9003u);
		reg_write(0x3A, (uint16_t)(0x00C3u | (v << 12)));
		uint32_t heard = 0, last = hal_millis();
		bool was = false;
		show(v, false);
		while (heard < FM_HEARD_MS) {
			vTaskDelay(pdMS_TO_TICKS(100));
			uint32_t now = hal_millis();
			bool amp = mcu_pin_read(GPIOA, MCU_PIN(7)) == D878UV_SPK_ON_LEVEL;
			if (amp) {
				heard += now - last;
			}
			last = now;
			if (amp != was) {
				show(v, amp);
				was = amp;
			}
		}
	}
	reg_write(0x3A, 0x00C3u);
}

// The mic power hunt (2026-12-03, the owner's approved list): the microphone carried nothing in any routing (hunts
// 2-7), so its supply. In FM receive with the squelch open (the codec as the baseband leaves it), a tone at the mic and
// the listener's ear: the codec's MICBIAS (page 1 0x33) off, 1.25 V, 2.5 V, from the supply; then with the bias at
// 2.5 V, PA1, PC3, PC13 high, then low. MIC_STEP_MS each, the number from 1; every line back as it was after its step
#define MIC_STEP_MS	10000u
static const uint8_t mic_bias[] = { 0x00, 0x40, 0x60, 0x70 };
static const uint8_t mic_pins[][2] = { { 0, 1 }, { 2, 3 }, { 2, 13 } };
static void mic_hunt(void)
{
	uint32_t n = 1;
	show(0, false);		// a lead-in: time to unplug the USB cable
	vTaskDelay(pdMS_TO_TICKS(20000));
	for (uint32_t b = 0; b < sizeof(mic_bias); b++, n++) {
		(void)d878uv_modem_codec_write(1, 0x33, mic_bias[b]);
		show(n, false);
		vTaskDelay(pdMS_TO_TICKS(MIC_STEP_MS));
	}
	(void)d878uv_modem_codec_write(1, 0x33, 0x60);
	for (uint32_t lv = 0; lv < 2u; lv++) {
		for (uint32_t k = 0; k < sizeof(mic_pins) / sizeof(mic_pins[0]); k++, n++) {
			gd32_gpio_t *g = ports[mic_pins[k][0]];
			uint8_t pin = mic_pins[k][1];
			uint16_t m = (uint16_t)(1u << pin);
			volatile uint32_t *c = pin < 8u ? &g->CTL0 : &g->CTL1;
			uint32_t sh = (pin & 7u) * 4u, ctl = *c, octl = g->OCTL;
			mcu_pin_out(g, m, lv == 0u, false);
			show(n, lv == 0u);
			vTaskDelay(pdMS_TO_TICKS(MIC_STEP_MS));
			g->OCTL = (g->OCTL & ~(uint32_t)m) | (octl & m);
			*c = (*c & ~(0xFu << sh)) | (ctl & (0xFu << sh));
		}
	}
}

static void hunt_task(void *arg)
{
	(void)arg;
	while (!started) {
		vTaskDelay(pdMS_TO_TICKS(200));
	}
	d878uv_display_lock();		// held for good: the screen is the hunt's
	d878uv_display_fill(0, 0, 160, 128, 0x0000);
	if (started >= 2u) {
		if (started == 2u) {
			fm_hunt();
		} else {
			mic_hunt();
		}
		d878uv_display_fill(0, 0, 160, 128, 0x001F);	// all done: blue
		for (;;) {
			vTaskDelay(pdMS_TO_TICKS(1000));
		}
	}
	for (uint32_t i = 0; i < N_STEPS; i++) {
		step_t s = step_at(i);
		gd32_gpio_t *g = ports[s.port];
		uint16_t m = (uint16_t)(1u << s.pin);
		uint32_t ctl = 0, octl = 0;
		rf_gpio(s.kind == K_GATE_OPEN ? 0x9003u : RF_GPIO_BASE);
		if (s.kind == K_PIN) {
			ctl = s.pin < 8u ? g->CTL0 : g->CTL1;
			octl = g->OCTL;
			mcu_pin_out(g, m, s.level != 0u, false);
		} else if (s.kind == K_RFGPIO) {
			rf_gpio((uint16_t)((RF_GPIO_BASE & ~(3u << (2u * s.port))) | ((uint32_t)s.pin << (2u * s.port))));
		}
		uint32_t t0 = hal_millis(), heard = 0, last = t0;
		bool was = false;
		show(i, false);
		while (heard < HUNT_HEARD_MS && hal_millis() - t0 < HUNT_MAX_MS) {
			vTaskDelay(pdMS_TO_TICKS(100));
			uint32_t now = hal_millis();
			bool amp = mcu_pin_read(GPIOA, MCU_PIN(7)) == D878UV_SPK_ON_LEVEL;
			if (amp) {
				heard += now - last;
			}
			last = now;
			if (amp != was) {
				show(i, amp);
				was = amp;
			}
		}
		if (s.kind == K_PIN) {
			// The line as it was: its mode and level
			volatile uint32_t *c = s.pin < 8u ? &g->CTL0 : &g->CTL1;
			uint32_t sh = (s.pin & 7u) * 4u;
			g->OCTL = (g->OCTL & ~(uint32_t)m) | (octl & m);
			*c = (*c & ~(0xFu << sh)) | (ctl & (0xFu << sh));
		}
	}
	rf_gpio(RF_GPIO_BASE);
	d878uv_display_fill(0, 0, 160, 128, 0x001F);	// all done: blue
	for (;;) {
		vTaskDelay(pdMS_TO_TICKS(1000));
	}
}

void d878uv_hunt_start(uint8_t which)
{
	started = which == 2u || which == 3u ? which : 1u;
}

void d878uv_hunt_init(void)
{
	xTaskCreate(hunt_task, "hunt", 256, NULL, tskIDLE_PRIORITY + 2, NULL);
}

#endif
