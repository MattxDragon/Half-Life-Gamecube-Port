OUTPUT_FORMAT("elf32-powerpc")
ENTRY(apploader_entry)

SECTIONS
{
	. = 0x81200000;
	.text : {
		KEEP(*(.text.entry))
		*(.text .text.*)
	}
	.rodata : {
		*(.rodata .rodata.*)
	}
	.data : {
		*(.data .data.*)
	}
	.bss : {
		*(.bss .bss.* COMMON)
	}
}
