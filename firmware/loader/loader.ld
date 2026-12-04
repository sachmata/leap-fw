/*
 * OpenLMC1 RAM loader link map. Lives entirely inside the launcher window
 * [0x40068000, 0x40070000) (firmware/common/ram_window.h):
 *   code 0x40068000 (28 KB), data/bss 0x4006F000 (4 KB).
 * Stacks are in DTCM (set by the boot library's Reset_Handler); the USB scratch buffer is the
 * fixed address 0x40077000 (loader.c). Nothing here may reach 0x40078000+ (stage-1) or the
 * app load ranges the loader writes.
 */
ENTRY(Reset_Handler);

MEMORY
{
	SYS_MEM	: ORIGIN = 0x40068000	LENGTH = 0x7000
	DATA	: ORIGIN = 0x4006F000	LENGTH = 0x1000
}

SECTIONS
{
	.text :
	{
		*(RESET)
		*(.text*)
		*(.rodata*)
		*(.constdata)
		*(.emb_text)
		*(CYU3P_EXCEPTION_VECTORS);
		_etext = .;
		. = ALIGN(4);
	} > SYS_MEM

	.data :
	{
		_data = .;
		*(.data*)
		*(+RW, +ZI)
		*(Heap)
		*(ISR_Stacks)
		*(Stacks)
		_edata = .;
		. = ALIGN(4);
	} > DATA

	.bss :
	{
		_bss_start = .;
		*(.bss*)
		*(COMMON)
		. = ALIGN(4);
	} > DATA
	_bss_end = . ;

	/DISCARD/ : { *(.ARM.extab*) *(.ARM.exidx*) }
}
