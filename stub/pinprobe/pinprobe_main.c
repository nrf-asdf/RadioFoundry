// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The RadioFoundry Authors
// The pin probe for GD32F30x radios (docs/spec/pin-probe.md): an application image with no board knowledge. It puts
// every pin in its reset state (floating input), speaks to tools/pinprobe.py over the MCU's USB device and runs the
// pin operations the host sends, on the pins the host allowed and never on the pins it denied. It has no code that
// writes flash, the option bytes or any external chip's memory.
//
// Started by the vendor bootloader like any application: the vector table is at the image's start. Interrupts stay
// off; the USB core is polled (stub/gd32f30x/gd32stub_usb.c, shared with the flash stub).
#include <stddef.h>
#include <stdint.h>
#include "gd32f30x.h"
#include "gd32stub_usb.h"

#define PP_VERSION	2u
#define PORTS		5u		// PA..PE: the GD32F303Vx (100 pins) has no more
#define REQ_MAX		1024u
#define IDLE_MS		200u		// a request that stops arriving for this long is dropped
#define CORE_HZ		60000000u	// IRC8M / 2 x 15: needs no crystal, so no board fact
#define DBG_IDCODE	(*(volatile uint32_t *)0xE0042000u)

// The USB data pins (the core drives them) and SWD (kept for recovery): never touched by an operation
#define FIXED_DENY_A	((1u << 11) | (1u << 12) | (1u << 13) | (1u << 14))

// The USBD core has no D+ pull-up of its own: on a board that switches its pull-up with a GPIO, the host sees nothing
// until that pin is driven. PP_PULLUP_PORT (0 = PA .. 4 = PE), PP_PULLUP_PIN and PP_PULLUP_LEVEL come from the make
// command line (USB_PULLUP=PE2:1); none for a board whose pull-up is fixed. The pin is driven from the start and is
// denied to every operation
#if defined(PP_PULLUP_PORT) != defined(PP_PULLUP_PIN) || defined(PP_PULLUP_PORT) != defined(PP_PULLUP_LEVEL)
#error "USB_PULLUP gives the port, the pin and the level together"
#endif

// Requests: 'P', length (u16 LE, op and payload), op, payload. Replies: 'p', length, status, payload
enum { OP_INFO = 1, OP_SNAP = 2, OP_DENY = 3, OP_ALLOW = 4, OP_BATCH = 5, OP_RESET = 6, OP_HXTAL = 7 };
enum { ST_OK = 0, ST_BAD = 1, ST_REFUSED = 2, ST_UNKNOWN = 3, ST_FULL = 4 };
// Batch operations
enum { B_MODE = 'M', B_HIGH = 'H', B_LOW = 'L', B_READ = 'R', B_DELAY = 'D' };
// Pin modes (B_MODE)
enum { M_FLOAT = 0, M_PULLDOWN = 1, M_PULLUP = 2, M_OUT_PP = 3, M_OUT_OD = 4, M_ANALOG = 5 };
#define RESET_MAGIC	0x52534554u	// "TESR"

extern uint32_t _sidata, _sdata, _edata, _sbss, _ebss, _estack;
void Reset_Handler(void) __attribute__((noreturn));

static void Fault_Handler(void)
{
	for (;;) {
		stub_feed();
	}
}

__attribute__((section(".vectors"), used)) static const void *const vectors[16] = {
	&_estack, Reset_Handler, Fault_Handler, Fault_Handler, Fault_Handler, Fault_Handler, Fault_Handler,
	0, 0, 0, 0, Fault_Handler, Fault_Handler, 0, Fault_Handler, Fault_Handler,
};

// ---- freestanding C library pieces the compiler and the USB driver call

void *memcpy(void *dst, const void *src, size_t n)
{
	uint8_t *d = dst;
	const uint8_t *s = src;
	while (n-- > 0) {
		*d++ = *s++;
	}
	return dst;
}

void *memset(void *dst, int c, size_t n)
{
	uint8_t *d = dst;
	while (n-- > 0) {
		*d++ = (uint8_t)c;
	}
	return dst;
}

int memcmp(const void *a, const void *b, size_t n)
{
	const uint8_t *x = a, *y = b;
	for (; n > 0; n--, x++, y++) {
		if (*x != *y) {
			return *x - *y;
		}
	}
	return 0;
}

// ---- time, from the cycle counter

static uint32_t last_cyc, acc_cyc, now_ms;

void stub_feed(void)
{
	FWDGT_CTL = 0xAAAAu;	// a free watchdog the bootloader started; does nothing if none runs
}

uint32_t stub_ms(void)
{
	stub_feed();
	uint32_t c = DWT->CYCCNT;
	acc_cyc += c - last_cyc;
	last_cyc = c;
	now_ms += acc_cyc / (CORE_HZ / 1000u);
	acc_cyc %= CORE_HZ / 1000u;
	return now_ms;
}

void stub_delay_ms(uint32_t ms)
{
	uint32_t t0 = stub_ms();
	while (stub_ms() - t0 < ms) {
	}
}

static void delay_us(uint32_t us)
{
	uint32_t t0 = DWT->CYCCNT, n = us * (CORE_HZ / 1000000u);
	while (DWT->CYCCNT - t0 < n) {
	}
}

// ---- start-up: peripherals to their reset state, then the clock

#define SPINS	200000u

static bool wait_set(volatile uint32_t *reg, uint32_t bit)
{
	for (uint32_t i = 0; i < SPINS; i++) {
		if (*reg & bit) {
			return true;
		}
	}
	return false;
}

// Whatever the bootloader started (a timer on a pin, the DAC, a UART) goes back to its reset state, and every GPIO
// with it: floating input. The DAC drives its pins whatever the GPIO mode, so it must be reset, not just left alone
static void peripherals_reset(void)
{
	RCU_APB1RST = 0xFFFFFFFFu;
	RCU_APB1RST = 0;
	RCU_APB2RST = 0xFFFFFFFFu;
	RCU_APB2RST = 0;
	RCU_APB1EN = 0;
	RCU_APB2EN = 0;
}

static void clock_init(void)
{
	RCU_CTL |= RCU_CTL_IRC8MEN;
	(void)wait_set(&RCU_CTL, RCU_CTL_IRC8MSTB);
	RCU_CFG0 &= ~RCU_CFG0_SCS_MASK;
	for (uint32_t i = 0; i < SPINS && (RCU_CFG0 & RCU_CFG0_SCSS_MASK) != 0; i++) {
	}
	RCU_CTL &= ~RCU_CTL_PLLEN;
	uint32_t cfg = RCU_CFG0;
	cfg &= ~(RCU_CFG0_AHBPSC_MASK | RCU_CFG0_APB1PSC_MASK | RCU_CFG0_APB2PSC_MASK | RCU_CFG0_PLLSEL | RCU_CFG0_PREDV0 |
		RCU_CFG0_PLLMF_MASK | RCU_CFG0_USBDPSC_MASK);
	cfg |= RCU_CFG0_APB1PSC_DIV2 | rcu_pllmf(15u);	// PLL from IRC8M / 2
	RCU_CFG0 = cfg;
	RCU_CTL |= RCU_CTL_PLLEN;
	(void)wait_set(&RCU_CTL, RCU_CTL_PLLSTB);
	RCU_CFG0 = (RCU_CFG0 & ~RCU_CFG0_SCS_MASK) | RCU_CFG0_SCS_PLL;
	(void)wait_set(&RCU_CFG0, RCU_CFG0_SCSS_PLL);
	RCU_ADDCTL |= RCU_ADDCTL_IRC48MEN;		// the USB clock, as RadioFoundry's (platform/gd32f30x/clock.c)
	if (wait_set(&RCU_ADDCTL, RCU_ADDCTL_IRC48MSTB)) {
		RCU_ADDCTL |= RCU_ADDCTL_CK48MSEL;
	}
}

// ---- pins

static gd32_gpio_t *const gpio[PORTS] = { GPIOA, GPIOB, GPIOC, GPIOD, GPIOE };
static uint16_t deny[PORTS], allow[PORTS];

static void pin_mode_raw(unsigned p, unsigned pin, uint32_t nibble)
{
	volatile uint32_t *ctl = pin < 8u ? &gpio[p]->CTL0 : &gpio[p]->CTL1;
	unsigned sh = (pin & 7u) * 4u;
	*ctl = (*ctl & ~(0xFu << sh)) | (nibble << sh);
}

static uint32_t pin_mode_get(unsigned p, unsigned pin)
{
	uint32_t ctl = pin < 8u ? gpio[p]->CTL0 : gpio[p]->CTL1;
	return ctl >> ((pin & 7u) * 4u) & 0xFu;
}

static bool is_pullup(unsigned p, unsigned pin)
{
#ifdef PP_PULLUP_PORT
	return p == PP_PULLUP_PORT && pin == PP_PULLUP_PIN;
#else
	(void)p;
	(void)pin;
	return false;
#endif
}

// Every allowed pin that isn't allowed any more goes back to floating input
static void release_unallowed(void)
{
	for (unsigned p = 0; p < PORTS; p++) {
		for (unsigned pin = 0; pin < 16u; pin++) {
			uint16_t bit = (uint16_t)(1u << pin);
			if ((allow[p] & bit) == 0 && !(p == 0 && (FIXED_DENY_A & bit)) && !is_pullup(p, pin) &&
			    pin_mode_get(p, pin) != 0x4u) {
				pin_mode_raw(p, pin, 0x4u);
			}
		}
	}
}

static bool set_mode(unsigned p, unsigned pin, unsigned mode)
{
	static const uint8_t nib[] = { 0x4u, 0x8u, 0x8u, 0x3u, 0x7u, 0x0u };
	if (p >= PORTS || pin > 15u || mode >= sizeof(nib) || (allow[p] & (1u << pin)) == 0) {
		return false;
	}
	if (mode == M_PULLDOWN) {
		gpio[p]->BC = 1u << pin;
	} else if (mode == M_PULLUP) {
		gpio[p]->BOP = 1u << pin;
	}
	pin_mode_raw(p, pin, nib[mode]);
	return true;
}

// ---- the crystal: started, then measured against the host's USB frames (1 ms each, counted by the USB core, which
// runs from IRC48M whatever the system clock is). The core runs from the crystal only while it is measured

#define USBD_FNUM	(*(volatile uint32_t *)(USBD_BASE + 0x48u))
#define FRAMES		100u

static uint16_t frame(void)
{
	return (uint16_t)(USBD_FNUM & 0x7FFu);
}

// 0: the crystal didn't start; else its frequency in Hz (to about 1 cycle in FRAMES ms)
static uint32_t hxtal_measure(void)
{
	RCU_CTL |= RCU_CTL_HXTALEN;
	if (!wait_set(&RCU_CTL, RCU_CTL_HXTALSTB)) {
		RCU_CTL &= ~RCU_CTL_HXTALEN;
		return 0;
	}
	uint16_t f = frame();
	while (frame() == f) {
	}
	f = frame();
	RCU_CFG0 = (RCU_CFG0 & ~RCU_CFG0_SCS_MASK) | RCU_CFG0_SCS_HXTAL;
	for (uint32_t i = 0; (RCU_CFG0 & RCU_CFG0_SCSS_MASK) != (1u << 2); i++) {
		if (i == SPINS) {	// the switch never happened: back to the PLL, report no crystal
			RCU_CFG0 = (RCU_CFG0 & ~RCU_CFG0_SCS_MASK) | RCU_CFG0_SCS_PLL;
			return 0;
		}
	}
	uint32_t c0 = DWT->CYCCNT;
	while ((uint16_t)((frame() - f) & 0x7FFu) < FRAMES) {
		stub_feed();
	}
	uint32_t cycles = DWT->CYCCNT - c0;
	RCU_CFG0 = (RCU_CFG0 & ~RCU_CFG0_SCS_MASK) | RCU_CFG0_SCS_PLL;
	(void)wait_set(&RCU_CFG0, RCU_CFG0_SCSS_PLL);
	return cycles * (1000u / FRAMES);
}

// ---- the protocol

static uint8_t req[REQ_MAX + 3u], rep[REQ_MAX + 4u];
static uint32_t req_n, rep_n;

static void put8(uint32_t v)
{
	if (rep_n < sizeof(rep)) {
		rep[rep_n++] = (uint8_t)v;
	}
}

static void put16(uint32_t v)
{
	put8(v);
	put8(v >> 8);
}

static void put32(uint32_t v)
{
	put16(v);
	put16(v >> 16);
}

static uint16_t get16(const uint8_t *b)
{
	return (uint16_t)(b[0] | b[1] << 8);
}

static void put_masks(const uint16_t *m)
{
	for (unsigned p = 0; p < PORTS; p++) {
		put16(m[p]);
	}
}

// Runs a batch; stops at the first refused or malformed operation (status) with what it read so far
static uint8_t batch(const uint8_t *b, uint32_t n)
{
	uint32_t i = 0;
	while (i < n) {
		uint8_t op = b[i];
		if (op == B_MODE && i + 4u <= n) {
			if (!set_mode(b[i + 1], b[i + 2], b[i + 3])) {
				return ST_REFUSED;
			}
			i += 4u;
		} else if ((op == B_HIGH || op == B_LOW) && i + 4u <= n && b[i + 1] < PORTS) {
			uint16_t m = get16(&b[i + 2]);
			if (m & ~allow[b[i + 1]]) {
				return ST_REFUSED;
			}
			if (op == B_HIGH) {
				gpio[b[i + 1]]->BOP = m;
			} else {
				gpio[b[i + 1]]->BC = m;
			}
			i += 4u;
		} else if (op == B_READ && i + 2u <= n && b[i + 1] < PORTS) {
			if (rep_n + 2u > REQ_MAX) {
				return ST_FULL;
			}
			put16(gpio[b[i + 1]]->ISTAT);
			i += 2u;
		} else if (op == B_DELAY && i + 3u <= n) {
			delay_us(get16(&b[i + 1]));
			i += 3u;
		} else {
			return ST_BAD;
		}
	}
	return ST_OK;
}

static void handle(uint8_t op, const uint8_t *b, uint32_t n)
{
	rep_n = 4u;		// 'p', length, status, then the payload
	uint8_t st = ST_OK;
	switch (op) {
	case OP_INFO:
		put8('P'); put8('P'); put8(PP_VERSION); put8(PORTS);
		put32(DBG_IDCODE);
		put16(GD32_FLASH_SIZE_KB);
		for (unsigned i = 0; i < 12u; i++) {
			put8(((const uint8_t *)GD32_UID_BASE)[i]);
		}
		put32(CORE_HZ);
		put_masks(deny);
		put_masks(allow);
		break;
	case OP_SNAP:
		for (unsigned p = 0; p < PORTS; p++) {
			put16(gpio[p]->ISTAT);
			put16(gpio[p]->OCTL);
			put32(gpio[p]->CTL0);
			put32(gpio[p]->CTL1);
		}
		break;
	case OP_DENY:		// adds to the deny list for this run; nothing takes a pin off it
		if (n != PORTS * 2u) {
			st = ST_BAD;
			break;
		}
		for (unsigned p = 0; p < PORTS; p++) {
			deny[p] |= get16(&b[2u * p]);
			allow[p] &= (uint16_t)~deny[p];
		}
		release_unallowed();
		put_masks(deny);
		break;
	case OP_ALLOW:		// replaces the allow list; denied pins are dropped from it, released pins become inputs
		if (n != PORTS * 2u) {
			st = ST_BAD;
			break;
		}
		for (unsigned p = 0; p < PORTS; p++) {
			allow[p] = get16(&b[2u * p]) & (uint16_t)~deny[p];
		}
		release_unallowed();
		put_masks(allow);
		break;
	case OP_BATCH:
		st = batch(b, n);
		break;
	case OP_HXTAL:
		put32(hxtal_measure());
		break;
	case OP_RESET:
		if (n == 4u && (uint32_t)(get16(b) | get16(b + 2) << 16) == RESET_MAGIC) {
			for (unsigned p = 0; p < PORTS; p++) {
				allow[p] = 0;
			}
			release_unallowed();
			rep[0] = 'p'; rep[1] = 1; rep[2] = 0; rep[3] = ST_OK;
			(void)usb_write(rep, 4u);
			usb_flush(200);
			stub_delay_ms(20);
			__DSB();
			NVIC_SystemReset();
		}
		st = ST_BAD;
		break;
	default:
		st = ST_UNKNOWN;
		break;
	}
	uint32_t len = rep_n - 3u;
	rep[0] = 'p';
	rep[1] = (uint8_t)len;
	rep[2] = (uint8_t)(len >> 8);
	rep[3] = st;
	(void)usb_write(rep, rep_n);
}

static char serial[25];

static void make_serial(void)
{
	static const char hex[] = "0123456789ABCDEF";
	const uint8_t *uid = (const uint8_t *)GD32_UID_BASE;
	for (unsigned i = 0; i < 12u; i++) {
		serial[2u * i] = hex[uid[i] >> 4];
		serial[2u * i + 1u] = hex[uid[i] & 0x0Fu];
	}
	serial[24] = '\0';
}

void Reset_Handler(void)
{
	__disable_irq();
	SysTick->CTRL = 0;
	for (unsigned i = 0; i < 8u; i++) {
		NVIC->ICER[i] = 0xFFFFFFFFu;
		NVIC->ICPR[i] = 0xFFFFFFFFu;
	}
	SCB->VTOR = (uint32_t)(uintptr_t)vectors;
	for (uint32_t *s = &_sidata, *d = &_sdata; d < &_edata;) {
		*d++ = *s++;
	}
	for (uint32_t *p = &_sbss; p < &_ebss; p++) {
		*p = 0;
	}
	stub_feed();
	peripherals_reset();
	clock_init();
	RCU_APB2EN |= RCU_APB2EN_AFEN | (0x1Fu * RCU_APB2EN_PAEN);	// AFIO, PA..PE
	(void)RCU_APB2EN;
	// JTAG off, SWD on: frees PA15, PB3 and PB4 (JTAG pins after a reset) and keeps a debugger's way in
	AFIO_PCF0 = (AFIO_PCF0 & ~AFIO_PCF0_SWJ_MASK) | (2u << 24);
	deny[0] = FIXED_DENY_A;
#ifdef PP_PULLUP_PORT
	_Static_assert(PP_PULLUP_PORT < PORTS && PP_PULLUP_PIN < 16, "USB_PULLUP names a pin past PE15");
	deny[PP_PULLUP_PORT] |= 1u << PP_PULLUP_PIN;
#endif
	CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
	DWT->CYCCNT = 0;
	DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
	make_serial();
	(void)usb_start(false, serial);
#ifdef PP_PULLUP_PORT
	if (PP_PULLUP_LEVEL) {
		gpio[PP_PULLUP_PORT]->BOP = 1u << PP_PULLUP_PIN;
	} else {
		gpio[PP_PULLUP_PORT]->BC = 1u << PP_PULLUP_PIN;
	}
	pin_mode_raw(PP_PULLUP_PORT, PP_PULLUP_PIN, 0x3u);	// push-pull output: the host sees the device now
#endif

	uint32_t last_rx = stub_ms();
	for (;;) {
		usb_poll();
		uint32_t got = usb_read(req + req_n, sizeof(req) - req_n);
		if (got > 0) {
			req_n += got;
			last_rx = stub_ms();
		} else if (req_n > 0 && stub_ms() - last_rx > IDLE_MS) {
			req_n = 0;	// a request that stopped part way
		}
		if (req_n > 0 && req[0] != 'P') {
			req_n = 0;	// out of step: wait for the next request
		}
		if (req_n >= 3u) {
			uint32_t len = get16(&req[1]);
			if (len == 0 || len > REQ_MAX) {
				req_n = 0;
			} else if (req_n >= 3u + len) {
				handle(req[3], &req[4], len - 1u);
				req_n = 0;	// one request at a time: the host waits for each reply
			}
		}
	}
}
