//! USB things a user plugs into a printer: flash drives that are an image file, a folder of
//! this computer or a new blank stick (`scribbler usb`, the window's USB section).
//!
//! A stick is remembered with the printer (machine.json "usb": {"sticks": [...]}) until it is
//! unplugged: plugged into a running printer through the emulator's monitor (the firmware sees
//! an insertion), into one that is off at its next start. It goes into the board's socket for
//! one (boards.json "usb": {"stick": {"bus"}}), never onto a port a chip or the development
//! stick has: those name their own.
//!
//! - An image FILE is the stick as it is (raw). Read-only ("ro"): the emulator writes to a
//!   temporary copy-on-write layer, the file stays untouched, the printer does not notice.
//! - A FOLDER becomes a FAT32 image (`fat`) in the printer's folder, made anew at every plugging
//!   in and every start. When the stick comes out - unplugged, or the printer switched off -
//!   what the printer wrote is copied back into the folder (`copy_back`), unless "ro".
//! - A blank stick is a FAT32 image kept in the printer's folder ("usb/NAME.img").
//!
//! The rule of copying back, in full:
//! 1. Only after the printer has let go: on unplug the printer's Linux is asked through our adb
//!    to unmount the stick (where the printer has adb) before the stick is taken out; on a stop
//!    likewise before the plug is pulled. Without adb the stick is taken out as it is.
//! 2. FAT has no journal, so nothing is replayed: the image is checked as it is (both tables
//!    alike, every chain inside the volume and owned once, every size as long as its chain). If
//!    it is not consistent NOTHING is copied; the image is kept beside the folder's place in the
//!    printer's folder ("usb/SLOT-kept.img") and that is said. A stick the printer had not
//!    unmounted but that checks out is copied, with that said.
//! 3. Nothing in the folder is ever deleted: a file the printer deleted stays in the folder.
//! 4. A file that is new on the stick is copied into the folder. A file the printer changed
//!    replaces the folder's - if the folder's is still as it was when the stick was made.
//! 5. Conflicts - the folder's file changed meanwhile too, or a new file by a name that is in the
//!    folder by now with other contents - keep both: the printer's is written beside it as
//!    "NAME (from the printer).EXT".
//! 6. Names from the stick are the printer's and not trusted: one that is no plain file name
//!    here, or would go through a link in the folder, is left on the stick and said.

use crate::board::Board;
use crate::fat;
use crate::machine::Machine;
use crate::qmp::{ask, Endpoint};
use anyhow::{anyhow, bail, Context, Result};
use serde_json::{json, Value};
use sha2::{Digest, Sha256};
use std::collections::HashMap;
use std::io::{Read, Write};
use std::path::{Path, PathBuf};
use std::time::{Duration, Instant, UNIX_EPOCH};

/// In the printer's folder: the images made from folders, their lists, blank sticks.
pub const DIR: &str = "usb";
const SLOTS: usize = 8;

/// What an operation is at, told as it goes for the window's row and the command's lines:
/// {"slot", "step", ...}. The steps: plugging in - "reading" {"files"} (the folder), "making"
/// {"done", "total"} (bytes of files on the stick; total 0: no measure), "finishing" (the image
/// written out to its disk), "plugging", then "plugged" or "remembered"; `wait_mounted` -
/// "waiting" (the printer's kernel has no disk yet), "mounting" {"disk"}, "mounted" {"disk",
/// "mount"}, "not-mounted" {"seen", "disk", "waited"}, "not-asked" {"why"}; unplugging -
/// "asking", "pulling", "pulled", "checking", "comparing" {"done", "total", "written"}, "out".
pub type Steps<'a> = &'a dyn Fn(Value);

/// A step as a line for a person (the command's; the window has its own words).
pub fn step_line(v: &Value) -> Option<String> {
    let slot = v["slot"].as_str().unwrap_or("");
    let percent = |v: &Value| match (v["done"].as_u64(), v["total"].as_u64()) {
        (Some(d), Some(t)) if t > 0 => format!(" {} %", d * 100 / t),
        _ => String::new(),
    };
    let text = match v["step"].as_str()? {
        "reading" => format!("reading the folder... {} files", v["files"].as_u64().unwrap_or(0)),
        "making" => format!("making the stick...{}", percent(v)),
        "finishing" => "writing the stick's image out...".into(),
        "plugging" => "plugging in...".into(),
        "plugged" | "remembered" | "out" => return None, // said in full by the operation itself
        "waiting" => "waiting for the printer to see it...".into(),
        "mounting" => format!("the printer's kernel has it as {}; waiting for it to be mounted...", v["disk"].as_str().unwrap_or("a disk")),
        "mounted" => format!("the printer has mounted it at {} (after {:.1} s)", v["mount"].as_str().unwrap_or("?"), v["waited"].as_f64().unwrap_or(0.0)),
        "not-mounted" => format!("the printer has not mounted it after {:.0} s - its kernel saw the stick: {}", v["waited"].as_f64().unwrap_or(0.0),
            match v["disk"].as_str() { Some(d) => format!("yes ({d})"), None => "no".into() }),
        "not-asked" => format!("whether the printer mounted it is not known ({})", v["why"].as_str().unwrap_or("")),
        "asking" => "asking the printer to let go...".into(),
        "pulling" => "pulling it out...".into(),
        "pulled" => "pulled".into(),
        "checking" => "checking the stick...".into(),
        "comparing" => format!("looking for what the printer wrote...{}{}", percent(v), match v["written"].as_u64() { Some(n) if n > 0 => format!(", {n} copied back"), _ => String::new() }),
        _ => return None,
    };
    Some(if slot.is_empty() { text } else { format!("{slot}: {text}") })
}

/// Lets a step through when it is another kind than the last, or a tenth of a second after it:
/// the builder tells of every name and every piece.
struct Thinned<'a> {
    to: Steps<'a>,
    last: std::cell::RefCell<(String, Instant)>,
}

impl<'a> Thinned<'a> {
    fn new(to: Steps<'a>) -> Thinned<'a> {
        Thinned { to, last: std::cell::RefCell::new((String::new(), Instant::now())) }
    }
    fn tell(&self, v: Value) {
        let mut last = self.last.borrow_mut();
        let step = v["step"].as_str().unwrap_or("").to_string();
        let whole = v["total"].as_u64().is_some_and(|t| v["done"].as_u64() == Some(t));
        if step != last.0 || whole || last.1.elapsed() >= Duration::from_millis(100) {
            *last = (step, Instant::now());
            (self.to)(v);
        }
    }
}

fn sticks(m: &Machine) -> Vec<Value> {
    m.meta["usb"]["sticks"].as_array().cloned().unwrap_or_default()
}

fn set_sticks(m: &mut Machine, sticks: Vec<Value>) -> Result<()> {
    // (the file as it is now: the printer's run and its window write other keys)
    let mut fresh = Machine::open(&m.id)?;
    if !fresh.meta["usb"].is_object() {
        fresh.meta["usb"] = json!({});
    }
    fresh.meta["usb"]["sticks"] = json!(sticks);
    fresh.save()?;
    m.meta = fresh.meta;
    Ok(())
}

fn slot_of(s: &Value) -> &str {
    s["slot"].as_str().unwrap_or("")
}

/// The image the emulator is given for a stick.
fn image_of(m: &Machine, s: &Value) -> PathBuf {
    match s["kind"].as_str() {
        Some("folder") => m.dir.join(DIR).join(format!("{}.img", slot_of(s))),
        _ => PathBuf::from(s["path"].as_str().unwrap_or("")),
    }
}

fn manifest_of(m: &Machine, slot: &str) -> PathBuf {
    m.dir.join(DIR).join(format!("{slot}.json"))
}

fn report_of(m: &Machine, slot: &str) -> PathBuf {
    m.dir.join(DIR).join(format!("{slot}.last.json"))
}

fn serial(slot: &str) -> String {
    format!("SCRIBBLER{}", slot.to_uppercase())
}

/// "512M", "4G", "64MiB", "2000000000": bytes.
pub fn parse_size(text: &str) -> Result<u64> {
    let t = text.trim().to_lowercase();
    let digits = t.trim_end_matches(|c: char| c.is_ascii_alphabetic());
    let n: f64 = digits.parse().map_err(|_| anyhow!("a size like 512M or 4G, not \"{text}\""))?;
    let unit = match &t[digits.len()..] {
        "" | "b" => 1u64,
        "k" | "kb" | "kib" => 1 << 10,
        "m" | "mb" | "mib" => 1 << 20,
        "g" | "gb" | "gib" => 1 << 30,
        _ => bail!("a size like 512M or 4G, not \"{text}\""),
    };
    Ok(((n * unit as f64) as u64).div_ceil(1 << 20) << 20)
}

fn hmp(pad: &Endpoint, line: &str) -> Result<String> {
    Ok(ask(pad, "human-monitor-command", json!({"command-line": line}))?.as_str().unwrap_or("").trim().to_string())
}

/// The ids of the devices plugged into the running board by hand or by option.
fn plugged_ids(pad: &Endpoint) -> Vec<String> {
    ask(pad, "qom-list", json!({"path": "/machine/peripheral"})).ok()
        .and_then(|v| v.as_array().map(|a| a.iter().filter_map(|x| x["name"].as_str().map(str::to_string)).collect()))
        .unwrap_or_default()
}

/// The -drive options of a stick (QEMU's own syntax: a comma in the file's name doubled).
fn drive_options(m: &Machine, s: &Value) -> String {
    let file = image_of(m, s).display().to_string().replace(',', ",,");
    let snap = if s["ro"] == true && s["kind"] != "folder" { ",snapshot=on" } else { "" };
    format!("file={file},format=raw,if=none,id={},cache=writeback{snap}", slot_of(s))
}

fn device_options(board: &Board, s: &Value) -> Result<Value> {
    let Some(bus) = board.usb_stick() else { bail!("this printer's board ({}) has no USB socket in the emulator", board.name()) };
    let slot = slot_of(s);
    Ok(json!({"driver": "usb-storage", "drive": slot, "id": format!("{slot}dev"), "bus": bus, "serial": serial(slot), "removable": true}))
}

/// What a start gives the board's emulator for the remembered sticks: a machine option (a
/// controller that is only there when asked for) and the sticks' arguments. Folders become
/// their images here; a stick whose file or folder is not there is left out of this start, said.
pub fn start(m: &Machine, board: &Board, say: &dyn Fn(&str)) -> (Option<String>, Vec<String>) {
    let mut args = Vec::new();
    for s in sticks(m) {
        let slot = slot_of(&s).to_string();
        let path = PathBuf::from(s["path"].as_str().unwrap_or(""));
        let prepared = (|| -> Result<()> {
            if s["kind"] == "folder" {
                make_folder_image(m, &s, say, &|_| {})?;
            } else if !path.is_file() {
                bail!("{} is not there", path.display());
            } else if let Some(other) = used_elsewhere(m, &path, s["ro"] == true) {
                bail!("{} is in use by the printer \"{other}\"", path.display());
            }
            let d = device_options(board, &s)?;
            args.push("-drive".to_string());
            args.push(drive_options(m, &s));
            args.push("-device".to_string());
            args.push(format!("usb-storage,drive={slot},id={slot}dev,bus={},serial={},removable=on", d["bus"].as_str().unwrap_or(""), serial(&slot)));
            Ok(())
        })();
        if let Err(e) = prepared {
            say(&format!("USB stick {slot} ({}) is not plugged in at this start: {e:#}", s["name"].as_str().unwrap_or("")));
        }
    }
    (board.usb_option().map(str::to_string), args)
}

/// Another printer that has this file plugged in (running or not), unless both only read it.
fn used_elsewhere(m: &Machine, path: &Path, ro: bool) -> Option<String> {
    let same = |a: &Path, b: &Path| a == b || matches!((a.canonicalize(), b.canonicalize()), (Ok(x), Ok(y)) if x == y);
    for other in crate::machine::list() {
        for s in sticks(&other) {
            if (other.id != m.id) && s["kind"] != "folder" && same(Path::new(s["path"].as_str().unwrap_or("")), path) && !(ro && s["ro"] == true) {
                return Some(other.name());
            }
        }
    }
    None
}

fn make_folder_image(m: &Machine, s: &Value, say: &dyn Fn(&str), step: Steps) -> Result<()> {
    let slot = slot_of(s);
    let folder = PathBuf::from(s["path"].as_str().unwrap_or(""));
    // a stick left from a run that ended without tidying up: its files first
    if manifest_of(m, slot).is_file() {
        let r = finish_folder(m, s, &|_| {});
        for l in report_lines(&r) {
            say(&l);
        }
    }
    if !folder.is_dir() {
        bail!("{} is not there", folder.display());
    }
    std::fs::create_dir_all(m.dir.join(DIR))?;
    let thin = Thinned::new(step);
    let mut on = |p: fat::Phase| thin.tell(match p {
        fat::Phase::Reading { files } => json!({"slot": slot, "step": "reading", "files": files}),
        fat::Phase::Writing { done, total } => json!({"slot": slot, "step": "making", "done": done, "total": total}),
        fat::Phase::Finishing => json!({"slot": slot, "step": "finishing"}),
    });
    on(fat::Phase::Reading { files: 0 });
    let size = match s["size"].as_u64() {
        Some(n) => n,
        None => fat::size_for_with(&folder, &mut on),
    };
    let image = image_of(m, s);
    let built = fat::build_with(Some(&folder), &image, size, s["name"].as_str().unwrap_or("USB"), &mut on)?;
    let manifest = json!({"folder": folder.display().to_string(),
        "files": built.files.iter().map(|f| json!({"path": f.path, "size": f.size, "mtime": f.mtime, "sha256": f.sha256})).collect::<Vec<_>>(),
        "dirs": built.dirs});
    std::fs::write(manifest_of(m, slot), serde_json::to_vec(&manifest)?)?;
    say(&format!("USB stick {slot}: {} files ({} MiB) of {} on a FAT32 stick of {} MiB", built.files.len(), built.bytes >> 20, folder.display(), size >> 20));
    for (name, why) in &built.left_out {
        say(&format!("  left out: {name} ({why})"));
    }
    Ok(())
}

/// What the window and `scribbler usb ID` show: the sticks, whether each is in the running
/// printer now, and what the last copying back did.
pub fn list(m: &Machine) -> Value {
    let board = m.board().ok();
    let pad = m.endpoints().find("pad-qmp").filter(|_| m.running());
    let ids = pad.as_ref().map(plugged_ids);
    let sticks: Vec<Value> = sticks(m).into_iter().map(|mut s| {
        let slot = slot_of(&s).to_string();
        s["plugged"] = match &ids {
            Some(ids) => json!(ids.contains(&format!("{slot}dev"))),
            None => Value::Null,
        };
        if let Some(last) = std::fs::read(report_of(m, &slot)).ok().and_then(|b| serde_json::from_slice::<Value>(&b).ok()) {
            s["last"] = last;
        }
        s
    }).collect();
    let socket = board.as_ref().and_then(|b| b.usb_stick());
    json!({"sticks": sticks, "running": m.running(), "socket": socket, "pc": crate::usbhost::current(m),
           "note": if socket.is_none() { json!("this printer's board has no USB socket in the emulator") } else { Value::Null }})
}

fn free_slot(m: &Machine) -> Result<String> {
    let taken = sticks(m);
    (1..=SLOTS).map(|n| format!("usb{n}")).find(|s| !taken.iter().any(|t| slot_of(t) == s)).ok_or_else(|| anyhow!("{SLOTS} sticks are plugged in already"))
}

fn default_name(path: &Path) -> String {
    let n: String = path.file_stem().map(|n| n.to_string_lossy().into_owned()).unwrap_or_default()
        .chars().filter(|c| c.is_ascii_alphanumeric() || *c == '_' || *c == '-').take(11).collect();
    if n.is_empty() { "USB".into() } else { n }
}

/// Plugs a file or a folder in: now, into a running printer; remembered either way. Whether the
/// printer's Linux then mounted it: `wait_mounted`.
pub fn plug(m: &mut Machine, what: &Path, ro: bool, name: Option<&str>, size: Option<u64>, say: &dyn Fn(&str), step: Steps) -> Result<Value> {
    let board = m.board()?;
    if board.usb_stick().is_none() {
        bail!("this printer's board ({}) has no USB socket in the emulator", board.name());
    }
    let path = what.canonicalize().with_context(|| format!("{}", what.display()))?;
    let kind = if path.is_dir() { "folder" } else if path.is_file() { "file" } else { bail!("{}: neither a file nor a folder", path.display()) };
    if path.starts_with(crate::paths::machines()) && !(kind == "file" && path.starts_with(m.dir.join(DIR))) {
        bail!("{} is inside the printers' own folders: not a stick", path.display());
    }
    if sticks(m).iter().any(|s| Path::new(s["path"].as_str().unwrap_or("")) == path) {
        bail!("{} is plugged into this printer already", path.display());
    }
    if kind == "file" {
        if let Some(other) = used_elsewhere(m, &path, ro) {
            bail!("{} is plugged into the printer \"{other}\": unplug it there first (or plug it in read-only, \"ro\", in both)", path.display());
        }
        if std::fs::metadata(&path)?.len() < 1 << 20 {
            bail!("{}: smaller than 1 MiB - not a stick's image", path.display());
        }
        if size.is_some() {
            bail!("size= is for a folder's stick; an image file is as large as it is");
        }
    }
    let slot = free_slot(m)?;
    let mut s = json!({"slot": slot, "kind": kind, "path": path.display().to_string(), "ro": ro, "name": name.map(str::to_string).unwrap_or_else(|| default_name(&path))});
    if let Some(n) = size {
        s["size"] = json!(n);
    }
    let _ = std::fs::remove_file(report_of(m, &slot));
    if m.running() {
        if kind == "folder" {
            make_folder_image(m, &s, say, step)?;
        }
        step(json!({"slot": slot, "step": "plugging"}));
        if let Err(e) = attach(m, &board, &s) {
            if kind == "folder" {
                let _ = std::fs::remove_file(image_of(m, &s));
                let _ = std::fs::remove_file(manifest_of(m, &slot));
            }
            return Err(e);
        }
        say(&format!("plugged in as {slot}: the printer sees a stick being put in"));
    } else {
        if kind == "folder" {
            // said now, not at the start: what will not fit
            fat::size_ok(size.unwrap_or_else(|| fat::size_for(&path)))?;
        }
        say(&format!("remembered as {slot}: in the socket when the printer is started"));
    }
    let mut all = sticks(m);
    all.push(s.clone());
    set_sticks(m, all)?;
    step(json!({"slot": slot, "step": if m.running() { "plugged" } else { "remembered" }}));
    Ok(s)
}

/// A new blank FAT32 stick of that size, kept in the printer's folder and plugged in.
pub fn new_blank(m: &mut Machine, size: u64, format: &str, name: Option<&str>, say: &dyn Fn(&str), step: Steps) -> Result<Value> {
    match format {
        "fat32" | "" => {}
        "exfat" => bail!("exFAT sticks are not made here, only FAT32 (an exFAT image of your own can be plugged in as a file)"),
        other => bail!("fat32, not \"{other}\""),
    }
    let dir = m.dir.join(DIR);
    std::fs::create_dir_all(&dir)?;
    let label = name.unwrap_or("BLANK");
    let stem: String = label.chars().filter(|c| c.is_ascii_alphanumeric() || *c == '_' || *c == '-').take(24).collect();
    let stem = if stem.is_empty() { "blank".to_string() } else { stem };
    let file = (0..).map(|n| dir.join(if n == 0 { format!("{stem}.img") } else { format!("{stem}-{n}.img") })).find(|p| !p.exists()).unwrap();
    // (which slot it gets is known only when it is plugged in)
    step(json!({"slot": "", "step": "making", "done": 0, "total": 0}));
    fat::build_with(None, &file, size, label, &mut |p| {
        if p == fat::Phase::Finishing {
            step(json!({"slot": "", "step": "finishing"}));
        }
    })?;
    say(&format!("a blank FAT32 stick of {} MiB: {}", size >> 20, file.display()));
    match plug(m, &file, false, Some(label), None, say, step) {
        Ok(v) => Ok(v),
        Err(e) => {
            let _ = std::fs::remove_file(&file);
            Err(e)
        }
    }
}

fn attach(m: &Machine, board: &Board, s: &Value) -> Result<()> {
    let pad = m.endpoints().find("pad-qmp").ok_or_else(|| anyhow!("the printer's emulator does not answer"))?;
    let slot = slot_of(s);
    let device = device_options(board, s)?;
    // (the monitor's own quoting: the whole option string in double quotes)
    let quoted = drive_options(m, s).replace('\\', "\\\\").replace('"', "\\\"");
    let said = hmp(&pad, &format!("drive_add 0 \"{quoted}\""))?;
    if said != "OK" {
        bail!("the emulator did not take the stick's image: {said}");
    }
    if let Err(e) = ask(&pad, "device_add", device) {
        let _ = hmp(&pad, &format!("drive_del {slot}"));
        let text = format!("{e:#}");
        if text.contains("not found") && text.contains("usb-bus") {
            bail!("this printer was started without its USB socket (by an older scribbler): stop and start it, the stick is then plugged in");
        }
        bail!("the emulator did not take the stick: {text}");
    }
    Ok(())
}

/// How the printer's Linux let go of a stick.
#[derive(Debug, PartialEq)]
pub enum LetGo {
    /// unmounted (or not mounted), written out
    Clean,
    /// a mount point that would not be unmounted
    Busy(String),
    /// the printer's Linux has no such disk (not yet seen, or no driver)
    NotSeen,
    /// could not be asked: why
    NotAsked(String),
}

/// A command run by the printer's Linux through our adb, on a thread of its own: an adb that
/// hangs costs `wait` and no more.
fn guest(m: &Machine, script: String, wait: Duration) -> std::result::Result<String, String> {
    if crate::adb::port(m).is_none() && crate::adb::uart_port(m).is_none() {
        return Err("the printer was made without adb".into());
    }
    let (tx, rx) = std::sync::mpsc::channel();
    let id = m.id.clone();
    std::thread::spawn(move || {
        let r = Machine::open(&id).and_then(|m| crate::adb::Connection::to(&m)).and_then(|c| c.run(&script));
        let _ = tx.send(r);
    });
    match rx.recv_timeout(wait) {
        Ok(Ok(out)) => Ok(String::from_utf8_lossy(&out).to_string()),
        Ok(Err(e)) => Err(format!("adb: {e:#}")),
        Err(_) => Err(format!("adb did not answer in {} s", wait.as_secs())),
    }
}

/// What the running printer's Linux has made of our sticks, asked through adb: {"asked": true,
/// "sticks": {SLOT: {"disk": "sda", "mount": "/tmp/udisk/sda1" or null}}} - a stick its kernel
/// has not seen (yet) is not in it; {"asked": false, "why"} where it cannot be asked.
pub fn mounts(m: &Machine) -> Value {
    if !m.running() {
        return json!({"asked": false, "why": "the printer is off"});
    }
    // each of our disks (by the USB serial number above it in /sys) with where it is mounted
    let script = "for b in /sys/block/sd*; do [ -e \"$b/device\" ] || continue; d=$(cd -P \"$b/device\" 2>/dev/null && pwd); s=; \
         while [ -n \"$d\" ] && [ \"$d\" != / ]; do if [ -f \"$d/serial\" ]; then s=$(cat \"$d/serial\"); break; fi; d=${d%/*}; done; \
         case \"$s\" in SCRIBBLERUSB*) n=${b##*/}; mp=; while read dev p rest; do case \"$dev\" in /dev/$n*) mp=\"$mp $p\";; esac; done < /proc/mounts; \
         echo \"SCRIBBLER-USB $s $n$mp\";; esac; done; echo SCRIBBLER-USB end";
    match guest(m, script.to_string(), Duration::from_secs(10)) {
        Err(why) => json!({"asked": false, "why": why}),
        Ok(text) => match parse_mounts(&text) {
            Some(sticks) => json!({"asked": true, "sticks": sticks}),
            None => json!({"asked": false, "why": format!("adb's shell said: {}", text.trim().chars().take(200).collect::<String>())}),
        },
    }
}

/// The answer of `mounts`' script: None where it did not run to its end.
fn parse_mounts(text: &str) -> Option<Value> {
    let mut sticks = serde_json::Map::new();
    let mut whole = false;
    for l in text.lines().filter_map(|l| l.trim().strip_prefix("SCRIBBLER-USB ")) {
        let mut w = l.split_whitespace();
        match w.next() {
            Some("end") => whole = true,
            Some(serial) => {
                let Some(slot) = serial.strip_prefix("SCRIBBLER") else { continue };
                let Some(disk) = w.next() else { continue };
                // (/proc/mounts writes a space in a name as \040)
                let mount = w.next().map(|p| p.replace("\\040", " "));
                sticks.insert(slot.to_lowercase(), json!({"disk": disk, "mount": mount}));
            }
            None => {}
        }
    }
    whole.then_some(Value::Object(sticks))
}

/// After a stick was plugged into the running printer: waits until its Linux has mounted it,
/// `seconds` at most (a K1C needs 3-4 s), telling the steps "waiting" (its kernel has no disk
/// yet), "mounting" (a disk, not mounted) and at the end "mounted", "not-mounted" or
/// "not-asked", which is also what is returned.
pub fn wait_mounted(m: &Machine, slot: &str, seconds: f64, step: Steps) -> Value {
    let began = Instant::now();
    let mut told = String::new();
    let mut disk: Option<String> = None;
    loop {
        let waited = (began.elapsed().as_secs_f64() * 10.0).round() / 10.0;
        let now = mounts(m);
        let end = if now["asked"] != true {
            Some(json!({"slot": slot, "step": "not-asked", "why": now["why"]}))
        } else {
            let mine = &now["sticks"][slot];
            disk = mine["disk"].as_str().map(str::to_string).or(disk);
            if mine["mount"].is_string() {
                Some(json!({"slot": slot, "step": "mounted", "disk": mine["disk"], "mount": mine["mount"], "waited": waited}))
            } else if began.elapsed().as_secs_f64() >= seconds {
                Some(json!({"slot": slot, "step": "not-mounted", "seen": disk.is_some(), "disk": disk, "waited": waited}))
            } else {
                None
            }
        };
        if let Some(end) = end {
            step(end.clone());
            return end;
        }
        let at = if disk.is_some() { "mounting" } else { "waiting" };
        if told != at {
            told = at.to_string();
            step(json!({"slot": slot, "step": at, "disk": disk}));
        }
        std::thread::sleep(Duration::from_millis(300));
    }
}

/// Asks the printer's Linux, through our adb, to write out and unmount the stick with that
/// serial number.
fn let_go(m: &Machine, slot: &str) -> LetGo {
    let script = format!(
        "S={serial}; found=; for b in /sys/block/sd*; do [ -e \"$b/device\" ] || continue; d=$(cd -P \"$b/device\" 2>/dev/null && pwd); \
         while [ -n \"$d\" ] && [ \"$d\" != / ]; do if [ -f \"$d/serial\" ]; then [ \"$(cat \"$d/serial\")\" = \"$S\" ] && found=${{b##*/}}; break; fi; d=${{d%/*}}; done; done; \
         [ -n \"$found\" ] || {{ echo SCRIBBLER-USB nodisk; exit 0; }}; sync; r=clean; \
         while read dev mp rest; do case \"$dev\" in /dev/$found*) mp=$(printf '%b' \"$mp\"); umount \"$mp\" 2>/dev/null || r=\"busy $mp\";; esac; done < /proc/mounts; \
         sync; echo SCRIBBLER-USB $r",
        serial = serial(slot));
    match guest(m, script, Duration::from_secs(30)) {
        Ok(text) => match text.lines().find_map(|l| l.trim().strip_prefix("SCRIBBLER-USB ")) {
            Some("clean") => LetGo::Clean,
            Some("nodisk") => LetGo::NotSeen,
            Some(busy) => LetGo::Busy(busy.trim_start_matches("busy ").to_string()),
            None => LetGo::NotAsked(format!("adb's shell said: {}", text.trim().chars().take(200).collect::<String>())),
        },
        Err(why) => LetGo::NotAsked(why),
    }
}

fn let_go_line(l: &LetGo) -> String {
    match l {
        LetGo::Clean => "the printer unmounted it".into(),
        LetGo::Busy(mp) => format!("the printer would not unmount it ({mp} is in use): taken out all the same, after its Linux wrote out what it held"),
        LetGo::NotSeen => "the printer's Linux had no such disk".into(),
        LetGo::NotAsked(why) => format!("the printer was not asked to unmount it ({why}): taken out as it was"),
    }
}

fn find<'a>(all: &'a [Value], what: &str) -> Result<&'a Value> {
    let by = |f: &dyn Fn(&Value) -> bool| -> Vec<&'a Value> { all.iter().filter(|s| f(s)).collect() };
    let path = Path::new(what).canonicalize().ok();
    for found in [by(&|s| slot_of(s) == what), by(&|s| s["name"] == what), by(&|s| path.as_deref().is_some_and(|p| Path::new(s["path"].as_str().unwrap_or("")) == p))] {
        match found.len() {
            0 => {}
            1 => return Ok(found[0]),
            _ => bail!("more than one stick is \"{what}\": name it by its slot (usb1 ...)"),
        }
    }
    bail!("no stick \"{what}\" is plugged in (scribbler usb ID lists them)")
}

/// Takes a stick out: of the running printer now (asked to unmount first), and out of what is
/// remembered. A folder's stick is copied back (`copy_back`) unless read-only.
pub fn unplug(m: &mut Machine, what: &str, say: &dyn Fn(&str), step: Steps) -> Result<Value> {
    let all = sticks(m);
    let s = find(&all, what)?.clone();
    let slot = slot_of(&s).to_string();
    let mut result = json!({"slot": slot, "kind": s["kind"], "path": s["path"]});
    let pad = m.endpoints().find("pad-qmp").filter(|_| m.running());
    if let Some(pad) = pad.filter(|p| plugged_ids(p).contains(&format!("{slot}dev"))) {
        step(json!({"slot": slot, "step": "asking"}));
        let how = let_go(m, &slot);
        say(&format!("{slot}: {}", let_go_line(&how)));
        result["let_go"] = json!(let_go_line(&how));
        step(json!({"slot": slot, "step": "pulling"}));
        ask(&pad, "device_del", json!({"id": format!("{slot}dev")}))?;
        let until = Instant::now() + Duration::from_secs(15);
        while plugged_ids(&pad).contains(&format!("{slot}dev")) {
            if Instant::now() > until {
                bail!("the emulator did not let the stick go in 15 s: it is still plugged in");
            }
            std::thread::sleep(Duration::from_millis(100));
        }
        // the image closed, if taking the device out has not done that
        let _ = hmp(&pad, &format!("drive_del {slot}"));
        step(json!({"slot": slot, "step": "pulled"}));
    }
    if s["kind"] == "folder" {
        // (a stick that was only remembered, never in a printer that ran, has no image)
        if manifest_of(m, &slot).is_file() {
            let r = finish_folder(m, &s, step);
            for l in report_lines(&r) {
                say(&l);
            }
            result["copied_back"] = r;
        } else {
            say(&format!("{slot}: taken out of the socket; it was not in a running printer, so there is nothing to copy back"));
        }
        let _ = std::fs::remove_file(report_of(m, &slot));
    } else if Path::new(s["path"].as_str().unwrap_or("")).starts_with(m.dir.join(DIR)) {
        say(&format!("the blank stick's image stays where it is: {} (plug it in again as a file, or delete it)", s["path"].as_str().unwrap_or("")));
    }
    set_sticks(m, sticks(m).into_iter().filter(|x| slot_of(x) != slot).collect())?;
    step(json!({"slot": slot, "step": "out"}));
    Ok(result)
}

/// Before the printer is switched off: its Linux is asked to let go of the sticks it may have
/// written to (folders' and files' that are not read-only).
pub fn before_stop(m: &Machine) {
    let Some(pad) = m.endpoints().find("pad-qmp").filter(|_| m.running()) else { return };
    let ids = plugged_ids(&pad);
    for s in sticks(m) {
        if s["ro"] != true && ids.contains(&format!("{}dev", slot_of(&s))) {
            if let LetGo::NotAsked(_) = let_go(m, slot_of(&s)) {
                return;
            }
        }
    }
}

/// After the printer's emulators have ended: the folders' sticks copied back. They stay
/// remembered; the next start makes them anew from their folders.
pub fn stopped(m: &Machine, say: &dyn Fn(&str)) {
    for s in sticks(m) {
        if s["kind"] == "folder" && manifest_of(m, slot_of(&s)).is_file() {
            let r = finish_folder(m, &s, &|_| {});
            for l in report_lines(&r) {
                say(&l);
            }
        }
    }
}

/// A folder's stick that is out of the emulator: copied back unless read-only, its image and
/// list removed (the image kept where it was not consistent). The report is also kept as the
/// stick's last.
fn finish_folder(m: &Machine, s: &Value, step: Steps) -> Value {
    let slot = slot_of(s);
    let (image, manifest) = (image_of(m, s), manifest_of(m, slot));
    let mut r = if s["ro"] == true {
        json!({"slot": slot, "read_only": true})
    } else {
        let thin = Thinned::new(step);
        step(json!({"slot": slot, "step": "checking"}));
        match copy_back_with(&image, &manifest, Path::new(s["path"].as_str().unwrap_or("")), &mut |done, total, written| {
            thin.tell(json!({"slot": slot, "step": "comparing", "done": done, "total": total, "written": written}));
        }) {
            Ok(v) => v,
            Err(e) => json!({"consistent": false, "problems": [format!("{e:#}")]}),
        }
    };
    r["slot"] = json!(slot);
    r["folder"] = s["path"].clone();
    if r["consistent"] == false {
        let kept = m.dir.join(DIR).join(format!("{slot}-kept.img"));
        if std::fs::rename(&image, &kept).is_ok() {
            r["kept"] = json!(kept.display().to_string());
        }
    } else {
        let _ = std::fs::remove_file(&image);
    }
    let _ = std::fs::remove_file(&manifest);
    let _ = std::fs::write(report_of(m, slot), serde_json::to_vec(&r).unwrap_or_default());
    r
}

/// A copying back's report as lines for a person.
pub fn report_lines(r: &Value) -> Vec<String> {
    let slot = r["slot"].as_str().unwrap_or("");
    let folder = r["folder"].as_str().unwrap_or("");
    let list = |k: &str| -> Vec<String> { r[k].as_array().into_iter().flatten().map(|v| match v {
        Value::String(s) => s.clone(),
        v => format!("{} ({})", v[0].as_str().unwrap_or(""), v[1].as_str().unwrap_or("")),
    }).collect() };
    let mut out = Vec::new();
    if r["read_only"] == true {
        out.push(format!("{slot}: read-only - nothing copied back to {folder}"));
        return out;
    }
    if r["consistent"] == false {
        out.push(format!("{slot}: the stick's file system is NOT consistent - nothing was copied back to {folder}:"));
        out.extend(list("problems").into_iter().take(10).map(|p| format!("  {p}")));
        if let Some(k) = r["kept"].as_str() {
            out.push(format!("  the stick's image is kept: {k} (plug it into a printer as a file to let its Linux repair or read it)"));
        }
        return out;
    }
    if r["dirty"] == true {
        out.push(format!("{slot}: the printer had not unmounted the stick; its file system was checked and is consistent - what the printer had not written out yet is not on it"));
    }
    let (copied, replaced, conflicts, left) = (list("copied"), list("replaced"), list("conflicts"), list("left"));
    out.push(format!("{slot}: copied back to {folder}: {} new, {} changed{}{}", copied.len(), replaced.len(),
        if conflicts.is_empty() { String::new() } else { format!(", {} kept beside the folder's own", conflicts.len()) },
        match r["deleted_kept"].as_u64() { Some(n) if n > 0 => format!("; {n} the printer deleted stay in the folder"), _ => String::new() }));
    for (what, names) in [("new", &copied), ("changed", &replaced), ("beside the folder's own", &conflicts), ("left on the stick", &left)] {
        for n in names.iter().take(20) {
            out.push(format!("  {what}: {n}"));
        }
        if names.len() > 20 {
            out.push(format!("  ... and {} more {what}", names.len() - 20));
        }
    }
    out
}

/// A name from a stick that may be a file's name on this computer, whichever kind it is.
fn safe_name(name: &str) -> bool {
    let stem = name.split('.').next().unwrap_or("").to_ascii_uppercase();
    let reserved = matches!(stem.as_str(), "CON" | "PRN" | "AUX" | "NUL") || (stem.len() == 4 && (stem.starts_with("COM") || stem.starts_with("LPT")) && stem.as_bytes()[3].is_ascii_digit());
    fat::name_ok(name) && !reserved
}

fn sha_of(read: &mut dyn Read) -> Result<String> {
    let mut h = Sha256::new();
    let mut buf = vec![0u8; 1 << 20];
    loop {
        let n = read.read(&mut buf)?;
        if n == 0 {
            return Ok(fat::hex(&h.finalize()));
        }
        h.update(&buf[..n]);
    }
}

struct Hashing<'a>(Sha256, &'a mut dyn FnMut(usize));
impl Write for Hashing<'_> {
    fn write(&mut self, b: &[u8]) -> std::io::Result<usize> {
        self.0.update(b);
        (self.1)(b.len());
        Ok(b.len())
    }
    fn flush(&mut self) -> std::io::Result<()> {
        Ok(())
    }
}

/// Where the printer's version of a file goes when the folder's own stays: the first free
/// "NAME (from the printer).EXT". None: one of them has these very contents already.
fn beside(dest: &Path, sha: &str) -> Option<PathBuf> {
    let stem = dest.file_stem().map(|s| s.to_string_lossy().into_owned()).unwrap_or_default();
    let ext = dest.extension().map(|e| format!(".{}", e.to_string_lossy())).unwrap_or_default();
    for n in 1.. {
        let p = dest.with_file_name(if n == 1 { format!("{stem} (from the printer){ext}") } else { format!("{stem} (from the printer {n}){ext}") });
        match std::fs::symlink_metadata(&p) {
            Err(_) => return Some(p),
            Ok(m) if m.is_file() && std::fs::File::open(&p).ok().and_then(|mut f| sha_of(&mut f).ok()).as_deref() == Some(sha) => return None,
            Ok(_) => {}
        }
    }
    None
}

/// Copies what the printer wrote on a folder's stick back into the folder, by the rule at the
/// top of this file. `manifest`: what was put on the stick when it was made.
pub fn copy_back(image: &Path, manifest: &Path, folder: &Path) -> Result<Value> {
    copy_back_with(image, manifest, folder, &mut |_, _, _| {})
}

/// `copy_back`, telling how far it is once the stick is checked: bytes of the stick's files
/// read and compared, of how many, and the files written into the folder so far.
pub fn copy_back_with(image: &Path, manifest: &Path, folder: &Path, on: &mut dyn FnMut(u64, u64, usize)) -> Result<Value> {
    let mut v = fat::Volume::open(image)?;
    let checked = v.check();
    if !checked.problems.is_empty() {
        return Ok(json!({"consistent": false, "dirty": v.dirty, "problems": checked.problems}));
    }
    if !folder.is_dir() {
        bail!("the folder {} is not there any more", folder.display());
    }
    let man: Value = serde_json::from_slice(&std::fs::read(manifest).context("the list of what was put on the stick is missing")?)?;
    // by their names in lower case (FAT does not tell upper from lower): what was put on the stick
    let mut put: HashMap<String, &Value> = HashMap::new();
    let mut dirs: HashMap<String, String> = HashMap::new();
    for f in man["files"].as_array().into_iter().flatten() {
        put.insert(f["path"].as_str().unwrap_or("").to_lowercase(), f);
    }
    for d in man["dirs"].as_array().into_iter().flatten().filter_map(|d| d.as_str()) {
        dirs.insert(d.to_lowercase(), d.to_string());
    }
    let (mut copied, mut replaced, mut conflicts, mut left): (Vec<String>, Vec<String>, Vec<String>, Vec<Value>) = Default::default();
    let mut seen: std::collections::HashSet<String> = Default::default();
    let mut items = checked.items;
    items.sort_by(|a, b| a.path.cmp(&b.path));
    let total: u64 = items.iter().filter(|i| !i.dir).map(|i| i.size).sum();
    let mut read = 0u64;
    on(0, total, 0);
    for item in &items {
        // (counted at the top: every way out of a round below has the file behind it)
        let before = read;
        if !item.dir {
            read += item.size;
        }
        let written = copied.len() + replaced.len() + conflicts.len();
        let shown = item.path.join("/");
        if let Some(bad) = item.path.iter().find(|c| !safe_name(c)) {
            left.push(json!([shown, format!("\"{bad}\" is not a name a file can have here")]));
            continue;
        }
        // the folder's own spelling of the folders above it, where they were put on the stick
        let mut rel = String::new();
        for (i, c) in item.path.iter().enumerate() {
            let so_far = if rel.is_empty() { c.clone() } else { format!("{rel}/{c}") };
            let known = if i + 1 < item.path.len() || item.dir { dirs.get(&item.path[..=i].join("/").to_lowercase()).cloned() } else { None };
            rel = known.unwrap_or(so_far);
        }
        let was = if item.dir { None } else { put.get(&shown.to_lowercase()).copied() };
        if let Some(w) = was {
            rel = w["path"].as_str().unwrap_or(&rel).to_string();
        }
        seen.insert(shown.to_lowercase());
        let dest = rel.split('/').fold(folder.to_path_buf(), |p, c| p.join(c));
        // never through a link that is in the folder
        let mut at = folder.to_path_buf();
        let parts: Vec<&str> = rel.split('/').collect();
        let through_link = parts.iter().take(parts.len() - 1).any(|c| {
            at = at.join(c);
            std::fs::symlink_metadata(&at).map(|m| !m.is_dir()).unwrap_or(false)
        });
        if through_link {
            left.push(json!([shown, "a link or a file is in the folder where this needs a folder"]));
            continue;
        }
        let there = std::fs::symlink_metadata(&dest).ok();
        if item.dir {
            match there {
                Some(m) if m.is_dir() => {}
                Some(_) => left.push(json!([shown, "the folder has a file or link by this name"])),
                None => std::fs::create_dir_all(&dest).with_context(|| format!("{}", dest.display()))?,
            }
            continue;
        }
        if there.as_ref().is_some_and(|m| !m.is_file()) {
            left.push(json!([shown, "the folder has a folder or link by this name"]));
            continue;
        }
        let mut within = 0u64;
        let mut h = Hashing(Sha256::new(), &mut |n| {
            within += n as u64;
            on(before + within, total, written);
        });
        v.read(item, &mut h)?;
        let on_stick = fat::hex(&h.0.finalize());
        if was.is_some_and(|w| w["sha256"] == on_stick.as_str() && w["size"].as_u64() == Some(item.size)) {
            continue; // as it was put there
        }
        let folder_sha = match &there {
            Some(_) => Some(sha_of(&mut std::fs::File::open(&dest)?)?),
            None => None,
        };
        if folder_sha.as_deref() == Some(on_stick.as_str()) {
            continue; // the folder has the same already
        }
        // the folder's file is as it was when the stick was made (or gone): the printer's takes its place
        let untouched = match (&there, was) {
            (None, _) => true,
            (Some(m), Some(w)) => {
                let mtime = m.modified().ok().and_then(|t| t.duration_since(UNIX_EPOCH).ok()).map(|d| d.as_secs());
                (m.len() == w["size"].as_u64().unwrap_or(u64::MAX) && mtime == w["mtime"].as_u64()) || folder_sha.as_deref() == w["sha256"].as_str()
            }
            (Some(_), None) => false,
        };
        let to = if untouched {
            dest.clone()
        } else {
            match beside(&dest, &on_stick) {
                Some(p) => p,
                None => continue,
            }
        };
        if let Some(parent) = to.parent() {
            std::fs::create_dir_all(parent)?;
        }
        let tmp = to.with_file_name(format!(".scribbler-usb-{}.tmp", std::process::id()));
        let written = (|| -> Result<()> {
            let mut f = std::fs::File::create(&tmp)?;
            v.read(item, &mut f)?;
            f.sync_all()?;
            drop(f);
            std::fs::rename(&tmp, &to)?;
            Ok(())
        })();
        if let Err(e) = written {
            let _ = std::fs::remove_file(&tmp);
            return Err(e.context(format!("writing {}", to.display())));
        }
        let name = to.strip_prefix(folder).unwrap_or(&to).display().to_string();
        if !untouched {
            conflicts.push(name);
        } else if there.is_some() {
            replaced.push(name);
        } else {
            copied.push(name);
        }
    }
    on(total, total, copied.len() + replaced.len() + conflicts.len());
    let deleted = put.keys().filter(|k| !seen.contains(*k)).count();
    Ok(json!({"consistent": true, "dirty": v.dirty, "copied": copied, "replaced": replaced, "conflicts": conflicts, "left": left, "deleted_kept": deleted}))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn sizes() {
        assert_eq!(parse_size("512M").unwrap(), 512 << 20);
        assert_eq!(parse_size("4g").unwrap(), 4 << 30);
        assert_eq!(parse_size("1.5GiB").unwrap(), 1536 << 20);
        assert_eq!(parse_size("100000000").unwrap(), 96 << 20);
        assert!(parse_size("big").is_err() && parse_size("4T").is_err());
        assert!(safe_name("a b.gcode") && !safe_name("nul.txt") && !safe_name("COM1") && !safe_name("../x") && !safe_name(".."));
    }

    #[test]
    fn mounts_answer() {
        let all = parse_mounts("SCRIBBLER-USB SCRIBBLERUSB1 sda /tmp/udisk/sda1\nnoise\nSCRIBBLER-USB SCRIBBLERUSB3 sdc\nSCRIBBLER-USB SCRIBBLERUSB2 sdb /mnt/my\\040stick /mnt/again\nSCRIBBLER-USB end\n").unwrap();
        assert_eq!(all, json!({"usb1": {"disk": "sda", "mount": "/tmp/udisk/sda1"}, "usb3": {"disk": "sdc", "mount": null}, "usb2": {"disk": "sdb", "mount": "/mnt/my stick"}}));
        assert_eq!(parse_mounts("SCRIBBLER-USB end"), Some(json!({})));
        // cut off before its end: not an answer
        assert_eq!(parse_mounts("SCRIBBLER-USB SCRIBBLERUSB1 sda /tmp/udisk/sda1\n"), None);
        assert_eq!(parse_mounts("sh: not found"), None);
    }

    #[test]
    fn steps_of_a_stick() {
        let d = std::env::temp_dir().join(format!("scribbler-usb-steps-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&d);
        let folder = d.join("folder");
        std::fs::create_dir_all(folder.join("sub")).unwrap();
        for n in 0..5 {
            std::fs::write(folder.join(format!("sub/{n}.bin")), vec![n as u8; 3 << 20]).unwrap();
        }
        let image = d.join("stick.img");
        let mut seen: Vec<fat::Phase> = Vec::new();
        let built = fat::build_with(Some(&folder), &image, fat::MIN_SIZE, "T", &mut |p| seen.push(p)).unwrap();
        assert_eq!(seen[0], fat::Phase::Reading { files: 1 });
        assert!(seen.contains(&fat::Phase::Reading { files: 6 }), "the folder and its five files");
        assert!(seen.contains(&fat::Phase::Writing { done: 0, total: 15 << 20 }));
        assert_eq!(seen[seen.len() - 2..], [fat::Phase::Writing { done: 15 << 20, total: 15 << 20 }, fat::Phase::Finishing]);
        let writes: Vec<u64> = seen.iter().filter_map(|p| match p { fat::Phase::Writing { done, .. } => Some(*done), _ => None }).collect();
        assert!(writes.len() >= 15 && writes.windows(2).all(|w| w[0] <= w[1]), "never backwards");
        // copying back: every byte of the stick's files counted once
        let manifest = d.join("m.json");
        // (one file on the stick is not as the list has it - "the printer wrote it" - and gone from the folder)
        std::fs::write(&manifest, serde_json::to_vec(&json!({"files": built.files.iter().map(|f| json!({"path": f.path, "size": f.size, "mtime": f.mtime,
            "sha256": if f.path == "sub/3.bin" { "other" } else { f.sha256.as_str() }})).collect::<Vec<_>>(), "dirs": built.dirs})).unwrap()).unwrap();
        std::fs::remove_file(folder.join("sub/3.bin")).unwrap();
        let mut at: Vec<(u64, u64, usize)> = Vec::new();
        let r = copy_back_with(&image, &manifest, &folder, &mut |done, total, written| at.push((done, total, written))).unwrap();
        assert_eq!(r["copied"], json!(["sub/3.bin".replace('/', std::path::MAIN_SEPARATOR_STR)]));
        assert_eq!(at[0], (0, 15 << 20, 0));
        assert_eq!(*at.last().unwrap(), (15 << 20, 15 << 20, 1));
        assert!(at.windows(2).all(|w| w[0].0 <= w[1].0 && w[1].0 <= w[1].1));
        // the lines of the command
        assert_eq!(step_line(&json!({"slot": "usb1", "step": "making", "done": 5, "total": 10})).unwrap(), "usb1: making the stick... 50 %");
        assert_eq!(step_line(&json!({"slot": "usb1", "step": "not-mounted", "disk": null, "waited": 20.0})).unwrap(), "usb1: the printer has not mounted it after 20 s - its kernel saw the stick: no");
        assert_eq!(step_line(&json!({"slot": "usb1", "step": "plugged"})), None);
        // thinned: a step of another kind always, the same kind not at once again - but the whole
        let told = std::cell::RefCell::new(Vec::new());
        let to = |v: Value| told.borrow_mut().push(v);
        let thin = Thinned::new(&to);
        for (step, done) in [("reading", 0), ("making", 0), ("making", 1), ("making", 2), ("making", 10), ("finishing", 0)] {
            thin.tell(json!({"step": step, "done": done, "total": 10}));
        }
        let kinds: Vec<String> = told.borrow().iter().map(|v| format!("{}{}", v["step"].as_str().unwrap(), v["done"])).collect();
        assert_eq!(kinds, ["reading0", "making0", "making10", "finishing0"]);
        let _ = std::fs::remove_dir_all(&d);
    }

    /// A stick made from a folder, "written to by a printer" (a second image made from a changed
    /// copy of the folder stands in for the printer's writes), copied back by the rule.
    #[test]
    fn copy_back_rule() {
        let d = std::env::temp_dir().join(format!("scribbler-usb-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&d);
        let (folder, printer) = (d.join("folder"), d.join("printer"));
        for f in [&folder, &printer] {
            std::fs::create_dir_all(f.join("Sub")).unwrap();
            std::fs::write(f.join("same.gcode"), b"same").unwrap();
            std::fs::write(f.join("changed by printer.txt"), b"old").unwrap();
            std::fs::write(f.join("changed by both.txt"), b"old").unwrap();
            std::fs::write(f.join("deleted by printer.txt"), b"x").unwrap();
            std::fs::write(f.join("Sub/inner.txt"), b"inner").unwrap();
        }
        let image = d.join("stick.img");
        let built = fat::build(Some(&folder), &image, fat::MIN_SIZE, "T").unwrap();
        let manifest = d.join("m.json");
        std::fs::write(&manifest, serde_json::to_vec(&json!({"files": built.files.iter().map(|f| json!({"path": f.path, "size": f.size, "mtime": f.mtime, "sha256": f.sha256})).collect::<Vec<_>>(), "dirs": built.dirs})).unwrap()).unwrap();
        // the printer's doing
        std::fs::write(printer.join("changed by printer.txt"), b"new from printer").unwrap();
        std::fs::write(printer.join("changed by both.txt"), b"printer's").unwrap();
        std::fs::remove_file(printer.join("deleted by printer.txt")).unwrap();
        std::fs::create_dir_all(printer.join("logs/2026")).unwrap();
        std::fs::write(printer.join("logs/2026/klippy.log"), vec![b'k'; 100_000]).unwrap();
        std::fs::write(printer.join("sub/new in sub.txt"), b"n").unwrap_or_else(|_| std::fs::write(printer.join("Sub/new in sub.txt"), b"n").unwrap());
        std::fs::write(printer.join("new but taken.txt"), b"printer").unwrap();
        fat::build(Some(&printer), &image, fat::MIN_SIZE, "T").unwrap();
        // the user's doing meanwhile
        std::fs::write(folder.join("changed by both.txt"), b"user's, longer").unwrap();
        std::fs::write(folder.join("new but taken.txt"), b"user").unwrap();
        std::fs::write(folder.join("users own.txt"), b"u").unwrap();

        let r = copy_back(&image, &manifest, &folder).unwrap();
        assert_eq!(r["consistent"], true, "{r}");
        let read = |n: &str| std::fs::read_to_string(folder.join(n)).unwrap();
        assert_eq!(read("same.gcode"), "same");
        assert_eq!(read("changed by printer.txt"), "new from printer");
        assert_eq!(read("changed by both.txt"), "user's, longer");
        assert_eq!(read("changed by both (from the printer).txt"), "printer's");
        assert_eq!(read("deleted by printer.txt"), "x");
        assert_eq!(read("new but taken.txt"), "user");
        assert_eq!(read("new but taken (from the printer).txt"), "printer");
        assert_eq!(read("users own.txt"), "u");
        assert_eq!(read("Sub/new in sub.txt"), "n");
        assert_eq!(std::fs::read(folder.join("logs/2026/klippy.log")).unwrap().len(), 100_000);
        assert_eq!(r["copied"].as_array().unwrap().len(), 2, "{r}");
        assert_eq!(r["replaced"], json!(["changed by printer.txt"]));
        assert_eq!(r["conflicts"].as_array().unwrap().len(), 2);
        assert_eq!(r["deleted_kept"], 1);
        assert!(report_lines(&r).iter().any(|l| l.contains("2 new, 1 changed, 2 kept beside")));
        // a second time: nothing more to do, nothing doubled
        let again = copy_back(&image, &manifest, &folder).unwrap();
        assert_eq!((again["copied"].as_array().unwrap().len(), again["replaced"].as_array().unwrap().len(), again["conflicts"].as_array().unwrap().len()), (0, 0, 0), "{again}");

        // an inconsistent stick: nothing copied
        let mut raw = std::fs::read(&image).unwrap();
        let fat_at = (2048 + 32) * 512;
        raw[fat_at + 12..fat_at + 16].copy_from_slice(&3u32.to_le_bytes()); // cluster 3 points at itself
        std::fs::write(&image, &raw).unwrap();
        let bad = copy_back(&image, &manifest, &folder).unwrap();
        assert_eq!(bad["consistent"], false);
        assert!(report_lines(&bad)[0].contains("NOT consistent"));
        let _ = std::fs::remove_dir_all(&d);
    }
}
