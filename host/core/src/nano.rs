//! Creality's CFS nano - the K3's "Filament Feed System" - as a part a printer can be fitted with.
//!
//! The unit itself is in the emulator (qemu/hw/arm/creality_nano.c: a board on the printer's
//! RS-485 line that feeds four filaments, one to each hot end of the nozzle changer, coupled
//! to the simulated machine through the file the filament boxes use). Here: which printers
//! have one, what a printer's settings say about it, and the description the emulator is
//! started with.
//!
//! A printer can be fitted with the unit when its model in models.json has "feed_unit":
//!   "feed_unit": {"version": "cfs4_300_G31-cfs4_326_000", "default": true}
//! - "version": what the unit's boot loader says to the printer's update tool: the board's
//!   name and the unit firmware this printer's firmware ships for it
//!   (/usr/share/klipper/fw/cfs_nano/version.json), so that the tool finds nothing to write.
//! - "default": fitted unless the printer's settings say otherwise.
//! - "heads": 1 for a printer with one tool head, where the unit's four filaments join before
//!   it (the SPARKX i7, which has the unit on its CAN bus and no board that reads tags);
//!   without it the unit feeds four hot ends of a nozzle changer (the K3).
//! - "path": mm of tube from the unit to the tool head's filament switch (without: 500).
//!
//! The printer's settings (`scribbler set ID ...`):
//! - feed_unit=on | off        fitted or not. From the next start.
//! - feed_unit_spools=ABC      the inlets that have filament (default: all four, ABCD; "none").
//! - feed_unit_tags=A=pla/FF0000/80,B=none ...
//!       the tags of the four spools, where they are not the default (a spool of Hyper PLA at
//!       each inlet that has filament, in four colours): the inlet, then
//!       MATERIAL/COLOUR/PERCENT-LEFT as for a filament box's slot (`cfs`), or "none" (a spool
//!       without a tag, or no spool). "none" alone: no tag anywhere. "off": the printer
//!       has no board that reads tags (nothing answers at its address).
//!
//! - feed_unit_emulation=model | firmware
//!       how the unit is emulated. "model" (the default): the unit in the emulator that answers
//!       the bus as the unit's program would. "firmware": the unit's own program - the file
//!       the printer's firmware package ships for it, never one of ours - in an emulated chip
//!       of its own behind a boot loader of ours (firmware/unit-boot, its "nano" variant), with the unit's board
//!       simulated on the chip's pins (qemu/hw/arm/unit_frame.c, nano_board.c). On the K3 the
//!       unit is on the RS-485 line (board 300 or 200); on the SPARKX i7 it is board 015 on the
//!       CAN bus (program cfsnano/cfs4_015_G31-*.bin). From the next start.
//! - feed_unit_hardware=300 | 200
//!       with "firmware": which board the unit is, and so which program: cfs4_300 (with a
//!       buffer a channel; the default) or cfs4_200. The chip's flash is made anew.
//! - feed_unit_program=package | blank
//!       with "firmware": what the chip's flash is made with - the program of the printer's
//!       firmware package (the default), or nothing but the boot loader, so that the printer's
//!       power-on tool writes the program. The chip's flash is made anew.
//!
//! The tags are read by a board of their own on the same line (address 0x11, in the emulator
//! in t113_rs485.c), not by the unit; a printer has it when it has the unit.
//!
//! While the printer runs, `scribbler control ID nano_a=out` and the like are the person at the
//! unit (`control_words`), `tag_a=off` and the like the person at the spools
//! (`tag_control_words`), and `status` has them under "feed_unit" and "tags".
//! The unit's words, for an inlet A to D (the emulator takes them; creality_nano.c says what
//! each does to the filament): nano_a=out (pulled out), =in (one pushed in), =empty (the spool
//! runs out: what is in the tube goes on to the nozzle, the head's switch opens when its end
//! has passed), =jam (stuck in the unit), =clog (stuck beyond the unit: a blocked hot end),
//! =ok (free again); nano=off | on (the unit's cable).

use serde_json::Value;
use std::path::Path;

/// The printer's model can have the unit.
pub fn supported(model: &Value) -> bool {
    model["feed_unit"]["version"].as_str().is_some_and(|v| v.len() == 25)
}

/// The printer's settings fit it with the unit.
pub fn fitted(model: &Value, settings: &Value) -> bool {
    if !supported(model) || crate::cfs::count(model, settings) > 0 {
        return false;   // (a printer that can have either has the filament box when both are asked for)
    }
    match &settings["feed_unit"] {
        Value::Bool(b) => *b,
        Value::String(s) => matches!(s.as_str(), "on" | "true" | "yes" | "1"),
        Value::Number(n) => n.as_u64() == Some(1),
        _ => model["feed_unit"]["default"].as_bool().unwrap_or(false),
    }
}

/// The printer has one tool head for the unit's four filaments (the SPARKX i7), not a hot end for each (the K3).
pub fn one_head(model: &Value) -> bool {
    model["feed_unit"]["heads"].as_u64() == Some(1)
}

/// The settings run the unit's own program in an emulated chip (and the printer has such a unit).
pub fn firmware(model: &Value, settings: &Value) -> bool {
    fitted(model, settings) && settings["feed_unit_emulation"].as_str() == Some("firmware")
}

/// Which board the unit is, with its own program: "300" or "200" on a K3; "015" (the CAN builds) on a printer with one tool head.
pub fn hardware_of(model: &Value, settings: &Value) -> &'static str {
    if one_head(model) { "015" } else { hardware(settings) }
}

/// ... the setting alone ("300" or "200").
pub fn hardware(settings: &Value) -> &'static str {
    match &settings["feed_unit_hardware"] {
        Value::String(s) if s == "200" => "200",
        Value::Number(n) if n.as_u64() == Some(200) => "200",
        _ => "300",
    }
}

/// The chip's flash is made with the boot loader only: the printer's tool writes the program.
pub fn blank(settings: &Value) -> bool {
    settings["feed_unit_program"].as_str() == Some("blank")
}

/// Files of a printer whose unit runs its own program: the unit's description, the chip's
/// flash, where its filaments were left; in the run directory its console (the program's log).
pub const UNIT_FILE: &str = "unit.txt";
pub const UNIT_FLASH: &str = "unit-flash.bin";
pub const UNIT_STORE: &str = "unit-state.txt";
pub const UNIT_CONSOLE: &str = "unit-console.log";
/// Where the unit's programs of the printer's firmware package are kept in its directory.
pub const UNIT_PROGRAMS: &str = "fw-units/cfs_nano";

/// Our boot loader for the unit's chip (firmware/unit-boot, its "nano" variant: RS-485).
pub const LOADER: &[u8] = include_bytes!("../../../firmware/unit-boot/nano.bin");
/// ... its "nano-can" variant: CAN, answers on 435 (the unit's 015 builds).
pub const LOADER_CAN: &[u8] = include_bytes!("../../../firmware/unit-boot/nano-can.bin");

/// The loader for this printer's unit.
pub fn loader(model: &Value) -> &'static [u8] {
    if one_head(model) { LOADER_CAN } else { LOADER }
}

/// mm from the unit to the tool head's filament switch, where the model does not say: more than
/// the 620 mm the unit's program feeds a filament by itself when it is put in.
pub const PATH: u64 = 700;

/// Where the unit's programs are in a firmware package's usr/share/klipper/fw (the K3's: cfs_nano; the i7's, i8's: cfsnano).
pub const PACKAGE_DIRS: [&str; 2] = ["cfs_nano", "cfsnano"];

/// The program for this board among the files of a firmware package's fw/cfs_nano: its name.
pub fn program_in(dir: &Path, hardware: &str) -> Option<String> {
    let prefix = format!("cfs4_{hardware}_");
    let mut names: Vec<String> = std::fs::read_dir(dir).ok()?.filter_map(|e| e.ok()?.file_name().into_string().ok())
        .filter(|n| n.starts_with(&prefix) && n.ends_with(".bin") && n.len() == 29).collect();
    names.sort();
    names.pop()
}

/// The description of a unit that runs its own program, for its emulator (unit_frame.c, nano_board.c):
/// `version` is the 25 characters of the program's file name - the board and the program.
pub fn unit_description(model: &Value, settings: &Value, version: &str) -> String {
    let mask = spools(settings).unwrap_or(0x0f);
    let mut out = String::from("# Filament feed unit (CFS nano) running its own program. Made by the launcher at each start: do not edit.\n");
    out += &format!("unit 4e414e4f0000000000000001 {version}\n");
    for i in 0..4 {
        out += &format!("inlet {} {}\n", (b'A' + i) as char, if mask >> i & 1 == 1 { "spool" } else { "none" });
    }
    if one_head(model) {
        // the i7: one tool head behind a joint of the four ways; inlet A is the program's CH1 (chosen: nothing tells otherwise)
        out += &format!("heads 1\npath {}\norder straight\n", model["feed_unit"]["path"].as_u64().unwrap_or(PATH));
    } else {
        out += &format!("path {}\norder reversed\n", model["feed_unit"]["path"].as_u64().unwrap_or(PATH));
    }
    out
}

/// The command line of the unit's emulator, after the program's name: the chip counts its
/// instructions as the printer's other chips do; its RS-485 line and the program's console.
/// The K3's unit on RS-485 is the machine cfs-nano-unit; the i7's on CAN creality-unit with board=nano-can (unit_frame.c).
pub fn unit_args(model: &Value, dir: &Path, run: &Path, program: Option<&Path>, ends: &mut crate::qmp::Endpoints) -> Vec<std::ffi::OsString> {
    let comma = |p: &Path| p.display().to_string().replace(',', ",,");
    let kind = if one_head(model) { "creality-unit,board=nano-can" } else { "cfs-nano-unit" };
    let mut machine = format!("{kind},desc={},flash={},loader={},link={},store={}", comma(&dir.join(UNIT_FILE)), comma(&dir.join(UNIT_FLASH)),
                              comma(&run.join("nano-boot.bin")), comma(&run.join(crate::cfs::LINK)), comma(&dir.join(UNIT_STORE)));
    if let Some(p) = program {
        machine += &format!(",program={}", comma(p));
    }
    let mut a: Vec<std::ffi::OsString> = Vec::new();
    for s in ["-display", "none", "-icount", "shift=3,sleep=on,align=on", "-M", &machine, "-serial", &ends.get("unit").qemu_server(),
              "-serial", &format!("file:{UNIT_CONSOLE}"), "-monitor", &ends.get("unit-mon").qemu_server(), "-qmp", &ends.get("unit-qmp").qemu_server()] {
        a.push(s.into());
    }
    a
}

/// The inlets with filament, as the settings say: a bit each, A the lowest.
fn spools(settings: &Value) -> Result<u8, String> {
    let Some(text) = settings["feed_unit_spools"].as_str() else { return Ok(0x0f) };
    if text.eq_ignore_ascii_case("none") {
        return Ok(0);
    }
    let mut mask = 0;
    for c in text.to_uppercase().chars().filter(|c| !matches!(c, ',' | ' ')) {
        if !('A'..='D').contains(&c) {
            return Err(format!("feed_unit_spools: the inlets with filament, of A to D (\"ABD\"), or \"none\" - not \"{text}\""));
        }
        mask |= 1 << (c as u8 - b'A');
    }
    Ok(mask)
}

/// What the tag board's boot loader says to the printer's update tool: the board and the
/// program the K3's firmware ships for it (/usr/share/klipper/fw/F039/rfid), so that nothing
/// is written. A model can say another ("feed_unit": {"tag_board": ...}).
const TAG_BOARD: &str = "rfd0_010_G21-rfd0_000_014";

/// What is at the four tag readers, as the settings say: for each the description's words
/// after "tag LETTER" (a tag's 40 characters and the percent left, or "none"). None: no board.
fn tags(settings: &Value) -> Result<Option<[String; 4]>, String> {
    let with_filament = spools(settings)?;
    let mut out: [String; 4] = std::array::from_fn(|i| {
        let (material, colour) = crate::cfs::DEFAULT_SLOTS[i];
        if with_filament >> i & 1 == 1 { format!("{} 100", crate::cfs::tag(material, colour, i + 1)) } else { "none".into() }
    });
    let text = settings["feed_unit_tags"].as_str().unwrap_or("").trim();
    if text.eq_ignore_ascii_case("off") {
        return Ok(None);
    }
    if text.eq_ignore_ascii_case("none") {
        return Ok(Some(std::array::from_fn(|_| "none".into())));
    }
    for word in text.split([',', ' ']).filter(|w| !w.is_empty()) {
        let (place, what) = word.split_once('=').ok_or(format!("feed_unit_tags: \"{word}\": an inlet A to D, \"=\", its spool's tag (A=pla/FF0000/80, B=none); or \"none\", or \"off\""))?;
        let i = match place.to_uppercase().as_bytes() {
            [c @ b'A'..=b'D'] => (c - b'A') as usize,
            _ => return Err(format!("feed_unit_tags: \"{word}\": the inlet is A to D")),
        };
        let words = crate::cfs::slot_words(what, i + 1).map_err(|e| format!("feed_unit_tags: {e}"))?;
        out[i] = if words == "unknown" { "none".into() } else { words };
    }
    Ok(Some(out))
}

/// Whether a setting of this module's may be given this value: an error says what it wants.
pub fn check_setting(model: &Value, key: &str, value: &Value) -> Result<(), String> {
    if !supported(model) {
        return Err("this printer has no filament feed unit (its model has no \"feed_unit\")".into());
    }
    match key {
        "feed_unit" => {
            let ok = matches!(value, Value::Bool(_)) || matches!(value.as_u64(), Some(0 | 1))
                || matches!(value.as_str(), Some("on" | "off" | "true" | "false" | "yes" | "no" | "0" | "1"));
            if ok { Ok(()) } else { Err("feed_unit: on or off".into()) }
        }
        "feed_unit_emulation" => match value.as_str() {
            Some("model" | "firmware") => Ok(()),
            _ => Err("feed_unit_emulation: model (the unit answers as its program would) or firmware (the unit's own program in an emulated chip)".into()),
        },
        "feed_unit_hardware" if one_head(model) => Err("feed_unit_hardware: this printer's unit is board 015, always".into()),
        "feed_unit_hardware" => if matches!(value.as_str(), Some("300" | "200")) || matches!(value.as_u64(), Some(300 | 200)) { Ok(()) } else {
            Err("feed_unit_hardware: 300 (with buffers) or 200".into())
        },
        "feed_unit_program" => if matches!(value.as_str(), Some("package" | "blank")) { Ok(()) } else {
            Err("feed_unit_program: package (the program of the printer's firmware) or blank (the boot loader only: the printer writes the program)".into())
        },
        "feed_unit_tags" if one_head(model) => Err("feed_unit_tags: this printer has no board that reads the spools' tags".into()),
        "feed_unit_tags" => tags(&serde_json::json!({"feed_unit_tags": value})).map(|_| ()),
        _ => spools(&serde_json::json!({"feed_unit_spools": value})).map(|_| ()),
    }
}

/// The description of the unit for the emulator (among the machine's cfs=FILE;
/// creality_nano.c has the lines). None: no unit.
pub fn description(model: &Value, settings: &Value) -> Option<String> {
    if !fitted(model, settings) {
        return None;
    }
    let version = model["feed_unit"]["version"].as_str()?;
    let mask = spools(settings).unwrap_or(0x0f);
    let mut out = String::from("# Filament feed unit (CFS nano). Made by the launcher from the printer's settings at each start: do not edit.\n");
    if firmware(model, settings) {
        // the unit is an emulator of its own (`unit_description`): here only what else is on the line
        out += "# (the unit itself runs its own program in an emulator of its own: unit.txt)\n";
    } else {
        // the chip's number is made up; no serial number, as a unit that was never given one
        out += &format!("unit 4e414e4f0000000000000001 {version}\n");
        for i in 0..4 {
            out += &format!("inlet {} {}\n", (b'A' + i) as char, if mask >> i & 1 == 1 { "spool" } else { "none" });
        }
    }
    if one_head(model) && !firmware(model, settings) {
        out += "heads 1\n";
    }
    if let Some(path) = model["feed_unit"]["path"].as_u64().filter(|_| !firmware(model, settings)) {
        out += &format!("path {path}\n");
    }
    if one_head(model) {
        return Some(out);
    }
    // the board that reads the spools' tags: its boot loader (class fb, kind 4; the chip's number is made up) and its readers
    if let Ok(Some(tags)) = tags(settings) {
        out += &format!("boot fb 04 544147530000000000000001 {}\n", model["feed_unit"]["tag_board"].as_str().unwrap_or(TAG_BOARD));
        for (i, what) in tags.iter().enumerate() {
            out += &format!("tag {} {what}\n", (b'A' + i as u8) as char);
        }
    }
    Some(out)
}

/// The printer's settings give it the board that reads the spools' tags.
pub fn tag_board(model: &Value, settings: &Value) -> bool {
    fitted(model, settings) && !one_head(model) && matches!(tags(settings), Ok(Some(_)))
}

/// What the board's emulator is started with besides, for a printer with the unit: the options
/// after its -M ("": none). The files are the filament boxes' (`cfs`): a printer has one or the other.
pub fn machine_options(model: &Value, settings: &Value, dir: &Path, run: &Path) -> String {
    if !fitted(model, settings) {
        return String::new();
    }
    let comma = |p: &Path| p.display().to_string().replace(',', ",,");
    let unit = if firmware(model, settings) { ",rs485-unit=unit" } else { "" };
    format!(",cfs={},cfs-link={},cfs-store={}{unit}", comma(&dir.join(crate::cfs::FILE)), comma(&run.join(crate::cfs::LINK)), comma(&dir.join(crate::cfs::STORE)))
}

/// Of what a person does to the running printer ("filament0=out nano_a=out"), the words that
/// are for the unit, and the rest.
pub fn control_words(words: &str) -> (String, String) {
    let (unit, rest): (Vec<&str>, Vec<&str>) = words.split_whitespace().partition(|w| w.to_lowercase().starts_with("nano"));
    (unit.join(" ").to_lowercase(), rest.join(" "))
}

/// ... and the words that are for the tag readers ("tag_a=off", "=on", "tag_b=petg/00FF00/40",
/// "tags=off"), as the emulator takes them (a spool's tag as its 40 characters), and the rest.
pub fn tag_control_words(words: &str) -> Result<(String, String), String> {
    let (tags, rest): (Vec<&str>, Vec<&str>) = words.split_whitespace().partition(|w| w.to_lowercase().starts_with("tag"));
    let mut out = Vec::new();
    for word in tags {
        let (key, value) = word.split_once('=').ok_or(format!("\"{word}\": tag_a=off, =on, or a spool (tag_a=pla/FF0000/80); tags=off, =on"))?;
        let key = key.to_lowercase();
        if matches!(value.to_lowercase().as_str(), "off" | "on" | "none") || key == "tags" {
            out.push(format!("{key}={}", value.to_lowercase()));
        } else {
            let number = 1 + key.bytes().nth(4).map_or(0, |c| c.saturating_sub(b'a') as usize % 4);
            out.push(format!("{key}={}", crate::cfs::slot_words(value, number)?.replace(' ', "/")));
        }
    }
    Ok((out.join(" "), rest.join(" ")))
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    #[test]
    fn the_unit_by_settings() {
        let off = json!({"feed_unit": {"version": "cfs4_300_G31-cfs4_326_000"}});
        let on = json!({"feed_unit": {"version": "cfs4_300_G31-cfs4_326_000", "default": true}});
        let none = json!({});
        assert!(!fitted(&off, &json!({})));
        assert!(fitted(&off, &json!({"feed_unit": "on"})));
        assert!(fitted(&on, &json!({})));
        assert!(!fitted(&on, &json!({"feed_unit": "off"})));
        assert!(!fitted(&none, &json!({"feed_unit": "on"})));
        assert!(description(&off, &json!({})).is_none());
        assert_eq!(machine_options(&off, &json!({}), Path::new("/m"), Path::new("/m/run")), "");
        assert_eq!(machine_options(&on, &json!({}), Path::new("/m"), Path::new("/m/run")), ",cfs=/m/cfs.txt,cfs-link=/m/run/world.cfs,cfs-store=/m/cfs-state.txt");

        let d = description(&on, &json!({"feed_unit_spools": "a,C"})).unwrap();
        let lines: Vec<&str> = d.lines().filter(|l| !l.starts_with('#')).collect();
        assert_eq!(lines, ["unit 4e414e4f0000000000000001 cfs4_300_G31-cfs4_326_000", "inlet A spool", "inlet B none", "inlet C spool", "inlet D none",
                           "boot fb 04 544147530000000000000001 rfd0_010_G21-rfd0_000_014",
                           "tag A AB1240276A21010010E539350330000001000000 100", "tag B none",
                           "tag C AB1240276A21010010FDD8350330000003000000 100", "tag D none"]);
        assert!(description(&on, &json!({})).unwrap().contains("inlet D spool"));
        assert!(description(&on, &json!({"feed_unit_spools": "none"})).unwrap().contains("inlet A none"));

        assert!(check_setting(&off, "feed_unit", &json!("on")).is_ok());
        assert!(check_setting(&off, "feed_unit", &json!(3)).is_err());
        assert!(check_setting(&off, "feed_unit_spools", &json!("ABE")).is_err());
        assert!(check_setting(&off, "feed_unit_spools", &json!("dcba")).is_ok());
        assert!(check_setting(&none, "feed_unit", &json!("on")).is_err());
    }

    #[test]
    fn the_unit_with_its_own_program() {
        let k3 = json!({"feed_unit": {"version": "cfs4_300_G31-cfs4_326_000", "default": true}});
        let i7 = json!({"feed_unit": {"version": "cfs4_015_G31-cfs4_154_000", "heads": 1}});
        let fw = json!({"feed_unit_emulation": "firmware", "feed_unit_spools": "AC"});
        assert!(!firmware(&k3, &json!({})) && !firmware(&k3, &json!({"feed_unit_emulation": "model"})));
        assert!(firmware(&k3, &fw) && !firmware(&k3, &json!({"feed_unit_emulation": "firmware", "feed_unit": "off"})));
        assert!(firmware(&i7, &json!({"feed_unit": "on", "feed_unit_emulation": "firmware"})));
        // the board's line then has the tag board only, and goes on to the unit's emulator
        let d = description(&k3, &fw).unwrap();
        assert!(!d.lines().any(|l| l.starts_with("unit ") || l.starts_with("inlet ") || l.starts_with("path ")), "{d}");
        assert!(d.contains("boot fb 04 ") && d.contains("tag A ") && d.contains("tag B none"));
        assert_eq!(machine_options(&k3, &fw, Path::new("/m"), Path::new("/m/run")), ",cfs=/m/cfs.txt,cfs-link=/m/run/world.cfs,cfs-store=/m/cfs-state.txt,rs485-unit=unit");
        assert!(tag_board(&k3, &fw));
        let u = unit_description(&k3, &fw, "cfs4_300_G31-cfs4_326_000");
        let lines: Vec<&str> = u.lines().filter(|l| !l.starts_with('#')).collect();
        assert_eq!(lines, ["unit 4e414e4f0000000000000001 cfs4_300_G31-cfs4_326_000", "inlet A spool", "inlet B none", "inlet C spool", "inlet D none", "path 700", "order reversed"]);
        assert_eq!((hardware(&json!({})), hardware(&json!({"feed_unit_hardware": "200"})), hardware(&json!({"feed_unit_hardware": 200}))), ("300", "200", "200"));
        assert!(blank(&json!({"feed_unit_program": "blank"})) && !blank(&json!({})));
        assert!(check_setting(&k3, "feed_unit_emulation", &json!("firmware")).is_ok() && check_setting(&k3, "feed_unit_emulation", &json!("real")).is_err());
        assert!(check_setting(&i7, "feed_unit_emulation", &json!("firmware")).is_ok() && check_setting(&i7, "feed_unit_emulation", &json!("model")).is_ok());
        assert!(check_setting(&i7, "feed_unit_hardware", &json!("300")).is_err() && hardware_of(&i7, &json!({})) == "015" && hardware_of(&k3, &json!({})) == "300");
        assert!(check_setting(&k3, "feed_unit_hardware", &json!("200")).is_ok() && check_setting(&k3, "feed_unit_hardware", &json!("015")).is_err());
        assert!(check_setting(&k3, "feed_unit_program", &json!("blank")).is_ok() && check_setting(&k3, "feed_unit_program", &json!("mine")).is_err());
        // the loader is ours and small: below the page a sibling unit's program writes to
        assert!(LOADER.len() > 1000 && LOADER.len() < 0x3800 && &LOADER[0x100..0x10c] == b"cfs4_300_G31");
        // the emulator's command line
        let mut ends = crate::qmp::Endpoints::new(Path::new("/m/run"));
        let line: Vec<String> = unit_args(&k3, Path::new("/m"), Path::new("/m/run"), Some(Path::new("/m/fw-units/cfs_nano/cfs4_300_G31-cfs4_326_000.bin")), &mut ends)
            .iter().map(|a| a.to_string_lossy().to_string()).collect();
        if cfg!(unix) {
            assert_eq!(line.join(" "), "-display none -icount shift=3,sleep=on,align=on -M cfs-nano-unit,desc=/m/unit.txt,flash=/m/unit-flash.bin,loader=/m/run/nano-boot.bin,\
link=/m/run/world.cfs,store=/m/unit-state.txt,program=/m/fw-units/cfs_nano/cfs4_300_G31-cfs4_326_000.bin -serial unix:unit.sock,server=on,wait=off \
-serial file:unit-console.log -monitor unix:unit-mon.sock,server=on,wait=off -qmp unix:unit-qmp.sock,server=on,wait=off");
        }
        // the i7's unit: board 015 on CAN, one tool head
        let fw7 = json!({"feed_unit": "on", "feed_unit_emulation": "firmware", "feed_unit_spools": "AB"});
        let u = unit_description(&i7, &fw7, "cfs4_015_G31-cfs4_154_000");
        assert!(u.contains("heads 1\npath 500\norder straight\n") || u.contains("heads 1\npath 700\norder straight\n"), "{u}");
        let d = description(&i7, &fw7).unwrap();
        assert!(!d.lines().any(|l| l.starts_with("unit ") || l.starts_with("heads")), "{d}");
        assert!(machine_options(&i7, &fw7, Path::new("/m"), Path::new("/m/run")).ends_with(",rs485-unit=unit"));
        let line: Vec<String> = unit_args(&i7, Path::new("/m"), Path::new("/m/run"), None, &mut ends).iter().map(|a| a.to_string_lossy().to_string()).collect();
        assert!(line.join(" ").contains("-M creality-unit,board=nano-can,desc="));
        assert!(loader(&i7) == LOADER_CAN && loader(&k3) == LOADER && &LOADER_CAN[0x100..0x10c] == b"cfs4_015_G31");
    }

    #[test]
    fn a_k3_has_it_unless_switched_off() {
        let models: Value = serde_json::from_str(include_str!("models.json")).unwrap();
        let k3 = models.as_array().unwrap().iter().find(|m| m["id"] == "k3").unwrap();
        assert!(fitted(k3, &json!({})));
        assert!(!fitted(k3, &json!({"feed_unit": "off"})));
        assert!(description(k3, &json!({})).unwrap().contains(" cfs4_300_G31-cfs4_326_000\n"));
        // the SPARKX i7 can have one, and no other model; only it can have a unit or a filament box (never both at once)
        for m in models.as_array().unwrap() {
            assert!(m["id"] == "k3" || m["id"] == "sparkx-i7" || !supported(m));
            assert!(m["id"] == "sparkx-i7" || !(supported(m) && crate::cfs::supported(m)));
            assert!(!(fitted(m, &json!({"feed_unit": "on", "cfs": "on"})) && crate::cfs::count(m, &json!({"feed_unit": "on", "cfs": "on"})) > 0));
        }
    }

    #[test]
    fn an_i7s_unit_has_one_tool_head() {
        let models: Value = serde_json::from_str(include_str!("models.json")).unwrap();
        let i7 = models.as_array().unwrap().iter().find(|m| m["id"] == "sparkx-i7").unwrap();
        assert!(supported(i7) && one_head(i7));
        let d = description(i7, &json!({"feed_unit": "on", "feed_unit_spools": "AB"})).unwrap();
        let lines: Vec<&str> = d.lines().filter(|l| !l.starts_with('#')).collect();
        assert_eq!(lines, ["unit 4e414e4f0000000000000001 cfs4_015_G31-cfs4_154_000", "inlet A spool", "inlet B spool", "inlet C none", "inlet D none",
                           "heads 1", "path 550"]);
        assert!(!tag_board(i7, &json!({"feed_unit": "on"})));
        assert!(check_setting(i7, "feed_unit_tags", &json!("A=pla")).is_err());
        assert!(check_setting(i7, "feed_unit", &json!("on")).is_ok());
        let k3 = models.as_array().unwrap().iter().find(|m| m["id"] == "k3").unwrap();
        assert!(!one_head(k3) && !description(k3, &json!({})).unwrap().contains("heads"));
    }

    #[test]
    fn the_spools_tags() {
        let on = json!({"feed_unit": {"version": "cfs4_300_G31-cfs4_326_000", "default": true}});
        let lines = |settings: Value| -> Vec<String> {
            description(&on, &settings).unwrap().lines().filter(|l| l.starts_with("tag ") || l.starts_with("boot ")).map(String::from).collect()
        };
        // four spools of Hyper PLA in four colours
        let d = lines(json!({}));
        assert_eq!(d.len(), 5);
        assert_eq!(d[2], "tag B AB1240276A210100101E88E50330000002000000 100");
        assert_eq!(d[4], "tag D AB1240276A21010010FFFFFF0330000004000000 100");
        assert!(tag_board(&on, &json!({})));
        // some given, one without a tag
        let d = lines(json!({"feed_unit_tags": "b=petg/00ff00/40, C=none"}));
        assert_eq!(d[2], "tag B AB1240276A2106002000FF000330000002000000 40");
        assert_eq!(d[3], "tag C none");
        assert_eq!(d[4], "tag D AB1240276A21010010FFFFFF0330000004000000 100");
        // no tag anywhere; no board
        assert_eq!(lines(json!({"feed_unit_tags": "none"}))[1..], ["tag A none", "tag B none", "tag C none", "tag D none"]);
        assert!(lines(json!({"feed_unit_tags": "off"})).is_empty());
        assert!(!tag_board(&on, &json!({"feed_unit_tags": "off"})));
        assert!(!tag_board(&on, &json!({"feed_unit": "off"})));
        assert!(check_setting(&on, "feed_unit_tags", &json!("A=pla")).is_ok());
        assert!(check_setting(&on, "feed_unit_tags", &json!("E=pla")).is_err());
        assert!(check_setting(&on, "feed_unit_tags", &json!("A=wood")).is_err());
        assert!(check_setting(&on, "feed_unit_tags", &json!("pla")).is_err());

        assert_eq!(tag_control_words("nano_a=out TAG_A=off tag_b=on tags=OFF fan0=blocked").unwrap(), ("tag_a=off tag_b=on tags=off".into(), "nano_a=out fan0=blocked".into()));
        assert_eq!(tag_control_words("tag_c=pla/ff0000/80").unwrap().0, "tag_c=AB1240276A21010010FF00000330000003000000/80");
        assert!(tag_control_words("tag_c=wood").is_err());
        assert!(tag_control_words("tag_c").is_err());
    }

    #[test]
    fn words_for_the_unit() {
        assert_eq!(control_words("filament0=out NANO_A=out fan0=blocked nano=off"), ("nano_a=out nano=off".into(), "filament0=out fan0=blocked".into()));
        assert_eq!(control_words("cfs1a=out"), ("".into(), "cfs1a=out".into()));
        assert_eq!(control_words("nano_b=clog tag_b=off"), ("nano_b=clog".into(), "tag_b=off".into()));
    }
}
