// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The RadioFoundry Authors
// AT-D878UVII Plus board diagnostics lines (the debug link's diag): the NAND and its range survey, the calibration
#include <stddef.h>
#include "d878uv.h"
#include "config.h"

#if CONFIG_DIAG

typedef struct {
	char *p, *end;
} out_t;

static void put(out_t *o, const char *s)
{
	while (*s && o->p < o->end) {
		*o->p++ = *s++;
	}
}

static void put_u(out_t *o, uint32_t v)
{
	char t[11];
	int n = 0;
	do {
		t[n++] = (char)('0' + v % 10);
		v /= 10;
	} while (v && n < 10);
	while (n && o->p < o->end) {
		*o->p++ = t[--n];
	}
}

static void put_x(out_t *o, uint32_t v, int digits)
{
	for (int i = digits - 1; i >= 0 && o->p < o->end; i--) {
		*o->p++ = "0123456789ABCDEF"[(v >> (4 * i)) & 0xF];
	}
}

bool d878uv_diag_line(uint8_t i, char *buf, uint8_t len)
{
	out_t o = { buf, buf + len - 1 };
	if (i == 0) {
		const d878uv_nand_survey_t *s = d878uv_nand_survey();
		put(&o, "nand id=");
		put_x(&o, d878uv_nand_id(), 4);
		put(&o, " erased=");
		put_u(&o, s->erased);
		put(&o, " written=");
		put_u(&o, s->written);
		put(&o, "/");
		put_u(&o, s->unread);
		put(&o, " run=");
		put_u(&o, s->run_first);
		put(&o, "+");
		put_u(&o, s->run_len);
	} else if (i == 1) {
		const cal878_t *c = d878uv_cal();
		put(&o, "cal read=");
		put_u(&o, c != NULL);
		if (c != NULL) {
			put(&o, " valid=");
			put_u(&o, c->valid);
			put(&o, " eccf=");
			put_u(&o, d878uv_cal_ecc_fails());
			put(&o, " uhf_hz=");
			put_u(&o, c->uhf_hz[0]);
			put(&o, " vhf_hz=");
			put_u(&o, c->vhf_hz[0]);
			put(&o, " uhf0[0]=");
			put_u(&o, c->uhf[0][0]);
		}
	} else if (i == 5) {
		const d878uv_nand_survey_t *s = d878uv_nand_survey();
		put(&o, "store ");
		put_u(&o, D878UV_NAND_RFOUNDRY_FIRST);
		put(&o, "+");
		put_u(&o, D878UV_NAND_RFOUNDRY_COUNT);
		put(&o, " pages_erased=");
		put_u(&o, s->pages_erased);
		put(&o, " unread=");
		put_u(&o, s->pages_unread);
		put(&o, " bad=");
		put_u(&o, s->bad_blocks);
		put(&o, " used=");
		put_u(&o, s->page_first_used);
	} else if (i == 2) {
		uint8_t f[3], ecc = 0, a[8], b[8];
		uint32_t fails[2] = { 0, 0 };
		d878uv_nand_evidence(f, &ecc, a, b, fails);
		put(&o, "nf B0=");
		put_x(&o, f[0], 2);
		put(&o, " C0=");
		put_x(&o, f[1], 2);
		put(&o, " A0=");
		put_x(&o, f[2], 2);
		put(&o, " ecc=");
		put_u(&o, ecc);
		put(&o, " f=");
		put_u(&o, fails[0]);
		put(&o, ",");
		put_u(&o, fails[1]);
	} else if (i == 3 || i == 4) {
		uint8_t f[3], ecc = 0, a[8], b[8];
		uint32_t fails[2];
		d878uv_nand_evidence(f, &ecc, a, b, fails);
		put(&o, i == 3 ? "raw1792=" : "rawcal=");
		for (unsigned k = 0; k < 8; k++) {
			put_x(&o, i == 3 ? a[k] : b[k], 2);
		}
	} else {
		return false;
	}
	*o.p = '\0';
	return true;
}

#endif
