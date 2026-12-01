// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The RadioFoundry Authors
// AT-D878UVII Plus bring-up stand-ins: the interfaces not written yet (docs/testing/d878uv-bringup.md). Each goes when
// its driver comes; the radio refuses to transmit and receives nothing
#include "d878uv.h"

static void nothing(void)
{
}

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

