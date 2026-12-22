ENTRY(_start)

SECTIONS
{
	. = 0x80208000;
	_text_start = .;
	.text : {
		*(.text.start)
		*(.text*)
		*(.rodata*)
	}
	_data_start = .;
	.data : {
		*(.data*)
	}
	. = ALIGN(16);
	_bss_start = .;
	.bss : {
		*(.bss*)
		*(COMMON)
	}
	. = ALIGN(16);
	_bss_end = .;
	. += 0x4000;
	. = ALIGN(16);
	_stack_top = .;
	_end = .;

	/DISCARD/ : {
		*(.ARM.exidx*)
		*(.ARM.attributes)
		*(.comment)
		*(.note*)
		*(.eh_frame*)
	}
}
