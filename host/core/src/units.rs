//! Creality's filament units with their own program in an emulated chip, other than the CFS nano
//! (`nano.rs` has that one): the first CFS box (cfs0) of the Hi and the K2 family on their RS-485
//! line, and the CFS lite and the CFS mini of the SPARKX i7's CAN bus. Each is an emulator of its
//! own (qemu/hw/arm/unit_frame.c with the unit's board: cfs_board.c, lite_board.c, mini_board.c)
//! behind a boot loader of ours (firmware/unit-boot), running the program the printer's own
//! firmware package ships for it - never one of ours.
//!
//! The printer's settings (`scribbler set ID ...`, from the next start):
//! - cfs_emulation=model | firmware
//!       how the printer's filament box is emulated where it has one (`cfs=on`). "model" (the
//!       default): the box in the board's emulator that answers the bus as its program would
//!       (creality_cfs.c). "firmware": the box's own program in an emulated chip, one emulator a
//!       box (`cfs=2`: two): the CFS of the Hi and the K2 family (fw/cfs/cfs0_050_G30-*.bin, the
//!       box's loader starting it by itself 5 s after power-on as a real box does), the CFS lite of
//!       the SPARKX i7 (fw/cfslite/cfs2_030_G31-*.bin, one box).
//! - cfs_mini=off | on
//!       a CFS mini (two slots, on the CAN bus) beside whatever else is fitted: its own program
//!       (fw/cfsmini/cfs3_013_G31-*.bin) - there is no model of it. The printers whose software
//!       as shipped knows it: the SPARKX i7 (its box.cfg has `[smart_filament_rack]`).
//!   In the status the firmware lite is box 1 of "cfs" (the model's keys, `"kind": "firmware"`),
//!   the mini the box after the printer's other boxes; `control ID cfs1a=out` / `cfs2a=out` and so
//!   on are the person at them, as for the model's boxes (`cfsN=off` pulls its cable).

use serde_json::{json, Value};
use std::path::{Path, PathBuf};

/// One unit that runs its own program.
#[derive(Debug, Clone)]
pub struct Unit {
    /// Its name among the printer's emulators: the sockets "ID", "ID-qmp", "ID-mon"; files "ID.txt", "ID-flash.bin" ...
    pub id: &'static str,
    /// The unit frame's board (unit_frame.c board=).
    pub board: &'static str,
    /// Which of the printer's units: its lag in the shared clock file (index=).
    pub index: u32,
    /// Our loader's variant for it.
    pub loader: &'static [u8],
    /// Where its programs are in a firmware package's usr/share/klipper/fw.
    pub package_dir: &'static str,
    /// The hardware half of the program's file name (what the loader says the board is).
    pub hardware: &'static str,
    /// The control words that are its ("cfs1": cfs1a=out, cfs1=off).
    pub prefix: String,
}

pub const LOADER_LITE: &[u8] = include_bytes!("../../../firmware/unit-boot/lite.bin");
pub const LOADER_MINI: &[u8] = include_bytes!("../../../firmware/unit-boot/mini.bin");
pub const LOADER_CFS: &[u8] = include_bytes!("../../../firmware/unit-boot/cfs.bin");

/// The seconds after power-on in which a firmware CFS box's loader starts its program by itself
/// when nobody speaks to it (a real box's manner; the printer's start-up script resets it into
/// the loader again with 56 and keeps it there with 0b 00).
pub const CFS_SELF_START: u32 = 5;

/// The units' names among the printer's emulators for its boxes 1..4.
const BOX_IDS: [&str; 4] = ["box1", "box2", "box3", "box4"];

/// The printer's box is the first CFS (cfs0: the Hi's, the K2 family's).
fn cfs0_model(model: &Value) -> bool {
    model["cfs"]["version"].as_str().is_some_and(|v| v.starts_with("cfs0") && v.len() == 25)
}

/// The settings run the printer's CFS boxes as their own program.
pub fn cfs0_firmware(model: &Value, settings: &Value) -> bool {
    cfs0_model(model) && crate::cfs::count(model, settings) > 0 && settings["cfs_emulation"].as_str() == Some("firmware")
}

/// Which of the printer's boxes a unit is, from 0 (its control words' number less one).
pub fn box_at(u: &Unit) -> usize {
    u.prefix.trim_start_matches("cfs").parse::<usize>().unwrap_or(1).saturating_sub(1)
}

/// The printer's box is a CFS lite (the SPARKX i7's).
fn lite_model(model: &Value) -> bool {
    model["cfs"]["version"].as_str().is_some_and(|v| v.starts_with("cfs2"))
}

/// The printer's software as shipped knows a CFS mini (the i7's: the same CAN line as the lite).
pub fn mini_supported(model: &Value) -> bool {
    lite_model(model)
}

/// The settings run the printer's box (the lite) as its own program.
pub fn lite_firmware(model: &Value, settings: &Value) -> bool {
    lite_model(model) && crate::cfs::count(model, settings) > 0 && settings["cfs_emulation"].as_str() == Some("firmware")
}

fn on(v: &Value) -> bool {
    match v {
        Value::Bool(b) => *b,
        Value::String(s) => matches!(s.as_str(), "on" | "true" | "yes" | "1"),
        Value::Number(n) => n.as_u64() == Some(1),
        _ => false,
    }
}

/// The settings fit a CFS mini.
pub fn mini(model: &Value, settings: &Value) -> bool {
    mini_supported(model) && on(&settings["cfs_mini"])
}

/// The box number the mini has in the status and the control words: after the printer's boxes.
pub fn mini_box(model: &Value, settings: &Value) -> usize {
    crate::cfs::count(model, settings) + 1
}

/// The units of this printer that run their own program, in the order they are started.
pub fn wanted(model: &Value, settings: &Value) -> Vec<Unit> {
    let mut out = Vec::new();
    if cfs0_firmware(model, settings) {
        let hardware = &model["cfs"]["version"].as_str().unwrap_or("cfs0_050_G30")[..12];
        // (a &'static str: the few hardware halves there are)
        let hardware: &'static str = if hardware == "cfs0_050_G32" { "cfs0_050_G32" } else { "cfs0_050_G30" };
        for b in 0..crate::cfs::count(model, settings) {
            out.push(Unit { id: BOX_IDS[b], board: "cfs", index: 1 + b as u32, loader: LOADER_CFS, package_dir: "cfs", hardware,
                            prefix: format!("cfs{}", b + 1) });
        }
    }
    if lite_firmware(model, settings) {
        out.push(Unit { id: "lite", board: "lite", index: 1, loader: LOADER_LITE, package_dir: "cfslite", hardware: "cfs2_030_G31", prefix: "cfs1".into() });
    }
    if mini(model, settings) {
        out.push(Unit { id: "mini", board: "mini", index: 2, loader: LOADER_MINI, package_dir: "cfsmini", hardware: "cfs3_013_G31",
                        prefix: format!("cfs{}", mini_box(model, settings)) });
    }
    out
}

/// Whether a setting of this module's may be given this value: an error says what it wants.
pub fn check_setting(model: &Value, key: &str, value: &Value) -> Result<(), String> {
    match key {
        "cfs_emulation" => match value.as_str() {
            Some("model") => Ok(()),
            Some("firmware") if lite_model(model) || cfs0_model(model) => Ok(()),
            Some("firmware") => Err("cfs_emulation: this printer's filament box is emulated as a model only (the firmware kind exists for the CFS of the Hi and the K2 family and for the SPARKX i7's CFS lite)".into()),
            _ => Err("cfs_emulation: model (the box answers as its program would) or firmware (the box's own program in an emulated chip)".into()),
        },
        "cfs_mini" if !mini_supported(model) => Err("cfs_mini: this printer's software does not know a CFS mini (the SPARKX i7's does)".into()),
        "cfs_mini" => {
            let ok = matches!(value, Value::Bool(_)) || matches!(value.as_u64(), Some(0 | 1))
                || matches!(value.as_str(), Some("on" | "off" | "true" | "false" | "yes" | "no" | "0" | "1"));
            if ok { Ok(()) } else { Err("cfs_mini: on or off".into()) }
        }
        _ => Err(format!("{key}: not a setting of the filament units")),
    }
}

/// The settings this module has.
pub fn is_setting(key: &str) -> bool {
    matches!(key, "cfs_emulation" | "cfs_mini")
}

/// The unit's program among the files of a folder: the newest of this hardware.
pub fn program_in(dir: &Path, hardware: &str) -> Option<String> {
    let mut names: Vec<String> = std::fs::read_dir(dir).ok()?.filter_map(|e| e.ok()?.file_name().into_string().ok())
        .filter(|n| n.starts_with(hardware) && n.ends_with(".bin") && n.len() == 29).collect();
    names.sort();
    names.pop()
}

/// Files of the printer for a unit.
pub fn desc_file(u: &Unit) -> String { format!("{}.txt", u.id) }
pub fn flash_file(u: &Unit) -> String { format!("{}-flash.bin", u.id) }
pub fn store_file(u: &Unit) -> String { format!("{}-state.txt", u.id) }
pub fn console_file(u: &Unit) -> String { format!("{}-console.log", u.id) }
pub fn loader_file(u: &Unit) -> String { format!("{}-boot.bin", u.id) }
/// Where its programs are kept in the printer's directory.
pub fn programs_dir(u: &Unit) -> String { format!("fw-units/{}", u.package_dir) }

/// The slots with filament of the box the model's description gives (cfs.txt's "slot 1 A ..." lines), a bit each.
fn slots_of(boxes: &str, number: usize) -> u8 {
    let mut mask = 0;
    for l in boxes.lines() {
        let w: Vec<&str> = l.split_whitespace().collect();
        if w.len() >= 4 && w[0] == "slot" && w[1] == number.to_string() && w[2].len() == 1 && w[3] != "none" {
            mask |= 1 << (w[2].as_bytes()[0].wrapping_sub(b'A') & 3);
        }
    }
    mask
}

/// The description of the unit for its emulator. `version`: the 25 characters of its program's
/// file name; `boxes`: the description the model's boxes would have had (the lite's slots come from it).
pub fn description(u: &Unit, model: &Value, settings: &Value, version: &str, boxes: &str) -> String {
    let mut out = format!("# {} running its own program. Made by the launcher at each start: do not edit.\n", u.board);
    match u.board {
        "cfs" => {
            // box b of the model's description: the same chip's number, serial number and slots, so that the
            // printer takes it for the same box whichever kind runs (its saved addresses are by the number)
            let b = box_at(u);
            let line = boxes.lines().filter(|l| l.starts_with("box ")).nth(b).unwrap_or("");
            let w: Vec<&str> = line.split_whitespace().collect();
            let uid = w.get(1).copied().filter(|x| x.len() == 24).map(str::to_string)
                .unwrap_or_else(|| format!("434653{:02x}00000000000000{:02x}", b'A' + b as u8, 0x0a + b));
            out += &format!("unit {uid} {version}\nselfstart {CFS_SELF_START}\n");
            if let Some(serial) = w.get(3) {
                out += &format!("serial {serial}\n");
            }
            for l in boxes.lines() {
                let s: Vec<&str> = l.split_whitespace().collect();
                if s.len() >= 4 && s[0] == "slot" && s[1] == (b + 1).to_string() && s[2].len() == 1 {
                    let left = s.get(4).and_then(|p| p.parse::<u32>().ok()).filter(|p| *p <= 100);
                    // a tagged spool's record goes on its card (cfs_board.c writes it as Creality's tags are
                    // written); "unknown": a spool without a card
                    let card = if s[3].len() == 40 && s[3].bytes().all(|c| c.is_ascii_alphanumeric()) { format!(" {}", s[3]) } else { String::new() };
                    out += &match (s[3], left) {
                        ("none", _) => format!("slot {} none\n", s[2]),
                        (_, Some(p)) => format!("slot {} spool{card} {p}\n", s[2]),
                        _ => format!("slot {} spool{card}\n", s[2]),
                    };
                }
            }
            // (the tube where the model says it; else 1600 mm, not the model's 1100: the program's search for a
            // spool's tag pushes the filament up to 1250 mm past the hub, short of the head - cfs_board.c)
            let tube = boxes.lines().find_map(|l| l.strip_prefix("tube ")).and_then(|t| t.trim().parse::<u32>().ok()).unwrap_or(1600);
            out += &format!("path {tube}\nclimate 35 25\n");
            return out;
        }
        _ => {}
    }
    match u.id {
        "lite" => {
            out += &format!("unit 4c4954450000000000000001 {version}\n");
            let mask = slots_of(boxes, 1);
            for i in 0..4 {
                out += &format!("slot {} {}\n", (b'A' + i) as char, if mask >> i & 1 == 1 { "spool" } else { "none" });
            }
            out += &format!("path {}\nclimate 35 25\n", model["cfs"]["tube"].as_u64().unwrap_or(700));
        }
        _ => {
            out += &format!("unit 4d494e490000000000000001 {version}\n");
            let mask = match settings["cfs_mini_spools"].as_str() {
                Some(s) => s.to_uppercase().bytes().filter(|c| (b'A'..=b'B').contains(c)).fold(0u8, |m, c| m | 1 << (c - b'A')),
                None => 3,
            };
            for i in 0..2 {
                out += &format!("slot {} {}\n", (b'A' + i) as char, if mask >> i & 1 == 1 { "spool" } else { "none" });
            }
            out += &format!("path {}\nclimate 35 25\n", model["cfs"]["tube"].as_u64().unwrap_or(700));
        }
    }
    out
}

/// The model's description of the boxes without the boxes that run their own program (a box
/// described twice would answer twice at one address).
pub fn without_firmware_boxes(text: &str, model: &Value, settings: &Value) -> String {
    if !lite_firmware(model, settings) && !cfs0_firmware(model, settings) {
        return text.to_string();
    }
    let mut out = String::new();
    for l in text.lines() {
        let w = l.split_whitespace().next().unwrap_or("");
        if !matches!(w, "box" | "slot") {
            out += l;
            out.push('\n');
        }
    }
    out += if cfs0_firmware(model, settings) { "# (the boxes run their own program, each in an emulator of its own: box1.txt ...)\n" }
           else { "# (box 1, a CFS lite, runs its own program in an emulator of its own: lite.txt)\n" };
    out
}

/// The command line of a unit's emulator, after the program's name.
pub fn args(u: &Unit, dir: &Path, run: &Path, program: Option<&Path>, ends: &mut crate::qmp::Endpoints) -> Vec<std::ffi::OsString> {
    let comma = |p: &Path| p.display().to_string().replace(',', ",,");
    let box_ = box_at(u);
    let mut machine = format!("creality-unit,board={},index={},box={box_},desc={},flash={},loader={},link={},store={}", u.board, u.index,
                              comma(&dir.join(desc_file(u))), comma(&dir.join(flash_file(u))), comma(&run.join(loader_file(u))),
                              comma(&run.join(crate::cfs::LINK)), comma(&dir.join(store_file(u))));
    if let Some(p) = program {
        machine += &format!(",program={}", comma(p));
    }
    let mut a: Vec<std::ffi::OsString> = Vec::new();
    for s in ["-display", "none", "-icount", "shift=3,sleep=on,align=on", "-M", &machine, "-serial", &ends.get(u.id).qemu_server(),
              "-serial", &format!("file:{}", console_file(u)), "-monitor", &ends.get(&format!("{}-mon", u.id)).qemu_server(),
              "-qmp", &ends.get(&format!("{}-qmp", u.id)).qemu_server()] {
        a.push(s.into());
    }
    a
}

/// The unit's program of the printer's firmware package: in the printer's directory, taken there
/// from the package's unpacked files when it is not.
pub fn program(u: &Unit, dir: &Path, package_root: Option<&Path>) -> anyhow::Result<PathBuf> {
    let here = dir.join(programs_dir(u));
    if let Some(name) = program_in(&here, u.hardware) {
        return Ok(here.join(name));
    }
    let from = package_root.map(|r| r.join("usr/share/klipper/fw").join(u.package_dir));
    let Some((from, name)) = from.as_ref().and_then(|f| program_in(f, u.hardware).map(|n| (f.clone(), n))) else {
        anyhow::bail!("the {}'s own program ({}-...bin) was not found: put the files of the printer's firmware package's \
                       usr/share/klipper/fw/{} into {}", u.board, u.hardware, u.package_dir, here.display());
    };
    std::fs::create_dir_all(&here)?;
    std::fs::copy(from.join(&name), here.join(&name))?;
    Ok(here.join(name))
}

/// A unit's status as one of the model's boxes, for the "cfs" of the printer's status (the window reads those keys).
pub fn as_box(status: &Value, kind: &str) -> Value {
    let mut b = status.clone();
    if let Some(o) = b.as_object_mut() {
        o.insert("unit".into(), json!(kind));
        o.insert("humidity".into(), status["humidity"].clone());
        if let Some(slots) = o.get_mut("slots").and_then(Value::as_array_mut) {
            for s in slots.iter_mut() {
                let spool = s["spool"].as_bool().unwrap_or(false);
                // (the CFS box's board says what is on the spool: 330 m a full one)
                let left = s["left_mm"].as_f64().map(|mm| (mm / 3300.0).round().clamp(0.0, 100.0) as u64).unwrap_or(100);
                s["left"] = json!(if spool { left } else { 0 });
                s["tag"] = json!("");
            }
        }
    }
    b
}

/// Of what a person does ("cfs1a=out mini words..."), the words for the unit with this prefix, as its board takes them, and the rest.
pub fn control_words(u: &Unit, words: &str) -> (String, String) {
    let (mine, rest): (Vec<&str>, Vec<&str>) = words.split_whitespace().partition(|w| {
        let w = w.to_lowercase();
        w.starts_with(&format!("{}=", u.prefix)) || (w.starts_with(&u.prefix) && w.len() > u.prefix.len() + 1 && w.as_bytes()[u.prefix.len() + 1] == b'=')
    });
    let board = if u.id == "mini" { "mini" } else { "cfs1" };
    let mine: Vec<String> = mine.iter().map(|w| format!("{board}{}", &w.to_lowercase()[u.prefix.len()..])).collect();
    (mine.join(" "), rest.join(" "))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn the_i7s_units_with_their_own_programs() {
        let models: Value = serde_json::from_str(include_str!("models.json")).unwrap();
        let i7 = models.as_array().unwrap().iter().find(|m| m["id"] == "sparkx-i7").unwrap();
        let k2 = models.as_array().unwrap().iter().find(|m| m["id"] == "k2").unwrap();
        assert!(wanted(i7, &json!({"cfs": "on"})).is_empty());
        let both = json!({"cfs": "on", "cfs_emulation": "firmware", "cfs_mini": "on"});
        let w = wanted(i7, &both);
        assert_eq!(w.iter().map(|u| (u.id, u.index, u.prefix.as_str())).collect::<Vec<_>>(), [("lite", 1, "cfs1"), ("mini", 2, "cfs2")]);
        assert_eq!(wanted(i7, &json!({"cfs_mini": "on"}))[0].prefix, "cfs1");
        assert!(check_setting(i7, "cfs_emulation", &json!("firmware")).is_ok() && check_setting(k2, "cfs_emulation", &json!("firmware")).is_ok());
        let k1c = models.as_array().unwrap().iter().find(|m| m["id"] == "k1c-cfsc").unwrap();
        assert!(check_setting(k1c, "cfs_emulation", &json!("firmware")).is_err());
        assert!(check_setting(i7, "cfs_mini", &json!("on")).is_ok() && check_setting(k2, "cfs_mini", &json!("on")).is_err());
        let boxes = "tube 550\nbox 43465341 cfs2_030_G31-cfs2_000_054 NOCRYVMCFS000000001\nslot 1 A AB12 100\nslot 1 B none\nslot 1 C AB13 100\nslot 1 D none\n";
        let d = description(&w[0], i7, &both, "cfs2_030_G31-cfs2_000_054", boxes);
        assert!(d.contains("slot A spool\nslot B none\nslot C spool\nslot D none\npath 550\n"), "{d}");
        let rest = without_firmware_boxes(boxes, i7, &both);
        assert!(rest.contains("tube 550") && !rest.lines().any(|l| l.starts_with("box ") || l.starts_with("slot ")));
        assert_eq!(control_words(&w[0], "cfs1a=out cfs2b=jam fan0=blocked cfs1=off"), ("cfs1a=out cfs1=off".into(), "cfs2b=jam fan0=blocked".into()));
        assert_eq!(control_words(&w[1], "cfs2b=jam cfs2=off"), ("minib=jam mini=off".into(), "".into()));
        let mut ends = crate::qmp::Endpoints::new(Path::new("/m/run"));
        let line: Vec<String> = args(&w[1], Path::new("/m"), Path::new("/m/run"), None, &mut ends).iter().map(|a| a.to_string_lossy().to_string()).collect();
        assert!(line.join(" ").contains("-M creality-unit,board=mini,index=2,box=1,desc=/m/mini.txt,flash=/m/mini-flash.bin,loader=/m/run/mini-boot.bin,"));
        assert!(&LOADER_LITE[0x100..0x10d] == b"cfs2_030_G31\x05" && &LOADER_MINI[0x100..0x10d] == b"cfs3_013_G31\x06");
        assert!(&LOADER_CFS[0x100..0x10e] == b"cfs0_050_G30\x01\x00");
    }

    #[test]
    fn the_cfs_boxes_with_their_own_program() {
        let models: Value = serde_json::from_str(include_str!("models.json")).unwrap();
        let hi = models.as_array().unwrap().iter().find(|m| m["id"] == "hi").unwrap();
        let fw = json!({"cfs": "2", "cfs_emulation": "firmware", "cfs_slots": "1B=none 1C=unknown"});
        assert!(wanted(hi, &json!({"cfs": "2"})).is_empty());
        let w = wanted(hi, &fw);
        assert_eq!(w.iter().map(|u| (u.id, u.board, u.index, u.prefix.as_str(), u.hardware)).collect::<Vec<_>>(),
                   [("box1", "cfs", 1, "cfs1", "cfs0_050_G30"), ("box2", "cfs", 2, "cfs2", "cfs0_050_G30")]);
        assert_eq!(box_at(&w[1]), 1);
        let boxes = crate::cfs::description(hi, &fw).unwrap();
        let d = description(&w[1], hi, &fw, "cfs0_050_G30-cfs0_000_152", &boxes);
        assert!(d.contains("unit 43465342000000000000000b cfs0_050_G30-cfs0_000_152\nselfstart 5\nserial NOCRYVMCFS000000002\n"), "{d}");
        assert!(d.contains("slot A spool AB1240276A210100101E88E50330000005000000 100\nslot B spool AB1240276A21010010FDD8350330000006000000 100\n\
                            slot C spool AB1240276A21010010FFFFFF0330000007000000 100\nslot D spool AB1240276A21010010E539350330000008000000 100\n\
                            path 1600\n"), "{d}");
        let d1 = description(&w[0], hi, &fw, "cfs0_050_G30-cfs0_000_152", &boxes);
        assert!(d1.contains("slot B none\nslot C spool\nslot D spool AB124"), "{d1}");
        let rest = without_firmware_boxes(&boxes, hi, &fw);
        assert!(!rest.lines().any(|l| l.starts_with("box ") || l.starts_with("slot ")));
        assert_eq!(control_words(&w[1], "cfs2a=out cfs1b=in"), ("cfs1a=out".into(), "cfs1b=in".into()));
        let st = json!({"slots": [{"spool": true, "left_mm": 165000.0}, {"spool": false}]});
        assert_eq!(as_box(&st, "cfs")["slots"][0]["left"], 50);
    }
}
