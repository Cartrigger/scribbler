# Handoff: nocry-vm

Written 2026-11-28 for a fresh session picking up this work. Read the README first for the
project's shape; this is the working context the README leaves out.

## What this is

A QEMU machine model for Creality's Ingenic X2000E boards (Nebula Pad, K1 mainboards), so
NebulaOS / SimpleAF / CrealityOS / nocryboot firmware can be run and watched without a board.
Its own repository: `~/my-projects/nocry-vm`. It is built on top of an unmodified QEMU 11.1.3.

The parent project `nocry` (`~/my-projects/nocry`) is the flasher/rescue tool for these boards;
this VM is a tool for its developers. Memory note: `nocry-vm.md` in the project memory dir.

## The three things the owner asked for, and where they stand

1. **A polished GUI tool (VMware/QEMU-like) for firmware developers.** Foundation laid: a window
   with the real screen, mouse-as-touch, a shared serial console. Not yet a friendly front end
   (no buttons, snapshots, image picker). This is step 7 below.
2. **Good enough for real-time use on X11/Wayland?** Yes. QEMU's GTK display works on both. The
   stock kernel measured ~1900-2600 BogoMIPS; the UI appears and animates. On a busy host it
   slows (the owner's machine was at load 12 from another project; see "Gotchas").
3. **X2000E as the primary CPU, missing instructions implemented.** Done, and "missing
   instructions" turned out to be a mischaracterisation — almost nothing needed writing. The
   `XBurst2` CPU is QEMU's MIPS32r5 + FPU64 + MSA with three documented quirks (README). No
   hand-written instruction decoding. CPU id 0x00132000 and cache/TLB sizes are from kernel
   source, NOT read from a board yet (ask the owner for `/proc/cpuinfo` when a board is up).

## Build, run, watch

```
cd ~/my-projects/nocry-vm
./build.sh                 # first run clones QEMU v11.1.3 to ~/nocry-work/vm, applies patches, builds
./run.sh nebula ~/nocry-work/vm/images/nebula-ke.img     # window + serial console in the terminal
```

- Binary: `~/nocry-work/vm/build/qemu-system-mipsel`. After editing a `qemu/hw/mips/x2000*.c`
  file, rebuild with `ninja -C ~/nocry-work/vm/build -jN qemu-system-mipsel` (the files are
  symlinked into the QEMU tree by `build.sh`; **edit them in this repo, not in the QEMU tree**).
- Changes to QEMU's own files (the `XBurst2` CPU, build glue) live in
  `patches/0001-*.patch`. After changing them in `~/nocry-work/vm/qemu`, regenerate with:
  `git -C ~/nocry-work/vm/qemu diff > patches/0001-x2000e-machine-and-xburst2-cpu.patch`.
- Test images: `~/nocry-work/vm/images/`. `pristine-nebula-ke.img` is untouched; **copy it
  before each run** (`cp --reflink=auto --sparse=always pristine-nebula-ke.img nebula-ke.img`),
  or run with `-drive ...,snapshot=on` for throwaway boots. First boot formats the data
  partitions (~15 s of the boot). The image was made with:
  `nocry restore --target FILE --os ~/nocry-work/firmware/Ender-3_V3_KE_1.1.0.12.ingenic --yes`.
- **Only the KE 1.1.0.12 image on the `nebula` machine has been tested.** The `k1` machine has
  never been started. NebulaOS / SimpleAF images have not been tried.

### Watching when driving from a non-interactive session

The run commands above put the console in your terminal. To both watch and send commands from a
headless agent session, use the serial hub (what the owner watches):

```
S=<scratchpad dir>
./run.sh nebula <img> -S \
  -chardev socket,id=ser,path=$S/ser.sock,server=on,wait=off \
  -monitor unix:$S/mon.sock,server,nowait \
  -qmp unix:$S/qmp.sock,server,nowait -d unimp,guest_errors -D $S/q.log
# but run.sh sets -serial; instead pass SERIAL=chardev:ser and the -chardev above. Then:
python3 tools/serial-hub.py $S/ser.sock $S/watch.sock $S/in.sock $S/ser.log
```

- The owner attaches read-only: `socat - unix-connect:$S/watch.sock`. What you send shows in
  yellow as `>>> ...`. Transcript appended to `$S/ser.log`.
- You send console input by writing a line to `$S/in.sock`.
- QEMU monitor: `echo "<cmd>" | socat - unix-connect:$S/mon.sock`. Useful:
  `xp/Nwx <addr>` (physical memory), `info registers -a`, `screendump $S/x.ppm`, `cont`.
- QMP (for synthetic touch): `tools`-style scripts in the scratchpad used
  `input-send-event` with `abs` x/y (0..32767 = 0..479 / 0..271) and a `btn` left down/up.
- Screenshots: `screendump` writes PPM; convert with PIL. The window is 480x272.

**Do not** `pkill -f qemu-system-mipsel` from Bash — it matches the tool's own shell. Use
`ps -C qemu-system-mipsel -o pid= | xargs -r kill`.

## What works (verified, KE 1.1.0.12 on `nebula`)

Full cold boot to Creality's UI: factory SPL -> boot-logo program on core 1 (its picture shows)
-> Linux 4.4.94 on both cores -> root fs mounted, data partitions formatted -> closed driver
modules load -> Wi-Fi firmware loaded into the emulated chip, `wlan0` up, `wpa_supplicant`
running -> all start-up scripts -> **the first-start language page appears in the window**
(~95 s on a busy host). A `getty` login prompt reaches the serial console.

## THE TASK IN FRONT OF YOU: touch is wired but a click does nothing

`qemu/hw/mips/x2000_touch.c` models the Nebula's NS2009 resistive panel as an I2C slave at 0x48
on I2C4. The kernel's `ns2009_touch.ko` finds it — the log shows
`input: ns2009 as /devices/i2c-4/4-0048/input/input0`. The mouse is the finger (left button =
pressed); coordinates come from running the firmware's own calibration (`/etc/pointercal`)
backwards so the pointer lands where the mouse is.

**The bug:** a synthetic click (QMP `input-send-event`) is not noticed. When the finger is held
down, port C's GPIO interrupt flag (monitor: `xp/1wx 0x10010250`) stays 0 and no I2C read
happens. So the **pen-down interrupt never reaches the driver**.

- At `ns2009_open` the kernel warns `Unbalanced enable for IRQ 74` — the driver's interrupt
  setup. That IRQ number / our pen-line wiring is the thing to get right.
- `x2000_touch.c` currently drives the pen line on **PC15** (`NS2009_GPIO_PEN = 2*32+15`), low
  while pressed. **This pin is a guess and is probably wrong.** The real line is hardcoded in
  `ns2009_touch.ko` (it is not in a device tree, and the module is loaded with only
  `i2c_bus_num=4`). Find it:
  - The `.ko` is MIPS; host `objdump` reports "MIPS R3000" and won't disassemble cleanly. Use
    the REA tools (this session has them: `mcp__rea__open_binary` on
    `~/nocry-work/nebrootfs/root/module_driver/ns2009_touch.ko`, then look at `ns2009_ts_probe`
    for `gpio_to_desc` / `devm_request_threaded_irq` / the GPIO number), or a mipsel objdump.
  - The driver uses `gpiod_get_raw_value`, `gpiod_to_irq`, `devm_request_threaded_irq`. Find the
    GPIO number it passes to `gpio_to_desc`, map it to port/pin (port = n/32, pin = n%32,
    ports A..E = 0..4), and set `NS2009_GPIO_PEN` to it.
- Once the pin is right: the driver requests the IRQ as edge or level; check `x2000_soc.c`
  `gpio_update()` raises the GPIO port's aggregate interrupt (`X2000_IRQ_GPIO0 - port`) when a
  configured pin's flag sets. The "unbalanced enable" warning may be benign (a warning, boot
  continues) or may point at the pin starting in the wrong level — verify the pen line reads
  "released" (high) at rest and goes low on press.
- Verify end to end: boot, hold a synthetic press over "English" on the language page
  (pixel ~95,70), confirm port C flag sets, I2C4 (`0x10054000`) sees a transfer, and the UI
  reacts. The QMP click scripts used during this session are gone (scratchpad); rewrite trivially.

The owner's guidance: **don't try to log in as root on the console** (a password-crack attempt
tripped a safety stop and is off-limits). Root is normally enabled from the touchscreen under
**Settings -> Root account information** — which needs touch working first. Debug touch through
the emulator (monitor/registers/QMP), not through a shell. The KE image is the right one; the
retail Nebula Pad image has no console login.

## After touch, the planned order (from README)

1. A way to turn the picture (the Nebula's panel is mounted sideways; "most people use NebulaOS
   in landscape" per the owner).
2. Wi-Fi beyond driver start: scan result, join, packet transfer are written in `x2000_wifi.c`
   but never seen working. One open network "nocry-vm" is meant to appear; joining it should
   bridge to QEMU's `-nic user`. The firmware issues a scan (`wl_run_escan` in the log) — follow
   that path.
3. nocryboot / nocry-rtos / the rescue kernel (same boot path, not run yet). Then the `k1`
   machine (never started — different console UART (2), touch is GT9xx not NS2009, different panel).
4. The hardware JPEG decoder (`helix-venc`): the firmware's boot animation uses it and gives up
   (`vpu_reset timeout`); harmless so far but needed for the animated splash.
5. USB (controller unmodelled: no adb, no flash drives) and USB boot mode, so `nocry` itself can
   drive the VM.
6. Stand-ins for the printer's MCUs on the serial ports (Klipper reports an error without them).
7. The front end: BOOT/power/"hold screen" buttons, snapshots, image management. This is the
   "polished GUI" the owner asked for.

## How the model is laid out

| File | Models |
| --- | --- |
| `qemu/hw/mips/x2000.c` | the two boards; boot ROM (load SPL from eMMC, or USB-boot wait) |
| `qemu/hw/mips/x2000_soc.c` | CPM, watchdog + TCU counter, RTC, INTC, core control unit (2nd core, mailboxes), system + per-core timers, GPIO, memory controller |
| `qemu/hw/mips/x2000_msc.c` | eMMC/SD host (QEMU SDHCI + Ingenic quirks: auto-CMD23, erase, stop-at-gap) |
| `qemu/hw/mips/x2000_dpu.c` | display controller + the window |
| `qemu/hw/mips/x2000_wifi.c` | BCM43430 Wi-Fi on SDIO, one open network to the net backend |
| `qemu/hw/mips/x2000_touch.c` | NS2009 touch on I2C4, mouse as finger (**the current bug**) |
| `patches/` | the `XBurst2` CPU and build glue in QEMU's own tree |

Register layouts come from Ingenic's GPL kernel (`~/nocry-work/linux`, the k1-debian tree) and
U-Boot (`~/nocry-work/uboot-src`), and from the traces nocry made (`~/my-projects/nocry/tools/
rtos-analysis`, `tools/nocryboot-analysis`). When hardware behaviour was inferred from what the
software waits for, the source file says so. Firmware/rootfs to read: `~/nocry-work/nebrootfs/root`
(Nebula), `~/nocry-work/k1rootfs/root` (K1).

## Gotchas learned this session

- The host was under heavy load (another project's soak test, load ~12), which made boots slow
  and once starved the VM. If boots crawl, check `uptime` and what's using CPU.
- A per-core timer with a tiny compare value (~1 us) will re-fire forever and starve the VM
  unless it stops while its flag is pending (fixed; see `core_ost_rearm`).
- `ei; eret` at the end of Ingenic's interrupt handlers must not take an interrupt between the
  two instructions (fixed in the XBurst2 patch; without it the boot-logo program hung on a busy
  host).
- Build with `-jN` sized to spare cores, not `-j20`, while the owner's other work runs.
