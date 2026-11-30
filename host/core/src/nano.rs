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
//!
//! The printer's settings (`nocry-vm set ID ...`):
//! - feed_unit=on | off        fitted or not. From the next start.
//! - feed_unit_spools=ABC      the inlets that have filament (default: all four, ABCD; "none").
//!
//! While the printer runs, `nocry-vm control ID nano_a=out` and the like are the person at the
//! unit (`control_words`), and `status` has it under "feed_unit".

use serde_json::Value;
use std::path::Path;

/// The printer's model can have the unit.
pub fn supported(model: &Value) -> bool {
    model["feed_unit"]["version"].as_str().is_some_and(|v| v.len() == 25)
}

/// The printer's settings fit it with the unit.
pub fn fitted(model: &Value, settings: &Value) -> bool {
    if !supported(model) {
        return false;
    }
    match &settings["feed_unit"] {
        Value::Bool(b) => *b,
        Value::String(s) => matches!(s.as_str(), "on" | "true" | "yes" | "1"),
        Value::Number(n) => n.as_u64() == Some(1),
        _ => model["feed_unit"]["default"].as_bool().unwrap_or(false),
    }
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
    // the chip's number is made up; no serial number, as a unit that was never given one
    out += &format!("unit 4e414e4f0000000000000001 {version}\n");
    for i in 0..4 {
        out += &format!("inlet {} {}\n", (b'A' + i) as char, if mask >> i & 1 == 1 { "spool" } else { "none" });
    }
    Some(out)
}

/// What the board's emulator is started with besides, for a printer with the unit: the options
/// after its -M ("": none). The files are the filament boxes' (`cfs`): a printer has one or the other.
pub fn machine_options(model: &Value, settings: &Value, dir: &Path, run: &Path) -> String {
    if !fitted(model, settings) {
        return String::new();
    }
    let comma = |p: &Path| p.display().to_string().replace(',', ",,");
    format!(",cfs={},cfs-link={},cfs-store={}", comma(&dir.join(crate::cfs::FILE)), comma(&run.join(crate::cfs::LINK)), comma(&dir.join(crate::cfs::STORE)))
}

/// Of what a person does to the running printer ("filament0=out nano_a=out"), the words that
/// are for the unit, and the rest.
pub fn control_words(words: &str) -> (String, String) {
    let (unit, rest): (Vec<&str>, Vec<&str>) = words.split_whitespace().partition(|w| w.to_lowercase().starts_with("nano"));
    (unit.join(" ").to_lowercase(), rest.join(" "))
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
        assert_eq!(lines, ["unit 4e414e4f0000000000000001 cfs4_300_G31-cfs4_326_000", "inlet A spool", "inlet B none", "inlet C spool", "inlet D none"]);
        assert!(description(&on, &json!({})).unwrap().contains("inlet D spool"));
        assert!(description(&on, &json!({"feed_unit_spools": "none"})).unwrap().contains("inlet A none"));

        assert!(check_setting(&off, "feed_unit", &json!("on")).is_ok());
        assert!(check_setting(&off, "feed_unit", &json!(3)).is_err());
        assert!(check_setting(&off, "feed_unit_spools", &json!("ABE")).is_err());
        assert!(check_setting(&off, "feed_unit_spools", &json!("dcba")).is_ok());
        assert!(check_setting(&none, "feed_unit", &json!("on")).is_err());
    }

    #[test]
    fn a_k3_has_it_unless_switched_off() {
        let models: Value = serde_json::from_str(include_str!("models.json")).unwrap();
        let k3 = models.as_array().unwrap().iter().find(|m| m["id"] == "k3").unwrap();
        assert!(fitted(k3, &json!({})));
        assert!(!fitted(k3, &json!({"feed_unit": "off"})));
        assert!(description(k3, &json!({})).unwrap().contains(" cfs4_300_G31-cfs4_326_000\n"));
        // no other model has one, and none has both a unit and filament boxes
        for m in models.as_array().unwrap() {
            assert!(m["id"] == "k3" || !supported(m));
            assert!(!(supported(m) && crate::cfs::supported(m)));
        }
    }

    #[test]
    fn words_for_the_unit() {
        assert_eq!(control_words("filament0=out NANO_A=out fan0=blocked nano=off"), ("nano_a=out nano=off".into(), "filament0=out fan0=blocked".into()));
        assert_eq!(control_words("cfs1a=out"), ("".into(), "cfs1a=out".into()));
    }
}
