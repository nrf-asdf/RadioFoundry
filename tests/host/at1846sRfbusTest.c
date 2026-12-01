// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The RadioFoundry Authors
// The AT1846S driver's bus on an rfbus_t (drivers/rf/at1846s/at1846s_rfbus.h): a write and a read reach the rfbus as
// one register frame each, with the value and the register intact, and the delay is the bus's
#include <stdio.h>
#include "rf/at1846s/at1846s_rfbus.h"

static int failures;

#define CHECK(cond) do { if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

typedef struct {
	rfbus_t bus;
	uint8_t last_reg;
	uint16_t last_val;
	unsigned writes, reads;
	uint16_t answer;
} fake_t;

static void fake_write(rfbus_t *b, uint8_t reg, uint16_t val)
{
	fake_t *f = (fake_t *)b;
	f->last_reg = reg;
	f->last_val = val;
	f->writes++;
}

static uint16_t fake_read(rfbus_t *b, uint8_t reg)
{
	fake_t *f = (fake_t *)b;
	f->last_reg = reg;
	f->reads++;
	return f->answer;
}

static unsigned delayed;
static void fake_delay(uint32_t ms)
{
	delayed += ms;
}

int main(void)
{
	fake_t f = { .bus = { .write = fake_write, .read = fake_read, .delay_ms = fake_delay } };
	at1846s_bus_t b;
	at1846s_bus_from_rfbus(&b, &f.bus);

	CHECK(b.write(b.ctx, 0x30, 0x1234));
	CHECK(f.writes == 1 && f.reads == 0 && f.last_reg == 0x30 && f.last_val == 0x1234);

	f.answer = 0x1846;
	uint16_t v = 0;
	CHECK(b.read(b.ctx, 0x00, &v));
	CHECK(v == 0x1846 && f.reads == 1 && f.last_reg == 0x00);

	b.delay_ms(5);
	CHECK(delayed == 5);

	if (failures) {
		printf("at1846sRfbusTest: %d failures\n", failures);
		return 1;
	}
	printf("at1846sRfbusTest: passed\n");
	return 0;
}
