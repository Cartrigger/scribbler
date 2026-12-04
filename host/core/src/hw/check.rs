//! Validation of a machine file (`scribbler hw ID check`): the schema (parts/README.md, "the
//! machine file") and what the library says. Levels as the design has them: an error only for
//! what cannot run, a warning for what runs but differs from the parts or the firmware, info for
//! consequences. Never blocks a prototype that can run.

use super::{compile, kinds, library, split_ref, is_port_pin, FORMAT};
use serde_json::{json, Value};
use std::collections::HashMap;

#[derive(Debug, Clone, PartialEq)]
pub struct Issue {
    pub level: &'static str,
    pub at: String,
    pub what: String,
}

impl Issue {
    pub fn json(&self) -> Value {
        json!({"level": self.level, "at": self.at, "what": self.what})
    }
}

fn issue(out: &mut Vec<Issue>, level: &'static str, at: impl Into<String>, what: impl Into<String>) {
    out.push(Issue { level, at: at.into(), what: what.into() });
}

/// Every reference "chip:PIN" in a value, with where it is.
fn refs<'a>(v: &'a Value, at: String, out: &mut Vec<(String, &'a str)>) {
    match v {
        Value::String(s) if split_ref(s).is_some() => out.push((at, s)),
        Value::Array(a) => a.iter().enumerate().for_each(|(i, x)| refs(x, format!("{at}[{i}]"), out)),
        Value::Object(o) => o.iter().for_each(|(k, x)| refs(x, format!("{at}.{k}"), out)),
        _ => {}
    }
}

pub fn check(hw: &Value) -> Vec<Issue> {
    let mut out = Vec::new();
    if hw["format"].as_u64() != Some(FORMAT) {
        issue(&mut out, "error", "format", format!("format {} (this program reads {FORMAT})", hw["format"]));
        return out;
    }
    for key in ["kinematics", "bed", "boards", "links", "parts", "firmware_config"] {
        if hw.get(key).is_none() {
            issue(&mut out, "error", key, "missing");
        }
    }
    match hw["kinematics"]["type"].as_str() {
        Some("cartesian" | "corexy") => {}
        Some(k @ ("corexz" | "delta" | "hybrid_corexy" | "idex")) => issue(&mut out, "error", "kinematics.type", format!("\"{k}\": the simulator moves cartesian and corexy machines only (phase 6)")),
        other => issue(&mut out, "error", "kinematics.type", format!("{other:?} is not a kinematics")),
    }
    // boards and chips
    let mut chips: HashMap<String, (String, bool)> = HashMap::new();
    let mut board_ids = Vec::new();
    for (i, b) in hw["boards"].as_array().into_iter().flatten().enumerate() {
        let at = format!("boards[{i}]");
        let id = b["id"].as_str().unwrap_or("");
        if id.is_empty() || board_ids.contains(&id) {
            issue(&mut out, "error", &at, format!("board id {:?} missing or used twice", b["id"]));
        }
        board_ids.push(id);
        match b["part"].as_str() {
            Some(p) if library::board(p).is_none() => issue(&mut out, "error", &at, format!("board part \"{p}\" is not in the library")),
            None if b["host"] != true => issue(&mut out, "info", &at, "no board part: its pins are not checked against a board"),
            _ => {}
        }
        for c in b["chips"].as_array().into_iter().flatten() {
            let cid = c["id"].as_str().unwrap_or("");
            let fam = c["family"].as_str().unwrap_or("");
            if chips.contains_key(cid) {
                issue(&mut out, "error", &at, format!("chip id \"{cid}\" used twice"));
            }
            let fitted = c["run"] != "absent";
            if fitted && library::chip(fam).is_none() {
                issue(&mut out, "error", &at, format!("chip \"{cid}\": family \"{fam}\" is not in the library"));
            }
            match c["run"].as_str() {
                Some("emulated" | "absent") => {}
                Some("simulated") if library::chip(fam).is_some_and(|f| f["simulated"] == true) => {}
                Some("simulated") => issue(&mut out, "error", &at, format!("chip \"{cid}\": no simulated engine for a {fam}")),
                other => issue(&mut out, "error", &at, format!("chip \"{cid}\": run {other:?} (emulated, simulated or absent)")),
            }
            if let Some(bf) = b["part"].as_str().and_then(library::board) {
                let on_board = bf["chips"].as_array().into_iter().flatten().any(|x| x["family"] == fam);
                if fitted && !on_board && b["host"] != true {
                    issue(&mut out, "warning", &at, format!("chip \"{cid}\" ({fam}) is not one the board {} has", bf["id"]));
                }
            }
            chips.insert(cid.to_string(), (fam.to_string(), fitted && c["core"] != true));
        }
    }
    // links: every fitted chip needs a way to the SoC
    for (cid, (_, fitted)) in &chips {
        if *fitted && !hw["links"].as_array().into_iter().flatten().any(|l| l["to"] == cid.as_str() && l["via"] != "rs485") {
            issue(&mut out, "error", "links", format!("chip \"{cid}\" has no line to the SoC"));
        }
    }
    for (i, l) in hw["links"].as_array().into_iter().flatten().enumerate() {
        if let Some(f) = l["data"].as_str() {
            if crate::board::data_file(f).is_none() {
                issue(&mut out, "error", format!("links[{i}]"), format!("data file \"{f}\" is not one of boards.json's"));
            }
        }
    }
    // parts
    let known = kinds();
    let mut ids: Vec<&str> = Vec::new();
    let mut pins_used: HashMap<String, Vec<String>> = HashMap::new();
    let drivers: Vec<&str> = hw["parts"].as_array().into_iter().flatten().filter(|p| p["kind"] == "stepper-driver").filter_map(|p| p["id"].as_str()).collect();
    for (i, p) in hw["parts"].as_array().into_iter().flatten().enumerate() {
        let id = p["id"].as_str().unwrap_or("");
        let at = format!("parts.{}", if id.is_empty() { i.to_string() } else { id.to_string() });
        if id.is_empty() || ids.contains(&id) {
            issue(&mut out, "error", &at, format!("part id {:?} missing or used twice", p["id"]));
        }
        ids.push(id);
        let kind = p["kind"].as_str().unwrap_or("");
        if !known.contains(&kind) {
            issue(&mut out, "error", &at, format!("kind \"{kind}\" is not a part kind ({})", known.join(", ")));
        }
        if kind == "unknown" {
            issue(&mut out, "info", &at, format!("\"{}\" of the description is kept as it is: this program does not know what it is", p["key"].as_str().unwrap_or("")));
        }
        let dev = p["part"].as_str().map(|r| (r, library::device(r)));
        match dev {
            Some((r, None)) => issue(&mut out, "error", &at, format!("part \"{r}\" is not in the library")),
            Some((r, Some(d))) if !d["machine_kinds"].as_array().is_some_and(|k| k.iter().any(|k| k == kind)) => {
                issue(&mut out, "warning", &at, format!("part \"{r}\" is not a {kind}"))
            }
            _ => {}
        }
        if p.get("sim").is_none() && p["empty"] != true {
            issue(&mut out, "error", &at, "no \"sim\"");
        }
        let mut found = Vec::new();
        refs(&p["sim"], at.clone(), &mut found);
        for (where_, r) in found {
            let (chip, pin) = split_ref(r).unwrap();
            let Some((fam, fitted)) = chips.get(chip) else {
                // not a chip of this printer: a value that only looks like one
                continue;
            };
            if !fitted {
                issue(&mut out, "error", &where_, format!("\"{r}\": chip \"{chip}\" is not fitted"));
                continue;
            }
            let pin = if is_port_pin(pin) {
                pin.to_string()
            } else {
                let board = hw["boards"].as_array().into_iter().flatten()
                    .find(|b| b["chips"].as_array().into_iter().flatten().any(|c| c["id"] == chip)).and_then(|b| b["part"].as_str());
                match board.and_then(|b| library::label_pin(b, chip, pin)) {
                    Some(p) => p,
                    None => {
                        issue(&mut out, "error", &where_, format!("\"{r}\": no pin or connector \"{pin}\" on chip {chip}'s board"));
                        continue;
                    }
                }
            };
            if !library::chip_has_pin(fam, &pin) {
                issue(&mut out, "error", &where_, format!("\"{r}\": a {fam} has no pin {pin}"));
            }
            let key = where_.rsplit('.').next().unwrap_or("");
            if (key == "adc" || key == "analog_in") && library::adc_channel(fam, &pin).is_none() {
                issue(&mut out, "error", &where_, format!("\"{r}\": {pin} is not an analogue input of a {fam}"));
            }
            pins_used.entry(format!("{chip}:{pin}")).or_default().push(id.to_string());
        }
        if matches!(kind, "stepper" | "z-motor") {
            if let Some(d) = p["sim"]["driver"].as_str() {
                if !drivers.contains(&d) {
                    issue(&mut out, "error", &at, format!("driver \"{d}\": no stepper driver of that id"));
                }
            }
        }
    }
    let mut shared: Vec<(&String, &Vec<String>)> = pins_used.iter().filter(|(_, by)| {
        let mut u = (*by).clone();
        u.dedup();
        u.len() > 1
    }).collect();
    shared.sort();
    for (pin, by) in shared {
        let mut u = by.clone();
        u.dedup();
        issue(&mut out, "warning", pin.as_str(), format!("used by {}: shared on purpose (a test trace, a stall line), or two parts on one pin", u.join(", ")));
    }
    // and it compiles
    if !out.iter().any(|i| i.level == "error") {
        if let Err(e) = compile::printer_json(hw) {
            issue(&mut out, "error", "compile", format!("{e:#}"));
        }
    }
    out
}
