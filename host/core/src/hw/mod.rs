//! Printers from parts, phase 1 (~/scribbler-work/src/hw-config-design.md): a printer's hardware
//! as a **machine file** (`machines/ID/hardware.json`) - its boards with their chips, the links
//! between them, and its parts with explicit wiring to the chips' pins - over a **parts library**
//! in the repository (host/core/parts/: chip families, boards, device kinds; parts/README.md has
//! the schemas).
//!
//! In this phase nothing visible changes:
//! - `import` makes a machine file from what describes a printer today: the description cfg.rs
//!   makes from printer.cfg and the model's hints (plus the boards behind a chip), and the
//!   printer's settings and attachments.
//! - `compile` turns a machine file and the library back into **exactly today's printer.json**
//!   (byte for byte: the gate) and into the emulators' topology (one emulator per chip, its
//!   machine options and its line to the SoC), as a structure.
//! - `check` validates a machine file against the schema and the library; `show` draws it as a
//!   tree (`scribbler hw ID`); `library` holds the parts (`scribbler parts`).
//! - `prepare` (machine.rs) makes printer.json from the machine file instead of printer.cfg when
//!   the switch is on (`SCRIBBLER_MACHINE_FILE=1`, or the setting machine_file=on); the old path
//!   stays the default. A printer made from now on gets its machine file at creation.
//!
//! The simulator's tables (BoardDesc, World in printer_boards.c) are not changed here: each part
//! keeps, under "sim", the fields the simulator reads today - with pins written as "chip:PIN"
//! (the chip by its name in the printer, the pin as the chip names it, or a label of its board's
//! connectors), analogue inputs as the pin (not a converter's channel number) and motor drivers by
//! the driver part's id (not an index). Phase 2 (World v2, part instances) replaces "sim" with
//! the parts' own parameters.

pub mod check;
pub mod compile;
pub mod import;
pub mod library;
pub mod show;

use serde_json::Value;
use std::path::Path;

/// The machine file's format version.
pub const FORMAT: u64 = 1;

/// The machine file's name in a printer's directory (machine.json is the printer's record:
/// name, model, settings, attachments - not its hardware).
pub const FILE: &str = "hardware.json";

/// printer.json made from the machine file at a start instead of from printer.cfg: this
/// environment variable = 1 (for every printer started by this program) ...
pub const SWITCH_ENV: &str = "SCRIBBLER_MACHINE_FILE";
/// ... or this setting = "on" (one printer: `scribbler set ID machine_file=on`).
pub const SWITCH_SETTING: &str = "machine_file";

/// Is the machine-file path switched on for a printer with these settings?
pub fn switched_on(settings: &Value) -> bool {
    let env = std::env::var(SWITCH_ENV).map(|v| v == "1" || v.eq_ignore_ascii_case("on")).unwrap_or(false);
    let set = matches!(&settings[SWITCH_SETTING], Value::String(s) if s == "on") || settings[SWITCH_SETTING] == true;
    let off = matches!(&settings[SWITCH_SETTING], Value::String(s) if s == "off");
    (env || set) && !off
}

/// A printer's machine file, if it has one.
pub fn load(dir: &Path) -> anyhow::Result<Option<Value>> {
    let f = dir.join(FILE);
    if !f.is_file() {
        return Ok(None);
    }
    let v: Value = serde_json::from_slice(&std::fs::read(&f)?).map_err(|e| anyhow::anyhow!("{}: {e}", f.display()))?;
    Ok(Some(v))
}

/// Writes a printer's machine file (through a new file, so that a reader never sees half of it).
pub fn save(dir: &Path, hw: &Value) -> anyhow::Result<()> {
    let tmp = dir.join(format!("{FILE}.new"));
    let mut text = serde_json::to_vec_pretty(hw)?;
    text.push(b'\n');
    std::fs::write(&tmp, text)?;
    std::fs::rename(&tmp, dir.join(FILE))?;
    Ok(())
}

/// What `prepare` hands on, after cfg.rs's description of printer.cfg and the boards behind its
/// chips (`d`, `guesses`): the same, by default; with the switch on, the description made from the
/// printer's machine file. The machine file is written (imported from `d`, the settings and the
/// attachments) where it is missing: always for a printer never started yet (a new one, or one
/// just made from a snapshot taken before machine files), and for any printer with the switch on.
/// With the switch off nothing here can stop a start: a machine file that cannot be written is a
/// warning, and the description is cfg.rs's.
pub fn at_start(m: &crate::machine::Machine, d: Value, guesses: Vec<String>) -> anyhow::Result<(Value, Vec<String>)> {
    let settings = &m.meta["settings"];
    let on = switched_on(settings);
    let missing = !m.dir.join(FILE).is_file();
    if missing && (on || m.meta["started"].is_null()) {
        let made = of_description(m, &d, &guesses).and_then(|hw| save(&m.dir, &hw));
        if let Err(e) = made {
            if on {
                return Err(e.context("the machine file (hardware.json) could not be made"));
            }
            eprintln!("warning: the printer's machine file (hardware.json) could not be made ({e:#}); the start goes on without it");
        }
    }
    if !on {
        return Ok((d, guesses));
    }
    let mut hw = load(&m.dir)?.ok_or_else(|| anyhow::anyhow!("no machine file (hardware.json)"))?;
    // what the settings and attachments say, as they are now
    let before = hw.clone();
    import::settings(&mut hw, settings, &m.model());
    import::attachments(&mut hw, &m.meta["attachments"]);
    if hw != before {
        save(&m.dir, &hw)?;
    }
    let made = compile::printer_json_upto(&hw, Stage::Config)?;
    if made != d {
        eprintln!("note: printer.json is made from the machine file (hardware.json), which differs from what printer.cfg says now: the machine file is what counts");
    }
    let notes = hw["notes"].as_array().into_iter().flatten().filter_map(|g| g.as_str().map(str::to_string)).collect();
    Ok((made, notes))
}

/// A printer's machine file from its description as cfg.rs makes it (with the boards behind its
/// chips), its guesses, settings and attachments.
pub fn of_description(m: &crate::machine::Machine, d: &Value, guesses: &[String]) -> anyhow::Result<Value> {
    let cx = import::Context { model: m.model(), settings: m.meta["settings"].clone(), attachments: m.meta["attachments"].clone() };
    let mut hw = import::from_description(d, &cx)?;
    if !guesses.is_empty() {
        hw["notes"] = serde_json::json!(guesses);
    }
    import::settings(&mut hw, &cx.settings, &cx.model);
    import::attachments(&mut hw, &cx.attachments);
    Ok(hw)
}

/// A printer's machine file, or - for a printer that has none (made before machine files, or never
/// started) - one made now from its printer.json, settings and attachments, not saved. (the file,
/// whether it is the printer's own)
pub fn of_printer(m: &crate::machine::Machine) -> anyhow::Result<(Value, bool)> {
    if let Some(hw) = load(&m.dir)? {
        return Ok((hw, true));
    }
    let d = m.desc();
    if d.is_null() {
        anyhow::bail!("this printer has neither a machine file nor a description (printer.json) yet: start it once");
    }
    let cx = import::Context { model: m.model(), settings: m.meta["settings"].clone(), attachments: m.meta["attachments"].clone() };
    let mut hw = import::from_description(&d, &cx)?;
    import::settings(&mut hw, &cx.settings, &cx.model);
    import::attachments(&mut hw, &cx.attachments);
    Ok((hw, false))
}

/// A pin in the description's form, "N:PXn" -> (N, "PXn").
pub(crate) fn desc_pin(s: &str) -> Option<(usize, &str)> {
    let (n, pin) = s.split_once(':')?;
    let n: usize = n.parse().ok()?;
    is_port_pin(pin).then_some((n, pin))
}

/// "PA5", "PJ12": a pin as a GD32/STM32/AT32 names it (port letter, number).
pub(crate) fn is_port_pin(pin: &str) -> bool {
    let b = pin.as_bytes();
    b.len() >= 3 && b.len() <= 4 && b[0] == b'P' && b[1].is_ascii_uppercase() && pin[2..].chars().all(|c| c.is_ascii_digit())
}

/// A reference in a machine file, "chip:PIN" or "chip:LABEL" -> (chip, pin or label); the chip
/// part is a name (lower case, digits, "_").
pub(crate) fn split_ref(s: &str) -> Option<(&str, &str)> {
    let (chip, rest) = s.split_once(':')?;
    let ok_chip = !chip.is_empty() && chip.chars().next().is_some_and(|c| c.is_ascii_lowercase())
        && chip.chars().all(|c| c.is_ascii_lowercase() || c.is_ascii_digit() || c == '_');
    let ok_rest = !rest.is_empty() && rest.chars().all(|c| c.is_ascii_alphanumeric() || "-_.+/".contains(c));
    (ok_chip && ok_rest).then_some((chip, rest))
}

/// Where a printer.json key comes from and what a part of it is.
#[derive(Clone, Copy, Debug, PartialEq)]
pub(crate) enum Shape {
    /// one object (or value) under the key
    One,
    /// an array of them, a part each
    Many,
    /// an object of key -> value (a pin): a part each, its "key" and "sim": {"pin": ...}
    MapScalar,
    /// an object of key -> object: a part each, its "key" and "sim"
    MapObject,
}

/// When a key is added to the description: by cfg.rs from printer.cfg ("config"), by the fitted
/// hardware mods (hardware_mods.rs: "kit"), by `prepare` from the settings ("start"), by the run
/// (runner.rs: attached probes, "run").
#[derive(Clone, Copy, Debug, PartialEq, PartialOrd)]
pub enum Stage {
    Config,
    Kit,
    Start,
    Run,
}

impl Stage {
    pub(crate) fn name(self) -> &'static str {
        match self {
            Stage::Config => "config",
            Stage::Kit => "kit",
            Stage::Start => "start",
            Stage::Run => "run",
        }
    }
    pub(crate) fn of(s: &str) -> Stage {
        match s {
            "kit" => Stage::Kit,
            "start" => Stage::Start,
            "run" => Stage::Run,
            _ => Stage::Config,
        }
    }
}

/// A key of printer.json that parts make: (key, part kind, use, shape). In the order cfg.rs puts
/// them in (its insertions), which `compile` keeps.
pub(crate) struct Slot {
    pub key: &'static str,
    pub kind: &'static str,
    pub use_: &'static str,
    pub shape: Shape,
}

const fn slot(key: &'static str, kind: &'static str, use_: &'static str, shape: Shape) -> Slot {
    Slot { key, kind, use_, shape }
}

/// The parts' keys, in cfg.rs's order. "" as use: the kind alone says it.
pub(crate) const SLOTS: &[Slot] = &[
    slot("axes", "stepper", "", Shape::Many),
    slot("drivers", "stepper-driver", "", Shape::Many),
    slot("hotend", "heater", "hotend", Shape::One),
    slot("bed", "heater", "bed", Shape::One),
    slot("hotends", "heater", "extra-hotend", Shape::Many),
    slot("chamber", "thermistor", "chamber", Shape::One),
    slot("thermistors", "thermistor", "room", Shape::Many),
    slot("docks", "tool-docks", "", Shape::One),
    slot("coils", "nozzle-coil", "", Shape::Many),
    slot("mains", "mains-watch", "", Shape::One),
    slot("feeders", "feeder-wheels", "", Shape::Many),
    slot("analog", "park-sensor", "", Shape::Many),
    slot("touch", "probe", "touch", Shape::One),
    slot("wire", "test-trace", "", Shape::One),
    slot("cutter", "cutter-finder", "", Shape::One),
    slot("wiper", "nozzle-wiper", "", Shape::One),
    slot("z_limits", "z-limit-switches", "", Shape::One),
    slot("gauges", "load-cell", "", Shape::Many),
    slot("probe", "probe", "switch", Shape::One),
    slot("leds", "led-strip", "", Shape::Many),
    slot("lcd", "display", "", Shape::One),
    slot("buzzer", "buzzer", "", Shape::One),
    slot("held_low", "fixed-level", "low", Shape::MapScalar),
    slot("selector", "filament-selector", "", Shape::One),
    slot("fans", "fan", "", Shape::Many),
    slot("accel", "accelerometer", "legacy", Shape::One),
    slot("accels", "accelerometer", "", Shape::Many),
    slot("i2c", "io-expander", "", Shape::Many),
    slot("changer", "tool-changer", "", Shape::One),
    slot("x_stop", "x-stop", "", Shape::One),
    slot("eddy", "eddy-coil", "", Shape::One),
    slot("z_motors", "z-motor", "", Shape::Many),
    slot("pad", "probe", "pad", Shape::One),
    slot("thermistor_tables", "thermistor-table", "", Shape::MapObject),
    slot("held_high", "fixed-level", "high", Shape::MapScalar),
    slot("accel_spi", "accelerometer", "spi", Shape::One),
    // thermistors on inputs nothing else is on (cfg.rs unwired_sensors): they read as unplugged
    slot("unwired_sensors", "thermistor", "unwired", Shape::Many),
    // the K1 CFS kit (hardware_mods.rs)
    slot("kit", "mod-kit", "", Shape::One),
    // the description's coupling to the filament boxes (machine.rs box_member)
    slot("box", "box-coupling", "", Shape::One),
    // probes the user attached (probes.rs fit, at the run)
    slot("probes", "attached-probe", "", Shape::Many),
];

/// The description's keys in the order they are made (cfg.rs, then hardware_mods.rs, then
/// `prepare`, then the run), each with the stage that makes it. Keys made in a later stage than
/// one that made them already keep their place (a JSON object's key keeps its position).
pub(crate) const ORDER: &[(&str, Stage)] = &[
    ("name", Stage::Config), ("kinematics", Stage::Config), ("corexy", Stage::Config), ("mcus", Stage::Config),
    ("absent", Stage::Config), ("core", Stage::Config), ("axes", Stage::Config), ("drivers", Stage::Config),
    ("travel", Stage::Config), ("frame_give", Stage::Config), ("sensorless", Stage::Config), ("z_stall_at", Stage::Config),
    ("bed_size", Stage::Config), ("height", Stage::Config), ("start", Stage::Config), ("hotend", Stage::Config),
    ("bed", Stage::Config), ("hotends", Stage::Config), ("chamber", Stage::Config), ("thermistors", Stage::Config),
    ("docks", Stage::Config), ("coils", Stage::Config), ("mains", Stage::Config), ("feeders", Stage::Config),
    ("analog", Stage::Config), ("touch", Stage::Config), ("gauge_per_mm", Stage::Config), ("wire", Stage::Config),
    ("cutter", Stage::Config), ("cut_switch", Stage::Config), ("cut_switch_high", Stage::Config), ("wiper", Stage::Config),
    ("z_limits", Stage::Config), ("gauges", Stage::Config), ("probe", Stage::Config), ("leds", Stage::Config),
    ("lcd", Stage::Config), ("buzzer", Stage::Config), ("held_low", Stage::Config), ("selector", Stage::Config),
    ("fans", Stage::Config), ("accel", Stage::Config), ("accels", Stage::Config), ("i2c", Stage::Config),
    ("changer", Stage::Config), ("x_stop", Stage::Config), ("eddy", Stage::Config), ("z_motors", Stage::Config),
    ("gantry_points", Stage::Config), ("probe_offset", Stage::Config), ("pad", Stage::Config),
    ("thermistor_tables", Stage::Config), ("held_high", Stage::Config), ("accel_spi", Stage::Config),
    ("unwired_sensors", Stage::Config),
    ("held_low", Stage::Kit), ("cut_switch", Stage::Kit), ("cut_switch_high", Stage::Kit), ("kit", Stage::Kit),
    ("box", Stage::Start), ("guesses", Stage::Start), ("heat", Stage::Start),
    ("probes", Stage::Run),
];

/// Keys of the description that are figures of the machine, not parts: where they go in the
/// machine file (section, key there).
pub(crate) const FIGURES: &[(&str, &str, &str)] = &[
    ("travel", "kinematics", "travel"),
    ("frame_give", "kinematics", "frame_give"),
    ("sensorless", "kinematics", "sensorless"),
    ("z_stall_at", "kinematics", "z_stall_at"),
    ("height", "kinematics", "height"),
    ("start", "kinematics", "start"),
    ("gantry_points", "kinematics", "gantry_points"),
    ("bed_size", "bed", "size"),
    ("gauge_per_mm", "bed", "gauge_per_mm"),
    ("probe_offset", "bed", "probe_offset"),
];

pub(crate) fn slot_of_key(key: &str) -> Option<&'static Slot> {
    SLOTS.iter().find(|s| s.key == key)
}

pub(crate) fn slot_of_part(kind: &str, use_: &str) -> Option<&'static Slot> {
    SLOTS.iter().find(|s| s.kind == kind && (s.use_.is_empty() || s.use_ == use_))
}

/// The kinds of part a machine file may have: those of `SLOTS`, the cutter's switch (two keys:
/// cut_switch, cut_switch_high), and "unknown" (a key of the description this program does not
/// know yet, kept as it is).
pub fn kinds() -> Vec<&'static str> {
    let mut k: Vec<&str> = SLOTS.iter().map(|s| s.kind).collect();
    k.push("cutter-switch");
    k.push("unknown");
    // (not in the description: the filament units of the settings, in the library as parts)
    k.push("unit");
    k.dedup();
    let mut seen = Vec::new();
    for x in k {
        if !seen.contains(&x) {
            seen.push(x);
        }
    }
    seen
}

#[cfg(test)]
mod tests;
