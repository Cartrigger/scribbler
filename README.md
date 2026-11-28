# nocry-vm

An emulator for Creality's Ingenic X2000E boards (Nebula Pad, K1 mainboards), for trying firmware
without a board: Creality's own, NebulaOS, SimpleAF, nocryboot and nocry-rescue.

It is QEMU with a machine model for these boards. The board starts the way the hardware does:
the first-stage loader is read from the eMMC image, it starts the boot-logo program on the second
core and then the kernel. Nothing in the firmware is replaced or patched.

**State: early.** See "What works" below; much of a printer is not there yet.

## Use

    ./build.sh                                   # fetches QEMU 11.1.3, adds the machine, builds
    ./run.sh nebula <eMMC image>                 # a window with the screen; serial console in the terminal
    ./run.sh k1 <eMMC image>
    ./run.sh nebula,rotate=90 <eMMC image>       # the picture turned clockwise (90, 180, 270): the
                                                 # KE's screen is mounted on its side; the mouse follows

An eMMC image is a full-disk image of a board: a backup made with `nocry backup`, or a new one
made from a firmware file with nocry (7457 MiB is the size of the boards' eMMC; the file is sparse):

    truncate -s 7457M board.img
    nocry restore --target board.img --os Ender-3_V3_KE_1.1.0.12.ingenic --yes

`-bios FILE` starts a first-stage loader from a file instead of the one on the image (like
`nocry run-spl` on a board). `-d unimp` logs every access to a register that has no model.

## What works (2026-11-28)

Tested with one image: Ender-3 V3 KE firmware 1.1.0.12 on the `nebula` machine.

- Creality's factory first-stage loader runs unchanged: clocks, memory set-up, eMMC, start of core 1.
- Creality's boot-logo program (`rtos`) runs on core 1 and its picture appears in the window.
- Creality's Linux 4.4.94 starts on both cores, mounts the root file system from the eMMC, formats
  and mounts the data partitions on first start, and loads its closed driver modules.
- Its Wi-Fi driver (Broadcom dhd) finds the emulated chip, loads its firmware into it and brings
  `wlan0` up; `wpa_supplicant` starts and a scan is issued.
- The firmware's start-up scripts run to the end and Creality's interface appears in the window
  (the first-start language page, about 95 seconds after power-on on a busy computer).
- Touch on the Nebula Pad (NS2009 on I2C4): the mouse is the finger, and the interface answers it.
- The first-start pages can be clicked through to "machine start-up in progress", where
  Klipper waits for the printer's microcontrollers.

Not there yet, in the order planned:

1. Touch on the K1 (GT9xx).
2. Wi-Fi beyond the driver's start: scan result, joining and packet transfer are written and
   have not been seen working.
3. nocryboot, nocry-rtos and the rescue kernel (not run yet). The `k1` machine has not been started at all.
4. The hardware JPEG decoder (the firmware's own boot picture uses it and gives up), backlight, sound.
5. USB (the controller is not modelled: no adb, no flash drives), and USB boot mode for `nocry` itself.
6. The printer's microcontrollers on the serial ports, without which Klipper reports an error.
7. A front end with buttons (BOOT, power, "hold the screen"), snapshots, image management.

The serial console can be shared: `tools/serial-hub.py` (a read-only watch socket, an input socket, a transcript).

## How it is built

| File | What it models |
| --- | --- |
| `qemu/hw/mips/x2000.c` | the two boards; the boot ROM's job (load the loader from the eMMC, or wait in USB boot mode) |
| `qemu/hw/mips/x2000_soc.c` | CPM (clocks, power domains, reset), watchdog and the TCU counter, RTC, interrupt controller, core control unit (second core, mailboxes), system timer and per-core timers, GPIO, memory controller |
| `qemu/hw/mips/x2000_msc.c` | eMMC/SD host: QEMU's SDHCI plus what Ingenic's code relies on |
| `qemu/hw/mips/x2000_dpu.c` | display controller: layers, pixel formats, "frame done" events, the window |
| `qemu/hw/mips/x2000_touch.c` | the Nebula Pad's touch chip (NS2009 on I2C4); the mouse is the finger |
| `qemu/hw/mips/x2000_wifi.c` | the Wi-Fi chip (BCM43430 on SDIO) at the level its drivers talk to it: one open network, "nocry-vm", bridged to the emulator's network backend |
| `patches/` | the changes to QEMU's own files: build entries and the `XBurst2` CPU |

The `XBurst2` CPU is QEMU's MIPS32 release 5 core with a 64-bit FPU and MSA, plus what this
chip does differently, each found by running Creality's code:

- MSA instructions work whatever `Status.FR` says (the boot-logo program uses them with FR = 0);
- `wait` ends on a pending interrupt even with interrupts disabled (its idle loop relies on it);
- an interrupt is not taken between `ei` and the instruction after it (its interrupt exit is `ei; eret`);
- the second-level cache is described in `Config2` in Ingenic's layout (the program and the
  kernel both read it).

Its identification registers and cache sizes are as read from a Nebula Pad (`docs/board-cpu.txt`).
The chip's TLB has 288 entries (32 and a 256-entry FTLB); the model has the 32.

Register layouts come from Ingenic's GPL kernel and U-Boot sources and from the traces made for
nocry (`tools/rtos-analysis`, `tools/nocryboot-analysis` there). Where the hardware's behaviour
was inferred from what the software waits for, the source file says so.

## Licence

GPL-2.0-or-later, as QEMU (`LICENSE`).
