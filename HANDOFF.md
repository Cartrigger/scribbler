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
   hand-written instruction decoding. CPU/FPU/MSA ids and cache geometry are as read from the
   owner's Nebula Pad (`docs/board-cpu.txt`); the chip's FTLB (288 TLB entries) is not modelled.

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

## Touch (works since 2026-11-28)

`qemu/hw/mips/x2000_touch.c` models the Nebula's NS2009 resistive panel as an I2C slave at 0x48
on I2C4. The mouse is the finger (left button = pressed); coordinates come from running the
firmware's own calibration (`/etc/pointercal`) backwards so the pointer lands where the mouse is.
Verified: synthetic clicks (QMP `input-send-event`) choose languages on the first-start page and
"Next step" goes on.

What was learned fixing it (the earlier "pen interrupt never arrives" diagnosis was wrong):

- The pen line **is PC15**: `ns2009_ts_probe` calls `gpio_to_desc(0x4f)` (79), falling edge.
  The hard handler disables the IRQ when the line is low; the thread then polls the line and
  reads 0xe0/0xc0/0xd0 every ~20 ms until it is high. `Unbalanced enable for IRQ 74` at
  `ns2009_open` is the driver's own bug and harmless.
- Port C's flag reading 0 during a press proves nothing: the kernel acknowledges it at once.
- The real fault was above the kernel: a synthetic finger is perfectly still, the input core
  passes on only ABS values that changed, and the firmware's `/etc/ts.conf` has
  `skip nhead=1 ntail=1` (drops the first and last sample of a touch) — so nothing was left.
  The model now wobbles the readings from sample to sample like a real panel (see the file's
  header comment).
- `soc_gpio.ko` is only a `/dev` interface for pin functions; GPIO interrupts are in the kernel.
- Unix socket paths are limited to 107 characters: `cd` to the scratchpad and use relative
  socket names (`qmp.sock`), or Python's `connect` fails with "AF_UNIX path too long".
- A click script: `abs` x/y events (pixel * 32768 / 480 or / 272), then `btn` left down, 0.25 s,
  up, each as its own `input-send-event`.

The owner's guidance stands: **don't try to log in as root on the console** (a password-crack
attempt tripped a safety stop and is off-limits). Root is normally enabled from the touchscreen
under **Settings -> Root account information**. The KE image is the right one; the retail
Nebula Pad image has no console login.

## The planned order (from README)

1. Done: `-M nebula,rotate=90` (machine property `rotate`, 0/90/180/270 clockwise; the display
   turns the finished picture, touch maps the mouse back). The owner clicked through the
   first-start pages with it, up to "machine start-up in progress" (Klipper waiting for MCUs).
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

## The printer's MCU (researched 2026-11-28, nothing built yet)

The owner wants a simulated Ender-3 V3 KE mainboard (CR4NS200320C13: GD32F303RET6, MS35774
drivers) so Klipper gets past "machine start-up in progress". Facts found:

- KE root file system unpacked at `~/nocry-work/kerootfs/root` (the earlier `nebrootfs` is the
  Nebula Pad image, not the KE's). Creality's Klipper source for the KE:
  `~/nocry-work/creality-klipper-ke/src` (github.com/CrealityOfficial/Ender-3_V3_KE_Klipper).
- KE `printer.cfg` (`/usr/share/klipper/config/F005/`): one external MCU, `[mcu]` on
  `/dev/ttyS1` at 230400 baud, `restart_method: command`. `[mcu rpi]` is Klipper's Linux MCU
  process on the pad itself (`/tmp/klipper_host_mcu`; EEPROM on i2c.2, ADXL345).
  `S13mcu_update` (mcu_util) does nothing on a Nebula board.
- The mainboard firmware is in the image: `/usr/share/klipper/fw/F005/mcu0_001_G32-mcu0_005_000.bin`,
  a raw Cortex-M image linked at 0x08000000 (SP 0x20010000), 120 MHz, USART1 on PA2/PA3. Its
  Klipper dictionary is saved as `~/nocry-work/kerootfs/mcu0-dict.json` (76 commands).
- The nozzle-pressure probe ("prtouch_v2") is closed on both ends: `src/prtouch_v2_cm4.o` in
  the MCU and `prtouch_v2_wrapper...mipsel.so` in klippy. That is the argument for emulating
  the chip and running the shipped firmware, rather than re-implementing the protocol: only
  public hardware has to be modelled (HX711 on PA4/PC6, TMC2208-style UART on PB12/13/14,
  thermistors on PC4/PC5, endstops PA5/PA6, CR-Touch PC13/PC14, steppers, fans).
- The firmware's clock is DWT CYCCNT + SysTick (`src/generic/armcm_timer.c`); QEMU has
  STM32F1-style USART/ADC models and armv7m, but no CYCCNT, no GD32 clock/power registers.

The owner's Nebula Pad now runs KE 1.1.0.12 (flashed with `nocry restore`), standalone, no
printer attached. Builds may use `-j20` (the owner lifted the earlier limit on 2026-11-28).

## How the model is laid out

| File | Models |
| --- | --- |
| `qemu/hw/mips/x2000.c` | the two boards; boot ROM (load SPL from eMMC, or USB-boot wait) |
| `qemu/hw/mips/x2000_soc.c` | CPM, watchdog + TCU counter, RTC, INTC, core control unit (2nd core, mailboxes), system + per-core timers, GPIO, memory controller |
| `qemu/hw/mips/x2000_msc.c` | eMMC/SD host (QEMU SDHCI + Ingenic quirks: auto-CMD23, erase, stop-at-gap) |
| `qemu/hw/mips/x2000_dpu.c` | display controller + the window |
| `qemu/hw/mips/x2000_wifi.c` | BCM43430 Wi-Fi on SDIO, one open network to the net backend |
| `qemu/hw/mips/x2000_touch.c` | NS2009 touch on I2C4, mouse as finger |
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
