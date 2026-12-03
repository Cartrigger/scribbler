/* the timing benchmark's guest: an application at 0x08003000 of the chip's flash, 64 KiB of memory */
MEMORY {
    flash (rx) : ORIGIN = 0x08003000, LENGTH = 64K
    ram (rw)   : ORIGIN = 0x20000000, LENGTH = 64K
}
ENTRY(reset)
SECTIONS {
    .text : { KEEP(*(.vectors)) *(.text*) *(.rodata*) } > flash
    .bss (NOLOAD) : { *(.bss*) *(COMMON) } > ram
    /DISCARD/ : { *(.ARM.exidx*) *(.ARM.attributes) *(.comment) *(.data*) }
    stack_top = ORIGIN(ram) + LENGTH(ram);
}
