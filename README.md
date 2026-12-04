# scribbler

An emulator for Klipper / Linux based 3D printers, for trying firmware without a printer:
Creality's own, NebulaOS, SimpleAF, nocryboot and nocry-rescue. Initially mostly Creality, but
expect that to change.

(Named after Tom Stanton's description of how a 3D printer works: it scribbles one layer, moves
up, and scribbles the next)

 Two families of boards are modelled, each as a QEMU machine:
 
- **Ingenic X2000E** (MIPS): the Nebula Pad and the K1 mainboards - Ender-3 V3 KE, CR-10 SE,
  K1, K1 Max, K1C, K1 SE.
- **Allwinner T113** (ARM): the Creality Hi, the Ender-3 V4, the K2, the K2 Pro, the K3 with
  its nozzle changer, the SPARKX i7 and the SPARKX i8 (on the i7's board, and on its own board,
  whose main controller is the T113's own RISC-V core).
- **Allwinner H616** (64-bit ARM): the Sovol SV08, a Klipper printer that is not Creality's.
- **Rockchip RK3562** (64-bit ARM): the Snapmaker U1 - so far its Linux board alone (boot, Wi-Fi,
  Moonraker and Fluidd); its screen and controller chips are not emulated yet.

A printer is more than its Linux board. Its microcontrollers are emulated too, each running
**Creality's own firmware binary**, and around them the machine is simulated at the level of
their pins: motors, end switches, heaters, fans, probes, accelerometers. So the firmware's
Klipper has a printer to drive: it homes, levels the bed, runs its self-check and prints.

The boards start the way the hardware does (the factory loader from the eMMC image on the
Ingenic boards; U-Boot and OP-TEE from Creality's update on the Allwinner one), and nothing in
the firmware is replaced or patched.

**State: early, and moving** - see "Printers" (its table is the current state, 2026-12-01)
and "Not tested" below it.

## Printers

| Printer | Board | Status | Seen |
| --- | --- | --- | --- |
| Ender-3 V3 KE (F005) | Ingenic X2000E, Nebula Pad | **works** (re-tested 2026-12-01) | the first-start self-check, a print to "Print complete", G-code over Creality's LAN protocol, Wi-Fi joined from the screen |
| CR-10 SE (F003) | Ingenic X2000E, Nebula Pad | works (re-tested 2026-12-01) | Wi-Fi, Klipper ready, heating over the LAN protocol, the whole first-start self-check (Z offset, 7 x 7 mesh, input shaping) - with the probe's slow-down set by hand (`probe_slow=3`); no print tried |
| K1 | Ingenic X2000E | works (re-tested 2026-12-01) | Wi-Fi joined from the screen (new: the chip's interrupt pin), G28 and heating over the LAN protocol, the whole first-start self-check, Creality's 7-minute test print to its end; input shaping only with time slowed by hand (`busy_slow=3`): at full speed it ended in "Move queue overflow" twice |
| K1 Max | Ingenic X2000E | works (2026-12-01) | G28 and heating over the LAN protocol on Ethernet, the whole first-start self-check (input shaping with `busy_slow=3`), Creality's sample Benchy (16 min) started from the screen to "Print complete" |
| K1C | Ingenic X2000E | partly: input shaping fails (first run 2026-12-01) | Klipper ready with all four controllers, the first-start pages, Auto Leveling, Creality's 7-minute test print to "Print complete"; input shaping ended in "Move queue overflow" at full speed and twice with `busy_slow=3` on a busy host |
| K1 SE | Ingenic X2000E | works, as the K1C (first run 2026-12-01) | Creality's update 1.3.3.46 on the 1.3.3.5 boot loader: Klipper ready with its three chips, the first-start pages and the self-check from the screen - heating, both fans passed; input shaping "Move queue overflow" (the K1C's known one) |
| K1C, K1 Max, K1 SE with **SimpleAF** (pellcorp's community firmware, Kalico) | Ingenic X2000E | **works** (2026-12-01) | installed as a user does: rooted from the screen, `git clone` and `installer.sh --install loadcells` on the printer (through our adb), a power cycle - SimpleAF's updater writes Kalico into all three chips through Creality's boot loader; Kalico ready, load cells calibrated, G28 on the load cells, probe accuracy, bed mesh, a test print (START_PRINT with heat soak and mesh, 10 layers, END_PRINT) to "complete" |
| K1C on Creality's CFS-C firmware line (X2000E build 1.1.0.27) | Ingenic X2000E | works | boots to Creality's interface (Linux 5.10, on the K1 package's boot loader); Klipper ready with the three chips; the first-start pages and the whole self-check from the screen (heating, both fans, input shaping, 7 x 7 levelling on the bed's four pressure sensors: "Self-Check Completed"); a two-layer test print by G-code to its end. With the CFS-C kit (`set cfs=on`: its USB-to-CAN adapter, box and cutter module, all in the emulator): the box and module found and addressed, four spools on the home page, a load, an unload with the module's cut, a two-colour test print. Not working: Creality's update check of the kit ("CFS-C upgrade failed", the devices' loaders are not emulated) |
| **Creality Hi (F018)** | **Allwinner T113** | **works** | first start, Wi-Fi, the whole self-check except the camera; a CFS box fitted: load, change, unload, a two-colour job |
| **Ender-3 V4 (F009)** | **Allwinner T113 (the Hi's mainboard)** | **works** | interface, Wi-Fi, three controller chips, Klipper ready, the first-start pages and the whole self-check except the camera, Creality's sample "Wheel logo" to "Print complete" |
| **K2 (F021)** | **Allwinner T113** | **works** | the 480 x 800 interface, Wi-Fi, Klipper ready, the whole first-start self-check; a CFS box: load and unload |
| K2 Pro (F012) | Allwinner T113 (the K2's firmware) | works, nearly | the self-check to its end in one run with the cutter's lever misplaced; the cutter item passed after that was put right, in a run not taken to the end |
| K2 Plus (F008) | Allwinner T113 | not started | its screen and belt-tension modules are there; missing are its Broadcom Wi-Fi chip on this board and closed-loop Z motors |
| **K3 (F039)** | **Allwinner T113** | **works** | boots from NAND, Wi-Fi, both controller chips on Creality's firmware, homing, nozzle changes, the first-start self-check to the home screen (not every item read), its CFS nano feed unit (as a model, or as its own firmware in an emulated chip) and spool tags, Creality's four-colour Benchy to "Print completed" |
| **SPARKX i7 (F022)** | **Allwinner T113-S4** | **works** | 640 x 480 interface, Wi-Fi, LED strip and CAN controllers, three controller chips, Klipper ready, the first-start pages and the whole self-check; a CFS nano and a CFS lite on its CAN bus |
| SPARKX i8 (F030), on the i7's board | Allwinner T113-S4 | works, with Creality's own limit | the i7's firmware with the i8's identity: Klipper ready, the four-way selector, the first-start pages and the self-check except cutter calibration (Creality's configuration asks for a position between -25 and -35 and tests min <= x <= max: nothing passes), a print to completion |
| SPARKX i8 (F030), on its own board | Allwinner T113-i + its RISC-V core | partly | boots from NAND to its interface, our adb in its UBIFS overlay; Klipper ready with Creality's controller firmware on the emulated RISC-V core; nothing yet drives that core's pins (no homing, bed heating or print) |
| mBox (F038) | Allwinner T113 | not started | its storage (SPI-NAND, UBIFS - the launcher reads and writes it now) and its Wi-Fi chip are there, from the K3; the board itself is not set up |
| Ender-3 V3 Mega (F027) | Allwinner T113 (the Hi's mainboard) | blocked | its update carries no firmware for its controller chips |
| **Sovol SV08** | **Allwinner H616 (64-bit)** | **works** | Sovol's own image and chip firmware: Klipper on both STM32F103 chips over USB, gantry levelling, Z offset, bed mesh, Sovol's Benchy printed to the end twice, the knob LCD with its knob in the window, the optional HDMI touch screen (a framebuffer stands in for the display engine) |
| Snapmaker U1 | Rockchip RK3562 (64-bit) | the Linux board only (2026-12-03) | made from Snapmaker's own update file (fetched and checked, or supplied): its kernel boots to the firmware's root shell on the console, Wi-Fi (AP6212) joins "scribbler" by itself, Fluidd and Moonraker answer on the printer's ports. Not yet: the screen (the window says so), the five controller chips - Klipper reports "mcu 'mcu': Unable to connect" - camera, spool tags |
| Ender-3 V3 Neo, K1 Max 2025, K1C 2025 | Ingenic X2600 | not modelled | their kernel and Creality's own programs are encrypted with a key the printer holds (HANDOFF, "K1C 2025") |

Which printers are Allwinner was read from Creality's public firmware catalogue and from the
packages themselves (2026-11-29), and what each needs from its device tree and its Klipper
configuration. Those marked "not started" have not been run. Not Allwinner, and not Ingenic X2000E either: the
Ender-3 V3 Neo and the "2025" K1 Max and K1C are Ingenic X2600, which is not modelled: their
kernel and Creality's own programs (the interface among them) are shipped encrypted with a key
the printer holds, so they cannot be run as shipped (HANDOFF, "K1C 2025"). The
K2 SE's update is a password-protected archive and was not looked into.

All of them are in the launcher's list (below); it shows only the printers seen to work
unless "Show untested printers" is ticked, and for those it cannot run yet it says why.

### Not tested

- **macOS and Windows.** Built and run on Linux; on macOS (Apple silicon, macOS 26) built
  from source and tried on 2026-12-02: the launcher, and an Ender-3 V3 KE, a CR-10 SE, a K1
  and a K1C on the CFS-C line made from fetched firmware and started to their login prompt,
  each with Creality's boot loader and with nocryboot. Nothing was done on their screens
  there, nothing printed, and the packaged disk image was not tried again after its fix.
  Nobody has run a printer on Windows. Not looked at on either system: the terminal tabs,
  the Files tab, the USB and CAN links between emulators, the shared slow clock.
- **Against real hardware.** The emulated filament units (CFS, CFS nano, CFS lite, the K3's tag
  board) answer the printers' own unmodified software, but none has been compared with a real
  unit; their mechanics (lengths, speeds, the cam) are partly assumed. The adb daemon nocry-adbd
  is tested against the stock adb client on TCP and in emulated printers; its USB side has not
  run on a real board yet.
- **The Ingenic printers** were re-tested on 2026-12-01 (see the table and HANDOFF, "The
  Ingenic printers re-tested"); prints from the K1 family's screens and over the LAN protocol,
  not a long print on the K1C or CR-10 SE.
  Their development services (Shell, adb, Files) were seen on a KE, a K1 and a CR-10 SE
  only; the K1 Max and K1C have the K1's board and firmware and were not tried.
- **Timing on a busy computer.** The emulators keep real time with room to spare on a quiet
  computer for most printers; some (the K1 family's input shaping, homing across two chips on
  the i8 and the CR-10 SE, the SV08's probing) run close to the edge. Since 2026-12-01 time
  slows by itself for them, as far as it takes (at most 20 times): the emulators see a
  controller chip (or the i8 board's RISC-V core) falling behind, the board's processors busy,
  and a deadline of Klipper's coming near on a chip's line; no printer has a fixed slow-down
  any more. Seen with nothing set: the K1's and the K1 Max's input shaping to their
  recommendations; the SV08's homing, gantry levelling, mesh and a short print; the CR-10 SE's
  whole self-check (one run of three; the first two failed, see HANDOFF); a K3's start and
  its homings by the knock, also with the computer deliberately loaded; the i8's X homing 10
  of 10. Not good enough yet: the i8's homing with the computer loaded on purpose (fourteen
  busy programs: 1 of 10), and the K1C's input shaping, which overflows its chip's move queue
  whatever the timing (see HANDOFF).
- **Listed and never started:** the K2 Plus and the mBox. **Cameras** are not emulated on any
  printer (their self-check items fail).

## The launcher

![The launcher: the printers on the left, the chosen one's pages on the right](docs/launcher.png)

    ./build.sh                                   # the emulators: fetches QEMU 11.1.3, adds the machines, builds
    (cd host && cargo build --release)           # the library and the command line
    cmake -S gui -B gui/build -DCMAKE_BUILD_TYPE=Release && cmake --build gui/build -j
    gui/build/scribbler-gui                       # --show PRINTER: with that printer's window; --start PRINTER: switched on, too
                                                 # (macOS: gui/build/scribbler.app/Contents/MacOS/scribbler)

There is no release to download yet. `.github/workflows/release.yml` builds an AppImage, a
Windows folder and a macOS disk image when it is run; until one is published, build as above.

**Firmware and boot loader of a new printer.** Creality's firmware is fetched when a printer
is made (the version each model was tried with, where there is more than one line). A printer
Creality keeps several firmware lines for - the K1C and the K1 Max: the K1 family's first line
(1.3) and the CFS-C line (1.1.0.27, Linux 5.10) - offers them under "Firmware" in the New
printer dialog; on the command line each line is a model of its own (`scribbler models`).
The Ingenic printers (the Nebula Pad's and the K1's families) are updated by files that
carry neither partition table nor boot loader: both come from a factory package (`.ingenic`)
of the family - one in the firmware folder, or else the family's exemplar (the Ender-3 V3 KE's,
the K1's), fetched once from Creality's releases on GitHub and checked. "Boot loader" chooses
what starts the firmware: Creality's from that package (the default), or
[nocryboot](https://github.com/destinal/nocry), the nocry project's open loader, fetched from
that project's newest release and put where the chip's boot ROM looks (`create ... boot=nocryboot`).

A program for the printers, as VirtualBox has for its machines: make one from its firmware
(Ender-3 V3 KE, CR-10 SE, K1, K1 Max, the Hi, K2 and K2 Pro; others are listed as untested
or not yet possible), start it, and it
gets a window of its own with its screen (the mouse is the finger), the machine in 3D with
the plastic it lays (or flat, from above), and what one can do to it while it runs. The 3D
view draws each model as itself, at its real proportions, from a description in
`gui/looks.json` (frame, base, screen, spool holders, tool head, a filament box where one is
fitted; the enclosed K1, K2 and K3 families without their panels, doors and lids, so that the
printing inside stays in sight); what moves - head, bed or gantry, a nozzle changer's hot
ends, the i8's selector - follows the simulated machine. Qt Widgets on
a Rust library, as [nocry](https://github.com/destinal/nocry)'s window is built: `host/core`
knows the printers, `host/ffi` is its C interface, `gui/` the window. Needs Qt 6, CMake,
cargo and the emulators (`build.sh`). A printer's ext4 storage is read and changed by the
library's own code (`host/ext4fs`, a crate of its own); e2fsprogs is only used by the tests,
where it is installed. `gui/build/scribbler-gui --selftest out.png [printer [tab]]` and
`--selftest-window printer out.png` save pictures of the windows and exit (they work with
`QT_QPA_PLATFORM=offscreen`).

`host/target/release/scribbler` is the same from the command line (`scribbler help`); its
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
- **A terminal on the board's serial ports.** The middle of a printer's window has tabs:
  **Screen**, **Console** (the board's Linux serial console: what it says as it starts, and
  its login prompt) and, on a printer made with `shell=on` (the Hi, K2 and SPARKX i7's board,
  the SV08, the Ingenic printers' Nebula Pad - ttyS5 - and K1 board - ttyS3), **Shell** - a
  root shell of our own on the board's spare UART. They are real
  terminals: colours, full-screen programs (`vi`, `top`), scrollback (wheel, scroll bar,
  Shift+PageUp), marking with the mouse, Ctrl+Shift+C / Ctrl+Shift+V, Shift+Insert. A serial
  line is not told the window's size; the right-click menu's "Tell the far end this size"
  types `stty rows R cols C` when asked. With the printer off, a tab shows the end of the
  last log, greyed. `scribbler console ID [shell]` is the same port in one's own terminal
  (Ctrl-] leaves). The emulator serves one terminal at a time on a port: the window takes a
  port when its tab is first opened and keeps it until it is closed, and whoever comes second
  is told who has it. Printers started before this was there get it at their next start.
  A printer made with **developer access** - the "Developer access (adb and a root shell)"
  box of the New printer dialog (off unless ticked; the launcher's Preferences keep the last
  choice), or `create NAME MODEL adb=on shell=on` - has our adb service and that Shell. It
  can only be chosen when the printer is made. The box is greyed, with the reason, for a
  model that cannot have it, and says what it changes besides: on the Snapmaker U1 it turns
  on Snapmaker's debug mode (an IP address and a status line on the screen, and changes to
  the system persist); on the Wi-Fi printers adb comes over the serial line at once, and
  over the network once Wi-Fi is joined.
  A printer made with the adb service (`create ... adb=on`: the Hi, K2, SPARKX i7's board,
  the K3, which has no Shell, and the Ingenic printers - Ender-3 V3 KE, CR-10 SE, K1, K1 Max,
  K1C) also has an **adb** tab: a shell through that service in
  the same terminal, connected only when its "Connect" is pressed. The launcher speaks adb's
  protocol itself - no adb program is needed - and one's own `adb connect 127.0.0.1:PORT`
  works beside it. `scribbler adb ID` is that shell in one's own terminal, `scribbler adb ID
  COMMAND` a command's output, its errors on standard error and its exit status as
  `scribbler`'s. The shell is told the window's size, and again whenever it changes.
  The daemon put on the printer is nocry-adbd, from the [nocry](https://github.com/destinal/nocry)
  repository's `tools/adbd` (MIT). The release packages carry it for each of the printers'
  processors - `tools/nocry-adbd-arm`, `-mipsel` and `-aarch64` beside the programs (in the
  macOS bundle `Contents/Resources/tools`), with `nocry-adbd.txt` naming the nocry commit
  and the zig they were built with, and the licences - and `adb=on` takes the one for the
  model: nothing to build, no file to name. `scribbler where --tools` lists the ones it
  would use and where it looks. The services are put into a printer's storage by the library
  itself, on Windows as elsewhere.
  The alternative is a build of one's own, named as `adb=FILE` (or `$SCRIBBLER_ADBD`), or put
  into `<work>/tools/` under those names, where a build from source looks:
  `tools/hi/build-adbd.sh [NOCRY/tools/adbd] OUT` for the printers' ARM, `--mips` for the
  Ingenic printers, `--aarch64` for the SV08 and the U1 (it needs
  [zig](https://ziglang.org/download/), on Linux, macOS and Windows alike; the script says
  what to type on Windows); `tools/package-adbd.sh COMMIT OUT` builds all three from a commit
  of nocry, as the release workflow does. `create` refuses a daemon built for another kind. It has
  no password or key: whoever reaches the port is root on the printer, which is why it
  listens only on the emulator's private network.
  On the Ingenic printers the emulator has no USB, so adb goes over the printer's own
  network: with Ethernet (`set ID network=ethernet`, on the K1 family) from about 20 s after
  the start; with Wi-Fi only once the printer has joined the network "scribbler-open" (or "scribbler") on its
  screen (in the first-start pages, or later in its settings: it rejoins by itself after
  that); with no network not at all (the adb tab says which). Their daemon and its start-up
  script go into the system's overlay partition (rootfs_data) when the printer is made; a
  factory reset from the printer's screen removes them. The K1C on Creality's CFS-C line
  has no place for them (its system is inside its kernel); its console already has a root
  shell of Creality's (the Console tab).
  Printers made before 2026-12 have android-tools' old adbd and keep it until they are made
  again: no window size, no exit status, and file copies at about a sixth of the speed. It
  can be replaced in place while such a printer runs - with the script's build in a file
  named `nocry-adbd`: `scribbler push ID nocry-adbd /tmp`, then
  `scribbler adb ID 'chmod 755 /tmp/nocry-adbd && mv /tmp/nocry-adbd /usr/bin/nocry-adbd'`
  (on a K3 made with `adb_via=stick`: push it to `/mnt/exUDISK/.test` instead, its USB stick), then switch the printer
  off and on; the script's build listens on port 5555 by itself when the old service starts
  it without options.
  A tab has one shell: when it is left with `exit` the tab says so and "New shell" starts
  another below a line (the old screen stays readable); "New shell tab" opens one more shell
  at the same time in a tab of its own ("adb 2", ...), on the same connection.
  Such a printer also has a **Files** tab: this computer's files on the left, the printer's
  on the right (path bars, "Places" with the printer's G-code, configuration and log
  folders, hidden files, sortable columns), on that same connection. Upload and Download copy
  what is marked - folders with all in them - as do drags between the two sides and files
  dropped on the printer's side from the desktop's file manager; New folder, Rename, Delete
  (it counts first and asks) and Copy path work on the printer's side. Copies are listed
  below with their progress and can be cancelled; what was not copied stays in the list with
  the printer's own words ("Read-only file system"). A file that is there already is asked
  about: replace, skip, the same for all, or stop. From a terminal: `scribbler ls ID [PATH]`,
  `push ID LOCAL... FOLDER`, `pull ID REMOTE... FOLDER` (`-n` leaves files that are there),
  `rm`, `mv`, `mkdir`. What to know: copies go at about 2-3 MiB a second through the
  emulated USB network adapter (20 MiB in 7-12 s; on the Ingenic printers through their own
  network, 5 MiB in 1-4 s; about a sixth of that with the old daemon
  of printers made before 2026-12); an upload replaces a file in place, so cancelling in the
  middle of replacing one leaves neither the old nor the new whole (a download is written
  beside its place and moved there whole); a link to a file is copied as the file, links to
  folders are not followed. With the old daemon also: uploaded files end up writable by
  everybody, sizes of 4 GiB or more are shown wrong and such files are not sent. Dragging
  from the printer's side out to the desktop is not offered (Download into the folder shown
  instead).
- **Closing the launcher:** with printers running it asks. "Close, keep them running" ends
  the launcher and leaves the printers as they are; the next launcher lists them as running
  and can show, stop and talk to them. "Power all off and close" switches them off first.
  A launcher that crashes or is killed takes the printers it started with it (they are tied
  to it until it is closed properly), so no emulators are left behind unasked; printers
  started with `scribbler start` from a terminal are tied to nothing. There is one launcher
  for a place of printers (`$SCRIBBLER_WORK`, see `scribbler where`): starting it again brings
  the open one to the front, and says so in a dialog if the open one is another build or
  does not answer. `scribbler-gui --show ID` / `--start ID` from a script are handed to the
  open launcher; status 3 and a line on standard error if it does not answer.
- **Network:** Ethernet on the boards that have the socket (K1 Max, the default there), and
  as a choice on the K1, whose firmware loads the same driver; Wi-Fi on the Nebula Pad. The
  printer's own web page is put on a port of this computer.
- **Windows and macOS:** the window, the library and the emulators are written for them
  (sockets as local ports on Windows, the emulators' shared files through one portable
  helper), and `.github/workflows/release.yml` builds an AppImage, a Windows folder and a
  macOS disk image. Beyond that workflow's smoke test nothing has been run there. (Mods,
  uploads, developer access and reading a switched-off printer's storage no longer need
  `debugfs`, which Windows never had: `host/ext4fs`.)
- **A printer that is slow on Windows:** `scribbler timing --emulators` (about half a minute, no
  firmware needed) prints how exact the computer's waits are, what a message between two
  emulators costs, and how two chips' emulators keep time at rest; send that table with a
  report, and what the window's status bar says while it is slow ("keeping chips in sync",
  "printer's computer busy", ...). On Windows the emulators, the printer's process and the
  window ask for a 1 ms clock tick, wait on high-resolution timers and decline Windows 11's
  throttling of programs without a visible window - written from the code: nobody has yet
  measured it on a person's Windows PC (the release workflow prints the same table on
  GitHub's machines). **On macOS** a program's waits are put off by a share of the time asked
  that goes by who started it, and the emulators' main loop waited in whole milliseconds; a
  printer's emulators slowed the printer's time for it. Measured on GitHub's macOS machine
  (two chips at rest, their clocks against real time): started by the application 0.84 before
  and 1.00 now; started from a launchd job's shell 0.09 before (11 times slow) and 1.00 now. The
  emulators now wait on timers that macOS does not put off (`SCRIBBLER_MAC_TIMING`: letters for
  the parts, `wr` unless set, `0` for none; see `qemu/hw/misc/scribbler_darwin.h`). Nobody
  has yet measured a person's Mac: the table has a row for every part, and Help > "Measure
  this computer's timing" in the window measures as the window starts a printer - which is
  not as a terminal starts it. Send both tables with a report. If the antivirus scans the
  printers' folder (`scribbler where`) as the emulators write to it, excluding that folder
  from real-time scanning is worth a try: a printer's `disk.img` is written all the time.

## USB sticks

A printer's USB socket takes sticks that are files or folders of this computer, while it runs
(the firmware sees a stick being put in: Creality's screens list it under "USB drive") or
for its next start. In the printer's window: the **USB** page. On the command line:

    scribbler usb ID                               what is plugged in
    scribbler usb ID plug FILE|FOLDER [ro] [name=LABEL] [size=SIZE] [wait]
    scribbler usb ID new SIZE [name=LABEL]         a blank FAT32 stick, kept in the printer's folder
    scribbler usb ID unplug SLOT|NAME|PATH

Sticks are remembered with the printer until they are unplugged, and are in `status`.

- **A file** is a stick's image, used as it is (raw). With `ro` the file stays untouched: the
  printer can write, and what it wrote is forgotten when the stick comes out. A file that
  another printer has plugged in is refused.
- **A folder** becomes a FAT32 stick made by this program (one partition, long file names;
  no other tool is needed), as large as the folder plus 1 GiB, or `size=`. FAT32 cannot hold
  a file of 4 GiB or more: such a file is left out, and that is said, as is a name FAT cannot
  hold. The stick is made anew from the folder at every plugging in and every start.
- **Copying back.** When a folder's stick is unplugged, or the printer is switched off, what
  the printer wrote goes back into the folder (not with `ro`). The printer's Linux is first
  asked to unmount the stick - through our adb, on a printer made with it; without adb the
  stick is taken out as it is. FAT has no journal, so nothing can be replayed: the stick's
  file system is checked as it is, and if it is not consistent **nothing is copied**, the
  image is kept (`usb/SLOT-kept.img` in the printer's folder) and `unplug` ends with status 2.
  Otherwise: files that are new on the stick are copied into the folder; files the printer
  changed replace the folder's, where the folder's are still as they were when the stick was
  made; where both changed, the printer's is put beside the folder's as
  `NAME (from the printer).EXT`. **Nothing in the folder is ever deleted** - a file the
  printer deleted stays. Names from the stick that are no plain file names here are left on it.
- **Where it goes:** each board's socket for a stick (`boards.json`, "usb"), beside the chips
  that are on USB (the U1's heads, the SV08's) and the development stick, which keep their
  own ports. The K1 family's and the Nebula Pad's boards get their USB controller
  (`usb=on`) at every start for this.
- exFAT sticks are not made here; an exFAT image of your own can be plugged in as a file.

### This computer's own USB devices

A real device of this computer - a stick, a camera, a serial adapter - can be given to a
running printer: the emulator (QEMU's usb-host, through libusb, which the packages carry)
takes it over, and this computer does not have it until it is unplugged from the printer or
the printer stops. Never by itself, and at the next start only with `keep`.

    scribbler usb ID pc                            this computer's devices, and whether each can be given
    scribbler usb ID plug pc:154b:1006 [keep]      by vendor:product, or by place: pc:BUS.PORT (pc:2.8)
    scribbler usb ID unplug pc1

In the window: the USB page's second list. Refused unless `--force` (command line only):
keyboards and mice, hubs, a disk with something mounted (the mounts are named) or that the
system runs from, a network adapter that is up. What each system allows:

- **Linux:** you need permission on the device's node (`/dev/bus/usb/BBB/DDD`). For a device
  you have none on, **Allow access…** in the window (or `scribbler usb ID allow pc:154b:1006
  [always]`) asks for the administrator's password with your desktop's own dialog (polkit's
  `pkexec`, as KDE or GNOME ask) and gives it to you - "This time": an ACL for you on that node
  until the device is unplugged (`setfacl -m u:UID:rw /dev/bus/usb/BBB/DDD`); "Always for this
  device": a udev rule for its vendor:product (`TAG+="uaccess"`) appended to
  `/etc/udev/rules.d/70-scribbler-usb.rules` under a line of ours, then `udevadm control
  --reload` and `udevadm trigger` for that device, so no unplugging is needed. Each command is
  its own `pkexec`, so "Always" may ask up to three times; the dialog says "Authentication is
  required to run a program as another user" with the command in its details. `usb ID allowed`
  lists what it allowed, `usb ID forget 154b:1006` (or "Always allowed…" in the window) takes
  only its own lines out again. Only argument vectors built from numbers reach these commands,
  never a device's own name; keyboards, mice, hubs and the system's disk are refused before
  anything is asked. Without pkexec or a password dialog (a bare window manager, a container),
  the commands to run as root are shown instead; a closed dialog changes nothing. The kernel's
  own driver gets a device back after the printer.
- **Windows:** libusb can take a device only where the **WinUSB** driver is on it. Put it
  there with [Zadig](https://zadig.akeo.ie) for that one device; Windows' own driver then no
  longer has it (a disk is no disk in Windows any more) until you remove the device with its
  driver in the Device Manager and plug it in again. The list says which driver each device has.
- **macOS:** storage, keyboards, mice and some cameras are not let go of without root; giving
  one of those to a printer fails, with the emulator's words. Other devices work as on Linux.

A real device answers in real time; a printer that runs slowed ("x slower" in the status
bar) does not, so a device with tight timing may misbehave then. Written from the code and
proven on Linux with a USB stick; Windows and macOS are unproven.

## Adapters and filament units on any printer

A printer here can be given hardware its maker never sold it with: a **USB-to-RS-485 adapter**
in its USB socket, and a **Creality CFS** filament box on that adapter's line - on any model.
This is for people who write the software for such a combination: scribbler provides the
hardware (the adapter as the printer's kernel sees a real one, the box answering on the bus);
the program on the printer that speaks to the box is yours.

    scribbler attach ID                            what is plugged in, and what the printer's Linux made of it
    scribbler attach ID usb-rs485 [chip=ch340|cdc-acm|ft232r|cp2102] [name=NAME]
    scribbler attach ID cfs [to=NAME] [kind=model|firmware] [slots=A=pla/FF0000/80,B=none]
    scribbler attach ID usb-can [name=NAME] [bitrate=500000]
    scribbler attach ID can-connector              the U1's own CAN connector as a bus
    scribbler attach ID klipper-toolhead [to=BUS]  a Klipper toolhead board on a CAN bus
    scribbler can ID BUS send 123#DEADBEEF | dump | bitrate N
    scribbler detach ID NAME                       an adapter (with its units) or one unit
    scribbler attach --list                        adapters, chips, units, each printer family's kernel drivers

- **The adapter** is one of the chips real adapters are built with, with its USB identity and
  its vendor's protocol: CH340 (1a86:7523), CDC ACM (1a86:55d3), FT232R (0403:6001), CP2102
  (10c4:ea60). Plugged into a running printer its kernel sees the cable at once; else at the
  next start. Without `chip=` it is the first chip the printer's kernel has a driver for; a chip
  it has none for is refused with what it has (`force` plugs it in all the same):

  | Printers | Kernel | Drivers for adapters |
  |---|---|---|
  | K1, K1C, K1 Max, K1 SE (stock) | Linux 4.4.94 | ch341, cdc_acm |
  | K1C / K1 Max on the CFS-C firmware | Linux 5.10.186 | cdc_acm (no ch341) |
  | Hi, K2, K3, Ender-3 V4, SPARKX (T113) | Linux 5.4.61 | ch341 (no cdc_acm) |
  | Sovol SV08 | Linux 5.16.17 | ch341, cdc_acm, ftdi_sio, cp210x (modules) |
  | Snapmaker U1 | Linux 6.1.99 | ch341, cdc_acm, ftdi_sio, cp210x |

- **The box** is `kind=model` (our model of a CFS answers the bus; attached to a running
  printer at once - the adapter is pulled and put back) or `kind=firmware` (Creality's own box
  program in an emulated chip, from the next start; the program is taken from a Creality Hi's
  or K2's firmware package unpacked on this computer - make such a printer once). Up to four on
  one line. A CFS has no address switch: whoever speaks to the boxes hands out addresses.
- **The person at the box**: boxes are numbered after the printer's own, so
  `scribbler control ID cfs1a=out|in|empty|jam|ok`, `cfs1=off|on` and the `"cfs"` of
  `scribbler status ID` work as for a Hi's box.
- **Watching the bus**: every byte on the line, with the machine's time and its direction
  (`>` from the printer, `<` to it), is in `run/NAME.tap` in the printer's folder; a firmware
  box's own console is `run/aboxN-console.log`.
- **Filament**: an attached box runs electrically only - motors, switches, tags, its own
  state. It is not joined to the simulated machine: what it feeds reaches no tool head, on any
  printer (a printer's own boxes, `cfs=`, are joined). `attach` says so.
- **In the window**: the USB page, under the sticks - "Add adapter…" (the chips this
  printer's kernel drives first), "Plug in a unit…" on the chosen adapter, "Remove", and the
  device the printer's Linux made of each adapter. An attached box's slots and spools are in
  "At the printer", as a built-in box's.

### A worked example: a CFS on a Snapmaker U1

    scribbler attach u1 usb-rs485          # rs485a: a CH340, the U1's kernel has ch341
    scribbler attach u1 cfs                # cfsa: box 1, our model of it
    scribbler start u1
    scribbler attach u1                    # ... the printer's Linux: /dev/ttyUSB0

The U1's kernel says `ch341-uart converter now attached to ttyUSB0`, and
`/dev/serial/by-id/usb-1a86_USB_Serial-if00-port0` is there. A frame on the line is `f7`, an
address, the length of what follows, a flag, a command, data, and a CRC-8 (polynomial 7) from
the length on. This asks every filament box (class `fe`) "who is there" (`a1`) and prints the
answer - on the printer, for instance through `scribbler push u1 who.py /tmp/` and
`scribbler adb u1 'python3 /tmp/who.py'`:

```python
import os, termios, time
fd = os.open("/dev/ttyUSB0", os.O_RDWR | os.O_NOCTTY)
a = termios.tcgetattr(fd)
a[0] = a[1] = a[3] = 0; a[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
a[4] = a[5] = termios.B230400; a[6][termios.VMIN] = 0; a[6][termios.VTIME] = 5
termios.tcsetattr(fd, termios.TCSANOW, a)
os.write(fd, bytes.fromhex("f7fe0500a1fefef8"))   # "who is there?" to the class of filament boxes
time.sleep(1)
print("reply:", os.read(fd, 64).hex() or "(nothing)")
```

    reply: f7fe1100a1010043465341000000000000000a11

That is the box: kind 01, mode 00 (its program runs), and the twelve bytes of its chip's
number. The same exchange in `run/rs485a.tap`:

    126.153464 > f7 fe 05 00 a1 fe fe f8
    126.965054 < f7 fe 11 00 a1 01 00 43 46 53 41 00 00 00 00 00 00 00 0a 11

The line runs at 230400 baud; at another rate nothing passes, as on a real line. The snippet
is here to show the box is alive, not as a driver.

### CAN: a USB-CAN adapter, the U1's CAN connector, a Klipper toolhead board

- **The adapter** (`usb-can`) is a candleLight - USB 1d50:606f, what Linux's `gs_usb` binds to
  (written from the protocol, no driver or firmware code in it). Classic CAN: 11- and 29-bit
  identifiers, remote frames, 0-8 bytes; no CAN FD (the 5.10 and 5.16 kernels' gs_usb has none).
  The printer's Linux makes a CAN interface of it (`canN`; `attach ID` says which, and which
  interface is the printer's own). Kernels with gs_usb: the U1 (6.1.99), the SV08 (5.16.17, a
  module) and the K1 CFS-C line (5.10.186); the stock K1 family (4.4.94) and the T113 printers
  (5.4.61) have no CAN at all and are refused with that reason.
- **The bus** behind it runs at `bitrate=` (500000). On it: **scribbler's test peer**, which
  acknowledges every frame (as a listening node does) and sends what `scribbler can ID BUS send
  123#DEADBEEF` gives it (cansend's words; `12345678#00` extended, `123#R` remote), and the
  units. `scribbler can ID BUS dump` prints the bus as candump does, with who sent each frame;
  `run/BUS.tap` is the same as text. While the printer's interface is at **another bit rate**
  than the bus nothing passes: its frames are not acknowledged (error frames come back, the
  interface goes ERROR-WARNING, then ERROR-PASSIVE) and it receives nothing; `attach ID` says
  "NOTHING PASSES: the printer's adapter is at 1000000 bit/s, the bus at 500000".
  `scribbler can ID BUS bitrate N` changes the bus's rate. Plugged into a running printer the
  kernel sees it at once, as the RS-485 adapter.
- **The U1's CAN connector** (`can-connector`) is its main chip's CAN controller, which
  Snapmaker's firmware bridges to the U1's own `can0` (gs_usb, usb 2-1): a unit attached
  `to=can-connector` is on the wire behind can0. The main chip's filter is its firmware's own,
  so can0 only shows what Klipper's bridge lets through. From the next start.
- **The Klipper toolhead board** (`klipper-toolhead`) is an emulated STM32F103 running upstream
  Klipper built for CAN (PB8/PB9) at the bus's rate, with a heater on PA1, a 100k thermistor
  (EPCOS 100K B57560G104F) on PA0 and a fan on PA8 - a hot end of its own, not the printer's.
  `attach ID` gives its `canbus_uuid`. Klipper is not in this repository:
  `tools/build-klipper-can.sh 500000` (or `1000000`) fetches it at a fixed commit (v0.13.0) and
  builds it once with an `arm-none-eabi-gcc`. Up to four; each starts with the printer.

### A worked example: a USB-CAN adapter on a Snapmaker U1

    scribbler attach u1 usb-can                    # cana: a candleLight, the bus at 500000 bit/s
    scribbler attach u1 klipper-toolhead to=cana   # toolhead1, canbus_uuid ef7fc2b7df54
    scribbler start u1
    scribbler attach u1                            # cana ... the printer's Linux: can1
                                                   # the printer's own CAN interface: can0 (the main chip)
    scribbler adb u1 'ip link set can1 up type can bitrate 500000'

This asks every Klipper node that has no id yet "who are you?" (Klipper's admin identifier
3F0, command 00) and prints what comes back - on the printer, through `scribbler push u1
who.py /tmp/` and `scribbler adb u1 'python3 /tmp/who.py can1'`:

```python
import socket, struct, sys
s = socket.socket(socket.AF_CAN, socket.SOCK_RAW, socket.CAN_RAW)
s.bind((sys.argv[1] if len(sys.argv) > 1 else "can1",))
s.settimeout(1)
s.send(struct.pack("<IB3x8s", 0x3F0, 1, b"\x00"))   # Klipper's admin id: "nodes without an id, who are you?"
try:
    while True:
        can_id, n, data = struct.unpack("<IB3x8s", s.recv(16))
        print("%03X#%s" % (can_id & 0x1FFFFFFF, data[:n].hex().upper()))
except socket.timeout:
    pass
```

    3F1#20EF7FC2B7DF5401

That is the board: 20 "I need an id", its uuid ef7fc2b7df54, 01 Klipper. In `scribbler can u1
cana dump`:

    (90.206397)  cana       3F0   [1]  00   (printer)
    (90.206967)  cana       3F1   [8]  20 EF 7F C2 B7 DF 54 01   (toolhead1)

The snippet shows the bus is alive; it is not a driver.

### A worked example: a Klipper toolhead board on a U1's CAN connector

    scribbler attach u1 klipper-toolhead to=can-connector
    scribbler start u1
    scribbler adb u1 '/home/lava/bin/enable_can0.sh'          # or: ip link set can0 up type can bitrate 500000
    scribbler adb u1 'python3 /home/lava/klipper/scripts/canbus_query.py can0'
    #   Found canbus_uuid=ef7fc2b7df54, Application: Klipper

Then in the U1's printer.cfg (`[include toolhead1.cfg]`), a file such as:

    [mcu toolhead1]
    canbus_uuid: ef7fc2b7df54

    [heater_generic toolhead1_heater]
    heater_pin: toolhead1:PA1
    sensor_type: EPCOS 100K B57560G104F
    sensor_pin: toolhead1:PA0
    control: watermark
    max_temp: 120

    [fan_generic toolhead1_fan]
    pin: toolhead1:PA8

and `RESTART`: Snapmaker's Klipper connects to it through the main chip's bridge as it is;
`SET_HEATER_TEMPERATURE HEATER=toolhead1_heater TARGET=60` heats it to 60 °C and
`SET_FAN_SPEED FAN=toolhead1_fan SPEED=0.5` runs the fan.

Things found on the way, which a real board would meet too:
- **can0 must be up before Klipper starts.** `FIRMWARE_RESTART` resets the U1's main chip, its
  USB bridge comes back and can0 is down again ("Unable to open CAN port: Network is down"):
  bring it up (enable_can0.sh) and `RESTART`.
- **Klipper's version.** Klipper from 2026-02 on asks `query_analog_in` with a new field, which
  Creality's older Klipper on the K1 line cannot send ("Unable to encode: query_analog_in"): the
  board is built from v0.13.0, which both the K1's and the U1's Klipper speak to.
- **Creality's `[creality_quick_control]`** (in the K1 line's printer.cfg) sends Creality's own
  `quick_ctl_set` to every MCU; upstream Klipper has no such command and Klipper shuts down
  ("Unknown command: quick_ctl_set"). With the section commented out, a K1 Max on the CFS-C
  firmware drives the board on a USB-CAN adapter (its startup sets can0 to 1 Mbit/s: attach
  the adapter with `bitrate=1000000` and build the board for 1000000).

## Bed probes you can fit

A probe on the tool head that the printer was not sold with, wired to its pins. The simulated
machine knows where it sits beside the nozzle and makes it feel the simulated bed under it -
tilt and bow included (`scribbler control ID bed_tilt_x=0.4 bed_tilt_y=-0.2 bed_bow=0.15`) -
with a small repeatable scatter. What Klipper is told stays yours: `scribbler attach ID` shows
the printer.cfg lines that go with it.

```
scribbler attach ID bltouch [on=PORT|CONTROL,SIGNAL] [x_offset=MM] [y_offset=MM] [z=MM] [replace|also]
scribbler attach ID crtouch | inductive | tap [on=PIN] ...
scribbler attach ID                 # the tree: built-in probes, attached ones, their printer.cfg lines
scribbler detach ID bltouch
```

| probe | what the simulator does |
|---|---|
| `bltouch` (BLTouch 3.x), `crtouch` | the servo commands Klipper's `[bltouch]` sends (deploy, stow, touch switch mode, self-test, reset, 5 V / open drain output and store), the 10 ms trigger pulse and the pin pulled up after it, touch switch mode's level, an **alarm** when it is deployed onto the bed ("BLTouch failed to deploy"), cleared by a reset |
| `inductive` (LJ12A3 / LJ18A3, NPN normally open) | a switch that pulls its line low within its range of the (steel) bed, lets go a little higher; `drift=` mm per degree C the bed is over 25 C (off by default) |
| `tap` (Voron Tap / OptoTap) | the nozzle is the probe: trips `z=-0.3` mm (the pre-travel) below the bed's surface, no offset |

- **Where it is wired**: `on=` a named port or free pins as printer.cfg names them
  (`on=PB0,PB1`, `on=nozzle_mcu:PA8,nozzle_mcu:PA9`; a pin the printer uses is refused). Ports:
  the KE's `crtouch-port` (and the CR-10 SE's `cr10se-crtouch-port`) - its CR-Touch is unplugged
  while the other probe is in its socket, and plugged back on `detach`; the K1 family's
  `nozzle-probe` (nozzle board PA8/PA9, the pins SimpleAF's bltouch.cfg uses - not with the CFS
  kit, whose cutter switch is PA8).
- **One probe at a time unless you say so**: a printer with an attached probe refuses another,
  naming it; `replace` swaps it in one step, `also` fits a second (a scanning probe beside a Z
  switch). Built-in probes (the K1 family's load cells, the KE's CR-Touch, the U1's coils) are
  never taken off: which probe Klipper uses is printer.cfg's.
- Fitted **at a start** (switch the printer off and on), as on a real printer.
- The window: USB page, "Adapters and units", **Fit a probe…** (it asks before a second probe:
  Replace it / Fit both).
- With SimpleAF on a K1: attach first, then `installer.sh --reinstall bltouch --mount Default`
  on the printer; SimpleAF leaves the load cells' calibration (`#*# [load_cell_probe]`) in the
  SAVE_CONFIG block, which Klipper then refuses ("Option 'sensor_type' ... must be specified"):
  delete those lines, and set `[bltouch] z_offset` to the probe's `z`.
- **Not built yet**: BTT Eddy / Eddy Duo / Eddy Coil (LDC1612), Cartographer - see HANDOFF.md,
  "Bed probes". Beacon's firmware is proprietary: not emulated.

## A webcam that shows the printer

A USB webcam in the printer's USB socket whose picture is scribbler's own drawing of the printer
(the 3D view's), seen from where the camera is placed - so timelapses, failure detection, print
farm monitoring and the firmware's own camera pages can be tried without a printer. The printer
sees a UVC camera (MJPEG and YUYV; 640x480, 1280x720, 1920x1080; 30, 15, 10 and 5 frames a
second, never above its fps=; by default 1280x720 at 15); its Linux needs `uvcvideo`.

```
scribbler attach ID webcam                        # where the model's own camera is (else above the front)
scribbler attach ID webcam pos=245,-45,30 look=110,110,-60 fov=70 res=1280x720 fps=15
scribbler attach ID webcam name=cam pos=...       # move or turn it (the picture follows at once)
scribbler attach ID webcam on=head pos=30,-20,10 look=0,0,0      # a nozzle camera
scribbler attach ID webcam identity=creality      # the K1 family's stock camera service takes it
scribbler attach ID                               # streaming or not, frames, drawn by GPU or software
scribbler detach ID cam
```

- **Placed like a real camera**: `pos` (where it is) and `look` (the point it looks at), mm: X and
  Y from the bed's front left corner, Z up from the bed's surface with the printer at Z 0 - home
  a real printer, lower it to Z 0 and measure; a K1's bed then goes down while the camera stays.
  `on=head`: both from the nozzle's tip, moving with the tool head; `on=bed`: from the bed's
  front left corner at its surface, moving with the bed. `fov`: degrees from top to bottom. The
  K1 family, the Hi and the U1 have their own camera's place as default.
- **Nothing drawn for nobody**: the camera asks for a picture only while the printer's software
  reads its stream; the first request starts the drawing program (`scribbler-gui --camera`, no
  window), which ends two seconds after the last. A camera nobody reads costs nothing; a still
  printer being watched costs almost nothing (an unchanged picture is sent again, not drawn).
- **GPU or software**: drawn on the GPU where the desktop session gives OpenGL, else in software
  (`render=software` or `SCRIBBLER_CAMERA_SOFTWARE=1` force it). `attach ID` says which.
- `transfer=bulk` (default) or `iso` (isochronous, as most webcams); hot-plugged into a running
  printer; kept with the printer and its snapshots.
- **Stock firmware**: the K1 family's camera service (auto_uvc.sh, cam_app) takes only
  Creality's camera modules; `identity=creality` makes the camera answer as one. SimpleAF's
  ustreamer and other mainline set-ups (crowsnest, mjpg-streamer) take any UVC camera. The
  Snapmaker U1's stock camera service uses its built-in camera only.
- The window: USB page, "Adapters and units", **Add a camera…** / **Change the camera…**.

## Tweaks and presets

Settings that speed a printer up or change how it is emulated, saved with the printer (its
settings in machine.json: kept across restarts and in snapshots). The printer window's
**Tweaks** tab shows those for the printer's firmware - stock, or SimpleAF (Kalico), found by
asking Klipper for SimpleAF's macros, or by its files while it is off - each with its state as
read from the printer or its settings, and its control. One that cannot be changed now (the
printer off, Klipper not ready yet, something only a later program can do) is shown greyed with
the reason. **Advanced** shows the settings for special cases too.

| Tweak | Firmware | How | Afterwards |
| --- | --- | --- | --- |
| Fast heating (`fast_heat`: off, on = 20x, or a number) | any | the emulator: a heater at full power heats that many times faster, real again near its target | the next start ("takes effect at the next start" while it runs) |
| Heat scale (`heat_scale` 1..10, advanced) | any | the emulator: every heater heats and cools that many times faster; Klipper's PID was not tuned for that - leave it at 1 when calibrating | the next start |
| Heat soak before a print (`heat_soak` on/off) | SimpleAF | `SET_PIN PIN=Bed_Warp_Stabilisation VALUE=0/1` over Moonraker, now and again each time Klipper becomes ready (SimpleAF's configuration sets it back at every Klipper start) | nothing |
| Skip the bed mesh (`skip_bed_mesh`) | SimpleAF | "Store the flat profile" runs BED_MESH_CALIBRATE and BED_MESH_PROFILE SAVE=flat; using it at every print start needs the printer agent (not built yet) - until then `scribbler run-test ... --start "START_PRINT ... BED_MESH_PROFILE=flat"` | a Klipper restart (SAVE_CONFIG) |

The window caps fast heating at 30x: above it a bed overshoots its target by 4-10 C and a hot
PID_CALIBRATE can pass max_temp, for about 3 s saved over 20x (the command line takes up to 100).

A tweak that changes Klipper's configuration restarts nothing by itself: it is staged, and the
tab says **needs restart (Klipper)** with **Restart now**. Several staged changes share one
restart; the button waits while a print runs ("pending until idle"); after it the tab says
whether Klipper came back ready.

**Presets.** The new-printer dialog has two dials, each a named set of these settings:

- **Print experience:** *Accurate* (real heating, heat soak, meshing), *Balanced* (fast heating
  only: the heaters' approach and PID stay real), *Fast* (fast heating, no heat soak, a saved flat
  mesh where the firmware can use one).
- **Hardware:** *Emulated* (the filament units - the Hi's and the K2's CFS, the K3's and the
  i7's CFS nano, the i7's CFS lite - run their own firmware in an emulated chip, where the
  printer has such a unit), *Mixed* (the model's default), *Simulated* (the units as a model of
  their program). Simulated controller chips do not exist yet: the printer's own chips always
  run their real firmware.

**Advanced** in the dialog shows every setting the dials set, each editable; a dial then reads
**Custom** once its settings match none of its presets. The dials used last are the next new
printer's (File > Preferences... > New printers). From a terminal:

    scribbler create "My K1C" from=saf-k1c print=fast hardware=emulated
    scribbler tweaks ID                         # the tweaks, their state, a staged restart
    scribbler tweak ID heat_soak=off fast_heat=30
    scribbler tweak ID --prepare skip_bed_mesh  # store the flat mesh profile (staged)
    scribbler tweak ID --restart                # the staged Klipper restart; waits until it is back
    scribbler set ID print=balanced             # a dial on an existing printer

The catalogue is data: host/core/src/tweaks.json (id, label, description, firmware, layer,
value, how to read, apply and undo it, what it needs afterwards).

## Golden printers and recipes

A **golden printer** is a switched-off printer kept as a snapshot in a useful state: first-start
pages done and the self-check run, or SimpleAF installed and calibrated. A new printer made from
one (`scribbler create NAME from=SNAPSHOT`) starts there in seconds instead of half an hour or
more. `scribbler snapshots` lists them; `snapshot`, `restore`, `snapshot-delete` keep them.

A snapshot holds the maker's firmware, so none can be shipped. **Recipes** are: scripted setup
steps, shipped with this program (host/core/recipes/), that make the same golden printers from
your own firmware, and make them again after an update of the emulators:

    scribbler recipe list                          # the recipes, their models, what each starts from
    scribbler golden make k1c-stock                # a new K1C, its first start and self-check -> k1c-stock (8 min)
    scribbler golden make k1-simpleaf              # from k1c-stock: SimpleAF, calibrated -> k1c-simpleaf (12 min)
    scribbler golden make k1c-simpleaf-cfs-afc     # from k1c-simpleaf: the K1 CFS kit with AFC (4 min)
    scribbler golden make hi-cfs-stock             # a new Hi with a CFS box, first start and self-check (40-50 min)
    scribbler golden make u1-stock                 # a new Snapmaker U1, first start and device calibration (1.5 h)
    scribbler golden make u1-extended              # from u1-stock: the community's Extended Firmware (3 min)
    scribbler create "My K1C" from=k1c-stock       # then: a printer from it, in seconds

`golden make` makes a printer of its own, runs the recipe on it (its window opens in the
launcher when one is open), takes the snapshot and deletes the printer; the steps and how long
each took are written to `<work>/recipe-logs/`. A recipe that starts from another recipe's golden
printer says so (`--with-base` makes that one first). If a step fails, the message names it and
the printer is kept, switched off, to be looked at. Printers with our adb service get the adb
daemon that comes with the program (as `create ... adb=on`: the packages' `tools/nocry-adbd-*`, or
a build from source's `<work>/tools/`); `--adbd FILE` names one's own build instead. `recipe run PRINTER ID` runs a
recipe's steps on a printer you have; `name=value` sets a recipe's parameters (for SimpleAF:
`saf_repo=`, `saf_ref=` - a git URL or a bundle file of this computer). The SimpleAF and AFC
recipes need the internet on the printer's side (they clone from GitHub); the times are from one
computer.

What a recipe is: a JSON file with the models (and firmware) it is for, what it starts from (a
new printer, another recipe, a snapshot), the settings it needs, its steps, and the golden
printer's name and note. Steps: start, stop, power_cycle, wait (`ready`, `idle`, ... as `scribbler
wait`), gcode, adb (a command; `until` repeats it), adb_bg (a long one such as an installer, left
running on the printer, its log followed), push, git, control, set, tap, wait_log, message,
sleep, fetch (a file from an https address, kept only if it has the SHA-256 and size the recipe
names), install_update (a firmware update file installed on the switched-off printer, as
`scribbler install-update`). Screen taps are checked against what the printer's screen app writes in its own log
("change language btn clicked", "load page selftestall"), or against the screen changing at all;
no picture of the maker's screens is in a recipe or in this repository. Your own recipes go in
`<work>/recipes/*.json` (one with a shipped recipe's id takes its place); `recipe show ID` prints
a shipped one to start from. A recipe may turn speed-ups on while it runs (`"speedups":
{"fast_heat": "on"}`); the golden printer has them off again, and its note says they were used.

### Firmware built by others: the Snapmaker U1's Extended Firmware

A Snapmaker U1 is made from an update file, and takes another one later, as the real printer
does from a USB stick:

    scribbler create NAME snapmaker-u1 [FILE]      # a new, empty printer from Snapmaker's update (or FILE)
    scribbler install-update ID FILE               # FILE installed on a switched-off printer, its data kept

`install-update` writes both slots' boot and system partitions anew and keeps the printer's own
data (settings, calibrations, Wi-Fi, files); the root file system's kept overlay is cleared as
the printer's updater clears it, and adb is put back on a printer made with it. It stands in for
the firmware's own updater - the screen's, or an update page such as the Extended Firmware's -
which cannot work in the emulator: that writes the other boot slot and restarts into it, and the
emulator starts every printer from the first slot.

When FILE was not built by Snapmaker, `create` and `install-update` say so in one line and go on:

    note: this update file says it is "2.0.0-paxx12-24" (variant "extended"), built from Snapmaker's
    2.0.0.205_20260914173503. It was not built by Snapmaker; scribbler goes on with it as it is.

Nothing is refused and nothing is asked; `status` then has `firmware_says`. How it is told: by
what the file says of itself - the version in its header (Snapmaker's are four numbers), whether
the Linux board's image was packed with Rockchip's packer, and the root file system's version
files (`/etc/FULLVERSION` in Snapmaker's form of version and build date; no `/etc/BASE_VERSION`
or `/etc/BUILD_PROFILE`). Its limits: an update file carries check sums but nothing that could
prove who built it, so this is recognition, not proof - a rebuild that kept all of Snapmaker's
marks would pass as Snapmaker's, and a future Snapmaker build that numbered itself another way
would get the note.

The community's [Extended Firmware](https://github.com/paxx12-snapmaker-u1/SnapmakerU1-Extended-Firmware)
(paxx12's; Snapmaker's firmware with Mainsail beside Fluidd, a settings page, SSH, camera and
timelapse services) is made for a printer that has run Snapmaker's firmware: on a new, empty
printer it cannot make the certificates its MQTT broker needs, and Klipper does not connect. So
it comes as a recipe on top of the stock golden printer:

    scribbler golden make u1-extended              # needs u1-stock (--with-base makes it first)
    scribbler create "U1 extended" from=u1-extended

The recipe fetches the project's tagged release v2.0.0-paxx12-24 from its GitHub releases, keeps
it only if it has the SHA-256 and size the recipe names, installs it with `install-update`,
starts the printer, checks what the firmware says it is, that Mainsail is on it and that the
calibrations are still as done, homes once and takes the snapshot. Only a tagged release can be
named by its hash. v2.0.0-paxx12-24 is built from Snapmaker's 2.0.0.205, while u1-stock runs
2.1.2.159: a step back in Snapmaker's version, which the firmware takes (it puts its own
printer.cfg, fluidd.cfg and moonraker.conf back; the chips run 2.0.0.205's programs). The
project's rolling build of its develop branch is on 2.1.2.159 but is rebuilt at every push:
download it yourself and give it to the recipe, `scribbler golden make u1-extended --as
u1-extended-rolling update_file=FILE`. The firmware's own settings are left as it sets them:
Fluidd as the web page, SSH off, its settings page behind the screen's Advanced Mode. Where its
SSH server is switched on, the printer's port 22 is at `status`'s `net_more` "22".

## By hand

Without the launcher - the Ingenic boards (for the Hi see its own section):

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

## The Allwinner printers: the Creality Hi, the K2

One machine, `-M creality-t113` in `qemu-system-arm`, with what differs between printers as
its settings (screen size and kind, the panel's identity, which serial port carries what, the
boards on the RS-485 line); `-M creality-hi` is the same with the Hi's. The launcher makes a
printer from Creality's update as offered for download and starts board and chips together:

    scribbler create "My Hi" hi          # or: k2, k2-pro
    scribbler start my-hi                # gui/build/scribbler-gui --start my-hi: with its window

An update does not carry the first loader, the partition table or U-Boot's environment: the
image builder makes those up, and they have not been compared with a real printer. The
printer's web pages are forwarded from its Wi-Fi network: join "scribbler-open" (or "scribbler") on its screen first.
(`tools/hi` holds the scripts the Hi was first brought up with; the launcher has taken over.)

### The Creality Hi (F018, firmware 1.1.0.79)

What works (2026-11-29):

- OP-TEE and U-Boot from the update start, U-Boot loads the kernel from the image, Creality's
  Linux 5.4 comes up on both cores without warnings about missing hardware, and the interface
  appears about 70 seconds after power-on.
- The start-up picture: the firmware decodes its JPEGs with the chip's video engine, which is
  modelled for that.
- Screen (240 x 320, mounted on its side) and touch (Goodix GT9xx): the mouse is the finger.
- Wi-Fi: Creality's driver for the AIC8800DC chip finds the emulated chip, loads its firmware
  and scans. Two networks are on the air: "scribbler" (WPA2,
  password `scribbler`) and "scribbler-open" (open), for trying what a program does with a right and a wrong password. The
  first-start pages were gone through on Wi-Fi.
- USB (OHCI/EHCI), the real-time clock, the IOMMU, the clock controller.
- Three controller chips (mainboard, tool head, bed) run Creality's Klipper firmware; at power-on
  the printer's update tool talks to their boot loaders as on the machine.
- The X and Y motors are closed-loop drives on an RS-485 line: their boot loaders and their
  own protocol are answered (parameters, faults, stall modes).
- The first-start self-check runs to its end: heating, both fans, homing (X and Y on end
  switches, both Z motors against their limit switches), probing the bed through the nozzle's
  pressure sensor (a CS1237), filament cutter calibration, input shaping with the two LIS2DW
  accelerometers, and an 81-point bed mesh. The camera check fails: there is no camera.

Not there: a camera, sound (the printer's device tree switches its
sound card off; it has a buzzer), a print from start to end (not tried yet). Measured on one
computer the emulated T113 runs at about a quarter of a real one's speed. Started from the
launcher the Hi reaches its interface with Klipper ready; the self-check above was run with
the scripts.

### The Ender-3 V4 (F009), firmware 1.1.0.57

    scribbler create "My V4" ender3-v4
    scribbler start my-v4

The Hi's mainboard (the same device tree, byte for byte, the same three chips) in a bed slinger
with ordinary stepper drivers on X and Y, one Z motor and no filament box. Seen in runs through
the launcher:

- U-Boot's start-up picture from the second second (the V4's update is the only one that
  carries one, written where the update writes it), then Creality's boot pictures and the
  interface, upright (the V4's panel is mounted the other way round from the Hi's), in about
  75 seconds; touch; the Wi-Fi list, joining, DHCP.
- All three chips through the printer's update tool, Klipper ready after about two minutes;
  its RS-485 line has nobody on it, and the printer's tools wait for the boxes and motors it
  might have and go on.
- The first-start pages (language, obstructions, privacy, Wi-Fi, time zone, Creality Cloud) and
  the self-check from the screen, with no filament loaded: nozzle heating, hot-bed heating,
  heat-break fan, model fan, cutter check, input shaping and auto-levelling (7 x 7) pass; the
  camera check fails - no camera is emulated.
- A print from the screen: Creality's sample "Wheel logo" from the printer's own files, with
  the levelling before it, to its end, three times ("Print complete" on the screen, which goes dark at the end of a
  print until touched). The screen wants the spool holder's
  filament set first (the spool icon, Edit: Generic PLA and a colour).

New in the simulated machine with it: the place the V4 purges at is found the way its cutter
is, by running X against the frame at the other end until the X driver says "stalled"; the
switch at the cutter (its blade at rest, or the lever pushed in) works without a filament
box; the filament switch and the hot-end fan read the way the V4's configuration has them.
`scribbler control ID filament0=out` takes the filament out (the self-check wants none);
`=in` puts it back (for printing). Assumed: where the cutter's lever and the frame stand (in
the middle of what the firmware accepts), how far the lever moves the switch, that the X switch
gives a high level when pressed.

### The K2 (F021) and K2 Pro (F012), firmware 1.1.7.1

Seen in runs through the launcher (2026-11-30):

- U-Boot reads the panel's identity over MIPI-DSI and tells the kernel which panel it is;
  Creality's interface appears at 480 x 800 about 105 seconds after power-on. The boot
  pictures play; touch works; the network page lists both Wi-Fi networks.
- Both controller chips go through the printer's update tool, and so do the two closed-loop
  motors and the RFID board on the RS-485 line. The extruder's closed-loop drive hangs behind
  the tool head's chip, on a serial port of its own, and is answered there. Klipper: "All
  motors are normal", "Printer is ready".
- The first-start self-check runs to "Self-Check Completed", all seven items: nozzle and bed
  heating, both fans, cutter calibration with the first homing (X against its drive's stall
  line, the nozzle wiped on a silicone wiper while its strain gauge is checked), input
  shaping, and auto leveling with Z alignment and the bed mesh.
- The K2 Pro, from the same update: boot, Klipper ready, and the self-check to its end in one
  run in which the cutter's lever stood 0.1 mm off; with that put right the cutter item
  passed in a second run, which was not taken to the end.

Belt-tension modules are a part that can be fitted (`scribbler set k2 belt_modules=on`), left
off for the K2 and K2 Pro: their configuration names the modules, but they are, as far as we
know, only on the K2 Plus. Without them the firmware starts and checks itself as above.

Not there: the chamber camera (the firmware looks for it on the USB port every ten seconds),
Ethernet (the driver finds no PHY and gives up), the filament box, a print. The resonances
input shaping finds are the simulator's own, not a K2's.

### The K3 (F039), firmware 4.0.3.3.17

    scribbler create "My K3" k3
    scribbler gcode my-k3 NOZZLE_LOAD NOZZLE=1           # pick up the second hot end (needs its Wi-Fi joined)

Seen in runs through the launcher (2026-11-30):

- It boots from one SPI-NAND flash chip, as the printer does: U-Boot and the kernel find the
  chip, attach UBI, mount the system, and the firmware formats its own data volumes on the
  first start. The flash image - Allwinner's layout, UBI with its volumes - is built by the
  launcher itself. Its SD card holds G-code and logs, and the launcher reads them from there.
- Its writable volumes (the overlay `rootfs_data`, and `UDISK` with its Klipper configuration)
  are UBIFS, which the launcher reads and writes itself, on Linux, macOS and Windows alike
  (no mkfs.ubifs): what the printer last wrote is read from the journal, as the printer's
  kernel would at its next start. `create ... adb=ADBD` puts the adb service into its overlay,
  as on the eMMC printers (`adb_via=stick`: on a USB stick the firmware runs a script from,
  the way K3s made before 2026-12-01 have it); mods go into its printer.cfg in UDISK.
- The interface (a different program from the K2's) appears about two minutes after
  power-on; touch works.
- Wi-Fi: the Realtek RTL8189FS, a chip whose driver does the 802.11 conversation itself, so
  the model plays the air - beacons, answers to scans, authentication, association. Scan, join
  and DHCP were seen on the K3; WPA2 with a right and a wrong password on a K2 given the same
  chip.
- Its main controller, a GD32H737 (Cortex-M7), runs Creality's Klipper firmware unchanged, and
  so does the tool head's chip; both pass the printer's update tool at power-on, and Klipper
  reports ready. This chip drives X, Y and Z itself - coil currents by PWM and ADC, no driver
  chips - while Klipper still sends it ordinary steps.
- It homes: X and Y by the motors' back-EMF - the simulated machine has the coils, and the
  firmware's own stall detection finds the frame - refined by the knock the tool head's motion
  sensor (LSM6DSOE) records; Z on the nozzle's pressure sensor.
- It changes nozzles: the rack with its four hot ends, the clamp, the switches and the eddy
  sensor are simulated, and Creality's offset calibration (`XYZ_OFFSET_CALC`) puts back and
  fetches every nozzle and saves four offsets. The launcher's 3D view shows the rack and where
  each hot end is.

- The first-start self-check from the screen, with no filament loaded: nozzle and bed heating,
  both fans, "Nozzle pick/place calibration" - the firmware finds the rack by creeping a
  carried hot end against it and feeling the jolt - and "Cutter calibration" pass.

  The printer then came to its home screen; the items after those two were not read.

- Its feed unit, the CFS nano (the screen's "Filament Feed System": one motor and a selector
  for four separate filament paths, one to each hot end), is fitted unless switched off
  (`scribbler set my-k3 feed_unit=off`). It is a model of the unit on the printer's RS-485 line -
  what it answers, four filaments each on its own way to a hot end, their odometers - not the
  unit's own processor. The printer finds it at power-on and the Filament page shows four
  spools. The unit has no tag reader; the K3's separate board that reads the spools' tags is
  emulated beside it, so a tagged spool shows with its colour and material when its filament is
  pushed into the unit (`scribbler set my-k3 feed_unit_tags=A=petg/00FF00/40,B=none`), and a
  spool without a tag is set on the screen. Loading and
  unloading a slot from the screen ran to "completed", the cut included.
  `scribbler control my-k3 nano_a=out` (in, empty, jam, ok; `nano=off`) is the person at the unit.

- The feed unit can also run **its own program**: `scribbler set my-k3 feed_unit_emulation=firmware`
  (back with `=model`). Then the file your printer's firmware ships for the unit
  (`cfs4_300_G31-cfs4_326_000.bin`; scribbler carries none of Creality's programs) runs in an
  emulated chip of the unit's kind, in an emulator of its own on the printer's RS-485 line,
  behind a small boot loader that is ours (`firmware/unit-boot`: Creality's is in no firmware
  package). The unit's board is simulated on the chip's pins: its two motors, the selector
  cam and its home sensor, the inlet and buffer sensors, the odometer wheels, the four lights.
  The printer's power-on tool finds it, Klipper connects (as "CFS-Nano-Pro": that is what the
  program of board 300 says it is), filaments pushed in are pre-loaded and their tags read,
  loading, unloading and printing with nozzle changes work as with the model, and
  `feed_unit_program=blank` shows the printer writing the program into the unit at power-on.
  `feed_unit_hardware=200` is the other board the K3's firmware has a program for (no
  buffers). `scribbler log my-k3 unit-console` is the program's own log. It is the real
  program in a pretend world: what the program says and does is its own; the mechanics and
  sensor levels around it, and the boot loader, are our assumptions. The model is the
  default and was corrected from what the program showed
  (`~/scribbler-work/src/cfs-nano-compare.md` has the comparison).

- **Which units have a firmware option** (each the program of your printer's own firmware package,
  in an emulated chip behind our loader `firmware/unit-boot`; the model stays the default):
  the CFS nano on a K3 (RS-485) and on a SPARKX i7 (CAN, board 015) - `feed_unit_emulation=firmware`;
  the CFS box of the Hi and the K2 family (cfs0, RS-485) and the SPARKX i7's CFS lite -
  `cfs_emulation=firmware` (`cfs=2`: two boxes, an emulator each); and the CFS mini on a SPARKX i7 -
  `cfs_mini=on`, which has no model at all. Seen for each: found by the printer's power-on tool,
  shown on its screen, a load and an unload from the screen; for the CFS box on a Hi also its
  self-check, a change of colour and a two-colour job. A CFS box in this form starts its
  program by itself 5 s after power-on when no tool speaks to it, as a real box does (for a
  printer without Creality's tool). Its program finds a spool's tag by turning the spool past
  the reader and reads it with a key made from the tag's number, but our tags are blank, so its
  spools show as without a tag ("?": set the filament on the screen before loading). Not yet:
  the CFS Pro, the tag boards.

- **The K1 Series CFS Upgrade Kit, a fitted part** (`scribbler set ID cfs_kit=on` on a K1, K1C,
  K1 Max or K1 SE, then `cfs=1..4`, `cfs_slots`, `cfs_emulation=model|firmware` as on the Hi). It
  is for SimpleAF with the AFC add-on (Creality's own kit firmware is not emulated), so the printer
  should be made with `hardware=stock`. What it fits: the kit's tool head in the simulated machine
  (the filament sensor on the nozzle chip's PA10; the cutter lever, struck along +Y against the
  frame's pin, whose switch on PA8 closes near the end of its travel; the purge chute and wiper
  strip at the back edge, with a check that says - `status` under `printer.kit`, and the chip's
  error log - when the head goes into the chute from the side or with the bed too high), and its
  USB cable: a CH340 on the board's USB port that the K1's kernel names
  `/dev/serial/by-id/usb-1a86_USB_Serial-if00-port0`, with the boxes on the RS-485 line behind it
  (the model, or `cfs_emulation=firmware`: the box's own program from a Hi's or K2's package).
  The kit's positions are data (`host/core/src/mods.json`): measured for the K1 and K1 Max,
  assumed to be the K1's for the K1C and K1 SE. Seen on a K1C with SimpleAF and AFC: the cable
  found, AFC finds the box, a load, an unload with the kit's cut, AFC's park, poop and brush in
  the chute without a collision.

- A print with nozzle changes: Creality's "4-Color Benchy_PLA.gcode" from the K3's SD card,
  started from the screen, ran to "Print completed" (42 minutes of the printer's time). The
  printer loaded all four filaments itself before it began, changed nozzle three times in the
  job, each filament's odometer following the extruder, and put the last hot end back.

The changer's mechanics are partly assumed: the firmware shows what it expects of the clamp and
the sensors, not how they are built. So is the feed unit's geometry (how far a filament has to
go, where the head's switch and the gears are) and its timing. Not emulated: the camera.

### The SPARKX i7 (F022), firmware 1.1.5.10

    scribbler create "My i7" sparkx-i7
    scribbler start my-i7

The K2's kind of mainboard with a T113-S4 (256 MiB in the chip's package) and four things of
its own: the touch chip and the board's small memory chip on each other's I2C buses, an LED
strip of 20 on the chip's LED controller, a CAN bus for its filament units, and a secure
firmware that asks which chip it runs on before it hands the CAN controller to Linux.
Seen in runs through the launcher:

- Boot pictures and Creality's interface, upright at 640 x 480 (the panel is 480 x 640 on its
  side; U-Boot finds it among ten candidates by asking for its identity), in about 65 seconds;
  touch; the Wi-Fi list, joining, DHCP.
- The LED strip is driven without errors (it breathes white while the printer starts); its
  twenty lights are drawn in the printer's window under the machine's picture.
- `can0` comes up at 500 kbit/s; the printer's power-on tool looks for filament units (three
  frames, nobody answers) and is done in under four seconds; Klipper then polls the bus once
  a second. The bus acknowledges every frame, which a real bus with no unit on it would not.
- With `scribbler set ID feed_unit=on` a CFS nano is on the bus (off by default; four inlets
  that join before the one tool head): the power-on tool and Klipper find it, the screen's
  "CFS nano" tab shows its four slots (to be set by hand), and from the screen a filament was
  loaded, changed for another slot's with the cut and the pull-back, and unloaded. A short
  hand-made job with three slots, started by G-code, changed filament twice and finished; the
  firmware ships no multi-colour job, and the screen refuses a file without the slicer's
  colour table. `scribbler control ID nano_a=out` and the like are the person at the unit.
- With `set ID cfs=on` instead a CFS lite: found by the tool and by Klipper, the "CFS lite"
  tab with four spools and the humidity, one slot loaded and unloaded from the screen. Its
  way of feeding is assumed to be the filament box's, its slots have to be set by hand, and
  no change between slots or print was tried with it.
- All three controller chips (two GD32F303, one GD32E230 under the bed, each with the
  firmware Creality ships) pass the printer's update tool; Klipper is ready after about a
  minute and a half.
- The first-start pages (language, transport bracket, obstructions, privacy, Wi-Fi, account)
  and the self-check from the screen, with no filament loaded: nozzle heating, hot-end fan,
  model fan, bed heating, homing, cutter calibration, input shaping - "Self-Check Completed",
  and the home screen. By G-code afterwards: Creality's `G29` (nozzle wipe, 9 x 9 mesh). No
  print yet.

Two things in the simulated machine are new with it: the X end switch sits on the tool head,
and the tool head's chip copies it to the mainboard while X is homed (the chip's own firmware
does that; the simulator only puts the switch where it is); and the filament cutter's place is
found by the mainboard's chip stepping X against it until the X driver says "stalled".

The screen program has the chip's 2D accelerator copy every picture it shows onto the frame
buffer's other one; that one job is emulated (without it each redraw waited out a tenth of a
second). Not emulated: the CFS mini and the camera. The two filament units are boards that answer the
bus, not their own firmware; the nano's geometry and the lite's way of feeding are assumed. Assumed too: the chip's identity word (0x6800) and what the first
loader tells the secure firmware about it (worked out from that firmware's own checks), where
the cutter's lever stands, and that the X switch gives a high level when pressed.

### The SPARKX i8 (F030) on the i7's board

    scribbler create "My i8" sparkx-i8
    scribbler start my-i8

The i8 comes on two boards. On the SPARKX i7's (board CR3CN250101C13) it runs the i7's firmware
(1.1.5.10), which picks the i8's own configuration and chip firmware by the identity's model
F030; that is what is emulated, on the i7's machine. Its own board (CR3SUF030C10: the T113-i's
RISC-V core as the main controller, SPI-NAND with UBIFS, an Altobeam Wi-Fi chip on USB) is not
emulated; a study with a plan is in the notes.

New with it: the **four-way filament selector** on the tool head - a disc that a DC motor turns
to one of four places, each shown to the tool head's chip by three light barriers; the chip's
own firmware drives it, and the simulated disc answers as its firmware wants (only the next
place's pattern counts). `scribbler status` shows the disc's angle and place;
`control ID filament0=out` ... `filament3=in` are its four filament switches.

**Homing X spans two chips**: X is homed on the tool head's switch while the mainboard's chip
steps it, so Klipper has 25 ms to pass each chip's word on, which the emulated board kept
only one time in three at full speed. Until 2026-12-01 time ran three times slower
throughout (nine in ten); now each chip's emulator watches that deadline and slows time as
it comes near, holding the factor for two seconds: 8 homings in 10 passed (the two failures
the first of the series). `set ID slow=3` still slows throughout, for a computer that needs
it. Klipper is ready about 2 min 40 s after power-on; the self-check takes about 20 minutes.

Seen: the interface by touch, Wi-Fi, LED strip, CAN, the three chips, Klipper ready; the
selector by G-code from every place to every other; the first-start pages and the self-check
from the screen - nozzle, fans, bed, homing and input shaping ticked; **Cutter calibration
fails, and must**: this configuration wants the cutter's place between -25 and -35 and its
module tests `-25 <= x <= -35`, which nothing satisfies (the i8's own firmware has -40 .. -34).
The quad-rack's slots on the screen's filament page stay disabled (the 1.1.5.10 screen program
shows them as an unconnected "CFS lite"); loading through the "Spool holder" tab heated and
flushed but did not finish. A print of the shipped `block_PLA_17m.gcode`, started by G-code,
ran to its end ("Print completed", 29 minutes of print time; the selector turned through all
four places while the start purged the loaded channels). The firmware ships no multi-colour job.
The hot-end fan's pin is inverted (`!nozzle_mcu:PA9`): models.json's `fan_signals` says so, or
the simulated fan would run while the fan is off.

### The Sovol SV08 (image 2.3.3, chip firmware 7.22)

The first printer here that is not Creality's and the first with a 64-bit board: an Allwinner
H616 with four Cortex-A53 (BigTreeTech's CB1 design on Sovol's main board), Debian 11 with
Klipper, Moonraker and Mainsail, and two STM32F103 controller chips on USB. Machine
`-M sovol-sv08` in a third emulator, `qemu-system-aarch64` (`qemu/hw/arm/h616.c`).

**You supply the image.** Sovol publishes the eMMC image
(`H616_2.3.3_debian_sovol-2.3.3.img`, 5.2 GB) in a Google Drive folder linked from
wiki.sovol3d.com/en/SV08, which a program cannot fetch from. Download it and put it into the
work directory's `firmware` folder; `scribbler create "My SV08" sovol-sv08` copies it for the
printer and gives the copy the size of the 8 GB eMMC module. The image is Sovol's and is not
part of this project.

**And the chips' firmware.** It is not in the image: Sovol publishes one file for both
controller chips (`Sv08_klipper_7.22.bin`) in the Drive folder "Burning Firmware" linked from
wiki.sovol3d.com/en/How-to-burn-firmware-to-the-motherboard-adapter-board. Put it beside the
image (the same folder, the one above, or a folder next to the image's); the printer's first
start copies it. Sovol's files are never run on this computer, only inside the emulators.

What was seen (2026-11-30), started from the launcher:

- The machine starts from the image alone: it does the boot ROM's and the SPL's part (there is
  no memory controller for the SPL to train), then the image's own TF-A and U-Boot run,
  U-Boot reads `boot.scr`, the device tree and its two overlays, and Linux comes up with four
  processors and Sovol's unchanged device tree. The file system grows into the module at the
  first start. About a minute to the login prompt.
- Wi-Fi (the RTL8189FS model of the K3) is joined the way Sovol documents: a USB stick with
  `wifi.cfg`. The launcher makes the stick for the emulator's network and puts it in once the
  printer is up - a stick that is in from power-on is read before the Wi-Fi is ready.
- Mainsail (port 80) and Moonraker (7125) answer on the forwarded ports (`scribbler status`:
  `net_port`, and three above it for Moonraker); `scribbler gcode` goes through Moonraker.
- Speed: on an emulated core Klipper's own batch mode plans Sovol's sample Benchy about eight
  times faster than it prints. The board's emulator runs free on four host threads, as the
  T113's does; only controller chips count instructions.
- **The two controller chips** are STM32F103 running Sovol's build of Klipper, each in an
  emulator of its own (`qemu/hw/arm/stm32_usbfs.c`: the GD32F303 model with ST's USB device
  controller). Each chip's USB port is a device in a port of the board's USB host
  (`usb_chip_link.c`), the cable between the two emulators a socket: Sovol's kernel finds two
  `1d50:614e` devices with the chips' numbers as serial numbers, the tool head's first, and
  Sovol's start script writes them into printer.cfg as on a real printer. Klipper's clock
  estimates of the chips stay within 400 ppm over a session, round trips 1 to 2 ms.
- **The machine**: Klipper ready; `G28` (X and Y sensorless on the drivers' DIAG pins, Z on
  the inductive probe); `QUAD_GANTRY_LEVEL` on a gantry that starts askew (0.74 mm between
  the probe points, 0.03 mm after one round); Sovol's `Z_OFFSET_CALIBRATION` on the nozzle's
  pressure switch; a 9 x 9 bed mesh; bed and hot end to temperature with the fan's speed read.
  While Z comes down on the probe, Klipper must pass each chip's word on to the other within
  25 ms, and on the emulated board it is late now and then: time slows as that deadline comes
  near (until 2026-12-01 a fixed threefold `probe_slow`, which a printer can still be given).
- **The knob LCD** is drawn by the main chip (a UC1701 on a bit-banged bus) and shown in the
  window's Screen tab at a whole-number scale, with the knob under it: a step left, the round
  knob, a step right. The mouse wheel over the knob (or the LCD) turns it, dragging its rim
  turns it, a click in its middle presses it (held as long as the button is); with the mouse
  over the LCD or the knob the arrow keys turn it (Down / Right: down a list) and Enter
  presses it. A lamp shows the beeper. Seen through the window: Sovol's menu, the cursor both
  ways, the Prepare submenu in and out, "Preheat PLA" heating and "Cooldown". The machine's
  picture has the bed standing still and the gantry at its height on its four corners, its
  tilt drawn forty times over until it is levelled. Mainsail's address is a link in the
  window's status bar.
- **A print to its end**: Sovol's sample `3DBenchy_Fast_12m.gcode`, uploaded and started
  through Moonraker, printed to "complete" twice in a row (heating, gantry levelling, adaptive
  mesh, purge, then 692 s of printing and 3.57 m of filament each time) on a computer with
  nothing else heavy running (load 3-7 on 20 threads). Klipper's clock estimates of the two
  chips stayed within 1000 ppm, round trips at most 3 ms.
- **Not yet**: on a busy computer the gantry levelling at the print's start can fail with
  "Communication timeout during homing probe"; once, with the computer's disk busy, the board
  stood still for about a minute two thirds into a print and Klipper stopped (not
  understood). The main chip's emulator still falls behind by up to 36 ms now and then while
  printing. No accelerometer (its bus is there, nothing on it), Ethernet, camera or sound.
- **The optional 5-inch HDMI touch screen** (`screen=touch` or `screen=both`): Sovol's image
  runs KlipperScreen on it, under X on the kernel's framebuffer. **A framebuffer stands in for
  the HDMI display engine**: the H616's display engine, TCON and HDMI controller are not
  emulated, so the machine gives the kernel a `simple-framebuffer` instead (a driver the image
  has) by adding it to the device tree in memory as the kernel starts - nothing in Sovol's
  files changes. 800 x 480, shown turned the way the panel is mounted (the image draws upside
  down for it). The touch is a USB multi-touch panel on the board's USB; the mouse is the
  finger, a drag scrolls. With `screen=both` the touch screen sits above the knob LCD and its
  knob, as wide as the window. Seen: KlipperScreen drawn and in touch with Klipper; taps
  through its panels; Home All from it homing the machine; a list scrolled by a drag; with
  both screens, Preheat PLA from the knob shown on the touch screen and Preheat ABS and
  Cooldown from the touch screen shown on the LCD.

Settings of its own: `screen=knob` (the default: the standard printer, without the optional
HDMI touch screen; Sovol's system starts KlipperScreen and an X server anew every second for
ever when there is no screen, so its start link is taken out of this printer's copy of the
image), `screen=stock` (the copy untouched), `screen=touch` (the HDMI touch screen alone,
KlipperScreen's start link as published) and `screen=both` (the knob LCD and the touch
screen). The setting changes the printer's copy of the image, so it is set while the printer
is off, and after a run only once its system was shut down (Mainsail's power menu:
Shutdown, then switch it off): a printer switched off while running keeps changes in its
file system's journal, which only its own next start puts in place.
For development, `create ... shell=on` adds a unit of our own with a root shell on the
board's spare serial port (the printer's "shell" socket); nobody logs in.

Things the image does by itself, seen here and left as they are: `/etc/rc.local` runs
`make flash` in Klipper's source at every start, which fails to compile (a link in its build
directory points into the computer the image was made on) and takes the scripts rc.local
started down with it; `hostapd` restarts every two seconds for want of a configuration.

Notes: `~/scribbler-work/src/sv08-board.md` (the study), `sv08-derisk.md` (speed, the 64-bit
build), `sv08-bringup.md` (the machine).

### The CFS filament box

    scribbler set my-hi cfs=on                    # a box with four PLA colours; cfs=2: two boxes
    scribbler control my-hi cfs1a=out             # at the box: a spool out, in, empty, jammed

Creality's four-spool box can be fitted to a Hi, a K2 or a K2 Pro. It is a model of the box on
the printer's RS-485 line - what it answers, its slots and tags, and the filament's way to the
tool head, which the printer's extruder and cutter take part in - not the box's own processor
running the box's firmware. Seen on a Hi and a K2 with one box: the printer finds it at
power-on, the screen shows its four colours, loading, changing and unloading from the screen
work, the K2 shows Creality's errors for a slot that runs out and for a jam, and a two-colour
job on the Hi changed slot in mid-print and finished. Not tried: several boxes, running out
during a print. The CFS-C kit of the K1 family is described with the K1C on that line below; the CFS mini is not there; the K3's CFS
nano is described with the K3.

## The first Ingenic board, as found (2026-11-28; history - the table above is current)

Tested with one image: Ender-3 V3 KE firmware 1.1.0.12 on the `nebula` machine.

- Creality's factory first-stage loader runs unchanged: clocks, memory set-up, eMMC, start of core 1.
- Creality's boot-logo program (`rtos`) runs on core 1 and its picture appears in the window.
- The firmware's boot animation plays: its 230 JPEG pictures are decoded by the emulated video
  unit ("helix"), as on the board.
- Creality's Linux 4.4.94 starts on both cores, mounts the root file system from the eMMC, formats
  and mounts the data partitions on first start, and loads its closed driver modules.
- Wi-Fi: its driver (Broadcom dhd) finds the emulated chip, loads its firmware into it and brings
  `wlan0` up. The network page lists the open network, "scribbler-open"; joining it (confirm the
  empty password) gives the pad an address from the emulator's network and real traffic passes
  both ways (see "Network").
- The firmware's start-up scripts run to the end and Creality's interface appears in the window
  (the first-start language page, about 95 seconds after power-on on a busy computer).
- Touch on the Nebula Pad (NS2009 on I2C4): the mouse is the finger, and the interface answers it.
- With the emulated KE mainboard attached (`run-machine.sh`), the firmware's Klipper finds its
  microcontroller, reports "Printer is ready", and the first-start self-check runs: it homes
  X, Y and Z, heats nozzle and bed, wipes the nozzle, measures the Z offset with the pressure
  sensor and goes on to bed levelling.

The K1C on **Creality's CFS-C firmware line** (model `k1c-cfsc`, from
`CR4CU220812S12_ota_X2000E_V1.1.0.27.*.img`, the update for K1, K1C, K1 Max and K1 SE fitted
with the CFS-C kit): Linux 5.10 with its root file system inside the kernel, Creality's newer
interface `vectorp`. The update has no boot loader; its parts go into the K1's own partition
layout, and the K1 1.3.x package's boot loader starts them. For it the X2000E machine has the
efuse's "done" bits, the rotator unit (every frame is turned through it into the 480 x 800
panel) and the display controller's writeback. A root shell is on the serial console (the
firmware's own `getty -n -l /bin/sh`). Seen: the interface, the first-start pages by touch,
Klipper ready with the kit's chip firmware, the whole self-check ("Self-Check Completed"; the
bed's four pressure sensors are read as HX711s, as this line's bed chip firmware reads them) and a
test print. The CFS-C kit (`set cfs=on`): the SoC's USB controller (QEMU's DWC2) with a
candleLight USB-to-CAN adapter on it, the kit's CAN bus, its box and its cutter-and-buffer module,
all inside the emulator; seen: both found and addressed by Klipper, four spools on the home page,
load, unload with the module's cut, a two-colour test print. Creality's update check of the kit
fails ("CFS-C upgrade failed" at start; the devices' loaders are not there) (HANDOFF;
`~/scribbler-work/src/k1c-cfsc.md`).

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
computer, where Klipper on the emulated pad cannot keep up with that test, time passes slower
for the whole printer while the pad's processors are busy (by itself; seen 2026-12-01: 1.3 to
12 times during the sweep, which ended in its recommendation at full speed and failed without
it; `BUSY_SLOW=2`, or the printer's `busy_slow`, adds a floor). Bed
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
"still homing" on to the other; time slows as that deadline comes near (by itself;
`PROBE_SLOW=3` adds a floor).

On a busy host the emulators of one printer's chips drift apart, and Klipper ends a print
with an internal error; so each says how far behind it is, and time is slowed for the whole
printer by what the one furthest behind needs (`LAG_SLOW`, also the limit of the board's and
the deadlines' slowing: 20). A K1 print that died within
half a minute of the host being loaded now prints on, a little slower. The tool
also describes the K1C, K1 Max and K1 Max SE; those have not been run.

Not there yet, in the order planned:

1. The
   filament box's own firmware in an emulated chip. Then the other T113 printers one by one: the
   K2 Plus, the mBox; the SPARKX i7's
   third filament unit (the CFS mini) and a sliced multi-colour print with the two it has,
   and the i8 on the i7's board.
   A whole print on the Hi and the K2.
2. More Ingenic printers from their descriptions: the K1C, Ender-5 Max; CoreXZ
   (Ender-3 V3) in simulator and view; the bed's size in the view.
3. Network for the K1 (its Wi-Fi chip), and Creality Print itself against an emulated printer.
   The secured network is built for the Ingenic boards' Wi-Fi chip too, but not tried there.
4. nocry-rtos and the rescue kernel (not run yet). nocryboot starts the firmware (a choice
   when a printer is made); its ways around a damaged slot have not been run.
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
| `qemu/hw/misc/scribbler_bcm43430.c` | the Wi-Fi chip of the X2000 boards and of the Snapmaker U1 (BCM43430 / BCM43438 on SDIO, modules AP6212 and AP6212A) at the level its drivers talk to it: the networks "scribbler-open" (open) and "scribbler" (WPA2), bridged to the emulator's network backend |
| `qemu/hw/mips/x2000_eeprom.c` | the printer's configuration memory (BL24C16F on I2C2) |
| `qemu/hw/arm/t113.c` | the Allwinner T113 board (Hi, K2): what the first loader does, clock controller, pins, timer, real-time clock, IOMMU, display engine and panel timing with the window, the MIPI-DSI host and a panel that says what it is, Goodix touch, eMMC and SDIO hosts, USB, the video engine's JPEG decoder |
| `qemu/hw/arm/stm32_usbfs.c` | the STM32F103 as the SV08's two controller chips: the GD32F303 model as a whole chip, with ST's USB full-speed device controller (double-buffered bulk endpoints as Klipper uses them), SPI2, the firmware from the start of flash |
| `qemu/hw/arm/usb_chip_link.c`, `usb_chip_link.h` | a chip's USB port as a device on the board's USB host, the two emulators joined by a socket: what crosses it, and the board's end |
| `qemu/hw/arm/h616.c` | the Sovol SV08's Linux board (Allwinner H616, 64-bit): what boot ROM and SPL do, the power chip, identity and temperature, USB hosts, the SD hosts and the Wi-Fi chip from the T113; plain read-back registers for the rest |
| `qemu/hw/arm/rk3562.c` | the Snapmaker U1's Linux board (Rockchip RK3562, 64-bit), started with the update's kernel and device tree: clocks and power domains as read-back registers, GPIO, I2C with the RK809, SARADC (the hardware version), the eMMC host, the DesignWare SDIO host with the Wi-Fi module, timer 0, USB hosts with the tool heads' hub |
| `qemu/hw/arm/creality_cfs.c` | Creality's CFS filament box as the printer's bus sees it, with the filament's way to the tool head; also the SPARKX i7's CFS lite |
| `qemu/hw/arm/creality_nano.c` | the filament feed unit (CFS nano) as the printer's bus sees it: four filaments, each to its own hot end (K3) or joining before one tool head (SPARKX i7) |
| `qemu/hw/arm/unit_frame.c`, `unit_frame.h` | a filament unit as its own chip (a GD32F303 with the unit's real program): flash, loader and program, the program's console, the link to the printer (RS-485 or CAN), status and controls; `firmware/unit-boot/` is the boot loader in front of the program, one source built for each kind of unit |
| `qemu/hw/arm/nano_board.c`, `lite_board.c`, `mini_board.c` | the boards on those chips' pins: the CFS nano (K3 on RS-485, SPARKX i7 on CAN), the CFS lite, the CFS mini |
| `qemu/hw/arm/unit_bus.c`, `bxcan.c` | small parts on a unit's pins (I2C with an EEPROM and a humidity sensor, SPI, WS2812 lights, DC motors with current sense); the bxCAN-style CAN controller of the units' chips |
| `qemu/hw/arm/t113_rs485.c` | the boards on a printer's RS-485 line (and the same frames cut up for the i7's CAN bus): closed-loop motor drives, belt-tension modules, the RFID board - their boot loaders and their own protocol, from a description of which the printer has |
| `qemu/hw/arm/t113_dma.c`, `t113_spi.c` | the T113's DMA controller, and its SPI controller with a SPI-NAND flash chip (the K3's storage) |
| `qemu/hw/arm/t113_ledc.c`, `t113_can.c` | the T113's LED strip controller and its CAN controller (the SPARKX i7's light strip, and the bus its filament units hang on) |
| `qemu/hw/arm/t113_g2d.c` | the T113's 2D accelerator, as far as the i7's screen program uses it: copying one picture onto another |
| `qemu/hw/arm/t113_wifi.c` | the Hi's Wi-Fi chip (AIC8800DC on SDIO) at the level its driver talks to it |
| `qemu/hw/arm/t113_rtl8189fs.c` | the K3's Wi-Fi chip (RTL8189FS on SDIO): registers, firmware download, and the air its driver expects |
| `qemu/hw/arm/gd32h737.c` | the K3's main controller chip (GD32H737, Cortex-M7), on top of the GD32F303 model |
| `qemu/hw/misc/scribbler_wifi_ap.c` | the access points both Wi-Fi models offer: an open network and a WPA2 one, with the four-way handshake |
| `qemu/hw/misc/scribbler_jpeg.c` | a baseline JPEG decoder for the T113's video engine |
| `qemu/hw/arm/gd32f303.c` | the printers' microcontrollers: GD32F303 (KE, K1 and Hi mainboards and tool heads) and GD32E230 (K1 bed) - clocks, GPIO, ADC, USART, timers; Creality's boot loader protocol where the printer asks for it |
| `qemu/hw/arm/printer_boards.c` | the simulated printer on the chips' pins, from a description file made from the printer's own Klipper configuration: axes, end and limit switches, stepper drivers' serial lines, heaters and thermistors, fans with their speed signals, CR-Touch, strain gauges and load cells (HX711, CS1237), accelerometers (ADXL345, LIS2DW), the filament cutter's lever |
| `qemu/hw/arm/usb_adapter.c` | a USB serial adapter a user plugs into any printer's USB socket (CH340, CDC ACM, FT232R or CP2102) with an RS-485 line of filament units behind it, and a tap of the line |
| `patches/qemu-11.1.3.patch` | the changes to QEMU's own files: see "Changes to QEMU itself" |

### The XBurst2 CPU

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

## Changes to QEMU itself

The machine models are new files; `patches/qemu-11.1.3.patch` is what had to change in
QEMU 11.1.3's own code for them, 67 files. Each change was made because Creality's firmware
ran into it, and is commented where it stands. They are this project's own; nothing here
has been offered to QEMU.

**Faults met in QEMU's code**

- *ARM, `SEV`/`WFE`* (`target/arm/tcg/op_helper.c`): a processor going to sleep in `WFE`
  could miss the `SEV` that was to wake it, because the wake-up was sent without the lock
  the sleeper waits under. Linux executes `SEV` in every `spin_unlock`: the Hi's two cores
  hung for ever, one holding a spinlock asleep with interrupts off. The event is now set
  for all processors and only one that sleeps in `WFE` is woken, under that lock.
- *MIPS, the Cause register* (`target/mips/system/cp0.c`): a guest's write to Cause was not
  under the lock that other threads raise interrupt lines under, so a line raised in
  between was lost. Creality's boot-logo program on the X2000's second core slept for ever
  on a timer interrupt.
- *USB, OHCI* (`hw/usb/hcd-ohci.c`): more than 32 packets on one endpoint in one frame was
  taken for a fault of the guest's and the controller declared dead. Two queued network
  frames at full speed are 48 packets: a USB network adapter died under its first large
  transfer. The rest now waits for the next frame.
- *USB, DWC2* (`hw/usb/hcd-dwc2.c`; the K1 family's controller): a device asking a suspended
  port to wake up - a hub that got a stick plugged in, after Linux had put the empty hub and
  the port to sleep - raised the port interrupt with no change bit set, which no driver can
  acknowledge: an interrupt storm, and the stick never found. It now drives resume and raises
  the wake-up interrupt as the hardware does, and the suspension ends when the driver ends
  the resume (the suspend and resume bits could never be cleared once set). And a channel
  the driver had disabled, or whose device was pulled out, kept its packet for another try:
  carried out later, its data went by DMA into a buffer the kernel had freed (seen as a
  kernel oops in an unrelated program after plugging sticks in and out). Such packets are
  now dropped, and taken back from the device where they were in flight.
  The model also said its core had no high-speed PHY, so Linux set itself up for full speed
  only (unlike the real chip); it now reports the UTMI+ PHY a high-speed core has. Transfers
  of up to 1536 bytes were cut into packets of the guest's packet size: a device of this
  computer (usb-host) keeps its own, and a USB 3 stick seen at full speed answered a 64-byte
  request with a 512-byte packet - overflow, babble, the stick reset three times a second,
  nothing read. Such INs are now asked of the device in its own packet size and the rest is
  handed out on the next ones. Split transactions (a full-speed device behind a high-speed
  hub's transaction translator) were not there at all; control, bulk and interrupt splits
  are done now (not isochronous).
- *USB mass storage* (`hw/usb/dev-storage.c`): when a SCSI command gave less data than the
  host's command block asked for, the stick padded the WHOLE packet the controller offered,
  not just up to the asked length. The DWC2 driver rounds an IN up to whole packets - 512
  bytes at high speed - so 512 bytes went by DMA into the kernel's 96-byte sense buffer, and
  the K1's kernel oopsed in an unrelated program (epoll in ubusd or udevd) a second after a
  stick was plugged in. It now pads only up to the asked length.
- *Allwinner SD host* (`hw/sd/allwinner-sdhost.c`): no answer from a card is reported as a
  timeout as well (loaders tell that from a bad answer); the DMA part's reset bit clears
  itself; "SDIO interrupt" was raised at the end of every DMA transfer and is now the card's
  own line (a new input, which the Wi-Fi chip drives).
- *Allwinner I2C* (`hw/i2c/allwinner-i2c.c`): the soft-reset bit stayed set, and every later
  write was ignored. It resets the transfer and clears itself, as Allwinner's driver expects.
- *Allwinner timer* (`hw/timer/allwinner-a10-pit.c`): the reload bit clears itself once the
  count is loaded; loaders wait for that.
- *The GMAC's PHY* (`hw/net/npcm_gmac.c`, also made buildable apart from the board it came
  with): after auto-negotiation the other end was said to offer nothing; it now offers 10 and
  100 Mbit/s, both duplexes.
- *16550 UART* (`hw/char/serial.c`, `serial-mm.c`): a byte the other end could not take yet
  was dropped after four tries, and while it waited the guest's further bytes overwrote the
  oldest in a 16-byte transmit FIFO (Ingenic's driver writes more at a time). A pad's line to a
  chip is a Unix socket that ~280 one-byte writes fill when the reader is a few ms late, and
  SimpleAF's firmware transfer to the K1's mainboard chip lost bytes in the middle. Opt-in per
  UART (`serial_mm_set_lossless`, set by the boards on their chips' and units' lines, not on
  consoles): the byte waits however long, and the transmit FIFO is 64 bytes.

**Speed**

- *ARM, the domain access register and the process ID* (`target/arm/helper.c`, `ptw.c`,
  `cpu.h`, `accel/tcg/cputlb.c`): Linux for ARMv7 without LPAE switches the user domain's
  access off and on around every system call, and writes CONTEXTIDR at every change of
  process; QEMU emptied all its address caches each time. Now what the caches hold is
  tracked: a domain gaining access costs nothing, one losing it takes out only its few
  pages, and a change of process leaves the kernel's cache alone while it holds global
  pages only. `SCRIBBLER_DACR_STATS=1` counts the cases.
- *ARM, finding the next block* (`target/arm/tcg/translate.c`, `hflags.c`,
  `accel/tcg/cpu-exec.c`, `tcg/tcg-op.c`): a jump through a register - every return from a
  function - and every call to another page went through a helper that looks the next
  translated block up, tens of millions of times a second. The look in the processor's jump
  cache is now in the translated code itself. `SCRIBBLER_TB_INLINE=0` switches it off,
  `SCRIBBLER_TB_VERIFY=1` checks every prediction it makes.
- *MIPS, position-independent translation* (`target/mips/tcg/translate.c` and others; see
  "The XBurst2 CPU" above).
- *MIPS, the guest's TLB* (`target/mips/tcg/system/tlb_helper.c`): its 288 entries were
  searched one by one for every address; now through an index. `SCRIBBLER_TLB_INDEX=0` gives the
  search back, `SCRIBBLER_TLB_CHECK=1` compares the two.
- *Emptying the translation cache* (`tcg/region.c`, `util/qht.c`, `accel/tcg/tb-maint.c`):
  it is done with every processor stopped, and freeing the trees and the hash table of a
  full cache took 100 ms of that. They are replaced by new ones and freed elsewhere.
- *SD cards* (`hw/sd/sd.c`): a multi-block transfer was handed over a byte at a call; now a
  block at a call.
- *An idle controller chip* (`accel/tcg/tcg-accel-ops-rr.c`, `icount-common.c`,
  `tcg-accel-ops-icount.c`, `util/qemu-timer.c`, `util/qemu-thread-posix.c`, `system/cpus.c`):
  with `-icount`, a processor waiting for its next timer handed over to the main loop, which
  set a timer of its own, woke at it and handed back - three threads woken and the big lock
  passed twice at every timer - and every run of the timers woke the main loop twice and the
  monitor's thread besides, none of which had anything to do. Now the processor's thread
  sleeps to its next timer itself, and only timer lists with a timer due are told. An idle
  Snapmaker U1's head chip went from 18 % of a host core to 3.6 %, its main chip from 24 % to
  8 %. Linux only; `SCRIBBLER_VCPU_SLEEP=0` gives the old way.

**Added**

- *Slowed time* (`system/cpu-timers.c`, `util/qemu-timer.c`): the machine's clock can pass
  slower than the host's by a factor that may change while it runs and that several
  emulators share through a file (`SCRIBBLER_SLOW`, `SCRIBBLER_CLOCK_FILE`) - a printer is several
  emulators with deadlines to keep against each other. The file must be the same one for
  all of them for as long as any runs.
- *The XBurst2 CPU* (`target/mips/cpu-defs.c.inc` and others; described above).
- `tcg_gen_goto_ptr` for a front end that has found the next block itself, a variant of the
  TLB flush that keeps chosen jump-cache entries, and the build entries for the new files.

## Network

The pad has no network hardware but its Wi-Fi chip, so that is the adapter: what the emulated
chip "receives over the air" is whatever network QEMU is given. Nothing given means QEMU's
built-in NAT (like VMware's NAT): the pad gets 10.0.2.15 by DHCP, reaches the internet through
the host, and is reached through forwarded ports. Any `-nic` option attaches to the chip:

    ./run.sh nebula,rotate=90 board.img -nic user,hostfwd=tcp:127.0.0.1:8080-:80    # the pad's web page on localhost:8080
    ./run.sh nebula,rotate=90 board.img -nic bridge,br=br0                          # on the LAN, like VMware's bridged mode
                                                                                    # (needs a bridge and QEMU's bridge helper)
    ./run.sh nebula,rotate=90 board.img -nic none                                   # no network behind "scribbler-open"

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

`scribbler lan ID ...` and the printer window's Job menu do the same for an emulated printer,
through whichever service it really has: Moonraker (port 7125) first, else Creality's service on
9999. While a printer runs, the launcher asks every so often what answers (`scribbler status ID`,
`"services"`): the job service, and the web page - Mainsail first, then Fluidd, then Creality's -
recognised by its page, on the printer's port 80, 4409 (SimpleAF's Mainsail) or 4408. Ports 80,
9999, 4408 and 7125 are at `net_port` and the three after it; 4409, added later, has a port of
its own (`net_more`), given at a printer's next start, so the others keep theirs.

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

Firmware is not part of this project and not in this repository. Creality's is fetched from
Creality's servers when a printer is made; Sovol's SV08 image is published by Sovol on Google
Drive only and has to be downloaded by the user. Snapmaker's U1 update is fetched from Snapmaker's
public server and checked against the SHA-256 this program knows it by. Firmware built by others
(the Snapmaker U1's Extended Firmware, GPL-3.0-or-later) is its own project's: the recipe that
installs it fetches a tagged release from that project's own releases, by its SHA-256.
