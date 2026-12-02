// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The RadioFoundry Authors
// AT-D878UVII Plus DMR baseband: the SCT3258 on the family's host port (boards/anytone_family/hpi_gpio.c), the shared
// driver (drivers/modem/sct, docs/spec/modem-sct.md). Receive only: no transmit fields, and the board refuses to
// transmit. The chip's boot block comes from the modem boot slot (memory.ld __codec_slot), merged from the user's own
// stock file at install; without it the radio runs FM only. The boot takes seconds and runs in modem_task, so the
// screen comes up first
#include <string.h>
#include "d878uv.h"
#include "config.h"
#if CONFIG_DMR	// the whole file
#include "../anytone_family/hpi_gpio.h"
#include "pins.h"
#include "mcu_io.h"
#include "modem/sct/sct_host.h"
#include "modem/sct/sct_dmr.h"
#include "modem/sct/sct_pkt.h"
#include "hal_time.h"
#include "FreeRTOS.h"
#include "semphr.h"
#include "task.h"

#define MODEM_TASK_STACK	352	// words: the deepest chain (a scan start's replay down to the host port) is 1056 bytes, with make
				// stack-check's overhead and margin 1392
#define MODEM_TASK_PRIORITY	(configMAX_PRIORITIES - 2)
#define MODEM_POLL_MS		2
#define BOOT_TIMEOUT_MS		5000	// the chip answered about 5 s after the block on this radio (pin probe, session 11)
#define BOOT_POLL_MS		10
// CRC-32 (zlib) of the 2048-byte boot block every stock image holds (SHA-256 743515b9...): the slot holds it, not an
// erased page or something else
#define BOOT_BLOCK_CRC32	0x024F600Au

#ifndef D878UV_NO_MODEM
#define D878UV_NO_MODEM		0
#endif

extern const uint8_t __codec_slot[];

// The voice set-up: the codec is a TLV320AIC3204, the vocoder AMBE+2. The levels are the family's factory defaults:
// this radio's calibration bytes for them aren't identified yet (docs/testing/d878uv-bringup.md)
#define VOICE_CODEC		1
#define VOICE_VOCODER		4
#define MIC_GAIN		0x20
static const sct_codec_write_t codec_writes[] = {
	{ 1, 0x12, 0x08 },
	{ 1, 0x13, 0x04 },
	{ 1, 0x3C, 0x14 },
	{ 1, 0x10, 0x14 },
	{ 1, 0x34, 0x80 },
	{ 0, 0x56, 0x80 | MIC_GAIN },
	{ 0, 0x58, MIC_GAIN },
	// The right channel's input: IN2R alone, the AT1846S's audio (the received 4FSK). The baseband's own set-up mixes
	// the internal microphone in too, and the speaker fed back into it (session 45). Transmit will need the
	// microphone routed back in: not written yet
	{ 1, 0x37, 0x10 },
	// ... and the negative input the common mode only: the microphone fed back through it in FM (session 47)
	{ 1, 0x39, 0x40 },
};
// The digital mode speaker and microphone gains (Q16.11, 2048 = 0 dB): factory defaults
static const uint8_t spk_gain[2] = { 0x05, 0x46 };
static const uint8_t mic_gain[2] = { 0x07, 0xD0 };

static const sct_field_t voice_fields[] = {
	{ SCT_F_DIGI_SPK_GAIN, sizeof(spk_gain), spk_gain },
	{ SCT_F_DIGI_MIC_GAIN, sizeof(mic_gain), mic_gain },
};

static const sct_voice_t voice = {
	.codec = VOICE_CODEC,
	.vocoder = VOICE_VOCODER,
	.fields = voice_fields,
	.field_count = sizeof(voice_fields) / sizeof(voice_fields[0]),
	.codec_writes = codec_writes,
	.codec_count = sizeof(codec_writes) / sizeof(codec_writes[0]),
};

// The DMR start's own fields: DMR_OFFSET (factory default), the squelch's fixed levels and the demodulator's auto
// calibration, as the family's other board sends them
static const uint8_t dmr_offset[8] = { 0x00, 0x82, 0x02, 0xD0, 0x02, 0xD0, 0x02, 0xD0 };
static const uint8_t sq_level[12] = { 0x00, 0x02, 0x00, 0x3C, 0x17, 0x70, 0x15, 0x7C, 0x17, 0x70, 0x15, 0x7C };
static const uint8_t demod_gain[2] = { 0x00, 0x00 };

static const sct_field_t start_fields[] = {
	{ SCT_F_DMR_OFFSET, sizeof(dmr_offset), dmr_offset },
	{ SCT_F_SQ_LEVEL, sizeof(sq_level), sq_level },
	{ SCT_F_DEMOD_GAIN, sizeof(demod_gain), demod_gain },
};

static const sct_host_t host = {
	.write = hpi_gpio_write,
	.read = hpi_gpio_read,
	.reset = hpi_gpio_reset,
	.delay_ms = hal_delay_ms,
	.now_ms = hal_millis,
	.boot = SCT_BOOT_BLOCK,
	.boot_block = __codec_slot,
	.voice = &voice,
};

static volatile bool analog_lost = true;	// set at each boot: the analog set-up must go again
static volatile bool boot_done;		// the boot has ended, either way (modem_task)
static volatile bool booted;		// false again while a restart boots the chip (modem_task)
static sct_boot_result_t boot_result = SCT_BOOT_SILENT;
static SemaphoreHandle_t lock;
static sct_rx_t rx;

static uint32_t crc32(const uint8_t *p, uint32_t len)
{
	uint32_t crc = 0xFFFFFFFFu;

	while (len-- != 0) {
		crc ^= *p++;
		for (int b = 0; b < 8; b++) {
			crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
		}
	}
	return ~crc;
}

static bool block_present(void)
{
	return crc32(__codec_slot, SCT_BOOT_BLOCK_BYTES) == BOOT_BLOCK_CRC32;
}

static bool port_send(const uint8_t *buf, uint16_t len, void *ctx)
{
	(void)ctx;
	if (!booted) {
		return false;	// the chip restarts (modem_task): its bus belongs to the boot
	}
	return sct_host_send(&host, buf, len);
}

static bool port_ready(void *ctx)
{
	(void)ctx;
	while (!boot_done) {
		vTaskDelay(pdMS_TO_TICKS(BOOT_POLL_MS));
	}
	return booted;
}

static void port_lock(void *ctx)
{
	(void)ctx;
	if (lock != NULL && xTaskGetSchedulerState() == taskSCHEDULER_RUNNING) {
		xSemaphoreTakeRecursive(lock, portMAX_DELAY);
	}
}

static void port_unlock(void *ctx)
{
	(void)ctx;
	if (lock != NULL && xTaskGetSchedulerState() == taskSCHEDULER_RUNNING) {
		xSemaphoreGiveRecursive(lock);
	}
}

// DMR_CALL_OPTION and REPORT_FIELD as the family's other board: the chip's own squelch off, so the board's carrier
// reading (d878uv_modem_carrier) starts the sync search; four good CACH, two LC header repeats; every idle frame, CSBK,
// LC header and terminator reported. CARRIER_READY says ready with the phase reversed (D878UV_CR_READY, measured)
static const sct_dmr_port_t port = {
	.send = port_send,
	.call_option = { 0x01, 0x40, 0x42, 0x4F, 0x08 },
	.report_field = 0xFF,
	.rx_ready = D878UV_CR_READY,
	.rx_settle_ms = 14,
	.start_fields = start_fields,
	.start_count = sizeof(start_fields) / sizeof(start_fields[0]),
	.ready = port_ready,
	.lock = port_lock,
	.unlock = port_unlock,
};

static void on_packet(const uint8_t *pkt, uint16_t len, void *ctx)
{
	(void)ctx;
	sct_dmr_packet(pkt, len, hal_millis());
}

static void modem_task(void *arg)
{
	(void)arg;
	boot_result = sct_host_boot(&host, &rx, BOOT_TIMEOUT_MS);
	booted = boot_result == SCT_BOOT_OK;
	boot_done = true;
	analog_lost = true;
	// After boot_done: the engine can hold the port's lock while it waits for the boot (port_ready), and the re-send
	// takes that lock (a deadlock at start-up, measured: the radio stopped on its start screen)
	d878uv_volume_resend();
	if (!booted) {
		sct_dmr_restarted(false, hal_millis());	// a fault of its own: restarted like a chip that went silent
	}
	for (;;) {
		// A chip that stopped answering, or whose boot failed, is reset and booted again (docs/spec/modem-sct.md 11)
		if (sct_dmr_restart_due(hal_millis())) {
			port_lock(NULL);
			booted = false;
			port_unlock(NULL);
			// The boot block's load is a tight bus loop for seconds: at this task's priority it would starve the
			// radio task, the screen and the debug link
			vTaskPrioritySet(NULL, tskIDLE_PRIORITY + 1);
			boot_result = sct_host_boot(&host, &rx, BOOT_TIMEOUT_MS);
			vTaskPrioritySet(NULL, MODEM_TASK_PRIORITY);
			booted = boot_result == SCT_BOOT_OK;
			analog_lost = true;
			d878uv_volume_resend();
			sct_dmr_restarted(booted, hal_millis());
		}
		if (booted) {
			port_lock(NULL);
			sct_host_poll(&host, &rx, on_packet, NULL);
			port_unlock(NULL);
			sct_dmr_poll(hal_millis());
		}
		vTaskDelay(pdMS_TO_TICKS(MODEM_POLL_MS));
	}
}

bool d878uv_modem_init(void)
{
	sct_dmr_init(&port);
#if D878UV_NO_MODEM
	// Bench build: the modem never powered, so the codec it sets up has no clock either (finding the speaker's tone)
	mcu_pin_out(PIN_SCT_ENABLE, false, false);
	boot_result = SCT_BOOT_NO_BLOCK;
	boot_done = true;
	return false;
#endif
	if (!block_present()) {
		boot_result = SCT_BOOT_NO_BLOCK;
		boot_done = true;
		return false;	// FM only: no boot block in the slot
	}
	lock = xSemaphoreCreateRecursiveMutex();
	xTaskCreate(modem_task, "modem", MODEM_TASK_STACK, NULL, MODEM_TASK_PRIORITY, NULL);
	return true;
}

// The board's carrier reading for the chip's sync search (the radio's receiver, Task 7 of the bring-up)
void d878uv_modem_carrier(bool carrier)
{
	if (booted) {
		sct_dmr_carrier(carrier ? D878UV_CR_READY : 0);
	}
}

// A codec register write through the chip (bench work, the debug link's chip 6): false while it isn't running
bool d878uv_modem_codec_write(uint8_t page, uint8_t reg, uint8_t value)
{
	uint8_t p[SCT_CODEC_PKT_BYTES];
	const sct_codec_write_t w = { page, reg, value };

	if (!booted) {
		return false;
	}
	sct_pkt_codec(p, &w);
	port_lock(NULL);
	bool ok = port_send(p, sizeof(p), NULL);
	port_unlock(NULL);
	return ok;
}

#define FIELD_WAIT_MS	200	// the manual's 40 ms for most fields, with room for a busy modem task

// A baseband field for the debug link (chip 5, as on the family's other board): a write sends n bytes as the field, a
// query (n == 0) its ID alone. Returns the answer's bytes copied to out (at most cap), 0 for a plain ACK, -1: not
// booted, a wrong length, the engine's slot busy, refused or no answer in FIELD_WAIT_MS
int d878uv_modem_field_bytes(uint8_t type, uint8_t id, const uint8_t *data, uint8_t n, uint8_t *out, uint8_t cap)
{
	uint8_t got = 0;
	int res = -1;
	bool query = n == 0;
	int flen = sct_field_len(id);

	if (!booted || (!query && flen >= 0 && flen != n)) {
		return -1;
	}
	// VOCODER_SEL takes up to 3 s to answer (modem-sct.md 2)
	int wait = type == 0x00u && id == 0x10u ? 3500 : FIELD_WAIT_MS;
	if (sct_dmr_field_begin(type, id, data, n, query)) {
		int t;
		for (t = 0; t < wait; t += 2) {
			int r = sct_dmr_field_poll(out, cap, &got);
			if (r != 0) {
				res = r < 0 ? -1 : got;
				break;
			}
			vTaskDelay(pdMS_TO_TICKS(2));
		}
		if (t >= wait) {
			sct_dmr_field_cancel();
		}
	}
	return res;
}

// FM through the baseband (the Packet Interface document's analog receive, its 2.5.3): the analog vocoder (16), analog
// process mode (128), work mode receive, carrier ready 1 (its "reversed phase" value doesn't apply in analog). Back to
// DMR: AMBE+2 (4) and layer 2 (2); the DMR engine's start sets the rest. The AnyTone's FM audio goes this way: the
// AT1846S's audio into the codec's IN2R, the baseband's analog processing (de-emphasis, its filters), the codec's HPL,
// PE0 (owner, 2026-12-02: voice; with the baseband idle, nothing). False: not booted or a field not answered
#define SCT_F_VOCODER_SEL	0x10u
#define SCT_F_PROCESS_MODE_ID	0x1Au
#define SCT_F_WORK_MODE_ID	0x18u
#define SCT_F_CARRIER_READY_ID	0x19u
bool d878uv_modem_analog(bool on)
{
	static const uint8_t voc_fm[1] = { 16 }, voc_dmr[1] = { 4 };
	static const uint8_t proc_fm[1] = { 128 }, proc_dmr[1] = { 2 };
	static const uint8_t work_rx[3] = { 0x01, 0x00, 0x00 }, cr_on[1] = { 1 };

	if (!booted) {
		return false;
	}
	if (!on) {
		return d878uv_modem_field_bytes(0, SCT_F_VOCODER_SEL, voc_dmr, 1, NULL, 0) == 0 &&
		       d878uv_modem_field_bytes(0, SCT_F_PROCESS_MODE_ID, proc_dmr, 1, NULL, 0) == 0;
	}
	return d878uv_modem_field_bytes(0, SCT_F_VOCODER_SEL, voc_fm, 1, NULL, 0) == 0 &&
	       d878uv_modem_field_bytes(0, SCT_F_PROCESS_MODE_ID, proc_fm, 1, NULL, 0) == 0 &&
	       d878uv_modem_field_bytes(0, SCT_F_WORK_MODE_ID, work_rx, 3, NULL, 0) == 0 &&
	       d878uv_modem_field_bytes(0, SCT_F_CARRIER_READY_ID, cr_on, 1, NULL, 0) == 0;
}

bool d878uv_modem_analog_lost(void)
{
	bool lost = analog_lost;
	analog_lost = false;
	return lost;
}

// board.chip_reg's baseband fields: a field of up to 4 bytes, MSB first (as the family's other board)
bool d878uv_modem_field(uint8_t type, uint8_t id, uint32_t *val, bool write)
{
	int len = sct_field_len(id);
	uint8_t d[4];

	if (write) {
		if (len < 0 || len > 4 || (len < 4 && (*val >> (8 * len)) != 0)) {
			return false;
		}
		for (int i = 0; i < len; i++) {
			d[i] = (uint8_t)(*val >> (8 * (len - 1 - i)));
		}
		return d878uv_modem_field_bytes(type, id, d, (uint8_t)len, NULL, 0) == 0;
	}
	int r = d878uv_modem_field_bytes(type, id, NULL, 0, d, sizeof(d));
	if (r < 0) {
		return false;
	}
	*val = 0;
	for (int i = 0; i < r; i++) {
		*val = (*val << 8) | d[i];
	}
	return true;
}

const char *d878uv_modem_codec(void)
{
	return block_present() ? "d878uv-boot" : NULL;
}

bool d878uv_modem_booting(void)
{
	return !boot_done;
}

uint8_t d878uv_modem_boot_result(void)
{
	return (uint8_t)boot_result;
}

#endif	// CONFIG_DMR
