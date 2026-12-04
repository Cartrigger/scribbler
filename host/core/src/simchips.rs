//! Simulated controller chips: a printer's Klipper microcontroller as a model of our own in
//! place of its firmware running in an emulated processor (qemu/hw/arm/klipper_sim.c.inc).
//!
//! Chosen per printer and per chip, at any time; read at each start of the printer:
//!
//! - `chips=simulated | emulated` - every chip of the printer;
//! - `chip.NAME=simulated | emulated` - one chip, by the name `status` lists it under ("mcu",
//!   "nozzle", "bed") or by Klipper's ("nozzle_mcu", "leveling_mcu").
//!
//! Not set: emulated, as every printer was before. A simulated chip's emulator is started
//! with `sim=<firmware file>` and no `-kernel`: the file is read for its Klipper dictionary
//! (what the printer's Klipper must see as the firmware's own) and not run.
//!
//! What a simulated chip is not: see `LIMITS`.
use serde_json::{json, Value};

use crate::machine::Machine;
use crate::qmp::Endpoints;

pub const SIMULATED: &str = "simulated";
pub const EMULATED: &str = "emulated";

/// For status and the help: what a simulated chip leaves out.
pub const LIMITS: &str = "A simulated chip is our model of Klipper's firmware, not the firmware: it has none of the firmware's own \
faults, takes no new program (the boot loader's version handshake is answered, and a program written through it is kept for its \
dictionary, but nothing of it runs), and has no processor to be overloaded - \"Timer too close\" comes only from a command that \
arrives late. A command it has no model of stops it with an error that names the command; set that chip back to emulated then.";

/// The models on which simulated chips have been seen to work through a print: the Hardware
/// dial's "Simulated" turns them on there. Elsewhere `chips=simulated` can be set by hand.
const PROVEN: &[&str] = &["k1c"];

pub fn proven(model: &Value) -> bool {
    model["id"].as_str().is_some_and(|id| PROVEN.contains(&id))
}

pub fn is_setting(key: &str) -> bool {
    key == "chips" || key.starts_with("chip.")
}

/// The printer's chips as its description names them.
pub fn names(desc: &Value) -> Vec<String> {
    desc["mcus"].as_array().into_iter().flatten().filter_map(|m| m["name"].as_str().map(str::to_string)).collect()
}

/// The description's name for a chip called `name` there or in Klipper's configuration.
pub fn chip_named(desc: &Value, name: &str) -> Option<String> {
    let names = names(desc);
    let short = match name {
        "leveling_mcu" | "bed_mcu" => "bed",
        n => n.strip_suffix("_mcu").unwrap_or(n),
    };
    names.iter().find(|n| *n == name).or_else(|| names.iter().find(|n| *n == short)).cloned()
}

/// Whether the chip (an entry of the description's "mcus") can be simulated; why not.
pub fn can_simulate(chip: &Value) -> Result<(), String> {
    let name = chip["name"].as_str().unwrap_or("?");
    let family = chip["family"].as_str().unwrap_or("");
    if !matches!(family, "gd32f303" | "gd32e230") {
        return Err(format!("chip \"{name}\" ({family}) has no simulated model yet: the GD32F303 and GD32E230 chips of Creality's Klipper printers have"));
    }
    if !chip["serial"].as_str().unwrap_or("").starts_with("/dev/ttyS") {
        return Err(format!("chip \"{name}\" is not on one of the board's serial ports: only those can be simulated yet"));
    }
    if chip["firmware"].as_str().unwrap_or("").is_empty() {
        return Err(format!("chip \"{name}\" has no firmware file: a simulated chip gives out the firmware's own dictionary, which is read from that file"));
    }
    Ok(())
}

/// Checks `key=value` against the printer's description; the settings to store ({key: value},
/// the chip under its description's name). `chips=...` also takes every chip's own setting away.
pub fn check_setting(desc: &Value, settings: &Value, key: &str, value: &Value) -> Result<Value, String> {
    let kind = match value.as_str().map(|v| v.trim().to_ascii_lowercase()).as_deref() {
        Some("simulated" | "simulation" | "sim") => SIMULATED,
        Some("emulated" | "emulation" | "firmware") => EMULATED,
        _ => return Err(format!("{key}: simulated (our model of the chip speaks Klipper's protocol) or emulated (the chip's firmware in an emulated processor)")),
    };
    let chips = desc["mcus"].as_array().cloned().unwrap_or_default();
    if chips.is_empty() {
        return Err(format!("{key}: this printer has no controller chips that are emulated"));
    }
    let mut out = json!({});
    if key == "chips" {
        if kind == SIMULATED {
            for c in &chips {
                can_simulate(c)?;
            }
        }
        out["chips"] = json!(kind);
        for k in settings.as_object().into_iter().flatten().map(|(k, _)| k).filter(|k| k.starts_with("chip.")) {
            out[k] = Value::Null;
        }
        return Ok(out);
    }
    let asked = key.strip_prefix("chip.").unwrap_or("");
    let Some(name) = chip_named(desc, asked) else {
        return Err(format!("{key}: this printer's chips are {}", names(desc).join(", ")));
    };
    if kind == SIMULATED {
        can_simulate(chips.iter().find(|c| c["name"] == name.as_str()).unwrap_or(&Value::Null))?;
    }
    out[format!("chip.{name}")] = json!(kind);
    Ok(out)
}

/// The kind a chip is to be at the next start.
pub fn kind(settings: &Value, name: &str) -> &'static str {
    let of = |v: &Value| match v.as_str() {
        Some(SIMULATED) => Some(SIMULATED),
        Some(EMULATED) => Some(EMULATED),
        _ => None,
    };
    of(&settings[format!("chip.{name}")]).or_else(|| of(&settings["chips"])).unwrap_or(EMULATED)
}

pub fn simulated(settings: &Value, name: &str) -> bool {
    kind(settings, name) == SIMULATED
}

/// "chips" of the printer's status: each chip with the kind it is set to, its firmware file and,
/// while the printer runs, what its emulator says it is (a simulated chip: its state, the
/// commands and steps so far, the error it stopped with).
pub fn status(m: &Machine) -> Value {
    let desc = m.desc();
    let settings = &m.meta["settings"];
    let running = m.running();
    let ends = Endpoints::load(&m.run_dir());
    let mut list = Vec::new();
    for c in desc["mcus"].as_array().into_iter().flatten() {
        let Some(name) = c["name"].as_str() else { continue };
        let mut e = json!({"name": name, "kind": kind(settings, name), "firmware": c["firmware"], "family": c["family"]});
        if let Err(why) = can_simulate(c) {
            e["emulated_only"] = json!(why);
        }
        if running {
            let said = ends.find(&format!("{name}-qmp"))
                .and_then(|q| crate::qmp::ask(&q, "qom-get", json!({"path": "/machine", "property": "sim-state"})).ok())
                .and_then(|v| v.as_str().map(str::to_string));
            if let Some(said) = said {
                let now = if said.starts_with(SIMULATED) { SIMULATED } else { EMULATED };
                e["running_as"] = json!(now);
                if now == SIMULATED {
                    e["state"] = json!(word(&said, "state"));
                    for k in ["commands", "steps", "late", "wakes", "unmodelled"] {
                        e[k] = json!(word(&said, k).and_then(|v| v.parse::<u64>().ok()));
                    }
                    if let Some(err) = said.split("error=\"").nth(1).and_then(|r| r.split('"').next()) {
                        e["error"] = json!(err);
                    }
                }
                if now != kind(settings, name) {
                    e["note"] = json!(format!("{} from the next start", kind(settings, name)));
                }
            }
        }
        list.push(e);
    }
    json!(list)
}

/// The file a chip's emulator is given: the program written through its boot loader where one
/// is kept (runner.rs `chip_flash`), else the printer's copy of the firmware's own.
pub fn firmware_file(dir: &std::path::Path, chip: &Value) -> Option<std::path::PathBuf> {
    let name = chip["name"].as_str()?;
    let flashed = dir.join(crate::runner::CHIP_FLASH).join(format!("{name}.bin"));
    if flashed.is_file() {
        return Some(flashed);
    }
    let f = dir.join("fw").join(chip["firmware"].as_str().filter(|f| !f.is_empty())?);
    f.is_file().then_some(f)
}

/// Whether the file has a Klipper dictionary in it (what a simulated chip gives out as its
/// own). Kept per file, size and time: the window asks every few seconds.
fn has_dictionary(file: &std::path::Path) -> bool {
    use std::collections::HashMap;
    use std::sync::Mutex;
    static SEEN: Mutex<Option<HashMap<(std::path::PathBuf, u64, Option<std::time::SystemTime>), bool>>> = Mutex::new(None);
    let meta = std::fs::metadata(file).ok();
    let key = (file.to_path_buf(), meta.as_ref().map_or(0, |m| m.len()), meta.and_then(|m| m.modified().ok()));
    if let Some(known) = SEEN.lock().ok().and_then(|s| s.as_ref().and_then(|s| s.get(&key).copied())) {
        return known;
    }
    let has = crate::firmware::dictionary(file).is_some_and(|d| d["commands"].is_object() && d["responses"].is_object());
    if let Ok(mut s) = SEEN.lock() {
        s.get_or_insert_with(HashMap::new).insert(key, has);
    }
    has
}

/// For the window's list of chips: `status`'s entries, each with whether it can be switched to
/// simulated now ("can_simulate") and why not ("why_not": no model of the chip's kind, no
/// firmware file, no dictionary in it, or simulated chips not tried on this model yet - the
/// last can still be set by hand), and its Klipper name.
pub fn window(m: &Machine) -> Value {
    let desc = m.desc();
    let model = m.model();
    let mut list = status(m);
    for e in list.as_array_mut().into_iter().flatten() {
        let name = e["name"].as_str().unwrap_or("").to_string();
        let chip = desc["mcus"].as_array().into_iter().flatten().find(|c| c["name"] == name.as_str()).cloned().unwrap_or(Value::Null);
        let why = if let Some(w) = e["emulated_only"].as_str() {
            Some(w.to_string())
        } else {
            match firmware_file(&m.dir, &chip) {
                None => Some(format!("chip \"{name}\": its firmware file is not in the printer's folder (fw/{})", chip["firmware"].as_str().unwrap_or("?"))),
                Some(f) if !has_dictionary(&f) => Some(format!("chip \"{name}\": no Klipper dictionary was found in its firmware file, and a simulated chip gives out the firmware's own")),
                Some(_) if !proven(&model) => Some(format!("simulated chips have not been tried on the {} yet (so far: {}); to try one: scribbler set {} chip.{name}=simulated",
                                                           model["name"].as_str().unwrap_or("this model"), proven_names(), m.id)),
                Some(_) => None,
            }
        };
        e["can_simulate"] = json!(why.is_none());
        e["why_not"] = json!(why);
        e["klipper"] = json!(match name.as_str() { "mcu" => "mcu".to_string(), "bed" => "leveling_mcu".to_string(), n => format!("{n}_mcu") });
    }
    list
}

fn proven_names() -> String {
    PROVEN.iter().map(|id| crate::machine::model(id).and_then(|m| m["name"].as_str().map(str::to_string)).unwrap_or_else(|| id.to_string()))
        .collect::<Vec<_>>().join(", ")
}

/// The machine file (hardware.json) says for each chip how it runs: kept in step with the
/// settings when they change, not only at the next start.
pub fn keep_machine_file(m: &Machine) {
    let Ok(Some(mut hw)) = crate::hw::load(&m.dir) else { return };
    let settings = &m.meta["settings"];
    let mut changed = false;
    for b in hw["boards"].as_array_mut().into_iter().flatten() {
        for c in b["chips"].as_array_mut().into_iter().flatten() {
            if c["run"] == "absent" || c["core"] == true {
                continue;
            }
            let want = json!(kind(settings, c["id"].as_str().unwrap_or("")));
            if c["run"] != want {
                c["run"] = want;
                changed = true;
            }
        }
    }
    if changed {
        if let Err(e) = crate::hw::save(&m.dir, &hw) {
            eprintln!("warning: the machine file (hardware.json) could not be updated: {e:#}");
        }
    }
}

fn word(said: &str, key: &str) -> Option<String> {
    said.split_whitespace().find_map(|w| w.strip_prefix(&format!("{key}=")).map(str::to_string))
}

/// One line for the window and the help: which chips are which.
pub fn note(desc: &Value, settings: &Value) -> String {
    let names = names(desc);
    if names.is_empty() {
        return "This printer has no controller chips that are emulated.".into();
    }
    let each: Vec<String> = names.iter().map(|n| format!("{n} {}", kind(settings, n))).collect();
    format!("Controller chips: {}. Each can be our own model of the chip (simulated: no emulated processor, far less of this \
             computer) or its real firmware in emulation: set ID chip.NAME=simulated|emulated, or chips=... for all; from the \
             printer's next start. {LIMITS}", each.join(", "))
}

#[cfg(test)]
mod tests {
    use super::*;

    fn k1() -> Value {
        json!({"mcus": [{"name": "mcu", "family": "gd32f303", "serial": "/dev/ttyS7", "firmware": "mcu0_120_G32-mcu0_004_000.bin"},
                        {"name": "nozzle", "family": "gd32f303", "serial": "/dev/ttyS1", "firmware": "noz0_120_G30-noz0_003_000.bin"},
                        {"name": "bed", "family": "gd32e230", "serial": "/dev/ttyS9", "firmware": "bed0_110_G21-bed0_004_000.bin"}]})
    }

    #[test]
    fn a_chip_is_emulated_unless_set() {
        assert_eq!(kind(&json!({}), "mcu"), EMULATED);
        assert_eq!(kind(&json!({"chips": "simulated"}), "nozzle"), SIMULATED);
        assert_eq!(kind(&json!({"chips": "simulated", "chip.mcu": "emulated"}), "mcu"), EMULATED);
        assert_eq!(kind(&json!({"chips": "simulated", "chip.mcu": "emulated"}), "bed"), SIMULATED);
        assert!(simulated(&json!({"chip.nozzle": "simulated"}), "nozzle") && !simulated(&json!({"chip.nozzle": "simulated"}), "mcu"));
    }

    #[test]
    fn settings_are_checked_against_the_printers_chips() {
        let d = k1();
        assert_eq!(check_setting(&d, &json!({}), "chip.nozzle_mcu", &json!("simulated")).unwrap(), json!({"chip.nozzle": "simulated"}));
        assert_eq!(check_setting(&d, &json!({}), "chip.leveling_mcu", &json!("Emulated")).unwrap(), json!({"chip.bed": "emulated"}));
        assert_eq!(check_setting(&d, &json!({"chip.mcu": "emulated", "network": "wifi"}), "chips", &json!("simulated")).unwrap(),
                   json!({"chips": "simulated", "chip.mcu": null}));
        assert!(check_setting(&d, &json!({}), "chip.extruder", &json!("simulated")).unwrap_err().contains("mcu, nozzle, bed"));
        assert!(check_setting(&d, &json!({}), "chips", &json!("fast")).is_err());
        assert!(check_setting(&json!({"mcus": []}), &json!({}), "chips", &json!("simulated")).is_err());
        // a chip on USB, or of a kind without a model, stays emulated: said when asked, and any chip can be set back
        let sv08 = json!({"mcus": [{"name": "mcu", "family": "stm32f103", "serial": "/dev/ttyACM0", "firmware": "a.bin"}]});
        assert!(check_setting(&sv08, &json!({}), "chips", &json!("simulated")).unwrap_err().contains("no simulated model"));
        assert!(check_setting(&sv08, &json!({}), "chip.mcu", &json!("emulated")).is_ok());
        let usb = json!({"mcus": [{"name": "mcu", "family": "gd32f303", "serial": "/dev/ttyACM0", "firmware": "a.bin"}]});
        assert!(can_simulate(&usb["mcus"][0]).unwrap_err().contains("serial ports"));
        assert!(is_setting("chips") && is_setting("chip.mcu") && !is_setting("chip") && !is_setting("cfs"));
    }

    /// A simulated chip's emulator is given its firmware as `sim=` and no -kernel; the others' lines stay as they were.
    #[cfg(unix)]
    #[test]
    fn a_simulated_chips_command_line() {
        use crate::runner::{chip_args, Chip};
        let line = |a: Vec<std::ffi::OsString>| a.iter().map(|a| a.to_string_lossy().to_string()).collect::<Vec<_>>().join(" ");
        let k1 = crate::board::Board::by_id("k1").unwrap();
        let mut ends = Endpoints::new(std::path::Path::new("/run/x"));
        let nozzle = Chip { n: 1, name: "nozzle".into(), firmware: "nozzle.bin".into(), uart: 1, usb: false, stand_in_as: None };
        let settings = json!({"chip.nozzle": "simulated"});
        assert_eq!(line(chip_args(&k1, &settings, &nozzle, std::path::Path::new("/m/fw/noz,1.bin"), &mut ends)),
                   "-display none -icount shift=3,sleep=on,align=on -M printer-boards,desc=printer.json,chip=1,world=world,bootloader=on,sim=/m/fw/noz,,1.bin \
                    -serial unix:nozzle.sock,server=on,wait=off -monitor unix:nozzle-mon.sock,server=on,wait=off -qmp unix:nozzle-qmp.sock,server=on,wait=off");
        let mcu = Chip { n: 0, name: "mcu".into(), firmware: "mcu.bin".into(), uart: 7, usb: false, stand_in_as: None };
        let l = line(chip_args(&k1, &settings, &mcu, std::path::Path::new("/m/fw/mcu.bin"), &mut ends));
        assert!(l.contains("chip=0,world=world,bootloader=on -kernel /m/fw/mcu.bin ") && !l.contains("sim="));
    }

    /// The replay comparison (tools/simchip-replay.py): recorded conversations of emulated chips
    /// played into the simulated chip's engine, its answers compared with the recorded ones.
    /// The recordings hold what a user's firmware said, so they are not in the repository:
    /// SCRIBBLER_SIMCHIP_RECORDINGS names a folder with, for each chip, tap-NAME.log (a run's)
    /// and NAME-dict.json or NAME.bin (its dictionary, or the firmware file it is in).
    /// `cargo test -- --ignored replay`; needs a C compiler and python3.
    #[test]
    #[ignore]
    fn replay_of_recorded_chips_is_equivalent() {
        let Some(dir) = std::env::var_os("SCRIBBLER_SIMCHIP_RECORDINGS") else {
            eprintln!("SCRIBBLER_SIMCHIP_RECORDINGS is not set: nothing to replay");
            return;
        };
        let tool = std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("../../tools/simchip-replay.py");
        let out = std::process::Command::new("python3").arg("-I").arg(tool).arg("--all").arg(dir).output().expect("python3");
        print!("{}", String::from_utf8_lossy(&out.stdout));
        eprint!("{}", String::from_utf8_lossy(&out.stderr));
        assert!(out.status.success(), "a simulated chip did not answer as the recorded one did");
    }

    #[test]
    fn the_note_names_each_chip() {
        let n = note(&k1(), &json!({"chip.nozzle": "simulated"}));
        assert!(n.contains("mcu emulated, nozzle simulated, bed emulated") && n.contains("chip.NAME=simulated|emulated"));
        assert!(proven(&json!({"id": "k1c"})) && !proven(&json!({"id": "hi"})));
    }
}
