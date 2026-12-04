//! A printer's description for the board simulator, from the printer's own Klipper configuration
//! (the same work as tools/printer-desc.py, which stays for use by hand).
//!
//! From printer.cfg come the chips, which pin steps which motor and how far a step goes, the
//! stepper drivers and their serial lines, end switches or sensorless homing, heaters and
//! thermistors, the probe, fans with a speed signal, filament switches, lights, the accelerometer.
//! What kind of chip each microcontroller is comes from its firmware. A printer whose mainboard
//! chip drives its motors itself (the K3: a GD32H737, [mclib] sections, steps on "pins" of a port
//! J that has none) is described by those step pins, as if drivers hung on them; its four hot
//! ends, the PCF8574 that tells their nozzles' sizes, the tool head's LSM6DSOE and the nozzle
//! changer (rack, clamp, switches, buttons) are there. Not in any file, so guessed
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
    /// those that are Nations N32G455s (the Creator 5's eBoard and heaterBoard): four converters
    n32g455: HashSet<String>,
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

/// The analogue inputs of a Nations N32G455 (the converters' channels by pin, as Kalico's
/// src/stm32/n32g45x_adc.c has them; FlashForge's firmware converts its extruder1 thermistor,
/// PA4, as ADC2's input 1 too): pin -> (converter, input), converter 0 being ADC1.
const N32G455_ADC: [(&str, i64, i64); 40] = [
    ("PA0", 0, 1), ("PA1", 0, 2), ("PA6", 0, 3), ("PA3", 0, 4), ("PF4", 0, 5),
    ("PA4", 1, 1), ("PA5", 1, 2), ("PB1", 1, 3), ("PA7", 1, 4), ("PC4", 1, 5), ("PC0", 1, 6), ("PC1", 1, 7), ("PC2", 1, 8),
    ("PC3", 1, 9), ("PF2", 1, 10), ("PA2", 1, 11), ("PC5", 1, 12), ("PB2", 1, 13),
    ("PB11", 2, 1), ("PE9", 2, 2), ("PE13", 2, 3), ("PE12", 2, 4), ("PB13", 2, 5), ("PE8", 2, 6), ("PD10", 2, 7), ("PD11", 2, 8),
    ("PD12", 2, 9), ("PD13", 2, 10), ("PD14", 2, 11), ("PB0", 2, 12), ("PE7", 2, 13), ("PE10", 2, 14), ("PE11", 2, 15),
    ("PE14", 3, 1), ("PE15", 3, 2), ("PB12", 3, 3), ("PB14", 3, 4), ("PB15", 3, 5), ("PD8", 3, 12), ("PD9", 3, 13),
];

impl<'a> Printer<'a> {
    fn new(cfg: &'a Config, mcus: Vec<String>, h737: HashSet<String>, n32g455: HashSet<String>) -> Printer<'a> {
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
        Printer { cfg, mcus, h737, n32g455, aliases }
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
    /// GD32H737, which has three converters, and an N32G455, which has four, 32 times the
    /// converter's number plus its input
    fn adc(&self, text: Option<&String>) -> Option<(i64, i64)> {
        let p = self.pin(text)?;
        let (mcu, name) = p.split_once(':')?;
        let chip = self.mcus.get(mcu.parse::<usize>().ok()?)?;
        if self.h737.contains(chip) || self.n32g455.contains(chip) {
            let table: &[(&str, i64, i64)] = if self.h737.contains(chip) { &H737_ADC } else { &N32G455_ADC };
            let (_, unit, input) = table.iter().find(|(pin, _, _)| *pin == name)?;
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

/// The family the SoC's own RISC-V core is described with (its dictionary's MCU).
pub const OWN_CORE_FAMILY: &str = "sun8iw20p1";

/// The program of the T113's own RISC-V core in a firmware package (the SPARKX i8's own board:
/// "amp_rv0.bin", Klipper's "mcu" there), told by its dictionary.
fn own_core(fw: &Path) -> Option<String> {
    let f = matching(fw, "amp_rv*.bin").into_iter().find(|f| {
        crate::firmware::dictionary(f).and_then(|d| d["config"]["MCU"].as_str().map(|m| m == OWN_CORE_FAMILY)).unwrap_or(false)
    })?;
    Some(f.file_name()?.to_string_lossy().to_string())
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
    /// The X end switch stays where the configuration's endstop_pin says, on the mainboard's
    /// chip, although an [io_remap] says it is on the tool head and copied there (models.json
    /// "x_stop": "direct" - the Hi, which passed its self-check described that way and has
    /// not been run the other way).
    pub x_stop_direct: bool,
    /// One firmware file for every chip that has none under its own name, as a pattern
    /// (models.json "chip_firmware": the SV08's two chips run the same build,
    /// "Sv08_klipper_*.bin").
    pub chip_firmware: Option<String>,
    /// The switch at the filament cutter ([box] switch_pin) is simulated also without filament
    /// boxes (models.json "cut_switch": true - the Ender-3 V4, whose cutter search wants it to
    /// let go at the lever: key866 "Cut switch error" otherwise). Other printers have it only
    /// with boxes fitted, as they have passed their self-checks.
    pub cut_switch: bool,
    /// Chips whose firmware file does not name them and whose dictionary does not say what they
    /// are (models.json "chips": {"mcu": {"firmware": "at32f403a.bin", "family": "at32f403a"},
    /// "e*": {...}} - the Snapmaker U1's Artery chips, whose builds call themselves STM32s; the
    /// FlashForge Creator 5's, whose FlashForge builds call their Nations chips STM32F103s and
    /// their GD32H737 a GD32H757, with "board": "creator5" for that mainboard's wiring): the
    /// chip's name in the configuration, or a pattern of it -> (firmware file, family, board).
    pub chips: IndexMap<String, (String, String, Option<String>)>,
}

impl Hints {
    /// From a model of models.json ("stand_in": {"bed_mcu": "nozzle_mcu"}).
    pub fn of_model(model: &Value) -> Hints {
        let stand_in = model["stand_in"].as_object().into_iter().flatten().filter_map(|(k, v)| Some((k.clone(), v.as_str()?.to_string()))).collect();
        let fans = model["fan_signals"].as_object().into_iter().flatten().filter_map(|(k, v)| Some((k.clone(), v.as_str()?.to_string()))).collect();
        let chips = model["chips"].as_object().into_iter().flatten()
            .filter_map(|(k, v)| Some((k.clone(), (v["firmware"].as_str()?.to_string(), v["family"].as_str()?.to_string(),
                                                   v["board"].as_str().map(str::to_string))))).collect();
        Hints { stand_in, fans, x_stop_direct: model["x_stop"] == "direct", chip_firmware: model["chip_firmware"].as_str().map(str::to_string),
                cut_switch: model["cut_switch"] == true, chips }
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
    let p = Printer::new(&cfg, mcus, HashSet::new(), HashSet::new());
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
    // a chip that is the SoC's own RISC-V core (`own_core`): its emulator is of its own kind
    let mut core: Option<Value> = None;
    let mut h737: HashSet<String> = HashSet::new();
    let mut n32g455: HashSet<String> = HashSet::new();
    for name in &p.mcus {
        let (short, prefix) = chip_names(name);
        let section = if name == "mcu" { "mcu".to_string() } else { format!("mcu {name}") };
        let mut m = Map::new();
        m.insert("name".into(), json!(short));
        m.insert("family".into(), json!("gd32f303"));
        m.insert("serial".into(), json!(cfg.get(&section).and_then(|s| s.get("serial"))));
        if let Some(fw) = fw {
            // a chip the model names with its firmware file and what it is
            eprintln!("DEBUG: chip name={name}, hints.chips has {} entries, fw={:?}", hints.chips.len(), fw);
            let named = hints.chips.iter().find(|(pattern, _)| wildcard(pattern, name)).map(|(_, v)| v).filter(|(file, _, _)| fw.join(file).is_file());
            eprintln!("DEBUG: named={named:?}");
            if let Some((file, family, board)) = named {
                m.insert("family".into(), json!(family));
                m.insert("firmware".into(), json!(file));
                if let Some(board) = board {
                    m.insert("board".into(), json!(board));
                }
                if family == "gd32h737" {
                    h737.insert(name.clone());
                } else if family == "n32g455" {
                    n32g455.insert(name.clone());
                }
                chips.push(Value::Object(m));
                continue;
            }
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
            if found.is_none() {
                // one build for all the printer's chips
                found = hints.chip_firmware.as_ref().and_then(|pattern| matching(fw, pattern).pop());
            }
            let Some(f) = found else {
                if let Some(file) = own_core(fw).filter(|_| core.is_none()) {
                    // the T113's own RISC-V core: an emulator of its own (qemu/hw/riscv/t113_c906.c);
                    // what is on its pins is not simulated yet, as for a chip that is not there
                    core = Some(json!({"name": short, "family": OWN_CORE_FAMILY, "serial": m["serial"], "firmware": file}));
                    guesses.push(format!("chip \"{name}\" is the SoC's own RISC-V core ({file}): it runs, nothing is on its pins yet"));
                    absent.push(name.clone());
                    continue;
                }
                // a chip the firmware has nothing for is one the printer can do without:
                // not there, as when it is unplugged
                absent.push(name.clone());
                continue;
            };
            let file = f.file_name().unwrap().to_string_lossy().to_string();
            let chip = crate::firmware::dictionary(&f)
                .and_then(|d| d["config"]["MCU"].as_str().map(str::to_string))
                .unwrap_or_default();
            if !chip.starts_with("gd32e23") && !chip.starts_with("gd32f30") && !chip.starts_with("gd32h737") && !chip.starts_with("stm32f103") {
                bail!("{file} is for a \"{chip}\": the simulator has GD32F303, GD32E230, GD32H737 and STM32F103 chips only");
            }
            if chip.starts_with("gd32h737") {
                h737.insert(name.clone());
            }
            // (an STM32F103 has the GD32F303's registers as far as Klipper uses them; what it has
            // besides - its USB - is the chip model's to know by this name)
            m.insert("family".into(), json!(if chip.starts_with("gd32e23") { "gd32e230" } else if chip.starts_with("gd32h737") { "gd32h737" }
                                            else if chip.starts_with("stm32f103") { "stm32f103" } else { "gd32f303" }));
            m.insert("firmware".into(), json!(file));
        }
        chips.push(Value::Object(m));
    }
    d.insert("mcus".into(), Value::Array(chips));
    if chips_len_before(&p.mcus, &absent) == 0 {
        bail!("no firmware for any of the printer's chips in {}", fw.map(|f| f.display().to_string()).unwrap_or_default());
    }
    for name in absent.iter().filter(|n| core.as_ref().map(|c| c["name"] != chip_names(n).0).unwrap_or(true)) {
        guesses.push(format!("chip \"{name}\" has no firmware in the package: left out, what is on its pins with it"));
    }
    d.insert("absent".into(), json!(absent));
    if let Some(core) = core {
        d.insert("core".into(), core);
    }
    // pins are numbered by the chips that are there
    let p = Printer::new(&cfg, p.mcus.iter().filter(|m| !absent.contains(m)).cloned().collect(), h737, n32g455);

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
        // ... unless its end is a switch on a real pin (the FlashForge Creator 5: X on the mainboard's
        // PA15, Y on the tool head's PA15), as for any motor
        let switch = !is_virtual && p.pin(Some(&end)).is_some_and(|pin| !pin.contains(":PJ"));
        // (the K3's [extruder] has an "endstop_pin" too: the switch of the nozzle changer's
        // clamp, which the extruder's motor works - not an end of the filament's travel)
        if !is_virtual && (!in_chip || switch) && i < 3 {
            if let Some(pin) = p.pin(Some(&end)) {
                stop = json!(pin);
                stop_at = json!(num(s, "position_endstop", 0.0));
            }
        }
        if i < 2 && ((is_virtual && end.starts_with("tmc")) || (in_chip && !is_virtual && !switch)) {
            // the carriage runs against the frame: a little beyond the position it homes to, and beyond the other end
            sensorless = true;
            let (lo, hi, home) = (num(s, "position_min", 0.0), num(s, "position_max", 220.0), num(s, "position_endstop", 0.0));
            // (a motor the chip drives itself, the K3: the frame is where the axis homes to - the firmware
            // notices the stall some tenths of a millimetre late, and Creality's accelerometer homing
            // takes exactly that off again)
            // (Snapmaker's [homing_precise_corexy], the U1: after the plain homing it finds the frame again along
            // the diagonals and puts its zero about 0.4 mm inside what the plain homing called 0. The frame is put
            // where that zero then is the simulated machine's own - the docks' positions in the configuration are
            // in Klipper's coordinates, and a real printer's are calibrated against its own homing)
            let past = if in_chip { 0.0 } else if p.sec("homing_precise_corexy").is_some() { -0.2 } else { 0.2 };
            let t = if (home - lo).abs() < (home - hi).abs() { [round3(home - past), round3(hi + 0.5)] } else { [round3(lo - 0.5), round3(home + past)] };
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
        // a driver on an SPI bus of its chip ([tmc2240 stepper_x] cs_pin, spi_bus: spi2 - the Snapmaker U1's X and Y)
        if let Some((t, cs)) = p.sec(&format!("tmc2240 {name}")).and_then(|t| Some((t, p.pin(t.get("cs_pin"))?))) {
            let bus = t.get("spi_bus").and_then(|b| b.trim().trim_start_matches("spi").chars().take_while(char::is_ascii_digit).collect::<String>().parse::<i64>().ok());
            if let Some(bus) = bus {
                driver = drivers.len() as i64;
                drivers.push(json!({"cs": cs, "spi": bus, "diag": pin_json(p.pin(t.get("diag0_pin"))), "diag_low": p.inverted(t.get("diag0_pin")), "version": 0x40}));
            }
        }
        axes.push(json!({"step": pin_json(p.pin(get("step_pin"))), "dir": pin_json(p.pin(get("dir_pin"))), "stop": stop,
                         "dir_low_is_up": p.inverted(get("dir_pin")), "steps_per_mm": steps, "driver": driver, "stop_at": stop_at,
                         // Klipper's "!" before the pin: the switch pulls its line low; without, high (the Hi's Y)
                         "stop_high": !stop.is_null() && !p.inverted(get("endstop_pin"))}));
        // A switch at the high end of X or Y (the SPARKX i7 homes both there): pressed at and
        // above its place, not below. Not for a "switch" that is a closed-loop drive's stall
        // line (the K2's X, [motor_control] motor_x_stall): that line is the cutter's, below.
        let stall_line = ["motor_x_stall", "motor_y_stall"].iter().any(|k| {
            let line = p.sec("motor_control").and_then(|t| p.pin(t.get(*k)));
            line.is_some() && line.as_deref() == axes.last().and_then(|a| a["stop"].as_str())
        });
        if i < 2 && !axes.last().unwrap()["stop"].is_null() && !stall_line {
            let (lo, hi, home) = (num(s, "position_min", 0.0), num(s, "position_max", 220.0), num(s, "position_endstop", 0.0));
            if (home - hi).abs() < (home - lo).abs() {
                axes.last_mut().unwrap()["stop_above"] = json!(true);
            }
        }
        if in_chip {
            let a = axes.last_mut().unwrap();
            a["in_chip"] = json!(true);
            a["enable"] = pin_json(p.pin(get("enable_pin")));
            a["enable_low"] = json!(p.inverted(get("enable_pin")));
            a["stall"] = if is_virtual || switch { Value::Null } else { pin_json(p.pin(Some(&end))) };
            // The motor itself, from the [mclib] section the firmware takes this motor's figures
            // from: its motors are numbered stepper_x, stepper_y, stepper_z, stepper_z1, and
            // number n is the one stepped by PJ(4n) - the K3's [stepper_x] steps PJ4, so its
            // motor is the one [mclib stepper_y] describes (k3-controller.md 2.1).
            let number = p.pin(get("step_pin")).and_then(|pin| pin.rsplit("PJ").next().and_then(|n| n.parse::<usize>().ok())).unwrap_or(0) / 4;
            if let Some(m) = ["stepper_x", "stepper_y", "stepper_z", "stepper_z1"].get(number).and_then(|n| p.sec(&format!("mclib {n}"))) {
                a["motor"] = json!({"ohm": num(Some(m), "motor_rs", 0.0), "henry": num(Some(m), "motor_ls", 0.0),
                                    "volt_per_rad_s": num(Some(m), "motor_km", 0.0), "full_steps": num(s, "full_steps_per_rotation", 200.0),
                                    "microsteps": num(s, "microsteps", 16.0), "amps": num(Some(m), "run_current", 0.0),
                                    "sense_volt_per_amp": round3(num(Some(m), "sample_resitor", 0.05) * num(Some(m), "operational_amplifier_gain", 7.5))});
            }
            in_chip_motors += 1;
        }
    }
    if in_chip_motors > 0 {
        guesses.push(format!("{in_chip_motors} motors are driven by the mainboard's chip itself: their coils are simulated from the [mclib] \
                              figures, without load or inertia; an axis is where the steps the firmware counts put it, the frame apart"));
    }
    // A second (third, ...) motor on an axis - the Hi's bed hangs on two - moves nothing of its
    // own in the simulation, but its driver chip is there and is asked: Creality's self-check
    // reads each Z motor's driver and shuts Klipper down when one does not answer.
    // ... and so are the further extruders' ([extruder1] ...: each of the Snapmaker U1's tool heads has its own)
    for name in ["stepper_z1", "stepper_z2", "stepper_z3", "stepper_x1", "stepper_y1", "extruder1", "extruder2", "extruder3"] {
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
    if in_chip_motors > 0 {
        // How far a motor still turns after the carriage has met the frame (the belts give) -
        // what the chip's stall detection is late by. Not in any file as such: Creality's
        // homing by the accelerometer ([imu_home_collision]) measures it at every homing and
        // otherwise assumes these figures (its defaults: fallback_compensation_x_mm 0.5, _y_mm 0.7).
        let imu = p.sec("imu_home_collision");
        let give = [num(imu, "fallback_compensation_x_mm", 0.5), num(imu, "fallback_compensation_y_mm", 0.7)];
        d.insert("frame_give".into(), json!(give));
        guesses.push(format!("how far the belts give when the carriage stands against the frame: {} mm in X, {} mm in Y", give[0], give[1]));
    }
    d.insert("sensorless".into(), json!(sensorless));
    // Z without a switch as well ([stepper_z] endstop_pin: tmc2209_stepper_z:virtual_endstop at position_max, the
    // Snapmaker U1): the bed goes down until its motor stalls on the frame's bottom, a little past where it homes to
    let z = p.sec("stepper_z");
    if z.and_then(|z| z.get("endstop_pin")).is_some_and(|e| e.contains("virtual_endstop") && e.trim_start_matches(['^', '!']).starts_with("tmc")) {
        let (hi, home) = (num(z, "position_max", 250.0), num(z, "position_endstop", 0.0));
        if (home - hi).abs() < 1.0 {
            d.insert("z_stall_at".into(), json!(round3(home + 0.2)));
            guesses.push(format!("where the frame's bottom stops the bed: the nozzle {} mm over it", round3(home + 0.2)));
        }
    }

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
            let mut h = json!({"pin": pin, "adc_mcu": adc.0, "adc_channel": adc.1});
            if p.inverted(s.and_then(|s| s.get("heater_pin"))) {
                // "!nozzle_mcu:PB8" (the SPARKX i8's own board): it heats with its pin low
                h["heat_low"] = json!(true);
            }
            d.insert(key.into(), h);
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
    // a chamber as a heater of its own (the Creator 5: [heater_generic chamber_heater] sensor_pin PC1,
    // a 3950 on the mainboard) - its thermistor feels the room, warmed a little by the bed
    for (name, s) in cfg.iter() {
        if !name.starts_with("heater_generic") || !name.contains("chamber") {
            continue;
        }
        if let Some(adc) = p.adc(s.get("sensor_pin")) {
            d.insert("chamber".into(), json!({"mcu": adc.0, "channel": adc.1}));
        }
        break;
    }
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
    // Analogue inputs that say where a tool head is ([park_detector NAME], the Snapmaker U1: a
    // resistance against a pull-up, "pressed" inside its analog_range): the dock's own sensor
    // (closed while the head is in its dock), the head's contact pins on the carriage's
    // ("active") and its latch ("grab valid"). "value" is the level at the start - every head in
    // its dock - and "carried" the other one; "sense" says which of the three it is (the
    // simulator's docks_update()). The levels are NOT measured on a printer: a Hall switch's
    // output low is taken as 0.12 V and high as 3.2 V; the contact pins close onto 10 kilohm.
    let mut analog = Vec::new();
    let heads: Vec<&String> = cfg.keys().filter(|n| n.starts_with("park_detector ")).collect();
    let head_of = |name: &str| heads.iter().position(|n| n.split_whitespace().last() == name.split_whitespace().last());
    for (head, name) in heads.iter().enumerate() {
        let s = &cfg[*name];
        for (key, sense, value, carried, what) in [("pin", 1, 150, 4000, "dock"), ("active_pin", 2, 4095, 2785, "on the carriage"), ("grab_valid_pin", 3, 4000, 150, "latched")] {
            if let (Some(adc), true) = (p.adc(s.get(key)), s.contains_key(&format!("{}analog_range", key.strip_suffix("pin").unwrap_or("")))) {
                analog.push(json!({"mcu": adc.0, "channel": adc.1, "value": value, "head": head, "carried": carried, "sense": sense,
                                   "name": format!("{} {what}", name.split_whitespace().last().unwrap_or(name))}));
            }
        }
    }
    // ... each head's filament sensor ([filament_motion_sensor e0_filament] switch_pin on an analogue input with an
    // analog_range: filament is there inside the range; the simulator's control filamentN=out takes it away)
    if !heads.is_empty() {
        for (name, s) in cfg.iter().filter(|(n, _)| n.starts_with("filament_motion_sensor ")) {
            let head = s.get("extruder").and_then(|e| head_of(e));
            if let (Some(adc), Some(head), true) = (p.adc(s.get("switch_pin")), head, s.contains_key("analog_range")) {
                analog.push(json!({"mcu": adc.0, "channel": adc.1, "value": 500, "head": head, "carried": 4095, "sense": 4,
                                   "name": format!("{} filament", name.split_whitespace().last().unwrap_or(name))}));
            }
        }
    }
    // ... and the coil around each head's nozzle ([inductance_coil extruder] pin: e0:PA0), an oscillator the head's
    // chip counts; with nothing touching the nozzle it swings in the middle of what the configuration allows (min_freq, max_freq)
    let mut coils = Vec::new();
    for (name, s) in cfg.iter().filter(|(n, _)| n.starts_with("inductance_coil ")) {
        if let (Some(pin), Some(head)) = (p.pin(s.get("pin")), head_of(name)) {
            coils.push(json!({"pin": pin, "head": head, "hz": ((num(Some(s), "min_freq", 1200000.0) + num(Some(s), "max_freq", 1650000.0)) / 2.0).round()}));
        }
    }
    // The docks ([extruder] xy_park_position ...: the Snapmaker U1's tool changer, the simulator's docks_update()).
    let mut dock_heads = Vec::new();
    // how each nozzle sits against the carriage's place: nothing says; small and different, so that the firmware's
    // offset calibration has something to find (the first head is the reference). control headN_offset=x/y/z changes them
    let offsets = [[0.0, 0.0, 0.0], [0.12, -0.08, 0.04], [-0.15, 0.10, -0.06], [0.07, 0.18, 0.09]];
    for (n, name) in ["extruder", "extruder1", "extruder2", "extruder3"].iter().enumerate() {
        let s = p.sec(name);
        let Some(at) = pair(s.and_then(|s| s.get("xy_park_position"))) else { continue };
        if heads.is_empty() {
            break;
        }
        let get = |k: &str| s.and_then(|s| s.get(k));
        let right = get("extruder_grab_dir").is_some_and(|v| v.trim().eq_ignore_ascii_case("true"));
        let uart = ["tmc2209", "tmc2208"].iter().find_map(|kind| p.pin(p.sec(&format!("{kind} {name}"))?.get("uart_pin")));
        let driver = uart.and_then(|rx| d.get("drivers")?.as_array()?.iter().position(|dr| dr["rx"] == json!(rx))).map(|n| n as i64).unwrap_or(-1);
        dock_heads.push(json!({"x": at[0], "y": at[1], "latch": num(s, "horizontal_move_x", 10.0) * if right { 1.0 } else { -1.0 },
                               "retract": num(s, "retract_x_dist", 1.5), "offset": offsets[n],
                               "step": pin_json(p.pin(get("step_pin"))), "dir": pin_json(p.pin(get("dir_pin"))),
                               "dir_low_is_up": p.inverted(get("dir_pin")), "driver": driver}));
    }
    if !dock_heads.is_empty() {
        // the coil's answer to the nozzle touching: the first head's probe stops at relative_trigger_freq with the
        // nozzle -z_offset into the bed
        let c = p.sec("inductance_coil extruder");
        let (trig, zoff) = (num(c, "relative_trigger_freq", 300.0), num(c, "z_offset", -0.05));
        let hz_per_mm = if zoff < -0.001 { (trig / -zoff).round() } else { 6000.0 };
        // the bed's calibration hole: where the firmware's offset calibration looks for it (the macro XYZ_OFFSET_CALIBRATE)
        let text = p.sec("gcode_macro XYZ_OFFSET_CALIBRATE").and_then(|m| m.get("gcode")).cloned().unwrap_or_default();
        let arg = |key: &str| text.split_whitespace().find_map(|w| w.strip_prefix(key)?.parse::<f64>().ok());
        let plate = p.sec("gcode_macro _DETECT_PLATE");
        let hole = [arg("HORIZONTAL_MOVE_X=").unwrap_or(num(plate, "variable_hole_x", 13.0)),
                    arg("HORIZONTAL_MOVE_Y=").unwrap_or(num(plate, "variable_hole_y", 233.0) + 1.5)];
        // its depth: more than the firmware's "the plate is off" difference (variable_delta_z) and than the height
        // the nozzle is lifted to for the sideways probing (RETRACT_Z_HIGHT)
        let depth = round3((num(plate, "variable_delta_z", 1.1)).max(arg("RETRACT_Z_HIGHT=").unwrap_or(0.7) + 0.5) + 0.9);
        d.insert("docks".into(), json!({"heads": dock_heads, "hz_per_mm": hz_per_mm, "plate": 0.6,
                                        "hole": {"x": hole[0], "y": hole[1], "radius": 7.5, "depth": depth}}));
        guesses.push(format!("{} tool heads in docks along the back: a head is latched onto the carriage by the configuration's sideways travel \
                              in its dock and let go by the travel back; the tolerances (in the dock within 0.5 mm of its depth, aligned \
                              within 1 mm) and the sensors' levels are guesses", d["docks"]["heads"].as_array().map_or(0, Vec::len)));
        guesses.push(format!("the nozzles' coils sense the nozzle touching: {hz_per_mm} Hz for a millimetre pressed in (the configuration's {trig} Hz \
                              at {} mm), the same sideways; not measured on a printer", -zoff));
        guesses.push(format!("the bed's calibration hole at X {} Y {} (the firmware's own figures): radius 7.5 mm for the nozzle's middle, {depth} mm \
                              deep, the build plate 0.6 mm thick - guesses; the nozzles of heads 1 to 3 sit {:?} mm off the first's", hole[0], hole[1], &offsets[1..]));
    }
    if !coils.is_empty() {
        d.insert("coils".into(), Value::Array(coils));
    }
    // The mains watch ([power_loss_check] pin: PB7 - a signal from the power supply on the mainboard's chip - and
    // [power_loss_check e0] pin: e0:PB8 ..., a line to each tool head's chip: the Snapmaker U1's power-loss recovery;
    // the simulator's mains_tick()). What the signal looks like is not published: two pulses a cycle of 50 Hz mains,
    // high for 0.7 of the time, which the firmware takes for 230 V.
    if let Some(pin) = p.sec("power_loss_check").and_then(|s| p.pin(s.get("pin"))) {
        let lost: Vec<Value> = cfg.iter().filter(|(n, _)| n.starts_with("power_loss_check "))
            .filter_map(|(_, s)| p.pin(s.get("pin"))).map(|pin| json!({"pin": pin})).collect();
        d.insert("mains".into(), json!({"pin": pin, "hz": 100, "high": 0.7, "lost": lost}));
        guesses.push("the mains signal the firmware's power-loss watch looks at: 100 pulses a second (50 Hz mains, both half-waves), high for \
                      0.7 of the time (read as 230 V); the tool heads' lines low while there is power - not measured on a printer".into());
    }
    // The feeders' wheels ([filament_feed left] filament_ch_1: 1, wheel_tach_ch_1_1_pin: PE5, wheel_tach_ch_1_2_pin: PE6 ...:
    // the Snapmaker U1's, two channels a feeder, two wheels a channel; the simulator's feeder_wheels()). The wheel's size
    // is in the firmware's code (FEED_WHEEL_CIRCUMFERENCE 31.4159 mm), its pulses a turn in the configuration.
    let mut feeders = Vec::new();
    for (_, s) in cfg.iter().filter(|(n, _)| n.starts_with("filament_feed ")) {
        for ch in 1..=2 {
            let wheels: Vec<Value> = (1..=2).filter_map(|w| p.pin(s.get(&format!("wheel_tach_ch_{ch}_{w}_pin")))).map(|pin| json!({"pin": pin})).collect();
            let head = s.get(&format!("filament_ch_{ch}")).and_then(|v| v.trim().parse::<i64>().ok());
            if let (Some(head), false) = (head, wheels.is_empty()) {
                feeders.push(json!({"head": head, "wheels": wheels, "mm": round3(31.4159 / num(Some(s), "wheel_tach_ppr", 6.0).max(1.0) / 2.0)}));
            }
        }
    }
    if !feeders.is_empty() {
        guesses.push(format!("{} filament feeder channels: their wheels turn as the tool head's extruder moves the filament (it is always in \
                              the head); the feeders' motors, their speed signals and the ports' sensors are not simulated", feeders.len()));
        d.insert("feeders".into(), Value::Array(feeders));
    }
    if !analog.is_empty() {
        d.insert("analog".into(), Value::Array(analog));
    }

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
            // pres_use_hx711 (the K1 family's CFS-C line sets it): the chip's firmware reads
            // them as HX711s - 25 clocks, no configuration register (that line's bed0_110_G21
            // has no CS1237 command in it) - and that is what they are taken to be
            let hx711 = t.get("pres_use_hx711").is_some_and(|v| v.trim().eq_ignore_ascii_case("true") || v.trim() == "1");
            if pins.len() == 2 {
                gauges.push(json!({"clock": pins[0], "data": pins[1], "cs1237": !hx711, "x": 0.0, "y": 0.0}));
                d.insert("gauge_per_mm".into(), json!(450000));
                guesses.push("how stiff the nozzle's pressure sensor is: 450000 per mm".into());
            }
            // the K1 family's CFS-C line: four of them under the bed (pres_cs0_pin .. pres_cs3_pin,
            // the 1.3.x line's pres0..3 pins), at its corners in that order
            let more: Vec<Vec<String>> = (1..4).map(|i| t.get(&format!("pres_cs{i}_pin"))
                .map(|v| v.split(',').filter_map(|x| p.pin(Some(&x.trim().to_string()))).collect()).unwrap_or_default()).collect();
            if gauges.len() == 1 && more.iter().all(|m| m.len() == 2) {
                let inset = 15.0;
                let corners = [(inset, inset), (bed[0] - inset, inset), (inset, bed[1] - inset), (bed[0] - inset, bed[1] - inset)];
                gauges[0]["x"] = json!(corners[0].0);
                gauges[0]["y"] = json!(corners[0].1);
                for (i, m) in more.iter().enumerate() {
                    gauges.push(json!({"clock": m[0], "data": m[1], "cs1237": !hx711, "x": corners[i + 1].0, "y": corners[i + 1].1}));
                }
                guesses.pop();
                guesses.push(format!("four pressure sensors ({}) under the bed, at its corners in the order given; how stiff the bed is: 450000 per mm",
                                     if hx711 { "HX711, as the firmware reads them" } else { "CS1237" }));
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
    // [io_remap] (the SPARKX i7, the Ender-3 V4; the Hi has it too): the X end switch is not on
    // the mainboard at all but on the tool head, on src_pin of the tool head's chip, whose
    // firmware copies it - while X is homed (SET_IOREMAP S=1 in Creality's homing.py) - to
    // remap_pin, the tool head's end of the trace that the probe uses the rest of the time
    // ("wire"); the configuration's endstop_pin is the mainboard's end of that trace. So the
    // switch is put where it is, and the chip's firmware carries it across. Which level the
    // switch gives when pressed is not said: taken to be what the mainboard's pin is read
    // for. (The firmware copies, it does not invert - seen with the i7's: after SET_IOREMAP
    // S=1 and the switch's pin low, QUERY_ENDSTOPS says x open; G28 X ends where the pin
    // goes high. The i8's configuration for the same board reads that pin directly, as
    // "nozzle_mcu: PB3", high for pressed.)
    if let (Some(r), Some(wire), false) = (p.sec("io_remap"), d.get("wire").cloned(), hints.x_stop_direct) {
        let on_head = |key: &str| r.get(key).and_then(|pin| p.pin(Some(&format!("nozzle_mcu:{}", pin.trim()))));
        if let (Some(src), Some(out), Some(Value::Array(axes))) = (on_head("src_pin"), on_head("remap_pin"), d.get_mut("axes")) {
            if !wire["0"].is_null() && axes[0]["stop"] == wire["0"] && wire["1"] == json!(out) {
                axes[0]["stop"] = json!(src);
                guesses.push(format!("the X end switch is on the tool head ({src}), copied to the mainboard by the tool head's chip; it reads {} when pressed",
                                     if axes[0]["stop_high"] == true { "high" } else { "low" }));
            }
        }
    }
    // [limit_pos_detect] (the SPARKX i7, the Ender-3 V4): the filament cutter's place is found
    // by the mainboard chip's own firmware, which steps X towards it until endstop_pin - the X
    // driver's DIAG output, StallGuard - leaves its rest level; the printer then wants the
    // place found (and corrected by cut_pos_offset) between cut_pos_min and cut_pos_max
    // (226 and 229 where the configuration has none: the defaults of Creality's module).
    // Where the lever stands is in no file: taken to be found in the middle of those two.
    if d.get("cutter").is_none() {
        if let Some((t, pin)) = p.sec("limit_pos_detect").and_then(|t| Some((t, p.pin(t.get("endstop_pin"))?))) {
            let found = (num(Some(t), "cut_pos_min", 226.0) + num(Some(t), "cut_pos_max", 229.0)) / 2.0;
            let at = round3(found - num(Some(t), "cut_pos_offset", 0.0));
            let x = p.sec("stepper_x");
            let below = at < (num(x, "position_min", 0.0) + num(x, "position_max", 220.0)) / 2.0;
            d.insert("cutter".into(), json!({"stalled": pin, "at": at, "below": below}));
            guesses.push(format!("where the filament cutter's lever stands: X {at} mm (the X driver says \"stalled\" there)"));
            // With the lever at the high end (the Ender-3 V4) the same search finds the place the
            // printer purges at, at the low end (EXTRUDE_POS_DETECT, which CALIBRATE_CUT_POS runs
            // after the cutter's): the carriage run against the frame from X 0, the place found
            // plus extrude_pos_offset wanted between extrude_pos_min and extrude_pos_max (-9 and
            // -6 by default) - again taken to be found in the middle. (With the lever at the low
            // end, as on the i7, that search would meet the lever first: nothing to add.)
            if !below {
                let found = (num(Some(t), "extrude_pos_min", -9.0) + num(Some(t), "extrude_pos_max", -6.0)) / 2.0;
                let end = round3(found - num(Some(t), "extrude_pos_offset", 0.0));
                d.insert("cutter".into(), json!({"stalled": pin, "at": at, "below": below, "end": end}));
                guesses.push(format!("where X meets the frame at its low end: {end} mm (the same line; the printer purges near there)"));
            }
        }
    }
    // the switch at the cutter, for a printer whose model says it is simulated without boxes (Hints::cut_switch)
    if hints.cut_switch && d.get("cutter").is_some() {
        let text = ["box", "cut"].iter().find_map(|sec| p.sec(sec).and_then(|b| b.get("switch_pin")));
        if let Some(pin) = p.pin(text) {
            // What the firmware wants is "detected" (its pin read as configured: 1) with the blade at
            // rest and not with the lever pushed in: the V4's pin has no "!", so it rests high.
            let high = !p.inverted(text);
            guesses.push(format!("the switch at the filament cutter ({pin}) reads {} with the blade at rest and changes while the head pushes the lever in",
                                 if high { "high" } else { "low" }));
            d.insert("cut_switch".into(), json!(pin));
            d.insert("cut_switch_high".into(), json!(high));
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

    // a small screen that a chip draws itself, with its knob (the SV08's UC1701 on a software SPI bus)
    if let Some(s) = p.sec("display").filter(|s| s.get("lcd_type").map(|t| t.trim()) == Some("uc1701")) {
        let enc: Vec<Option<String>> = s.get("encoder_pins").map(|e| e.split(',').map(|x| p.pin(Some(&x.to_string()))).collect()).unwrap_or_default();
        if let (Some(cs), Some(a0), Some(clk), Some(mosi)) = (p.pin(s.get("cs_pin")), p.pin(s.get("a0_pin")), p.pin(s.get("spi_software_sclk_pin")), p.pin(s.get("spi_software_mosi_pin"))) {
            d.insert("lcd".into(), json!({"type": "uc1701", "cs": cs, "a0": a0, "rst": pin_json(p.pin(s.get("rst_pin"))), "clk": clk, "mosi": mosi,
                                          "encoder_a": pin_json(enc.first().cloned().flatten()), "encoder_b": pin_json(enc.get(1).cloned().flatten()),
                                          "click": pin_json(p.pin(s.get("click_pin"))), "click_low": p.inverted(s.get("click_pin")),
                                          // the beeper beside it ([output_pin beeper], a pin that is on or off)
                                          "beeper": pin_json(p.sec("output_pin beeper").and_then(|b| p.pin(b.get("pin"))))}));
        }
    }

    // a buzzer on a controller chip's pin that Klipper drives: [output_pin beeper] and the like
    // (the SV08's beside its LCD), [pwm_cycle_time beeper]. pwm: driven with a square wave (a
    // piezo disc, as an M300 macro needs it); else it sounds by itself while its pin is on
    for (name, s) in cfg.iter() {
        let mut words = name.split_whitespace();
        let kind = words.next().unwrap_or("");
        let what = words.next().unwrap_or("").to_ascii_lowercase();
        if !matches!(kind, "output_pin" | "pwm_cycle_time") || !(what.contains("beep") || what.contains("buzz")) {
            continue;
        }
        if let Some(pin) = p.pin(s.get("pin")) {
            let pwm = kind == "pwm_cycle_time" || s.get("pwm").is_some_and(|v| matches!(v.trim().to_ascii_lowercase().as_str(), "true" | "1" | "yes" | "on"));
            d.insert("buzzer".into(), json!({"pin": pin, "pwm": pwm}));
            break;
        }
    }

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

    // [filament_selector_opt] (the SPARKX i8): a disc on the tool head that a DC motor turns to
    // one of position_count places, each with its pattern of three light barriers
    // (position_encodings). The tool head's firmware reads photo_pins[0] as the pattern's top
    // bit and photo_pins[2] as its lowest (not as Creality's notes have it), a barrier counting
    // as lit at photo_active_state's level, and wants none lit between places (code 0 is never
    // a place). The levels of the three pins at each place and between places, for the simulator.
    if let Some(t) = p.sec("filament_selector_opt") {
        let photo: Vec<Option<String>> = t.get("photo_pins").map(|v| v.split(',').map(|x| p.pin(Some(&x.trim().to_string()))).collect()).unwrap_or_default();
        let codes: Vec<u32> = t.get("position_encodings").map(|v| v.split(',').filter_map(|x| x.trim().parse().ok()).collect()).unwrap_or_default();
        let lit = num(Some(t), "photo_active_state", 0.0) != 0.0;
        if let ([Some(a), Some(b), Some(c)], Some(m1), Some(m2)) = (photo.as_slice(), p.pin(t.get("motor_pin1")), p.pin(t.get("motor_pin2"))) {
            let levels = |code: u32| json!((0..3).map(|i| u32::from((code >> (2 - i) & 1 == 1) == lit)).collect::<Vec<_>>());
            d.insert("selector".into(), json!({"motor1": m1, "motor2": m2, "photo0": a, "photo1": b, "photo2": c,
                                               "places": codes.iter().map(|&c| levels(c)).collect::<Vec<_>>(), "dark": levels(0)}));
        }
    }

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
    // the hot-end fan's own pin as written, for its "!" (the Ender-3 V4's: !nozzle_mcu:PA9, on
    // with the pin low; the K2's and K3's multi_pin is not inverted)
    let hotend_text = cfg.get("heater_fan hotend_fan").or(cfg.iter().find(|(n, _)| n.starts_with("heater_fan")).map(|(_, s)| s)).and_then(|s| s.get("pin"));
    for (i, (key, tach)) in tachs.iter().take(3).enumerate() {
        let (mut drive, mut low) = (drives.get(i).cloned(), false);
        if let Some(whose) = hints.fans.get(key) {
            // the model says whose signal this is
            (drive, low) = match whose.as_str() {
                "hotend" => (hotend.clone(), p.inverted(hotend_text)),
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
        // [lsm6dsoe] (the K3): accelerometer and gyroscope in one, on the tool head of a printer whose head goes both ways
        let kind = match name.split_whitespace().next() {
            Some("lis2dw") => "lis2dw",
            Some("lsm6dsoe") | Some("lsm6dso") => "lsm6dso",
            _ => continue,
        };
        if accels.len() >= 2 {
            continue;
        }
        // one on a hardware SPI bus named by another section ([lis2dw e0_lis2dw] spi_reuse: sensor_accelerometer_identify
        // e0_accelerometer - the Snapmaker U1's first tool head, whose firmware tries an LIS2DW and then an SC7A20 on the
        // same pins: the LIS2DW is the one simulated). It sits in that head and feels the carriage only while carried
        if let (Some(owner), "lis2dw") = (s.get("spi_reuse").and_then(|r| p.sec(&r.split_whitespace().collect::<Vec<_>>().join(" "))), kind) {
            let n = owner.get("spi_bus").and_then(|b| b.trim().trim_start_matches("spi").chars().take_while(char::is_ascii_digit).collect::<String>().parse::<i64>().ok());
            if let (Some(cs), Some(n)) = (p.pin(owner.get("cs_pin")), n) {
                let chip = cs.split(':').next().unwrap_or("").to_string();
                let head = cfg.iter().filter(|(k, _)| k.starts_with("park_detector ")).position(|(_, pd)| p.pin(pd.get("active_pin")).is_some_and(|a| a.split(':').next() == Some(chip.as_str())));
                accels.push(json!({"type": kind, "cs": cs, "bus": n, "map": axes(s), "feels": "xy", "head": head.map_or(-1, |h| h as i64)}));
            }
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
        accels.push(json!({"type": kind, "cs": cs, "clk": clk, "mosi": mosi, "miso": miso, "map": axes(s), "feels": feels}));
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
    // [nozzle_check], [nozzle_manager] (the K3's nozzle changer): four hot ends in a rack along
    // the back, one tool head that takes one out and puts it back. From the configuration: the
    // rack's and the head's switches, the clamp's switch (the "end switch" of the extruder,
    // whose motor works the clamp) and that motor's enable pin, the calibration buttons and
    // where they stand. Not in the configuration (defaults inside Creality's compiled module,
    // k3-controller.md 4.2): the places - X 34 mm and every nozzle_interval (58) from there,
    // Y 312. Ours: how far the extruder runs back to open the clamp (3 mm of the 5.5 it is
    // given). The printer is switched on with all four hot ends in the rack and the head empty,
    // as its first-start page asks for ("Ensure all nozzles are fully seated").
    if let (Some(t), Some(m)) = (p.sec("nozzle_check"), p.sec("nozzle_manager")) {
        let on = |text: Option<&String>| !p.inverted(text); // the level of a pin when what it says is so
        let one = |text: &str| text.trim().to_string();
        let interval = num(p.sec("box"), "nozzle_interval", num(Some(m), "nozzle_interval", 58.0));
        let pins: Vec<String> = t.get("nozzle_pins").map(|v| v.split(',').map(one).collect()).unwrap_or_default();
        let places: Vec<Value> = pins.iter().enumerate().filter_map(|(i, pin)| Some(json!({"pin": p.pin(Some(pin))?, "x": 34.0 + interval * i as f64}))).collect();
        let ex = p.sec("extruder");
        let mut c = json!({"places": places, "place_y": 312.0, "place_on": pins.first().map(|x| on(Some(x))).unwrap_or(false),
                           "head": pin_json(p.pin(t.get("extruder_pin"))), "head_on": on(t.get("extruder_pin")),
                           "clamp": pin_json(p.pin(ex.and_then(|e| e.get("endstop_pin")))), "clamp_on": on(ex.and_then(|e| e.get("endstop_pin"))),
                           "clamp_motor": pin_json(p.pin(ex.and_then(|e| e.get("enable_pin")))), "clamp_motor_on": on(ex.and_then(|e| e.get("enable_pin"))),
                           "clamp_travel": 3.0, "in_head": -1,
                           // What a carried hot end runs into: Creality's BACKBOARD_XY_CALC finds the rack by
                           // driving one against its front beside the places and against the side of a
                           // place's opening, and takes the places to be 5.1 mm behind the first
                           // (backboard_y_pos_offs) and 7.71 mm left of the second
                           // (backboard_x_pos_offs_imu; defaults of the compiled module). Each a little
                           // nearer here - 0.7 mm, what the search is late by (the belts' give at
                           // its 1.2 A, and two full steps) - so that it finds the places where they are.
                           "front": round3(312.0 - 5.1 - 0.7), "slot": [-1.0, round3(7.71 - 0.7)]});
        // xy_calib_buttons_pos: x0, y0 of the button the head presses going down in X; x1, y1 and x2, y2 of the two it presses going up in Y
        let at: Vec<f64> = m.get("xy_calib_buttons_pos").map(|v| v.split(',').filter_map(|x| x.trim().parse().ok()).collect()).unwrap_or_default();
        let bpins: Vec<String> = m.get("xy_calib_buttons_pins").map(|v| v.split(',').map(one).collect()).unwrap_or_default();
        if at.len() >= 6 && bpins.len() >= 3 {
            let mut buttons = Vec::new();
            for (i, pin) in bpins.iter().take(3).enumerate() {
                if let Some(q) = p.pin(Some(pin)) {
                    buttons.push(json!({"pin": q, "on": on(Some(pin)), "x": at[2 * i], "y": at[2 * i + 1],
                                        "axis": if i == 0 { "x" } else { "y" }, "toward": if i == 0 { -1 } else { 1 }}));
                }
            }
            c["buttons"] = Value::Array(buttons);
        }
        d.insert("changer".into(), c);
        guesses.push(format!("the nozzle changer: places at X 34 mm and every {interval} mm, Y 312; the clamp opens after 3 mm of the extruder running back; all hot ends in the rack at power-on"));
    }
    // [cut] with [nozzle_manager] (the K3): the filament cutter is pressed in by the head going
    // right at cut_pos_y, until it can go no further; Creality's CUT_XPOS_CALC looks for that
    // place with the accelerometer and wants it between 264 and 267 (cut_x_limit, a default of
    // its compiled module). Where it is: not in any file - taken 0.4 mm short of
    // default_cut_pos_x: the search (at 1.2 A) finds the motor's first jolt, some 0.7 mm past
    // the stop (the belts' give at that current and two full steps), and takes 0.3 off - which
    // then lies about there.
    if let (Some(t), true) = (p.sec("cut"), in_chip_motors > 0 && p.sec("nozzle_manager").is_some()) {
        if t.contains_key("default_cut_pos_x") && t.contains_key("cut_pos_y") {
            let (x, y) = (num(Some(t), "default_cut_pos_x", 0.0) - 0.4, num(Some(t), "cut_pos_y", 0.0));
            d.insert("x_stop".into(), json!({"x": round3(x), "y0": y - 8.0, "y1": y + 8.0}));
            guesses.push(format!("where the filament cutter stops the head: X {} mm at Y {} mm", round3(x), y));
        }
    }
    // [xyz_offset] (the K3): the eddy-current sensor each nozzle is passed over to find where its
    // tip is - an oscillator switched on by a pin, its frequency timed by the chip. Where its
    // coil is: where the configuration starts the search for it (ecs_center_pos). How it
    // answers is not in any file: only what the firmware accepts (1.0-1.5 MHz, a change of 8
    // to 100 kHz with one maximum over the coil).
    if let Some(t) = p.sec("xyz_offset") {
        if let (Some(capture), Some(at)) = (p.pin(t.get("ecs_capture_pin")), pair(t.get("ecs_center_pos"))) {
            d.insert("eddy".into(), json!({"capture": capture, "enable": pin_json(p.pin(t.get("ecs_enable_pin"))), "x": at[0], "y": at[1],
                                           "hz": 1200000, "rise": 40000, "width": 1.5, "reach": 1.0}));
            guesses.push("the eddy-current sensor: 1.2 MHz, 40 kHz more with a nozzle on it, falling off over 1.5 mm sideways and 1 mm of height".into());
        }
    }
    sovol_gantry(&p, &mut d, &mut guesses);
    unwired_sensors(&p, &mut d);
    Ok((Value::Object(d), guesses))
}

/// Thermistors the configuration has on an analogue input that nothing above wires - a
/// [heater_generic] or [temperature_fan] on a pin of its own: "unwired_sensors", each with its
/// chip, channel, section and pin. The simulator reads them as unplugged (full scale: only the
/// pull-up), so that Klipper says the sensor is open instead of reading a short's 5000 C. Any
/// other input nothing is on reads as before (0: some firmware reads free inputs for a board id).
fn unwired_sensors(p: &Printer, d: &mut serde_json::Map<String, Value>) {
    // sensors that are not read through the chip's converter (sensor_pin is a select line, or none)
    const NOT_ANALOGUE: &[&str] = &["MAX6675", "MAX31855", "MAX31856", "MAX31865", "DS18B20", "temperature_mcu", "temperature_host"];
    // wired: every input the description puts something on, under any key ({adc_mcu, adc_channel} or {mcu, channel})
    fn walk(v: &Value, wired: &mut HashSet<(i64, i64)>) {
        match v {
            Value::Object(o) => {
                for (mcu, channel) in [("adc_mcu", "adc_channel"), ("mcu", "channel")] {
                    if let (Some(m), Some(c)) = (o.get(mcu).and_then(Value::as_i64), o.get(channel).and_then(Value::as_i64)) {
                        wired.insert((m, c));
                    }
                }
                o.values().for_each(|v| walk(v, wired));
            }
            Value::Array(a) => a.iter().for_each(|v| walk(v, wired)),
            _ => {}
        }
    }
    let mut wired = HashSet::new();
    d.values().for_each(|v| walk(v, &mut wired));
    let mut list = Vec::new();
    for (name, s) in p.cfg.iter() {
        let (Some(pin), Some(kind)) = (s.get("sensor_pin"), s.get("sensor_type")) else { continue };
        if NOT_ANALOGUE.iter().any(|k| kind.trim().eq_ignore_ascii_case(k)) {
            continue;
        }
        let Some(adc) = p.adc(Some(pin)) else { continue };
        if wired.insert(adc) {
            let pin = pin.rsplit(':').next().unwrap_or(pin).trim().trim_start_matches(['^', '~', '!']).trim();
            list.push(json!({"mcu": adc.0, "channel": adc.1, "section": name, "pin": pin}));
        }
    }
    if !list.is_empty() {
        d.insert("unwired_sensors".into(), Value::Array(list));
    }
}

/// A three-point [thermistor NAME] table and the pull-up it is read against, for a heater
/// whose sensor_type names one: [[degrees, ohms] x 3], ohms.
fn thermistor_table(p: &Printer, heater: &str) -> Option<Value> {
    let h = p.sec(heater)?;
    let t = p.sec(&format!("thermistor {}", h.get("sensor_type")?.trim()))?;
    let points: Vec<Value> = (1..=3).filter_map(|i| {
        Some(json!([t.get(&format!("temperature{i}"))?.trim().parse::<f64>().ok()?, t.get(&format!("resistance{i}"))?.trim().parse::<f64>().ok()?]))
    }).collect();
    (points.len() == 3).then(|| json!({"points": points, "pullup": num(Some(h), "pullup_resistor", 4700.0)}))
}

/// What a machine like the Sovol SV08 has that Creality's have not, each only where the
/// configuration has its section (so that other printers' descriptions stay as they are):
/// - [quad_gantry_level] with [stepper_z1..3]: four Z motors, each lifting a corner of the
///   gantry - "z_motors", in Klipper's order (z: gantry_corners' first point, z1: the same X at
///   the far Y, z2: the far corner, z3: the far X at the near Y), the first being the "axes"' Z;
/// - a [probe] that is not at the nozzle: "probe_offset";
/// - [probe_pressure] (Sovol's module, a switch the nozzle is pressed on) with
///   [z_offset_calibration] endstop_xy_position: "pad";
/// - heaters read through a [thermistor] table of the configuration's own: "thermistor_tables";
///   (the simulator reads all of these, qemu/hw/arm/printer_boards.c; the accelerometer on the
///   SPI bus it does not: that needs the chip's SPI controller)
/// - a hot-end fan with a tachometer_pin: a "fans" entry, where no other speed signal is given;
/// - a filament switch that is high when filament is there: "held_high";
/// - an [adxl345] on a hardware SPI bus: "accel_spi".
fn sovol_gantry(p: &Printer, d: &mut Map<String, Value>, guesses: &mut Vec<String>) {
    let pair = |text: Option<&String>| -> Vec<[f64; 2]> {
        let v: Vec<f64> = text.map(|t| t.split([',', '\n']).filter_map(|v| v.trim().parse().ok()).collect()).unwrap_or_default();
        v.chunks(2).filter(|c| c.len() == 2).map(|c| [c[0], c[1]]).collect()
    };
    if let Some(q) = p.sec("quad_gantry_level") {
        let c = pair(q.get("gantry_corners"));
        if c.len() == 2 && p.sec("stepper_z3").is_some() {
            let at = [[c[0][0], c[0][1]], [c[0][0], c[1][1]], [c[1][0], c[1][1]], [c[1][0], c[0][1]]];
            let mut motors = Vec::new();
            for (i, name) in ["stepper_z", "stepper_z1", "stepper_z2", "stepper_z3"].iter().enumerate() {
                let s = p.sec(name);
                let get = |k: &str| s.and_then(|s| s.get(k));
                // rotation_distance, gear_ratio and microsteps may be given for the first only
                let z = p.sec("stepper_z");
                let gear: f64 = get("gear_ratio").or(z.and_then(|z| z.get("gear_ratio"))).map(String::as_str).unwrap_or("").split(',')
                    .filter_map(|g| { let (a, b) = g.split_once(':')?; Some(a.trim().parse::<f64>().ok()? / b.trim().parse::<f64>().ok()?) }).product();
                let steps = num(s, "full_steps_per_rotation", num(z, "full_steps_per_rotation", 200.0)) * num(s, "microsteps", num(z, "microsteps", 16.0)) * gear
                    / num(s, "rotation_distance", num(z, "rotation_distance", 40.0));
                // its driver chip among "drivers" (which says whether it steps on both edges of the pulse): by its serial pin
                let uart = ["tmc2209", "tmc2208", "tmc2225", "tmc2226"].iter().find_map(|kind| p.pin(p.sec(&format!("{kind} {name}"))?.get("uart_pin")));
                let driver = uart.and_then(|rx| d.get("drivers")?.as_array()?.iter().position(|dr| dr["rx"] == json!(rx))).map(|n| n as i64).unwrap_or(-1);
                motors.push(json!({"step": pin_json(p.pin(get("step_pin"))), "dir": pin_json(p.pin(get("dir_pin"))), "dir_low_is_up": p.inverted(get("dir_pin")),
                                   "steps_per_mm": steps, "driver": driver, "x": at[i][0], "y": at[i][1]}));
            }
            d.insert("z_motors".into(), Value::Array(motors));
            d.insert("gantry_points".into(), json!(pair(q.get("points"))));
            guesses.push("four Z motors lift the gantry's corners; how far apart they start is the simulator's to say".into());
        }
    }
    if let Some(t) = p.sec("probe").filter(|t| p.pin(t.get("pin")).is_some()) {
        let (x, y) = (num(Some(t), "x_offset", 0.0), num(Some(t), "y_offset", 0.0));
        if (x != 0.0 || y != 0.0) && p.sec("probe_pressure").is_some() {
            d.insert("probe_offset".into(), json!([x, y]));
        }
    }
    if let Some((t, pin)) = p.sec("probe_pressure").and_then(|t| Some((t, p.pin(t.get("pin"))?))) {
        let at = pair(p.sec("z_offset_calibration").and_then(|z| z.get("endstop_xy_position")));
        if let Some(at) = at.first() {
            // Sovol's reckoning takes the switch to close with the nozzle that far above where it
            // would touch the bed ("internalendstopoffset", 0.75 unless given): so high it stands
            let up = num(p.sec("z_offset_calibration"), "internalendstopoffset", 0.75);
            d.insert("pad".into(), json!({"pin": pin, "low": p.inverted(t.get("pin")), "x": at[0], "y": at[1], "reach": 5.0, "z": up}));
            guesses.push(format!("the nozzle's pressure switch stands at X {} Y {}, its top {up} mm above the bed, and closes when the nozzle touches it", at[0], at[1]));
        }
    }
    let tables: Map<String, Value> = [("hotend", "extruder"), ("bed", "heater_bed")].iter()
        .filter_map(|(key, section)| Some((key.to_string(), thermistor_table(p, section)?))).collect();
    // (The K2, K2 Pro, K3 and Ender-3 V4 have such tables too, and the simulator answers them
    // with its one built-in thermistor. Left so for them: their descriptions are compared
    // byte for byte against what they were, and they pass their self-checks as they are.)
    if !tables.is_empty() && p.sec("probe_pressure").is_some() {
        d.insert("thermistor_tables".into(), Value::Object(tables));
    }
    if d.get("fans").and_then(Value::as_array).is_some_and(|f| f.is_empty()) {
        let fans: Vec<Value> = p.cfg.iter().filter(|(n, _)| n.starts_with("heater_fan")).filter_map(|(_, s)| {
            let (drive, tach) = (p.pin(s.get("pin"))?, p.pin(s.get("tachometer_pin"))?);
            Some(json!({"drive0": drive, "drive1": Value::Null, "tach": tach, "drive_low": p.inverted(s.get("pin")), "ppr": num(Some(s), "tachometer_ppr", 2.0)}))
        }).take(1).collect();
        // ... a printer with a fan pair in each tool head (the Snapmaker U1): the first as before, then the other
        // heads' nozzle fans and every model fan ([fan], [fan_generic e1_fan] ...) that has a speed signal
        let mut fans = fans;
        if !fans.is_empty() && d.contains_key("docks") {
            let more = p.cfg.iter().filter(|(n, _)| n.starts_with("heater_fan")).skip(1)
                .chain(p.cfg.iter().filter(|(n, _)| *n == "fan" || n.starts_with("fan_generic")));
            for (_, s) in more {
                if let (Some(drive), Some(tach), true) = (p.pin(s.get("pin")), p.pin(s.get("tachometer_pin")), fans.len() < 10) {
                    if fans.iter().all(|f| f["tach"] != json!(tach)) {
                        fans.push(json!({"drive0": drive, "drive1": Value::Null, "tach": tach, "drive_low": p.inverted(s.get("pin")), "ppr": num(Some(s), "tachometer_ppr", 2.0)}));
                    }
                }
            }
        }
        if !fans.is_empty() {
            d.insert("fans".into(), Value::Array(fans));
        }
    }
    // ... and the Ender-3 V4's: its one switch on the tool head that pauses a print when the
    // filament runs out reads high with filament (switch_pin: nozzle_mcu:PA1, no "!"; the i7's
    // and the Hi's on the same kind of tool head are inverted). Taken so where a printer has no
    // inverted filament switch at all.
    let no_low = d.get("held_low").and_then(Value::as_object).is_some_and(|l| l.is_empty());
    let pauses = |s: &Section| s.get("pause_on_runout").map(|v| v.trim().to_ascii_lowercase()) == Some("true".into());
    let mut high = Map::new();
    for (name, s) in p.cfg.iter() {
        if name.starts_with("filament_switch_sensor") && !p.inverted(s.get("switch_pin")) && (p.sec("probe_pressure").is_some() || (no_low && pauses(s))) {
            if let Some(pin) = p.pin(s.get("switch_pin")) {
                high.insert(high.len().to_string(), json!(pin));
            }
        }
    }
    if !high.is_empty() {
        d.insert("held_high".into(), Value::Object(high));
    }
    if let Some(s) = p.sec("adxl345").filter(|s| !s.contains_key("spi_software_sclk_pin") && p.sec("probe_pressure").is_some()) {
        if let Some(cs) = p.pin(s.get("cs_pin")) {
            d.insert("accel_spi".into(), json!({"type": "adxl345", "cs": cs, "bus": s.get("spi_bus").map(|b| b.trim().to_string()).unwrap_or_default(),
                                               "axes_map": s.get("axes_map").map(|b| b.trim().to_string()).unwrap_or_else(|| "x,y,z".into())}));
        }
    }
}

// ---- filament boxes (CFS; see cfs.rs): only for a printer fitted with them

/// What the simulated machine of a printer with filament boxes needs besides its description
/// (the description's "box"): which of the "held_low" switches the boxes' filament arrives in
/// ([box] filament_sensor names a [filament_switch_sensor]; they are counted as `describe`
/// counts them), and the pin of the switch at the cutter ([box] switch_pin; the K3 has it in
/// a section [cut]).
pub fn box_coupling(path: &Path) -> Value {
    let cfg = read(path);
    let mcus: Vec<String> = cfg.keys().filter(|s| (*s == "mcu" || s.starts_with("mcu ")) && *s != "mcu rpi")
        .map(|s| match s[3..].trim() { "" => "mcu".to_string(), n => n.to_string() }).collect();
    let p = Printer::new(&cfg, mcus, HashSet::new(), HashSet::new());
    let wanted = p.sec("box").and_then(|b| b.get("filament_sensor")).map(|n| format!("filament_switch_sensor {}", n.trim()));
    let (mut index, mut n) = (0, 0);
    for (name, s) in cfg.iter() {
        if name.starts_with("filament_switch_sensor") && p.inverted(s.get("switch_pin")) && n < 4 && p.pin(s.get("switch_pin")).is_some() {
            if Some(name) == wanted.as_ref() {
                index = n;
            }
            n += 1;
        }
    }
    let switch = ["box", "cut"].iter().find_map(|sec| p.pin(p.sec(sec).and_then(|b| b.get("switch_pin"))));
    json!({"filament": index, "cut_switch": pin_json(switch)})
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

    const I7_LIKE: &str = "
[mcu]
serial: /dev/ttyS1
[mcu nozzle_mcu]
serial: /dev/ttyS3
[io_remap]
src_pin: PB3
remap_pin: PA15
src_pullup: 1
[stepper_x]
step_pin: PB10
dir_pin: PB9
endstop_pin: PC7 #nozzle_mcu: PB3
position_endstop: 275
position_min: -16
position_max: 279
[stepper_y]
step_pin: PB8
dir_pin: PB7
endstop_pin: ^PB12
position_endstop: -7
position_min: -7
position_max: 280
[prtouch_v3]
step_swap_pin: !PC7
pres_swap_pin: nozzle_mcu:PA15
[limit_pos_detect]
endstop_pin: PA8
es_untrig: 0
cut_pos_offset: -0.1
cut_pos_min:-16
cut_pos_max:-10
";

    #[test]
    fn the_x_switch_on_the_tool_head_and_the_cutter_by_stallguard() {
        let dir = std::env::temp_dir().join(format!("scribbler-cfg-test-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let path = dir.join("printer.cfg");
        std::fs::write(&path, I7_LIKE).unwrap();
        let (d, guesses) = describe(&path, None).unwrap();
        // the switch where it is, read as the mainboard's pin is; at the high end of X
        assert_eq!(d["axes"][0]["stop"], "1:PB3");
        assert_eq!((d["axes"][0]["stop_high"].as_bool(), d["axes"][0]["stop_above"].as_bool()), (Some(true), Some(true)));
        assert_eq!(d["wire"], json!({"0": "0:PC7", "1": "1:PA15"}));
        // Y homes at its low end: nothing new in its entry
        assert_eq!((d["axes"][1]["stop"].as_str(), d["axes"][1].get("stop_above")), (Some("0:PB12"), None));
        // the cutter's lever: the middle of what the printer accepts, less its correction; the X driver's DIAG says so
        assert_eq!(d["cutter"], json!({"stalled": "0:PA8", "at": -12.9, "below": true}));
        assert!(guesses.iter().any(|g| g.contains("tool head (1:PB3)")) && guesses.iter().any(|g| g.contains("X -12.9 mm")));
        // a model that keeps its X switch on the mainboard's pin (the Hi)
        let (d, _) = describe_with(&path, None, &Hints { x_stop_direct: true, ..Default::default() }).unwrap();
        assert_eq!(d["axes"][0]["stop"], "0:PC7");
        // without limits in the configuration: the module's own, at the high end (the Ender-3 V4)
        std::fs::write(&path, I7_LIKE.replace("cut_pos_min:-16\ncut_pos_max:-10\n", "").replace("position_endstop: 275", "position_endstop: -3")).unwrap();
        let (d, _) = describe(&path, None).unwrap();
        // ... and the frame at the low end, where the printer's purge place is searched on the same line: the module's defaults
        assert_eq!(d["cutter"], json!({"stalled": "0:PA8", "at": 227.6, "below": false, "end": -7.5}));
        assert_eq!(d["axes"][0].get("stop_above"), None);
        // the V4's own limits for that place, -8 .. -5 with a correction of 1.1
        std::fs::write(&path, I7_LIKE.replace("cut_pos_min:-16\ncut_pos_max:-10\n", "extrude_pos_offset: 1.1\nextrude_pos_min:-8\nextrude_pos_max:-5\n")
                                     .replace("position_endstop: 275", "position_endstop: -3")).unwrap();
        let (d, _) = describe(&path, None).unwrap();
        assert_eq!(d["cutter"], json!({"stalled": "0:PA8", "at": 227.6, "below": false, "end": -7.6}));
        // its filament switch reads high with filament (no "!"); the i7's inverted one stays a "held_low"
        let switch = "[filament_switch_sensor filament_sensor]\npause_on_runout: true\nswitch_pin: nozzle_mcu:PA1\n";
        std::fs::write(&path, format!("{I7_LIKE}{switch}")).unwrap();
        let (d, _) = describe(&path, None).unwrap();
        assert_eq!((&d["held_low"], &d["held_high"]), (&json!({}), &json!({"0": "1:PA1"})));
        std::fs::write(&path, format!("{I7_LIKE}{}", switch.replace("nozzle_mcu:PA1", "!nozzle_mcu:PA1"))).unwrap();
        let (d, _) = describe(&path, None).unwrap();
        assert_eq!((&d["held_low"], d.get("held_high")), (&json!({"0": "1:PA1"}), None));
        // the hot-end fan on an inverted pin (the V4's, the i7's): by order it is taken as on with
        // the pin high (as before); the model's "hotend" says it runs with the pin low
        let fans = "[heater_fan hotend_fan]\npin: !nozzle_mcu:PA9\nenable_pin: nozzle_mcu:PB7\n[output_pin fan0]\npin: !nozzle_mcu:PA11\n\
                    [fan_feedback]\nfan0_pin: ^nozzle_mcu:PA8\nfan1_pin: ^nozzle_mcu:PB9\n";
        std::fs::write(&path, format!("{I7_LIKE}{fans}")).unwrap();
        let (d, _) = describe(&path, None).unwrap();
        assert_eq!(d["fans"][0], json!({"drive0": "1:PA9", "drive1": null, "tach": "1:PA8", "drive_low": false}));
        let hints = Hints { fans: [("fan0_pin", "hotend"), ("fan1_pin", "model")].iter().map(|(k, v)| (k.to_string(), v.to_string())).collect(), ..Default::default() };
        let (d, _) = describe_with(&path, None, &hints).unwrap();
        assert_eq!(d["fans"], json!([{"drive0": "1:PA9", "drive1": null, "tach": "1:PA8", "drive_low": true},
                                     {"drive0": "1:PA11", "drive1": null, "tach": "1:PB9", "drive_low": true}]));
        // a hot-end fan on a multi_pin (the K2's, the K3's) is not inverted
        std::fs::write(&path, format!("{I7_LIKE}{}", fans.replace("pin: !nozzle_mcu:PA9", "pin: multi_pin:heater_fans\n[multi_pin heater_fans]\npins: nozzle_mcu:PA9"))).unwrap();
        let (d, _) = describe_with(&path, None, &hints).unwrap();
        assert_eq!(d["fans"][0]["drive_low"], false);
        // the switch at the cutter: only where the model asks for it without boxes (the V4)
        std::fs::write(&path, format!("{I7_LIKE}[box]\nswitch_pin:nozzle_mcu:PB1\n")).unwrap();
        assert_eq!(describe(&path, None).unwrap().0.get("cut_switch"), None);
        let (d, _) = describe_with(&path, None, &Hints { cut_switch: true, ..Default::default() }).unwrap();
        assert_eq!((&d["cut_switch"], &d["cut_switch_high"]), (&json!("1:PB1"), &json!(true)));
        // a closed-loop drive's stall line as the "switch" (the K2's X) is not a switch at the high end
        std::fs::write(&path, I7_LIKE.replace("endstop_pin: PC7 #nozzle_mcu: PB3", "endstop_pin: PB11").replace("[limit_pos_detect]", "[motor_control]\nmotor_x_stall: PB11\n[limit_pos_detect]")).unwrap();
        let (d, _) = describe(&path, None).unwrap();
        assert_eq!((d["axes"][0]["stop"].as_str(), d["axes"][0].get("stop_above")), (Some("0:PB11"), None));
        let _ = std::fs::remove_dir_all(dir);
    }

    #[test]
    fn a_thermistor_nothing_wires_is_listed_as_unwired() {
        // a fork's [heater_generic] on a pin of its own; a [temperature_sensor] (wired: it feels the room), a
        // MAX31865 (its sensor_pin is a select line) and the probe's sensor_pin (no sensor_type) are not listed
        let dir = std::env::temp_dir().join(format!("scribbler-unwiredcfg-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        std::fs::write(dir.join("printer.cfg"), "[mcu]\nserial: /dev/ttyS1\n[mcu nozzle_mcu]\nserial: /dev/ttyS7\n[printer]\nkinematics: cartesian\n\
            [extruder]\nheater_pin: nozzle_mcu:PB8\nsensor_type: EPCOS 100K B57560G104F\nsensor_pin: nozzle_mcu:PA0\n\
            [heater_bed]\nheater_pin: PB2\nsensor_type: EPCOS 100K B57560G104F\nsensor_pin: PC4\n\
            [heater_generic chamber_heater]\nheater_pin: PB3\nsensor_type: Generic 3950\nsensor_pin: ^PC5\n\
            [temperature_fan board_fan]\npin: PB4\nsensor_type: EPCOS 100K B57560G104F\nsensor_pin: nozzle_mcu:PA1\n\
            [temperature_sensor room]\nsensor_type: EPCOS 100K B57560G104F\nsensor_pin: PC3\n\
            [temperature_sensor pt100]\nsensor_type: MAX31865\nsensor_pin: PA4\n\
            [bltouch]\nsensor_pin: PC14\ncontrol_pin: PC13\n").unwrap();
        let (d, _) = describe(&dir.join("printer.cfg"), None).unwrap();
        let _ = std::fs::remove_dir_all(&dir);
        assert_eq!(d["unwired_sensors"], json!([{"mcu": 0, "channel": 15, "section": "heater_generic chamber_heater", "pin": "PC5"},
                                                {"mcu": 1, "channel": 1, "section": "temperature_fan board_fan", "pin": "PA1"}]));
        assert_eq!(d["thermistors"][0], json!({"mcu": 0, "channel": 13, "name": "room"}));
        // nothing unwired: no key, the description as before
        let dir = std::env::temp_dir().join(format!("scribbler-wiredcfg-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        std::fs::write(dir.join("printer.cfg"), "[mcu]\nserial: /dev/ttyS1\n[printer]\nkinematics: cartesian\n\
            [extruder]\nheater_pin: PB8\nsensor_type: EPCOS 100K B57560G104F\nsensor_pin: PA0\n").unwrap();
        let (d, _) = describe(&dir.join("printer.cfg"), None).unwrap();
        let _ = std::fs::remove_dir_all(&dir);
        assert!(d.get("unwired_sensors").is_none());
    }

    #[test]
    fn a_sovol_sv08() {
        // the sections of Sovol's printer.cfg (image 2.3.3) that Creality's printers have not
        let dir = std::env::temp_dir().join(format!("scribbler-sv08cfg-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        std::fs::write(dir.join("printer.cfg"), "[mcu]\nserial: /dev/ttyACM1\n[mcu extra_mcu]\nserial: /dev/ttyACM0\n[printer]\nkinematics: corexy\n\
            [adxl345]\ncs_pin:extra_mcu:PB12\n[probe]\npin: extra_mcu:PB6\nx_offset: -17\ny_offset: 10\n[probe_pressure]\npin: ^!PE12\n\
            [quad_gantry_level]\ngantry_corners:\n\t-60,-10\n\t410,420\npoints:\n\t36,10\n\t36,320\n\t346,320\n\t346,10\n\
            [z_offset_calibration]\ncenter_xy_position:191,165\nendstop_xy_position:289,361\n\
            [stepper_x]\nstep_pin: PE2\ndir_pin: !PE0\nendstop_pin: tmc2209_stepper_x:virtual_endstop\nposition_endstop: 355\nposition_max: 355\nrotation_distance: 40\n\
            [tmc2209 stepper_x]\nuart_pin: PE1\ndiag_pin: PE15\n[stepper_y]\nstep_pin: PB8\ndir_pin: !PB6\nendstop_pin: tmc2209_stepper_y:virtual_endstop\nposition_endstop: 364\nposition_max: 364\n\
            [tmc2209 stepper_y]\nuart_pin: PB7\ndiag_pin: PE13\n\
            [stepper_z]\nstep_pin: PC0\ndir_pin: PE5\nrotation_distance: 40\ngear_ratio: 80:12\nendstop_pin: probe:z_virtual_endstop\nposition_max: 347\n[tmc2209 stepper_z]\nuart_pin: PE6\n\
            [stepper_z1]\nstep_pin: PD3\ndir_pin: !PD1\nrotation_distance: 40\ngear_ratio: 80:12\n[tmc2209 stepper_z1]\nuart_pin: PD2\n\
            [stepper_z2]\nstep_pin: PD7\ndir_pin: PD5\nrotation_distance: 40\ngear_ratio: 80:12\n[tmc2209 stepper_z2]\nuart_pin: PD6\n\
            [stepper_z3]\nstep_pin: PD11\ndir_pin: !PD9\nrotation_distance: 40\ngear_ratio: 80:12\n[tmc2209 stepper_z3]\nuart_pin: PD10\n\
            [thermistor my_thermistor_e]\ntemperature1:25\nresistance1:110000\ntemperature2:100\nresistance2:7008\ntemperature3:220\nresistance3:435\n\
            [extruder]\nstep_pin: extra_mcu:PA8\ndir_pin: extra_mcu:PB8\nrotation_distance: 6.5\nheater_pin: extra_mcu:PB9\nsensor_type: my_thermistor_e\npullup_resistor: 11500\nsensor_pin: extra_mcu:PA5\n\
            [tmc2209 extruder]\nuart_pin: extra_mcu:PB10\n\
            [thermistor my_thermistor]\ntemperature1:25\nresistance1:100000\ntemperature2:50\nresistance2:18085.4\ntemperature3:100\nresistance3:5362.6\n\
            [heater_bed]\nheater_pin:PA0\nsensor_type: my_thermistor\nsensor_pin: PC5\n\
            [filament_switch_sensor filament_sensor]\nswitch_pin: PE9\n\
            [heater_fan hotend_fan]\npin: extra_mcu:PA6\ntachometer_pin:extra_mcu:PA1\ntachometer_ppr: 1\n").unwrap();
        let (d, _) = describe(&dir.join("printer.cfg"), None).unwrap();
        let _ = std::fs::remove_dir_all(&dir);
        assert_eq!(d["mcus"].as_array().unwrap().len(), 2);
        assert_eq!(d["drivers"].as_array().unwrap().len(), 7);
        assert_eq!((&d["sensorless"], &d["travel"][0]), (&json!(true), &json!([-0.5, 355.2])));
        // the four Z motors at the gantry's corners, in Klipper's order; 533.33 steps a millimetre
        let z = d["z_motors"].as_array().unwrap();
        assert_eq!(z.iter().map(|m| (m["step"].as_str().unwrap(), m["x"].as_f64().unwrap(), m["y"].as_f64().unwrap())).collect::<Vec<_>>(),
                   vec![("0:PC0", -60.0, -10.0), ("0:PD3", -60.0, 420.0), ("0:PD7", 410.0, 420.0), ("0:PD11", 410.0, -10.0)]);
        assert!((z[3]["steps_per_mm"].as_f64().unwrap() - 533.3333).abs() < 0.001 && z[1]["dir_low_is_up"] == true && z[2]["dir_low_is_up"] == false);
        // each with its driver chip: X, Y, Z and the extruder's come first, then those of z1, z2, z3
        assert_eq!(z.iter().map(|m| m["driver"].as_i64().unwrap()).collect::<Vec<_>>(), vec![2, 4, 5, 6]);
        assert_eq!(d["axes"][2]["driver"], json!(2));
        assert_eq!(d["gantry_points"], json!([[36.0, 10.0], [36.0, 320.0], [346.0, 320.0], [346.0, 10.0]]));
        assert_eq!((&d["probe"]["pin"], &d["probe_offset"]), (&json!("1:PB6"), &json!([-17.0, 10.0])));
        assert_eq!(d["pad"], json!({"pin": "0:PE12", "low": true, "x": 289.0, "y": 361.0, "reach": 5.0, "z": 0.75}));
        assert_eq!(d["thermistor_tables"]["hotend"], json!({"points": [[25.0, 110000.0], [100.0, 7008.0], [220.0, 435.0]], "pullup": 11500.0}));
        assert_eq!(d["thermistor_tables"]["bed"]["pullup"], json!(4700.0));
        assert_eq!(d["fans"], json!([{"drive0": "1:PA6", "drive1": null, "tach": "1:PA1", "drive_low": false, "ppr": 1.0}]));
        assert_eq!((&d["held_high"], &d["held_low"]), (&json!({"0": "0:PE9"}), &json!({})));
        assert_eq!(d["accel_spi"]["cs"], json!("1:PB12"));
        assert_eq!((&d["hotend"]["adc_channel"], &d["bed"]["adc_channel"]), (&json!(5), &json!(15)));
    }

    #[test]
    fn board_pins_and_the_h737s_ports() {
        let cfg = parse(K3_LIKE, Path::new("."));
        let mcus = vec!["mcu".to_string(), "nozzle_mcu".to_string()];
        let p = Printer::new(&cfg, mcus.clone(), HashSet::from(["mcu".to_string()]), HashSet::new());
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
        let p = Printer::new(&cfg, mcus, HashSet::new(), HashSet::new());
        assert_eq!(p.pin(s("PH3").as_ref()), None);
        assert_eq!(p.adc(s("PC2").as_ref()), Some((0, 12)));
    }

    #[test]
    fn the_i8s_filament_selector() {
        let dir = std::env::temp_dir().join(format!("scribbler-cfg-sel-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let path = dir.join("printer.cfg");
        let sel = "[filament_selector_opt]\nphoto_pins: nozzle_mcu:PC6, nozzle_mcu:PC7, nozzle_mcu:PC8\nmotor_pin1: nozzle_mcu:PB0\n\
                   motor_pin2: nozzle_mcu:PB1\nposition_count: 4\nposition_encodings: 7, 6, 3, 5\nphoto_active_state: 1\n";
        std::fs::write(&path, format!("{I7_LIKE}{sel}")).unwrap();
        let (d, _) = describe(&path, None).unwrap();
        // the first photo pin is the pattern's top bit: 6 = PC6 and PC7 lit; 3 = PC7 and PC8; 5 = PC6 and PC8
        assert_eq!(d["selector"], json!({"motor1": "1:PB0", "motor2": "1:PB1", "photo0": "1:PC6", "photo1": "1:PC7", "photo2": "1:PC8",
                                         "places": [[1, 1, 1], [1, 1, 0], [0, 1, 1], [1, 0, 1]], "dark": [0, 0, 0]}));
        // lit at the low level: the same patterns the other way up
        std::fs::write(&path, format!("{I7_LIKE}{}", sel.replace("photo_active_state: 1", "photo_active_state: 0"))).unwrap();
        let (d, _) = describe(&path, None).unwrap();
        assert_eq!((&d["selector"]["places"][1], &d["selector"]["dark"]), (&json!([0, 0, 1]), &json!([1, 1, 1])));
        // without one, nothing
        std::fs::write(&path, I7_LIKE).unwrap();
        assert_eq!(describe(&path, None).unwrap().0.get("selector"), None);
        let _ = std::fs::remove_dir_all(&dir);
    }
}
