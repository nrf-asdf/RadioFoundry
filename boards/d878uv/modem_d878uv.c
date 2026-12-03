// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The RadioFoundry Authors
// AT-D878UVII Plus DMR baseband: the SCT3258 on the family's host port (boards/anytone_family/hpi_gpio.c), the shared
// driver (drivers/modem/sct, docs/spec/modem-sct.md). Receive only: no transmit fields, and the board refuses to
// transmit. The chip's boot block comes from the modem boot slot (memory.ld __codec_slot), merged from the user's own
// stock file at install; without it the radio receives but plays nothing, as all its audio goes through the baseband. The boot takes seconds and runs in modem_task, so the
// screen comes up first
#include <string.h>
#include "d878uv.h"
#ifndef D878UV_MIC_HUNT
#define D878UV_MIC_HUNT	0
#endif
#ifndef D878UV_CODEC_STOCK
#define D878UV_CODEC_STOCK	0	// bench: none of the board's codec writes, the baseband's own set-up stands
#endif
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

#define MODEM_TASK_STACK	384	// words: the deepest chain make stack-check finds is about 1064 bytes (a scan start's
				// replay down to the host port); with its overhead and margin 1400, and room to grow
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
	// The right channel's input: IN2R alone, the AT1846S's audio (the received 4FSK; the baseband's own set-up mixes
	// more in, and the speaker fed back into it, session 45). The microphone is the left channel's: IN1L (0x34) under
	// the AGC (0x56, 0x58), on while transmitting by the AT1846S's GPIO3 (rf_gpio.h; 2026-12-03)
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
#if D878UV_CODEC_STOCK
	// Bench (2026-12-03): the codec as the baseband's own set-up leaves it, where the mic was live (session 45)
	.codec_writes = NULL,
	.codec_count = 0,
#else
	.codec_writes = codec_writes,
	.codec_count = sizeof(codec_writes) / sizeof(codec_writes[0]),
#endif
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

// The baseband's analog mode (FM through the baseband: the Packet Interface document's analog voice call, its 2.5.3):
// the radio asks for it (d878uv_modem_analog), the modem task sets it one field at a time without waiting (analog_step),
// so the radio task never waits on the chip. The field slot is shared with the debug link's field access (field_lock)
#define FIELD_WAIT_MS	200	// the manual's 40 ms for most fields, with room for a busy modem task
#define FIELD_TAKE_MS	4000	// the debug link's wait for the field slot: longer than the analog set-up's longest step
static volatile int8_t analog_want = -1;	// -1 nothing asked yet; 0 DMR; 1 FM
static int8_t analog_have = -1;			// -1 unknown (each boot)
static SemaphoreHandle_t field_lock;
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
// Transmit: the modulator's gain and the modulation output's timing, the family's other board's measured values to start
// from (UHF 0x0C60, VHF 0x2475; MODOUT_CONFIG byte 0 the LOR/LOL delay), sent before each transmission
static const uint16_t mod_gain_default[2] = { 0x2475u, 0x0C60u };	// VHF, UHF
static uint8_t mod_gain[2];
static volatile uint16_t mod_gain_override;	// the bench's search (chip 10 reg 0), 0 = the default

void d878uv_mod_gain_set(uint16_t g)
{
	mod_gain_override = g;
}

uint16_t d878uv_mod_gain_get(void)
{
	return mod_gain_override != 0 ? mod_gain_override : mod_gain_default[d878uv_tx_uhf() ? 1 : 0];
}
static const uint8_t modout_config[5] = { 0xEB, 0x10, 0x00, 0x00, 0x00 };
static const sct_field_t tx_fields[] = {
	{ SCT_F_MOD_GAIN, sizeof(mod_gain), mod_gain },
	{ SCT_F_MODOUT_CONFIG, sizeof(modout_config), modout_config },
};

// The microphone for transmit (transmit plan Task 6/7): during a transmission the right channel's inputs (page 1:
// 0x37 positive, 0x39 negative) and the microphone bias (0x33), IN2R and the common mode again after (codec_rx). The
// microphone's inputs aren't known: a bench build (D878UV_MIC_HUNT) steps through candidates, one per transmission,
// for the owner's ear on the parrot's echo. Hunt 1: only IN1R gave anything (faint noises), so hunt 2 pairs it with
// each negative input, with and without the bias (2026-12-02)
// Hunts 2-3 (the right channel, 0x37/0x39/0x3C): every call carried sound, 25-35 dB under speech (the hotspot's
// decode). The shared set-up puts the AGC and IN1L on the left channel (page 0 0x56/0x58, page 1 0x34): hunt 4 the
// left channel, the right left as receive has it. Page 1: 0x33 bias, 0x34 left positive, 0x36 left negative (common
// mode), 0x3B left MICPGA gain (0.5 dB steps; bit 7 mutes)
#if D878UV_MIC_HUNT
// Hunt 5 (2026-12-03, a 1 kHz tone from a phone beside the radio, the hotspot's decode level per key): the MCU's
// ADC inputs don't carry the mic, so it's the codec's. Hunts 5-6 (the left channel, USB in and out): settings took
// effect (hiss or silence, the same per setting both times) but no tone. Hunt 7, by ear with USB out: the right
// channel, where the baseband's own set-up had the mic (session 45), its receive routing (IN2R, the 4FSK) replaced
static const uint8_t mic_hunt[][6] = {	// 0x33, 0x34, 0x36 (left), 0x37, 0x39 (right), 0x3C (right gain)
	{ 0x50, 0x80, 0x40, 0x40, 0x40, 0x28 },	// right: IN1R, 20 dB
	{ 0x50, 0x80, 0x40, 0x04, 0x40, 0x28 },	// right: IN3R, 20 dB
	{ 0x50, 0x80, 0x40, 0x01, 0x40, 0x28 },	// right: IN2L, 20 dB
	{ 0x50, 0x80, 0x40, 0x10, 0x10, 0x28 },	// right: IN2R, IN1L on the negative side (session 47's feedback)
	{ 0x50, 0x80, 0x40, 0x10, 0x04, 0x28 },	// right: IN2R, IN3R on the negative side
	{ 0x50, 0x80, 0x40, 0x45, 0x10, 0x28 },	// right: IN1R+IN3R+IN2L, IN1L negative
	{ 0x50, 0x55, 0x40, 0x45, 0x40, 0x28 },	// both: every input, common mode negative
};
static uint8_t mic_hunt_i;
#endif
#if D878UV_BENCH_STEPS
// The bench runner sets the routing per step (d878uv_bench_mic): bias, left +/-, right +/-, left and right gains
// The left AGC off first (page 0 0x56): with it on, the AGC sets the left gain, not 0x3B (Sicomm's Analog Interface
// Setup 4.1.2); then both ADCs powered and unmuted
static sct_codec_write_t mic_tx[12] = { { 0, 0x56, 0x00 }, { 1, 0x33, 0 }, { 1, 0x34, 0x80 }, { 1, 0x36, 0x40 },
					{ 1, 0x37, 0x10 }, { 1, 0x39, 0x40 }, { 1, 0x3B, 0 }, { 1, 0x3C, 0x14 },
					{ 0, 0x51, 0xC0 }, { 0, 0x52, 0x00 }, { 0, 0x58, MIC_GAIN }, { 1, 0x3A, 0x00 } };
static const sct_codec_write_t mic_rx[9] = { { 1, 0x34, 0x80 }, { 1, 0x36, 0x40 }, { 1, 0x37, 0x10 }, { 1, 0x39, 0x40 },
					     { 1, 0x3B, 0x00 }, { 1, 0x3C, 0x14 }, { 0, 0x58, MIC_GAIN },
					     { 0, 0x56, 0x80 | MIC_GAIN }, { 1, 0x3A, 0x00 } };
void d878uv_bench_floating(uint8_t r3a)
{
	mic_tx[11].value = r3a;
}
void d878uv_bench_agc(uint8_t r56, uint8_t r58)
{
	mic_tx[0].value = r56;
	mic_tx[10].value = r58;
}
void d878uv_bench_mic(const uint8_t v[7])
{
	for (int k = 0; k < 7; k++) {
		mic_tx[k + 1].value = v[k];
	}
}
#elif D878UV_MIC_HUNT
static sct_codec_write_t mic_tx[6] = { { 1, 0x33, 0 }, { 1, 0x34, 0 }, { 1, 0x36, 0 }, { 1, 0x37, 0 }, { 1, 0x39, 0 },
				       { 1, 0x3C, 0 } };
// Back to the shared set-up's receive routing
static const sct_codec_write_t mic_rx[5] = { { 1, 0x34, 0x80 }, { 1, 0x36, 0x40 }, { 1, 0x37, 0x10 }, { 1, 0x39, 0x40 },
					     { 1, 0x3C, 0x14 } };
#endif
// Normal builds write nothing around a transmission: the shared set-up's left input (IN1L) and AGC are the
// microphone's, enabled by the AT1846S's GPIO3 on transmit (rf_gpio.h). The bench builds above vary them

static uint8_t port_tx_fields(const sct_field_t **fields, void *ctx)
{
	(void)ctx;
#if D878UV_MIC_HUNT
	const uint8_t *h = mic_hunt[mic_hunt_i % (sizeof(mic_hunt) / sizeof(mic_hunt[0]))];
	for (int k = 0; k < 6; k++) {
		mic_tx[k].value = h[k];
	}
	mic_hunt_i++;
#endif
	uint16_t g = d878uv_mod_gain_get();
	mod_gain[0] = (uint8_t)(g >> 8);
	mod_gain[1] = (uint8_t)g;
	*fields = tx_fields;
	return sizeof(tx_fields) / sizeof(tx_fields[0]);
}

static const sct_dmr_port_t port = {
	.send = port_send,
	.call_option = { 0x01, 0x40, 0x42, 0x4F, 0x08 },
	.report_field = 0xFF,
	.rx_ready = D878UV_CR_READY,
	.rx_settle_ms = 14,
	.burst_edges = d878uv_burst_edges,
	.tx_fields = port_tx_fields,
#if (D878UV_BENCH_STEPS || D878UV_MIC_HUNT) && !D878UV_CODEC_STOCK
	.codec_tx = mic_tx,
	.codec_tx_count = sizeof(mic_tx) / sizeof(mic_tx[0]),
	.codec_rx = mic_rx,
	.codec_rx_count = sizeof(mic_rx) / sizeof(mic_rx[0]),
#endif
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

// The set-up's fields: FM the analog vocoder (16), analog process mode (128), work mode receive, carrier ready 1 (its
// "reversed phase" value doesn't apply in analog); DMR AMBE+2 (4) and layer 2 (2), the DMR engine's start sets the rest.
// The AnyTone's FM audio goes this way: the AT1846S's audio into the codec's IN2R, the baseband's analog processing
// (de-emphasis, its filters), the codec's HPL, PE0 (owner, 2026-12-02: voice; with the baseband idle, nothing)
typedef struct {
	uint8_t id, n;
	uint8_t d[12];
	uint16_t wait_ms;
	uint8_t type;		// the packet TYPE (0 control)
} analog_field_t;

static const analog_field_t analog_fm[] = {
	{ 0x10, 1, { 16 }, 3500, SCT_TYPE_CONTROL },		// VOCODER_SEL: up to 3 s to answer (modem-sct.md 2)
	{ 0x1A, 1, { 128 }, FIELD_WAIT_MS, SCT_TYPE_CONTROL },	// PROCESS_MODE
	{ 0x18, 3, { 0x01, 0x00, 0x00 }, FIELD_WAIT_MS, SCT_TYPE_CONTROL },	// WORK_MODE receive
	{ 0x19, 1, { 1 }, FIELD_WAIT_MS, SCT_TYPE_CONTROL },	// CARRIER_READY
};
static const analog_field_t analog_dmr[] = {
	{ 0x10, 1, { 4 }, 3500, SCT_TYPE_CONTROL },
	{ 0x1A, 1, { 2 }, FIELD_WAIT_MS, SCT_TYPE_CONTROL },
};
// FM transmit (the transmit plan's Task 7), the Packet Interface document's analog voice call, transmitter side (its
// 2.5.3.2 and 2.5.3.4): from analog receive, WORK_MODE transmit, then DMR_CALL_START; the end CALL_STOP, then back to
// receive as analog_fm leaves it. WORK_MODE's last byte is its debug mode: 9 sends a 1031 Hz test tone instead of the
// microphone (a bench switch, d878uv_modem_fm_tx_tone)
static analog_field_t analog_fm_tx[11];
static uint8_t analog_fm_tx_n;
static uint8_t fm_tx_debug;	// WORK_MODE's debug byte (bench)
static uint8_t fm_tx_extra;	// bench: 1 CALL_START for DMR_CALL_START, 2 ANALOG_CONFIG, 4 DC_OFFSET, 8 MOD_GAIN first
static const analog_field_t f_analog_config = { 0x3C, 11, { 0x02, 0x08, 0x00, 0x10, 0x00, 0x10, 0x00, 0x10, 0x00, 0x08,
							  0x00 }, FIELD_WAIT_MS, SCT_TYPE_CONTROL };	// the defaults
static const analog_field_t f_dc_offset = { 0x39, 12, { 0, 0, 0, 0, 0, 0, 0, 0, 0x08, 0x00, 0x08, 0x00 }, FIELD_WAIT_MS,
					   SCT_TYPE_CONTROL };	// no offsets, both DAC gains 0 dB (the defaults)
static const analog_field_t f_mod_gain = { 0x2C, 2, { 0x0C, 0x60 }, FIELD_WAIT_MS, SCT_TYPE_CONTROL };	// as UHF DMR
static const analog_field_t f_work_tx = { 0x18, 3, { 0x02, 0x00, 0x00 }, FIELD_WAIT_MS, SCT_TYPE_CONTROL };
// Analog receive holds CARRIER_READY at 1 (its audio needs it, session 47); a transmission drops it first, as the DMR
// engine does: with it up the chip took the transmit fields and sent nothing (2026-12-03)
static const analog_field_t f_carrier_off = { 0x19, 1, { 0 }, FIELD_WAIT_MS, SCT_TYPE_CONTROL };
// Bench (fm_tx_extra 16): the analog vocoder and process mode again just before the transmission: VOCODER_SEL reads 4
// in analog receive even right after a write of 16 (2026-12-03); it answers in about 0.1 s
static const analog_field_t f_voc_analog = { 0x10, 1, { 16 }, 3500, SCT_TYPE_CONTROL };
static const analog_field_t f_proc_analog = { 0x1A, 1, { 128 }, FIELD_WAIT_MS, SCT_TYPE_CONTROL };
// Bench (fm_tx_extra 32/64/128): the rest of the Packet Interface's analog transmit (its 2.5.3.2): ANALOG_SUBAUDIO
// (no CTCSS/DCS, the standard set: its defaults) before the call start; WORK_MODE full duplex; PROCESS_MODE 131
static const analog_field_t f_subaudio = { 0x26, 2, { 0x40, 0x00 }, FIELD_WAIT_MS, SCT_TYPE_CONTROL };
static const analog_field_t f_proc_auto = { 0x1A, 1, { 131 }, FIELD_WAIT_MS, SCT_TYPE_CONTROL };
static const analog_field_t f_dmr_call_start = { 0x78, 0, { 0 }, FIELD_WAIT_MS, SCT_TYPE_DMR };
static const analog_field_t f_call_start = { 0x20, 1, { 0x00 }, FIELD_WAIT_MS, SCT_TYPE_CONTROL };

static void fm_tx_list(void)
{
	uint8_t n = 0;
	if (fm_tx_extra & 16u) {
		analog_fm_tx[n++] = f_voc_analog;
	}
	if (fm_tx_extra & 128u) {
		analog_fm_tx[n++] = f_proc_auto;
	} else if (fm_tx_extra & 16u) {
		analog_fm_tx[n++] = f_proc_analog;
	}
	analog_fm_tx[n++] = f_carrier_off;
	if (fm_tx_extra & 2u) {
		analog_fm_tx[n++] = f_analog_config;
	}
	if (fm_tx_extra & 4u) {
		analog_fm_tx[n++] = f_dc_offset;
	}
	if (fm_tx_extra & 8u) {
		analog_fm_tx[n++] = f_mod_gain;
	}
	analog_fm_tx[n] = f_work_tx;
	analog_fm_tx[n].d[0] = (fm_tx_extra & 64u) ? 0x03u : 0x02u;	// full duplex or transmit
	analog_fm_tx[n++].d[2] = fm_tx_debug;
	if (fm_tx_extra & 32u) {
		analog_fm_tx[n++] = f_subaudio;
	}
	analog_fm_tx[n++] = (fm_tx_extra & 1u) ? f_call_start : f_dmr_call_start;
	analog_fm_tx_n = n;
}
static const analog_field_t analog_fm_rx[] = {
	{ 0x21, 0, { 0 }, FIELD_WAIT_MS, SCT_TYPE_CONTROL },			// CALL_STOP
	{ 0x18, 3, { 0x01, 0x00, 0x00 }, FIELD_WAIT_MS, SCT_TYPE_CONTROL },	// WORK_MODE receive
	{ 0x19, 1, { 1 }, FIELD_WAIT_MS, SCT_TYPE_CONTROL },			// CARRIER_READY
};
static volatile bool fm_tx_want;
// The analog set-up's record for the debug link (diag): per list switch, how far it got and how the last field ended
static struct {
	uint8_t list_id;	// the list last run: 0 DMR, 1 FM receive, 2 FM transmit, 3 back from FM transmit
	uint8_t done;		// fields answered in it
	int8_t last;		// the last field's end: 1 answered, 0 timed out, -1 refused
	uint8_t last_id;	// its ID
	uint16_t runs;
} arec;

#define ANALOG_RETRY_MS	500u
static struct {
	const analog_field_t *list;
	uint8_t count, i;
	int8_t target;
	bool busy;		// a field is out and field_lock held
	uint32_t at, next_ms;
} as;

static bool analog_begin(uint32_t now)
{
	const analog_field_t *f = &as.list[as.i];
	if (!sct_dmr_field_begin(f->type, f->id, f->d, f->n, false)) {
		return false;	// the engine has a packet of its own out: next pass
	}
	as.at = now;
	as.busy = true;
	return true;
}

static void analog_release(uint32_t now, bool done)
{
	as.busy = false;
	xSemaphoreGive(field_lock);
	if (done) {
		analog_have = as.target;
	} else {
		as.next_ms = now + ANALOG_RETRY_MS;
	}
}

static void analog_step(uint32_t now)
{
	if (!as.busy) {
		// 0 DMR, 1 FM receive, 2 FM transmit (only from FM receive)
		int8_t want = analog_want == 1 && fm_tx_want ? 2 : analog_want;
		if (want == 2 && analog_have != 1 && analog_have != 2) {
			want = 1;	// into analog receive first
		}
		if (want < 0 || want == analog_have || (int32_t)(now - as.next_ms) < 0 ||
		    xSemaphoreTake(field_lock, 0) != pdTRUE) {
			return;
		}
		as.target = want;
		arec.runs++;
		arec.done = 0;
		arec.list_id = (uint8_t)(want == 1 && analog_have == 2 ? 3 : want);
		if (want == 2) {
			fm_tx_list();
			as.list = analog_fm_tx;
			as.count = analog_fm_tx_n;
		} else if (want == 1 && analog_have == 2) {
			as.list = analog_fm_rx;
			as.count = (uint8_t)(sizeof(analog_fm_rx) / sizeof(analog_fm_rx[0]));
		} else if (want == 1) {
			as.list = analog_fm;
			as.count = (uint8_t)(sizeof(analog_fm) / sizeof(analog_fm[0]));
		} else {
			as.list = analog_dmr;
			as.count = (uint8_t)(sizeof(analog_dmr) / sizeof(analog_dmr[0]));
		}
		as.i = 0;
		if (!analog_begin(now)) {
			analog_release(now, false);
		}
		return;
	}
	uint8_t got;
	int r = sct_dmr_field_poll(NULL, 0, &got);
	if (r == 0) {
		if (now - as.at >= as.list[as.i].wait_ms) {
			arec.last = 0;
			arec.last_id = as.list[as.i].id;
			sct_dmr_field_cancel();
			analog_release(now, false);
		}
		return;
	}
	arec.last = r < 0 ? -1 : 1;
	arec.last_id = as.list[as.i].id;
	if (r < 0) {
		analog_release(now, false);
		return;
	}
	arec.done++;
	if (++as.i >= as.count) {
		analog_release(now, true);
	} else if (!analog_begin(now)) {
		sct_dmr_field_cancel();
		analog_release(now, false);
	}
}

// The radio's mode: FM (on) puts the baseband in analog receive, DMR takes it back out. Doesn't wait
void d878uv_modem_analog(bool on)
{
	analog_want = on ? 1 : 0;
}

// FM transmit through the baseband (on) and back to analog receive; the modem task sets it, doesn't wait
void d878uv_modem_fm_tx(bool on)
{
	fm_tx_want = on;
}

// Bench: WORK_MODE's debug byte on the next FM transmissions (Packet Interface Table 1-22): 0 the microphone, 1 a
// fixed 1000 Hz sine on the mod port, 9 a 1031 Hz test tone in place of the microphone
void d878uv_modem_fm_tx_tone(uint8_t debug)
{
	fm_tx_debug = debug;
}

// Bench: fields sent before the next FM transmissions (fm_tx_extra)
void d878uv_modem_fm_tx_extra(uint8_t mask)
{
	fm_tx_extra = mask;
}

bool d878uv_modem_fm_tx_on(void)
{
	return analog_have == 2;
}

void d878uv_modem_analog_rec(uint8_t *have, uint8_t *list, uint8_t *done, int8_t *last, uint8_t *last_id, uint16_t *runs)
{
	*have = (uint8_t)analog_have;
	*list = arec.list_id;
	*done = arec.done;
	*last = arec.last;
	*last_id = arec.last_id;
	*runs = arec.runs;
}

static void modem_task(void *arg)
{
	(void)arg;
	boot_result = sct_host_boot(&host, &rx, BOOT_TIMEOUT_MS);
	booted = boot_result == SCT_BOOT_OK;
	boot_done = true;
	analog_have = -1;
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
			if (as.busy) {
				analog_release(hal_millis(), false);
			}
			analog_have = -1;
			d878uv_volume_resend();
			sct_dmr_restarted(booted, hal_millis());
		}
		if (booted) {
			port_lock(NULL);
			sct_host_poll(&host, &rx, on_packet, NULL);
			port_unlock(NULL);
			sct_dmr_poll(hal_millis());
			analog_step(hal_millis());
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
		return false;	// no boot block in the slot: no baseband, so no audio (radio_d878uv.c)
	}
	lock = xSemaphoreCreateRecursiveMutex();
	field_lock = xSemaphoreCreateMutex();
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


// A baseband field for the debug link (chip 5, as on the family's other board): a write sends n bytes as the field, a
// query (n == 0) its ID alone. Returns the answer's bytes copied to out (at most cap), 0 for a plain ACK, -1: not
// booted, a wrong length, the engine's slot busy, refused or no answer in FIELD_WAIT_MS
int d878uv_modem_field_bytes(uint8_t type, uint8_t id, const uint8_t *data, uint8_t n, uint8_t *out, uint8_t cap)
{
	uint8_t got = 0;
	int res = -1;
	bool query = n == 0;
	int flen = sct_field_len(id);

	if (!booted || (!query && flen >= 0 && flen != n) || field_lock == NULL ||
	    xSemaphoreTake(field_lock, pdMS_TO_TICKS(FIELD_TAKE_MS)) != pdTRUE) {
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
	xSemaphoreGive(field_lock);
	return res;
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
