# nocry-vm

An emulator for Creality's Ingenic X2000E boards (Nebula Pad, K1 mainboards), for trying firmware
without a board: Creality's own, NebulaOS, SimpleAF, nocryboot and nocry-rescue. With it comes an
emulated Ender-3 V3 KE mainboard, so that the pad's Klipper has a printer to drive.

It is QEMU with a machine model for these boards. The board starts the way the hardware does:
the first-stage loader is read from the eMMC image, it starts the boot-logo program on the second
core and then the kernel. Nothing in the firmware is replaced or patched.

**State: early.** See "What works" below; much of a printer is not there yet.

## Use

    ./build.sh                                   # fetches QEMU 11.1.3, adds the machine, builds
    ./run.sh nebula <eMMC image>                 # a window with the screen; serial console in the terminal
    ./run.sh k1 <eMMC image>                     # a K1's mainboard: its 480 x 800 panel lies on its side, the
                                                 # window shows it upright (rotate=270 unless told otherwise)
    ./run.sh nebula,rotate=90 <eMMC image>       # the picture turned clockwise (90, 180, 270): the
                                                 # KE's screen is mounted on its side; the mouse follows
    ./run-machine.sh <eMMC image> <printer.cfg> <firmware folder>   # the board and the printer's chips together (see below)
    SCALE=2 ./run.sh nebula,rotate=90 <image>    # the same picture in a window twice the size

An eMMC image is a full-disk image of a board: a backup made with `nocry backup`, or a new one
made from a firmware file with nocry (7457 MiB is the size of the boards' eMMC; the file is sparse):

    truncate -s 7457M board.img
    nocry restore --target board.img --os Ender-3_V3_KE_1.1.0.12.ingenic --yes

`-bios FILE` starts a first-stage loader from a file instead of the one on the image (like
`nocry run-spl` on a board). `-d unimp` logs every access to a register that has no model.

## The manager

    (cd host && cargo build --release)
    cmake -S gui -B gui/build -DCMAKE_BUILD_TYPE=Release && cmake --build gui/build -j
    gui/build/nocry-vm-gui

A program for the printers, as VirtualBox has for its machines: make one from its firmware
(Ender-3 V3 KE, CR-10 SE, K1; K1 Max and K1C are listed and not yet tried), start it, and it
gets a window of its own with its screen (the mouse is the finger), a picture of the machine
from above with the plastic it lays, and what one can do to it while it runs. Qt Widgets on
a Rust library, as [nocry](https://github.com/destinal/nocry)'s window is built: `host/core`
knows the printers, `host/ffi` is its C interface, `gui/` the window. Needs Qt 6, CMake,
cargo, the emulators (`build.sh`), and e2fsprogs' `debugfs` for reading and changing a
printer's storage. `gui/build/nocry-vm-gui --selftest out.png [printer [tab]]` and
`--selftest-window printer out.png` save pictures of the windows and exit (they work with
`QT_QPA_PLATFORM=offscreen`).

`host/target/release/nocry-vm` is the same from the command line (`nocry-vm help`); its
`run` is what a started printer is, in a process of its own, so printers go on running when
the window is closed.

- **A printer is the firmware's printer until parts are fitted.** A mod is what it is on a
  real machine: a part on a free pin, and lines in the printer's `printer.cfg` (between two
  marker comments, removable). There now: a NeoPixel strip (its colours are decoded from the
  pin's signal and shown), a second runout switch, an extra thermistor. Listed with the
  reason they are not there yet: CR-Touch on a printer not built for one, switch probes,
  Cartographer/Beacon, a USB camera.
- **Things one can do to a running printer** (the window's "At the printer" menu and panel):
  take the filament out, hold a fan, unplug a thermistor, break a heater, tilt or bow the
  bed. The firmware answers as it would: with the nozzle's thermistor unplugged the KE shows
  Creality's "key:2509 Sensor temperature exception". Also: pause and resume, restart, power
  off, screenshots, the printer's own web page.
- **Network:** Ethernet on the boards that have the socket (K1 Max, the default there), and
  as a choice on the K1, whose firmware loads the same driver; Wi-Fi on the Nebula Pad. The
  printer's own web page is put on a port of this computer.
- **Windows and macOS:** the window and the library are written for them (sockets as local
  ports on Windows), but nothing has been built or run there yet, and the emulators' shared
  files (`world`, the clock) still use Unix calls.

## What works (2026-11-28)

Tested with one image: Ender-3 V3 KE firmware 1.1.0.12 on the `nebula` machine.

- Creality's factory first-stage loader runs unchanged: clocks, memory set-up, eMMC, start of core 1.
- Creality's boot-logo program (`rtos`) runs on core 1 and its picture appears in the window.
- The firmware's boot animation plays: its 230 JPEG pictures are decoded by the emulated video
  unit ("helix"), as on the board.
- Creality's Linux 4.4.94 starts on both cores, mounts the root file system from the eMMC, formats
  and mounts the data partitions on first start, and loads its closed driver modules.
- Wi-Fi: its driver (Broadcom dhd) finds the emulated chip, loads its firmware into it and brings
  `wlan0` up. The network page lists one open network, "nocry-vm"; joining it (confirm the
  empty password) gives the pad an address from the emulator's network and real traffic passes
  both ways (see "Network").
- The firmware's start-up scripts run to the end and Creality's interface appears in the window
  (the first-start language page, about 95 seconds after power-on on a busy computer).
- Touch on the Nebula Pad (NS2009 on I2C4): the mouse is the finger, and the interface answers it.
- With the emulated KE mainboard attached (`run-machine.sh`), the firmware's Klipper finds its
  microcontroller, reports "Printer is ready", and the first-start self-check runs: it homes
  X, Y and Z, heats nozzle and bed, wipes the nozzle, measures the Z offset with the pressure
  sensor and goes on to bed levelling.

The `k1` machine (K1 firmware 1.3.3.5, an image made with `nocry restore --model "CR-K1"
--board CR4CU220812S12`): loader, boot-logo program, kernel and Creality's interface start;
the first-start language page appears and answers taps (Goodix GT9xx touch on I2C4). It then
shows "key:110" as long as its microcontrollers are missing. `./run-machine.sh <image>
<the image's printer.cfg> <its firmware folder>` adds them: Creality's firmware for the
mainboard's, the tool head's and the bed's chip, each in an emulator of its own, on one
simulated printer. Klipper reports "Printer is ready"; the self-check heats nozzle and bed
and passes both fan tests; X and Y home against the frame (CoreXY, the drivers' stall
signal), Z homes on the four load cells under the bed, and input shaping runs to its end
against a simulated accelerometer (it finds the simulated tool head's resonance). On a slower
computer, where Klipper on the emulated pad cannot keep up with that test, time can pass
slower for the whole printer while the accelerometer measures (`BUSY_SLOW=2`, or the
printer's settings in the manager; off unless asked for). Bed
levelling probes its 5 x 5 points and saves the mesh, and Creality's own sample Benchy from
the K1's image prints to its end at full speed (27 minutes with heating and calibration;
`VIEW=1` shows it in the K1's box, the bed going down). Not yet: Wi-Fi (the K1's chip is
not the Nebula Pad's).

Any printer: `run-machine.sh` starts a printer from its own Klipper configuration.
`tools/printer-desc.py` reads from it the chips, pins, motors, drivers, probes and fans,
`-M printer-boards,desc=<file>` simulates that, one emulator for each chip on the SoC's
UART the configuration names. KE and K1 run this way and nothing about them is written out
in the simulator. The CR-10 SE (two chips; image from `nocry fetch F003`) passes its whole
first-start self-check: heating, homing X and Y without end switches and Z with its CR-Touch
on the other chip, the Z offset from the pressure sensor behind its nozzle, a 7 x 7 bed
mesh, input shaping. While its CR-Touch probes, Klipper has 25 ms to pass each chip's
"still homing" on to the other; where the emulated SoC is too often late for that, time can
pass slower meanwhile (`PROBE_SLOW=3`, likewise off unless asked for).

On a busy host the emulators of one printer's chips drift apart, and Klipper ends a print
with an internal error; so each says how far behind it is, and time is slowed for the whole
printer by what the one furthest behind needs (`LAG_SLOW`). A K1 print that died within
half a minute of the host being loaded now prints on, a little slower. The tool
also describes the K1C, K1 Max and K1 Max SE; those have not been run.

Not there yet, in the order planned:

1. More printers from their descriptions: the K1C, K1 Max, Ender-5 Max; CoreXZ
   (Ender-3 V3) in simulator and view; the bed's size in the view.
2. Network for the K1 (its Wi-Fi chip), and Creality Print itself against an emulated printer.
3. Wi-Fi with a password (WPA), more than one network, losing the connection.
4. nocryboot, nocry-rtos and the rescue kernel (not run yet).
5. Backlight, sound; the video unit's H.264 encoder and the H.264 decoder next to it (camera, time-lapse).
6. USB (the controller is not modelled: no adb, no flash drives), and USB boot mode for `nocry` itself.
7. A front end with buttons (BOOT, power, "hold the screen"), snapshots, image management.

The serial console can be shared: `tools/serial-hub.py` (a read-only watch socket, an input socket, a transcript).

## How it is built

| File | What it models |
| --- | --- |
| `qemu/hw/mips/x2000.c` | the two boards; the boot ROM's job (load the loader from the eMMC, or wait in USB boot mode) |
| `qemu/hw/mips/x2000_soc.c` | CPM (clocks, power domains, reset), watchdog and the TCU counter, RTC, interrupt controller, core control unit (second core, mailboxes), system timer and per-core timers, GPIO, memory controller |
| `qemu/hw/mips/x2000_msc.c` | eMMC/SD host: QEMU's SDHCI plus what Ingenic's code relies on |
| `qemu/hw/mips/x2000_dpu.c` | display controller: layers, pixel formats, "frame done" events, the window |
| `qemu/hw/mips/x2000_touch.c` | the touch chips: the Nebula Pad's NS2009 and the K1's Goodix GT9xx, both on I2C4; the mouse is the finger |
| `qemu/hw/mips/x2000_vpu.c` | the video unit's JPEG decoder (baseline, 4:2:0), which the boot animation is played with |
| `qemu/hw/mips/x2000_wifi.c` | the Wi-Fi chip (BCM43430 on SDIO) at the level its drivers talk to it: one open network, "nocry-vm", bridged to the emulator's network backend |
| `qemu/hw/mips/x2000_eeprom.c` | the printer's configuration memory (BL24C16F on I2C2) |
| `qemu/hw/arm/gd32f303.c` | the printers' microcontrollers: GD32F303 (KE and K1 mainboards, K1 tool head) and GD32E230 (K1 bed) - clocks, GPIO, ADC, USART, timers |
| `qemu/hw/arm/printer_boards.c` | the simulated printer on a chip's pins, from a description file (`tools/printer-desc.py`): axes and end switches, stepper drivers' serial lines, heaters and thermistors, CR-Touch, the nozzle's strain gauge |
| `patches/` | the changes to QEMU's own files: build entries, the `XBurst2` CPU, position-independent translation for MIPS32, a translation-cache flush that does not stop the CPUs for 100 ms |

The `XBurst2` CPU is QEMU's MIPS32 release 5 core with a 64-bit FPU and MSA, plus what this
chip does differently, each found by running Creality's code:

- MSA instructions work whatever `Status.FR` says (the boot-logo program uses them with FR = 0);
- `wait` ends on a pending interrupt even with interrupts disabled (its idle loop relies on it);
- an interrupt is not taken between `ei` and the instruction after it (its interrupt exit is `ei; eret`);
- the second-level cache is described in `Config2` in Ingenic's layout (the program and the
  kernel both read it).
- `tlbinv`/`tlbinvf` exist (Creality's kernel empties the TLB with them without asking).

Its identification registers and cache sizes are as read from a Nebula Pad (`docs/board-cpu.txt`).
The chip's TLB has 288 entries (32 and a 256-entry FTLB); the model has 288 plain ones.

This CPU is translated position-independently (QEMU's `CF_PCREL`, added to the MIPS target
by the patch): a translated block serves its code at every virtual address the page is mapped
at. The firmware starts programs all the time, each with its libraries at new random
addresses, and without this QEMU's translation cache (1 GB) filled and was thrown away every
two minutes. `-global mips-cpu.pcrel=off` gives the old behaviour.

Register layouts come from Ingenic's GPL kernel and U-Boot sources and from the traces made for
nocry (`tools/rtos-analysis`, `tools/nocryboot-analysis` there). Where the hardware's behaviour
was inferred from what the software waits for, the source file says so.

## Network

The pad has no network hardware but its Wi-Fi chip, so that is the adapter: what the emulated
chip "receives over the air" is whatever network QEMU is given. Nothing given means QEMU's
built-in NAT (like VMware's NAT): the pad gets 10.0.2.15 by DHCP, reaches the internet through
the host, and is reached through forwarded ports. Any `-nic` option attaches to the chip:

    ./run.sh nebula,rotate=90 board.img -nic user,hostfwd=tcp:127.0.0.1:8080-:80    # the pad's web page on localhost:8080
    ./run.sh nebula,rotate=90 board.img -nic bridge,br=br0                          # on the LAN, like VMware's bridged mode
                                                                                    # (needs a bridge and QEMU's bridge helper)
    ./run.sh nebula,rotate=90 board.img -nic none                                   # no network behind "nocry-vm"

Ports can also be forwarded while it runs, in the monitor: `hostfwd_add tcp:127.0.0.1:8080-:80`.
Mind that a joined pad talks to Creality's servers as a real one does.

To have the pad on the LAN as a machine of its own, with its real ports, without making the
host's network card a bridge: a macvtap interface on top of the card (root for the set-up
only). The pad uses the MAC address stored in its image - `/info` on its web server, or the
"nvram mac" line of its console, tells it - and the interface must have the same one:

    sudo ip link add link eth0 name padtap0 address <the pad's MAC> type macvtap mode bridge
    sudo ip link set padtap0 up
    sudo chown $USER /dev/tap$(cat /sys/class/net/padtap0/ifindex)
    ./run-machine.sh board.img printer.cfg fw-folder -nic tap,fd=3,mac=<the pad's MAC> 3<>/dev/tap$(cat /sys/class/net/padtap0/ifindex)

The router then gives the pad an address, and other machines reach its web page (port 80) and
Creality Print can add it by that address. The host itself cannot talk to a macvtap guest
directly; for that add `sudo ip link add link eth0 name padmv0 type macvlan mode bridge`,
bring it up and `sudo ip route add <the pad's address>/32 dev padmv0`.

## Sending jobs without the touchscreen

`tools/creality-lan.py` speaks the protocol Creality Print uses on the local network (a
WebSocket on port 9999 and an upload on port 80; written down in
`docs/creality-lan-protocol.md`):

    tools/creality-lan.py <pad's address> status
    tools/creality-lan.py <pad's address> send part.gcode        # upload and print
    tools/creality-lan.py <pad's address> watch                  # progress, as it changes
    tools/creality-lan.py <pad's address> gcode 'G28'

It works the same against a real printer.

## The printer's mainboard

The Ender-3 V3 KE's mainboard (CR4NS200320C13) carries a GD32F303RET6 that runs Klipper's
microcontroller firmware and talks to the pad over a serial line. `qemu-system-arm -M printer-boards,desc=<file>`
is that chip running **Creality's own firmware binary**, unchanged: the file
`/usr/share/klipper/fw/F005/mcu0_*.bin` of the printer's image. Around it the board is simulated
at the level of its pins: step and direction pulses move axes that press end switches; heater pins
warm a nozzle and a bed whose thermistors the chip's ADC reads; the stepper drivers answer on
their one-wire serial lines; the CR-Touch takes its servo pulses and gives its signal; an HX711
reports the force on the nozzle when it is driven into the bed.

`run-machine.sh` starts the emulators and joins the serial lines (the pad's UART1, 230400 baud).
The mainboard's clock is the count of executed instructions held to real time
(`-icount shift=3,sleep=on,align=on`), 120.0 MHz as Klipper measures it. What passes on the line is
recorded (`tap.log` in the run directory); `tools/klipper-proto.py decode` prints it as Klipper
messages, and the same tool can talk to the mainboard without a pad. The simulated printer's
state is the machine's `state` property (QMP `qom-get /machine state` on `mcu-qmp.sock`):

    x=110.000 y=79.000 z=4.060 e=-10.001 hotend=181.6 bed=60.6 hotend_on=0 bed_on=1 x_stop=0 y_stop=0 touch=down gauge=87903

### Watching it print

![The simulated printer with a finished 3DBenchy on its bed](docs/printer-view.png)

*A 3DBenchy sliced with OrcaSlicer's Ender-3 V3 KE profile, sent to the emulated pad with
`tools/creality-lan.py` and printed by Creality's firmware on the emulated mainboard: 240
layers, 46 minutes.*

![The pad's own screen: the uploaded files and the print history](docs/pad-ui.png)

*Creality's interface on the emulated pad afterwards: the files sent over the network, and
the history - the finished Benchy, and above the test square the first attempt, which ended
after six minutes when the mainboard's emulator still lost serial bytes.*

    VIEW=1 ./run-machine.sh <eMMC image> <printer.cfg> <firmware folder>    # then open http://127.0.0.1:8125/

shows the printer in 3D in a browser (WebGL 2, nothing loaded from the network): the frame,
the bed sliding in Y, the head moving in X and Z, and the plastic as it is laid down - each
straight stretch a strand as high as its layer and as wide as the filament that went into
it, so too much or too little extrusion shows. Drag to turn, shift-drag to move, wheel to
zoom; buttons for the usual views, for the part alone, for colouring by height, and a slider
that takes layers off from the top. It is drawn from the step pulses the firmware gives the
motors, so it shows what the printer would do, not what the G-code asked for. The mainboard's
emulator reports the positions on its second serial port (`motion.sock` in the run directory,
250 lines a second while something moves: milliseconds, X, Y, Z, E, nozzle and bed
temperature); `tools/printer-view.py` draws them and can be attached and restarted at any
time. Tried with homing, bed levelling and a three-layer test square sent with
`tools/creality-lan.py`, which came out as three layers and exactly the file's 116.4 mm of
filament.

The first 12 KiB of the real chip's flash hold Creality's boot loader, which is not in the
printer's image; the model starts the application the way that loader does.

## Licence

GPL-2.0-or-later, as QEMU (`LICENSE`).
