//! A printer's description for the board simulator, from the printer's own Klipper configuration
//! (the same work as tools/printer-desc.py, which stays for use by hand).
//!
//! From printer.cfg come the chips, which pin steps which motor and how far a step goes, the
//! stepper drivers and their serial lines, end switches or sensorless homing, heaters and
//! thermistors, the probe, fans with a speed signal, filament switches, lights, the accelerometer.
//! What kind of chip each microcontroller is comes from its firmware. A printer whose mainboard
//! chip drives its motors itself (the K3: a GD32H737, [mclib] sections, steps on "pins" of a port
//! J that has none) is described by those step pins, as if drivers hung on them; its four hot
//! ends, the PCF8574 that tells their nozzles' sizes and the nozzle changer's switches as they
//! stand at rest are there, the changer itself is not. Not in any file, so guessed
//! (and returned as "guesses"): how warm the heaters get how fast, how stiff the bed is, where
//! under the bed the gauges are, which fan a speed signal belongs to, where the frame stops a
//! sensorless axis.

use anyhow::{bail, Result};
use indexmap::IndexMap;
use regex::Regex;
use serde_json::{json, Map, Value};
use std::collections::{HashMap, HashSet};
use std::path::{Path, PathBuf};
use std::sync::OnceLock;

pub type Section = IndexMap<String, String>;
pub type Config = IndexMap<String, Section>;

fn re(cell: &'static OnceLock<Regex>, pattern: &str) -> &'static Regex {
    cell.get_or_init(|| Regex::new(pattern).unwrap())
}

/// `*` and `?` against a file name
pub fn wildcard(pattern: &str, name: &str) -> bool {
    fn m(p: &[char], n: &[char]) -> bool {
        match (p.first(), n.first()) {
            (None, None) => true,
            (Some('*'), _) => m(&p[1..], n) || (!n.is_empty() && m(p, &n[1..])),
            (Some('?'), Some(_)) => m(&p[1..], &n[1..]),
            (Some(a), Some(b)) if a == b => m(&p[1..], &n[1..]),
            _ => false,
        }
    }
    m(&pattern.chars().collect::<Vec<_>>(), &name.chars().collect::<Vec<_>>())
}

/// The files of a directory whose names match, sorted.
pub fn matching(dir: &Path, pattern: &str) -> Vec<PathBuf> {
    let mut out: Vec<PathBuf> = std::fs::read_dir(dir)
        .into_iter()
        .flatten()
        .flatten()
        .filter(|e| wildcard(pattern, &e.file_name().to_string_lossy()))
        .map(|e| e.path())
        .collect();
    out.sort();
    out
}

fn section_name(line: &str) -> Option<String> {
    static R: OnceLock<Regex> = OnceLock::new();
    re(&R, r"^\[(.+?)\]").captures(line).map(|c| c[1].split_whitespace().collect::<Vec<_>>().join(" "))
}

/// Klipper's format: [section], key: value or key = value, # and ; comments, indented
/// continuation, [include other.cfg] from the same directory.
pub fn read(path: &Path) -> Config {
    let mut seen = HashSet::new();
    read_into(path, &mut seen)
}

/// The same for a text, with `dir` where its includes are.
pub fn parse(text: &str, dir: &Path) -> Config {
    let mut seen = HashSet::new();
    parse_into(text, dir, &mut seen)
}

fn read_into(path: &Path, seen: &mut HashSet<PathBuf>) -> Config {
    if !seen.insert(path.to_path_buf()) {
        return Config::new();
    }
    match std::fs::read(path) {
        Ok(b) => parse_into(&String::from_utf8_lossy(&b), path.parent().unwrap_or(Path::new(".")), seen),
        Err(_) => Config::new(),
    }
}

fn parse_into(text: &str, dir: &Path, seen: &mut HashSet<PathBuf>) -> Config {
    static COMMENT: OnceLock<Regex> = OnceLock::new();
    static KV: OnceLock<Regex> = OnceLock::new();
    let mut sections = Config::new();
    let mut cur: Option<String> = None;
    let mut key: Option<String> = None;
    for raw in text.lines() {
        let line = re(&COMMENT, r"\s*[#;]").splitn(raw, 2).next().unwrap_or("").trim_end();
        if line.trim().is_empty() {
            continue;
        }
        let indented = raw.starts_with([' ', '\t']);
        if let (Some(name), false) = (section_name(line), indented) {
            if let Some(pattern) = name.strip_prefix("include ") {
                let pattern = pattern.trim();
                let (sub, file) = match pattern.rsplit_once('/') {
                    Some((d, f)) => (dir.join(d), f),
                    None => (dir.to_path_buf(), pattern),
                };
                for f in matching(&sub, file) {
                    for (k, v) in read_into(&f, seen) {
                        sections.entry(k).or_default().extend(v);
                    }
                }
                cur = None;
            } else {
                sections.entry(name.clone()).or_default();
                cur = Some(name);
            }
            key = None;
        } else if let Some(c) = &cur {
            let sec = sections.get_mut(c).unwrap();
            if indented && key.is_some() {
                let v = sec.get_mut(key.as_ref().unwrap()).unwrap();
                v.push('\n');
                v.push_str(line.trim());
            } else if let Some(m) = re(&KV, r"^([^:=]+?)\s*[:=]\s*(.*)").captures(line) {
                let k = m[1].trim().to_string();
                sec.insert(k.clone(), m[2].trim().to_string());
                key = Some(k);
            }
        }
    }
    sections
}

fn chips_len_before(all: &[String], absent: &[String]) -> usize {
    all.len() - absent.len()
}

struct Printer<'a> {
    cfg: &'a Config,
    /// the microcontrollers in the order of the file; "rpi" is a program on the SoC itself
    mcus: Vec<String>,
    /// those that are GD32H737s: ports to K, three converters
    h737: HashSet<String>,
    /// [board_pins]: (chip, name) -> the pin it stands for
    aliases: HashMap<(String, String), String>,
}

/// The analogue inputs of a GD32H737 as Creality's firmware numbers them (its table of pins,
/// 0xbbcc in the K3's mcu0 firmware as it runs): pin -> (converter, input).
const H737_ADC: [(&str, i64, i64); 24] = [
    ("PC2", 2, 0), ("PC3", 2, 1), ("PF9", 2, 2), ("PF7", 2, 3), ("PF5", 2, 4), ("PF3", 2, 5), ("PF10", 2, 6), ("PF8", 2, 7),
    ("PF6", 2, 8), ("PF4", 2, 9), ("PC0", 2, 10), ("PC1", 2, 11),
    ("PA6", 0, 3), ("PC4", 0, 4), ("PB1", 0, 5), ("PA7", 0, 7), ("PC5", 0, 8), ("PB0", 0, 9), ("PA2", 0, 14), ("PA3", 0, 15),
    ("PA0", 0, 16), ("PA1", 0, 17), ("PA4", 0, 18), ("PA5", 0, 19),
];

impl<'a> Printer<'a> {
    fn new(cfg: &'a Config, mcus: Vec<String>, h737: HashSet<String>) -> Printer<'a> {
        // [board_pins NAME]: "aliases: X_STEP=PJ0, X_DIR=PJ1, ..." for the chips of "mcu:" (the first, unless given)
        let mut aliases = HashMap::new();
        for (name, sec) in cfg.iter() {
            if name != "board_pins" && !name.starts_with("board_pins ") {
                continue;
            }
            let chips: Vec<String> = sec.get("mcu").map(|m| m.split(',').map(|c| c.trim().to_string()).collect()).unwrap_or_else(|| vec!["mcu".to_string()]);
            for item in sec.get("aliases").map(String::as_str).unwrap_or("").split([',', '\n']) {
                if let Some((alias, pin)) = item.split_once('=') {
                    for chip in &chips {
                        aliases.insert((chip.clone(), alias.trim().to_string()), pin.trim().to_string());
                    }
                }
            }
        }
        Printer { cfg, mcus, h737, aliases }
    }

    /// "!nozzle_mcu: PB7" -> "1:PB7"; None for no pin or one that is not a chip's
    fn pin(&self, text: Option<&String>) -> Option<String> {
        static PIN: OnceLock<Regex> = OnceLock::new();
        static WIDE: OnceLock<Regex> = OnceLock::new();
        let t = text?.trim().trim_start_matches(['!', '^', '~']).trim();
        let (mcu, t) = match t.split_once(':') {
            Some((a, b)) => (a.trim(), b.trim()),
            None => ("mcu", t),
        };
        let i = self.mcus.iter().position(|m| m == mcu)?;
        let t = self.aliases.get(&(mcu.to_string(), t.to_string())).map(String::as_str).unwrap_or(t);
        let ok = if self.h737.contains(mcu) { re(&WIDE, r"^P[A-HJK]\d+$").is_match(t) } else { re(&PIN, r"^P[A-G]\d+$").is_match(t) };
        ok.then(|| format!("{i}:{t}"))
    }

    fn inverted(&self, text: Option<&String>) -> bool {
        let Some(text) = text else { return false };
        let first = text.split(':').next().unwrap_or("");
        let last: String = text.rsplit(':').next().unwrap_or("").chars().take(2).collect();
        first.contains('!') || last.contains('!')
    }

    /// a thermistor's pin -> (chip, channel): PA0-7 are 0-7, PB0-1 8-9, PC0-5 10-15; on a
    /// GD32H737, which has three converters, 32 times the converter's number plus its input
    fn adc(&self, text: Option<&String>) -> Option<(i64, i64)> {
        let p = self.pin(text)?;
        let (mcu, name) = p.split_once(':')?;
        if self.mcus.get(mcu.parse::<usize>().ok()?).is_some_and(|m| self.h737.contains(m)) {
            let (_, unit, input) = H737_ADC.iter().find(|(pin, _, _)| *pin == name)?;
            return Some((mcu.parse().ok()?, unit * 32 + input));
        }
        let base = match name.as_bytes()[1] {
            b'A' => 0,
            b'B' => 8,
            b'C' => 10,
            _ => return None,
        };
        Some((mcu.parse().ok()?, base + name[2..].parse::<i64>().ok()?))
    }

    fn sec(&self, name: &str) -> Option<&Section> {
        self.cfg.get(name)
    }
}

fn num(s: Option<&Section>, key: &str, default: f64) -> f64 {
    s.and_then(|s| s.get(key)).and_then(|v| v.trim().parse().ok()).unwrap_or(default)
}

fn round3(v: f64) -> f64 {
    (v * 1000.0).round() / 1000.0
}

fn pin_json(p: Option<String>) -> Value {
    p.map(Value::String).unwrap_or(Value::Null)
}

/// Among several boards' builds (noz0_*_G30, noz0_*_S06) the GigaDevice ones are named G..;
/// the newest of those, else the newest of all.
pub fn newest_firmware(dir: &Path, prefix: &str) -> Option<PathBuf> {
    static GD: OnceLock<Regex> = OnceLock::new();
    let files = matching(dir, &format!("{prefix}*.bin"));
    let gd: Vec<&PathBuf> = files.iter().filter(|f| re(&GD, r"_G\d+-").is_match(&f.file_name().unwrap().to_string_lossy())).collect();
    gd.last().map(|p| (*p).clone()).or_else(|| files.last().cloned())
}

/// (the short name the simulator and the launcher use, how its firmware files begin) of a chip
/// as the configuration names it
fn chip_names(name: &str) -> (&str, &str) {
    match name {
        "mcu" => ("mcu", "mcu0_"),
        "nozzle_mcu" => ("nozzle", "noz0_"),
        "leveling_mcu" | "bed_mcu" => ("bed", "bed0_"),
        n => (n, n),
    }
}

/// What a stand-in firmware is called while it runs. Creality's boot loader says its board and
/// firmware by the file's name ("noz0_110_G30-noz0_019_000"), and the printer looks for an
/// update by it: so the donor's name with the chip's own beginning and a version of zeroes
/// ("bed0_110_G30-bed0_000_000-standin.bin"), which no update matches.
pub fn stand_in_name(donor_file: &str, donor_prefix: &str, prefix: &str) -> String {
    let stem = donor_file.strip_suffix(".bin").unwrap_or(donor_file);
    let own = |part: &str| part.strip_prefix(donor_prefix).map(|rest| format!("{prefix}{rest}"));
    match stem.split_once('-').and_then(|(board, version)| Some((own(board)?, own(version)?))) {
        Some((board, version)) => {
            let zeroes: String = version.chars().enumerate().map(|(i, c)| if i >= prefix.len() && c.is_ascii_digit() { '0' } else { c }).collect();
            format!("{board}-{zeroes}-standin.bin")
        }
        None => format!("{prefix}standin.bin"),
    }
}

/// What a model knows that its configuration does not say.
#[derive(Default, Clone, Debug)]
pub struct Hints {
    /// A chip the firmware package has no firmware for (as the configuration names it:
    /// "bed_mcu") -> the chip whose firmware runs in its place ("nozzle_mcu"). Klipper wants
    /// every chip of the configuration to answer; such a chip answers with another's firmware
    /// until its own can be read out of a real printer.
    pub stand_in: IndexMap<String, String>,
    /// Which fan a speed signal of [fan_feedback] belongs to, where the order does not tell
    /// (the K2: fan0_pin the chamber's, fan1_pin the hot end's, fan2_pin the model fan's - by
    /// the comments in its configuration): "fan1_pin" -> "hotend", "model", "none" (a fan that
    /// is not simulated: it stands still) or the pin that switches it ("!PB14").
    pub fans: IndexMap<String, String>,
}

impl Hints {
    /// From a model of models.json ("stand_in": {"bed_mcu": "nozzle_mcu"}).
    pub fn of_model(model: &Value) -> Hints {
        let stand_in = model["stand_in"].as_object().into_iter().flatten().filter_map(|(k, v)| Some((k.clone(), v.as_str()?.to_string()))).collect();
        let fans = model["fan_signals"].as_object().into_iter().flatten().filter_map(|(k, v)| Some((k.clone(), v.as_str()?.to_string()))).collect();
        Hints { stand_in, fans }
    }
}

/// printer.cfg at `path` (its includes beside it) and the directory with the chips' firmware
/// -> (the description, what was guessed)
pub fn describe(path: &Path, fw: Option<&Path>) -> Result<(Value, Vec<String>)> {
    describe_with(path, fw, &Hints::default())
}

pub fn describe_with(path: &Path, fw: Option<&Path>, hints: &Hints) -> Result<(Value, Vec<String>)> {
    let cfg = read(path);
    let mcus: Vec<String> = cfg
        .keys()
        .filter(|s| (*s == "mcu" || s.starts_with("mcu ")) && *s != "mcu rpi")
        .map(|s| match s[3..].trim() {
            "" => "mcu".to_string(),
            n => n.to_string(),
        })
        .collect();
    let p = Printer::new(&cfg, mcus, HashSet::new());
    let mut guesses: Vec<String> = Vec::new();
    let kin = cfg.get("printer").and_then(|s| s.get("kinematics")).map(String::as_str).unwrap_or("cartesian").to_string();
    if kin != "cartesian" && kin != "corexy" {
        bail!("kinematics \"{kin}\": the simulator moves cartesian and corexy machines only");
    }
    let from = path.parent().and_then(|d| d.file_name()).map(|d| d.to_string_lossy().to_string()).unwrap_or_default();
    let mut d = Map::new();
    d.insert("name".into(), json!(format!("Creality printer, from {from}/{}", path.file_name().unwrap_or_default().to_string_lossy())));
    d.insert("kinematics".into(), json!(kin));
    d.insert("corexy".into(), json!(kin == "corexy"));

    let mut chips = Vec::new();
    let mut absent: Vec<String> = Vec::new();
    let mut h737: HashSet<String> = HashSet::new();
    for name in &p.mcus {
        let (short, prefix) = chip_names(name);
        let section = if name == "mcu" { "mcu".to_string() } else { format!("mcu {name}") };
        let mut m = Map::new();
        m.insert("name".into(), json!(short));
        m.insert("family".into(), json!("gd32f303"));
        m.insert("serial".into(), json!(cfg.get(&section).and_then(|s| s.get("serial"))));
        if let Some(fw) = fw {
            let mut found = newest_firmware(fw, prefix);
            if found.is_none() && prefix.ends_with("0_") {
                // a later board's files count on: the K3's tool head is "noz1_..."
                found = newest_firmware(fw, &format!("{}?_", &prefix[..prefix.len() - 2]));
            }
            if found.is_none() {
                // nothing for this chip in the package: another chip's firmware in its place, where the model says which
                let donor = hints.stand_in.get(name).filter(|d| p.mcus.contains(d));
                if let Some((donor, f)) = donor.and_then(|d| Some((d, newest_firmware(fw, chip_names(d).1)?))) {
                    let file = f.file_name().unwrap().to_string_lossy().to_string();
                    m.insert("stand_in".into(), json!({"of": chip_names(donor).0, "as": stand_in_name(&file, chip_names(donor).1, prefix)}));
                    m.insert("cfg_name".into(), json!(name));
                    guesses.push(format!("chip \"{name}\" has no firmware in the package: the firmware of \"{donor}\" runs in its place"));
                    found = Some(f);
                }
            }
            let Some(f) = found else {
                // a chip the firmware has nothing for is one the printer can do without:
                // not there, as when it is unplugged
                absent.push(name.clone());
                continue;
            };
            let file = f.file_name().unwrap().to_string_lossy().to_string();
            let chip = crate::firmware::dictionary(&f)
                .and_then(|d| d["config"]["MCU"].as_str().map(str::to_string))
                .unwrap_or_default();
            if !chip.starts_with("gd32e23") && !chip.starts_with("gd32f30") && !chip.starts_with("gd32h737") {
                bail!("{file} is for a \"{chip}\": the simulator has GD32F303, GD32E230 and GD32H737 chips only");
            }
            if chip.starts_with("gd32h737") {
                h737.insert(name.clone());
            }
            m.insert("family".into(), json!(if chip.starts_with("gd32e23") { "gd32e230" } else if chip.starts_with("gd32h737") { "gd32h737" } else { "gd32f303" }));
            m.insert("firmware".into(), json!(file));
        }
        chips.push(Value::Object(m));
    }
    d.insert("mcus".into(), Value::Array(chips));
    if chips_len_before(&p.mcus, &absent) == 0 {
        bail!("no firmware for any of the printer's chips in {}", fw.map(|f| f.display().to_string()).unwrap_or_default());
    }
    for name in &absent {
        guesses.push(format!("chip \"{name}\" has no firmware in the package: left out, what is on its pins with it"));
    }
    d.insert("absent".into(), json!(absent));
    // pins are numbered by the chips that are there
    let p = Printer::new(&cfg, p.mcus.iter().filter(|m| !absent.contains(m)).cloned().collect(), h737);

    // the axes: X, Y, Z, extruder
    let mut axes = Vec::new();
    let mut drivers: Vec<Value> = Vec::new();
    let mut travel = vec![json!([0, 0]), json!([0, 0])];
    let mut sensorless = false;
    let mut in_chip_motors = 0;
    for (i, name) in ["stepper_x", "stepper_y", "stepper_z", "extruder"].iter().enumerate() {
        let s = p.sec(name);
        let get = |k: &str| s.and_then(|s| s.get(k));
        let mut gear = 1.0;
        for g in get("gear_ratio").map(String::as_str).unwrap_or("").split(',') {
            if let Some((a, b)) = g.split_once(':') {
                if let (Ok(a), Ok(b)) = (a.trim().parse::<f64>(), b.trim().parse::<f64>()) {
                    gear *= a / b;
                }
            }
        }
        let steps = num(s, "full_steps_per_rotation", 200.0) * num(s, "microsteps", 16.0) * gear / num(s, "rotation_distance", 40.0);
        let end = get("endstop_pin").cloned().unwrap_or_default();
        let is_virtual = end.contains("virtual_endstop");
        let (mut stop, mut stop_at) = (Value::Null, json!(0));
        // A motor the chip drives itself (the K3's GD32H737 with GigaDevice's "mclib"): its
        // step, direction and enable "pins" are bits of port J, which has no pins - the
        // firmware takes a rising step bit as a step of the motor's commanded angle - and
        // its "end switch" is the motor's stall flag, read where a pin would be.
        let in_chip = p.pin(get("step_pin")).is_some_and(|pin| pin.contains(":PJ")) && p.cfg.keys().any(|k| k.starts_with("mclib "));
        // (the K3's [extruder] has an "endstop_pin" too: the switch of the nozzle changer's
        // clamp, which the extruder's motor works - not an end of the filament's travel)
        if !is_virtual && !in_chip && i < 3 {
            if let Some(pin) = p.pin(Some(&end)) {
                stop = json!(pin);
                stop_at = json!(num(s, "position_endstop", 0.0));
            }
        }
        if i < 2 && ((is_virtual && end.starts_with("tmc")) || (in_chip && !is_virtual)) {
            // the carriage runs against the frame: a little beyond the position it homes to, and beyond the other end
            sensorless = true;
            let (lo, hi, home) = (num(s, "position_min", 0.0), num(s, "position_max", 220.0), num(s, "position_endstop", 0.0));
            let t = if (home - lo).abs() < (home - hi).abs() { [round3(home - 0.2), round3(hi + 0.5)] } else { [round3(lo - 0.5), round3(home + 0.2)] };
            travel[i] = json!(t);
            guesses.push(format!("where the frame stops {name}: [{}, {}]", t[0], t[1]));
        }
        let mut driver = -1i64;
        for (kind, version) in [("tmc2209", 0x21), ("tmc2208", 0x20), ("tmc2225", 0x20), ("tmc2226", 0x21)] {
            let Some(t) = p.sec(&format!("{kind} {name}")) else { continue };
            let Some(rx) = p.pin(t.get("uart_pin")) else { continue };
            driver = drivers.len() as i64;
            drivers.push(json!({"tx": p.pin(t.get("tx_pin")).unwrap_or_else(|| rx.clone()), "rx": rx,
                                "diag": pin_json(p.pin(t.get("diag_pin"))), "version": version}));
        }
        axes.push(json!({"step": pin_json(p.pin(get("step_pin"))), "dir": pin_json(p.pin(get("dir_pin"))), "stop": stop,
                         "dir_low_is_up": p.inverted(get("dir_pin")), "steps_per_mm": steps, "driver": driver, "stop_at": stop_at,
                         // Klipper's "!" before the pin: the switch pulls its line low; without, high (the Hi's Y)
                         "stop_high": !stop.is_null() && !p.inverted(get("endstop_pin"))}));
        if in_chip {
            let a = axes.last_mut().unwrap();
            a["in_chip"] = json!(true);
            a["enable"] = pin_json(p.pin(get("enable_pin")));
            a["enable_low"] = json!(p.inverted(get("enable_pin")));
            a["stall"] = if is_virtual { Value::Null } else { pin_json(p.pin(Some(&end))) };
            in_chip_motors += 1;
        }
    }
    if in_chip_motors > 0 {
        guesses.push(format!("{in_chip_motors} motors are driven by the mainboard's chip itself: followed by the steps the firmware counts; \
                              their coils and currents are not simulated, so no motor stalls and nothing homes against the frame"));
    }
    // A second (third, ...) motor on an axis - the Hi's bed hangs on two - moves nothing of its
    // own in the simulation, but its driver chip is there and is asked: Creality's self-check
    // reads each Z motor's driver and shuts Klipper down when one does not answer.
    for name in ["stepper_z1", "stepper_z2", "stepper_z3", "stepper_x1", "stepper_y1"] {
        for (kind, version) in [("tmc2209", 0x21), ("tmc2208", 0x20), ("tmc2225", 0x20), ("tmc2226", 0x21)] {
            let Some(t) = p.sec(&format!("{kind} {name}")) else { continue };
            let Some(rx) = p.pin(t.get("uart_pin")) else { continue };
            drivers.push(json!({"tx": p.pin(t.get("tx_pin")).unwrap_or_else(|| rx.clone()), "rx": rx,
                                "diag": pin_json(p.pin(t.get("diag_pin"))), "version": version}));
        }
    }
    d.insert("axes".into(), Value::Array(axes));
    d.insert("drivers".into(), Value::Array(drivers));
    d.insert("travel".into(), Value::Array(travel));
    d.insert("sensorless".into(), json!(sensorless));

    let pair = |text: Option<&String>| -> Option<[f64; 2]> {
        let v: Vec<f64> = text?.split(',').filter_map(|v| v.trim().parse().ok()).collect();
        (v.len() >= 2).then(|| [v[0], v[1]])
    };
    let mesh = p.sec("bed_mesh");
    let bed = match (pair(mesh.and_then(|m| m.get("mesh_min"))), pair(mesh.and_then(|m| m.get("mesh_max")))) {
        (Some(lo), Some(hi)) => [lo[0] + hi[0], lo[1] + hi[1]],
        _ => [num(p.sec("stepper_x"), "position_max", 220.0), num(p.sec("stepper_y"), "position_max", 220.0)],
    };
    d.insert("bed_size".into(), json!(bed));
    d.insert("height".into(), json!(num(p.sec("stepper_z"), "position_max", 250.0)));
    d.insert("start".into(), json!([bed[0] / 2.0, bed[1] / 2.0, 20]));

    // heaters; what they are made of is a guess (the KE's: 60 W in the hotend, 300 W under the bed)
    for (key, section) in [("hotend", "extruder"), ("bed", "heater_bed")] {
        let s = p.sec(section);
        if let (Some(pin), Some(adc)) = (p.pin(s.and_then(|s| s.get("heater_pin"))), p.adc(s.and_then(|s| s.get("sensor_pin")))) {
            d.insert(key.into(), json!({"pin": pin, "adc_mcu": adc.0, "adc_channel": adc.1}));
        }
    }
    // further hot ends ([extruder1] ...: the K3 has four, each with its heater and thermistor on the mainboard's chip)
    let mut more = Vec::new();
    for n in 1..=3 {
        let s = p.sec(&format!("extruder{n}"));
        if let (Some(pin), Some(adc)) = (p.pin(s.and_then(|s| s.get("heater_pin"))), p.adc(s.and_then(|s| s.get("sensor_pin")))) {
            more.push(json!({"pin": pin, "adc_mcu": adc.0, "adc_channel": adc.1}));
        }
    }
    if !more.is_empty() {
        d.insert("hotends".into(), Value::Array(more));
    }
    guesses.push("heaters: 60 W hotend, 300 W bed".into());
    let mut thermistors = Vec::new();
    for (name, s) in cfg.iter() {
        if !name.starts_with("temperature_sensor") {
            continue;
        }
        let Some(adc) = p.adc(s.get("sensor_pin")) else { continue };
        if name.contains("chamber") && !d.contains_key("chamber") {
            d.insert("chamber".into(), json!({"mcu": adc.0, "channel": adc.1}));
        } else {
            // any other thermistor: it feels the room
            thermistors.push(json!({"mcu": adc.0, "channel": adc.1, "name": name.split_whitespace().last().unwrap_or(name)}));
        }
    }
    d.insert("thermistors".into(), Value::Array(thermistors));

    // probes
    if let Some(t) = p.sec("bltouch") {
        if let (Some(c), Some(s)) = (p.pin(t.get("control_pin")), p.pin(t.get("sensor_pin"))) {
            d.insert("touch".into(), json!({"control": c, "signal": s}));
        }
    }
    let mut gauges = Vec::new();
    for name in ["prtouch_v2", "prtouch"] {
        let Some(t) = p.sec(name) else { continue };
        let n = t.get("pres_cnt").and_then(|v| v.trim().parse::<usize>().ok()).unwrap_or(1);
        let mut analogue = false;
        let inset = 15.0;
        let corners = [(inset, inset), (bed[0] - inset, inset), (inset, bed[1] - inset), (bed[0] - inset, bed[1] - inset)];
        for i in 0..n {
            let (ck, da) = (p.pin(t.get(&format!("pres{i}_clk_pins"))), p.pin(t.get(&format!("pres{i}_sdo_pins"))));
            let adc = p.adc(t.get(&format!("pres{i}_adc_pins")));
            let (x, y) = if n == 4 { corners[i] } else { (0.0, 0.0) };
            if let (Some(ck), Some(da)) = (ck, da) {
                gauges.push(json!({"clock": ck, "data": da, "x": x, "y": y}));
            } else if let Some(adc) = adc {
                // the gauge's amplifier on an analogue input instead of an HX711
                gauges.push(json!({"adc_mcu": adc.0, "adc_channel": adc.1, "x": x, "y": y}));
                analogue = true;
            }
        }
        let mut per_mm = 150000;
        if gauges.len() > 1 {
            guesses.push(format!("{} gauges under the bed, at its corners in the order given; how stiff the bed is", gauges.len()));
        }
        if analogue {
            // 12 bits instead of 24: full scale after a fifth of a millimetre
            per_mm = 20000;
            guesses.push("the sensor on an analogue input: 0 at rest, rising 20000 of 4095 per mm pressed".into());
        }
        d.insert("gauge_per_mm".into(), json!(per_mm));
        if let (Some(a), Some(b)) = (p.pin(t.get("step_swap_pin")), p.pin(t.get("pres_swap_pin"))) {
            if a != b {
                d.insert("wire".into(), json!({"0": a, "1": b}));
            }
        }
        break;
    }
    // The Hi's newer probe ([prtouch_v3]): its pressure sensor is not simulated yet, but the
    // trace between the two chips that it tests before every use is the same.
    if gauges.is_empty() {
        if let Some(t) = p.sec("prtouch_v3") {
            // one CS1237 in the tool head, clock and data in this order (pres_cs0_pin); the
            // chip's firmware wants the reading to rise by 4000, 4500 and 5000 on three samples
            // in a row, 1280 of them a second, at 5 mm/s: a stiff nozzle
            let pins: Vec<String> = t.get("pres_cs0_pin").map(|v| v.split(',').filter_map(|x| p.pin(Some(&x.trim().to_string()))).collect()).unwrap_or_default();
            if pins.len() == 2 {
                gauges.push(json!({"clock": pins[0], "data": pins[1], "cs1237": true, "x": 0.0, "y": 0.0}));
                d.insert("gauge_per_mm".into(), json!(450000));
                guesses.push("how stiff the nozzle's pressure sensor is: 450000 per mm".into());
            }
        }
    }
    if d.get("wire").is_none() {
        if let Some(t) = p.sec("prtouch_v3") {
            if let (Some(a), Some(b)) = (p.pin(t.get("step_swap_pin")), p.pin(t.get("pres_swap_pin"))) {
                if a != b {
                    d.insert("wire".into(), json!({"0": a, "1": b}));
                }
            }
        }
    }
    // [motor_control] (the Hi): the X motor's "stalled" line, by which the printer finds the
    // filament cutter's lever. Where the lever stands: Creality's own figure where the
    // configuration has one ([box] cut_pos_x, less its correction), else 1.15 mm before the end.
    if let Some(pin) = p.sec("motor_control").and_then(|t| p.pin(t.get("motor_x_stall"))) {
        let b = p.sec("box");
        match (b.and_then(|b| b.get("check_cut_pos_x_min")), b.and_then(|b| b.get("check_cut_pos_x_max"))) {
            // The K2: the lever is at the low end of X, and the configuration says between
            // which two places a calibration must find it (its result: where the line rose,
            // plus [motor_control] cut_pos_offset): taken to be found in the middle. Where
            // that is on the frame: the K2's [homing_override] ends with one of the two
            // CoreXY motors alone moved by 3 mm (FORCE_MOVE STEPPER=stepper_y DISTANCE=-3),
            // which shifts the head by half of that against what Klipper believes - seen in
            // a run: the line rose 1.45 mm before the lever's place in Klipper's numbers.
            (Some(_), Some(_)) => {
                static SHIFT: OnceLock<Regex> = OnceLock::new();
                let found = (num(b, "check_cut_pos_x_min", 0.0) + num(b, "check_cut_pos_x_max", 0.0)) / 2.0
                    - num(p.sec("motor_control"), "cut_pos_offset", 0.0);
                let gcode = p.sec("homing_override").and_then(|h| h.get("gcode")).cloned().unwrap_or_default();
                let shift = re(&SHIFT, r"FORCE_MOVE STEPPER=stepper_y DISTANCE=(-?[0-9.]+)").captures(&gcode)
                    .and_then(|c| c[1].parse::<f64>().ok()).filter(|_| kin == "corexy").map(|d| d / 2.0).unwrap_or(0.0);
                let at = round3(found + shift);
                // the same line homes X at the other end, against the frame
                let end = num(p.sec("stepper_x"), "position_max", 0.0);
                d.insert("cutter".into(), json!({"stalled": pin, "at": at, "below": true, "end": end}));
                guesses.push(format!("where the filament cutter's lever stands: X {} mm", at));
            }
            _ => {
                let xmax = num(p.sec("stepper_x"), "position_max", 0.0);
                let at = xmax - 1.15;
                d.insert("cutter".into(), json!({"stalled": pin, "at": at}));
                guesses.push(format!("where the filament cutter's lever stands: X {} mm", at));
            }
        }
    }
    // [box] clean_pos_*: the silicone strip the nozzle is wiped on, behind the bed. A printer
    // whose nozzle has a pressure sensor checks the sensor by it (PRES_CHECK around
    // BOX_NOZZLE_CLEAN: the readings must swing by pres_chk_hold, 15000 by default, while the
    // nozzle circles 4 mm about the strip's ends). How hard the strip pushes is not in the
    // configuration: twice that threshold on its middle line, nothing 4 mm from it.
    if let Some(b) = p.sec("box").filter(|b| b.contains_key("clean_pos_middle_y") && p.sec("prtouch_v3").is_some()) {
        let (left, right) = (num(Some(b), "clean_pos_left_x", 0.0), num(Some(b), "clean_pos_right_x", 0.0));
        let hold = num(p.sec("prtouch_v3"), "pres_chk_hold", 15000.0);
        d.insert("wiper".into(), json!({"x0": left - 4.0, "x1": right + 4.0, "y": num(Some(b), "clean_pos_middle_y", 0.0), "reach": 4.0, "counts": 2.0 * hold}));
        guesses.push(format!("how hard the nozzle wiper pushes: {} counts of the nozzle sensor", 2.0 * hold));
    }
    // [z_align]: a light barrier at the far end of Z for each Z motor (the Hi: two, the second
    // as endstop_pin_z1; the K2: one). Where on the way down they switch is not in the
    // configuration: taken as 10 mm before the end of travel, where Klipper then says "real_zmax".
    if let Some(t) = p.sec("z_align") {
        // "endstop_pin_z: PA15, PA8..." is also allowed there: the first of them
        let first = t.get("endstop_pin_z").map(|v| v.split(',').next().unwrap_or("").trim().to_string());
        if let Some(a) = p.pin(first.as_ref()) {
            let zmax = num(p.sec("stepper_z"), "position_max", 250.0);
            let mut z = json!({"0": a, "at": zmax - 10.0, "high": num(Some(t), "zes_untrig", 0.0) == 0.0});
            if let Some(b) = p.pin(t.get("endstop_pin_z1")) {
                z["1"] = json!(b);
            }
            d.insert("z_limits".into(), z);
            guesses.push(format!("where the Z limit switches trip: {} mm", zmax - 10.0));
        }
    }
    d.insert("gauges".into(), Value::Array(gauges));

    // a probe that is a switch (an inductive sensor, a microswitch on a dock): [probe] pin
    if let Some(t) = p.sec("probe") {
        if let Some(pin) = p.pin(t.get("pin")) {
            d.insert("probe".into(), json!({"pin": pin, "invert": p.inverted(t.get("pin")), "z": 2.0}));
            guesses.push("the switch probe closes with the nozzle 2 mm over the bed".into());
        }
    }

    // strips of lights
    let mut leds = Vec::new();
    for (name, sec) in cfg.iter() {
        let mut words = name.split_whitespace();
        if words.next() != Some("neopixel") {
            continue;
        }
        let Some(pin) = p.pin(sec.get("pin")) else { continue };
        leds.push(json!({"name": words.next().unwrap_or("neopixel"), "pin": pin,
                         "count": sec.get("chain_count").and_then(|v| v.trim().parse::<i64>().ok()).unwrap_or(1),
                         "order": sec.get("color_order").map(|o| o.split(',').next().unwrap_or("GRB").trim().to_string()).unwrap_or_else(|| "GRB".into())}));
    }
    d.insert("leds".into(), Value::Array(leds));

    // switches that say "filament is there" by pulling their pin low
    let mut low = Map::new();
    for (name, s) in cfg.iter() {
        if name.starts_with("filament_switch_sensor") && p.inverted(s.get("switch_pin")) && low.len() < 4 {
            if let Some(pin) = p.pin(s.get("switch_pin")) {
                low.insert(low.len().to_string(), json!(pin));
            }
        }
    }
    d.insert("held_low".into(), Value::Object(low));

    // fans whose speed the firmware checks: the speed signals are given, which fan each belongs to is not
    static COLON: OnceLock<Regex> = OnceLock::new();
    static FANPIN: OnceLock<Regex> = OnceLock::new();
    let pins_of = |text: Option<&String>| -> Vec<String> {
        let mut text = text.map(|t| t.trim().to_string()).unwrap_or_default();
        if let Some(name) = text.strip_prefix("multi_pin:") {
            text = cfg.get(&format!("multi_pin {}", name.trim())).and_then(|s| s.get("pins")).cloned().unwrap_or_default();
        }
        text.split(',').filter_map(|part| p.pin(Some(&re(&COLON, r":\s+").replace_all(part.trim(), ":").to_string()))).collect()
    };
    let drives: Vec<String> = cfg.iter().filter(|(n, _)| n.starts_with("heater_fan")).flat_map(|(_, s)| pins_of(s.get("pin"))).collect();
    let mut tachs: Vec<(String, String)> = Vec::new();
    for s in cfg.values() {
        for (k, v) in s {
            if re(&FANPIN, r"^fan\d_pin$").is_match(k) {
                if let Some(pin) = p.pin(Some(v)) {
                    tachs.push((k.clone(), pin));
                }
            }
        }
    }
    tachs.sort();
    let mut fans = Vec::new();
    // Where there are more speed signals than hot-end fans (the Hi: one hot-end fan, then
    // the model fan), the next signal is the model fan's: [output_pin fan0], else [fan].
    let model = cfg.get("output_pin fan0").or(cfg.get("fan")).and_then(|s| s.get("pin"));
    let hotend = cfg.get("heater_fan hotend_fan").and_then(|s| pins_of(s.get("pin")).into_iter().next()).or(drives.first().cloned());
    for (i, (key, tach)) in tachs.iter().take(3).enumerate() {
        let (mut drive, mut low) = (drives.get(i).cloned(), false);
        if let Some(whose) = hints.fans.get(key) {
            // the model says whose signal this is
            (drive, low) = match whose.as_str() {
                "hotend" => (hotend.clone(), false),
                "model" => (model.and_then(|m| pins_of(Some(m)).into_iter().next()), p.inverted(model)),
                "none" => (None, false),
                pin => (pins_of(Some(&pin.to_string())).into_iter().next(), p.inverted(Some(&pin.to_string()))),
            };
        } else if drive.is_none() {
            if let Some(pin) = model.and_then(|m| pins_of(Some(m)).into_iter().next()) {
                low = p.inverted(model);
                drive = Some(pin);
            } else {
                drive = drives.first().cloned();
            }
        }
        guesses.push(format!("speed signal {tach} belongs to the fan switched by {}", drive.as_deref().unwrap_or("nothing")));
        fans.push(json!({"drive0": pin_json(drive), "drive1": Value::Null, "tach": tach, "drive_low": low}));
    }
    d.insert("fans".into(), Value::Array(fans));

    // accelerometers on a chip's pins (one on the SoC's own SPI is not the simulator's)
    // axes_map says which of the chip's axes is the printer's x, y, z; the simulator wants it the other way round
    let axes = |s: &Section| -> [i64; 3] {
        let mut amap = [0i64; 3];
        let map = s.get("axes_map").cloned().unwrap_or_else(|| "x,y,z".into());
        for (printer_axis, m) in map.split(',').map(str::trim).enumerate().take(3) {
            if let Some(chip_axis) = "xyz".find(m.trim_start_matches('-')) {
                amap[chip_axis] = if m.starts_with('-') { -(printer_axis as i64 + 1) } else { printer_axis as i64 + 1 };
            }
        }
        amap
    };
    let bus = |s: &Section| -> Option<(String, String, String)> {
        Some((p.pin(s.get("spi_software_sclk_pin"))?, p.pin(s.get("spi_software_mosi_pin"))?, p.pin(s.get("spi_software_miso_pin"))?))
    };
    for (name, s) in cfg.iter() {
        if name.split_whitespace().next() != Some("adxl345") {
            continue;
        }
        let Some(cs) = p.pin(s.get("cs_pin")) else { continue };
        if let Some((clk, mosi, miso)) = bus(s) {
            d.insert("accel".into(), json!({"cs": cs, "clk": clk, "mosi": mosi, "miso": miso, "map": axes(s)}));
        }
        break; // one on a hardware SPI bus: not simulated
    }
    // LIS2DW12s (the Hi: [lis2dw x] on the tool head's chip, [lis2dw y] on a chip under the
    // bed). What each one rides on is not said in so many words: where [resonance_tester]
    // names one chip for X and another for Y, the printer moves its bed in Y, and the X one
    // is on the tool head and feels the travel in X only, the Y one on the bed and feels Y;
    // one chip for both is on a tool head that goes both ways. One on a chip that is left
    // out (no firmware for it) is left out with it.
    let tester = p.sec("resonance_tester");
    let chip_for = |axis: &str| -> Option<String> {
        let t = tester?;
        t.get(&format!("accel_chip_{axis}")).or(t.get("accel_chip")).map(|v| v.split_whitespace().collect::<Vec<_>>().join(" "))
    };
    let (chip_x, chip_y) = (chip_for("x"), chip_for("y"));
    let mut accels = Vec::new();
    for (name, s) in cfg.iter() {
        if name.split_whitespace().next() != Some("lis2dw") || accels.len() >= 2 {
            continue;
        }
        let (Some(cs), Some((clk, mosi, miso))) = (p.pin(s.get("cs_pin")), bus(s)) else { continue };
        let (for_x, for_y) = (chip_x.as_deref() == Some(name.as_str()), chip_y.as_deref() == Some(name.as_str()));
        let feels = match (for_x, for_y) {
            (true, false) if chip_y.is_some() => "x",
            (false, true) if chip_x.is_some() => "y",
            _ => "xy",
        };
        if feels != "xy" {
            guesses.push(format!("accelerometer [{name}] rides on the {}: it feels the travel in {} only",
                                 if feels == "x" { "tool head" } else { "bed" }, feels.to_uppercase()));
        }
        accels.push(json!({"type": "lis2dw", "cs": cs, "clk": clk, "mosi": mosi, "miso": miso, "map": axes(s), "feels": feels}));
    }
    if !accels.is_empty() {
        d.insert("accels".into(), Value::Array(accels));
    }

    // [pcf8574] (the K3): eight pins behind an I2C address, on a bus the chip's firmware makes
    // by hand on two pins. It says which nozzle each of the four hot ends has, two bits each;
    // the firmware shuts down when nothing answers a read.
    if let Some(t) = p.sec("pcf8574") {
        if let (Some(scl), Some(sda)) = (p.pin(t.get("i2c_software_scl_pin")), p.pin(t.get("i2c_software_sda_pin"))) {
            d.insert("i2c".into(), json!([{"type": "pcf8574", "scl": scl, "sda": sda, "address": num(Some(t), "i2c_addr", 32.0) as i64, "pins": 0xaa}]));
            guesses.push("the PCF8574's pins read 0xaa: four 0.4 mm nozzles".into());
        }
    }
    // [nozzle_check], [nozzle_manager] (the K3's nozzle changer): four hot ends, one in the
    // head and three in a rack. The changer is not simulated; its switches stand as they do
    // at rest with hot end 0 in the head - so that nothing asks for a change at the first
    // homing: rack place 0 empty, 1 to 3 occupied, the head holding a hot end, its clamp
    // closed, the rack's three calibration buttons not pressed.
    if let Some(t) = p.sec("nozzle_check") {
        let mut levels = Vec::new();
        // the level a switch's line has when what it senses is there (active) or not
        let mut put = |text: &str, active: bool| {
            let text = text.trim().to_string();
            if let Some(pin) = p.pin(Some(&text)) {
                levels.push(json!({"pin": pin, "level": (active != p.inverted(Some(&text))) as i64}));
            }
        };
        for (i, pin) in t.get("nozzle_pins").map(String::as_str).unwrap_or("").split(',').enumerate() {
            put(pin, i != 0);
        }
        if let Some(pin) = t.get("extruder_pin") {
            put(pin, true);
        }
        if let Some(pin) = p.sec("extruder").and_then(|e| e.get("endstop_pin")) {
            put(pin, false);
        }
        for pin in p.sec("nozzle_manager").and_then(|m| m.get("xy_calib_buttons_pins")).map(String::as_str).unwrap_or("").split(',') {
            put(pin, false);
        }
        d.insert("levels".into(), Value::Array(levels));
        guesses.push("the nozzle changer is not simulated: its switches stand as with hot end 0 in the head and 1 to 3 in the rack".into());
    }
    // parts of the configuration the simulator has nothing for yet: named, so that nobody looks for them
    for (section, what) in [("lsm6dsoe", "the tool head's LSM6DSOE accelerometer"), ("xyz_offset", "the eddy-current sensor for the nozzles' offsets"),
                            ("imu_home_collision", "homing refined by the accelerometer")] {
        if p.sec(section).is_some() {
            guesses.push(format!("not simulated: {what} ([{section}])"));
        }
    }
    Ok((Value::Object(d), guesses))
}

#[cfg(test)]
mod tests {
    use super::*;

    const K3_LIKE: &str = "
[board_pins mc_board]
aliases:
    X_STEP=PJ0, X_DIR=PJ1, X_EN=PJ2, X_ENDSTOP=PJ3,  # one motor
    Y_STEP=PJ4, Y_DIR=PJ5, Y_EN=PJ6, Y_ENDSTOP=PJ7,
[mcu]
serial: /dev/ttyS2
[mcu nozzle_mcu]
serial: /dev/ttyS3
[extruder]
heater_pin: PD10
sensor_pin: PC2
[extruder2]
heater_pin: PD12
sensor_pin: PA0
";

    #[test]
    fn board_pins_and_the_h737s_ports() {
        let cfg = parse(K3_LIKE, Path::new("."));
        let mcus = vec!["mcu".to_string(), "nozzle_mcu".to_string()];
        let p = Printer::new(&cfg, mcus.clone(), HashSet::from(["mcu".to_string()]));
        let s = |t: &str| Some(t.to_string());
        assert_eq!(p.pin(s("Y_STEP").as_ref()), s("0:PJ4"));
        assert_eq!(p.pin(s("!X_DIR").as_ref()), s("0:PJ1"));
        assert_eq!(p.pin(s("PH3").as_ref()), s("0:PH3"));
        assert_eq!(p.pin(s("PI3").as_ref()), None); // the chip has no port I
        // an alias is one chip's, and the tool head's chip has ports to G only
        assert_eq!(p.pin(s("nozzle_mcu:X_STEP").as_ref()), None);
        assert_eq!(p.pin(s("nozzle_mcu:PJ0").as_ref()), None);
        assert_eq!(p.pin(s("^!nozzle_mcu:PA8").as_ref()), s("1:PA8"));
        // three converters: 32 * converter + input
        assert_eq!(p.adc(s("PC2").as_ref()), Some((0, 64)));
        assert_eq!(p.adc(s("PC1").as_ref()), Some((0, 75)));
        assert_eq!(p.adc(s("PA1").as_ref()), Some((0, 17)));
        assert_eq!(p.adc(s("PD0").as_ref()), None);
        assert_eq!(p.adc(s("nozzle_mcu:PA1").as_ref()), Some((1, 1)));
        // without the H737, as before
        let p = Printer::new(&cfg, mcus, HashSet::new());
        assert_eq!(p.pin(s("PH3").as_ref()), None);
        assert_eq!(p.adc(s("PC2").as_ref()), Some((0, 12)));
    }
}
