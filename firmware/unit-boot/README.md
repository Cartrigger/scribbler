# unit-boot: a boot loader for the chips of Creality's filament units

Creality's filament units (the CFS nano, the CFS box, the lite, the mini, the tag readers) have a
GD32F303 whose first 12 or 16 KiB hold a boot loader; the unit's program, which the printer's
firmware package ships, follows it. Creality's loaders are in no package. scribbler can run a unit's
real program in an emulated chip (`qemu/hw/arm/unit_frame.c` and the unit's board file; printer
settings `feed_unit_emulation=firmware`, `cfs_emulation=firmware`, `cfs_mini=on`), and that needs a
loader in front of it which the printer's power-on tool (`mcu_util_485`, `mcu_util_can`) can find,
ask for its version, write a program through, and tell to start it. This is that loader: our own
code, nothing of Creality's. `boot.c`'s head comment says what it does.

One source, built for each kind of unit: `build.sh` has the table (where the program begins, the
class address and kind, RS-485 on USART1 or CAN on CAN0, the board's name, the mini's "stay"
mark) and makes `VARIANT.bin` for each - nano, nano-can, cfs, lite, mini, rfd1 - with clang, lld
and llvm-objcopy (no ARM gcc needed). The images are kept here so that nobody needs a cross
compiler; the launcher carries them and puts the right one at the start of a unit's flash image,
with the board's name filled into the block at 0x100.

It was written against the chip's registers and runs from the internal oscillator, so it should
also do on a real board of the kind; that has not been tried.
