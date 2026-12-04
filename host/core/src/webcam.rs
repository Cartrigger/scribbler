//! A virtual USB webcam on a printer's USB socket (`scribbler attach ID webcam`): a UVC camera
//! that shows the simulator's own picture of the printer, placed in the printer like a real one
//! (where it is, where it looks, its field of view), so that timelapses, failure detection and the
//! firmware's own camera pages can be tried without a printer.
//!
//! - The camera is the emulator's `scribbler-uvc` (qemu/hw/misc/scribbler_uvc.c) on the board's
//!   socket bus (`usb.stick.bus`: high speed, as webcams are). It asks for a picture once a frame
//!   interval only while the printer's software is reading its stream, over one socket of the run
//!   process ("camera") that serves every camera of the printer.
//! - The run process (`serve`) starts the renderer at the first request and ends it two seconds
//!   after the last: the window's program in its headless mode, `scribbler-gui --camera ID NAME`
//!   (gui/camera.h: the 3D view's scene, on the GPU where the session has one, else drawn in
//!   software). A camera nobody reads costs nothing: no renderer, no requests.
//! - Kept with the printer: machine.json "attachments": {"cameras": [{name, type: "webcam", pos,
//!   look, fov, res, fps, transfer, on, render, identity}]}; what is left out comes from attachments.json
//!   "cameras" (the camera's defaults, and where the model's own camera is).
//! - Coordinates, mm: on=frame (stands still) - X and Y from the bed's front left corner, Z up
//!   from the bed's surface when the printer is at Z 0 (what can be measured on a real printer
//!   homed to Z 0; a K1's bed goes down from there, the camera does not); on=head - from the
//!   nozzle's tip (a nozzle cam); on=bed - from the bed's front left corner at its surface (a bed
//!   cam). The scene converts (scene3d.h setMount).
//! - `identity`: generic (a plain UVC camera, 1d6b:0102) or creality - the same camera that also
//!   answers what the K1 family's stock camera service asks of Creality's camera module (an
//!   extension unit with its firmware string: scribbler_uvc.c says what and why), so cam_app
//!   streams it as its own camera.
//!
//! The renderer's protocol, the same as the camera's on the socket (one request at a time):
//! "want SEQ mjpeg|yuyv W H" -> "frame LEN" + LEN bytes | "same" | "none TEXT"; the renderer may
//! say "info TEXT" lines before an answer (what it draws with: kept in run/NAME-camera.json).

use crate::machine::Machine;
use crate::qmp::{ask, Endpoint, Endpoints, Stream};
use anyhow::{anyhow, bail, Result};
use serde_json::{json, Value};
use std::ffi::OsString;
use std::io::{BufRead, BufReader, Read, Write};
use std::path::{Path, PathBuf};
use std::process::{Child, ChildStdin, ChildStdout, Command, Stdio};
use std::sync::mpsc;
use std::time::{Duration, Instant};

pub const KIND: &str = "webcam";
const MAX_CAMERAS: usize = 4;
/// The run process's socket for the cameras (Endpoints' name).
const END: &str = "camera";
/// The renderer ends when no picture was asked for this long.
const IDLE: Duration = Duration::from_secs(2);

pub fn is_camera(what: &str) -> bool {
    what == KIND || what == "camera"
}

fn catalogue() -> Value {
    crate::attach::catalogue()["cameras"].clone()
}

pub fn stored(m: &Machine) -> Vec<Value> {
    m.meta["attachments"]["cameras"].as_array().cloned().unwrap_or_default()
}

fn store(m: &mut Machine, cameras: Vec<Value>) -> Result<()> {
    // (the file as it is now: the printer's run and its window write other keys)
    let mut fresh = Machine::open(&m.id)?;
    if cameras.is_empty() {
        if let Some(a) = fresh.meta["attachments"].as_object_mut() {
            a.remove("cameras");
            if a.is_empty() {
                fresh.meta.as_object_mut().map(|o| o.remove("attachments"));
            }
        }
    } else {
        if !fresh.meta["attachments"].is_object() {
            fresh.meta["attachments"] = json!({});
        }
        fresh.meta["attachments"]["cameras"] = json!(cameras);
    }
    fresh.save()?;
    m.meta = fresh.meta;
    Ok(())
}

fn text<'a>(v: &'a Value, key: &str) -> &'a str {
    v[key].as_str().unwrap_or("")
}

/// The board's name in boards.json (as attach.rs has it).
fn board_id(m: &Machine) -> String {
    match m.model()["pad"].as_str().unwrap_or("") {
        "creality-hi" => "t113".into(),
        id => id.to_string(),
    }
}

/// What is known of the printer's kernel and its camera driver: {"kernel", "uvcvideo": true |
/// false | null (not known), "how", "service", "notice"} - a model's own line first.
pub fn kernel(m: &Machine) -> Value {
    let cat = catalogue();
    let model = m.model()["id"].as_str().unwrap_or("").to_string();
    let mut k = cat["kernels"][board_id(m)].clone();
    if !k.is_object() {
        k = json!({"kernel": "not known here", "uvcvideo": null});
    }
    if let Some(own) = cat["models"][&model].as_object() {
        for (key, v) in own {
            k[key] = v.clone();
        }
    }
    k
}

/// The model's own camera, or a view from the front above for a model that has none.
fn place(m: &Machine) -> Value {
    let cat = catalogue();
    let model = m.model();
    if let Some(p) = cat["places"][model["id"].as_str().unwrap_or("")].as_object() {
        return Value::Object(p.clone());
    }
    let bed: Vec<f64> = model["bed"].as_array().map(|b| b.iter().filter_map(Value::as_f64).collect()).unwrap_or_default();
    let (x, y, z) = (bed.first().copied().unwrap_or(220.0), bed.get(1).copied().unwrap_or(220.0), bed.get(2).copied().unwrap_or(250.0));
    json!({"pos": [x / 2.0, -0.7 * y, 0.45 * z], "look": [x / 2.0, y / 2.0, 0.0], "fov": 55,
           "about": "above the front, looking down at the bed (this model has no camera of its own)"})
}

/// A camera's settings with everything filled in: its own, else the model's camera's, else the catalogue's.
pub fn settings(m: &Machine, cam: &Value) -> Value {
    let cat = catalogue();
    let p = place(m);
    let mut s = json!({"name": cam["name"], "type": KIND, "on": "frame", "render": "auto", "identity": "generic"});
    for key in ["res", "fps", "fov", "transfer"] {
        s[key] = cat[KIND][key].clone();
    }
    for key in ["pos", "look", "fov", "res", "fps", "on"] {
        if !p[key].is_null() {
            s[key] = p[key].clone();
        }
    }
    for (key, v) in cam.as_object().into_iter().flatten() {
        s[key] = v.clone();
    }
    s
}

fn three(word: &str, what: &str) -> Result<Value> {
    let v: Vec<f64> = word.split(',').map(|x| x.trim().parse::<f64>()).collect::<Result<_, _>>()
        .map_err(|_| anyhow!("{what}: three numbers, x,y,z in mm - not \"{word}\""))?;
    if v.len() != 3 || v.iter().any(|x| !x.is_finite() || x.abs() > 10000.0) {
        bail!("{what}: three numbers, x,y,z in mm - not \"{word}\"");
    }
    Ok(json!(v))
}

fn parse_res(word: &str) -> Result<String> {
    let bad = || anyhow!("res: WIDTHxHEIGHT (an even width, 16x16 to 3840x2160), e.g. 1280x720 - not \"{word}\"");
    let (w, h) = word.split_once('x').ok_or_else(bad)?;
    let (w, h): (u32, u32) = (w.parse().map_err(|_| bad())?, h.parse().map_err(|_| bad())?);
    if !(16..=3840).contains(&w) || !(16..=2160).contains(&h) || w % 2 == 1 {
        return Err(bad());
    }
    Ok(format!("{w}x{h}"))
}

/// The words a camera takes, checked, as its stored keys.
fn options(words: &[&str]) -> Result<serde_json::Map<String, Value>> {
    let mut o = serde_json::Map::new();
    for w in words {
        if *w == "force" {
            continue;
        }
        let Some((k, v)) = w.split_once('=') else {
            bail!("\"{w}\"? webcam takes name= pos=x,y,z look=x,y,z fov= res=WxH fps= transfer=bulk|iso on=frame|head|bed render=auto|software identity=generic|creality");
        };
        let value = match k {
            "name" => json!(v),
            "pos" | "look" => three(v, k)?,
            "fov" => json!(v.parse::<f64>().ok().filter(|f| (10.0..=150.0).contains(f)).ok_or_else(|| anyhow!("fov: degrees from top to bottom of the picture, 10 to 150"))?),
            "res" => json!(parse_res(v)?),
            "fps" => json!(v.parse::<u32>().ok().filter(|f| (1..=30).contains(f)).ok_or_else(|| anyhow!("fps: frames a second, 1 to 30"))?),
            "transfer" if v == "bulk" || v == "iso" => json!(v),
            "transfer" => bail!("transfer: bulk (the default) or iso"),
            "on" if ["frame", "head", "bed"].contains(&v) => json!(v),
            "on" => bail!("on: frame (stands still), head (moves with the tool head) or bed (moves with the bed)"),
            "render" if ["auto", "software", "gpu"].contains(&v) => json!(v),
            "render" => bail!("render: auto (the GPU where there is one), software or gpu"),
            "identity" if v == "generic" || v == "creality" => json!(v),
            "identity" => bail!("identity: generic (a plain UVC camera) or creality (answers the K1 family's stock camera service as Creality's camera module does)"),
            _ => bail!("\"{w}\"? webcam takes name= pos= look= fov= res= fps= transfer= on= render= identity="),
        };
        o.insert(k.to_string(), value);
    }
    Ok(o)
}

fn name_ok(name: &str) -> bool {
    let b = name.as_bytes();
    !b.is_empty() && b.len() <= 16 && b[0].is_ascii_lowercase() && b.iter().all(|c| c.is_ascii_lowercase() || c.is_ascii_digit())
}

/// The camera's device in the board's emulator, as `-device` / device_add takes it.
fn device(m: &Machine, cam: &Value, index: usize) -> Result<Value> {
    let board = m.board()?;
    let Some(bus) = board.usb_stick() else { bail!("this printer's board ({}) has no USB socket in the emulator", board.name()) };
    let s = settings(m, cam);
    let name = text(cam, "name");
    let mut d = json!({"driver": "scribbler-uvc", "id": name, "bus": bus, "chardev": format!("{name}-cam"),
                       "res": s["res"].as_str().unwrap_or("1280x720"), "fps": s["fps"].as_u64().unwrap_or(15),
                       "transfer": s["transfer"].as_str().unwrap_or("bulk"), "serial": format!("SCRIBBLERCAM{}", index + 1)});
    // (said only when not the default: an emulator from before the option takes the rest)
    if s["identity"] == "creality" {
        d["identity"] = json!("creality");
    }
    Ok(d)
}

/// What a start gives the board's emulator: a socket to the run process and a device for each camera.
pub fn start_args(m: &Machine, ends: &mut Endpoints, say: &dyn Fn(&str)) -> Vec<OsString> {
    let mut args: Vec<OsString> = Vec::new();
    for (i, cam) in stored(m).iter().enumerate() {
        match device(m, cam, i) {
            Ok(d) => {
                args.push("-chardev".into());
                args.push(ends.get(END).qemu_chardev(text(&d, "chardev"), 500).into());
                let mut line = "scribbler-uvc".to_string();
                for (k, v) in d.as_object().into_iter().flatten().filter(|(k, _)| *k != "driver") {
                    let v = v.as_str().map(str::to_string).unwrap_or_else(|| v.to_string());
                    line += &format!(",{k}={}", v.replace(',', ",,"));
                }
                args.push("-device".into());
                args.push(line.into());
            }
            Err(e) => say(&format!("the camera {} is not plugged in at this start: {e:#}", text(cam, "name"))),
        }
    }
    args
}

fn pad(m: &Machine) -> Result<Endpoint> {
    m.endpoints().find("pad-qmp").filter(|_| m.running()).ok_or_else(|| anyhow!("the printer's emulator does not answer"))
}

/// Into the running printer: the socket to the run process, then the camera (its kernel sees it plugged in).
fn plug_now(m: &Machine, cam: &Value, index: usize) -> Result<()> {
    let pad = pad(m)?;
    let d = device(m, cam, index)?;
    let chardev = text(&d, "chardev").to_string();
    let addr = match m.endpoints().find(END) {
        Some(Endpoint::Unix(p)) => json!({"type": "unix", "data": {"path": p.file_name().unwrap_or_default().to_string_lossy()}}),
        Some(Endpoint::Tcp(port)) => json!({"type": "inet", "data": {"host": "127.0.0.1", "port": port.to_string()}}),
        None => bail!("this printer was started without the cameras' socket (by an older scribbler): stop and start it, the camera is then plugged in"),
    };
    let _ = ask(&pad, "chardev-remove", json!({"id": chardev}));
    ask(&pad, "chardev-add", json!({"id": chardev, "backend": {"type": "socket", "data": {"addr": addr, "server": false, "reconnect-ms": 500}}}))
        .map_err(|e| anyhow!("the emulator did not make the camera's socket: {e:#}"))?;
    ask(&pad, "device_add", d).map(|_| ()).map_err(|e| {
        let _ = ask(&pad, "chardev-remove", json!({"id": chardev}));
        let t = format!("{e:#}");
        if t.contains("scribbler-uvc") && (t.contains("not a valid device") || t.contains("not found")) {
            anyhow!("this printer's emulator has no camera (it was built before cameras): update the emulators")
        } else if t.contains("identity") {
            anyhow!("this printer's emulator is older than the camera's identity option: update the emulators, or leave identity generic")
        } else if t.contains("usb-bus") || t.contains("Bus") {
            anyhow!("this printer was started without its USB socket: stop and start it, the camera is then plugged in")
        } else {
            anyhow!("the emulator did not take the camera: {t}")
        }
    })
}

fn plugged(m: &Machine, name: &str) -> bool {
    pad(m).ok().and_then(|p| ask(&p, "qom-list", json!({"path": "/machine/peripheral"})).ok())
        .and_then(|v| v.as_array().map(|a| a.iter().any(|x| x["name"] == name))).unwrap_or(false)
}

fn unplug_now(m: &Machine, name: &str) -> Result<()> {
    let pad = pad(m)?;
    if plugged(m, name) {
        ask(&pad, "device_del", json!({"id": name}))?;
        let mut gone = false;
        for _ in 0..50 {
            if !plugged(m, name) {
                gone = true;
                break;
            }
            std::thread::sleep(Duration::from_millis(100));
        }
        if !gone {
            bail!("the emulator did not let go of the camera {name}");
        }
    }
    let _ = ask(&pad, "chardev-remove", json!({"id": format!("{name}-cam")}));
    Ok(())
}

/// `attach ID webcam [name=] [pos=] [look=] [fov=] [res=] [fps=] [transfer=] [on=] [render=] [force]`:
/// a new camera, or (name= of one there is) the same camera changed - moved and turned at once,
/// unplugged and plugged in again for a new size, rate or transfer.
pub fn attach(m: &mut Machine, words: &[&str], say: &dyn Fn(&str)) -> Result<Value> {
    let o = options(words)?;
    let force = words.contains(&"force");
    let mut cams = stored(m);
    let name = o.get("name").and_then(Value::as_str).map(str::to_string);
    if let Some(i) = name.as_deref().and_then(|n| cams.iter().position(|c| text(c, "name") == n)) {
        let before = settings(m, &cams[i]);
        for (k, v) in &o {
            cams[i][k] = v.clone();
        }
        let after = settings(m, &cams[i]);
        let replug = ["res", "fps", "transfer", "identity"].iter().any(|k| before[*k] != after[*k]);
        let cam = cams[i].clone();
        store(m, cams)?;
        if m.running() && replug {
            unplug_now(m, text(&cam, "name"))?;
            plug_now(m, &cam, i)?;
            say(&format!("{}: changed; unplugged and plugged in again (a new size, rate, transfer or identity)", text(&cam, "name")));
        } else {
            say(&format!("{}: changed{}", text(&cam, "name"), if m.running() { " (the picture follows at once)" } else { "" }));
        }
        return Ok(settings(m, &cam));
    }
    let board = m.board()?;
    if board.usb_stick().is_none() {
        bail!("this printer's board ({}) has no USB socket in the emulator", board.name());
    }
    if cams.len() >= MAX_CAMERAS {
        bail!("{MAX_CAMERAS} cameras are plugged in already");
    }
    let k = kernel(m);
    match k["uvcvideo"].as_bool() {
        Some(false) if !force => bail!("this printer's kernel ({}) has no camera driver (uvcvideo): the printer would see a USB device and make no camera of it. \
                                        `force` plugs one in all the same (for a kernel module of your own)", text(&k, "kernel")),
        Some(false) => say(&format!("this printer's kernel ({}) has no uvcvideo: plugged in all the same, as you said", text(&k, "kernel"))),
        None => say("whether this printer's kernel has a camera driver (uvcvideo) is not known here: `dmesg` on the printer says whether a /dev/video came of it"),
        _ => {}
    }
    if let Some(n) = k["notice"].as_str() {
        say(n);
    }
    let name = match name {
        Some(n) if !name_ok(&n) => bail!("name: a lower-case letter, then letters and digits, 16 at most: not \"{n}\""),
        Some(n) if crate::attach::name_taken(m, &n) => bail!("there is a \"{n}\" already"),
        Some(n) => n,
        None => std::iter::once("cam".to_string()).chain((2..=9).map(|i| format!("cam{i}")))
            .find(|n| !cams.iter().any(|c| text(c, "name") == n) && !crate::attach::name_taken(m, n)).unwrap(),
    };
    let mut cam = json!({"name": name, "type": KIND});
    for (k, v) in o.into_iter().filter(|(k, _)| k != "name") {
        cam[k] = v;
    }
    let index = cams.len();
    if m.running() {
        plug_now(m, &cam, index)?;
    }
    cams.push(cam.clone());
    store(m, cams)?;
    let s = settings(m, &cam);
    say(&format!("{name}: a USB webcam ({} at {} frames a second, {}{}), {}; {}", text(&s, "res"), s["fps"], text(&s, "transfer"),
                 if text(&s, "identity") == "creality" { ", as Creality's camera" } else { "" },
                 describe_place(&s), if m.running() { "plugged in; the printer sees it now" } else { "in the USB socket when the printer is started" }));
    Ok(s)
}

fn describe_place(s: &Value) -> String {
    let v = |key: &str| s[key].as_array().map(|a| a.iter().map(|x| format!("{}", x.as_f64().unwrap_or(0.0))).collect::<Vec<_>>().join(",")).unwrap_or_default();
    format!("at {} looking at {}, {} degrees{}", v("pos"), v("look"), s["fov"],
            match text(s, "on") { "head" => " (on the tool head)", "bed" => " (on the bed)", _ => "" })
}

/// `detach ID NAME` for a camera: None if NAME is not one.
pub fn detach(m: &mut Machine, name: &str, say: &dyn Fn(&str)) -> Result<Option<Value>> {
    let mut cams = stored(m);
    let Some(i) = cams.iter().position(|c| text(c, "name") == name) else { return Ok(None) };
    if m.running() {
        unplug_now(m, name)?;
    }
    let cam = cams.remove(i);
    store(m, cams)?;
    say(&format!("{name}: the camera is unplugged"));
    Ok(Some(cam))
}

/// The cameras as `attach ID` and the status show them: {"attached": [each one's settings, and while
/// running what the emulator's camera says (streaming, frames) and what the renderer draws with],
/// "new": a new camera's settings (where this model's camera is), "kernel": its camera driver}.
pub fn tree(m: &Machine) -> Value {
    let running = m.running();
    let pad = if running { pad(m).ok() } else { None };
    let run = m.run_dir();
    let mut new = settings(m, &json!({}));
    new.as_object_mut().map(|o| o.remove("name"));
    new["about"] = place(m)["about"].clone();
    let attached: Vec<Value> = stored(m).iter().map(|c| {
        let mut s = settings(m, c);
        let name = text(c, "name").to_string();
        if let Some(p) = &pad {
            if let Ok(v) = ask(p, "qom-get", json!({"path": format!("/machine/peripheral/{name}"), "property": "status"})) {
                s["live"] = v.as_str().and_then(|t| serde_json::from_str(t).ok()).unwrap_or(v);
            }
        }
        if running {
            if let Some(r) = std::fs::read(run.join(info_file(&name))).ok().and_then(|b| serde_json::from_slice::<Value>(&b).ok()) {
                s["renderer"] = r;
            }
        }
        s
    }).collect();
    json!({"attached": attached, "new": new, "kernel": kernel(m)})
}

pub fn tree_lines(t: &Value) -> Vec<String> {
    let mut out = Vec::new();
    for c in t["attached"].as_array().into_iter().flatten() {
        out.push(format!("  {}: USB webcam {} at {} fps, {}{}, {}", text(c, "name"), text(c, "res"), c["fps"], text(c, "transfer"),
                         if text(c, "identity") == "creality" { ", identity creality" } else { "" }, describe_place(c)));
        if let Some(l) = c["live"].as_object() {
            let streaming = l.get("streaming").and_then(Value::as_bool).unwrap_or(false);
            out.push(format!("      {} ({} {}x{} at {:.0} fps), {} frames asked for, {} new, {} unchanged{}",
                             if streaming { "streaming" } else { "not streaming: nothing reads it, nothing is drawn" },
                             l.get("format").and_then(Value::as_str).unwrap_or(""), l.get("width").unwrap_or(&json!(0)), l.get("height").unwrap_or(&json!(0)),
                             l.get("fps").and_then(Value::as_f64).unwrap_or(0.0), l.get("requests").unwrap_or(&json!(0)), l.get("new").unwrap_or(&json!(0)),
                             l.get("same").unwrap_or(&json!(0)),
                             l.get("note").and_then(Value::as_str).filter(|n| !n.is_empty()).map(|n| format!("; {n}")).unwrap_or_default()));
        }
        if let Some(r) = c["renderer"].as_object() {
            out.push(format!("      drawn by {}{}", r.get("render").and_then(Value::as_str).unwrap_or("?"),
                             if r.get("running").and_then(Value::as_bool) == Some(true) { "" } else { " (not running now)" }));
        }
    }
    out
}

pub fn catalogue_lines() -> Vec<String> {
    let c = catalogue();
    vec![format!("  webcam: {} - {}", text(&c[KIND], "name"), text(&c[KIND], "about"))]
}

// ---- the run process: the cameras' socket and the renderer ----

fn info_file(name: &str) -> String {
    format!("{name}-camera.json")
}

/// Started with the printer (runner): the socket the cameras' devices connect to, served for as
/// long as the run lasts. Nothing else happens until a camera asks for a picture.
pub fn serve(m: &Machine, ends: &mut Endpoints) {
    if m.board().ok().and_then(|b| b.usb_stick().map(str::to_string)).is_none() {
        return;
    }
    let end = ends.get(END);
    let Ok(listener) = end.listen() else {
        eprintln!("the cameras' socket could not be made: no camera will have pictures");
        return;
    };
    let (id, run) = (m.id.clone(), m.run_dir());
    std::thread::spawn(move || loop {
        let Ok(s) = listener.accept() else { continue };
        let (id, run) = (id.clone(), run.clone());
        std::thread::spawn(move || session(&id, &run, s));
    });
}

struct Renderer {
    child: Child,
    to: ChildStdin,
    from: BufReader<ChildStdout>,
}

impl Drop for Renderer {
    fn drop(&mut self) {
        // its stdin closed: it ends by itself; a moment's grace, then it is ended
        let deadline = Instant::now() + Duration::from_millis(1500);
        while Instant::now() < deadline {
            if let Ok(Some(_)) = self.child.try_wait() {
                return;
            }
            std::thread::sleep(Duration::from_millis(20));
        }
        let _ = self.child.kill();
        let _ = self.child.wait();
    }
}

/// The window's program, which draws the pictures (`--camera`): $SCRIBBLER_CAMERA_RENDERER, else
/// beside this program (a package: scribbler-gui; a macOS bundle: the window is "scribbler" beside
/// "scribbler-cli"), else a build from source (gui/build beside host/target).
pub fn renderer_program() -> Option<PathBuf> {
    if let Some(p) = std::env::var_os("SCRIBBLER_CAMERA_RENDERER") {
        return Some(PathBuf::from(p));
    }
    let exe = std::env::current_exe().ok()?;
    let dir = exe.parent()?;
    let suffix = std::env::consts::EXE_SUFFIX;
    let mut places = vec![dir.join(format!("scribbler-gui{suffix}"))];
    if cfg!(target_os = "macos") && exe.file_name().is_some_and(|n| n == "scribbler-cli") {
        places.push(dir.join("scribbler"));
    }
    places.push(dir.join(format!("../../../gui/build/scribbler-gui{suffix}")));
    places.into_iter().find(|p| p.is_file())
}

fn start_renderer(id: &str, name: &str, run: &Path) -> Result<Renderer> {
    let program = renderer_program().ok_or_else(|| anyhow!("the window's program (scribbler-gui), which draws the pictures, was not found beside this one"))?;
    let log = std::fs::OpenOptions::new().create(true).append(true).open(run.join(format!("{name}-camera.log")))?;
    let mut c = Command::new(&program);
    c.args(["--camera", id, name]).stdin(Stdio::piped()).stdout(Stdio::piped()).stderr(log);
    // the camera's render= (software: no GPU tried)
    if let Some(cam) = Machine::open(id).ok().and_then(|m| stored(&m).into_iter().find(|c| text(c, "name") == name)) {
        c.env("SCRIBBLER_CAMERA_RENDER", cam["render"].as_str().unwrap_or("auto"));
    }
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        c.creation_flags(0x0800_0000); // CREATE_NO_WINDOW
    }
    let mut child = c.spawn().map_err(|e| anyhow!("{}: {e}", program.display()))?;
    let to = child.stdin.take().ok_or_else(|| anyhow!("no pipe to the renderer"))?;
    let from = BufReader::new(child.stdout.take().ok_or_else(|| anyhow!("no pipe from the renderer"))?);
    Ok(Renderer { child, to, from })
}

enum Said {
    Line(String),
    Gone,
}

/// One camera's connection: its requests passed to its renderer, the answers back.
fn session(id: &str, run: &Path, s: Box<dyn Stream>) {
    let Ok(reader) = s.try_clone_box() else { return };
    let mut out = s;
    let (tx, rx) = mpsc::channel();
    std::thread::spawn(move || {
        let mut r = BufReader::new(reader);
        loop {
            let mut l = String::new();
            match r.read_line(&mut l) {
                Ok(0) | Err(_) => {
                    let _ = tx.send(Said::Gone);
                    return;
                }
                Ok(_) => {
                    let _ = tx.send(Said::Line(l.trim_end().to_string()));
                }
            }
        }
    });
    let mut name = String::from("camera");
    let mut renderer: Option<Renderer> = None;
    let mut last_want = Instant::now();
    let mut failed: Option<(Instant, String)> = None;
    let mut info = json!({"running": false});
    let write_info = |name: &str, info: &Value| {
        let _ = std::fs::write(run.join(info_file(name)), serde_json::to_vec_pretty(info).unwrap_or_default());
    };
    loop {
        match rx.recv_timeout(Duration::from_millis(250)) {
            Ok(Said::Line(l)) if l.starts_with("hello ") => {
                name = l[6..].trim().to_string();
            }
            Ok(Said::Line(l)) if l.starts_with("want ") => {
                last_want = Instant::now();
                if renderer.is_none() {
                    if let Some((when, why)) = &failed {
                        if when.elapsed() < Duration::from_secs(10) {
                            let _ = out.write_all(format!("none {why}\n").as_bytes());
                            continue;
                        }
                    }
                    match start_renderer(id, &name, run) {
                        Ok(r) => {
                            renderer = Some(r);
                            failed = None;
                            info["running"] = json!(true);
                            info["started"] = json!(info["started"].as_u64().unwrap_or(0) + 1);
                            write_info(&name, &info);
                        }
                        Err(e) => {
                            let why = format!("{e:#}");
                            eprintln!("camera {name}: {why}");
                            let _ = out.write_all(format!("none {why}\n").as_bytes());
                            failed = Some((Instant::now(), why));
                            continue;
                        }
                    }
                }
                let r = renderer.as_mut().unwrap();
                match pass(r, &l, &mut out, &mut info) {
                    Ok(true) => write_info(&name, &info),
                    Ok(false) => {}
                    Err(e) => {
                        eprintln!("camera {name}: the renderer: {e:#}");
                        let _ = out.write_all(b"none the renderer ended\n");
                        renderer = None;
                        info["running"] = json!(false);
                        write_info(&name, &info);
                        failed = Some((Instant::now(), format!("the renderer ended: {e:#}")));
                    }
                }
            }
            Ok(Said::Line(l)) if l == "stop" => {
                // the guest stopped reading: the renderer goes now (a new one comes with the next request)
                last_want = Instant::now() - IDLE;
            }
            Ok(Said::Line(_)) => {}
            Ok(Said::Gone) => break,
            Err(mpsc::RecvTimeoutError::Timeout) => {}
            Err(mpsc::RecvTimeoutError::Disconnected) => break,
        }
        if renderer.is_some() && last_want.elapsed() >= IDLE {
            renderer = None;
            info["running"] = json!(false);
            write_info(&name, &info);
        }
    }
    if renderer.take().is_some() {
        info["running"] = json!(false);
        write_info(&name, &info);
    }
}

/// One request to the renderer and its answer to the camera. True when the renderer said
/// something about itself ("info ...": kept in `info`).
fn pass(r: &mut Renderer, want: &str, out: &mut Box<dyn Stream>, info: &mut Value) -> Result<bool> {
    r.to.write_all(format!("{want}\n").as_bytes())?;
    r.to.flush()?;
    let mut said = false;
    loop {
        let mut l = String::new();
        if r.from.read_line(&mut l)? == 0 {
            bail!("it closed its output");
        }
        let l = l.trim_end();
        if let Some(t) = l.strip_prefix("info ") {
            if let Some((k, v)) = t.split_once('=') {
                info[k] = json!(v);
            }
            said = true;
            continue;
        }
        if let Some(n) = l.strip_prefix("frame ") {
            let n: usize = n.trim().parse().map_err(|_| anyhow!("a frame without a length: {l}"))?;
            let mut buf = vec![0u8; n];
            r.from.read_exact(&mut buf)?;
            let mut msg = format!("frame {n}\n").into_bytes();
            msg.extend_from_slice(&buf);
            out.write_all(&msg)?;
        } else {
            out.write_all(format!("{l}\n").as_bytes())?;
        }
        return Ok(said);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn words() {
        let o = options(&["pos=1,2,3.5", "look=0,0,0", "fov=60", "res=640x480", "fps=15", "transfer=iso", "on=head", "name=top", "identity=creality"]).unwrap();
        assert_eq!(o["identity"], "creality");
        assert!(options(&["identity=sonix"]).is_err());
        assert_eq!(o["pos"], json!([1.0, 2.0, 3.5]));
        assert_eq!(o["res"], "640x480");
        assert_eq!(o["fps"], 15);
        assert!(options(&["pos=1,2"]).is_err());
        assert!(options(&["res=641x480"]).is_err());
        assert!(options(&["fps=60"]).is_err());
        assert!(options(&["transfer=usb"]).is_err());
        assert!(options(&["colour=red"]).is_err());
        assert!(options(&["force"]).unwrap().is_empty());
    }

    #[test]
    fn catalogue_is_whole() {
        let c = catalogue();
        assert_eq!(c[KIND]["res"], "1280x720");
        assert_eq!(c[KIND]["fps"], 15);
        for (_, p) in c["places"].as_object().unwrap().iter().filter(|(k, _)| !k.starts_with('_')) {
            assert_eq!(p["pos"].as_array().unwrap().len(), 3);
            assert_eq!(p["look"].as_array().unwrap().len(), 3);
        }
    }
}
