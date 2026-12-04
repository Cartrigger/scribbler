# The parts library and the machine file

Printers from parts, phase 1 (the design: `hw-config-design.md` in the work folder). A printer's
hardware is a **machine file** (`machines/ID/hardware.json`) made of **parts** from this library:
chip families, boards, devices. The code is `host/core/src/hw/`; `scribbler parts [kind]` lists
the library, `scribbler hw ID` shows a printer's machine file as a tree, `scribbler hw ID check`
validates it.

In phase 1 nothing visible changes: the machine file is made from what describes a printer today
(cfg.rs's description of its printer.cfg, the model's hints, its settings and attachments), and
printer.json is made back from it **byte for byte** (the gate: describe-all, the golden printers).
The simulator's tables (BoardDesc, World) are not changed until phase 2.

Every file is JSON, one part per file. A file's `id` is its path under its kind's folder without
`.json` (`chips/gd32f303.json` is `gd32f303`, `boards/creality/k1-mainboard.json` is
`creality/k1-mainboard`, `devices/driver/tmc2209.json` is `driver/tmc2209`). Every file says
where its figures come from (`sources`). A file added here is added to
`src/hw/library_files.rs` too (the files are compiled in; a test fails when one is missing), and
the library test validates every file against the schemas below.

## Chip families: `chips/<family>.json`

| key | | |
|---|---|---|
| `schema` | `"chip"` | required |
| `id`, `name`, `about` | the family as printer.json names it (`gd32f303`), what it is called | |
| `core`, `clock_hz` | `"cortex-m4"`, 120000000 | |
| `ports`, `pins_per_port` | `"A-G"` or `"A-D,F"`: the GPIO ports; 16 | or `pins`: a list of pin names for a chip not named by ports |
| `virtual_note` | a port a firmware uses that the chip does not have (the K3's motor port J) | |
| `adc` | `{"PA0": 0, ...}`: each analogue input pin and its channel **as the simulator numbers it** (cfg.rs) | |
| `peripherals` | `{"usart0": {"tx": ["PA9", "PB6"], "rx": [...]}, "spi0": {...}, "i2c0": ..., "can0": ..., "usbd": ...}`: each signal and the pins it can be on | |
| `emulator` | `{"program": "qemu-system-arm", "machine": "printer-boards", "family": ..., "model": the C file}` | required |
| `simulated` | true where the simulated chip (klipper_sim) runs this family | |
| `klipper_mcu` | the firmware dictionary's MCU names that mean this family | |
| `sources` | datasheets, the code that numbers its pins | required |

## Boards: `boards/<maker>/<board>.json`

| key | | |
|---|---|---|
| `schema` | `"board"` | required |
| `id`, `name`, `about` | | |
| `chips` | `[{"id": "mcu", "family": "gd32f303"}]` (a SoC's own core: `"core": true`) | required, except a host board |
| `host` | `{"board": "t113", "variant": "k2"}`: a host board (the SoC that runs Linux and Klipper) and its boards.json entry, which keeps its emulator and machine options | host boards only |
| `fits` | `[{"model": "k1c", "chip": "mcu"}]`: the models (models.json ids) whose chip of that name sits on this board | |
| `connectors` | `{"X-STOP": {"pins": {"signal": "PA5"}}, "BLTOUCH": {"pins": {"control": "PC13", "signal": "PC14"}}}`: connectors as printed on the board, their pins by signal | where known |
| `labels_known` | false where the board's printed labels are not known yet (then `connectors` is empty and parts are wired by the chip's pin names) | |
| `pins` | `{"PA5": {"uses": ["stepper_x stop (k1, k1c)"]}}`: what the models' stock configurations put on each pin | |
| `soldered` | `[{"part": "driver/tmc2209", "for": "stepper_x", "pins": {"tx": "PB12", "rx": "PB12", "diag": null}}]`: parts fixed on the board | |
| `power` | `{"in_v": 24}` | where known |
| `firmware` | how its firmware is built (the CAN tool head: `tools/build-klipper-can.sh`) | |
| `sources` | the vendor's pin diagram, the stock printer.cfg it was read from | required |

## Devices: `devices/<kind>/<device>.json`

| key | | |
|---|---|---|
| `schema` | `"device"` | required |
| `id`, `kind`, `name`, `about` | `kind` is the folder: motor, driver, heater, thermistor, fan, led, io, display, sound, accel, probe, load-cell, board, endstop, filament, sensor, power, toolchange, toolhead, mod, unit | required |
| `machine_kinds` | the machine file's part kinds this device can be (below) | required |
| `pins` | `{"step": {"dir": "out"}, "adc": {"dir": "analog"}}`: its wiring roles - the names its pins have in a part's `sim` - each `out`, `in`, `analog`, `bidir` or `bus` | |
| `params` | its figures and their defaults | |
| `interface`, `drive` | `uart`/`spi`/`i2c`; for a motor `driver`, `hbridge` or `closed-loop` (the three motor drives) | |
| `sources` | | required |

## The machine file: `machines/ID/hardware.json`

(machine.json beside it is the printer's record - name, model, settings, attachments - and stays
as it is.)

```json
{
  "format": 1,
  "model": "ender3-v3-ke",
  "title": "Creality printer, from F005/printer.cfg",
  "kinematics": {"type": "cartesian", "travel": [[0, 0], [0, 0]], "sensorless": false, "height": 246.0, "start": [110.0, 112.5, 20]},
  "bed": {"size": [220.0, 225.0], "gauge_per_mm": 150000},
  "boards": [
    {"id": "host", "part": "creality/nebula-pad", "host": true, "chips": [], "options": {"network": "wifi"}},
    {"id": "main", "part": "creality/ke-mainboard",
     "chips": [{"id": "mcu", "family": "gd32f303", "firmware": "mcu0_001_G32-mcu0_005_000.bin", "run": "emulated"}]}
  ],
  "links": [{"from": "host", "via": "uart1", "to": "mcu", "serial": "/dev/ttyS1"}],
  "parts": [
    {"id": "stepper_x", "kind": "stepper", "part": "motor/stepper", "joint": "x",
     "sim": {"step": "mcu:PC2", "dir": "mcu:PB9", "stop": "mcu:PA5", "dir_low_is_up": true, "steps_per_mm": 80.0,
             "driver": "stepper_x_driver", "stop_at": -12.0, "stop_high": false}},
    {"id": "hotend", "kind": "heater", "use": "hotend", "part": "heater/hotend", "sim": {"pin": "mcu:PA1", "adc": "mcu:PC5"}}
  ],
  "toolheads": [{"id": 0, "heater": "hotend", "offset": [0.0, 0.0, 0.0]}],
  "firmware_config": {"printer.cfg": "manual", "hardware_from": "config"},
  "notes": ["heaters: 60 W hotend, 300 W bed"]
}
```

| key | | |
|---|---|---|
| `format` | 1 | required |
| `model` | the models.json id it was made from | |
| `title` | printer.json's `name` | |
| `kinematics` | `type`: cartesian, corexy (corexz, delta, hybrid_corexy, idex are names `check` knows and refuses until phase 6); the machine's figures: `travel` (where the frame stops X and Y, sensorless homing), `frame_give`, `sensorless`, `z_stall_at`, `height`, `start` (the head's place at power-on), `gantry_points` (an n-Z gantry); `corexy` only where it differs from the type | required |
| `bed` | `size`, `gauge_per_mm` (how stiff the bed or nozzle is against its load cells), `probe_offset` | required |
| `boards` | in order; each `{"id", "part": a library board, "host": true for the SoC's board, "options": the host board's settings (network, wifi, usb_hub, screen, rotate), "chips": [...]}` | required |
| a chip | `{"id": its name in the printer (mcu, nozzle, bed, e0, extra_mcu), "family": a library chip, "firmware": its file in the printer's fw/, "run": "emulated" \| "simulated" \| "absent" (named by the configuration, no firmware: left out), "core": true for the SoC's own core, "stand_in": {"of", "as"} (runs another chip's firmware), "klipper": its name in printer.cfg where it differs}` | |
| `links` | how chips are joined: `{"from": "host", "via": "uart7" \| "usb" \| "none", "to": chip, "serial": the device Klipper opens}`; a chip's RS-485 line to boards behind it: `{"from": chip, "via": "rs485", "to": ..., "data": the boards.json data file}` | required |
| `parts` | in order (the order of printer.json's lists); each below | required |
| `toolheads` | `[{"id", "heater", "offset": [x, y, z]}]`: the hot ends by coordinates (informative in phase 1; the U1's from its docks) | |
| `units` | filament units from the settings: `{"setting", "value", "part"}` | |
| `attachments` | from machine.json: `{"kind": "adapter" \| "unit" \| "probe" \| "camera", "record": as kept, "pins": [references], "mount", "pose"}` | |
| `firmware_config` | `{"printer.cfg": "manual", "hardware_from": "config" \| "stock"}` (phase 3: "ask", design 2.5) | required |
| `sim_settings`, `heat` | the simulator settings (fast_heat, heat_scale) and what `prepare` made of them | |
| `notes` | what cfg.rs guessed (printer.json's `guesses`; `notes_in_description`: true where printer.json had them) | |
| `sim_order` | printer.json's keys in its own order, only where compile would not make that order by itself | |

### A part

| key | | |
|---|---|---|
| `id` | unique in the machine file (`stepper_x`, `stepper_x_driver`, `hotend`, `fan0`, `accel_x` ...) | required |
| `kind` | below | required |
| `use` | which one of a kind: heater `hotend` / `bed` / `extra-hotend`; thermistor `chamber` / `room`; probe `touch` / `switch` / `pad`; accelerometer `legacy` (printer.json's single `accel`) / `spi`; fixed-level `low` / `high` | |
| `part` | the library device (`driver/tmc2209`) | |
| `joint` | a stepper's joint: x, y, z, e | |
| `mount`, `pose` | what it is fixed to - `frame`, `head`, `bed` - and where: `{"offset": [x, y]}` (a probe) or `{"pos": [x, y, z], "look": [x, y, z]}` (a camera): one notion for probes, accelerometers and cameras | |
| `key` | for an entry of a map (`held_low`'s "0", `thermistor_tables`' "hotend") | |
| `stage` | `kit` (the fitted mods', hardware_mods.rs), `start` (`prepare`'s from the settings), `run` (the run's attached probes); config (cfg.rs's) when absent | |
| `empty`, `whole` | an empty list of printer.json kept as such; a value that is not an object | |
| `sim` | **what the simulator reads today**, its fields in printer.json's order, with the wiring as references (below). Phase 2 replaces it with the part's own parameters | required |

**References.** A pin is `"chip:PIN"` - the chip by its id, the pin as the chip names it
(`"mcu:PA5"`, `"nozzle:PB7"`) - or `"chip:LABEL"` / `"chip:CONNECTOR.signal"` by the board's
connectors. An analogue input is its pin: `"adc": "mcu:PC5"` (printer.json's `adc_mcu`,
`adc_channel`) or `"analog_in": "e0:PB1"` (printer.json's `mcu`, `channel`); the channel comes from
the chip family's `adc`. A motor's driver is the driver part's id (`"driver": "stepper_x_driver"`;
null: none of the chip's). printer.json numbers all of these; the machine file names them.

**Kinds** (printer.json key they make): stepper (`axes`), stepper-driver (`drivers`), heater
(`hotend`, `bed`, `hotends`), thermistor (`chamber`, `thermistors`), thermistor-table
(`thermistor_tables`), probe (`touch`, `probe`, `pad`), attached-probe (`probes`), load-cell
(`gauges`), test-trace (`wire`), fan (`fans`), led-strip (`leds`), display (`lcd`), buzzer
(`buzzer`), fixed-level (`held_low`, `held_high`), accelerometer (`accel`, `accels`,
`accel_spi`), io-expander (`i2c`), z-motor (`z_motors`), and the per-printer mechanisms as part
kinds with their parameters: cutter-finder (`cutter`), cutter-switch (`cut_switch`,
`cut_switch_high`), nozzle-wiper (`wiper`), z-limit-switches (`z_limits`), filament-selector
(`selector`, the i8), tool-changer (`changer`, the K3), x-stop (`x_stop`, the K3), eddy-coil
(`eddy`, the K3), tool-docks (`docks`, the U1), nozzle-coil (`coils`, the U1), mains-watch
(`mains`, the U1), feeder-wheels (`feeders`, the U1), park-sensor (`analog`, the U1), mod-kit
(`kit`, the K1 CFS kit), box-coupling (`box`); unit (settings' filament units); unknown (a key of
printer.json this program does not know yet, kept as it is under `"key"`, `"sim": {"value"}`).

### Validation (`scribbler hw ID check`)

Errors only for what cannot run: an unknown format, kinematics the simulator does not move, a
board, chip family or device not in the library, a chip with no line to the SoC, a pin the chip
has not, an analogue input on a pin without one, a reference to a chip not fitted, a driver that
is not there, a simulated chip of a family with no simulated engine, a machine file that does not
compile. Warnings: a pin used by two parts (often on purpose: a test trace, a stall line), a part
of the wrong kind, a chip not the board's. Info: a key kept as it is, a board without a part.
