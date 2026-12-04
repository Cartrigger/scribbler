//! Machine files from what describes a printer today.
//!
//! - `from_description`: the simulator's description (printer.json as cfg.rs makes it from
//!   printer.cfg and the model's hints, plus what `prepare` and the run add) -> a machine file.
//!   cfg.rs's reading of printer.cfg is not repeated here: it is the first half of the importer.
//! - `from_config`: printer.cfg (+ the chips' firmware, the model's hints and boards) -> a machine
//!   file, through cfg.rs and `from_description`.
//! - `settings` and `attachments`: what the printer's settings (chips=simulated, chip.NAME,
//!   usb_hub, network, wifi, cfs..., feed_unit..., belt_modules, hardware, fast_heat, heat_scale)
//!   and its attachments (adapters, units, probes, cameras) say about its hardware.
//! - `model_only`: a model of models.json with no board yet (its kinematics and bed).

use super::{desc_pin, library, slot_of_key, Shape, Stage, FIGURES, FORMAT, ORDER};
use anyhow::{bail, Result};
use serde_json::{json, Map, Value};
use std::path::Path;

/// What else the importer knows about the printer: its model (models.json) and, for a printer
/// that exists, its settings and attachments (machine.json).
#[derive(Default)]
pub struct Context {
    pub model: Value,
    pub settings: Value,
    pub attachments: Value,
}

impl Context {
    pub fn of_model(model: &Value) -> Context {
        Context { model: model.clone(), ..Default::default() }
    }
    fn model_id(&self) -> &str {
        self.model["id"].as_str().unwrap_or("")
    }
}

/// cfg.rs's names: the chip's name in the printer (and its firmware files) from its name in
/// printer.cfg (cfg.rs chip_names).
pub(crate) fn short_name(cfg_name: &str) -> &str {
    match cfg_name {
        "nozzle_mcu" => "nozzle",
        "leveling_mcu" | "bed_mcu" => "bed",
        n => n,
    }
}

/// The id of the board a chip sits on, in the machine file.
fn board_id(chip: &str) -> String {
    match chip {
        "mcu" => "main".to_string(),
        "nozzle" => "toolhead".to_string(),
        "bed" => "bed_board".to_string(),
        c => format!("{c}_board"),
    }
}

/// printer.cfg -> a machine file: cfg.rs's description (its guesses kept as the machine file's
/// notes), with the boards that hang behind a chip (`board`'s "behind").
pub fn from_config(cfg: &Path, fw: Option<&Path>, cx: &Context) -> Result<Value> {
    let hints = crate::cfg::Hints::of_model(&cx.model);
    let (mut d, guesses) = crate::cfg::describe_with(cfg, fw, &hints)?;
    add_behind(&mut d, &cx.model);
    let mut hw = from_description(&d, cx)?;
    hw["notes"] = json!(guesses);
    Ok(hw)
}

/// What `prepare` adds to cfg.rs's description before anything else: the boards behind a chip
/// (the K2's extruder drive behind its tool head's chip).
pub fn add_behind(d: &mut Value, model: &Value) {
    for (chip, boards) in crate::board::Board::of_model(model).map(|b| b.behind()).unwrap_or_default() {
        for m in d["mcus"].as_array_mut().into_iter().flatten() {
            let name = m["name"].as_str().unwrap_or("");
            if name == chip || Some(name) == chip.strip_suffix("_mcu") {
                m["behind"] = json!(boards);
            }
        }
    }
}

/// The name of the data file (boards.json "behind") whose text a chip's "behind" is.
fn behind_file(model: &Value, text: &str) -> Option<String> {
    // (boards.json "behind" of the model's board and variant: chip -> data file)
    let all: Value = serde_json::from_str(include_str!("../boards.json")).ok()?;
    let board = &all[model["pad"].as_str()?];
    let variant = model["variant"].as_str().map(|v| &board["variants"][v]["behind"]).filter(|b| b.is_object());
    let behind = variant.unwrap_or(&board["behind"]);
    behind.as_object()?.values().filter_map(Value::as_str).find(|n| crate::board::data_file(n) == Some(text)).map(str::to_string)
}

/// A machine file with the model's kinematics and bed only: a model with no board yet.
pub fn model_only(model: &Value) -> Value {
    let mut hw = Map::new();
    hw.insert("format".into(), json!(FORMAT));
    hw.insert("model".into(), model["id"].clone());
    hw.insert("title".into(), model["name"].clone());
    hw.insert("kinematics".into(), json!({"type": model["kinematics"]}));
    let bed = model["bed"].as_array().cloned().unwrap_or_default();
    hw.insert("bed".into(), json!({"size": bed.iter().take(2).cloned().collect::<Vec<_>>(), "height": bed.get(2)}));
    hw.insert("boards".into(), json!([]));
    hw.insert("links".into(), json!([]));
    hw.insert("parts".into(), json!([]));
    hw.insert("toolheads".into(), json!([]));
    hw.insert("firmware_config".into(), json!({"printer.cfg": "manual"}));
    hw.insert("notes".into(), json!([format!("no board yet: {}", model["why"].as_str().unwrap_or("the model's controllers are not emulated"))]));
    Value::Object(hw)
}

struct Chips {
    /// the chips of the description's "mcus" by number: (name, family)
    present: Vec<(String, String)>,
}

impl Chips {
    fn family(&self, n: usize) -> Option<&str> {
        self.present.get(n).map(|(_, f)| f.as_str())
    }
}

/// The description's form of a value -> the machine file's: pins "N:PXn" -> "chip:PXn".
fn pins_to_refs(v: &Value, chips: &Chips) -> Value {
    match v {
        Value::String(s) => match desc_pin(s) {
            Some((n, pin)) if n < chips.present.len() => json!(format!("{}:{pin}", chips.present[n].0)),
            _ => v.clone(),
        },
        Value::Array(a) => Value::Array(a.iter().map(|x| pins_to_refs(x, chips)).collect()),
        Value::Object(o) => Value::Object(o.iter().map(|(k, x)| (k.clone(), pins_to_refs(x, chips))).collect()),
        _ => v.clone(),
    }
}

/// An analogue input as (chip number, converter channel) -> "chip:PIN", where the chip's family
/// in the library says which pin that channel is.
fn analog_ref(n: &Value, ch: &Value, chips: &Chips) -> Option<String> {
    let (n, ch) = (n.as_u64()? as usize, ch.as_i64()?);
    let pin = library::adc_pin(chips.family(n)?, ch)?;
    Some(format!("{}:{pin}", chips.present[n].0))
}

/// One part's "sim": its fields in the description's order, pins as references, the analogue
/// pairs (adc_mcu, adc_channel) as "adc" and (mcu, channel) as "analog_in" where the library
/// knows the pin, a driver's number as its part id.
fn sim_of(v: &Map<String, Value>, chips: &Chips, drivers: &[String]) -> Map<String, Value> {
    let mut out = Map::new();
    let keys: Vec<&String> = v.keys().collect();
    let mut i = 0;
    while i < keys.len() {
        let k = keys[i].as_str();
        let next = keys.get(i + 1).map(|s| s.as_str());
        let pair = match (k, next) {
            ("adc_mcu", Some("adc_channel")) => Some("adc"),
            ("mcu", Some("channel")) => Some("analog_in"),
            _ => None,
        };
        if let Some(name) = pair {
            if let Some(r) = analog_ref(&v[k], &v[next.unwrap()], chips) {
                out.insert(name.into(), json!(r));
                i += 2;
                continue;
            }
        }
        let x = &v[k];
        let x = if k == "driver" {
            match x.as_i64() {
                Some(-1) => Value::Null,
                Some(n) if n >= 0 && (n as usize) < drivers.len() => json!(drivers[n as usize]),
                _ => x.clone(),
            }
        } else if k == "heads" && x.is_array() {
            // the docks' heads: each with its own driver
            Value::Array(x.as_array().unwrap().iter().map(|h| match h.as_object() {
                Some(o) => Value::Object(sim_of(o, chips, drivers)),
                None => pins_to_refs(h, chips),
            }).collect())
        } else {
            pins_to_refs(x, chips)
        };
        out.insert(k.into(), x);
        i += 1;
    }
    out
}

/// The library part a part of the description is (what it is made of; None: none yet).
fn part_ref(kind: &str, use_: &str, sim: &Map<String, Value>) -> Option<String> {
    let s = |k: &str| sim.get(k).and_then(Value::as_str).unwrap_or("");
    let r = match kind {
        "stepper" if sim.get("in_chip") == Some(&json!(true)) => "motor/mclib-stepper",
        "stepper" | "z-motor" => "motor/stepper",
        "stepper-driver" => match sim.get("version").and_then(Value::as_i64) {
            Some(0x21) => "driver/tmc2209",
            Some(0x20) => "driver/tmc2208",
            Some(0x40) => "driver/tmc2240",
            _ => return None,
        },
        "heater" if use_ == "bed" => "heater/bed",
        "heater" => "heater/hotend",
        "thermistor" => "thermistor/ntc-100k",
        "thermistor-table" => "thermistor/table",
        "tool-docks" => "toolchange/u1-docks",
        "nozzle-coil" => "probe/u1-nozzle-coil",
        "mains-watch" => "power/u1-mains-watch",
        "feeder-wheels" => "filament/u1-feeder",
        "park-sensor" => "sensor/u1-park-detector",
        "probe" if use_ == "touch" => "probe/crtouch-builtin",
        "probe" if use_ == "pad" => "probe/sv08-pad",
        "probe" => "probe/switch",
        "test-trace" => "board/prtouch-trace",
        "cutter-finder" => "filament/cutter-lever",
        "cutter-switch" => "filament/cutter-switch",
        "nozzle-wiper" => "toolhead/nozzle-wiper",
        "z-limit-switches" => "endstop/hi-z-limits",
        "load-cell" if sim.contains_key("adc") || sim.contains_key("adc_mcu") => "load-cell/analog",
        "load-cell" if sim.get("cs1237") == Some(&json!(true)) => "load-cell/cs1237",
        "load-cell" => "load-cell/hx711",
        "led-strip" => "led/ws2812",
        "display" => "display/uc1701",
        "buzzer" => "sound/buzzer",
        "fixed-level" => "io/fixed-level",
        "filament-selector" => "filament/i8-selector",
        "fan" if sim.get("tach").is_some_and(|t| !t.is_null()) => "fan/fan-tach",
        "fan" => "fan/fan",
        "accelerometer" => match s("type") {
            "lis2dw" => "accel/lis2dw",
            "lsm6dso" => "accel/lsm6dso",
            _ => "accel/adxl345",
        },
        "io-expander" => "io/pcf8574",
        "tool-changer" => "toolchange/k3-changer",
        "x-stop" => "endstop/k3-x-stop",
        "eddy-coil" => "probe/k3-eddy",
        "mod-kit" => "mod/k1-cfs-kit",
        "box-coupling" => "filament/box-coupling",
        "attached-probe" => return Some(format!("probe/{}", if s("variant").is_empty() { s("kind") } else { s("variant") })),
        _ => return None,
    };
    Some(r.to_string())
}

/// What a part is fixed to (the shared notion of mount: frame, head, bed), where the description
/// says it.
fn mount_of(kind: &str, use_: &str, sim: &Map<String, Value>) -> Option<&'static str> {
    match kind {
        "accelerometer" => Some(match sim.get("feels").and_then(Value::as_str) {
            Some("y") => "bed",
            _ => "head",
        }),
        "probe" if use_ == "pad" => Some("frame"),
        "probe" | "attached-probe" | "nozzle-coil" | "eddy-coil" => Some("head"),
        "load-cell" => Some(if sim.get("x").and_then(Value::as_f64).unwrap_or(0.0) == 0.0 && sim.get("y").and_then(Value::as_f64).unwrap_or(0.0) == 0.0 { "head" } else { "bed" }),
        _ => None,
    }
}

struct Ids(Vec<String>);

impl Ids {
    fn take(&mut self, base: &str) -> String {
        let mut id = base.to_string();
        let mut n = 1;
        while self.0.contains(&id) {
            n += 1;
            id = format!("{base}_{n}");
        }
        self.0.push(id.clone());
        id
    }
}

fn singular(key: &str) -> String {
    match key {
        "accels" => "accel".into(),
        "gauges" => "gauge".into(),
        "leds" => "leds".into(),
        "i2c" => "pcf8574_".into(),
        "analog" => "park".into(),
        "probes" => "probe".into(),
        k => k.strip_suffix('s').unwrap_or(k).to_string(),
    }
}

/// The description -> a machine file. Everything of the description is kept: a key this program
/// does not know becomes a part of kind "unknown" (as it is), and a description whose keys come in
/// an order `compile` would not make gets that order written down ("sim_order").
pub fn from_description(d: &Value, cx: &Context) -> Result<Value> {
    let Some(desc) = d.as_object() else { bail!("the description is not an object") };
    if d["controllers"] == "absent" {
        let mut hw = model_only(&cx.model);
        hw["controllers"] = json!("absent");
        return Ok(hw);
    }
    let present: Vec<(String, String)> = d["mcus"].as_array().into_iter().flatten()
        .map(|m| (m["name"].as_str().unwrap_or("mcu").to_string(), m["family"].as_str().unwrap_or("").to_string())).collect();
    let chips = Chips { present };
    let mut hw = Map::new();
    hw.insert("format".into(), json!(FORMAT));
    if !cx.model_id().is_empty() {
        hw.insert("model".into(), json!(cx.model_id()));
    }
    hw.insert("title".into(), d["name"].clone());

    // kinematics and bed: the machine's figures
    let mut kin = Map::new();
    kin.insert("type".into(), d["kinematics"].clone());
    if d.get("corexy").is_some_and(|c| *c != json!(d["kinematics"] == "corexy")) {
        kin.insert("corexy".into(), d["corexy"].clone());
    }
    let mut bed = Map::new();
    for (key, section, name) in FIGURES {
        if let Some(v) = desc.get(*key) {
            let target = if *section == "kinematics" { &mut kin } else { &mut bed };
            target.insert((*name).into(), pins_to_refs(v, &chips));
        }
    }
    hw.insert("kinematics".into(), Value::Object(kin));
    hw.insert("bed".into(), Value::Object(bed));

    // boards, chips, links
    let mut boards = Vec::new();
    let mut links = Vec::new();
    let mut host_board = Map::new();
    host_board.insert("id".into(), json!("host"));
    host_board.insert("part".into(), json!(library::host_board_for(cx.model["pad"].as_str().unwrap_or(""), cx.model["variant"].as_str())));
    host_board.insert("host".into(), json!(true));
    let mut host_chips = Vec::new();
    if let Some(core) = desc.get("core") {
        let name = core["name"].as_str().unwrap_or("mcu");
        host_chips.push(json!({"id": name, "family": core["family"], "firmware": core["firmware"], "run": "emulated", "core": true}));
        links.push(link(name, &core["serial"]));
    }
    host_board.insert("chips".into(), Value::Array(host_chips));
    boards.push(Value::Object(host_board));
    for m in d["mcus"].as_array().into_iter().flatten() {
        let name = m["name"].as_str().unwrap_or("mcu");
        let mut c = Map::new();
        c.insert("id".into(), json!(name));
        c.insert("family".into(), m["family"].clone());
        if let Some(s) = m.get("stand_in") {
            c.insert("stand_in".into(), s.clone());
        }
        if let Some(s) = m.get("cfg_name") {
            c.insert("klipper".into(), s.clone());
        }
        if let Some(f) = m.get("firmware") {
            c.insert("firmware".into(), f.clone());
        }
        c.insert("run".into(), json!("emulated"));
        for (k, v) in m.as_object().into_iter().flatten() {
            if !["name", "family", "serial", "stand_in", "cfg_name", "firmware", "behind"].contains(&k.as_str()) {
                c.entry("extra").or_insert_with(|| json!({}))[k] = v.clone();
            }
        }
        let part = library::board_for(cx.model_id(), name);
        boards.push(json!({"id": board_id(name), "part": part, "chips": [Value::Object(c)]}));
        if m.get("serial").is_some() {
            links.push(link(name, &m["serial"]));
        }
        if let Some(text) = m["behind"].as_str() {
            match behind_file(&cx.model, text) {
                Some(f) => links.push(json!({"from": name, "via": "rs485", "to": "closed-loop boards", "data": f})),
                None => links.push(json!({"from": name, "via": "rs485", "to": "closed-loop boards", "text": text})),
            }
        }
    }
    for a in d["absent"].as_array().into_iter().flatten() {
        let cfg_name = a.as_str().unwrap_or("");
        let name = short_name(cfg_name);
        if desc.get("core").is_some_and(|c| c["name"] == name) {
            // the SoC's own core: on the host board, and "absent" as a chip of the printer's simulator
            if let Some(c) = boards[0]["chips"].as_array_mut().and_then(|c| c.iter_mut().find(|c| c["id"] == name)) {
                c["klipper"] = json!(cfg_name);
            }
            continue;
        }
        let part = library::board_for(cx.model_id(), name);
        boards.push(json!({"id": board_id(name), "part": part,
                           "chips": [{"id": name, "klipper": cfg_name, "run": "absent"}]}));
    }
    hw.insert("boards".into(), Value::Array(boards));
    hw.insert("links".into(), Value::Array(links));

    // the parts
    let mut ids = Ids(Vec::new());
    let mut parts: Vec<Value> = Vec::new();
    // drivers first, for the motors to name them
    let axis_names = ["stepper_x", "stepper_y", "stepper_z", "extruder"];
    let mut driver_ids: Vec<String> = Vec::new();
    let ndrivers = d["drivers"].as_array().map_or(0, Vec::len);
    for j in 0..ndrivers {
        let of_axis = d["axes"].as_array().into_iter().flatten().position(|a| a["driver"] == json!(j));
        let of_z = d["z_motors"].as_array().into_iter().flatten().position(|a| a["driver"] == json!(j));
        let of_head = d["docks"]["heads"].as_array().into_iter().flatten().position(|a| a["driver"] == json!(j));
        let base = match (of_axis, of_z, of_head) {
            (Some(i), _, _) => format!("{}_driver", axis_names.get(i).map(|s| s.to_string()).unwrap_or(format!("stepper{i}"))),
            (_, Some(i), _) => format!("z_motor{i}_driver"),
            (_, _, Some(i)) => format!("head{i}_driver"),
            _ => format!("driver{j}"),
        };
        driver_ids.push(ids.take(&base));
    }
    let kit_sensor = kit_sensor_pin(d, cx);
    let order: Vec<String> = desc.keys().cloned().collect();
    for (key, v) in desc {
        let key = key.as_str();
        if matches!(key, "name" | "kinematics" | "corexy" | "mcus" | "absent" | "core" | "guesses" | "heat")
            || FIGURES.iter().any(|(k, _, _)| *k == key) {
            continue;
        }
        if key == "cut_switch" || key == "cut_switch_high" {
            if key == "cut_switch" {
                let mut sim = Map::new();
                sim.insert("pin".into(), pins_to_refs(v, &chips));
                sim.insert("high".into(), desc.get("cut_switch_high").cloned().unwrap_or(Value::Null));
                let mut p = part_head(&mut ids, "cut_switch", "cutter-switch", "", None);
                if desc.contains_key("kit") {
                    p.insert("stage".into(), json!("kit"));
                }
                p.insert("sim".into(), Value::Object(sim));
                parts.push(Value::Object(p));
            }
            continue;
        }
        let Some(slot) = slot_of_key(key) else {
            let mut p = part_head(&mut ids, &format!("unknown_{key}"), "unknown", "", None);
            p.insert("key".into(), json!(key));
            p.insert("sim".into(), json!({"value": pins_to_refs(v, &chips)}));
            parts.push(Value::Object(p));
            continue;
        };
        let stage = ORDER.iter().filter(|(k, _)| *k == key).map(|(_, s)| *s).fold(Stage::Config, |a, s| if s > a { s } else { a });
        let stage = if key == "held_low" { Stage::Config } else { stage };
        let push = |parts: &mut Vec<Value>, ids: &mut Ids, base: String, item: &Value, map_key: Option<&str>, stage: Stage, idx: usize| {
            let (sim, whole) = match (item.as_object(), slot.shape) {
                (_, Shape::MapScalar) => {
                    let mut m = Map::new();
                    m.insert("pin".into(), pins_to_refs(item, &chips));
                    (m, false)
                }
                (Some(o), _) => (sim_of(o, &chips, &driver_ids), false),
                (None, _) => {
                    let mut m = Map::new();
                    m.insert("value".into(), pins_to_refs(item, &chips));
                    (m, true)
                }
            };
            let use_ = slot.use_;
            let id = if slot.kind == "stepper-driver" { driver_ids.get(idx).cloned().unwrap_or_else(|| ids.take(&base)) } else { ids.take(&base) };
            let mut p = Map::new();
            p.insert("id".into(), json!(id));
            p.insert("kind".into(), json!(slot.kind));
            if !use_.is_empty() {
                p.insert("use".into(), json!(use_));
            }
            if let Some(r) = part_ref(slot.kind, use_, &sim) {
                p.insert("part".into(), json!(r));
            }
            if slot.kind == "stepper" {
                p.insert("joint".into(), json!(["x", "y", "z", "e"].get(idx).copied().unwrap_or("other")));
            }
            if let Some(m) = mount_of(slot.kind, use_, &sim) {
                p.insert("mount".into(), json!(m));
            }
            if let Some(k) = map_key {
                p.insert("key".into(), json!(k));
            }
            if stage != Stage::Config {
                p.insert("stage".into(), json!(stage.name()));
            }
            if whole {
                p.insert("whole".into(), json!(true));
            }
            p.insert("sim".into(), Value::Object(sim));
            parts.push(Value::Object(p));
        };
        match slot.shape {
            Shape::One => push(&mut parts, &mut ids, key.to_string(), v, None, stage, 0),
            Shape::Many => {
                for (i, item) in v.as_array().into_iter().flatten().enumerate() {
                    let base = match key {
                        "axes" => axis_names.get(i).map(|s| s.to_string()).unwrap_or(format!("stepper{i}")),
                        "hotends" => format!("hotend{}", i + 1),
                        "thermistors" => item["name"].as_str().map(|n| format!("{n}_sensor")).unwrap_or(format!("thermistor{i}")),
                        "accels" => match item["feels"].as_str() {
                            Some("x") => "accel_x".into(),
                            Some("y") => "accel_y".into(),
                            _ => format!("accel{i}"),
                        },
                        "probes" => item["name"].as_str().map(str::to_string).unwrap_or(format!("probe{i}")),
                        _ => format!("{}{i}", singular(key)),
                    };
                    push(&mut parts, &mut ids, base, item, None, stage, i);
                }
                if v.as_array().is_some_and(Vec::is_empty) {
                    // an empty list the description has: kept as such
                    let mut p = part_head(&mut ids, &format!("no_{key}"), slot.kind, slot.use_, None);
                    p.remove("part");
                    p.insert("empty".into(), json!(true));
                    parts.push(Value::Object(p));
                }
            }
            Shape::MapScalar | Shape::MapObject => {
                let entries: Vec<(&String, &Value)> = v.as_object().into_iter().flatten().collect();
                for (i, (k, item)) in entries.iter().enumerate() {
                    // the K1 CFS kit's head sensor, added last to the switches held low by filament
                    let st = if key == "held_low" && i + 1 == entries.len() && kit_sensor.as_deref().is_some_and(|p| item.as_str() == Some(p)) { Stage::Kit } else { stage };
                    push(&mut parts, &mut ids, format!("{key}_{k}"), item, Some(k), st, i);
                }
                if entries.is_empty() {
                    let mut p = part_head(&mut ids, &format!("no_{key}"), slot.kind, slot.use_, None);
                    p.remove("part");
                    p.insert("empty".into(), json!(true));
                    parts.push(Value::Object(p));
                }
            }
        }
    }
    hw.insert("parts".into(), Value::Array(parts));
    hw.insert("toolheads".into(), toolheads(&hw));
    hw.insert("firmware_config".into(), json!({"printer.cfg": "manual"}));
    if let Some(g) = desc.get("guesses") {
        hw.insert("notes".into(), g.clone());
        hw.insert("notes_in_description".into(), json!(true));
    }
    if let Some(h) = desc.get("heat") {
        hw.insert("heat".into(), h.clone());
    }
    let mut hw = Value::Object(hw);
    // the order of the description's keys, where `compile` would not make it by itself
    let made = super::compile::printer_json(&hw)?;
    let made_order: Vec<String> = made.as_object().map(|o| o.keys().cloned().collect()).unwrap_or_default();
    if made_order != order {
        hw["sim_order"] = json!(order);
    }
    Ok(hw)
}

fn part_head(ids: &mut Ids, base: &str, kind: &str, use_: &str, part: Option<&str>) -> Map<String, Value> {
    let mut p = Map::new();
    p.insert("id".into(), json!(ids.take(base)));
    p.insert("kind".into(), json!(kind));
    if !use_.is_empty() {
        p.insert("use".into(), json!(use_));
    }
    if let Some(part) = part.map(str::to_string).or_else(|| part_ref(kind, use_, &Map::new())) {
        p.insert("part".into(), json!(part));
    }
    p
}

/// A chip's line to the SoC: its serial device as Klipper names it, and which line that is.
fn link(chip: &str, serial: &Value) -> Value {
    let s = serial.as_str().unwrap_or("");
    let via = if let Some(n) = s.strip_prefix("/dev/ttyS").filter(|n| n.parse::<u32>().is_ok()) {
        format!("uart{n}")
    } else if s.starts_with("/dev/ttyACM") || s.starts_with("/dev/serial/") || s.starts_with("/dev/ttyUSB") {
        "usb".to_string()
    } else {
        "none".to_string()
    };
    json!({"from": "host", "via": via, "to": chip, "serial": serial})
}

/// The K1 CFS kit's head sensor as the description writes it, where the kit is fitted.
fn kit_sensor_pin(d: &Value, cx: &Context) -> Option<String> {
    d.get("kit")?;
    let k = crate::hardware_mods::cfs_kit(&cx.model, &cx.settings)?;
    let s = &k["head"]["sensor"];
    let chip = s["chip"].as_str()?;
    let n = d["mcus"].as_array()?.iter().position(|m| m["name"] == chip || m["name"].as_str().map(|n| format!("{n}_mcu")).as_deref() == Some(chip))?;
    Some(format!("{n}:{}", s["pin"].as_str()?))
}

/// The tool heads: one for each hot end (the K3's four on its changer, the U1's four in their
/// docks with their offsets), informative in this phase.
fn toolheads(hw: &Map<String, Value>) -> Value {
    let parts = hw["parts"].as_array().cloned().unwrap_or_default();
    let mut out = Vec::new();
    let heads: Vec<Value> = parts.iter().find(|p| p["kind"] == "tool-docks").and_then(|p| p["sim"]["heads"].as_array().cloned()).unwrap_or_default();
    for p in parts.iter().filter(|p| p["kind"] == "heater" && p["use"] != "bed") {
        let n = out.len();
        let offset = heads.get(n).map(|h| h["offset"].clone()).unwrap_or(json!([0.0, 0.0, 0.0]));
        out.push(json!({"id": n, "heater": p["id"], "offset": offset}));
    }
    Value::Array(out)
}

/// Settings that say what hardware a printer has, into its machine file: the chips' run modes,
/// the host board's options, the filament units, where the simulated hardware is read from.
pub fn settings(hw: &mut Value, settings: &Value, model: &Value) {
    // (made anew each time: what the settings no longer say goes)
    if let Some(o) = hw.as_object_mut() {
        for k in ["units", "units_of_model", "sim_settings"] {
            o.remove(k);
        }
    }
    if let Some(b) = hw["boards"].as_array_mut().and_then(|b| b.iter_mut().find(|b| b["host"] == true)).and_then(Value::as_object_mut) {
        b.remove("options");
    }
    // per chip: emulated or simulated (simchips: chips=simulated, chip.NAME=simulated)
    for b in hw["boards"].as_array_mut().into_iter().flatten() {
        for c in b["chips"].as_array_mut().into_iter().flatten() {
            if c["run"] == "absent" || c["core"] == true {
                continue;
            }
            let name = c["id"].as_str().unwrap_or("").to_string();
            c["run"] = json!(crate::simchips::kind(settings, &name));
        }
    }
    let mut host = Map::new();
    for k in ["network", "wifi", "usb_hub", "screen", "rotate"] {
        if let Some(v) = settings.get(k) {
            host.insert(k.into(), v.clone());
        }
    }
    if let Some(b) = hw["boards"].as_array_mut().and_then(|b| b.iter_mut().find(|b| b["host"] == true)) {
        if !host.is_empty() {
            b["options"] = Value::Object(host);
        }
    }
    let mut units = Vec::new();
    for (k, v) in settings.as_object().into_iter().flatten() {
        let part = if k == "cfs" || k.starts_with("cfs_") {
            "unit/creality-cfs"
        } else if k.starts_with("feed_unit") {
            "unit/creality-feed-unit"
        } else if k == "belt_modules" {
            "unit/creality-belt-modules"
        } else {
            continue;
        };
        units.push(json!({"setting": k, "value": v, "part": part}));
    }
    if !units.is_empty() {
        hw["units"] = json!(units);
    }
    if model["cfs"].is_object() || model["feed_unit"].is_object() {
        hw["units_of_model"] = json!({"cfs": model["cfs"], "feed_unit": model["feed_unit"]});
        if hw["units_of_model"]["feed_unit"].is_null() {
            hw["units_of_model"].as_object_mut().unwrap().remove("feed_unit");
        }
        if hw["units_of_model"]["cfs"].is_null() {
            hw["units_of_model"].as_object_mut().unwrap().remove("cfs");
        }
    }
    hw["firmware_config"]["hardware_from"] = json!(if settings["hardware"] == "stock" { "stock" } else { "config" });
    let mut sim = Map::new();
    for k in ["fast_heat", "heat_scale", "lag_slow"] {
        if let Some(v) = settings.get(k) {
            sim.insert(k.into(), v.clone());
        }
    }
    if !sim.is_empty() {
        hw["sim_settings"] = Value::Object(sim);
    }
}

/// The printer's attachments (machine.json "attachments": adapters, units, probes, cameras), into
/// its machine file: each with its kind, its record as it is kept, and - for a probe - its pins
/// as the machine file's references.
pub fn attachments(hw: &mut Value, attachments: &Value) {
    if let Some(o) = hw.as_object_mut() {
        o.remove("attachments");
    }
    let chips: Vec<String> = hw["boards"].as_array().into_iter().flatten()
        .flat_map(|b| b["chips"].as_array().cloned().unwrap_or_default())
        .filter(|c| c["run"] != "absent" && c["core"] != true).filter_map(|c| c["id"].as_str().map(str::to_string)).collect();
    let mut out = Vec::new();
    for (key, kind) in [("adapters", "adapter"), ("units", "unit"), ("probes", "probe"), ("cameras", "camera")] {
        for a in attachments[key].as_array().into_iter().flatten() {
            let mut e = json!({"kind": kind, "record": a});
            if kind == "probe" {
                let refs: Vec<Value> = a["pins"].as_array().into_iter().flatten().filter_map(Value::as_str).map(|p| {
                    let w = p.trim_start_matches(['^', '!', '~']);
                    let (chip, pin) = w.rsplit_once(':').unwrap_or(("mcu", w));
                    let short = chip.strip_suffix("_mcu").unwrap_or(chip);
                    let short = if chips.iter().any(|c| c == short) { short } else { short_name(chip) };
                    json!(format!("{short}:{pin}"))
                }).collect();
                e["pins"] = json!(refs);
                e["mount"] = json!("head");
                e["pose"] = json!({"offset": [a["x_offset"].as_f64().unwrap_or(0.0), a["y_offset"].as_f64().unwrap_or(0.0)]});
            }
            if kind == "camera" {
                e["mount"] = json!(match a["on"].as_str() { Some("head") => "head", Some("bed") => "bed", _ => "frame" });
                e["pose"] = json!({"pos": a["pos"], "look": a["look"]});
            }
            out.push(e);
        }
    }
    if !out.is_empty() {
        hw["attachments"] = json!(out);
    }
}
