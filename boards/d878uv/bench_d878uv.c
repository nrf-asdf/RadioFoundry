// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The RadioFoundry Authors
// AT-D878UVII Plus bench build only (D878UV_BENCH_STEPS=1): the operator-paced step runner. The USB cable cuts the
// speaker, so the operator works alone with the cable out: the screen shows the step, what it tries and what to do;
// the key above PTT moves on (a long press repeats the step), the key below marks "heard it". The marks are read back
// over the debug link afterwards (diag). Started by the debug link (chip 7, write 4) once the radio is set up. The task
// holds the display's lock for good, which also stops the keypad scan: the task passes the PTT to the radio itself,
// only in a PTT step (the transmit guard's limits as for any key).
// Power off to end it. The logic is bench_steps.h; this file is the screen, the keys and the step table
#include "config.h"

#if D878UV_BENCH_STEPS && CONFIG_DMR

#include "d878uv.h"
#include "pins.h"
#include "mcu_io.h"
#include "hal_time.h"
#include "FreeRTOS.h"
#include "task.h"
#include "bench_steps.h"
#include "radio/radio.h"

#define POLL_MS		20u
#define LONG_MS		800u

#define BLACK		0x0000u
#define WHITE		0xFFFFu
#define YELLOW		0xFFE0u
#define GREEN		0x07E0u
#define CYAN		0x07FFu
#define BLUE		0x001Fu

// ---- The step table: a mic enable line? (2026-12-03) ---------------------------------------------------------------
// The voice is faint on IN1L under a hiss that comes in on the IN1L line itself (not the PA's RF, not the bias): the
// mark of a microphone behind a stage that is off (an unpowered preamp, an open switch; AnyTone's menu has "internal
// mic on/off"). The best setting so far (IN1L at 40k, 40 dB, 2.5 V, AGC off), then each line not yet tied to a role
// changed in turn during the key: the AT1846S's GPIOs (0x1F, two bits each: 2 low, 3 high; the board's word 0x90C3:
// GPIO0 high, GPIO3 high, GPIO6 squelch, GPIO7 low), then the MCU lines held at the baseband's power-up (PC6, PC7,
// PD1, PD7; changing them may upset the baseband)

typedef struct {
	uint8_t mic[7];		// page 1: 0x33 bias, 0x34 left +, 0x36 left -, 0x37 right +, 0x39 right -, 0x3B left gain, 0x3C
	uint8_t agc;		// page 0 0x56 (0: off)
	uint8_t agc_max;	// page 0 0x58
	uint8_t floating;	// page 1 0x3A
	uint16_t dac;		// the PA drive (0: as set)
	uint16_t r1f;		// the AT1846S's GPIO word at the key (0: the board's)
	uint8_t port;		// 0xFF: no pin
	uint8_t pin;
	uint8_t level;
	uint16_t r30;
	uint16_t r3a;
	char name[28];
	uint8_t tone;		// FM: WORK_MODE's debug byte (1 mod-port sine, 9 test tone, 0 the microphone)
	uint8_t rfmode;		// FM: 1 the RF chip's DMR table during the key, 2 only its 0x40 bit 0, 3 its own FM
	uint16_t extra;		// FM: fields before the transmit (d878uv_modem_fm_tx_extra)
	uint8_t bypass;		// codec analog bypass: 1 the left mic PGA (MAL) to LOL, 2 to LOL and HPL
	uint8_t nw;		// RF chip writes during an FM key
	uint8_t wr[3];
	uint16_t wv[3];
} step_t;

// FM voice transmit, run 17: run 15 again from the start (run 16's "nothing" was the receiver's volume at zero). Since
// run 15 every FM key sets the mic source and the vendor gains (rf_fm_tx.h), so steps 4 and 5 now match; the baseband's
// analog transmit is bench mode 4
#define TN(n, r2, v2)	{ .mic = { 0 }, .dac = 512, .r30 = 0x6046, .r3a = 0x10C3, .port = 0xFF, .name = n, .rfmode = 3, \
			  .nw = 3, .wr = { 0x35, 0x79, r2 }, .wv = { 10000, 0xD932, v2 } }
static const step_t table[] = {
	TN("RF TONE - NO TALK", 0x41, 0x4405),
	TN("RF TONE 2 - NO TALK", 0x41, 0x4431),
	TN("RF TONE 3 - NO TALK", 0x59, 0x0FD0),
	{ .mic = { 0 }, .dac = 512, .r30 = 0x6046, .r3a = 0x40C3, .port = 0xFF, .name = "RF MIC - TALK", .rfmode = 3 },
	{ .mic = { 0 }, .dac = 512, .r30 = 0x6046, .r3a = 0x40C3, .port = 0xFF, .name = "RF MIC GAIN - TALK", .rfmode = 3,
	  .nw = 2, .wr = { 0x44, 0x41 }, .wv = { 0x0FC8, 0x4705 } },
	{ .mic = { 0 }, .dac = 512, .port = 0xFF, .name = "DMR CHIP TONE - NO TALK", .tone = 9, .rfmode = 4 },
	{ .mic = { 0 }, .dac = 512, .port = 0xFF, .name = "DMR CHIP VOICE - TALK", .tone = 0, .rfmode = 4 },
	{ .mic = { 0 }, .dac = 512, .r30 = 0x6046, .r3a = 0x40C3, .port = 0xFF, .name = "DMR TONE TO RF - NO TALK",
	  .tone = 9, .rfmode = 4 },
};
#define N_STEPS		((uint16_t)(sizeof(table) / sizeof(table[0])))

static void step_get(uint16_t i, step_t *s)
{
	*s = table[i];
}

static uint8_t kinds[N_STEPS];
static gd32_gpio_t *const ports[5] = { GPIOA, GPIOB, GPIOC, GPIOD, GPIOE };
static uint32_t saved_ctl, saved_octl;	// the pin step's line as it was
static volatile uint8_t started;
static bench_t b;
static step_t cur;			// the current step, decoded

// Every key's step and start (uptime, s), and the steps marked "heard it", for the debug link afterwards
#define LOG_MAX		400u
static struct {
	uint16_t step;
	uint16_t sec;
} keylog[LOG_MAX];
static uint16_t n_keys;
static uint8_t meter_min, meter_max;	// the RF chip's mic level (0x1A[7:0]) while the PTT is held
static uint32_t meter_sum, meter_n;
#define TRACE_MAX	200u
static uint8_t trace[TRACE_MAX];	// the first key's mic levels, one per poll (20 ms), for the debug link
static uint16_t trace_n;
static uint8_t step_mic_min[8], step_mic_max[8], step_txd_min[8], step_txd_max[8];	// per step, in transmit
static uint8_t markbits[(N_STEPS + 7u) / 8u];

static void apply(uint16_t i)
{
	step_get(i, &cur);
	d878uv_modem_fm_tx_tone(cur.tone);
	d878uv_bench_rfmode(cur.rfmode);
	d878uv_bench_rf_writes(cur.wr, cur.wv, cur.nw);
	d878uv_modem_fm_tx_extra((uint8_t)cur.extra);
	if (cur.bypass != 0u) {
		(void)d878uv_modem_codec_write(0, 0x56, 0x00);	// the left AGC off: 0x3B applies
		(void)d878uv_modem_codec_write(1, 0x34, 0x80);	// IN1L, the microphone
		(void)d878uv_modem_codec_write(1, 0x3B, 0x28);	// 20 dB
		(void)d878uv_modem_codec_write(1, 0x18, 0x00);	// MAL at 0 dB
		(void)d878uv_modem_codec_write(1, 0x09, 0x3F);	// HPL, HPR, LOL, LOR, MAL, MAR powered
		(void)d878uv_modem_codec_write(1, 0x0E, 0x0A);	// LOL: the left DAC and MAL
		if (cur.bypass == 2u) {
			(void)d878uv_modem_codec_write(1, 0x0C, 0x0A);	// HPL: the left DAC and MAL
		}
	}
	d878uv_bench_mic(cur.mic);
	d878uv_bench_agc(cur.agc, cur.agc_max);
	d878uv_bench_floating(cur.floating);
	d878uv_bench_rf_gpio(cur.r1f);
	if (cur.dac != 0u) {
		d878uv_bench_dac(cur.dac);
	}
	d878uv_bench_rf(cur.r30, cur.r3a);
	if (cur.mic[1] != 0u) {
		(void)d878uv_modem_codec_write(1, 0x33, cur.mic[0]);	// the bias now, so the mic has settled by the key
	}
	if (cur.port != 0xFFu) {
		gd32_gpio_t *g = ports[cur.port];
		volatile uint32_t *c = cur.pin < 8u ? &g->CTL0 : &g->CTL1;
		saved_ctl = *c;
		saved_octl = g->OCTL;
		mcu_pin_out(g, (uint16_t)(1u << cur.pin), cur.level != 0u, false);
	}
}

static void undo(uint16_t i)
{
	(void)i;	// cur is still the step to undo
	if (cur.port != 0xFFu) {
		gd32_gpio_t *g = ports[cur.port];
		uint16_t m = (uint16_t)(1u << cur.pin);
		volatile uint32_t *c = cur.pin < 8u ? &g->CTL0 : &g->CTL1;
		uint32_t sh = (cur.pin & 7u) * 4u;
		g->OCTL = (g->OCTL & ~(uint32_t)m) | (saved_octl & m);
		*c = (*c & ~(0xFu << sh)) | (saved_ctl & (0xFu << sh));
	}
	d878uv_bench_rf(0, 0);
	d878uv_bench_rf_gpio(0);
}

// ---- The screen: a 5x7 font, scaled ---------------------------------------------------------------------------------

static const uint8_t font[][5] = {
	{ 0x00, 0x00, 0x00, 0x00, 0x00 },	// ' '
	{ 0x3E, 0x51, 0x49, 0x45, 0x3E }, { 0x00, 0x42, 0x7F, 0x40, 0x00 }, { 0x42, 0x61, 0x51, 0x49, 0x46 },
	{ 0x21, 0x41, 0x45, 0x4B, 0x31 }, { 0x18, 0x14, 0x12, 0x7F, 0x10 }, { 0x27, 0x45, 0x45, 0x45, 0x39 },
	{ 0x3C, 0x4A, 0x49, 0x49, 0x30 }, { 0x01, 0x71, 0x09, 0x05, 0x03 }, { 0x36, 0x49, 0x49, 0x49, 0x36 },
	{ 0x06, 0x49, 0x49, 0x29, 0x1E },	// '0'-'9'
	{ 0x7E, 0x11, 0x11, 0x11, 0x7E }, { 0x7F, 0x49, 0x49, 0x49, 0x36 }, { 0x3E, 0x41, 0x41, 0x41, 0x22 },
	{ 0x7F, 0x41, 0x41, 0x22, 0x1C }, { 0x7F, 0x49, 0x49, 0x49, 0x41 }, { 0x7F, 0x09, 0x09, 0x09, 0x01 },
	{ 0x3E, 0x41, 0x49, 0x49, 0x7A }, { 0x7F, 0x08, 0x08, 0x08, 0x7F }, { 0x00, 0x41, 0x7F, 0x41, 0x00 },
	{ 0x20, 0x40, 0x41, 0x3F, 0x01 }, { 0x7F, 0x08, 0x14, 0x22, 0x41 }, { 0x7F, 0x40, 0x40, 0x40, 0x40 },
	{ 0x7F, 0x02, 0x0C, 0x02, 0x7F }, { 0x7F, 0x04, 0x08, 0x10, 0x7F }, { 0x3E, 0x41, 0x41, 0x41, 0x3E },
	{ 0x7F, 0x09, 0x09, 0x09, 0x06 }, { 0x3E, 0x41, 0x51, 0x21, 0x5E }, { 0x7F, 0x09, 0x19, 0x29, 0x46 },
	{ 0x46, 0x49, 0x49, 0x49, 0x31 }, { 0x01, 0x01, 0x7F, 0x01, 0x01 }, { 0x3F, 0x40, 0x40, 0x40, 0x3F },
	{ 0x1F, 0x20, 0x40, 0x20, 0x1F }, { 0x3F, 0x40, 0x38, 0x40, 0x3F }, { 0x63, 0x14, 0x08, 0x14, 0x63 },
	{ 0x07, 0x08, 0x70, 0x08, 0x07 }, { 0x61, 0x51, 0x49, 0x45, 0x43 },	// 'A'-'Z'
	{ 0x00, 0x60, 0x60, 0x00, 0x00 },	// '.'
	{ 0x00, 0x36, 0x36, 0x00, 0x00 },	// ':'
	{ 0x08, 0x08, 0x08, 0x08, 0x08 },	// '-'
	{ 0x20, 0x10, 0x08, 0x04, 0x02 },	// '/'
	{ 0x02, 0x01, 0x51, 0x09, 0x06 },	// '?'
	{ 0x00, 0x00, 0x5F, 0x00, 0x00 },	// '!'
};

static uint8_t glyph(char c)
{
	if (c >= '0' && c <= '9') {
		return (uint8_t)(1 + c - '0');
	}
	if (c >= 'a' && c <= 'z') {
		c = (char)(c - 'a' + 'A');
	}
	if (c >= 'A' && c <= 'Z') {
		return (uint8_t)(11 + c - 'A');
	}
	switch (c) {
	case '.': return 37;
	case ':': return 38;
	case '-': return 39;
	case '/': return 40;
	case '?': return 41;
	case '!': return 42;
	default: return 0;
	}
}

// Text from (x, y), scale s, wrapping at the screen's edge and at '\n'
static void text(uint16_t x, uint16_t y, uint8_t s, uint16_t color, const char *str)
{
	uint16_t cx = x;
	for (; *str; str++) {
		if (*str == '\n' || cx + 5u * s > 160u) {
			cx = x;
			y = (uint16_t)(y + 9u * s);
			if (*str == '\n') {
				continue;
			}
		}
		const uint8_t *g = font[glyph(*str)];
		for (uint8_t col = 0; col < 5u; col++) {
			for (uint8_t row = 0; row < 7u; row++) {
				if (g[col] & (1u << row)) {
					uint16_t px = (uint16_t)(cx + col * s), py = (uint16_t)(y + row * s);
					d878uv_display_fill(px, py, (uint16_t)(px + s), (uint16_t)(py + s), color);
				}
			}
		}
		cx = (uint16_t)(cx + 6u * s);
	}
}

static void num(char *p, uint32_t v)
{
	char t[5];
	int n = 0;
	do {
		t[n++] = (char)('0' + v % 10u);
		v /= 10u;
	} while (v && n < 4);
	while (n) {
		*p++ = t[--n];
	}
	*p = '\0';
}

static const char *instruction(void)
{
	switch (b.phase) {
	case BP_PICK_KEY: return "PRESS THE KEY\nABOVE PTT";
	case BP_LISTEN: return "PLAY TONE AT MIC\nLISTEN. STOP TONE\nTHEN PRESS NEXT";
	case BP_KEY: return "PTT 2S AS ABOVE\nHEARD ON 7900?\nLOWER=YES TOP=NEXT";
	case BP_RECORD: return "PLAY TONE NOW\nPRESS NEXT TO STOP";
	case BP_PLAYBACK: return "STOP TONE\nPLAYING BACK...";
	case BP_PLAY_DONE: return "PLAY DONE\nPRESS NEXT";
	default: return "ALL DONE\nPLUG IN USB";
	}
}

static void draw(bool marked)
{
	char head[16];
	d878uv_display_fill(0, 0, 160, 128, BLACK);
	if (b.phase == BP_PICK_KEY) {
		text(4, 4, 3, CYAN, "BENCH");
	} else if (b.phase == BP_DONE) {
		text(4, 4, 3, GREEN, "DONE");
	} else {
		num(head, b.step + 1u);
		char *p = head;
		while (*p) {
			p++;
		}
		*p++ = '/';
		num(p, N_STEPS);
		text(4, 4, 3, marked ? GREEN : WHITE, head);
		text(4, 34, 2, CYAN, cur.name);
	}
	text(4, 70, 2, YELLOW, instruction());
	if (b.phase != BP_PICK_KEY && b.phase != BP_DONE) {
		text(4, 118, 1, WHITE, marked ? "MARKED: HEARD IT" : "TOP: NEXT  LOWER: HEARD IT");
	}
}

// ---- The keys and the task ------------------------------------------------------------------------------------------

static uint8_t keys_down(void)
{
	return (uint8_t)((mcu_pin_read(PIN_PF1) ? 0u : 1u) | (mcu_pin_read(PIN_PF2) ? 0u : 2u));
}

static void act(uint8_t a)
{
	if (a & BA_UNDO) {
		undo(b.undo_step);
	}
	if (a & BA_APPLY) {
		apply(b.step);
	}
	// BA_REC, BA_PLAY, BA_PLAY_STOP: the record-and-play steps (not in this table yet)
}

static void bench_task(void *arg)
{
	(void)arg;
	while (!started) {
		vTaskDelay(pdMS_TO_TICKS(200));
	}
	for (uint16_t i = 0; i < N_STEPS; i++) {
		kinds[i] = BENCH_PTT;
	}
	bench_init(&b, kinds, N_STEPS);
	d878uv_display_lock();	// held for good: the screen is the bench's, and the keypad scan (and the PTT) stop
	draw(false);
	uint8_t held = 0;
	uint32_t down_ms = 0;
	bool ptt = false;
	for (;;) {
		vTaskDelay(pdMS_TO_TICKS(POLL_MS));
		// The keypad scan is stopped (the display's lock): the PTT goes to the radio from here, only in a PTT step
		bool p = !mcu_pin_read(PIN_PTT) && b.phase == BP_KEY;
		if (p != ptt) {
			ptt = p;
			radio_req_ptt(p);
			if (p && n_keys < LOG_MAX) {
				keylog[n_keys].step = b.step;
				keylog[n_keys].sec = (uint16_t)(hal_millis() / 1000u);
				n_keys++;
			}
		}
		if (ptt) {
			uint32_t v = 0;
			if (d878uv_chip_reg(0, 0, 0x1A, &v, false)) {
				uint8_t m = (uint8_t)(v & 0xFFu);
				uint8_t t = (uint8_t)((v >> 8) & 0xFFu);
				if (b.step < 8u && m > 20u) {	// in transmit (the meter rests at 14 in receive)
					if (m > step_mic_max[b.step]) {
						step_mic_max[b.step] = m;
					}
					if (step_mic_min[b.step] == 0u || m < step_mic_min[b.step]) {
						step_mic_min[b.step] = m;
					}
					if (t > step_txd_max[b.step]) {
						step_txd_max[b.step] = t;
					}
					if (step_txd_min[b.step] == 0u || t < step_txd_min[b.step]) {
						step_txd_min[b.step] = t;
					}
				}
				if (meter_n == 0u || m < meter_min) {
					meter_min = m;
				}
				if (m > meter_max) {
					meter_max = m;
				}
				meter_sum += m;
				meter_n++;
				if (trace_n < TRACE_MAX) {
					trace[trace_n++] = m;
				}
			}
		}
		uint8_t k = keys_down();
		if (held == 0u && (k == 1u || k == 2u)) {
			held = k;
			down_ms = hal_millis();
		} else if (held != 0u && (k & held) == 0u) {
			bool long_press = hal_millis() - down_ms >= LONG_MS;
			uint8_t a = bench_key(&b, held == 1u ? 1u : 2u, long_press);
			if (a & BA_MARK) {
				markbits[b.step / 8u] |= (uint8_t)(1u << (b.step % 8u));
			}
			act(a);
			draw((markbits[b.step / 8u] >> (b.step % 8u)) & 1u);
			held = 0;
		}
	}
}

void d878uv_bench_start(void)
{
	started = 1;
}

void d878uv_bench_state(uint16_t *step, uint8_t *phase, uint16_t *keys)
{
	*step = b.step;
	*phase = (uint8_t)b.phase;
	*keys = n_keys;
}

static void put_u(char **p, char *end, uint32_t v)
{
	char t[6];
	int n = 0;
	do {
		t[n++] = (char)('0' + v % 10u);
		v /= 10u;
	} while (v && n < 5);
	while (n && *p < end) {
		*(*p)++ = t[--n];
	}
}

// Diag lines: 0 the marked steps (1-based), then the key log, 5 keys a line as step@uptime-seconds
bool d878uv_bench_line(uint8_t k, char *buf, uint8_t len)
{
	char *p = buf, *end = buf + len - 8;
	if (k == 0u) {
		const char *h = "bench marks:";
		if (meter_n != 0u) {
			const char *m = "meter min ";
			while (*m) {
				*p++ = *m++;
			}
			put_u(&p, end, meter_min);
			*p++ = ' ';
			put_u(&p, end, meter_max);
			*p++ = ' ';
			put_u(&p, end, meter_sum / meter_n);
			*p++ = ' ';
			put_u(&p, end, meter_n);
			*p++ = ' ';
		}
		while (*h) {
			*p++ = *h++;
		}
		for (uint16_t i = 0; i < N_STEPS && p < end; i++) {
			if ((markbits[i / 8u] >> (i % 8u)) & 1u) {
				*p++ = ' ';
				put_u(&p, end, i + 1u);
			}
		}
		*p = '\0';
		return true;
	}
	uint16_t first = (uint16_t)((k - 1u) * 5u);
	if (first >= n_keys) {
		// Then each step's transmit levels, then the first key's mic level trace, 12 readings a line
		uint16_t key_lines = (uint16_t)((n_keys + 4u) / 5u);
		uint16_t lv = (uint16_t)(k - 1u - key_lines);
		if (lv < N_STEPS && lv < 8u) {	// each step's transmit levels
		uint8_t i = (uint8_t)lv;
		const char *h = "levels step ";
		while (*h) {
			*p++ = *h++;
		}
		put_u(&p, end, i + 1u);
		*p++ = ':';
		*p++ = ' ';
		put_u(&p, end, step_mic_min[i]);
		*p++ = '-';
		put_u(&p, end, step_mic_max[i]);
		*p++ = ' ';
		*p++ = 't';
		put_u(&p, end, step_txd_min[i]);
		*p++ = '-';
		put_u(&p, end, step_txd_max[i]);
		*p = '\0';
		return true;
	}
		uint16_t nlv = N_STEPS < 8u ? N_STEPS : 8u;
		uint16_t t0 = (uint16_t)((lv - nlv) * 12u);
		if (t0 >= trace_n) {
			return false;
		}
		const char *h = "trace:";
		while (*h) {
			*p++ = *h++;
		}
		for (uint16_t i = t0; i < trace_n && i < t0 + 12u; i++) {
			*p++ = ' ';
			put_u(&p, end, trace[i]);
		}
		*p = '\0';
		return true;
	}
	const char *h = "bench keys:";
	while (*h) {
		*p++ = *h++;
	}
	for (uint16_t i = first; i < n_keys && i < first + 5u; i++) {
		*p++ = ' ';
		put_u(&p, end, keylog[i].step + 1u);
		*p++ = '@';
		put_u(&p, end, keylog[i].sec);
	}
	*p = '\0';
	return true;
}

void d878uv_bench_init(void)
{
	xTaskCreate(bench_task, "bench", 320, NULL, tskIDLE_PRIORITY + 2, NULL);
}

#endif
