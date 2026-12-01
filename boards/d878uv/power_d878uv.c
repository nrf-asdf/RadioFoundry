// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The RadioFoundry Authors
// AT-D878UVII Plus power: the LED (leds.h) and the power switch. The switch is the volume knob's, mechanical: the MCU
// loses power with it, so the radio is on while this runs, and there is no hold line to drive. The battery voltage and
// the volume knob aren't read yet (their ADC inputs aren't identified on this radio): CAP_NO_BATTERY until they are
#include "d878uv.h"
#include "pins.h"
#include "mcu_io.h"
#include "leds.h"

static void init(void)
{
	mcu_pin_out(GPIOE, LED_PE_ALL, false, false);	// all three colors off
}

static void latch(bool on)
{
	(void)on;	// nothing to hold: the switch cuts the supply itself
}

static bool switch_on(void)
{
	return true;	// required: the main loop calls it every pass (core/app/app.c)
}

static int8_t volume(void)
{
	return -1;	// no knob reading yet
}

static void led(uint8_t which, bool on)
{
	uint16_t m = led_pe_mask(which);
	if (m != 0) {
		mcu_pin_write(GPIOE, m, on);
	}
}

const hal_power_t d878uv_power = {
	.init = init,
	.latch = latch,
	.volume = volume,
	.switch_on = switch_on,
	.led = led,
};
