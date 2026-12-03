//! Hardware a user plugs into a printer that its maker never shipped with it (`scribbler
//! attach`, `detach`): an adapter in the printer's USB socket that gives a bus (USB to RS-485),
//! and filament units on that bus (a Creality CFS) - on any printer model. The printer gets the
//! hardware; the software on it that speaks to the unit is the user's.
//!
//! What there is to attach is data (attachments.json): adapters and the chips they are built
//! with (USB identity, Linux's driver), units and the bus they speak, and per board which
//! drivers its kernel has - a chip the printer's kernel cannot drive is refused with what it can.
//!
//! Kept with the printer (machine.json "attachments": {"adapters": [...], "units": [...]})
//! beside the USB sticks (`usb`); both are in the tree `scribbler attach ID` and the window show.
//! - An adapter is the emulator's `scribbler-usb-serial` (qemu/hw/arm/usb_adapter.c) on the
//!   board's user socket: by `-device` at a start, by `device_add` into a running printer (its
//!   kernel sees a cable being plugged in).
//! - A unit of kind "model" is our model of it on the adapter's line (creality_cfs.c), described
//!   in "NAME-boxes.txt"; of kind "firmware" it is an emulator of its own running the unit's own
//!   program (units.rs), started with the printer - so a firmware unit, and an adapter that has
//!   one, come with the next start.
//! - Attached boxes are numbered after the printer's own (`cfs=N`): `control ID cfs1a=out` and
//!   the status's "cfs" boxes are theirs as they are the built-in boxes'.
//! - `run/NAME.tap`: every byte on the adapter's line, with its direction and the machine's time.

use crate::board::Board;
use crate::machine::Machine;
use crate::qmp::{ask, Endpoints};
use crate::units::Unit;
use anyhow::{anyhow, bail, Result};
use serde_json::{json, Value};
use std::ffi::OsString;
use std::path::Path;
use std::time::Duration;

pub fn catalogue() -> Value {
    serde_json::from_str(include_str!("attachments.json")).expect("attachments.json")
}

/// The names the attached firmware units' emulators have among the printer's ("abox1": sockets, files).
const UNIT_IDS: [&str; 4] = ["abox1", "abox2", "abox3", "abox4"];
const MAX_ADAPTERS: usize = 4;

fn stored(m: &Machine, key: &str) -> Vec<Value> {
    m.meta["attachments"][key].as_array().cloned().unwrap_or_default()
}

fn store(m: &mut Machine, adapters: Vec<Value>, units: Vec<Value>) -> Result<()> {
    // (the file as it is now: the printer's run and its window write other keys)
    let mut fresh = Machine::open(&m.id)?;
    if adapters.is_empty() && units.is_empty() {
        if let Some(o) = fresh.meta.as_object_mut() {
            o.remove("attachments");
        }
    } else {
        fresh.meta["attachments"] = json!({"adapters": adapters, "units": units});
    }
    fresh.save()?;
    m.meta = fresh.meta;
    Ok(())
}

fn text<'a>(v: &'a Value, key: &str) -> &'a str {
    v[key].as_str().unwrap_or("")
}

/// What is known of the printer's kernel: {"kernel", "drivers", "how", "unknown"}.
pub fn kernel(m: &Machine) -> Value {
    let cat = catalogue();
    let k = &cat["kernels"][board_id(m)];
    let model = m.model();
    for line in k["lines"].as_array().into_iter().flatten() {
        if line["models"].as_array().is_some_and(|l| l.iter().any(|id| *id == model["id"])) {
            return line.clone();
        }
    }
    k.clone()
}

fn drives(kernel: &Value, driver: &str) -> bool {
    kernel["drivers"].as_array().is_some_and(|d| d.iter().any(|x| x == driver))
}

/// The chips of an adapter this kernel has a driver for, in the catalogue's order.
fn driven_chips(cat: &Value, adapter: &Value, kernel: &Value) -> Vec<String> {
    adapter["chips"].as_array().into_iter().flatten().filter_map(Value::as_str)
        .filter(|c| drives(kernel, text(&cat["chips"][*c], "driver"))).map(str::to_string).collect()
}

/// The bus of the board's emulator an adapter goes onto: the user socket's full-speed side where
/// the board has the two side by side, else the socket's own.
fn usb_bus(m: &Machine, board: &Board) -> Option<String> {
    let socket = board.usb_stick()?;
    Some(catalogue()["full_speed_bus"][board_id(m)].as_str().unwrap_or(socket).to_string())
}

/// The board's name in boards.json (and in the catalogue's tables).
fn board_id(m: &Machine) -> String {
    match m.model()["pad"].as_str().unwrap_or("") {
        "creality-hi" => "t113".into(),
        id => id.to_string(),
    }
}

fn name_ok(name: &str) -> bool {
    let b = name.as_bytes();
    !b.is_empty() && b.len() <= 16 && b[0].is_ascii_lowercase() && b.iter().all(|c| c.is_ascii_lowercase() || c.is_ascii_digit())
        && !name.starts_with("usb") && !name.starts_with("abox") && !matches!(name, "pad" | "mcu" | "rs485" | "unit" | "lite" | "mini")
        && !(name.starts_with("box") && name.len() == 4)
}

/// "emulated" and "simulated" are taken as the words `cfs_emulation` uses.
fn kind_of(word: &str) -> Result<&'static str> {
    match word {
        "model" | "simulated" | "" => Ok("model"),
        "firmware" | "emulated" => Ok("firmware"),
        other => bail!("kind: model (our model of the unit answers the bus) or firmware (the unit's own program in an emulated chip), not \"{other}\""),
    }
}

/// The printer's own boxes come first in the numbering.
fn own_boxes(m: &Machine) -> usize {
    crate::cfs::count(&m.model(), &m.meta["settings"])
}

/// The attached units with their number among the printer's boxes ("cfsN") and, on their bus, their
/// place among the units of their kind (from 0).
struct Placed {
    unit: Value,
    number: usize,
    local: usize,
    /// among all attached firmware units (its emulator's name)
    firmware_at: Option<usize>,
}

fn placed(m: &Machine) -> Vec<Placed> {
    let own = own_boxes(m);
    let units = stored(m, "units");
    let mut out = Vec::new();
    let mut fw = 0;
    for (i, u) in units.iter().enumerate() {
        let local = units[..i].iter().filter(|o| o["to"] == u["to"] && o["kind"] == u["kind"]).count();
        let firmware_at = (u["kind"] == "firmware").then(|| { fw += 1; fw - 1 });
        out.push(Placed { unit: u.clone(), number: own + i + 1, local, firmware_at });
    }
    out
}

/// A unit's slots as `cfs_slots` words for box `local` + 1 ("A=pla/FF0000,B=none" -> "1A=pla/FF0000,1B=none").
fn slots_words(slots: &str, local: usize) -> String {
    slots.split([',', ' ']).filter(|w| !w.is_empty()).map(|w| format!("{}{w}", local + 1)).collect::<Vec<_>>().join(",")
}

/// The model and settings the box code (cfs.rs, units.rs) is asked with for the units of one kind on one bus.
fn as_boxes(cat: &Value, units: &[&Placed]) -> (Value, Value) {
    let c = &cat["units"]["cfs"];
    let model = json!({"cfs": {"version": c["version"], "self_start_s": c["self_start_s"]}});
    let slots: Vec<String> = units.iter().map(|p| slots_words(text(&p.unit, "slots"), p.local)).filter(|s| !s.is_empty()).collect();
    (model, json!({"cfs": units.len(), "cfs_slots": slots.join(",")}))
}

fn boxes_file(adapter: &str) -> String { format!("{adapter}-boxes.txt") }
fn store_file(adapter: &str) -> String { format!("{adapter}-state.txt") }
pub fn tap_file(adapter: &str) -> String { format!("{adapter}.tap") }

/// The emulator's unit for an attached firmware box: `described` is how units.rs describes and
/// starts it (its place on its own bus), `prefix` the control words that are its.
fn firmware_unit(m: &Machine, p: &Placed) -> Option<(Unit, String)> {
    let at = p.firmware_at?;
    let id = *UNIT_IDS.get(at)?;
    // (its lag's place in the shared clock: after the printer's own units)
    let index = (own_boxes(m) + 1 + at).min(7) as u32;
    Some((Unit { id, board: "cfs", index, loader: crate::units::LOADER_CFS, package_dir: "cfs", hardware: "cfs0_050_G30", prefix: format!("cfs{}", p.local + 1) },
          format!("cfs{}", p.number)))
}

/// A firmware unit's program: of the printer's own package where it has one, else of any package
/// unpacked here that has (a Hi's or a K2's).
fn program(m: &Machine, u: &Unit) -> Result<std::path::PathBuf> {
    if let Ok(p) = m.units_program(u) {
        return Ok(p);
    }
    let root = crate::hardware_mods::program_root(u.package_dir, u.hardware);
    crate::units::program(u, &m.dir, root.as_deref()).map_err(|_| anyhow!(
        "the CFS's own program (cfs0_050_G30-...bin) is in no firmware package unpacked on this computer: it comes with a Creality Hi's or K2's \
         firmware (make such a printer once, or put the file into {}); kind=model needs none", m.dir.join(crate::units::programs_dir(u)).display()))
}

/// The attached firmware units to start before the board, each with its program, description and
/// loader written: (unit, program). The runner starts their emulators as it starts the printer's own units'.
pub fn start_units(m: &Machine, run: &Path) -> Result<Vec<(Unit, std::path::PathBuf)>> {
    let cat = catalogue();
    let all = placed(m);
    let mut out = Vec::new();
    for p in &all {
        let Some((u, _)) = firmware_unit(m, p) else { continue };
        let program = program(m, &u)?;
        let version: String = program.file_name().unwrap_or_default().to_string_lossy().chars().take(25).collect();
        let same: Vec<&Placed> = all.iter().filter(|o| o.unit["to"] == p.unit["to"] && o.unit["kind"] == "firmware").collect();
        let (model, settings) = as_boxes(&cat, &same);
        let boxes = crate::cfs::description(&model, &settings).unwrap_or_default();
        std::fs::write(m.dir.join(crate::units::desc_file(&u)), crate::units::description(&u, &model, &settings, &version, &boxes))?;
        std::fs::write(run.join(crate::units::loader_file(&u)), u.loader)?;
        out.push((u, program));
    }
    Ok(out)
}

/// The properties of an adapter's device in the board's emulator; the boxes' description is written.
fn device(m: &Machine, board: &Board, run: &Path, a: &Value) -> Result<Value> {
    let cat = catalogue();
    let name = text(a, "name");
    let Some(bus) = usb_bus(m, board) else { bail!("this printer's board ({}) has no USB socket in the emulator", board.name()) };
    let all = placed(m);
    let models: Vec<&Placed> = all.iter().filter(|p| text(&p.unit, "to") == name && p.unit["kind"] == "model").collect();
    let mut d = json!({"driver": "scribbler-usb-serial", "id": name, "bus": bus, "chip": a["chip"],
                       "line-baud": a["baud"].as_u64().unwrap_or(230400), "tap": run.join(tap_file(name)).display().to_string()});
    if !models.is_empty() {
        let (model, settings) = as_boxes(&cat, &models);
        let file = m.dir.join(boxes_file(name));
        std::fs::write(&file, crate::cfs::description(&model, &settings).unwrap_or_default())?;
        d["boxes"] = json!(file.display().to_string());
        d["store"] = json!(m.dir.join(store_file(name)).display().to_string());
    }
    let far: Vec<&str> = all.iter().filter(|p| text(&p.unit, "to") == name).filter_map(|p| firmware_unit(m, p)).map(|(u, _)| u.id).collect();
    if !far.is_empty() {
        d["units"] = json!(far.join(":"));
    }
    Ok(d)
}

/// What a start gives the board's emulator for the attachments: the lines to the firmware units
/// (their emulators are running by now) and the adapters' devices.
pub fn start_args(m: &Machine, board: &Board, run: &Path, ends: &mut Endpoints, say: &dyn Fn(&str)) -> Vec<OsString> {
    let mut args: Vec<OsString> = Vec::new();
    for p in placed(m) {
        if let Some((u, _)) = firmware_unit(m, &p) {
            args.push("-chardev".into());
            args.push(ends.get(u.id).qemu_chardev(u.id, 500).into());
        }
    }
    for a in stored(m, "adapters") {
        let _ = std::fs::remove_file(run.join(tap_file(text(&a, "name"))));
        match device(m, board, run, &a) {
            Ok(d) => {
                let mut line = String::from("scribbler-usb-serial");
                for (k, v) in d.as_object().into_iter().flatten().filter(|(k, _)| *k != "driver") {
                    let v = v.as_str().map(str::to_string).unwrap_or_else(|| v.to_string());
                    line += &format!(",{k}={}", v.replace(',', ",,"));
                }
                args.push("-device".into());
                args.push(line.into());
            }
            Err(e) => say(&format!("the adapter {} is not plugged in at this start: {e:#}", text(&a, "name"))),
        }
    }
    args
}

fn plugged_ids(m: &Machine) -> Option<Vec<String>> {
    let pad = m.endpoints().find("pad-qmp").filter(|_| m.running())?;
    Some(ask(&pad, "qom-list", json!({"path": "/machine/peripheral"})).ok()
        .and_then(|v| v.as_array().map(|a| a.iter().filter_map(|x| x["name"].as_str().map(str::to_string)).collect())).unwrap_or_default())
}

fn plug_now(m: &Machine, a: &Value) -> Result<()> {
    let board = m.board()?;
    let pad = m.endpoints().find("pad-qmp").ok_or_else(|| anyhow!("the printer's emulator does not answer"))?;
    let d = device(m, &board, &m.run_dir(), a)?;
    ask(&pad, "device_add", d).map(|_| ()).map_err(|e| {
        let t = format!("{e:#}");
        if t.contains("scribbler-usb-serial") && (t.contains("not a valid device") || t.contains("not found")) {
            anyhow!("this printer's emulator has no such adapter (it was built before adapters): remembered, but update the emulators")
        } else if t.contains("usb-bus") {
            anyhow!("this printer was started without its USB socket: stop and start it, the adapter is then plugged in")
        } else {
            anyhow!("the emulator did not take the adapter: {t}")
        }
    })
}

fn unplug_now(m: &Machine, name: &str) -> Result<()> {
    let pad = m.endpoints().find("pad-qmp").ok_or_else(|| anyhow!("the printer's emulator does not answer"))?;
    ask(&pad, "device_del", json!({"id": name}))?;
    for _ in 0..50 {
        if !plugged_ids(m).unwrap_or_default().iter().any(|i| i == name) {
            return Ok(());
        }
        std::thread::sleep(Duration::from_millis(100));
    }
    bail!("the emulator did not let go of the adapter {name}")
}

fn has_firmware_units(m: &Machine, adapter: &str) -> bool {
    stored(m, "units").iter().any(|u| text(u, "to") == adapter && u["kind"] == "firmware")
}

/// After the units of a plugged adapter changed: pulled and put back, as a person would.
fn replug(m: &Machine, adapter: &Value, say: &dyn Fn(&str)) -> Result<()> {
    let name = text(adapter, "name");
    let Some(ids) = plugged_ids(m) else { return Ok(()) };
    if has_firmware_units(m, name) {
        say("a unit that runs its own program is started with the printer: the bus is as it now says from the next start");
        return Ok(());
    }
    if ids.iter().any(|i| i == name) {
        unplug_now(m, name)?;
    }
    plug_now(m, adapter)?;
    say(&format!("the adapter {name} was pulled out and put back with its units as they now are: the printer sees the cable plugged in again"));
    Ok(())
}

/// Attaches an adapter ("usb-rs485") or a unit ("cfs") by the words of the command line (`key=value`, "force").
pub fn attach(m: &mut Machine, what: &str, words: &[&str], say: &dyn Fn(&str)) -> Result<Value> {
    let cat = catalogue();
    let option = |key: &str| words.iter().find_map(|a| a.strip_prefix(key).and_then(|v| v.strip_prefix('=')));
    let force = words.contains(&"force");
    for w in words {
        let known: &[&str] = if cat["adapters"][what].is_object() { &["chip", "name", "baud"] } else { &["to", "kind", "slots", "name"] };
        if *w != "force" && !known.iter().any(|k| w.starts_with(&format!("{k}="))) {
            bail!("\"{w}\"? {what} takes {}", known.iter().map(|k| format!("{k}=")).collect::<Vec<_>>().join(" "));
        }
    }
    let (mut adapters, mut units) = (stored(m, "adapters"), stored(m, "units"));
    let taken = |n: &str| adapters.iter().chain(units.iter()).any(|x| text(x, "name") == n);
    if let Some(ad) = cat["adapters"][what].as_object() {
        let ad = Value::Object(ad.clone());
        let board = m.board()?;
        if usb_bus(m, &board).is_none() {
            bail!("this printer's board ({}) has no USB socket in the emulator", board.name());
        }
        if adapters.len() >= MAX_ADAPTERS {
            bail!("{MAX_ADAPTERS} adapters are plugged in already");
        }
        let k = kernel(m);
        let driven = driven_chips(&cat, &ad, &k);
        let chips: Vec<&str> = ad["chips"].as_array().into_iter().flatten().filter_map(Value::as_str).collect();
        let chip = match option("chip") {
            Some(c) if !chips.contains(&c) => bail!("chip: {} - not \"{c}\"", chips.join(", ")),
            Some(c) => c.to_string(),
            None => match driven.first() {
                Some(c) => c.clone(),
                None if k["unknown"] == true => chips[0].to_string(),
                None => bail!("this printer's kernel ({}) has a driver for none of the chips a {} is built with ({}): the printer would see a USB device and make no serial port of it. \
                               `chip=NAME force` plugs one in all the same", text(&k, "kernel"), text(&ad, "name"), chips.join(", ")),
            },
        };
        let driver = text(&cat["chips"][&chip], "driver");
        if k["unknown"] == true {
            say(&format!("which drivers this printer's kernel has is not known here: {chip} is plugged in; `dmesg` on the printer says whether a serial port came of it"));
        } else if !drives(&k, driver) {
            let has = if driven.is_empty() { "none of this adapter's chips".to_string() } else { driven.join(", ") };
            if !force {
                bail!("this printer's kernel ({}) has no driver for {chip} ({driver}); it has {has}. `force` plugs it in all the same (for a kernel module of your own)", text(&k, "kernel"));
            }
            say(&format!("this printer's kernel ({}) has no driver for {chip} ({driver}): plugged in all the same, as you said", text(&k, "kernel")));
        }
        let name = match option("name") {
            Some(n) if !name_ok(n) => bail!("name: a lower-case letter, then letters and digits, 16 at most (and not a name the emulators use): not \"{n}\""),
            Some(n) if taken(n) => bail!("there is a \"{n}\" already"),
            Some(n) => n.to_string(),
            None => (b'a'..=b'z').map(|c| format!("{}{}", text(&ad, "bus"), c as char)).find(|n| !taken(n)).unwrap(),
        };
        let baud = match option("baud") {
            Some(b) => b.parse::<u64>().ok().filter(|b| *b <= 3_000_000).ok_or_else(|| anyhow!("baud: the line's rate (230400), or 0 for any"))?,
            None => ad["baud"].as_u64().unwrap_or(230400),
        };
        let a = json!({"name": name, "type": what, "chip": chip, "port": "usb", "baud": baud});
        if m.running() {
            plug_now(m, &a)?;
            say(&format!("{name}: a {} ({}) is plugged into the USB socket; the printer sees it now", text(&ad, "name"), text(&cat["chips"][&chip], "name")));
        } else {
            say(&format!("{name}: a {} ({}), in the USB socket when the printer is started", text(&ad, "name"), text(&cat["chips"][&chip], "name")));
        }
        adapters.push(a.clone());
        store(m, adapters, units)?;
        return Ok(a);
    }
    let Some(unit) = cat["units"][what].as_object().map(|u| Value::Object(u.clone())) else {
        bail!("\"{what}\"? An adapter ({}) or a unit ({})", cat["adapters"].as_object().unwrap().keys().cloned().collect::<Vec<_>>().join(", "),
              cat["units"].as_object().unwrap().keys().cloned().collect::<Vec<_>>().join(", "));
    };
    let to = match option("to") {
        Some(t) => t.to_string(),
        None if adapters.len() == 1 => text(&adapters[0], "name").to_string(),
        None if adapters.is_empty() => bail!("a {what} wants a bus: attach an adapter first (scribbler attach ID usb-rs485)"),
        None => bail!("to=NAME: which bus ({})", adapters.iter().map(|a| text(a, "name")).collect::<Vec<_>>().join(", ")),
    };
    let Some(adapter) = adapters.iter().find(|a| text(a, "name") == to).cloned() else { bail!("no adapter \"{to}\" (scribbler attach ID shows them)") };
    if cat["adapters"][text(&adapter, "type")]["bus"] != unit["bus"] {
        bail!("a {what} speaks {}; {to} is a {} bus", text(&unit, "bus"), text(&cat["adapters"][text(&adapter, "type")], "bus"));
    }
    let on_bus = units.iter().filter(|u| text(u, "to") == to).count();
    if on_bus as u64 >= unit["max_on_bus"].as_u64().unwrap_or(1) {
        bail!("{to} has {on_bus} units already: no more on one bus");
    }
    if own_boxes(m) + units.len() >= 4 {
        bail!("four boxes at most on one printer (its own and the attached)");
    }
    let kind = kind_of(option("kind").unwrap_or(""))?;
    if kind == "firmware" && units.iter().filter(|u| u["kind"] == "firmware").count() >= UNIT_IDS.len() {
        bail!("{} units that run their own program at most", UNIT_IDS.len());
    }
    let slots = normal_slots(option("slots").unwrap_or(""), unit["slots"].as_u64().unwrap_or(4) as u8).map_err(|e| anyhow!(e))?;
    let name = match option("name") {
        Some(n) if !name_ok(n) => bail!("name: a lower-case letter, then letters and digits, 16 at most: not \"{n}\""),
        Some(n) if taken(n) => bail!("there is a \"{n}\" already"),
        Some(n) => n.to_string(),
        None => (1..).map(|i| format!("{what}{}", (b'a' + i as u8 - 1) as char)).find(|n| !taken(n)).unwrap(),
    };
    let u = json!({"name": name, "type": what, "to": to, "kind": kind, "slots": slots});
    units.push(u.clone());
    store(m, adapters, units)?;
    let number = placed(m).iter().find(|p| text(&p.unit, "name") == name).map(|p| p.number).unwrap_or(0);
    if kind == "firmware" {
        let p = placed(m);
        if let Some((fu, _)) = p.iter().find(|p| text(&p.unit, "name") == name).and_then(|p| firmware_unit(m, p)) {
            if let Err(e) = program(m, &fu) {
                say(&format!("note: {e:#}"));
            }
        }
    }
    say(&format!("{name}: a {} on {to} ({}), box {number} of this printer: `scribbler control ID cfs{number}a=out` and the like are the person at it",
                 text(&unit, "name"), if kind == "model" { "our model of it" } else { "its own program in an emulated chip" }));
    // (an attached box is not joined to the simulated machine yet, even where the printer's own boxes are)
    say("filament path: none - an attached unit runs electrically (motors, switches, tags); what it feeds reaches no head of the simulated machine");
    if m.running() {
        replug(m, &adapter, say)?;
    }
    Ok(u)
}

/// "a=pla/FF0000/80,B=none" checked and made tidy ("A=pla/FF0000/80,B=none").
fn normal_slots(slots: &str, n: u8) -> Result<String, String> {
    let mut out = Vec::new();
    for w in slots.split([',', ' ']).filter(|w| !w.is_empty()) {
        let (slot, what) = w.split_once('=').ok_or(format!("slots: \"{w}\"? SLOT=WHAT, as A=pla/FF0000/80, B=unknown, C=none"))?;
        let s = slot.to_uppercase();
        if s.len() != 1 || !(b'A'..b'A' + n).contains(&s.as_bytes()[0]) {
            return Err(format!("slots: \"{w}\"? the slot is A to {}", (b'A' + n - 1) as char));
        }
        crate::cfs::slot_words(what, 1).map_err(|e| format!("slots: {e}"))?;
        out.push(format!("{s}={what}"));
    }
    Ok(out.join(","))
}

/// Takes an adapter (with its units) or one unit away.
pub fn detach(m: &mut Machine, name: &str, say: &dyn Fn(&str)) -> Result<Value> {
    let (mut adapters, mut units) = (stored(m, "adapters"), stored(m, "units"));
    if let Some(i) = adapters.iter().position(|a| text(a, "name") == name) {
        let gone = adapters.remove(i);
        let with: Vec<String> = units.iter().filter(|u| text(u, "to") == name).map(|u| text(u, "name").to_string()).collect();
        if plugged_ids(m).is_some_and(|ids| ids.iter().any(|i| i == name)) {
            unplug_now(m, name)?;
            say(&format!("{name} is pulled out: the printer sees the cable go"));
            if has_firmware_units(m, name) {
                say("its units' emulators run on until the printer is stopped; nothing is connected to them");
            }
        }
        units.retain(|u| text(u, "to") != name);
        store(m, adapters, units)?;
        for f in [boxes_file(name), store_file(name)] {
            let _ = std::fs::remove_file(m.dir.join(f));
        }
        say(&format!("{name} is detached{}", if with.is_empty() { String::new() } else { format!(", and with it {}", with.join(", ")) }));
        return Ok(gone);
    }
    let Some(i) = units.iter().position(|u| text(u, "name") == name) else {
        bail!("nothing attached is called \"{name}\" (scribbler attach ID shows what is)");
    };
    let gone = units.remove(i);
    let adapter = adapters.iter().find(|a| text(a, "name") == text(&gone, "to")).cloned();
    let was_firmware = gone["kind"] == "firmware";
    store(m, adapters, units)?;
    say(&format!("{name} is detached"));
    if m.running() {
        if was_firmware {
            say("it ran its own program: the bus is without it from the next start");
        } else if let Some(a) = adapter {
            replug(m, &a, say)?;
        }
    }
    Ok(gone)
}

/// What the printer's Linux made of the USB devices: lines "VID:PID DEVNUM PATH NODES..." through our adb.
fn kernel_sees(m: &Machine) -> Result<Vec<(String, u64, String, Vec<String>)>, String> {
    if crate::adb::port(m).is_none() && crate::adb::uart_port(m).is_none() {
        return Err("the printer was made without adb".into());
    }
    let script = "for d in /sys/bus/usb/devices/*; do [ -f $d/idVendor ] || continue; \
                  t=$(ls -d $d/*/ttyUSB* $d/*/tty/ttyACM* $d/*/net/can* 2>/dev/null | sed 's|.*/||' | tr '\\n' ' '); \
                  echo SCRIBBLER-ATT $(cat $d/idVendor):$(cat $d/idProduct) $(cat $d/devnum) ${d##*/} $t; done";
    let (tx, rx) = std::sync::mpsc::channel();
    let id = m.id.clone();
    std::thread::spawn(move || {
        let r = Machine::open(&id).and_then(|m| crate::adb::Connection::to(&m)).and_then(|c| c.run(script));
        let _ = tx.send(r);
    });
    match rx.recv_timeout(Duration::from_secs(10)) {
        Ok(Ok(out)) => Ok(String::from_utf8_lossy(&out).lines().filter_map(|l| {
            let w: Vec<&str> = l.trim().strip_prefix("SCRIBBLER-ATT ")?.split_whitespace().collect();
            Some((w.first()?.to_string(), w.get(1)?.parse().ok()?, w.get(2)?.to_string(), w[3..].iter().map(|s| s.to_string()).collect()))
        }).collect()),
        Ok(Err(e)) => Err(format!("adb: {e:#}")),
        Err(_) => Err("adb did not answer in 10 s".into()),
    }
}

/// The tree: the printer's ports, what is in them, the buses and the units on them. `ask_printer`:
/// also what the running printer's Linux made of each adapter (through adb: slow).
pub fn tree(m: &Machine, ask_printer: bool) -> Value {
    let cat = catalogue();
    let board = m.board().ok();
    let ids = plugged_ids(m);
    let pad = m.endpoints().find("pad-qmp").filter(|_| ids.is_some());
    let k = kernel(m);
    let all = placed(m);
    let adapters = stored(m, "adapters");
    let sees = if ask_printer && ids.is_some() && !adapters.is_empty() { Some(kernel_sees(m)) } else { None };
    let path = false;
    let adapters: Vec<Value> = adapters.into_iter().map(|mut a| {
        let name = text(&a, "name").to_string();
        let chip = cat["chips"][text(&a, "chip")].clone();
        a["chip_name"] = chip["name"].clone();
        a["usb"] = chip["usb"].clone();
        a["driver"] = chip["driver"].clone();
        a["driven"] = if k["unknown"] == true { Value::Null } else { json!(drives(&k, text(&chip, "driver"))) };
        a["bus"] = cat["adapters"][text(&a, "type")]["bus"].clone();
        a["plugged"] = ids.as_ref().map(|i| json!(i.contains(&name))).unwrap_or(Value::Null);
        if a["plugged"] == true {
            a["tap"] = json!(m.run_dir().join(tap_file(&name)).display().to_string());
            if let Some(st) = pad.as_ref().and_then(|p| ask(p, "qom-get", json!({"path": format!("/machine/peripheral/{name}"), "property": "status"})).ok())
                .and_then(|v| serde_json::from_str::<Value>(v.as_str()?).ok()) {
                match &sees {
                    Some(Ok(list)) => {
                        let mine = list.iter().find(|(usb, num, _, _)| *usb == text(&chip, "usb") && Some(*num) == st["address"].as_u64());
                        a["node"] = match mine {
                            Some((_, _, _, nodes)) if !nodes.is_empty() => json!(nodes.iter().map(|n| format!("/dev/{n}")).collect::<Vec<_>>().join(" ")),
                            Some((_, _, at, _)) => { a["node_note"] = json!(format!("the printer's Linux has the USB device ({at}) and made no serial port of it: no driver took it")); Value::Null }
                            None => { a["node_note"] = json!("the printer's Linux has not seen the USB device (yet)"); Value::Null }
                        };
                    }
                    Some(Err(why)) => a["node_note"] = json!(format!("the printer was not asked ({why})")),
                    None => {}
                }
                a["line"] = st;
            }
        }
        a["units"] = json!(all.iter().filter(|p| text(&p.unit, "to") == name).map(|p| {
            let mut u = p.unit.clone();
            u["number"] = json!(p.number);
            u["control"] = json!(format!("cfs{}", p.number));
            u["filament_path"] = json!(path);
            if let Some((fu, _)) = firmware_unit(m, p) {
                u["emulator"] = json!(fu.id);
                u["console"] = json!(m.run_dir().join(crate::units::console_file(&fu)).display().to_string());
                u["running"] = json!(m.endpoints().find(&format!("{}-qmp", fu.id)).is_some() && ids.is_some());
            }
            u
        }).collect::<Vec<_>>());
        a
    }).collect();
    json!({"running": ids.is_some(), "socket": board.as_ref().and_then(|b| usb_bus(m, b)), "kernel": k, "adapters": adapters,
           "own_boxes": own_boxes(m),
           "note": if board.as_ref().and_then(|b| usb_bus(m, b)).is_none() { json!("this printer's board has no USB socket in the emulator") } else { Value::Null }})
}

/// The tree as lines for a terminal.
pub fn tree_lines(m: &Machine, t: &Value, sticks: &Value) -> Vec<String> {
    let mut out = Vec::new();
    let k = &t["kernel"];
    out.push(format!("{} - {}", m.name(), if t["running"] == true { "running" } else { "off" }));
    out.push(format!("kernel: {}; adapter drivers: {}", text(k, "kernel"),
                     if k["unknown"] == true { "not known here".to_string() } else { k["drivers"].as_array().into_iter().flatten().filter_map(Value::as_str).collect::<Vec<_>>().join(", ") }));
    if let Some(n) = t["note"].as_str() {
        out.push(n.to_string());
        return out;
    }
    out.push("USB socket".to_string());
    for s in sticks["sticks"].as_array().into_iter().flatten() {
        out.push(format!("  {}  stick \"{}\" ({} {})", text(s, "slot"), text(s, "name"), text(s, "kind"), text(s, "path")));
    }
    for a in t["adapters"].as_array().into_iter().flatten() {
        let state = match a["plugged"].as_bool() {
            Some(true) => "plugged in".to_string(),
            Some(false) => "NOT in the running printer: from the next start".to_string(),
            None => "in the socket at the next start".to_string(),
        };
        out.push(format!("  {}  {} adapter, {} ({}, Linux's {}{}) - {state}", text(a, "name"), text(a, "type"), text(a, "chip_name"), text(a, "usb"), text(a, "driver"),
                         if a["driven"] == false { ": NOT in this kernel" } else { "" }));
        if let Some(n) = a["node"].as_str() {
            out.push(format!("      the printer's Linux: {n}"));
        }
        if let Some(n) = a["node_note"].as_str() {
            out.push(format!("      {n}"));
        }
        if a["line"].is_object() {
            let l = &a["line"];
            out.push(format!("      line: {} baud wanted, {} set by the printer{}; {} bytes out, {} in, {} lost; tap {}", l["line_baud"], l["baud"],
                             if l["passing"] == true { "" } else { " (nothing passes)" }, l["to_line"], l["from_line"], l["dropped"], text(a, "tap")));
        }
        out.push(format!("    bus {} ({}, {} baud)", text(a, "name"), text(a, "bus"), a["baud"]));
        let units = a["units"].as_array().cloned().unwrap_or_default();
        if units.is_empty() {
            out.push("      (no unit: scribbler attach ID cfs to=".to_string() + text(a, "name") + ")");
        }
        for u in units {
            out.push(format!("      {}  {} as {}, box {} (control words {}a=out ...){}{}", text(&u, "name"), text(&u, "type"),
                             if u["kind"] == "firmware" { "its own program" } else { "our model" }, u["number"], text(&u, "control"),
                             if text(&u, "slots").is_empty() { String::new() } else { format!(", slots {}", text(&u, "slots")) },
                             if u["filament_path"] == true { "" } else { "; filament path: none" }));
            if let Some(c) = u["console"].as_str() {
                out.push(format!("          its console: {c}{}", if u["running"] == true { "" } else { " (not running)" }));
            }
        }
    }
    if t["adapters"].as_array().is_none_or(|a| a.is_empty()) && sticks["sticks"].as_array().is_none_or(|a| a.is_empty()) {
        out.push("  (nothing: scribbler attach ID usb-rs485, scribbler usb ID plug FILE)".to_string());
    }
    if t["own_boxes"].as_u64().unwrap_or(0) > 0 {
        out.push(format!("built in: {} filament box(es) on the printer's own bus (the setting cfs=)", t["own_boxes"]));
    }
    out
}

/// The catalogue as lines: adapters, chips, units, and each board's kernel.
pub fn catalogue_lines() -> Vec<String> {
    let cat = catalogue();
    let mut out = vec!["adapters:".to_string()];
    for (id, a) in cat["adapters"].as_object().into_iter().flatten() {
        out.push(format!("  {id:<10} {} - chips {}", text(a, "name"), a["chips"].as_array().into_iter().flatten().filter_map(Value::as_str).collect::<Vec<_>>().join(", ")));
    }
    out.push("chips:".to_string());
    for (id, c) in cat["chips"].as_object().into_iter().flatten() {
        out.push(format!("  {id:<10} {} (USB {}), Linux's driver {} ({}), /dev/{}N", text(c, "name"), text(c, "usb"), text(c, "driver"), text(c, "config"), text(c, "node")));
    }
    out.push("units:".to_string());
    for (id, u) in cat["units"].as_object().into_iter().flatten() {
        out.push(format!("  {id:<10} {} - on {}, kinds {}", text(u, "name"), text(u, "bus"), u["kinds"].as_array().into_iter().flatten().filter_map(Value::as_str).collect::<Vec<_>>().join(", ")));
    }
    out.push("the printers' kernels (which adapter drivers they have):".to_string());
    let line = |name: &str, k: &Value| format!("  {name:<28} {}: {} [{}]", text(k, "kernel"),
        if k["unknown"] == true { "not known".to_string() } else { k["drivers"].as_array().into_iter().flatten().filter_map(Value::as_str).collect::<Vec<_>>().join(", ") }, text(k, "how"));
    for (id, k) in cat["kernels"].as_object().into_iter().flatten() {
        let name = Board::by_id(id).map(|b| b.name().to_string()).unwrap_or_else(|| id.clone());
        out.push(line(&name, k));
        for l in k["lines"].as_array().into_iter().flatten() {
            out.push(line(&format!("  {}", l["models"].as_array().into_iter().flatten().filter_map(Value::as_str).collect::<Vec<_>>().join(", ")), l));
        }
    }
    out
}

/// The attached boxes into the status's "cfs" (after the printer's own), as the window reads them.
pub fn status(m: &Machine, s: &mut Value) {
    let all = placed(m);
    if all.is_empty() && stored(m, "adapters").is_empty() {
        return;
    }
    let Some(ids) = plugged_ids(m) else { return };
    let pad = m.endpoints().find("pad-qmp");
    for p in &all {
        let st = if let Some((u, _)) = firmware_unit(m, p) {
            m.endpoints().find(&format!("{}-qmp", u.id)).and_then(|e| ask(&e, "qom-get", json!({"path": "/machine", "property": "status"})).ok())
                .and_then(|v| serde_json::from_str::<Value>(v.as_str()?).ok()).map(|st| crate::units::as_box(&st, "cfs")).unwrap_or(Value::Null)
        } else if ids.iter().any(|i| i == text(&p.unit, "to")) {
            pad.as_ref().and_then(|e| ask(e, "qom-get", json!({"path": format!("/chardevs/{}-bus", text(&p.unit, "to")), "property": "cfs-status"})).ok())
                .and_then(|v| serde_json::from_str::<Value>(v.as_str()?).ok()).map(|st| st["boxes"][p.local].clone()).unwrap_or(Value::Null)
        } else {
            Value::Null
        };
        if !s["cfs"].is_object() {
            s["cfs"] = json!({"at_toolhead": 0, "boxes": []});
        }
        if let Some(list) = s["cfs"]["boxes"].as_array_mut() {
            while list.len() < p.number {
                list.push(Value::Null);
            }
            let mut st = st;
            if st.is_object() {
                st["attached"] = json!(text(&p.unit, "name"));
            }
            list[p.number - 1] = st;
        }
    }
}

/// Of what a person does ("cfs1a=out fan0=blocked"), the words for attached boxes are done; the rest comes back.
pub fn control(m: &Machine, words: &str) -> Result<String> {
    let all = placed(m);
    if all.is_empty() {
        return Ok(words.to_string());
    }
    let mut rest = Vec::new();
    for w in words.split_whitespace() {
        let lw = w.to_lowercase();
        let mine = all.iter().find(|p| {
            let pre = format!("cfs{}", p.number);
            lw.starts_with(&format!("{pre}=")) || (lw.starts_with(&pre) && lw.as_bytes().get(pre.len() + 1) == Some(&b'='))
        });
        let Some(p) = mine else { rest.push(w); continue };
        let tail = &lw[format!("cfs{}", p.number).len()..];
        if firmware_unit(m, p).is_some() {
            let (u, _) = firmware_unit(m, p).unwrap();
            let own = m.endpoints().find(&format!("{}-qmp", u.id)).ok_or_else(|| anyhow!("the printer is not running"))?;
            ask(&own, "qom-set", json!({"path": "/machine", "property": "control", "value": format!("cfs1{tail}")}))?;
        } else {
            let pad = m.endpoints().find("pad-qmp").ok_or_else(|| anyhow!("the printer is not running"))?;
            ask(&pad, "qom-set", json!({"path": format!("/chardevs/{}-bus", text(&p.unit, "to")), "property": "cfs-control", "value": format!("cfs{}{tail}", p.local + 1)}))
                .map_err(|e| anyhow!("{}: its adapter {} is not in the running printer ({e:#})", text(&p.unit, "name"), text(&p.unit, "to")))?;
        }
    }
    Ok(rest.join(" "))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn the_catalogue_holds_together() {
        let cat = catalogue();
        for (_, a) in cat["adapters"].as_object().unwrap() {
            for c in a["chips"].as_array().unwrap() {
                assert!(cat["chips"][c.as_str().unwrap()]["driver"].is_string(), "{c}");
            }
        }
        for (id, k) in cat["kernels"].as_object().unwrap() {
            assert!(Board::by_id(id).is_some(), "{id}");
            assert!(k["drivers"].is_array());
        }
        // what each kernel line takes of a USB-RS485 adapter, first choice first
        let ad = &cat["adapters"]["usb-rs485"];
        assert_eq!(driven_chips(&cat, ad, &cat["kernels"]["t113"]), ["ch340"]);
        assert_eq!(driven_chips(&cat, ad, &cat["kernels"]["k1"]), ["ch340", "cdc-acm"]);
        assert_eq!(driven_chips(&cat, ad, &cat["kernels"]["k1"]["lines"][0]), ["cdc-acm"]);
        assert_eq!(driven_chips(&cat, ad, &cat["kernels"]["rk3562"]).len(), 4);
    }

    #[test]
    fn names_slots_kinds() {
        assert!(name_ok("rs485a") && name_ok("mybus2") && !name_ok("usb1") && !name_ok("Bus") && !name_ok("box1") && !name_ok("abox1") && !name_ok(""));
        assert_eq!(kind_of("emulated").unwrap(), "firmware");
        assert_eq!(kind_of("simulated").unwrap(), "model");
        assert!(kind_of("real").is_err());
        assert_eq!(normal_slots("a=pla/FF0000/80,B=none c=unknown", 4).unwrap(), "A=pla/FF0000/80,B=none,C=unknown");
        assert!(normal_slots("E=pla", 4).is_err() && normal_slots("A=wood", 4).is_err());
        assert_eq!(slots_words("A=pla/FF0000,B=none", 1), "2A=pla/FF0000,2B=none");
        // two boxes of one kind on a bus, as cfs.rs describes them
        let cat = catalogue();
        let a = Placed { unit: json!({"to": "rs485a", "kind": "model", "slots": "B=none"}), number: 1, local: 0, firmware_at: None };
        let b = Placed { unit: json!({"to": "rs485a", "kind": "model", "slots": ""}), number: 2, local: 1, firmware_at: None };
        let (model, settings) = as_boxes(&cat, &[&a, &b]);
        let d = crate::cfs::description(&model, &settings).unwrap();
        assert!(d.contains("selfstart 5\n") && d.contains("slot 1 B none\n") && d.contains("slot 2 B AB124"), "{d}");
        assert_eq!(d.lines().filter(|l| l.starts_with("box ")).count(), 2);
    }
}
