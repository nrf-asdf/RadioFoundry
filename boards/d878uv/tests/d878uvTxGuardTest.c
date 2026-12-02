// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The RadioFoundry Authors
// The transmit guard (txguard.h): a bench switch and a time limit around every key-up
#include <stdio.h>
#include "txguard.h"

static int failures;

#define CHECK(cond) do { if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

int main(void)
{
	CHECK(!txg_expired(1000, 3999, 3000));
	CHECK(txg_expired(1000, 4000, 3000));
	CHECK(txg_expired(0xFFFFFF00u, 0x00000BB8u, 3000));	// across the millisecond counter's wrap
	CHECK(!txg_may_key(false, true, true));			// a user image never keys before the release
	CHECK(!txg_may_key(true, false, true));			// the band's .tx false
	CHECK(!txg_may_key(true, true, false));			// out of band
	CHECK(txg_may_key(true, true, true));
	CHECK(TXG_BENCH_LIMIT_MS == 3000u);
	if (failures) {
		printf("d878uvTxGuardTest: %d failures\n", failures);
		return 1;
	}
	printf("d878uvTxGuardTest: passed\n");
	return 0;
}
