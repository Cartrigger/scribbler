//! Creality's filament box (CFS) as a part a printer can be fitted with.
//!
//! The box itself is in the emulator (qemu/hw/arm/creality_cfs.c: one to four boxes on the
//! printer's RS-485 line, coupled to the simulated machine through a file beside "world").
//! Here: which printers can have one, what a printer's settings say about its boxes, and the
//! description of them that the emulator is started with.
//!
//! A printer can be fitted with boxes when its model in models.json has "cfs":
//!   "cfs": {"version": "cfs0_050_G30-cfs0_000_152"}
//! - "version": what the box's boot loader says to the printer's update tool: the board's
//!   name and the box firmware that this printer's firmware ships for it
//!   (/usr/share/klipper/fw/cfs/version.json), so that the tool finds nothing to write.
//! Its board must take the machine options "cfs" and "cfs-link" (the T113 mainboards do).
//! A version that begins "cfs2" makes it a CFS lite (the SPARKX i7's four-channel feeder on its
//! CAN bus: one at most; the emulator's creality_cfs.c has what is different). "tube": mm from
//! the box to the tool head's filament switch.
//!
//! The printer's settings (`scribbler set ID ...`):
//! - cfs=on | off | 1..4       no box, or so many (on: one). From the next start.
//! - cfs_slots=1A=pla/FF0000/80,1B=unknown,1C=none,...
//!       what is in the slots, where it is not the default (four spools of Hyper PLA in four
//!       colours): box and slot, then MATERIAL/COLOUR/PERCENT-LEFT (the material by a name
//!       below or the five digits of the printer's material database; colour and percent may
//!       be left out), or "unknown" (a spool without a tag), or "none" (no spool).
//!
//! While the printer runs, `scribbler control ID cfs1a=out` and the like are the person at the
//! box (`control_words`), and `status` has the boxes under "cfs".

use serde_json::{json, Value};
use std::path::Path;

/// Materials by name: the ids of the printers' material database
/// (/etc/sysConfig/defData/material_database.json, "base.id"; a tag carries "1" before it).
const MATERIALS: [(&str, &str); 8] = [
    ("pla", "01001"),       // Hyper PLA
    ("pla-cf", "02001"),    // Hyper PLA-CF
    ("abs", "03001"),       // Hyper ABS
    ("cr-pla", "04001"),
    ("silk", "05001"),      // CR-Silk
    ("petg", "06002"),      // Hyper PETG
    ("ender-pla", "08001"),
    ("tpu", "10001"),       // HP-TPU
];

/// What the slots of a box hold unless the settings say otherwise: (material, colour).
pub(crate) const DEFAULT_SLOTS: [(&str, &str); 4] = [("01001", "E53935"), ("01001", "1E88E5"), ("01001", "FDD835"), ("01001", "FFFFFF")];

/// The printer's model can have filament boxes.
pub fn supported(model: &Value) -> bool {
    model["cfs"]["version"].as_str().is_some_and(|v| v.len() == 25)
}

/// The K1 family's CFS-C kit (a box version "cfsc..."): one box and a cutter module on a CAN bus
/// behind a USB adapter (qemu/hw/mips/x2000_cfsc.c), not boxes on an RS-485 line.
pub fn kit(model: &Value) -> bool {
    model["cfs"]["version"].as_str().is_some_and(|v| v.starts_with("cfsc"))
}

/// Where in the board's emulator the boxes' cfs-control and cfs-status are.
pub fn qom_path(model: &Value) -> &'static str {
    if kit(model) { "/machine/cfsc" } else { "/chardevs/rs485" }
}

/// How many boxes the printer's settings fit it with (0: none).
pub fn count(model: &Value, settings: &Value) -> usize {
    if !supported(model) {
        return 0;
    }
    let max = if kit(model) { 1 } else { 4 };
    match &settings["cfs"] {
        Value::Bool(true) => 1,
        Value::Number(n) => n.as_u64().filter(|n| *n <= max).unwrap_or(0) as usize,
        Value::String(s) => match s.as_str() {
            "on" | "true" | "yes" => 1,
            n => n.parse::<usize>().ok().filter(|n| *n as u64 <= max).unwrap_or(0),
        },
        _ => 0,
    }
}

/// The 40 characters a box reads from a spool's tag: date 5, supplier 4, batch 2, material 6
/// ("1" and the database's id), colour 7 ("0RRGGBB"), length in metres 4, number 6, reserve 6.
pub fn tag(material: &str, colour: &str, number: usize) -> String {
    format!("AB1240276A21{material}0{}0330{number:06}000000", colour.to_uppercase())
}

/// One slot as the settings give it: "pla/FF0000/80", "unknown", "none" -> the description's
/// words after "slot BOX LETTER".
pub(crate) fn slot_words(spec: &str, number: usize) -> Result<String, String> {
    let spec = spec.trim();
    // a tag's 40 characters as they are ("tag:" and the record; e.g. a Spoolman spool's number in its reserve, 34..40)
    if let Some(raw) = spec.strip_prefix("tag:") {
        let (record, left) = raw.split_once('/').unwrap_or((raw, "100"));
        if record.len() != 40 || !record.chars().all(|c| c.is_ascii_alphanumeric()) {
            return Err(format!("\"{spec}\": a tag is 40 letters and digits"));
        }
        let left = left.trim_end_matches('%').parse::<u32>().ok().filter(|p| *p <= 100).ok_or(format!("\"{spec}\": how much is left is 0 to 100"))?;
        return Ok(format!("{record} {left}"));
    }
    if spec == "none" || spec == "empty" || spec == "unknown" {
        return Ok(if spec == "unknown" { "unknown".into() } else { "none".into() });
    }
    let mut parts = spec.split('/');
    let name = parts.next().unwrap_or("").to_lowercase();
    let material = match MATERIALS.iter().find(|(n, _)| *n == name) {
        Some((_, id)) => id.to_string(),
        None if name.len() == 5 && name.chars().all(|c| c.is_ascii_digit()) => name,
        None => return Err(format!("\"{spec}\": the material is one of {}, or five digits of the printer's material database",
                                   MATERIALS.iter().map(|(n, _)| *n).collect::<Vec<_>>().join(", "))),
    };
    let colour = parts.next().unwrap_or("FFFFFF").trim_start_matches('#');
    if colour.len() != 6 || !colour.chars().all(|c| c.is_ascii_hexdigit()) {
        return Err(format!("\"{spec}\": the colour is six hex digits, RRGGBB"));
    }
    let left = match parts.next() {
        Some(p) => p.trim_end_matches('%').parse::<u32>().ok().filter(|p| *p <= 100).ok_or(format!("\"{spec}\": how much is left is 0 to 100"))?,
        None => 100,
    };
    Ok(format!("{} {left}", tag(&material, colour, number)))
}

/// The settings' "cfs_slots" as (box from 0, slot from 0, what is in it); an error names the word.
fn slots(settings: &Value) -> Result<Vec<(usize, usize, String)>, String> {
    let mut out = Vec::new();
    for word in settings["cfs_slots"].as_str().unwrap_or("").split([',', ' ']).filter(|w| !w.is_empty()) {
        let (place, what) = word.split_once('=').ok_or(format!("\"{word}\": BOX and SLOT, \"=\", what is in it (1A=pla/FF0000)"))?;
        let p = place.to_uppercase().into_bytes();
        if p.len() != 2 || !(b'1'..=b'4').contains(&p[0]) || !(b'A'..=b'D').contains(&p[1]) {
            return Err(format!("\"{word}\": the place is a box 1 to 4 and a slot A to D (1A)"));
        }
        let (b, s) = ((p[0] - b'1') as usize, (p[1] - b'A') as usize);
        out.push((b, s, slot_words(what, 1 + 4 * b + s)?));
    }
    Ok(out)
}

/// Whether a setting of this module's may be given this value: an error says what it wants.
pub fn check_setting(model: &Value, key: &str, value: &Value) -> Result<(), String> {
    if !supported(model) {
        return Err("this printer cannot be fitted with a filament box (its model has no \"cfs\")".into());
    }
    match key {
        "cfs" => {
            let ok = matches!(value, Value::Bool(_)) || value.as_u64().is_some_and(|n| n <= 4)
                || matches!(value.as_str(), Some("on" | "off" | "true" | "false" | "yes" | "no" | "0" | "1" | "2" | "3" | "4"));
            if ok { Ok(()) } else { Err("cfs: on, off, or how many boxes (1 to 4)".into()) }
        }
        _ => slots(&json!({"cfs_slots": value})).map(|_| ()),
    }
}

/// The description of the printer's boxes for the emulator (the machine's cfs=FILE;
/// creality_cfs.c has the lines). None: no box.
pub fn description(model: &Value, settings: &Value) -> Option<String> {
    let n = count(model, settings);
    if n == 0 {
        return None;
    }
    let version = model["cfs"]["version"].as_str()?;
    let given = slots(settings).unwrap_or_default();
    let mut out = String::from("# Filament boxes (CFS). Made by the launcher from the printer's settings at each start: do not edit.\n");
    // the tube from the box to the tool head's filament switch, where the model says it (mm; without: the emulator's 1100)
    if let Some(tube) = model["cfs"]["tube"].as_u64() {
        out += &format!("tube {tube}\n");
    }
    // boxes whose program starts by itself after power-on (the K1 CFS kit's: its host, AFC, never speaks to a loader)
    if let Some(s) = model["cfs"]["self_start_s"].as_u64() {
        out += &format!("selfstart {s}\n");
    }
    for b in 0..n {
        // the chip's number and the serial number are made up: the printer only wants them to differ
        let uid: Vec<u8> = [b"CFS".as_slice(), &[b'A' + b as u8, 0, 0, 0, 0, 0, 0, 0, 0x0a + b as u8]].concat();
        out += &format!("box {} {version} NOCRYVMCFS{:09}\n", uid.iter().map(|x| format!("{x:02x}")).collect::<String>(), b + 1);
        for s in 0..4 {
            let what = given.iter().rev().find(|(gb, gs, _)| (*gb, *gs) == (b, s)).map(|(_, _, w)| w.clone())
                .unwrap_or_else(|| { let (m, c) = DEFAULT_SLOTS[(s + b) % 4]; format!("{} 100", tag(m, c, 1 + 4 * b + s)) });
            out += &format!("slot {} {} {what}\n", b + 1, (b'A' + s as u8) as char);
        }
    }
    Some(out)
}

/// What the board's emulator is started with besides, for a printer with boxes: the options
/// after its -M ("": none). `dir`: the printer's, where the description is written at each
/// start (`FILE`); `run`: where its emulators run, with the file "world" of the simulated machine.
pub const FILE: &str = "cfs.txt";
pub const LINK: &str = "world.cfs";
/// ... and in the printer's directory the emulator keeps how the boxes were left (which filament
/// is in the tool head, what is left on the spools). Forgotten when the settings change the boxes.
pub const STORE: &str = "cfs-state.txt";

pub fn machine_options(model: &Value, settings: &Value, dir: &Path, run: &Path) -> String {
    if count(model, settings) == 0 {
        return String::new();
    }
    let comma = |p: &Path| p.display().to_string().replace(',', ",,");
    format!(",cfs={},cfs-link={},cfs-store={}", comma(&dir.join(FILE)), comma(&run.join(LINK)), comma(&dir.join(STORE)))
}

/// Of what a person does to the running printer ("filament0=out cfs1a=out"), the words that
/// are for the boxes, and the rest.
pub fn control_words(words: &str) -> (String, String) {
    let (boxes, rest): (Vec<&str>, Vec<&str>) = words.split_whitespace().partition(|w| w.to_lowercase().starts_with("cfs"));
    (boxes.join(" ").to_lowercase(), rest.join(" "))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_tag_is_40_characters() {
        let t = tag("01001", "ff0000", 3);
        assert_eq!(t, "AB1240276A21010010FF00000330000003000000");
        assert_eq!(t.len(), 40);
        assert_eq!(&t[12..17], "01001"); // what the printer looks up in its material database
        assert_eq!(&t[17..24], "0FF0000");
    }

    #[test]
    fn boxes_by_settings() {
        let hi = json!({"cfs": {"version": "cfs0_050_G30-cfs0_000_152"}});
        let none = json!({});
        assert_eq!(count(&hi, &json!({})), 0);
        assert_eq!(count(&hi, &json!({"cfs": "on"})), 1);
        assert_eq!(count(&hi, &json!({"cfs": 3})), 3);
        assert_eq!(count(&hi, &json!({"cfs": "off"})), 0);
        assert_eq!(count(&none, &json!({"cfs": "on"})), 0);
        assert!(description(&hi, &json!({})).is_none());
        assert_eq!(machine_options(&hi, &json!({}), Path::new("/m"), Path::new("/m/run")), "");
        assert_eq!(machine_options(&hi, &json!({"cfs": 1}), Path::new("/m"), Path::new("/m/run")), ",cfs=/m/cfs.txt,cfs-link=/m/run/world.cfs,cfs-store=/m/cfs-state.txt");

        let d = description(&hi, &json!({"cfs": 2, "cfs_slots": "1b=petg/00ff00/40,1C=unknown 2D=none"})).unwrap();
        let lines: Vec<&str> = d.lines().filter(|l| !l.starts_with('#')).collect();
        assert_eq!(lines.len(), 10);
        assert_eq!(lines[0], "box 43465341000000000000000a cfs0_050_G30-cfs0_000_152 NOCRYVMCFS000000001");
        assert_eq!(lines[1], "slot 1 A AB1240276A21010010E539350330000001000000 100");
        assert_eq!(lines[2], "slot 1 B AB1240276A21060020" .to_string() + "00FF000330000002000000 40");
        assert_eq!(lines[3], "slot 1 C unknown");
        assert_eq!(lines[5].split(' ').nth(1), Some("43465342000000000000000b"));
        assert_eq!(lines[9], "slot 2 D none");

        assert!(check_setting(&hi, "cfs", &json!(5)).is_err());
        assert!(check_setting(&hi, "cfs", &json!("on")).is_ok());
        assert!(check_setting(&hi, "cfs_slots", &json!("1A=wood")).is_err());
        assert!(check_setting(&hi, "cfs_slots", &json!("5A=pla")).is_err());
        assert!(check_setting(&hi, "cfs_slots", &json!("1A=pla/zzzzzz")).is_err());
        assert!(check_setting(&hi, "cfs_slots", &json!("1A=00003/112233/7")).is_ok());
        assert_eq!(slot_words("tag:AB1240276A21010010E539350330000001000042/50", 1).unwrap(), "AB1240276A21010010E539350330000001000042 50");
        assert!(slot_words("tag:short", 1).is_err());
        assert!(check_setting(&none, "cfs", &json!("on")).is_err());
    }

    #[test]
    fn words_for_the_boxes() {
        assert_eq!(control_words("filament0=out CFS1A=out  fan0=blocked cfs2=off"), ("cfs1a=out cfs2=off".into(), "filament0=out fan0=blocked".into()));
        assert_eq!(control_words("bed_bow=0.2"), ("".into(), "bed_bow=0.2".into()));
    }
}
