//! Machine file + parts library -> what runs: today's printer.json (byte for byte what cfg.rs and
//! `prepare` make: the gate of phase 1) and the emulators' topology as a structure (what
//! runner.rs starts: one emulator per chip with its machine options, its line to the SoC).

use super::{library, slot_of_part, split_ref, is_port_pin, Shape, Stage, FIGURES, ORDER, SLOTS};
use anyhow::{anyhow, bail, Result};
use serde_json::{json, Map, Value};

/// A chip of the machine file, as the description numbers it.
struct Chip {
    id: String,
    n: usize,
    family: String,
    /// the library board it sits on
    board: Option<String>,
}

/// The chips in the description's order (the boards' order, then each board's chips), without
/// those left out ("run": "absent") and the SoC's own core.
fn present_chips(hw: &Value) -> Vec<Chip> {
    let mut out = Vec::new();
    for b in hw["boards"].as_array().into_iter().flatten() {
        for c in b["chips"].as_array().into_iter().flatten() {
            if c["run"] == "absent" || c["core"] == true {
                continue;
            }
            out.push(Chip { id: c["id"].as_str().unwrap_or("").to_string(), n: out.len(), family: c["family"].as_str().unwrap_or("").to_string(),
                            board: b["part"].as_str().map(str::to_string) });
        }
    }
    out
}

struct Refs<'a> {
    chips: Vec<Chip>,
    drivers: Vec<&'a str>,
}

impl Refs<'_> {
    fn chip(&self, id: &str) -> Option<&Chip> {
        self.chips.iter().find(|c| c.id == id)
    }

    /// "chip:PIN" or "chip:LABEL" -> (the chip, its pin); None for a string that is not one.
    fn pin(&self, s: &str) -> Option<Result<(&Chip, String)>> {
        let (chip, rest) = split_ref(s)?;
        let c = self.chip(chip)?;
        if is_port_pin(rest) {
            return Some(Ok((c, rest.to_string())));
        }
        Some(match c.board.as_deref().and_then(|b| library::label_pin(b, chip, rest)) {
            Some(p) => Ok((c, p)),
            None => Err(anyhow!("\"{s}\": the board of chip \"{chip}\" has no pin or connector \"{rest}\"")),
        })
    }

    /// The machine file's form of a value -> the description's ("chip:PA5" -> "0:PA5").
    fn value(&self, v: &Value) -> Result<Value> {
        Ok(match v {
            Value::String(s) => match self.pin(s) {
                Some(r) => {
                    let (c, p) = r?;
                    json!(format!("{}:{p}", c.n))
                }
                None => v.clone(),
            },
            Value::Array(a) => Value::Array(a.iter().map(|x| self.value(x)).collect::<Result<_>>()?),
            Value::Object(o) => Value::Object(o.iter().map(|(k, x)| Ok((k.clone(), self.value(x)?))).collect::<Result<_>>()?),
            _ => v.clone(),
        })
    }

    /// A part's "sim" -> the description's object: references to pins, analogue inputs and
    /// drivers back to numbers.
    fn sim(&self, sim: &Map<String, Value>, kind: &str) -> Result<Map<String, Value>> {
        let mut out = Map::new();
        for (k, v) in sim {
            match (k.as_str(), v) {
                ("adc" | "analog_in", Value::String(s)) if split_ref(s).is_some() => {
                    let (c, pin) = self.pin(s).ok_or_else(|| anyhow!("\"{s}\": no such chip"))??;
                    let ch = library::adc_channel(&c.family, &pin).ok_or_else(|| anyhow!("\"{s}\": {} has no analogue input on {pin}", c.family))?;
                    let (a, b) = if k == "adc" { ("adc_mcu", "adc_channel") } else { ("mcu", "channel") };
                    out.insert(a.into(), json!(c.n));
                    out.insert(b.into(), json!(ch));
                }
                ("driver", Value::Null) if matches!(kind, "stepper" | "z-motor" | "tool-docks") => {
                    out.insert(k.clone(), json!(-1));
                }
                ("driver", Value::String(id)) if matches!(kind, "stepper" | "z-motor" | "tool-docks") => {
                    let n = self.drivers.iter().position(|d| d == id).ok_or_else(|| anyhow!("driver \"{id}\": no stepper driver of that id"))?;
                    out.insert(k.clone(), json!(n));
                }
                ("heads", Value::Array(a)) if kind == "tool-docks" => {
                    let heads: Result<Vec<Value>> = a.iter().map(|h| match h.as_object() {
                        Some(o) => Ok(Value::Object(self.sim(o, kind)?)),
                        None => self.value(h),
                    }).collect();
                    out.insert(k.clone(), Value::Array(heads?));
                }
                _ => {
                    out.insert(k.clone(), self.value(v)?);
                }
            }
        }
        Ok(out)
    }
}

fn stage_of(p: &Value) -> Stage {
    Stage::of(p["stage"].as_str().unwrap_or("config"))
}

fn parts(hw: &Value) -> Vec<&Value> {
    hw["parts"].as_array().into_iter().flatten().collect()
}

/// The machine file -> printer.json, with everything (cfg.rs's part, the fitted mods', what
/// `prepare` adds from the settings, the run's attached probes) as far as the machine file has it.
pub fn printer_json(hw: &Value) -> Result<Value> {
    printer_json_upto(hw, Stage::Run)
}

/// As `printer_json`, with only what is made up to that stage: Stage::Config is what cfg.rs
/// makes of printer.cfg (and `prepare` of the model's board: the boards behind a chip).
pub fn printer_json_upto(hw: &Value, last: Stage) -> Result<Value> {
    if hw["format"].as_u64() != Some(super::FORMAT) {
        bail!("machine file format {}: this program reads format {}", hw["format"], super::FORMAT);
    }
    if hw["controllers"] == "absent" {
        return Ok(json!({"mcus": [], "controllers": "absent"}));
    }
    let chips = present_chips(hw);
    if chips.is_empty() && hw["boards"].as_array().is_none_or(|b| b.iter().all(|b| b["chips"].as_array().is_none_or(Vec::is_empty))) {
        bail!("the machine file has no chips: nothing to describe");
    }
    let all = parts(hw);
    let drivers: Vec<&str> = all.iter().filter(|p| p["kind"] == "stepper-driver").filter_map(|p| p["id"].as_str()).collect();
    let refs = Refs { chips, drivers };
    let mut out = Map::new();
    let wanted = |p: &&&Value| stage_of(p) <= last;
    for (key, stage) in ORDER {
        if *stage > last {
            continue;
        }
        let v = match *key {
            "name" => Some(hw["title"].clone()),
            "kinematics" => Some(hw["kinematics"]["type"].clone()),
            "corexy" => Some(hw["kinematics"].get("corexy").cloned().unwrap_or(json!(hw["kinematics"]["type"] == "corexy"))),
            "mcus" => Some(mcus(hw, &refs)?),
            "absent" => Some(absent(hw)),
            "core" => core(hw),
            "guesses" => (hw["notes_in_description"] == true).then(|| hw["notes"].clone()),
            "heat" => hw.get("heat").cloned(),
            "cut_switch" | "cut_switch_high" => {
                let p = all.iter().filter(wanted).find(|p| p["kind"] == "cutter-switch" && stage_of(p) == *stage);
                match p {
                    Some(p) => Some(refs.value(&p["sim"][if *key == "cut_switch" { "pin" } else { "high" }])?),
                    None => None,
                }
            }
            k => match FIGURES.iter().find(|(f, _, _)| *f == k) {
                Some((_, section, name)) => hw[*section].get(*name).map(|v| refs.value(v)).transpose()?,
                None => slot_value(k, *stage, &all, &refs, last)?,
            },
        };
        let Some(v) = v else { continue };
        match (out.get_mut(*key), &v) {
            // a later stage adds to a map an earlier one made (the kit's head sensor to "held_low")
            (Some(Value::Object(have)), Value::Object(more)) if *key == "held_low" => {
                for (k, x) in more {
                    have.insert(k.clone(), x.clone());
                }
            }
            (Some(have), _) => *have = v,
            (None, _) => {
                out.insert((*key).to_string(), v);
            }
        }
    }
    // keys this program does not know, as they were
    for p in all.iter().filter(wanted).filter(|p| p["kind"] == "unknown") {
        let key = p["key"].as_str().ok_or_else(|| anyhow!("part \"{}\": an unknown key without its name", p["id"]))?;
        out.insert(key.to_string(), refs.value(&p["sim"]["value"])?);
    }
    if let Some(order) = hw["sim_order"].as_array() {
        let mut sorted = Map::new();
        for k in order.iter().filter_map(Value::as_str) {
            if let Some(v) = out.shift_remove(k) {
                sorted.insert(k.to_string(), v);
            }
        }
        sorted.extend(out);
        out = sorted;
    }
    Ok(Value::Object(out))
}

/// The value the parts of a slot make for a key at a stage.
fn slot_value(key: &str, stage: Stage, all: &[&Value], refs: &Refs, last: Stage) -> Result<Option<Value>> {
    let Some(slot) = SLOTS.iter().find(|s| s.key == key) else { return Ok(None) };
    let mine: Vec<&&Value> = all.iter().filter(|p| {
        stage_of(p) == stage && stage_of(p) <= last
            && slot_of_part(p["kind"].as_str().unwrap_or(""), p["use"].as_str().unwrap_or("")).is_some_and(|s| s.key == slot.key)
    }).collect();
    if mine.is_empty() {
        return Ok(None);
    }
    let sim = |p: &Value| -> Result<Value> {
        if p["whole"] == true {
            return refs.value(&p["sim"]["value"]);
        }
        let empty = Map::new();
        Ok(Value::Object(refs.sim(p["sim"].as_object().unwrap_or(&empty), p["kind"].as_str().unwrap_or(""))?))
    };
    Ok(Some(match slot.shape {
        Shape::One => sim(mine[0])?,
        Shape::Many => Value::Array(mine.iter().filter(|p| p["empty"] != true).map(|p| sim(p)).collect::<Result<_>>()?),
        Shape::MapScalar => {
            let mut m = Map::new();
            for p in mine.iter().filter(|p| p["empty"] != true) {
                m.insert(p["key"].as_str().unwrap_or("").to_string(), refs.value(&p["sim"]["pin"])?);
            }
            Value::Object(m)
        }
        Shape::MapObject => {
            let mut m = Map::new();
            for p in mine.iter().filter(|p| p["empty"] != true) {
                m.insert(p["key"].as_str().unwrap_or("").to_string(), sim(p)?);
            }
            Value::Object(m)
        }
    }))
}

/// A chip's link to the SoC (its serial device as Klipper names it).
fn serial_of(hw: &Value, chip: &str) -> Value {
    hw["links"].as_array().into_iter().flatten().find(|l| l["to"] == chip && l["via"] != "rs485").map(|l| l["serial"].clone()).unwrap_or(Value::Null)
}

fn mcus(hw: &Value, refs: &Refs) -> Result<Value> {
    let mut out = Vec::new();
    for b in hw["boards"].as_array().into_iter().flatten() {
        for c in b["chips"].as_array().into_iter().flatten() {
            if c["run"] == "absent" || c["core"] == true {
                continue;
            }
            let id = c["id"].as_str().unwrap_or("");
            let mut m = Map::new();
            m.insert("name".into(), json!(id));
            m.insert("family".into(), c["family"].clone());
            m.insert("serial".into(), serial_of(hw, id));
            if let Some(s) = c.get("stand_in") {
                m.insert("stand_in".into(), s.clone());
                if let Some(k) = c.get("klipper") {
                    m.insert("cfg_name".into(), k.clone());
                }
            }
            if let Some(f) = c.get("firmware") {
                m.insert("firmware".into(), f.clone());
            }
            for (k, v) in c["extra"].as_object().into_iter().flatten() {
                m.insert(k.clone(), refs.value(v)?);
            }
            if let Some(l) = hw["links"].as_array().into_iter().flatten().find(|l| l["from"] == id && l["via"] == "rs485") {
                let text = match l["data"].as_str() {
                    Some(f) => crate::board::data_file(f).ok_or_else(|| anyhow!("the boards behind chip \"{id}\": no data file \"{f}\""))?.to_string(),
                    None => l["text"].as_str().unwrap_or("").to_string(),
                };
                m.insert("behind".into(), json!(text));
            }
            out.push(Value::Object(m));
        }
    }
    Ok(Value::Array(out))
}

fn absent(hw: &Value) -> Value {
    let mut out = Vec::new();
    for b in hw["boards"].as_array().into_iter().flatten() {
        for c in b["chips"].as_array().into_iter().flatten() {
            if c["run"] == "absent" || (c["core"] == true && c.get("klipper").is_some()) {
                out.push(c.get("klipper").cloned().unwrap_or(c["id"].clone()));
            }
        }
    }
    Value::Array(out)
}

fn core(hw: &Value) -> Option<Value> {
    let c = hw["boards"].as_array()?.iter().flat_map(|b| b["chips"].as_array().cloned().unwrap_or_default()).find(|c| c["core"] == true)?;
    let id = c["id"].as_str()?;
    Some(json!({"name": id, "family": c["family"], "serial": serial_of(hw, id), "firmware": c["firmware"]}))
}

/// The emulators a machine file makes (today's runner.rs, as a structure): the SoC board's, and
/// one for each chip - its program, its machine and options, the firmware it runs (none for a
/// simulated chip: its dictionary only), its line to the SoC.
pub fn topology(hw: &Value) -> Result<Value> {
    let model = hw["model"].as_str().and_then(crate::machine::model).unwrap_or(Value::Null);
    let board = crate::board::Board::of_model(&model);
    let mut soc = json!({"board": model["pad"], "variant": model["variant"]});
    if let Some(b) = &board {
        soc["emulator"] = json!(b.emulator());
        soc["machine"] = json!(b.machine());
    }
    let host_options = hw["boards"].as_array().into_iter().flatten().find(|b| b["host"] == true).map(|b| b["options"].clone()).unwrap_or(Value::Null);
    if !host_options.is_null() {
        soc["options"] = host_options;
    }
    let mut chips = Vec::new();
    let mut n = 0;
    for b in hw["boards"].as_array().into_iter().flatten() {
        for c in b["chips"].as_array().into_iter().flatten() {
            if c["run"] == "absent" || c["core"] == true {
                continue;
            }
            let id = c["id"].as_str().unwrap_or("");
            let serial = serial_of(hw, id);
            let s = serial.as_str().unwrap_or("");
            let line = if let Some(u) = s.strip_prefix("/dev/ttyS").and_then(|u| u.parse::<u32>().ok()) { json!({"uart": u}) } else { json!({"usb": s}) };
            let simulated = c["run"] == "simulated";
            let mut options = format!("desc=printer.json,chip={n},world=world");
            if board.as_ref().is_some_and(|b| b.chips_bootloader()) {
                options.push_str(",bootloader=on");
            }
            if board.as_ref().is_some_and(|b| b.chips_line_rate()) {
                options.push_str(",line-rate=on");
            }
            let fw = c["firmware"].as_str().unwrap_or("");
            let mut e = json!({"n": n, "name": id, "emulator": "qemu-system-arm", "machine": "printer-boards", "options": options,
                               "run": c["run"], "line": line});
            if simulated {
                e["dictionary"] = json!(format!("fw/{fw}"));
            } else {
                e["kernel"] = json!(format!("fw/{fw}"));
            }
            if let Some(a) = c["stand_in"]["as"].as_str() {
                e["stand_in_as"] = json!(a);
            }
            if board.as_ref().is_some_and(|b| b.chips_writable()) && c.get("stand_in").is_none() {
                e["takes_programs"] = json!(true);
            }
            chips.push(e);
            n += 1;
        }
    }
    let mut out = json!({"soc": soc, "chips": chips});
    if let Some(c) = core(hw) {
        out["core"] = json!({"name": c["name"], "emulator": "qemu-system-riscv64", "machine": "t113-c906", "kernel": format!("fw/{}", c["firmware"].as_str().unwrap_or("")),
                             "line": {"uart": c["serial"].as_str().and_then(|s| s.strip_prefix("/dev/ttyS")).and_then(|u| u.parse::<u32>().ok())}});
    }
    if let Some(u) = hw.get("units") {
        out["units"] = u.clone();
    }
    if let Some(a) = hw.get("attachments") {
        out["attachments"] = json!(a.as_array().into_iter().flatten().map(|a| json!({"kind": a["kind"], "type": a["record"]["type"], "name": a["record"]["name"]})).collect::<Vec<_>>());
    }
    Ok(out)
}
