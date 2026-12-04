//! Bed probes a person fits to a printer (`scribbler attach ID bltouch|crtouch|inductive|tap`):
//! the attachment class "probe". The probe is put on the simulated machine's tool head - beside
//! the nozzle by its x/y offset - and wired to two pins (a servo probe: control and signal) or
//! one (a switch) of one of the printer's chips; the simulator (qemu/hw/arm/probe_attached.c.inc)
//! then makes it feel the simulated bed under it. What Klipper is told is the user's: `attach ID`
//! shows the printer.cfg lines that go with it.
//!
//! Kept in machine.json "attachments": {"probes": [...]}, beside the adapters and units; put into
//! the run's description (run/printer.json "probes") at each start, so a probe is fitted, or
//! taken off, while the printer is off - as one does on a real one.
//!
//! One probe at a time unless asked: attaching a probe to a printer that has one attached is
//! refused, naming it, unless `replace` (the old one comes off) or `also` (a second probe, as for
//! a scanning probe beside a Z switch). A printer's built-in probe (the K1 family's load cells,
//! the KE's CR-Touch, the U1's nozzle coils) is never taken off by an attachment: which probe
//! Klipper uses is its configuration's business; `attach ID` says what to change. A port that a
//! built-in probe is plugged into (the KE's CR-Touch socket) can be named (`on=crtouch-port`):
//! the built-in probe is then unplugged from it, and plugged back when the attached probe goes.

use crate::machine::Machine;
use anyhow::{anyhow, bail, Result};
use serde_json::{json, Value};

/// At most this many attached probes (the simulator's NAPROBE).
pub const MAX: usize = 2;

pub fn catalogue() -> Value {
    crate::attach::catalogue()["probes"].clone()
}

/// Is this word a probe's type (built or only designed)?
pub fn is_probe(what: &str) -> bool {
    catalogue()["types"][what].is_object()
}

pub fn stored(m: &Machine) -> Vec<Value> {
    m.meta["attachments"]["probes"].as_array().cloned().unwrap_or_default()
}

fn text<'a>(v: &'a Value, key: &str) -> &'a str {
    v[key].as_str().unwrap_or("")
}

fn num(v: &Value, key: &str, otherwise: f64) -> f64 {
    v[key].as_f64().unwrap_or(otherwise)
}

/// The named ports of this printer's model: {"name": {...}}.
fn ports(m: &Machine) -> Vec<(String, Value)> {
    let model = m.model();
    let id = text(&model, "id").to_string();
    catalogue()["ports"].as_object().into_iter().flatten()
        .filter(|(_, p)| p["models"].as_array().is_some_and(|l| l.iter().any(|x| x == id.as_str())))
        .map(|(k, p)| (k.clone(), p.clone())).collect()
}

/// A pin as printer.cfg names it ("PC13", "nozzle_mcu:PA8", "nozzle:PA8") -> the description's "N:PA8".
fn desc_pin(desc: &Value, word: &str) -> Result<String> {
    let w = word.trim_start_matches(['^', '!', '~']);
    let (chip, pin) = match w.rsplit_once(':') {
        Some((c, p)) => (c.trim(), p.trim()),
        None => ("mcu", w.trim()),
    };
    let names: Vec<String> = desc["mcus"].as_array().into_iter().flatten().map(|c| text(c, "name").to_string()).collect();
    let short = chip.strip_suffix("_mcu").unwrap_or(chip);
    let n = names.iter().position(|c| c == chip || c == short)
        .ok_or_else(|| anyhow!("\"{word}\": this printer's chips are {}", names.iter().map(|c| if c == "mcu" { "mcu".to_string() } else { format!("{c}_mcu") }).collect::<Vec<_>>().join(", ")))?;
    let b = pin.as_bytes();
    let ok = b.len() >= 3 && b[0] == b'P' && b[1].is_ascii_uppercase() && pin[2..].parse::<u8>().is_ok_and(|x| x < 16);
    if !ok {
        bail!("\"{word}\" is not a pin (PC13, nozzle_mcu:PA8)");
    }
    Ok(format!("{n}:{pin}"))
}

/// The description's "N:PA8" as printer.cfg names it.
fn cfg_pin(desc: &Value, pin: &str) -> String {
    let (n, p) = pin.split_once(':').unwrap_or(("0", pin));
    let name = desc["mcus"][n.parse::<usize>().unwrap_or(0)]["name"].as_str().unwrap_or("mcu");
    if name == "mcu" { p.to_string() } else { format!("{name}_mcu:{p}") }
}

/// Is the pin taken by something the description names (other than what `ignore` lists)?
fn used(desc: &Value, pin: &str, ignore: &[&str]) -> bool {
    fn walk(v: &Value, pin: &str, ignore: &[&str], key: &str) -> bool {
        match v {
            Value::String(s) => s == pin && !ignore.contains(&key),
            Value::Array(a) => a.iter().any(|x| walk(x, pin, ignore, key)),
            Value::Object(o) => o.iter().any(|(k, x)| k != "probes" && walk(x, pin, ignore, if ignore.contains(&k.as_str()) { k } else { key })),
            _ => false,
        }
    }
    walk(desc, pin, ignore, "")
}

/// The printer's own probes, from its description: [(what, its Klipper section)].
pub fn built_in(m: &Machine) -> Vec<(String, String)> {
    let d = m.desc();
    let mut out = Vec::new();
    if d["touch"].is_object() {
        out.push((format!("CR-Touch (control {}, signal {})", cfg_pin(&d, text(&d["touch"], "control")), cfg_pin(&d, text(&d["touch"], "signal"))), "[bltouch]".to_string()));
    }
    if d["gauges"].as_array().is_some_and(|g| g.len() > 1) {
        out.push(("strain gauges under the bed (load cells)".to_string(), "[prtouch_v2]; under SimpleAF [load_cell_probe]".to_string()));
    } else if d["gauges"].as_array().is_some_and(|g| g.len() == 1) {
        out.push(("a strain gauge at the nozzle".to_string(), "Creality's [prtouch_v2] / [prtouch_v3]".to_string()));
    }
    if d["probe"]["pin"].is_string() {
        out.push((format!("a switch probe on {}", cfg_pin(&d, text(&d["probe"], "pin"))), "[probe]".to_string()));
    }
    if d["coils"].as_array().is_some_and(|c| !c.is_empty()) {
        out.push(("a coil around each nozzle".to_string(), "Snapmaker's [probe_inductance_coil]".to_string()));
    }
    out
}

fn name_ok(name: &str, taken: &dyn Fn(&str) -> bool) -> Result<()> {
    let b = name.as_bytes();
    if b.is_empty() || b.len() > 16 || !b[0].is_ascii_lowercase() || !b.iter().all(|c| c.is_ascii_lowercase() || c.is_ascii_digit() || *c == b'-') {
        bail!("name: a lower-case letter, then letters, digits and '-', 16 at most: not \"{name}\"");
    }
    if taken(name) {
        bail!("there is a \"{name}\" already");
    }
    Ok(())
}

/// Attaches a probe by the command line's words: on=PORT|PIN[,PIN] x_offset= y_offset= z= spread= drift= name= replace also.
pub fn attach(m: &mut Machine, what: &str, words: &[&str], say: &dyn Fn(&str)) -> Result<Value> {
    let cat = catalogue();
    let t = cat["types"][what].clone();
    if let Some(why) = t["not_built"].as_str() {
        bail!("{} cannot be attached yet: {why}", text(&t, "name"));
    }
    let option = |key: &str| words.iter().find_map(|a| a.strip_prefix(key).and_then(|v| v.strip_prefix('=')));
    const KNOWN: &[&str] = &["on", "x_offset", "y_offset", "z", "spread", "drift", "name"];
    for w in words {
        if !matches!(*w, "replace" | "also") && !KNOWN.iter().any(|k| w.starts_with(&format!("{k}="))) {
            bail!("\"{w}\"? a probe takes on=PORT|PIN[,PIN] x_offset= y_offset= z= spread= drift= name= and replace or also");
        }
    }
    let (replace, also) = (words.contains(&"replace"), words.contains(&"also"));
    if replace && also {
        bail!("replace or also, not both");
    }
    let mut probes = stored(m);
    if !probes.is_empty() && !replace && !also {
        let have: Vec<String> = probes.iter().map(|p| format!("{} ({})", text(p, "name"), text(p, "type"))).collect();
        bail!("this printer has a probe attached already: {}. Either `scribbler detach {} {}` first, or `replace` to swap it for the {} in one step, \
               or `also` to fit a second probe beside it (a scanning probe and a Z switch, say)", have.join(", "), m.id, text(&probes[0], "name"), text(&t, "name"));
    }
    if replace {
        for p in probes.drain(..) {
            say(&format!("{} ({}) comes off", text(&p, "name"), text(&p, "type")));
        }
    }
    if probes.len() >= MAX {
        bail!("{MAX} probes at most on one printer");
    }
    let desc = m.desc();
    if !desc["mcus"].is_array() {
        bail!("this printer has no description yet (start it once)");
    }
    let servo = text(&t, "kind") == "servo";
    // where it is wired
    let ports = ports(m);
    let on = match option("on") {
        Some(o) => o.to_string(),
        None => match ports.iter().find(|(_, p)| p["kinds"].as_array().is_some_and(|k| k.iter().any(|x| x == text(&t, "kind"))) && p["holds"].is_null()) {
            Some((name, _)) => name.clone(),
            None => {
                let named: Vec<String> = ports.iter().map(|(n, p)| format!("on={n} ({})", text(p, "about"))).collect();
                bail!("where is it wired? {}{}", if servo { "on=CONTROL,SIGNAL (two free pins, as printer.cfg names them: on=PB0,PB1 or on=nozzle_mcu:PA8,nozzle_mcu:PA9)" } else { "on=PIN (a free pin, as printer.cfg names it)" },
                      if named.is_empty() { String::new() } else { format!(", or {}", named.join("; ")) })
            }
        },
    };
    let port = ports.iter().find(|(n, _)| *n == on).map(|(_, p)| p.clone());
    let (pins, unplugs): (Vec<String>, Option<String>) = match &port {
        Some(p) => {
            if !p["kinds"].as_array().is_some_and(|k| k.iter().any(|x| x == text(&t, "kind"))) {
                bail!("{on} is a port for a {} probe, not a {} one", p["kinds"][0].as_str().unwrap_or("?"), text(&t, "kind"));
            }
            if let Some(why) = p["refused_with"].as_object().and_then(|r| r.iter().find(|(setting, _)| m.meta["settings"][setting.as_str()] == json!(true) || m.meta["settings"][setting.as_str()] == json!("on")).map(|(_, why)| why.clone())) {
                bail!("{on}: {}", why.as_str().unwrap_or("in use"));
            }
            let mut pins: Vec<String> = p["pins"].as_array().into_iter().flatten().filter_map(Value::as_str).map(|w| desc_pin(&desc, w)).collect::<Result<_>>()?;
            if !servo && pins.len() > 1 {
                pins.drain(..pins.len() - 1);           // a switch takes the port's signal pin
            }
            (pins, p["holds"].as_str().map(str::to_string))
        }
        None => {
            let words: Vec<&str> = on.split(',').map(str::trim).filter(|w| !w.is_empty()).collect();
            if words.len() != if servo { 2 } else { 1 } {
                bail!("on=: {}", if servo { "CONTROL,SIGNAL - two pins" } else { "one pin" });
            }
            (words.iter().map(|w| desc_pin(&desc, w)).collect::<Result<_>>()?, None)
        }
    };
    // pins nobody else has (the port's own built-in probe is unplugged from it)
    let ignore: &[&str] = if unplugs.is_some() { &["touch"] } else { &[] };
    for p in &pins {
        if used(&desc, p, ignore) {
            bail!("{} is taken on this printer (its description uses it)", cfg_pin(&desc, p));
        }
        if let Some(o) = probes.iter().find(|q| q["pins"].as_array().is_some_and(|l| l.iter().any(|x| x == p.as_str()))) {
            bail!("{} is the attached probe {}'s", cfg_pin(&desc, p), text(o, "name"));
        }
    }
    if unplugs.is_some() && probes.iter().any(|q| text(q, "on") == on) {
        bail!("{on} has an attached probe in it already");
    }
    let defaults = port.as_ref().map(|p| p["offset"].clone()).unwrap_or(Value::Null);
    let number = |key: &str, otherwise: f64, lo: f64, hi: f64| -> Result<f64> {
        match option(key) {
            Some(v) => v.parse::<f64>().ok().filter(|x| x.is_finite() && *x >= lo && *x <= hi).ok_or_else(|| anyhow!("{key}: a number from {lo} to {hi}, not \"{v}\"")),
            None => Ok(otherwise),
        }
    };
    let x = number("x_offset", num(&defaults, "x", 0.0), -100.0, 100.0)?;
    let y = number("y_offset", num(&defaults, "y", 0.0), -100.0, 100.0)?;
    let z = number("z", num(&t, "z", 2.0), -2.0, 10.0)?;
    let spread = number("spread", num(&t, "spread", 0.003), 0.0, 0.5)?;
    let drift = number("drift", 0.0, -0.05, 0.05)?;
    if drift != 0.0 && servo {
        bail!("drift: an inductive probe's (its range moves with its warmth); a servo probe's pin does not drift");
    }
    let taken = |n: &str| probes.iter().any(|p| text(p, "name") == n) || crate::attach::name_taken(m, n);
    let name = match option("name") {
        Some(n) => { name_ok(n, &taken)?; n.to_string() }
        None => (1..).map(|i| if i == 1 { what.to_string() } else { format!("{what}{i}") }).find(|n| !taken(n)).unwrap(),
    };
    let p = json!({"name": name, "type": what, "on": on, "pins": pins, "x_offset": x, "y_offset": y, "z": z, "spread": spread, "drift": drift,
                   "seed": 1 + probes.len() as u64 + (std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map(|d| d.as_secs()).unwrap_or(0) % 100000),
                   "unplugs": unplugs});
    probes.push(p.clone());
    crate::attach::store_probes(m, probes)?;
    say(&format!("{name}: a {} on {} ({}), {x} / {y} mm from the nozzle, triggering with the nozzle {z} mm over the bed under it{}",
                 text(&t, "name"), on, pins.iter().map(|q| cfg_pin(&desc, q)).collect::<Vec<_>>().join(", "),
                 if m.running() { " - fitted at the printer's next start (switch it off and on: a probe is fitted with the power off)" } else { "" }));
    if let Some(u) = &p["unplugs"].as_str() {
        say(&format!("the {u} is unplugged from {on} while {name} is in it (it stays on the head; `scribbler detach {} {name}` plugs it back)", m.id));
    }
    for (what, section) in built_in(m) {
        if p["unplugs"].is_null() || !what.starts_with("CR-Touch") {
            say(&format!("built in, and kept: {what} - {section}"));
        }
    }
    say(&format!("printer.cfg: see `scribbler attach {}`", m.id));
    Ok(p)
}

/// Takes an attached probe off. None: no probe of that name.
pub fn detach(m: &mut Machine, name: &str, say: &dyn Fn(&str)) -> Result<Option<Value>> {
    let mut probes = stored(m);
    let Some(i) = probes.iter().position(|p| text(p, "name") == name) else { return Ok(None) };
    let gone = probes.remove(i);
    crate::attach::store_probes(m, probes)?;
    say(&format!("{name} is detached{}{}", gone["unplugs"].as_str().map(|u| format!("; the {u} is plugged back into {}", text(&gone, "on"))).unwrap_or_default(),
                 if m.running() { " - off the machine from the printer's next start" } else { "" }));
    Ok(Some(gone))
}

/// The attached probes into a description about to be run ("probes"); a port's built-in probe unplugged.
pub fn fit(m: &Machine, desc: &mut Value) {
    let probes = stored(m);
    if probes.is_empty() {
        return;
    }
    let cat = catalogue();
    let mut list = Vec::new();
    for p in &probes {
        let t = &cat["types"][text(p, "type")];
        let pins: Vec<&str> = p["pins"].as_array().into_iter().flatten().filter_map(Value::as_str).collect();
        let servo = text(t, "kind") == "servo";
        let mut d = json!({"name": text(p, "name"), "kind": text(t, "kind"), "variant": t["variant"], "signal": pins.last(),
                           "off": [num(p, "x_offset", 0.0), num(p, "y_offset", 0.0)], "z": num(p, "z", 2.0), "spread": num(p, "spread", 0.003),
                           "hyst": num(t, "hyst", 0.0), "drift": num(p, "drift", 0.0), "low": t["low"].as_bool().unwrap_or(false), "seed": p["seed"]});
        if servo {
            d["control"] = json!(pins.first());
        }
        if p["unplugs"].is_string() {
            if let Some(o) = desc.as_object_mut() {
                o.remove("touch");
            }
        }
        list.push(d);
    }
    desc["probes"] = json!(list);
}

/// printer.cfg's lines for an attached probe.
pub fn config_lines(m: &Machine, p: &Value) -> Vec<String> {
    let cat = catalogue();
    let t = &cat["types"][text(p, "type")];
    let d = m.desc();
    let pins: Vec<String> = p["pins"].as_array().into_iter().flatten().filter_map(Value::as_str).map(|q| cfg_pin(&d, q)).collect();
    let (x, y, z) = (num(p, "x_offset", 0.0), num(p, "y_offset", 0.0), num(p, "z", 2.0));
    let mut out = Vec::new();
    match text(t, "kind") {
        "servo" => {
            out.push("[bltouch]".to_string());
            out.push(format!("sensor_pin: ^{}", pins.get(1).cloned().unwrap_or_default()));
            out.push(format!("control_pin: {}", pins.first().cloned().unwrap_or_default()));
            out.push(format!("x_offset: {x}"));
            out.push(format!("y_offset: {y}"));
            out.push(format!("z_offset: {z}"));
        }
        _ => {
            out.push("[probe]".to_string());
            out.push(format!("pin: ^{}{}", if t["low"] == true { "!" } else { "" }, pins.first().cloned().unwrap_or_default()));
            out.push(format!("x_offset: {x}"));
            out.push(format!("y_offset: {y}"));
            out.push(format!("z_offset: {z}"));
        }
    }
    for l in t["config_more"].as_array().into_iter().flatten().filter_map(Value::as_str) {
        out.push(l.to_string());
    }
    out
}

/// The probes for the tree (`attach ID`, the window): each with its printer.cfg lines and what it is.
pub fn tree(m: &Machine) -> Value {
    let cat = catalogue();
    let d = m.desc();
    // what the running printer was started with (run/printer.json): a probe is fitted at a start
    let run: Value = std::fs::read(m.run_dir().join("printer.json")).ok().and_then(|b| serde_json::from_slice(&b).ok()).unwrap_or(Value::Null);
    let running = run.is_object() && m.running();
    let probes: Vec<Value> = stored(m).into_iter().map(|mut p| {
        p["fitted"] = if running { json!(run["probes"].as_array().is_some_and(|l| l.iter().any(|q| q["name"] == p["name"]))) } else { Value::Null };
        let t = &cat["types"][text(&p, "type")];
        p["what"] = t["name"].clone();
        p["pins_cfg"] = json!(p["pins"].as_array().into_iter().flatten().filter_map(Value::as_str).map(|q| cfg_pin(&d, q)).collect::<Vec<_>>());
        p["config"] = json!(config_lines(m, &p));
        p["needs"] = t["needs"].clone();
        p
    }).collect();
    json!({"attached": probes, "built_in": built_in(m).into_iter().map(|(w, s)| json!({"what": w, "klipper": s})).collect::<Vec<_>>(),
           "ports": ports(m).into_iter().map(|(n, p)| json!({"name": n, "about": p["about"], "holds": p["holds"]})).collect::<Vec<_>>()})
}

pub fn tree_lines(t: &Value) -> Vec<String> {
    let mut out = Vec::new();
    let attached = t["attached"].as_array().cloned().unwrap_or_default();
    let built: Vec<Value> = t["built_in"].as_array().cloned().unwrap_or_default();
    if attached.is_empty() && built.is_empty() {
        return out;
    }
    out.push("Bed probes".to_string());
    for b in &built {
        let unplugged = attached.iter().any(|p| p["unplugs"].is_string()) && text(b, "what").starts_with("CR-Touch");
        out.push(format!("  built in: {} - {}{}", text(b, "what"), text(b, "klipper"), if unplugged { " (UNPLUGGED: an attached probe is in its socket)" } else { "" }));
    }
    for p in &attached {
        out.push(format!("  {}  {} on {} ({}), offset x {} y {}, triggers {} mm{}", text(p, "name"), text(p, "what"), text(p, "on"),
                         p["pins_cfg"].as_array().into_iter().flatten().filter_map(Value::as_str).collect::<Vec<_>>().join(", "),
                         p["x_offset"], p["y_offset"], p["z"], if p["drift"].as_f64().is_some_and(|d| d != 0.0) { format!(", drift {} mm/C", p["drift"]) } else { String::new() })
                 + match p["fitted"].as_bool() { Some(true) => " - on the head", Some(false) => " - NOT in the running printer: from the next start", None => " - on the head at the next start" });
        if let Some(n) = p["needs"].as_str() {
            out.push(format!("      needs: {n}"));
        }
        out.push("      printer.cfg:".to_string());
        for l in p["config"].as_array().into_iter().flatten().filter_map(Value::as_str) {
            out.push(format!("        {l}"));
        }
    }
    if attached.len() > 1 || (!attached.is_empty() && !built.is_empty()) {
        out.push("  Which probe Klipper uses is its configuration's: one [probe]/[bltouch]/[probe_eddy_current] section is \"the probe\" (G28's probe:z_virtual_endstop, PROBE, BED_MESH_CALIBRATE);".to_string());
        out.push("  comment out or move the other's section, or give the second its own name where Klipper allows it.".to_string());
    }
    out
}

/// The catalogue's probes as lines for `attach --list`.
pub fn catalogue_lines() -> Vec<String> {
    let cat = catalogue();
    let mut out = vec!["probes:".to_string()];
    for (id, t) in cat["types"].as_object().into_iter().flatten() {
        out.push(format!("  {id:<13} {}{}", text(t, "name"), t["not_built"].as_str().map(|w| format!(" - NOT BUILT: {w}")).unwrap_or_default()));
    }
    out.push("probe ports:".to_string());
    for (id, p) in cat["ports"].as_object().into_iter().flatten() {
        out.push(format!("  {id:<13} {} - {}", text(p, "about"), p["models"].as_array().into_iter().flatten().filter_map(Value::as_str).collect::<Vec<_>>().join(", ")));
    }
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn pins_both_ways() {
        let d = json!({"mcus": [{"name": "mcu"}, {"name": "nozzle"}, {"name": "bed"}], "touch": {"control": "0:PC13", "signal": "0:PC14"}, "fans": [{"pin": "1:PA8"}]});
        assert_eq!(desc_pin(&d, "nozzle_mcu:PA9").unwrap(), "1:PA9");
        assert_eq!(desc_pin(&d, "^!PB1").unwrap(), "0:PB1");
        assert_eq!(desc_pin(&d, "nozzle:PA9").unwrap(), "1:PA9");
        assert!(desc_pin(&d, "toolhead_mcu:PA9").is_err() && desc_pin(&d, "PZ99").is_err() && desc_pin(&d, "PA16").is_err());
        assert_eq!(cfg_pin(&d, "1:PA9"), "nozzle_mcu:PA9");
        assert_eq!(cfg_pin(&d, "0:PC13"), "PC13");
        assert!(used(&d, "0:PC13", &[]) && !used(&d, "0:PC13", &["touch"]) && used(&d, "1:PA8", &["touch"]) && !used(&d, "1:PA9", &[]));
    }

    #[test]
    fn catalogue_holds_together() {
        let cat = catalogue();
        for (id, t) in cat["types"].as_object().unwrap() {
            assert!(t["name"].is_string(), "{id}");
            if t["not_built"].is_null() {
                assert!(matches!(t["kind"].as_str(), Some("servo" | "switch")), "{id}");
            }
        }
        for (id, p) in cat["ports"].as_object().unwrap() {
            for m in p["models"].as_array().unwrap() {
                assert!(crate::machine::model(m.as_str().unwrap()).is_some(), "{id}: {m}");
            }
        }
    }
}
