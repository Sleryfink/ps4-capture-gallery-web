/* Flat-image linker script for the gallery .bin payload.
 * Everything (code, rodata, data, bss) lands in one RWX PT_LOAD so the
 * objcopy'd binary is fully self-contained and RIP-relative.
 * _start MUST be the very first bytes: GoldHEN's BIN loader jumps to
 * offset 0 of the image.
 *
 * The BYTE(0) filler before .bss materialises the reservation (the
 * 64 KiB stream buffer) in the file image: GoldHEN maps only the file
 * size, so a truncated .bss faults on first write. */
OUTPUT_FORMAT("elf64-x86-64")
OUTPUT_ARCH(i386:x86-64)
ENTRY(_start)

PHDRS {
      ph_all PT_LOAD;
}

SECTIONS {
	 . = 0;
	 .text : {
	    KEEP(*(.text._start))
	    *(.text .text.*)
	    *(.rodata .rodata.*)
	    *(.data .data.*)
	    BYTE(0);
	    *(.bss .bss.*)
	    *(COMMON)
	 } : ph_all
}
