//! The tweaks engine, step 1: settings a user changes in the printer window's Tweaks tab (or
//! `scribbler tweak ID NAME=VALUE`, `scribbler set`), saved per printer with its settings and
//! applied by us. The catalogue is data (tweaks.json, shaped like mods.json): each tweak's
//! label, which firmware it is for, its layer, its value, how its state is read, how it is
//! applied and undone, and what it needs afterwards. Layers so far:
//!
//! - `emulator`: our own code, from the printer's next start (fast_heat, heat_scale: machine.rs
//!   `check_heat_setting`, the description's "heat");
//! - `live`: Klipper's own commands over Moonraker while the printer runs (SimpleAF's heat soak,
//!   SET_PIN; storing a flat bed mesh, BED_MESH_PROFILE SAVE + SAVE_CONFIG). A live setting is
//!   applied when it is changed and again each time Klipper becomes ready (`keep_applied`, run
//!   by the printer's own `scribbler run`): SimpleAF's configuration sets the pin back at every
//!   Klipper start.
//!
//! A tweak that changes Klipper's configuration restarts nothing by itself: it is staged, and
//! the tab says "needs restart (Klipper)" with a Restart now (`restart`), not while printing.
//! What needs a program on the printer (the agent, step 2) is shown, disabled, with why.
//!
//! The create dialog's two dials (print: accurate | balanced | fast; hardware: emulated | mixed
//! | simulated) are named sets of these settings (`expand`, `set_dial`); a dial reads "custom"
//! when the settings no longer match it (`dials`).

use crate::machine::{self, Machine};
use crate::moonraker::Moonraker;
use anyhow::{anyhow, bail, Result};
use serde_json::{json, Value};
use std::time::{Duration, Instant};

/// The catalogue, as tweaks.json has it.
pub fn catalogue() -> &'static Value {
    static C: std::sync::OnceLock<Value> = std::sync::OnceLock::new();
    C.get_or_init(|| serde_json::from_str(include_str!("tweaks.json")).expect("tweaks.json"))
}

fn all() -> &'static [Value] {
    catalogue()["tweaks"].as_array().map(Vec::as_slice).unwrap_or(&[])
}

pub fn by_id(id: &str) -> Option<&'static Value> {
    all().iter().find(|t| t["id"] == id)
}

fn presets() -> &'static Value {
    &catalogue()["presets"]
}

// ---- values

/// A setting of a tweak that machine.rs has no rule of its own for (the live ones).
pub fn is_setting(key: &str) -> bool {
    by_id(key).is_some_and(|t| t["layer"] != "emulator")
}

fn switch(v: &Value) -> Option<&'static str> {
    match v {
        Value::Bool(b) => Some(if *b { "on" } else { "off" }),
        Value::Number(n) if n.as_f64() == Some(1.0) => Some("on"),
        Value::Number(n) if n.as_f64() == Some(0.0) => Some("off"),
        Value::String(s) => match s.trim().to_ascii_lowercase().as_str() {
            "on" | "true" | "yes" | "1" => Some("on"),
            "off" | "false" | "no" | "0" => Some("off"),
            _ => None,
        },
        _ => None,
    }
}

/// A value for a tweak's setting, checked and in its saved form; an error says what it wants.
pub fn check_setting(key: &str, v: &Value) -> Result<Value, String> {
    let t = by_id(key).ok_or_else(|| format!("{key}: no such tweak"))?;
    match t["value"]["kind"].as_str() {
        Some("factor" | "number") => machine::check_heat_setting(key, v).map_err(|e| e.to_string()),
        Some("switch") => switch(v).map(|s| json!(s)).ok_or_else(|| format!("{key}: on or off")),
        _ => Err(format!("{key}: no value kind")),
    }
}

/// The tweak's value in the settings, its default where it is not set (or not valid).
fn value_in(t: &Value, settings: &Value) -> Value {
    let key = t["id"].as_str().unwrap_or("");
    let v = &settings[key];
    if v.is_null() {
        return t["value"]["default"].clone();
    }
    match check_setting(key, v) {
        Ok(x) if t["value"]["kind"] == "number" => json!(x.as_f64().unwrap_or(1.0)),
        Ok(x) => x,
        Err(_) => t["value"]["default"].clone(),
    }
}

fn same_value(t: &Value, a: &Value, b: &Value) -> bool {
    let n = |v: &Value| match t["value"]["kind"].as_str() {
        Some("number") => json!(v.as_f64().unwrap_or(1.0)),
        Some("factor") => match v.as_f64() {
            // 20 is what "on" means
            Some(x) if Some(x) == t["value"]["on"].as_f64() => json!("on"),
            _ => v.clone(),
        },
        _ => v.clone(),
    };
    n(a) == n(b)
}

/// In words: "off", "on (20x)", "30x", "3".
fn say_value(t: &Value, v: &Value) -> String {
    match (t["value"]["kind"].as_str(), v) {
        (Some("factor"), Value::String(s)) if s == "on" => format!("on ({}x)", t["value"]["on"]),
        (Some("factor"), Value::Number(n)) => format!("{}x", n.as_f64().unwrap_or(1.0)),
        (_, Value::String(s)) => s.clone(),
        (_, Value::Number(n)) => format!("{}", n.as_f64().unwrap_or(1.0)),
        (_, v) => v.to_string(),
    }
}

// ---- the dials

/// A dial's word among the settings: print=accurate|balanced|fast, hardware=emulated|mixed|simulated
/// ("hardware" is also the setting stock|config: not a dial then). (dial, preset).
pub fn dial_of(key: &str, v: &Value) -> Option<(&'static str, String)> {
    let name = v.as_str()?.trim().to_ascii_lowercase();
    let kind: &'static str = match key {
        "print" => "print",
        "hardware" => "hardware",
        _ => return None,
    };
    presets()[kind].get(&name).map(|_| (kind, name))
}

/// The filament units' setting applies to this model: the unit can run its own firmware.
fn unit_applies(key: &str, model: &Value) -> bool {
    match key {
        "feed_unit_emulation" => crate::nano::supported(model),
        "cfs_emulation" => crate::units::check_setting(model, "cfs_emulation", &json!("firmware")).is_ok(),
        _ => false,
    }
}

/// The settings a dial's preset stands for on this model ({key: value | null (the default)}).
pub fn expand(dial: &str, preset: &str, model: &Value) -> Result<Value> {
    let p = presets()[dial].get(preset).ok_or_else(|| anyhow!("{dial}: {}", presets()[format!("{dial}_order")].as_array().into_iter().flatten().filter_map(Value::as_str).collect::<Vec<_>>().join(", ")))?;
    if dial == "print" {
        return Ok(p["settings"].clone());
    }
    let mut out = json!({});
    for (k, _) in presets()["unit_settings"].as_object().into_iter().flatten() {
        if unit_applies(k, model) {
            out[k] = p["units"].clone();
        }
    }
    // the controller chips, on the models where simulated chips have been seen through a print (`simchips`)
    if crate::simchips::proven(model) {
        out["chips"] = p["chips"].clone();
    }
    Ok(out)
}

fn matches(dial: &str, preset: &str, model: &Value, settings: &Value) -> bool {
    let Ok(want) = expand(dial, preset, model) else { return false };
    want.as_object().into_iter().flatten().all(|(k, w)| match by_id(k) {
        Some(t) => same_value(t, &value_in(t, settings), &if w.is_null() { t["value"]["default"].clone() } else { w.clone() }),
        // a unit's setting: as the preset has it, or not set where it leaves the model's default
        None => if w.is_null() { settings[k].is_null() } else { settings[k] == *w },
    })
}

/// Which preset each dial is at: the one chosen last ("preset_print", "preset_hardware") while
/// the settings still match it, else the first that matches, else "custom".
pub fn dials(model: &Value, settings: &Value) -> Value {
    let mut out = json!({});
    for dial in ["print", "hardware"] {
        let order: Vec<&str> = presets()[format!("{dial}_order")].as_array().into_iter().flatten().filter_map(Value::as_str).collect();
        let chosen = settings[format!("preset_{dial}")].as_str().filter(|p| matches(dial, p, model, settings));
        out[dial] = json!(chosen.or_else(|| order.iter().copied().find(|p| matches(dial, p, model, settings))).unwrap_or("custom"));
    }
    out
}

/// Turns a dial: its settings set one by one (a unit whose program is not at hand is left as it
/// is, with a note) and the dial remembered. The notes.
pub fn set_dial(m: &mut Machine, dial: &str, preset: &str) -> Result<Vec<String>> {
    let want = expand(dial, preset, &m.model())?;
    let mut notes = Vec::new();
    for (k, v) in want.as_object().into_iter().flatten() {
        if let Err(e) = m.set_settings(&json!({ k: v })) {
            notes.push(format!("{k}: not set ({e:#})"));
        }
    }
    m.meta["settings"][format!("preset_{dial}")] = json!(preset);
    m.save()?;
    Ok(notes)
}

/// For the create dialog and the printer's settings: every setting the dials set on this model,
/// with what it is ("settings"), the presets ("presets": {print: {name: {label, about, settings}},
/// hardware: ...}), the dials for `settings` ("dials") and the note on the controller chips.
pub fn model_view(model: &Value, settings: &Value) -> Value {
    let mut list = Vec::new();
    for t in all() {
        list.push(json!({"key": t["id"], "label": t["label"], "dial": "print", "value": t["value"], "advanced": t["advanced"].as_bool().unwrap_or(false),
                         "layer": t["layer"], "firmware": t["applies"]["firmware"], "description": t["description"], "warning": t["warning"],
                         "needs_agent": t["needs_agent"], "current": value_in(t, settings)}));
    }
    for (k, u) in presets()["unit_settings"].as_object().into_iter().flatten() {
        if unit_applies(k, model) {
            list.push(json!({"key": k, "label": u["label"], "dial": "hardware", "value": {"kind": "choice", "choices": u["choices"], "default": u["default"]},
                             "current": settings[k.as_str()].as_str().unwrap_or(u["default"].as_str().unwrap_or("model"))}));
        }
    }
    if crate::simchips::proven(model) {
        list.push(json!({"key": "chips", "label": "Controller chips", "dial": "hardware",
                         "value": {"kind": "choice", "choices": [crate::simchips::EMULATED, crate::simchips::SIMULATED], "default": crate::simchips::EMULATED},
                         "description": crate::simchips::LIMITS,
                         "current": settings["chips"].as_str().unwrap_or(crate::simchips::EMULATED)}));
    }
    let mut ps = json!({});
    for dial in ["print", "hardware"] {
        ps[dial] = json!({});
        for (name, p) in presets()[dial].as_object().into_iter().flatten() {
            ps[dial][name] = json!({"label": p["label"], "about": p["about"], "settings": expand(dial, name, model).unwrap_or(Value::Null)});
        }
        ps[format!("{dial}_order")] = presets()[format!("{dial}_order")].clone();
    }
    json!({"settings": list, "presets": ps, "dials": dials(model, settings), "chips_note": presets()["chips_note"]})
}

/// What the create dialog chose, onto a new printer: the dials, then each setting given (the
/// advanced view's), errors as notes. {"notes": [...], "dials": ...}.
pub fn apply_choice(m: &mut Machine, choice: &Value) -> Result<Value> {
    let mut notes = Vec::new();
    for dial in ["print", "hardware"] {
        if let Some(p) = choice[dial].as_str().filter(|p| !p.is_empty() && *p != "custom") {
            notes.extend(set_dial(m, dial, p)?);
        }
    }
    for (k, v) in choice["settings"].as_object().into_iter().flatten().filter(|(k, _)| !k.starts_with("preset_")) {
        if let Err(e) = m.set_settings(&json!({ k: v })) {
            notes.push(format!("{k}: not set ({e:#})"));
        }
    }
    notes.dedup();
    Ok(json!({"notes": notes, "dials": dials(&m.model(), &m.meta["settings"])}))
}

// ---- the printer as it is

/// What Klipper says now, over Moonraker: its state and the objects the tweaks read.
#[derive(Default, Debug)]
struct Live {
    /// Moonraker answers
    there: bool,
    klippy: String,
    message: String,
    print: String,
    busy: bool,
    /// the objects queried ({"output_pin Bed_Warp_Stabilisation": {...}, "bed_mesh": ...})
    objects: Value,
}

impl Live {
    fn ready(&self) -> bool {
        self.klippy == "ready"
    }
    fn printing(&self) -> bool {
        matches!(self.print.as_str(), "printing" | "paused")
    }
    fn has(&self, object: &str) -> bool {
        self.objects.get(object).is_some_and(Value::is_object)
    }
}

/// An object's name in a query string.
fn q(name: &str) -> String {
    name.replace(' ', "%20")
}

/// The printer's Moonraker, by its forwarded port (no detection: a cheap question).
fn moonraker(m: &Machine) -> Option<Moonraker> {
    let network = m.meta["settings"]["network"].as_str().unwrap_or("none");
    let p = m.meta["net_port"].as_u64().filter(|_| network != "none")?;
    Some(Moonraker::at(p as u16 + 3))
}

fn ask(mk: &Moonraker) -> Live {
    let mut names: Vec<String> = ["webhooks", "print_stats", "idle_timeout", "toolhead=homed_axes", "configfile=save_config_pending,save_config_pending_items",
                                  "gcode_macro _START_END_PARAMS"].iter().map(|s| q(s)).collect();
    for t in all() {
        if let Some(o) = t["read"]["object"].as_str() {
            let n = q(o);
            if !names.contains(&n) {
                names.push(n);
            }
        }
    }
    let refs: Vec<&str> = names.iter().map(String::as_str).collect();
    let mut l = Live::default();
    match mk.objects(&refs) {
        Ok(o) if o["webhooks"].is_object() => {
            l.there = true;
            l.klippy = o["webhooks"]["state"].as_str().unwrap_or("").to_string();
            l.message = o["webhooks"]["state_message"].as_str().unwrap_or("").trim().to_string();
            l.print = o["print_stats"]["state"].as_str().unwrap_or("").to_string();
            l.busy = o["idle_timeout"]["state"] == "Printing";
            l.objects = o;
        }
        _ => {
            if let Ok(i) = mk.info(Duration::from_millis(1500)) {
                l.there = true;
                l.klippy = i["klippy_state"].as_str().unwrap_or("disconnected").to_string();
            }
        }
    }
    l
}

fn live(m: &Machine, running: bool) -> Live {
    match moonraker(m).filter(|_| running) {
        Some(mk) => ask(&mk),
        None => Live::default(),
    }
}

/// The firmware's flavour, from its files: SimpleAF puts its start_end.cfg (and the pin of its
/// heat soak) into printer_data/config. Kept a minute: it reads the printer's storage.
fn firmware_from_config(m: &Machine) -> &'static str {
    static SEEN: std::sync::Mutex<Vec<(String, Instant, &'static str)>> = std::sync::Mutex::new(Vec::new());
    let mut seen = SEEN.lock().unwrap_or_else(|e| e.into_inner());
    seen.retain(|(_, at, _)| at.elapsed() < Duration::from_secs(60));
    if let Some((_, _, f)) = seen.iter().find(|(id, _, _)| *id == m.id) {
        return f;
    }
    let (files, own) = m.read_config();
    let f = if own && (files.contains_key("start_end.cfg") || files.values().any(|t| t.contains("Bed_Warp_Stabilisation"))) { "simpleaf" } else { "stock" };
    seen.push((m.id.clone(), Instant::now(), f));
    f
}

/// "simpleaf" or "stock", and how it was found ("klipper": SimpleAF's macros asked of Klipper;
/// "config": its files).
fn firmware(m: &Machine, l: &Live) -> (&'static str, &'static str) {
    if l.ready() {
        (if l.has("gcode_macro _START_END_PARAMS") { "simpleaf" } else { "stock" }, "klipper")
    } else {
        (firmware_from_config(m), "config")
    }
}

fn for_firmware(t: &Value, fw: &str) -> bool {
    t["applies"]["firmware"].as_array().into_iter().flatten().any(|f| f == "any" || f == fw)
}

/// What a running Klipper has to be restarted for: staged by the tweaks (run/tweaks-staged.json,
/// this run's) and what Klipper itself holds for SAVE_CONFIG.
fn staged_file(m: &Machine) -> std::path::PathBuf {
    m.run_dir().join("tweaks-staged.json")
}

fn last_restart_file(m: &Machine) -> std::path::PathBuf {
    m.run_dir().join("tweaks-restart.json")
}

fn read_json(p: &std::path::Path) -> Value {
    std::fs::read(p).ok().and_then(|b| serde_json::from_slice(&b).ok()).unwrap_or(Value::Null)
}

fn restart_state(m: &Machine, l: &Live) -> Value {
    let pending = l.objects["configfile"]["save_config_pending"] == true;
    let mut staged = read_json(&staged_file(m));
    if l.ready() && !pending && staged["items"].as_array().is_some_and(|a| !a.is_empty()) {
        // saved or dropped since (a SAVE_CONFIG or a restart by other means): nothing staged now
        let _ = std::fs::remove_file(staged_file(m));
        staged = Value::Null;
    }
    let mut items: Vec<Value> = staged["items"].as_array().cloned().unwrap_or_default();
    if pending && items.is_empty() {
        let sections: Vec<String> = l.objects["configfile"]["save_config_pending_items"].as_object().into_iter().flatten().map(|(k, _)| k.clone()).collect();
        items.push(json!({"tweak": null, "what": format!("changes Klipper holds for SAVE_CONFIG ({})", sections.join(", ")), "gcode": "SAVE_CONFIG"}));
    }
    let needed = !items.is_empty() && l.there;
    let (allowed, why) = if !l.ready() {
        (false, format!("Klipper is not ready ({})", if l.klippy.is_empty() { "not answering" } else { &l.klippy }))
    } else if l.printing() || l.busy {
        (false, "pending until idle: a print or commands are running".to_string())
    } else {
        (true, String::new())
    };
    json!({"needed": needed, "service": "Klipper", "items": items, "allowed": needed && allowed, "why": if needed { why } else { String::new() },
           "last": read_json(&last_restart_file(m))})
}

/// Every tweak for the printer's window: its state as read from the printer or its settings,
/// whether it can be changed now and why not, what it needs afterwards; the restart staged; the
/// dials. Tweaks for another firmware are left out.
pub fn list(m: &Machine) -> Value {
    let running = m.running();
    let l = live(m, running);
    let (fw, how) = firmware(m, &l);
    let settings = &m.meta["settings"];
    let run_heat = if running { read_json(&m.run_dir().join("printer.json"))["heat"].clone() } else { Value::Null };
    let restart = restart_state(m, &l);
    let mut out = Vec::new();
    for t in all() {
        if !for_firmware(t, fw) {
            continue;
        }
        let id = t["id"].as_str().unwrap_or("");
        let saved = value_in(t, settings);
        let mut e = json!({"id": id, "label": t["label"], "description": t["description"], "warning": t["warning"], "layer": t["layer"],
                           "advanced": t["advanced"].as_bool().unwrap_or(false), "value": t["value"], "after": t["after"],
                           "saved": saved, "saved_text": say_value(t, &saved), "set": !settings[id].is_null(), "enabled": true, "why_not": "",
                           "needs_agent": t["needs_agent"]});
        match t["layer"].as_str() {
            Some("emulator") => {
                // what this run started with: the description's "heat" (absent: real)
                let now = match id {
                    "fast_heat" => run_heat["fast"].as_f64().unwrap_or(1.0),
                    _ => run_heat["scale"].as_f64().unwrap_or(1.0),
                };
                let wanted = machine::heat_description(settings).map(|h| if id == "fast_heat" { h["fast"].as_f64().unwrap_or(1.0) } else { h["scale"].as_f64().unwrap_or(1.0) }).unwrap_or(1.0);
                e["state"] = json!(if !running {
                    "from the next start".to_string()
                } else if (now - wanted).abs() > 1e-9 {
                    format!("takes effect at the next start (this run: {})", if now > 1.0 { format!("{now}x") } else { "real".into() })
                } else if now > 1.0 {
                    format!("in effect ({now}x); a change takes effect at the next start")
                } else {
                    "real; a change takes effect at the next start".to_string()
                });
                e["pending"] = json!(running && (now - wanted).abs() > 1e-9);
            }
            _ => {
                let object = t["read"]["object"].as_str().unwrap_or("");
                if !running {
                    e["enabled"] = json!(false);
                    e["why_not"] = json!("The printer is off: this is a setting Klipper is given while it runs.");
                    e["state"] = json!(format!("saved: {}", say_value(t, &saved)));
                } else if !l.ready() {
                    e["enabled"] = json!(false);
                    e["why_not"] = json!(format!("Klipper is not ready yet ({}): the saved setting is applied once it is.",
                                                if l.klippy.is_empty() { "Moonraker does not answer" } else { &l.klippy }));
                    e["state"] = json!(format!("saved: {}", say_value(t, &saved)));
                } else if !l.has(object) {
                    e["enabled"] = json!(false);
                    e["why_not"] = json!(format!("This printer's Klipper has no [{object}]."));
                    e["state"] = json!("not on this printer");
                } else if let Some(values) = t["read"]["values"].as_object() {
                    let v = &l.objects[object][t["read"]["field"].as_str().unwrap_or("value")];
                    let read = values.iter().find(|(_, x)| x.as_f64() == v.as_f64()).map(|(k, _)| k.clone()).unwrap_or_else(|| v.to_string());
                    e["read"] = json!(read);
                    e["state"] = json!(if read == saved.as_str().unwrap_or("") { format!("{read} (read from Klipper)") }
                                       else { format!("{read} in Klipper; saved: {}", say_value(t, &saved)) });
                } else if let Some(p) = t["read"]["profile"].as_str() {
                    let has = l.objects[object]["profiles"].get(p).is_some();
                    e["read"] = json!(has);
                    e["state"] = json!(if has { format!("profile \"{p}\" stored") } else { format!("no profile \"{p}\" yet") });
                    if let Some(prep) = t["prepare"].as_object() {
                        let staged = restart["items"].as_array().into_iter().flatten().any(|i| i["tweak"] == id);
                        let (ok, why) = if staged {
                            (false, "stored; saved into printer.cfg at the restart".to_string())
                        } else if has {
                            (false, format!("the profile \"{p}\" is there"))
                        } else if l.printing() || l.busy {
                            (false, "not while printing".to_string())
                        } else {
                            (true, String::new())
                        };
                        e["action"] = json!({"label": prep["label"], "enabled": ok, "why_not": why});
                    }
                }
                if !t["needs_agent"].is_null() {
                    e["enabled"] = json!(false);
                    e["why_not"] = t["needs_agent"].clone();
                }
            }
        }
        out.push(e);
    }
    json!({"running": running, "klippy": if l.there { json!(l.klippy) } else { Value::Null }, "klippy_message": l.message,
           "printing": l.printing() || l.busy, "firmware": fw, "firmware_how": how, "tweaks": out, "restart": restart,
           "dials": dials(&m.model(), settings),
           // each controller chip with its switch, simulated or emulated (`simchips::window`)
           "chips": crate::simchips::window(m),
           // (the note on the controller chips is this printer's own: which chip is which - `simchips`)
           "presets": {"print": presets()["print"], "hardware": presets()["hardware"], "chips_note": crate::simchips::note(&m.desc(), settings)}})
}

/// Changes a tweak's saved setting ("default" or null: back to its default) and, for a live one on
/// a running printer whose Klipper is ready, applies it now. {"notes": [...], "applied": bool}.
pub fn set(m: &mut Machine, id: &str, value: &Value) -> Result<Value> {
    if let Some((dial, p)) = dial_of(id, value) {
        let notes = set_dial(m, dial, &p)?;
        return Ok(json!({"notes": notes, "applied": false}));
    }
    let t = by_id(id).ok_or_else(|| anyhow!("no such tweak \"{id}\" (scribbler tweaks ID lists them)"))?;
    let value = if value.is_null() || value.as_str() == Some("default") { Value::Null } else { value.clone() };
    m.set_settings(&json!({ id: value }))?;
    let mut notes = Vec::new();
    let mut applied = false;
    match t["layer"].as_str() {
        Some("emulator") => notes.push(if m.running() { "takes effect at the printer's next start" } else { "from the next start" }.to_string()),
        _ => {
            if let Some(why) = t["needs_agent"].as_str() {
                notes.push(format!("saved; {why}"));
            } else if m.running() {
                let l = live(m, true);
                let object = t["read"]["object"].as_str().unwrap_or("");
                if l.ready() && l.has(object) {
                    let v = value_in(t, &m.meta["settings"]);
                    if let Some(g) = t["apply"]["gcode"][v.as_str().unwrap_or("")].as_str() {
                        m.gcode(g)?;
                        applied = true;
                        notes.push(format!("applied: {g}"));
                    }
                } else {
                    notes.push("saved; applied once Klipper is ready".into());
                }
            } else {
                notes.push("saved; applied when the printer runs and Klipper is ready".into());
            }
            if t["after"] == "klipper-restart" {
                notes.push("needs a Klipper restart".into());
            }
        }
    }
    Ok(json!({"notes": notes, "applied": applied}))
}

/// A tweak's preparation (skip_bed_mesh: the flat profile stored - homing first where needed,
/// BED_MESH_CALIBRATE, BED_MESH_PROFILE SAVE=flat), staged for a Klipper restart. Takes as long as
/// Klipper does.
pub fn prepare(m: &Machine, id: &str) -> Result<Value> {
    let t = by_id(id).ok_or_else(|| anyhow!("no such tweak \"{id}\""))?;
    let p = t["prepare"].as_object().ok_or_else(|| anyhow!("{id} has nothing to prepare"))?;
    if !m.running() {
        bail!("the printer is off");
    }
    let l = live(m, true);
    if !l.ready() {
        bail!("Klipper is not ready ({})", l.klippy);
    }
    if l.printing() || l.busy {
        bail!("not while printing");
    }
    let mut done = Vec::new();
    if p.get("home_first").and_then(Value::as_bool) == Some(true) && !l.objects["toolhead"]["homed_axes"].as_str().unwrap_or("").contains("xyz") {
        m.gcode("G28")?;
        done.push("G28".to_string());
    }
    for g in p.get("gcode").and_then(Value::as_array).into_iter().flatten().filter_map(Value::as_str) {
        m.gcode(g)?;
        done.push(g.to_string());
    }
    if p.get("after").and_then(Value::as_str) == Some("klipper-restart") {
        let mut s = read_json(&staged_file(m));
        if !s["items"].is_array() {
            s = json!({"items": []});
        }
        let items = s["items"].as_array_mut().unwrap();
        items.retain(|i| i["tweak"] != id);
        items.push(json!({"tweak": id, "what": p.get("staged").cloned().unwrap_or(json!(id)), "gcode": p.get("restart_gcode").cloned().unwrap_or(json!("SAVE_CONFIG"))}));
        std::fs::write(staged_file(m), serde_json::to_vec_pretty(&s)?)?;
    }
    Ok(json!({"done": done, "staged": p.get("after") == Some(&json!("klipper-restart"))}))
}

/// The staged restart: SAVE_CONFIG where something waits to be saved, else Klipper's RESTART;
/// refused while printing. Waits until Klipper is back: {"ready": bool, "state", "message",
/// "seconds", "gcode"}, kept in run/tweaks-restart.json for the tab.
pub fn restart(m: &Machine) -> Result<Value> {
    let l = live(m, m.running());
    let r = restart_state(m, &l);
    if r["needed"] != true {
        bail!("nothing is waiting for a Klipper restart");
    }
    if r["allowed"] != true {
        bail!("{}", r["why"].as_str().unwrap_or("not now"));
    }
    let gcode = if r["items"].as_array().into_iter().flatten().any(|i| i["gcode"] == "SAVE_CONFIG") || l.objects["configfile"]["save_config_pending"] == true { "SAVE_CONFIG" } else { "RESTART" };
    let began = Instant::now();
    // (Klipper restarts while answering: Moonraker may report the request as lost)
    let sent = m.gcode(gcode);
    let mk = moonraker(m).ok_or_else(|| anyhow!("no Moonraker"))?;
    // gone from "ready" first (at most 30 s), then back
    let mut left = false;
    while began.elapsed() < Duration::from_secs(30) {
        if !ask(&mk).ready() {
            left = true;
            break;
        }
        std::thread::sleep(Duration::from_millis(250));
    }
    let mut last = Live::default();
    let mut bad_since: Option<Instant> = None;
    while began.elapsed() < Duration::from_secs(300) {
        last = ask(&mk);
        if last.ready() && left {
            break;
        }
        if matches!(last.klippy.as_str(), "shutdown" | "error") {
            // (Klipper says error for a moment while it reconnects its chips)
            if bad_since.get_or_insert_with(Instant::now).elapsed() > Duration::from_secs(30) {
                break;
            }
        } else {
            bad_since = None;
        }
        if !left && !last.ready() {
            left = true;
        }
        std::thread::sleep(Duration::from_secs(1));
    }
    let ok = last.ready() && left;
    let still = last.objects["configfile"]["save_config_pending"] == true;
    let mut v = json!({"ready": ok, "state": last.klippy, "message": last.message, "seconds": (began.elapsed().as_secs_f64() * 10.0).round() / 10.0,
                       "gcode": gcode, "at": std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map(|d| d.as_secs_f64()).unwrap_or(0.0)});
    if let (Err(e), false) = (&sent, left) {
        v["error"] = json!(format!("{e:#}"));
    }
    if ok && !still {
        let _ = std::fs::remove_file(staged_file(m));
    }
    std::fs::write(last_restart_file(m), serde_json::to_vec_pretty(&v)?)?;
    Ok(v)
}

/// Keeps a running printer's saved live tweaks applied (in the printer's own `scribbler run`):
/// each time Klipper becomes ready, and when a saved setting changes, the setting is applied
/// where Klipper's state differs. Asks Moonraker every 3 s, and only while such a setting is
/// saved; says nothing to Klipper while it is not ready. Ends with the program.
pub fn keep_applied(id: String) {
    std::thread::spawn(move || {
        let mut was_ready = false;
        let mut last: std::collections::HashMap<String, Value> = Default::default();
        loop {
            std::thread::sleep(Duration::from_secs(3));
            let Ok(m) = Machine::open(&id) else { return };
            let wanted: Vec<(&Value, Value)> = all().iter()
                .filter(|t| t["reapply"] == "klipper-ready" && !m.meta["settings"][t["id"].as_str().unwrap_or("")].is_null())
                .map(|t| (t, value_in(t, &m.meta["settings"])))
                .collect();
            if wanted.is_empty() {
                was_ready = false;
                last.clear();
                continue;
            }
            let Some(mk) = moonraker(&m) else { continue };
            let l = ask(&mk);
            if !l.ready() {
                was_ready = false;
                continue;
            }
            for (t, v) in wanted {
                let tid = t["id"].as_str().unwrap_or("").to_string();
                let changed = last.get(&tid) != Some(&v);
                if was_ready && !changed {
                    continue;
                }
                last.insert(tid.clone(), v.clone());
                let object = t["read"]["object"].as_str().unwrap_or("");
                if !l.has(object) {
                    continue;
                }
                let read = &l.objects[object][t["read"]["field"].as_str().unwrap_or("value")];
                let want = &t["read"]["values"][v.as_str().unwrap_or("")];
                if read.as_f64() == want.as_f64() {
                    continue;
                }
                if let Some(g) = t["apply"]["gcode"][v.as_str().unwrap_or("")].as_str() {
                    match m.gcode(g) {
                        Ok(_) => eprintln!("tweaks: {tid}={} applied ({g})", say_value(t, &v)),
                        Err(e) => eprintln!("tweaks: {tid}: {g} failed: {e:#}"),
                    }
                }
            }
            was_ready = true;
        }
    });
}

/// The speed-up settings that are on, in words (for run-test's result and snapshots' notes).
pub fn speedups(settings: &Value) -> Vec<String> {
    all().iter().filter(|t| t["speedup"] == true && !settings[t["id"].as_str().unwrap_or("")].is_null()).filter_map(|t| {
        let v = value_in(t, settings);
        (!same_value(t, &v, &t["value"]["default"])).then(|| format!("{}={}", t["id"].as_str().unwrap_or(""), say_value(t, &v).replace(' ', "")))
    }).collect()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn catalogue_is_whole() {
        for t in all() {
            let id = t["id"].as_str().unwrap();
            assert!(t["label"].is_string() && t["description"].is_string(), "{id}");
            assert!(matches!(t["layer"].as_str(), Some("emulator" | "live")), "{id}");
            assert!(matches!(t["after"].as_str(), Some("nothing" | "next-start" | "klipper-restart")), "{id}");
            assert!(t["applies"]["firmware"].is_array() && t["value"]["kind"].is_string() && t["read"].is_object(), "{id}");
            assert!(t["apply"].is_object() || t["needs_agent"].is_string(), "{id}");
            assert!(check_setting(id, &t["value"]["default"]).is_ok(), "{id}");
        }
        for id in ["fast_heat", "heat_scale", "heat_soak", "skip_bed_mesh"] {
            assert!(by_id(id).is_some());
        }
    }

    #[test]
    fn values() {
        assert_eq!(check_setting("heat_soak", &json!("OFF")), Ok(json!("off")));
        assert_eq!(check_setting("heat_soak", &json!(true)), Ok(json!("on")));
        assert!(check_setting("heat_soak", &json!("maybe")).is_err());
        assert_eq!(check_setting("fast_heat", &json!(30)), Ok(json!(30.0)));
        assert!(check_setting("fast_heat", &json!(101)).is_err());
        assert!(is_setting("heat_soak") && is_setting("skip_bed_mesh") && !is_setting("fast_heat") && !is_setting("network"));
        let t = by_id("fast_heat").unwrap();
        assert!(same_value(t, &json!(20.0), &json!("on")));
        assert_eq!(say_value(t, &json!("on")), "on (20x)");
        assert_eq!(speedups(&json!({"fast_heat": "on", "heat_soak": "off", "heat_scale": 1})), vec!["fast_heat=on(20x)", "heat_soak=off"]);
        assert!(speedups(&json!({"heat_soak": "on"})).is_empty());
    }

    #[test]
    fn the_dials() {
        let k1c = json!({"id": "k1c"});
        assert_eq!(dial_of("print", &json!("Fast")), Some(("print", "fast".into())));
        assert_eq!(dial_of("hardware", &json!("stock")), None);
        assert_eq!(dial_of("hardware", &json!("emulated")), Some(("hardware", "emulated".into())));
        assert_eq!(dials(&k1c, &json!({})), json!({"print": "accurate", "hardware": "mixed"}));
        let fast = json!({"fast_heat": "on", "heat_soak": "off", "skip_bed_mesh": "on", "preset_print": "fast"});
        assert_eq!(dials(&k1c, &fast)["print"], "fast");
        assert_eq!(dials(&k1c, &json!({"fast_heat": 20}))["print"], "balanced");
        let mut custom = fast.clone();
        custom["fast_heat"] = json!(30);
        assert_eq!(dials(&k1c, &custom)["print"], "custom");
        custom["fast_heat"] = json!("on");
        custom["heat_scale"] = json!(3);
        assert_eq!(dials(&k1c, &custom)["print"], "custom");
        // the units: a K1C has none; its controller chips are what the hardware dial sets
        assert_eq!(expand("hardware", "emulated", &k1c).unwrap(), json!({"chips": "emulated"}));
        assert_eq!(expand("hardware", "simulated", &k1c).unwrap(), json!({"chips": "simulated"}));
        assert_eq!(expand("hardware", "mixed", &k1c).unwrap(), json!({"chips": null}));
        assert_eq!(dials(&k1c, &json!({"chips": "simulated"}))["hardware"], "simulated");
        // (a dial remembered but its setting gone: what the settings say)
        assert_eq!(dials(&k1c, &json!({"preset_hardware": "simulated"}))["hardware"], "mixed");
        assert!(expand("print", "fastest", &k1c).is_err());
    }

    #[test]
    fn units_by_model() {
        let models = machine::models();
        let find = |id: &str| models.as_array().unwrap().iter().find(|m| m["id"] == id).cloned().unwrap();
        let k3 = find("k3");
        let hi = find("hi");
        assert_eq!(expand("hardware", "emulated", &k3).unwrap(), json!({"feed_unit_emulation": "firmware"}));
        assert_eq!(expand("hardware", "emulated", &hi).unwrap()["cfs_emulation"], "firmware");
        assert_eq!(expand("hardware", "simulated", &hi).unwrap()["cfs_emulation"], "model");
        assert_eq!(expand("hardware", "mixed", &hi).unwrap()["cfs_emulation"], Value::Null);
        assert_eq!(dials(&hi, &json!({"cfs_emulation": "firmware"}))["hardware"], "emulated");
        assert_eq!(dials(&hi, &json!({"cfs_emulation": "model"}))["hardware"], "simulated");
        assert_eq!(dials(&hi, &json!({}))["hardware"], "mixed");
        let v = model_view(&hi, &json!({}));
        assert!(v["settings"].as_array().unwrap().iter().any(|s| s["key"] == "cfs_emulation"));
        assert!(!v["settings"].as_array().unwrap().iter().any(|s| s["key"] == "feed_unit_emulation"));
    }
}
