ENTRY(_start)
SECTIONS
{
	. = 0x0;
	.text : {
		*(.text.head)
		*(.text .text.*)
	}
	.rodata : ALIGN(8) {
		*(.rodata .rodata.*)
	}
	.data : ALIGN(8) {
		*(.data .data.*)
	}
	.bss : ALIGN(8) {
		*(.bss .bss.* COMMON)
	}
	/DISCARD/ : {
		*(.comment)
		*(.note*)
		*(.eh_frame*)
	}
}
