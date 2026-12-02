//! Hardware mods: what a person adds to a stock printer.
//!
//! A printer is its firmware's printer as long as nothing is installed here. A mod is two things
//! at once, as on a real machine: a part wired to a free pin, and the lines in printer.cfg that
//! tell Klipper about it. The simulator builds its printer from printer.cfg (`cfg::describe`),
//! so the part appears on the simulated board because the configuration names it.
//!
//! Each mod's lines go into printer.cfg between two marker comments, ahead of Klipper's
//! SAVE_CONFIG block, and can be taken out again; lines of the stock configuration that a mod
//! replaces are kept as comments with the mod's name and come back when it is removed.

use regex::Regex;
use serde_json::{json, Value};
use std::collections::HashSet;

const SAVE_MARK: &str = "#*# <---------------------- SAVE_CONFIG ---------------------->";

fn begin(id: &str) -> String {
    format!("# >>> scribbler mod: {id}")
}

fn end(id: &str) -> String {
    format!("# <<< scribbler mod: {id}")
}

/// The marks of a printer.cfg whose mods were fitted before the project's rename: "nocry-vm" in
/// place of "scribbler". Found and taken out as well, for a release or two (HANDOFF, "The rename").
const OLD_NAME: &str = "nocry-vm";

fn begins(line: &str, id: &str) -> bool {
    let l = line.trim();
    l == begin(id) || l == format!("# >>> {OLD_NAME} mod: {id}")
}

fn ends(line: &str, id: &str) -> bool {
    let l = line.trim();
    l == end(id) || l == format!("# <<< {OLD_NAME} mod: {id}")
}

/// printer.cfg without the mod: its block gone, the lines it commented out back
pub fn strip(text: &str, id: &str) -> String {
    let tags = [format!("#scribbler:{id}:"), format!("#{OLD_NAME}:{id}:")];
    let (mut out, mut skip) = (Vec::new(), false);
    for line in text.split('\n') {
        if begins(line, id) {
            skip = true;
        } else if ends(line, id) {
            skip = false;
        } else if !skip {
            out.push(tags.iter().find_map(|t| line.strip_prefix(t.as_str())).unwrap_or(line));
        }
    }
    out.join("\n")
}

fn add_block(text: &str, id: &str, body: &str) -> String {
    let block = format!("{}\n{}\n{}\n", begin(id), body.trim_matches('\n'), end(id));
    match text.find(SAVE_MARK) {
        None => format!("{}\n\n{block}", text.trim_end_matches('\n')),
        Some(at) => format!("{}\n\n{block}\n{}", text[..at].trim_end_matches('\n'), &text[at..]),
    }
}

/// Comments a whole section out, marked so that `strip` brings it back.
pub fn disable_section(text: &str, id: &str, section: &str) -> String {
    let tag = format!("#scribbler:{id}:");
    let head = Regex::new(r"^\[(.+?)\]").unwrap();
    let (mut out, mut inside) = (Vec::new(), false);
    for line in text.split('\n') {
        if let Some(m) = head.captures(line) {
            inside = m[1].split_whitespace().collect::<Vec<_>>().join(" ") == section;
        }
        if line.starts_with(SAVE_MARK) {
            inside = false;
        }
        out.push(if inside && !line.trim().is_empty() { format!("{tag}{line}") } else { line.to_string() });
    }
    out.join("\n")
}

/// The mods whose lines a printer.cfg carries.
pub fn installed(text: &str) -> Vec<String> {
    text.lines().filter_map(|l| l.strip_prefix("# >>> scribbler mod: ").or_else(|| l.strip_prefix("# >>> nocry-vm mod: "))).map(|s| s.split_whitespace().next().unwrap_or("").to_string()).collect()
}

/// Pins the configuration names, as (mcu, "PA1").
fn used_pins(text: &str) -> HashSet<(String, String)> {
    let pin = Regex::new(r"^[!^~]*(?:(\w+):)?[!^~]*(P[A-G]\d{1,2})$").unwrap();
    let sep = Regex::new(r"[,\s]+").unwrap();
    let mut pins = HashSet::new();
    for line in text.split('\n') {
        let line = line.split('#').next().unwrap_or("");
        let Some(at) = line.find([':', '=']) else { continue };
        let value = line[at + 1..].replace(": ", ":");
        for part in sep.split(&value) {
            if let Some(m) = pin.captures(part.trim()) {
                pins.insert((m.get(1).map(|c| c.as_str()).unwrap_or("mcu").to_string(), m[2].to_string()));
            }
        }
    }
    pins
}

/// Pins nothing uses: of each chip (`{"cfg_name", "reserved": [...]}`), as printer.cfg would name them.
pub fn free_pins(text: &str, chips: &[Value]) -> Vec<String> {
    let used = used_pins(text);
    let mut out = Vec::new();
    for chip in chips {
        let name = chip["cfg_name"].as_str().unwrap_or("mcu");
        let reserved: HashSet<&str> = chip["reserved"].as_array().into_iter().flatten().filter_map(Value::as_str).collect();
        // the 48-pin GD32E230 of the smaller boards has no port C to speak of
        let ports = if chip["chip"].as_str().unwrap_or("").starts_with("gd32e23") { "AB" } else { "ABC" };
        for port in ports.chars() {
            for n in 0..16 {
                let pin = format!("P{port}{n}");
                // PA13/PA14: the debug port
                if reserved.contains(pin.as_str()) || pin == "PA13" || pin == "PA14" || used.contains(&(name.to_string(), pin.clone())) {
                    continue;
                }
                out.push(if name == "mcu" { pin } else { format!("{name}:{pin}") });
            }
        }
    }
    out
}

pub struct Mod {
    pub id: &'static str,
    pub name: &'static str,
    pub group: &'static str,
    pub summary: &'static str,
    /// commands the chips' firmware must have
    pub needs: &'static [&'static str],
    /// empty: can be installed; else why not yet
    pub why_not: &'static str,
    /// what appears on the simulated printer
    pub simulated: &'static str,
    /// Klipper modules the part needs that the maker's firmware leaves out: (file, where from)
    pub klippy_files: &'static [(&'static str, &'static str)],
    /// what to ask for: [{"key", "label", "kind": "pin"|"int"|"choice", ...}]
    pub params: fn() -> Value,
    /// the lines for printer.cfg
    config: fn(&Value) -> String,
}

impl Mod {
    pub fn available(&self) -> bool {
        self.why_not.is_empty()
    }

    pub fn apply(&self, text: &str, values: &Value) -> String {
        add_block(&strip(text, self.id), self.id, &(self.config)(values))
    }
}

fn no_params() -> Value {
    json!([])
}

fn no_config(_: &Value) -> String {
    String::new()
}

fn neopixel(p: &Value) -> String {
    let (r, g, b) = match p["colour"].as_str().unwrap_or("warm white") {
        "white" => (1.0, 1.0, 1.0),
        "red" => (1.0, 0.0, 0.0),
        "green" => (0.0, 1.0, 0.0),
        "blue" => (0.0, 0.0, 1.0),
        "off" => (0.0, 0.0, 0.0),
        _ => (1.0, 0.72, 0.38),
    };
    format!(
        "[neopixel case_light]\npin: {}\nchain_count: {}\ncolor_order: GRB\ninitial_RED: {r:.2}\ninitial_GREEN: {g:.2}\ninitial_BLUE: {b:.2}\n",
        p["pin"].as_str().unwrap_or(""),
        int(&p["count"], 8)
    )
}

fn int(v: &Value, default: i64) -> i64 {
    v.as_i64().or_else(|| v.as_str().and_then(|s| s.trim().parse().ok())).unwrap_or(default)
}

fn runout(p: &Value) -> String {
    let pin = p["pin"].as_str().unwrap_or("");
    // low while the filament holds it
    let pin = match pin.rsplit_once(':') {
        Some((chip, name)) => format!("!{chip}:{name}"),
        None => format!("!{pin}"),
    };
    format!("[filament_switch_sensor spool_runout]\nswitch_pin: {pin}\npause_on_runout: True\n")
}

fn temp_sensor(p: &Value) -> String {
    format!("[temperature_sensor enclosure]\nsensor_type: EPCOS 100K B57560G104F\nsensor_pin: {}\nmin_temp: 0\nmax_temp: 100\n", p["pin"].as_str().unwrap_or(""))
}

pub static MODS: &[Mod] = &[
    Mod {
        id: "neopixel",
        name: "NeoPixel light strip",
        group: "Lights",
        summary: "A strip of WS2812 lights on a free pin, as people fit for case or nozzle lighting. Creality's Klipper has the neopixel module but not the \"led\" module it needs, so that is added to the printer as well (from Klipper 0.11), as one has to on a real one.",
        needs: &["neopixel_update"],
        why_not: "",
        simulated: "The strip is decoded from the pin's signal and shown with its colours.",
        klippy_files: &[("led.py", "https://raw.githubusercontent.com/Klipper3d/klipper/v0.11.0/klippy/extras/led.py")],
        params: || {
            json!([{"key": "pin", "label": "Data pin", "kind": "pin"},
                   {"key": "count", "label": "Lights", "kind": "int", "default": 8, "min": 1, "max": 60},
                   {"key": "colour", "label": "Colour at start", "kind": "choice", "default": "warm white",
                    "choices": ["warm white", "white", "red", "green", "blue", "off"]}])
        },
        config: neopixel,
    },
    Mod {
        id: "runout",
        name: "Second filament runout switch",
        group: "Sensors",
        summary: "A switch at the spool that pauses the print when the filament ends.",
        needs: &["buttons_add"],
        why_not: "",
        simulated: "A switch in the printer's window: take the filament out and put it back while printing.",
        klippy_files: &[],
        params: || json!([{"key": "pin", "label": "Switch pin", "kind": "pin"}]),
        config: runout,
    },
    Mod {
        id: "temp-sensor",
        name: "Extra thermistor",
        group: "Sensors",
        summary: "A 100 k thermistor on a free analogue pin, for an enclosure or a motor.",
        needs: &["config_analog_in"],
        why_not: "",
        simulated: "Reads the room's temperature, a little warmed by the bed.",
        klippy_files: &[],
        params: || json!([{"key": "pin", "label": "Analogue pin", "kind": "pin", "analogue": true}]),
        config: temp_sensor,
    },
    Mod {
        id: "crtouch",
        name: "CR-Touch / BLTouch probe",
        group: "Probes",
        summary: "A servo probe on the tool head in place of the built-in one.",
        needs: &[],
        why_not: "The simulator has the probe (the Ender-3 V3 KE and CR-10 SE use it), but fitting one to a printer that was not built for it also means rewriting Creality's homing and levelling macros, which call their own probe by name. Not automated yet.",
        simulated: "",
        klippy_files: &[],
        params: no_params,
        config: no_config,
    },
    Mod {
        id: "switch-probe",
        name: "Inductive or microswitch probe",
        group: "Probes",
        summary: "A probe that is a plain switch ([probe] in Klipper).",
        needs: &[],
        why_not: "The simulator has it; on these firmwares Creality's own probe module takes the name \"probe\", so theirs has to be removed and their macros rewritten first. Not automated yet.",
        simulated: "",
        klippy_files: &[],
        params: no_params,
        config: no_config,
    },
    Mod {
        id: "cartographer",
        name: "Cartographer / Beacon / eddy-current scanner",
        group: "Probes",
        summary: "A scanning probe with its own microcontroller on USB or CAN.",
        needs: &[],
        why_not: "Needs a USB or CAN device that speaks the probe's firmware protocol; the emulated board has neither bus yet, and the stock chip firmware has no LDC1612 support for the simple eddy sensors.",
        simulated: "",
        klippy_files: &[],
        params: no_params,
        config: no_config,
    },
    Mod {
        id: "camera",
        name: "USB camera",
        group: "Other",
        summary: "For time-lapse and remote viewing.",
        needs: &[],
        why_not: "The emulated board has no USB yet.",
        simulated: "",
        klippy_files: &[],
        params: no_params,
        config: no_config,
    },
];

pub fn by_id(id: &str) -> Option<&'static Mod> {
    MODS.iter().find(|m| m.id == id)
}

/// Pins a thermistor can go on: those with an analogue input (PA0-7, PB0-1, PC0-5).
pub fn analogue(pin: &str) -> bool {
    let name = pin.rsplit(':').next().unwrap_or(pin);
    let n: u32 = name.get(2..).and_then(|n| n.parse().ok()).unwrap_or(99);
    matches!((name.as_bytes().get(1), n), (Some(b'A'), 0..=7) | (Some(b'B'), 0..=1) | (Some(b'C'), 0..=5))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn marks_of_before_the_rename_are_found_and_taken_out() {
        let cfg = "[printer]\nkinematics: corexy\n\n#nocry-vm:led:[neopixel x]\n#nocry-vm:led:pin: PA1\n\n\
                   # >>> nocry-vm mod: led\n[neopixel led]\npin: PB2\n# <<< nocry-vm mod: led\n";
        assert_eq!(installed(cfg), vec!["led".to_string()]);
        assert_eq!(strip(cfg, "led"), "[printer]\nkinematics: corexy\n\n[neopixel x]\npin: PA1\n\n");
        // and the marks of now
        let now = add_block(&disable_section("[printer]\n\n[neopixel x]\npin: PA1\n", "led", "neopixel x"), "led", "[neopixel led]\npin: PB2");
        assert!(now.contains("# >>> scribbler mod: led") && now.contains("#scribbler:led:[neopixel x]"), "{now}");
        assert_eq!(installed(&now), vec!["led".to_string()]);
        assert!(strip(&now, "led").contains("[neopixel x]\npin: PA1") && !strip(&now, "led").contains("PB2"));
    }
}
