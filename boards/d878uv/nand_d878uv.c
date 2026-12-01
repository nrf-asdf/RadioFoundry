// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The RadioFoundry Authors
// AT-D878UVII Plus SPI NAND (Kioxia, ID 98 EB 40 measured) on the family's bit-banged bus. Read only for now: the
// factory calibration is read from it, and the block range RadioFoundry's storage would use is surveyed at start
// (nand_range_survey) before any write code is enabled (docs/testing/d878uv-bringup.md 4.2). One recursive mutex
// serializes every NAND transaction once the scheduler runs
#include <string.h>
#include "d878uv.h"
#include "config.h"
#include "pins.h"
#include "../anytone_family/nand_gpio.h"
#include "cal878.h"
#include "FreeRTOS.h"
#include "semphr.h"
#include "task.h"

// 2 KB pages with 64 spare bytes (on-die ECC on, its default), 64 pages per block, 2048 blocks (2 Gbit)
#define PAGE		2048u
#define PAGES		64u
#define BLOCK		(PAGE * PAGES)

static spi_nand_t nand = {
	.bus = &nand_gpio_bus,
	.page_size = PAGE,
	.spare_size = 64,
	.pages_per_block = PAGES,
	.blocks = 2048,
	// No write window: write_blocks 0, the driver refuses every program and erase
};
static bool ready;
static SemaphoreHandle_t lock;
static d878uv_nand_survey_t survey;
static cal878_t cal;
static bool cal_read;

static void nand_lock(void)
{
	if (lock != NULL && xTaskGetSchedulerState() == taskSCHEDULER_RUNNING) {
		xSemaphoreTakeRecursive(lock, portMAX_DELAY);
	}
}

static void nand_unlock(void)
{
	if (lock != NULL && xTaskGetSchedulerState() == taskSCHEDULER_RUNNING) {
		xSemaphoreGiveRecursive(lock);
	}
}

bool d878uv_nand_read(uint32_t addr, void *buf, uint32_t len)
{
	nand_lock();
	bool ok = ready && spi_nand_read(&nand, addr, buf, len);
	nand_unlock();
	return ok;
}

// Each block of the range: the first 16 bytes of its first and last page. All 0xFF in both: erased
static void survey_range(uint16_t first, uint16_t count)
{
	survey.first = first;
	survey.count = count;
	survey.first_written = 0xFFFFu;
	uint16_t run_first = 0, run_len = 0;
	for (uint16_t b = first; b < first + count; b++) {
		uint8_t head[16], tail[16];
		uint32_t at = (uint32_t)b * BLOCK;
		if (!d878uv_nand_read(at, head, sizeof(head)) || !d878uv_nand_read(at + BLOCK - PAGE, tail, sizeof(tail))) {
			survey.unread++;
			continue;
		}
		bool erased = true;
		for (unsigned i = 0; i < sizeof(head); i++) {
			erased = erased && head[i] == 0xFF && tail[i] == 0xFF;
		}
		if (erased) {
			survey.erased++;
			if (run_len == 0) {
				run_first = b;
			}
			run_len++;
			if (run_len > survey.run_len) {
				survey.run_len = run_len;
				survey.run_first = run_first;
			}
		} else {
			run_len = 0;
			survey.written++;
			if (survey.first_written == 0xFFFFu) {
				survey.first_written = b;
			}
		}
	}
}

// The calibration pages report ECC failures while their bytes match the block as the vendor's PC mode reads it
// (measured): they are read past ECC, and the block's valid marker decides (cal878_parse). The failures are counted
static uint32_t cal_ecc_fails;

// Every page of the storage range: its first 16 bytes all 0xFF (erased), and the factory bad-block marks
static void survey_pages(void)
{
	survey.page_first_used = 0xFFFFFFFFu;
	for (uint32_t b = D878UV_NAND_RFOUNDRY_FIRST; b < D878UV_NAND_RFOUNDRY_FIRST + D878UV_NAND_RFOUNDRY_COUNT; b++) {
		bool bad = false;
		nand_lock();
		bool ok = spi_nand_block_bad(&nand, b, &bad);
		nand_unlock();
		if (!ok || bad) {
			survey.bad_blocks++;
			continue;
		}
		for (uint32_t pg = 0; pg < PAGES; pg++) {
			uint8_t head[16];
			uint32_t at = b * BLOCK + pg * PAGE;
			if (!d878uv_nand_read(at, head, sizeof(head))) {
				survey.pages_unread++;
				continue;
			}
			bool erased = true;
			for (unsigned i = 0; i < sizeof(head); i++) {
				erased = erased && head[i] == 0xFF;
			}
			if (erased) {
				survey.pages_erased++;
			} else if (survey.page_first_used == 0xFFFFFFFFu) {
				survey.page_first_used = b * PAGES + pg;
			}
		}
	}
}

static void read_cal(void)
{
	static uint8_t head[CAL878_HEAD_LEN];
	uint8_t mark[4];
	nand_lock();
	cal_read = ready && spi_nand_read_any(&nand, CAL878_ADDR, head, sizeof(head), &cal_ecc_fails) &&
		   spi_nand_read_any(&nand, CAL878_ADDR + CAL878_MARK_OFFSET, mark, sizeof(mark), &cal_ecc_fails);
	nand_unlock();
	cal_read = cal_read && cal878_parse(head, sizeof(head), mark, &cal);
}

uint32_t d878uv_cal_ecc_fails(void)
{
	return cal_ecc_fails;
}

bool d878uv_nand_init(void)
{
	if (lock == NULL) {
		lock = xSemaphoreCreateRecursiveMutex();
	}
	nand_gpio_pins_init();
	nand_lock();
	ready = spi_nand_probe(&nand);
	nand_unlock();
	if (ready) {
		read_cal();
		survey_range(0, 2048);	// the whole chip: where erased blocks are (bring-up evidence)
		survey_pages();		// every page of the storage range, before any write is enabled
	}
	return ready;
}

uint16_t d878uv_nand_id(void)
{
	return ready ? (uint16_t)(nand.manufacturer << 8 | nand.device) : 0;
}

const d878uv_nand_survey_t *d878uv_nand_survey(void)
{
	return &survey;
}

// Bring-up evidence (diag line 2): the chip's features, the last read's ECC, and raw bytes at two addresses read past
// ECC failures
void d878uv_nand_evidence(uint8_t feat[3], uint8_t *ecc, uint8_t raw_iddb[8], uint8_t raw_cal[8], uint32_t fails[2])
{
	nand_lock();
	feat[0] = feat[1] = feat[2] = 0xEE;
	if (ready) {
		(void)spi_nand_get_feature(&nand, 0xB0, &feat[0]);
		(void)spi_nand_get_feature(&nand, 0xC0, &feat[1]);
		(void)spi_nand_get_feature(&nand, 0xA0, &feat[2]);
		fails[0] = fails[1] = 0;
		memset(raw_iddb, 0xEE, 8);
		memset(raw_cal, 0xEE, 8);
		(void)spi_nand_read_any(&nand, (uint32_t)D878UV_NAND_RFOUNDRY_FIRST * BLOCK, raw_iddb, 8, &fails[0]);
		(void)spi_nand_read_any(&nand, CAL878_ADDR, raw_cal, 8, &fails[1]);
		*ecc = nand.ecc;
	}
	nand_unlock();
}

const cal878_t *d878uv_cal(void)
{
	return cal_read ? &cal : NULL;
}
