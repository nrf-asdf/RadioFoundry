/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 The RadioFoundry Authors */
/* The pin probe (docs/spec/pin-probe.md): an application image at APP_BASE (the vendor bootloader's end, given on the
 * make command line), vector table first. RAM: the first 32 KB, which every GD32F30x part has. */

ENTRY(Reset_Handler)

MEMORY
{
	FLASH (rx) : ORIGIN = APP_BASE, LENGTH = 64K
	RAM (rwx) : ORIGIN = 0x20000000, LENGTH = 32K
}

_estack = ORIGIN(RAM) + LENGTH(RAM);

SECTIONS
{
	.text :
	{
		KEEP(*(.vectors))
		*(.text) *(.text*)
		*(.rodata) *(.rodata*)
		. = ALIGN(4);
	} >FLASH

	.data :
	{
		_sdata = .;
		*(.data) *(.data*)
		. = ALIGN(4);
		_edata = .;
	} >RAM AT >FLASH
	_sidata = LOADADDR(.data);

	.bss (NOLOAD) :
	{
		_sbss = .;
		*(.bss) *(.bss*) *(COMMON)
		. = ALIGN(4);
		_ebss = .;
	} >RAM

	/DISCARD/ : { *(.ARM.exidx*) *(.ARM.extab*) *(.comment) }

	ASSERT(_ebss + 4K <= _estack, "no room left for the stack")
}
