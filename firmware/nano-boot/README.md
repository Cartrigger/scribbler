# nano-boot: a boot loader for the CFS nano's chip

Creality's filament feed unit "CFS nano" (the K3's Filament Feed System) has a GD32F303 whose
first 16 KiB hold a boot loader; the unit's program, which the printer's firmware package
ships, begins at 0x08004000. Creality's loader is in no package. nocry-vm can run the unit's
real program in an emulated chip (`qemu/hw/arm/nano_unit.c`, the printer setting
`feed_unit_emulation=firmware`), and that needs a loader in front of it which the printer's
power-on tool (`/usr/bin/mcu_util_485`) can find, ask for its version, write a program
through, and tell to start it. This is that loader: our own code, nothing of Creality's.
`boot.c`'s head comment says what it does.

`nano-boot.bin` is what `build.sh` makes from `boot.c` with clang, lld and llvm-objcopy
(no ARM gcc needed); it is kept here so that nobody needs a cross compiler to use it. The
launcher carries it and puts it at the start of a unit's flash image.

It was written against the chip's registers and runs from the internal oscillator, so it
should also do on a real board of the kind; that has not been tried.
