//! scribbler from the command line. `run` is what a started printer is: it keeps the printer's
//! emulators together until the board is switched off (the window starts printers this way).

use anyhow::{bail, Result};
use scribbler_core::machine::{self, Machine};
use std::path::Path;

mod console;
mod files;
mod jobs;
mod recipes;
mod tweaks;
mod usb;
mod attach;
mod can;

const USAGE: &str = "usage: scribbler <command>
  list                               the printers
  models [--all]                     the printers that can be made and have been seen to work; --all: also the
                                     untested ones, and those the emulator cannot run yet, with the reason
  create NAME MODEL [IMAGE] [boot=factory|nocryboot] [shell=on] [adb=on|ADBD] [without=LINK,LINK...] [print=P] [hardware=H]
                                     make a printer (from MODEL's firmware, or a copy of the eMMC image IMAGE).
                                     A printer with several firmware lines has a MODEL for each (see models).
                                     boot: the boot loader of a new Ingenic printer (the Nebula Pad's and the K1's
                                     families) - factory: Creality's, with the partition table from a factory package
                                     of the family (one at hand, or the Ender-3 V3 KE's or K1's, fetched from
                                     Creality); nocryboot: the nocry project's open loader, fetched from its releases.
                                     For development, on boards that have it (the Hi, K2, i7, K3; the Ingenic printers):
                                     a shell on the spare UART (the socket \"shell\" of the running printer), the adb
                                     daemon put on it (adb connect 127.0.0.1:PORT, see status; no password or key),
                                     start-up links switched off. adb=on: the daemon that comes with this program for
                                     the model's processor (nocry-adbd, in the packages' tools folder; `where --tools`
                                     lists them); adb=ADBD: a build of one's own (tools/hi/build-adbd.sh - with --mips
                                     for the Ingenic printers, --aarch64 for the SV08 and U1 - from the nocry
                                     repository's tools/adbd, with zig). The window's \"Developer access\" is adb=on shell=on. A printer that starts from NAND (the K3) gets them in its UBIFS overlay;
                                     adb_via=stick: on the firmware's USB-stick door. On the Ingenic printers adb goes
                                     over the serial line at once, and over the printer's own network: Ethernet at once,
                                     Wi-Fi once joined on its screen.
                                     On the Snapmaker U1 adb= also turns on Snapmaker's debug mode (/oem/.debug): an IP
                                     address and a status line on the screen, and changes to the system persist (the
                                     daemon lives there); a U1 made without adb= is as the update makes it
  where [--tools]                    the folder the printers are kept in; --tools: also the emulators, debugfs and the
                                     adb daemons this program would use, and where it looks for them
  timing [--emulators] [--seconds N]  how exact this computer's waits are and what a message between emulators costs;
                                     --emulators: also two chips' emulators with a small program of ours (no
                                     firmware needed): their clocks against this computer's, how far behind they
                                     run, the slow-down that makes, messages a second. For reports of a slow printer
  start ID | stop ID                 switch a printer on (it goes on running by itself) or off
  status ID                          what it is and what the simulated machine is doing
  control ID WORDS                   do something to the machine by hand: filament0=out, fan0=blocked,
                                     hotend_sensor=open, bed_heater=dead, bed_tilt_x=0.3, bed_bow=-0.2,
                                     bed_weight=6000 (grams put on the middle of a bed with load cells; 0 takes it off) ...
                                     and to a Snapmaker U1's tool heads and docks (the carriage fetches and returns them by itself):
                                     tool=0 (that head, 0 to 3, put onto the carriage by hand; tool=none: all in their docks, as at
                                     the start), head2=out (taken away, from its dock or off the carriage; =in: back in its dock),
                                     dock2=jam (its latch neither takes hold nor lets go: a pickup fails; =ok), plate=off (the build
                                     plate taken off the bed, as the offset calibration asks; =on), head2_offset=0.1/-0.05/0.02
                                     (where that head's nozzle sits against the carriage's place, mm in X/Y/Z), filament2=out (=in),
                                     mains=off (the mains cut: during a print the firmware's power-loss watch saves and stops; =on)
                                     and to its filament boxes: cfs1a=out (box 1, slot A: the spool taken out), =in,
                                     =empty (it runs out), =jam, =ok; cfs1=off (the box's cable pulled), =on
                                     and to a feed unit (CFS nano): nano_a=out (inlet A: the filament pulled out), =in, =empty,
                                     =jam, =clog (blocked beyond the unit), =ok; nano=off (its cable pulled), =on; a K3's spool tags: tag_a=off (not
                                     read), =on, tag_a=pla/FF0000/80 (another spool), tags=off (the readers' cable pulled), =on
  mods ID                            the parts that can be fitted, and the free pins
  mod ID MOD [key=value ...]         fit a part;  unmod ID MOD  takes it off
  set ID key=value ...               settings: name, network (none|wifi|ethernet|both; both: Ethernet and Wi-Fi at once, on
                                     the K1 Max - two networks of the emulator's, 10.0.2.0/24 and 10.0.3.0/24; the
                                     printer's ports here follow the one in use, status's net_via), rotate, lag_slow (time slows by itself up to
                                     this many times, 20; 1: never), slow, busy_slow, probe_slow (floors for a slow computer: throughout,
                                     while an accelerometer measures, while probing on another chip; none unless set),
                                     wifi (the Wi-Fi chip, on boards with a choice: aic8800dc|rtl8189fs|none)
                                     fast_heat (on|off, or 2..100: while Klipper holds a heater - nozzles, bed - at full
                                     power, heating from cold, it heats 20 times faster, or that many; once Klipper backs
                                     the power off near its target the heater is real again, so the approach, the holding
                                     and the PID are as on the printer; cooling is real. PID_CALIBRATE: only its first
                                     heat-up is faster, which Klipper does not use - the result is the real one)
                                     heat_scale (1..10: every heater heats AND cools that many times faster at every power.
                                     Klipper's PID was tuned for the real heater: from about 5 it overshoots and swings (at
                                     10 a K1's nozzle swings 211..227 C around 220), and PID_CALIBRATE gives values for the
                                     faster heater - leave it at 1 when calibrating).
                                     Both from the next start
                                     eth_trace (on|off: the K1 family on Ethernet (or both) - a trace of pins, clock gates, MDIO
                                     and the PHY into the printer's folder, eth-trace.log), eth_fault (off|pb28_phy_wedge:
                                     the K1 Max's Ethernet failure on the CFS-C firmware as a what-if - check_fw.py's MCU
                                     power pin PB28 also feeds the RTL8201F, which comes back with its reset line PC05 high
                                     and answers 0 on MDIO, link down for good, until PC05 is pulsed or the driver rebound).
                                     From the next start
                                     usb_hub (the K1 family and the Nebula Pad: the hub on the board in front of the USB
                                     socket - usb2: a USB 2.0 hub, high speed (480 Mb/s), as the board has, the default;
                                     usb1: a USB 1.1 hub, everything on the socket at full speed (12 Mb/s), to reproduce a
                                     slow set-up). From the next start
                                     hardware (stock: the machine is described from the stock configuration the printer
                                     was made with and its mods, for another firmware that writes its own printer.cfg
                                     such as SimpleAF; config: from the printer's own printer.cfg, the default)
                                     cfs (filament boxes, on printers that know them: on|off|1..4), cfs_slots (what is
                                     in them: 1A=pla/FF0000/80,1B=unknown,1C=none ...)
                                     cfs_kit (on|off: the K1 Series CFS Upgrade Kit on a K1, K1C, K1 Max or K1 SE - its tool
                                     head with the cutter lever, chute and wiper, its CH340 USB cable with the boxes behind it:
                                     then cfs, cfs_slots and cfs_emulation as for the Hi; for SimpleAF with AFC)
                                     feed_unit (the K3's filament feed unit, CFS nano: on|off), feed_unit_spools (the
                                     inlets with filament: ABCD, or fewer, or none), feed_unit_tags (the spools' tags:
                                     A=pla/FF0000/80,B=none ...; none; off: no board that reads them),
                                     feed_unit_emulation (model: the unit answers as its program would; firmware: the
                                     unit's own program from the printer's firmware, in an emulated chip - the K3's on
                                     RS-485, the SPARKX i7's on CAN),
                                     feed_unit_hardware (300|200: which board and program, with firmware, on a K3),
                                     cfs_emulation (model|firmware: the filament boxes as a model or running their own
                                     program from the printer's firmware, an emulator a box - the CFS of the Hi and the
                                     K2 family from fw/cfs, the SPARKX i7's CFS lite from fw/cfslite), cfs_mini (on|off: a CFS
                                     mini on the SPARKX i7's CAN bus, running its own program - there is no model of
                                     it; it is the box after the others: control ID cfs2a=out ...),
                                     feed_unit_program (package|blank: blank lets the printer write the program),
                                     screen (the SV08's screens, while it is off: knob - the knob LCD, the standard
                                     printer; stock - the same, the image untouched; touch - Sovol's 5-inch HDMI touch
                                     screen alone, with KlipperScreen (a framebuffer stands in for the HDMI display
                                     engine; touch over USB); both - the knob LCD and the touch screen)
                                     heat_soak (on|off: SimpleAF's heat soak in START_PRINT; live), skip_bed_mesh (on|off:
                                     a saved flat mesh at the print start; needs the printer agent, step 2): see tweak.
                                     chips (simulated|emulated: every controller chip of the printer as our own model of
                                     its Klipper firmware - no emulated processor, far less of this computer - or as its
                                     real firmware in emulation, the default), chip.NAME (the same for one chip: mcu,
                                     nozzle, bed as status lists them; any mix runs). The Creality GD32 chips on the
                                     board's serial ports; seen through a print on the K1C. A simulated chip gives out
                                     the dictionary of the printer's own firmware file; it has none of the firmware's
                                     faults, takes no new program, has no processor to overload, and stops with an
                                     error naming the command when Klipper sends one it has no model of (set that chip
                                     back to emulated). From the next start
                                     print=accurate|balanced|fast, hardware=emulated|mixed|simulated: the presets (below)
  tweaks ID [--json]                 the printer's tweaks: each with its state (read from Klipper or the settings), whether
                                     it can be changed now and why not, what it needs afterwards; a staged Klipper restart
  tweak ID NAME=VALUE ...            change a tweak's saved setting (VALUE default: back to its default) and apply it where
                                     it can be now: fast_heat=on|off|2..100 and heat_scale=1..10 (the emulator, from the
                                     next start), heat_soak=on|off (SimpleAF: SET_PIN PIN=Bed_Warp_Stabilisation, now and
                                     each time Klipper becomes ready), skip_bed_mesh=on|off (saved; using a flat profile at
                                     every print start needs the printer agent - step 2 - so it is not applied yet).
                                     print=..., hardware=...: a preset dial, as at create
  tweak ID --prepare skip_bed_mesh   store the flat bed mesh profile (G28 if needed, BED_MESH_CALIBRATE, BED_MESH_PROFILE
                                     SAVE=flat): staged for a Klipper restart, as SAVE_CONFIG writes it into printer.cfg
  tweak ID --restart                 the staged Klipper restart (SAVE_CONFIG), not while printing; waits until Klipper is
                                     back and says whether it came back ready (exit 2 if not)
                                     Presets (create ... print=P hardware=H, or set ID print=P): print=accurate (real
                                     heating, soak, meshing), balanced (fast_heat on only), fast (fast_heat on, heat_soak
                                     off, skip_bed_mesh on); hardware=emulated (filament units on their own firmware
                                     where the printer has one that can: cfs_emulation / feed_unit_emulation=firmware),
                                     mixed (the model's default), simulated (=model, and on the K1C chips=simulated).
                                     A dial reads \"custom\" once its settings are changed one by one
  log ID [WHICH [LINES]]             klippy, console, launch, pad, a chip's name, wire-<chip>; unit-console (the feed
                                     unit's own program's log) and unit, where it runs its own program
  console ID [shell]                 a terminal on the running printer's serial console - or, with \"shell\", on our root shell
                                     on the board's spare UART (a printer made with shell=on) - here, in this terminal.
                                     Ctrl-] leaves. One terminal at a time on a port: the launcher's Console / Shell tab
                                     or this, whichever came first
  adb ID [COMMAND]                   on a printer made with adb=ADBD: a shell through its adb service in this terminal
                                     (Ctrl-] leaves; it is told this terminal's size), or COMMAND run there: its output,
                                     its errors, its exit status as this program's (not with the old daemon of printers
                                     made before 2026-12, which does not tell it). No adb program is needed; one's own
                                     `adb connect 127.0.0.1:PORT` works beside it.
                                     On boards with a spare UART for it (all but the K3 and the SPARKX i8's own board) a
                                     printer made with nocry-adbd 0.2.0 or newer has adb on that UART too: there from the
                                     first start, with or without a network, on Wi-Fi joined or not. The printer's run
                                     holds the line and serves it on a port of this computer (status: adb_uart_port; for
                                     `adb connect` too). set ID adb_path=auto|serial|network: auto (the default) takes the
                                     line, and the network for push / pull of 256 KiB or more while its adb port answers
                                     as the same daemon - back to the line when the network breaks under a file. status
                                     says which ways are up (adb_paths). Where the board has one spare UART (the Hi,
                                     Ender-3 V4, SPARKX i7, SV08), adb has it and `console ID shell` is adb's shell
  adb-line ID [reconnect]            the state of the printer's adb line as its run sees it; reconnect: the line is let go
                                     and taken again, as by a run started anew
  ls ID [PATH]                       files on the running printer, through its adb service (a printer made with adb=ADBD):
  push ID [-n] LOCAL... FOLDER       a folder's names; files and folders of this computer into a folder of the printer;
  pull ID [-n] REMOTE... FOLDER      files and folders of the printer into a folder of this computer. Folders go with all in
  rm ID PATH... | mkdir ID PATH...   them; a file that is there is replaced (-n: left as it is); a link to a file goes as that
  mv ID FROM TO                      file, links to folders are not followed. rm removes folders with all in them, without asking
  usb ID                             the USB sticks plugged into the printer's USB socket (remembered with the printer
                                     until unplugged; in `status` too)
  usb ID plug FILE|FOLDER [ro] [name=LABEL] [size=SIZE] [wait]
                                     plug a stick in: into a running printer now (its firmware sees a stick being put
                                     in), into one that is off at its next start. FILE: a stick's image, used as it is
                                     (ro: the file stays untouched, what the printer writes is forgotten at unplug);
                                     refused while another printer has it. FOLDER: its files on a FAT32 stick made here
                                     (long names; a file of 4 GiB or more cannot be on FAT32 and is left out, said;
                                     size=: the stick's size, else the folder's plus 1 GiB), made anew at each start
                                     wait: until the running printer's Linux has mounted it (asked through adb, 20 s at
                                     most; status 1 if it has not). What plug, new and unplug are at is said as they
                                     go, a line a step, on the standard error
  usb ID new SIZE [fat32] [name=LABEL]
                                     a new blank FAT32 stick (64M or more), kept in the printer's folder, plugged in
  usb ID unplug SLOT|NAME|PATH       take it out: the printer's Linux is asked to unmount it first (through our adb,
                                     where the printer has it), then the stick is pulled. A FOLDER's stick is then
                                     copied back, as it is when the printer is switched off (not with ro): the stick's
                                     file system is checked first (FAT has no journal to replay) and nothing is copied
                                     from one that is not consistent (exit status 2; its image is kept); files new on
                                     the stick are copied into the folder, files the printer changed replace the
                                     folder's if those are as they were; where both changed, the printer's is put
                                     beside as \"NAME (from the printer).EXT\"; nothing in the folder is ever deleted
  usb ID pc                          this computer's own USB devices: vendor:product, name, bus and port, speed, what each
                                     is, and whether it can be given to the printer - if not, why (nothing is opened to
                                     find out)
  usb ID plug pc:VENDOR:PRODUCT|pc:BUS.PORT [keep] [--force]
  usb ID unplug pc:...|pcN           give a device of this computer to the running printer (the emulator takes it over;
                                     this computer does not have it meanwhile), and take it back. Given back by itself
                                     when the printer stops; plugged in again at the next start only with keep. Refused
                                     unless --force: keyboards and mice, hubs, a disk with something mounted (which
                                     mount is said) or that the system runs from, a network adapter that is up.
                                     Linux: you need permission on the device's node; for a device you have none on,
                                     the udev rule that gives it is printed, or `usb ID allow` gives it. Windows: only a
                                     device with the WinUSB driver on it (put there with Zadig, for that one device)
                                     can be taken; the list says which driver each has. macOS: storage, keyboards, mice
                                     and some cameras are not let go of without root. A real device answers in real
                                     time, a printer running slowed does not: devices with tight timing may misbehave
                                     while the status bar says \"x slower\"
  usb ID allow pc:VENDOR:PRODUCT|pc:BUS.PORT [always]
                                     Linux: a device you have no permission on given to you, the password asked by
                                     the desktop's own dialog (polkit's pkexec) or on this terminal: once - an ACL
                                     for you on its node until it is unplugged (setfacl); always - a udev rule for
                                     its vendor:product in /etc/udev/rules.d/70-scribbler-usb.rules (tee -a, then
                                     udevadm control --reload and udevadm trigger for it: up to three questions).
                                     Refused before anything is asked: what `plug` refuses. Without pkexec the
                                     commands to run as root are printed
  usb ID allowed                     the devices `allow ... always` has allowed
  usb ID forget VENDOR:PRODUCT       its rule taken out again (only the lines it added)
  attach ID                          what is plugged into the printer: its USB socket's sticks and adapters, each adapter's
                                     bus and the units on it, and what the printer's Linux made of each (/dev/ttyUSB0 ...)
  attach ID usb-rs485 [chip=ch340|cdc-acm|ft232r|cp2102] [name=NAME] [baud=230400] [force]
                                     plug a USB-to-RS-485 adapter into the printer's USB socket - any printer: into a
                                     running one now (its Linux sees the cable), else at its next start. Without chip=
                                     the first chip this printer's kernel has a driver for; a chip it has none for is
                                     refused with what it has (force: plugged in all the same). The printer gets the
                                     hardware only: the program on it that speaks to the bus is yours. Every byte on the
                                     line is written to run/NAME.tap (time, > from the printer, < to it, hex)
  attach ID cfs [to=NAME] [kind=model|firmware] [slots=A=pla/FF0000/80,B=none,...] [name=NAME]
                                     a Creality CFS box on that adapter's bus (up to four): kind=model is our model of
                                     the box (now, the adapter is pulled and put back), kind=firmware Creality's own
                                     program in an emulated chip (from the next start; the program comes from a Hi's or
                                     K2's firmware package unpacked on this computer). Boxes are numbered after the
                                     printer's own: `control ID cfs1a=out|in|empty|jam|ok`, `cfs1=off|on` and the
                                     status's \"cfs\" are theirs too. An attached box runs electrically only: it is not
                                     joined to the simulated machine, what it feeds reaches no tool head
  attach ID usb-can [name=NAME] [bitrate=500000] [force]
                                     plug a USB-to-CAN adapter (a candleLight: gs_usb, 1d50:606f) into the printer's USB
                                     socket: the printer's Linux makes a CAN interface of it (canN; the U1, the SV08 and
                                     the K1 CFS-C line have gs_usb; the stock K1 and the T113 printers have no CAN: refused).
                                     Behind it a CAN bus at bitrate= with scribbler's test peer on it (it acknowledges
                                     every frame). Classic CAN; nothing passes while the printer's interface is at
                                     another bit rate than the bus (error frames, said in `attach ID`)
  attach ID can-connector [bitrate=500000]
                                     the U1's CAN connector (its main chip's CAN, which the chip bridges to the printer's
                                     own can0) as a bus with the test peer, from the next start
  attach ID klipper-toolhead [to=BUS] [name=NAME]
                                     a Klipper toolhead board on a CAN bus (an adapter's or can-connector): an emulated
                                     STM32F103 running upstream Klipper built for CAN (tools/build-klipper-can.sh RATE
                                     builds it once), with a heater on PA1, a 100k thermistor on PA0 and a fan on PA8;
                                     its canbus_uuid is in `attach ID`. From the next start
  attach ID bltouch|crtouch|inductive|tap [on=PORT|CONTROL,SIGNAL|PIN] [x_offset=MM] [y_offset=MM] [z=MM]
            [spread=MM] [drift=MM_PER_C] [name=NAME] [replace|also]
                                     a bed probe on the tool head, beside the nozzle by x_offset/y_offset, wired to the
                                     printer's pins: BLTouch / CR-Touch (servo: control and signal pin), an inductive
                                     sensor (NPN, pulls its pin low over the metal bed), Voron Tap (the nozzle is the
                                     probe: z below 0, its pre-travel). z: the nozzle's height over the bed under the
                                     probe when it triggers (Klipper's z_offset); spread: its scatter (one standard
                                     deviation); drift: an inductive sensor's mm per degree of the bed over 25 C. on=:
                                     a named port (the KE's crtouch-port, the K1 family's nozzle-probe) or free pins as
                                     printer.cfg names them. A printer that has a probe attached refuses another unless
                                     replace (it comes off) or also (a second one); built-in probes stay. From the next
                                     start; `attach ID` shows the printer.cfg lines. Not built yet (said when asked):
                                     btt-eddy-duo, btt-eddy, cartographer
  attach ID webcam [name=NAME] [pos=X,Y,Z] [look=X,Y,Z] [fov=DEG] [res=WxH] [fps=N] [transfer=bulk|iso]
            [on=frame|head|bed] [render=auto|software] [identity=generic|creality] [force]
                                     a USB webcam (UVC; MJPEG and YUYV, 640x480 to 1920x1080, fps= and the usual lower
                                     rates; default 1280x720 at 15) that shows scribbler's picture of the printer from
                                     where it is placed: pos and look in mm (X, Y from the bed's front left corner, Z up
                                     from the bed at Z 0; on=head: from the nozzle, on=bed: from the bed's corner), fov: degrees top
                                     to bottom; defaults where the model's own camera is. Pictures are drawn only while
                                     the printer reads the stream (on the GPU where there is one, else in software),
                                     nothing for a camera nobody reads. identity=creality: the K1 family's stock camera
                                     service takes it as Creality's camera. name= of an attached camera changes it (moved
                                     at once); plugged in at once on a running printer
  can ID BUS send ID#DATA            the test peer sends a frame (cansend's words: 123#DEADBEEF, 12345678#00, 123#R)
  can ID BUS dump [--all] [--seconds N]
                                     the bus's frames as candump prints them, as they come (--all: from the start);
                                     who sent each (printer, peer, a unit or chip by name), and what did not pass and why
  can ID BUS bitrate N               the bus's rate, now and at later starts
  detach ID NAME                     take an adapter (with its units), a port, or one unit away
  attach --list                      what can be attached: adapters, their chips, units; each printer family's kernel drivers
  files ID | upload ID FILE          G-code files on the printer (upload: while it is off)
  gcode ID COMMAND                   a G-code command to the running printer's Klipper (over its network), and its answer
  messages ID [--follow]             what Klipper said and was told lately, as a console shows it (through Moonraker);
                                     --follow: then what comes, until the printer is off
  sound ID [--follow | --json | --wav FILE]
                                     the tones the printer's buzzer has made since it was switched on: when (the
                                     machine's time), which buzzer, pitch, duty, how long; --follow: and those to come;
                                     --wav FILE: as a sound file. The launcher's window plays them on this computer's
                                     sound card (set ID sound=on|off, sound_volume=0..100; not set: as its Preferences say)
For scripts and test jobs (exit status: 0 reached/passed, 1 timed out, 2 an error state, 3 could not be done):
  wait ID STATE [--timeout S] [--grace S] [--quiet]
                                     until the printer is: running | ready (Klipper ready) | idle (ready, not printing, no
                                     commands running) | printing | print-done (complete, cancelled or failed; also one that
                                     ended before) | off. Asks Moonraker about once a second; without it (stock K1 family),
                                     Klipper's own socket through our adb every 5 s; else Creality's LAN service.
                                     An error state - Klipper shut down or in error, the printer off - counts once it has
                                     lasted --grace (30 s; Klipper restarts itself at times while starting). Timeout 1 h;
                                     durations as 90, 90s, 40m, 1h30m. States as they change go to the error output
  run-test ID FILE.gcode [--timeout S] [--logs DIR] [--start \"START_PRINT ...\"] [--gcode CMD]...
                                     waits for Klipper idle, runs the --gcode commands (SET_PIN PIN=Bed_Warp_Stabilisation
                                     VALUE=0), uploads the file - with --start in place of its own START_PRINT/PRINT_START line,
                                     or first - starts it, waits until it has ended, collects the logs into DIR (as `logs`,
                                     plus result.json), and prints the result: state (complete, cancelled, error,
                                     klipper-error, off, timeout, not-ready, refused), seconds, print_seconds, errors seen
                                     (Klipper's error messages, its shutdown reason), the speed-up settings that were on
  logs ID DIR                        klippy.log and moonraker.log (from the printer, else from its storage), the serial
                                     console, every emulator's errors (*.err), motion.log, the start's log, the settings,
                                     the status and Klipper's messages, into DIR, with manifest.json; running or off
Snapshots, \"golden printers\" (kept in the work directory's snapshots; copy-on-write where the file system can):
  snapshot ID NAME [--note TEXT] [--took DURATION] [--speedups TEXT]
                                     keep the switched-off printer as it is: storage, chips' and units' flash and state,
                                     configuration, firmware copies, settings; with the date, the model, a note, how long it
                                     took to get the printer there (what each printer made from it saves) and the speed-ups on
  snapshots [--json]                 the snapshots
  create NAME from=SNAPSHOT [key=value ...]
                                     a new printer from a snapshot: its own id and, at its first start, its own ports;
                                     key=value: settings, as `set`
  restore ID SNAPSHOT --yes          put a switched-off printer back as the snapshot (of its model); its name and ports stay
  snapshot-import FOLDER NAME [--note TEXT] [--took DURATION]
                                     a copy of a switched-off printer's folder made by hand, into the snapshots (only read)
  snapshot-delete NAME
Recipes (scripted setup steps, shipped with this program; a user's own in <work>/recipes/*.json):
  recipe list [--json] | recipe show ID
                                     the recipes: which models, what each starts from, its golden printer's name
  recipe run PRINTER ID [name=value ...] [--hidden] [--verbose]
                                     run a recipe's steps on a printer of yours (screen taps checked against the screen
                                     app's own log, installers over adb, G-code, controls); name=value: its parameters
  golden make ID [--model M] [--as NAME] [--replace] [--keep] [--with-base] [--adbd FILE] [name=value ...]
                                     make a golden printer from your own firmware: a new printer (or one from the golden
                                     printer the recipe starts from; --with-base makes that first), the recipe run on it,
                                     a snapshot taken, the printer deleted (--keep: kept). A failed run keeps the printer,
                                     switched off. --adbd: an adb daemon of one's own for a new printer (else the one
                                     that comes with this program, as create's adb=on). Each run's log in <work>/recipe-logs
                                     Recipes for firmware built by others fetch it themselves: only a release that stays
                                     as it is, named in the recipe by its SHA-256 and size (u1-extended: the project's
                                     tagged release; update_file=FILE installs a file of yours in its place, as it is)
  golden list                        each recipe's golden printer and whether it has been made
  lan ID [--via creality|moonraker] status | files | send FILE | upload FILE | print NAME | pause | resume | stop |
         gcode CMD | nozzle N | bed N
                                     ask the running printer over its network: through Moonraker where it has it
                                     (as Mainsail would), else Creality's service (as Creality Print would); which
                                     answers is in status's services, with its web page (Mainsail, Fluidd, Creality's).
                                     --via (or $SCRIBBLER_LAN_VIA): that service on a printer with both (the Hi, the K2
                                     family, the K3). Through Creality's a change says in ack whether the printer
                                     reported it done
  describe PRINTER.CFG [FW-DIR] [model=MODEL] [CHIP=DONOR ...]
                                     the simulator's description of a Klipper configuration; model=: a model of
                                     models.json or a file with one (FILE.json); bed_mcu=nozzle_mcu:
                                     a chip without firmware of its own runs another's (as the Hi's does);
                                     --machine-file OUT: also the machine file made of it (SCRIBBLER_MACHINE_FILE=1:
                                     the description printed is the one made back from that machine file)
  hw ID [check|json|topology]        the printer's hardware as parts (its machine file, hardware.json): boards, chips,
                                     links and the parts on each chip's pins, as a tree; check: validated against the
                                     parts library (errors, warnings, info; exit 1 on an error); json: the file;
                                     topology: the emulators it makes. Read only. A printer made before machine files
                                     shows one made from its printer.json (not saved). At a start printer.json is made
                                     from the machine file instead of printer.cfg with SCRIBBLER_MACHINE_FILE=1 or
                                     `set ID machine_file=on` (otherwise as before)
  parts [chips|boards|devices|KIND] [ID]
                                     the parts library: chip families, boards, devices (KIND: driver, accel, probe ...);
                                     with an ID, that part's file
  install-update ID FILE            on a Snapmaker U1 that is switched off: install the update file FILE as an update on
                                     the printer does - both slots' boot and system partitions anew, the printer's own
                                     data (settings, calibrations, Wi-Fi, files) kept, the root file system's kept overlay
                                     cleared (adb, on a printer made with it, is put back). For Snapmaker's own updates of
                                     another version and for firmware built from them by others, which expects a printer
                                     that has run Snapmaker's: make the printer (or take one from=u1-stock), then install.
                                     `create NAME snapmaker-u1 FILE` makes a new, empty printer from such a file instead.
                                     It stands in for the firmware's own updater (the screen's, Fluidd's, or another
                                     firmware's update page), which cannot work here: that writes the other boot slot and
                                     restarts into it, and the emulator starts every printer from the first slot.
                                     A FILE that was not built by Snapmaker is said so in one line (\"note: this update
                                     file says it is ... It was not built by Snapmaker; scribbler goes on with it as it
                                     is.\") and installed all the same - by create too, which adds that a printer made
                                     straight from such a file may not start; status then has firmware_says.
                                     It is told by what the file says of itself (the version in its header, its packer,
                                     the version files in its root file system): no proof either way - an update file
                                     carries nothing that could prove who built it.
                                     Where the firmware runs an SSH server, its port 22 is at status's net_more \"22\".
                                     The recipe u1-extended does all this for the community's Extended Firmware
                                     (`golden make u1-extended`, from the golden printer u1-stock)
  delete ID
  run ID                             be the printer: start its emulators and stay until it is switched off
Printers are kept in $SCRIBBLER_WORK (see `scribbler where`).";

fn pairs(args: &[String]) -> serde_json::Value {
    let mut v = serde_json::json!({});
    for a in args {
        if let Some((k, val)) = a.split_once('=') {
            v[k] = match val.parse::<f64>() {
                Ok(n) if val.parse::<i64>().is_ok() => serde_json::json!(n as i64),
                Ok(n) => serde_json::json!(n),
                Err(_) if val == "null" => serde_json::Value::Null,
                Err(_) => serde_json::json!(val),
            };
        }
    }
    v
}

fn show(v: &serde_json::Value) {
    println!("{}", serde_json::to_string_pretty(v).unwrap_or_default());
}

fn main() {
    scribbler_core::paths::i_am_the_cli();
    let args: Vec<String> = std::env::args().skip(1).collect();
    if let Err(e) = go(&args) {
        eprintln!("scribbler: {e:#}");
        std::process::exit(1);
    }
}

fn go(args: &[String]) -> Result<()> {
    let cmd = args.first().map(String::as_str).unwrap_or("");
    let id = || -> Result<Machine> {
        match args.get(1) {
            Some(id) => Machine::open(id),
            None => bail!("which printer? (scribbler list)"),
        }
    };
    match cmd {
        "list" => {
            for m in machine::list() {
                println!("{:<24} {:<16} {}  {}", m.id, m.model()["name"].as_str().unwrap_or("?"), if m.running() { "running" } else { "off    " }, m.name());
            }
        }
        "models" => {
            let all = args.iter().any(|a| a == "--all");
            for m in machine::models_listed().as_array().into_iter().flatten() {
                if !all && m["state"] != "works" {
                    continue;
                }
                if m["can_make"] != true {
                    println!("{:<16} {:<16} {:<9} {}", m["id"].as_str().unwrap_or(""), m["name"].as_str().unwrap_or(""), m["state"].as_str().unwrap_or(""), m["why"].as_str().unwrap_or(""));
                    continue;
                }
                // a printer with several firmware lines: which this one is
                let line = match (m["lines"].is_array(), m["line"].as_str()) {
                    (true, Some(l)) => format!("; firmware line {l}"),
                    _ => String::new(),
                };
                println!("{:<16} {:<16} {:<9} firmware {}{line}", m["id"].as_str().unwrap_or(""), m["name"].as_str().unwrap_or(""), m["state"].as_str().unwrap_or(""),
                    if m["firmware_at_hand"] == true { "at hand" } else if m["can_fetch"] == true { "can be fetched" } else { "missing" });
            }
        }
        "timing" => {
            let value = |flag: &str| args.iter().position(|a| a == flag).and_then(|i| args.get(i + 1));
            let secs = value("--seconds").and_then(|s| s.parse().ok()).unwrap_or(10);
            let guest = value("--guest").map(std::path::PathBuf::from);
            scribbler_core::timing::report(args.iter().any(|a| a == "--emulators"), secs, guest.as_deref(), &mut std::io::stdout())?;
        }
        "where" => {
            println!("{}", scribbler_core::paths::work().display());
            if args.iter().any(|a| a == "--tools") {
                for name in ["qemu-system-mipsel", "qemu-system-arm", "qemu-system-aarch64", "qemu-system-riscv64"] {
                    match scribbler_core::paths::emulator(name) {
                        Ok(p) => println!("emulator {name}: {}", p.display()),
                        Err(e) => println!("emulator {name}: not found ({e})"),
                    }
                }
                println!("debugfs: {}", scribbler_core::paths::tool("debugfs").display());
                for l in scribbler_core::developer::report() {
                    println!("{l}");
                }
            }
        }
        "create" if args.iter().skip(2).any(|a| a.starts_with("from=")) => jobs::create_from(args, pairs)?,
        "create" => {
            let (Some(name), Some(model)) = (args.get(1), args.get(2)) else { bail!("create NAME MODEL [IMAGE] [boot=factory|nocryboot] [shell=on] [adb=on|ADBD] [without=LINK,LINK...]") };
            let (options, image): (Vec<String>, Vec<String>) = args[3..].iter().cloned().partition(|a| a.contains('=') && !Path::new(a).exists());
            let mut chosen = serde_json::json!({});
            // the two dials (print=accurate|balanced|fast, hardware=emulated|mixed|simulated): set once it is made
            let mut dials = serde_json::json!({});
            for o in &options {
                let (k, v) = o.split_once('=').unwrap();
                if scribbler_core::tweaks::dial_of(k, &serde_json::json!(v)).is_some() {
                    dials[k] = serde_json::json!(v);
                } else {
                    chosen[k] = serde_json::json!(v);
                }
            }
            let id = machine::create_with(name, model, image.first().map(Path::new), &chosen, &|l| println!("{l}"))?;
            if dials.as_object().is_some_and(|d| !d.is_empty()) {
                Machine::open(&id)?.set_settings(&dials)?;
            }
            println!("made: {id}");
        }
        "install-update" => {
            let Some(file) = args.get(2) else { bail!("install-update ID FILE") };
            machine::install_update(&mut id()?, Path::new(file), &|l| println!("{l}"))?;
        }
        "start" => {
            if let Some(note) = id()?.start()? {
                println!("{note}");
            }
        }
        "stop" => id()?.stop()?,
        "pause" => id()?.pause(true)?,
        "resume" => id()?.pause(false)?,
        "status" => {
            let m = id()?;
            let mut s = m.status();
            // the ways to its adb service, the network one tried now
            s["adb_paths"] = scribbler_core::adb::probe(&m);
            show(&s);
        }
        "hardware" => show(&id()?.hardware()),
        "control" => id()?.control(&args[2..].join(" "))?,
        "mods" => show(&id()?.mods()),
        "mod" => {
            let Some(m) = args.get(2) else { bail!("mod ID MOD [key=value ...]") };
            id()?.set_mod(m, true, pairs(&args[3..]))?;
        }
        "unmod" => {
            let Some(m) = args.get(2) else { bail!("unmod ID MOD") };
            id()?.set_mod(m, false, serde_json::Value::Null)?;
        }
        "set" => id()?.set_settings(&pairs(&args[2..]))?,
        "tweaks" => tweaks::list(args)?,
        "tweak" => tweaks::set(args, pairs)?,
        "log" => println!("{}", id()?.log(args.get(2).map(String::as_str).unwrap_or("klippy"), args.get(3).and_then(|n| n.parse().ok()).unwrap_or(60))),
        "files" => show(&id()?.files()),
        "upload" => {
            let Some(f) = args.get(2) else { bail!("upload ID FILE") };
            println!("stored as {}", id()?.upload(Path::new(f))?);
        }
        "gcode" => {
            if args.len() < 3 { bail!("gcode ID COMMAND") }
            show(&id()?.gcode(&args[2..].join(" "))?);
        }
        "messages" => jobs::messages(&id()?.id, args.iter().any(|a| a == "--follow"))?,
        "lan" => {
            // --via creality|moonraker: that service, whatever else the printer has (as $SCRIBBLER_LAN_VIA)
            let mut rest: Vec<String> = args[2.min(args.len())..].to_vec();
            let mut via = std::env::var("SCRIBBLER_LAN_VIA").unwrap_or_default();
            if let Some(i) = rest.iter().position(|a| a == "--via") {
                let Some(v) = rest.get(i + 1) else { bail!("lan ID --via creality|moonraker ...") };
                via = v.clone();
                rest.drain(i..i + 2);
            }
            let Some(action) = rest.first() else { bail!("lan ID [--via creality|moonraker] status|files|send FILE|upload FILE|print NAME|pause|resume|stop|gcode CMD|nozzle N|bed N") };
            show(&id()?.lan_via(action, &rest[1..].join(" "), &via)?);
        }
        "describe" => {
            let Some(cfg) = args.get(1) else { bail!("describe PRINTER.CFG [FW-DIR]") };
            let mut hints = scribbler_core::cfg::Hints::default();
            let mut fw = None;
            // the machine file (hw.rs): --machine-file OUT writes it; with SCRIBBLER_MACHINE_FILE=1 the description
            // printed is the one made from it (written out and read back), for comparing the two paths
            let mut model_v = serde_json::Value::Null;
            let mut machine_file: Option<&str> = None;
            let mut rest = args[2..].iter();
            while let Some(a) = rest.next() {
                if a == "--machine-file" {
                    machine_file = rest.next().map(String::as_str);
                    continue;
                }
                match a.split_once('=') {
                    // what a model knows besides (its chips' firmware files and families, fan signals ...)
                    Some(("model", id)) if !Path::new(a).exists() => {
                        // a model of models.json, or one in a file of its own (a model being written: model=FILE.json)
                        let model = if id.ends_with(".json") && Path::new(id).is_file() {
                            serde_json::from_str(&std::fs::read_to_string(id)?)?
                        } else {
                            let Some(model) = scribbler_core::machine::model(id) else { bail!("no model \"{id}\"") };
                            model
                        };
                        let stand_in = std::mem::take(&mut hints.stand_in);
                        hints = scribbler_core::cfg::Hints::of_model(&model);
                        hints.stand_in.extend(stand_in);
                        model_v = model;
                    }
                    Some((chip, donor)) if !Path::new(a).exists() => drop(hints.stand_in.insert(chip.to_string(), donor.to_string())),
                    _ => fw = Some(Path::new(a)),
                }
            }
            let (d, guesses) = scribbler_core::cfg::describe_with(Path::new(cfg), fw, &hints)?;
            let through = scribbler_core::hw::switched_on(&serde_json::Value::Null);
            if machine_file.is_some() || through {
                use scribbler_core::hw;
                let mut m = hw::import::from_description(&d, &hw::import::Context::of_model(&model_v))?;
                m["notes"] = serde_json::json!(guesses);
                let text = serde_json::to_string_pretty(&m)?;
                if let Some(f) = machine_file {
                    std::fs::write(f, format!("{text}\n"))?;
                }
                if through {
                    let back: serde_json::Value = serde_json::from_str(&text)?;
                    for g in &guesses {
                        eprintln!("guess: {g}");
                    }
                    show(&hw::compile::printer_json_upto(&back, hw::Stage::Config)?);
                    return Ok(());
                }
            }
            for g in guesses {
                eprintln!("guess: {g}");
            }
            show(&d);
        }
        "hw" => {
            use scribbler_core::hw;
            let m = id()?;
            let (file, own) = hw::of_printer(&m)?;
            match args.get(2).map(String::as_str) {
                None => {
                    if !own {
                        println!("(no machine file yet: this one is made from the printer's printer.json, not saved)");
                    }
                    for l in hw::show::tree(&file) {
                        println!("{l}");
                    }
                }
                Some("check") => {
                    let issues = hw::check::check(&file);
                    for i in &issues {
                        println!("{:7} {}: {}", i.level, i.at, i.what);
                    }
                    let errors = issues.iter().filter(|i| i.level == "error").count();
                    println!("{} error(s), {} warning(s){}", errors, issues.iter().filter(|i| i.level == "warning").count(),
                             if own { "" } else { " (a machine file made from printer.json, not the printer's own)" });
                    if errors > 0 {
                        std::process::exit(1);
                    }
                }
                Some("json") => show(&file),
                Some("topology") => show(&hw::compile::topology(&file)?),
                Some(other) => bail!("hw ID [check|json|topology]: not \"{other}\""),
            }
        }
        "parts" => {
            use scribbler_core::hw::library;
            let kind = args.get(1).map(String::as_str).unwrap_or("");
            if let Some(one) = args.get(2) {
                let folder = if library::KINDS.contains(&kind) { kind.to_string() } else { "devices".to_string() };
                let id = if folder == "devices" && !library::KINDS.contains(&kind) { format!("{kind}/{one}") } else { one.clone() };
                let Some(p) = library::get(&folder, &id).or_else(|| library::get(&folder, one)) else { bail!("no part \"{one}\" among {kind}") };
                show(p);
                return Ok(());
            }
            let list = library::list(kind);
            if list.is_empty() {
                bail!("no parts of kind \"{kind}\": chips, boards, devices, or a device kind ({})",
                      library::list("devices").iter().filter_map(|(id, _)| id.split('/').next()).fold(Vec::<&str>::new(), |mut a, k| { if !a.contains(&k) { a.push(k) } a }).join(", "));
            }
            for (id, p) in list {
                println!("{id:40} {}", p["name"].as_str().unwrap_or(""));
            }
        }
        "console" => console::run(&id()?, args.get(2).map(String::as_str).unwrap_or("console"))?,
        "adb" if args.len() > 2 => {
            use std::io::Write;
            // output and errors as they come, each to its own; the command's exit status is this
            // program's where the daemon tells it (nocry-adbd; android-tools' adbd does not: 0)
            let status = scribbler_core::adb::Connection::to(&id()?)?.exec(&args[2..].join(" "), &mut |err, b| {
                let _ = if err { std::io::stderr().write_all(b) } else { std::io::stdout().write_all(b).and_then(|_| std::io::stdout().flush()) };
            })?;
            if let Some(s) = status.filter(|s| *s != 0) {
                std::process::exit(s);
            }
        }
        "adb" => console::run(&id()?, "adb")?,
        "adb-line" => println!("{}", scribbler_core::adb::line(&id()?, args.get(2).map(String::as_str).unwrap_or("status"))?),
        "ls" => files::ls(&id()?, args.get(2).map(String::as_str).unwrap_or("/"))?,
        "push" => files::push(&id()?, &args[2.min(args.len())..])?,
        "pull" => files::pull(&id()?, &args[2.min(args.len())..])?,
        "rm" => files::rm(&id()?, &args[2.min(args.len())..])?,
        "mv" => files::mv(&id()?, &args[2.min(args.len())..])?,
        "mkdir" => files::mkdir(&id()?, &args[2.min(args.len())..])?,
        "usb" => usb::run(args)?,
        "attach" | "detach" => attach::run(args)?,
        "can" => can::run(args)?,
        "sound" => {
            // the tones the printer's buzzers have made since it was switched on; --follow: and those to come;
            // --wav FILE: the same as a sound file (the silences between them cut to a quarter second)
            let m = id()?;
            let run = m.run_dir();
            if let Some(file) = args.iter().position(|a| a == "--wav").and_then(|i| args.get(i + 1)) {
                let t = scribbler_core::sound::tones_of(&run);
                std::fs::write(file, scribbler_core::sound::wav(&t, 48000, 250.0))?;
                println!("{} tones in {file}", t.len());
            } else if args.iter().any(|a| a == "--json") {
                show(&serde_json::json!(scribbler_core::sound::tones_of(&run).iter().map(|t| serde_json::json!({
                    "source": t.source, "hz": t.hz, "duty": t.duty, "at_ms": t.machine_ms, "ms": t.ms, "here_ms": t.here_ms})).collect::<Vec<_>>()));
            } else {
                let mut log = scribbler_core::sound::Log::new(&run, false);
                let mut events = log.poll();
                let mut said = 0;
                loop {
                    let t = scribbler_core::sound::tones(&events);
                    // (a tone still sounding is said when it has ended)
                    while said < t.len() && (t[said].ms.is_some() || !args.iter().any(|a| a == "--follow")) {
                        println!("{}", scribbler_core::sound::tone_line(&t[said]));
                        said += 1;
                    }
                    if !args.iter().any(|a| a == "--follow") {
                        break;
                    }
                    std::thread::sleep(std::time::Duration::from_millis(100));
                    events.extend(log.poll());
                }
            }
        }
        "delete" => id()?.delete()?,
        "wait" => jobs::wait(args)?,
        "run-test" => jobs::run_test(args)?,
        "logs" => jobs::logs(args)?,
        "snapshot" => jobs::snapshot(args)?,
        "snapshots" => jobs::snapshots(args)?,
        "snapshot-import" => jobs::snapshot_import(args)?,
        "snapshot-delete" => jobs::snapshot_delete(args)?,
        "restore" => jobs::restore(args)?,
        "recipe" => recipes::recipe(args)?,
        "golden" => recipes::golden(args)?,
        "run" => scribbler_core::runner::run(&id()?)?,
        _ => {
            println!("{USAGE}");
            if !matches!(cmd, "" | "help" | "--help" | "-h") {
                std::process::exit(2);
            }
        }
    }
    Ok(())
}
