ENTRY(_start)
SECTIONS {
    . = 0x400000;
    .text : { *(.text.start) *(.text*) }
    . = ALIGN(0x1000);
    .rodata : { *(.rodata*) }
    . = ALIGN(16);
    blockStart = .;
    .block : { KEEP(*(.block)) }
    blockEnd = .;
    . = ALIGN(0x1000);
    .data : { *(.data*) }
    .bss : { *(.bss*) *(COMMON) }
    /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}
