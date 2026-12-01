/* the loader: from the start of the chip's flash, below 0x08003000 (the lowest base of a unit's program); 8 KiB of the RAM */
MEMORY
{
    FLASH (rx) : ORIGIN = 0x08000000, LENGTH = 0x3000
    RAM (rw)   : ORIGIN = 0x20000000, LENGTH = 0x2000
}
ENTRY(reset)
SECTIONS
{
    .text : {
        KEEP(*(.vectors))
        . = ORIGIN(FLASH) + 0x100;
        KEEP(*(.boardname))
        *(.text*) *(.rodata*)
        . = ALIGN(4);
    } > FLASH
    _sidata = LOADADDR(.data);
    .data : { _sdata = .; *(.data*) . = ALIGN(4); _edata = .; } > RAM AT > FLASH
    .bss : { _sbss = .; *(.bss*) *(COMMON) . = ALIGN(4); _ebss = .; } > RAM
    _stack = ORIGIN(RAM) + LENGTH(RAM);
    /DISCARD/ : { *(.ARM.exidx*) *(.comment) *(.note*) }
}
