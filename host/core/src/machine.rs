//! The printers: each a directory under the work directory's "machines" with machine.json (name,
//! model, mods, settings), disk.img (its eMMC), cfg/ and fw/ (the Klipper configuration and the
//! chips' firmware as its firmware ships them), printer.json (the simulator's description, made
//! at each start from the configuration then in force) and, while started, its run directory.

use crate::board::Board;
use crate::qmp::{ask, Endpoints, Qmp};
use crate::{allwinner, cfg, cfs, disk, firmware, mods, nano, paths, proto};
use anyhow::{anyhow, bail, Context, Result};
use indexmap::IndexMap;
use serde_json::{json, Value};
use std::io::{Read, Seek, SeekFrom, Write};
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

/// Of a started printer with a network, reachable on this computer at net_port, +1, ...: its web
/// page, Creality's LAN protocol, and Fluidd and Moonraker where installed.
pub const GUEST_PORTS: [u16; 4] = [80, 9999, 4408, 7125];

/// The printer's ports added since GUEST_PORTS, each at a port of this computer of its own
/// (the machine's "net_more": {"4409": port}), so that the ports printers already had stay as
/// they were: Mainsail beside Fluidd, as SimpleAF puts it; and the printer's SSH server, where
/// its firmware runs one (`ssh -p PORT root@127.0.0.1`, the port in status's net_more under "22").
pub const MORE_GUEST_PORTS: [u16; 2] = [4409, SSH_GUEST_PORT];

/// The SSH server's port on a printer: forwarded, and no web page.
pub const SSH_GUEST_PORT: u16 = 22;

/// Where the ports of MORE_GUEST_PORTS are given from (below them: net_port's, from 8401 up)
const MORE_PORTS_FROM: u64 = 8701;

/// The stock configuration and its mods, which the machine is described from with setting
/// hardware=stock (`Machine::hardware_config`).
pub const HARDWARE_CFG: &str = "cfg-hw";

pub fn models() -> Value {
    serde_json::from_str(include_str!("models.json")).expect("models.json")
}

pub fn model(id: &str) -> Option<Value> {
    models().as_array()?.iter().find(|m| m["id"] == id).cloned()
}

/// The models, each with whether its firmware is at hand or can be fetched.
pub fn models_listed() -> Value {
    let mut all = models();
    for m in all.as_array_mut().unwrap() {
        let files: Vec<String> = m["firmware"]["files"].as_array().into_iter().flatten().filter_map(|s| s.as_str().map(str::to_string)).collect();
        m["firmware_at_hand"] = json!(firmware::find(&files).is_some());
        m["can_fetch"] = json!(m["firmware"]["fetch"].is_string() || m["firmware"]["fetch"].is_object());
        // whether a printer of it can be made at all (a model the emulator cannot run yet says why not in "why")
        m["can_make"] = json!(m["state"] != "not yet" && m["pad"].is_string());
        if let Some(b) = Board::of_model(m) {
            m["board"] = b.summary();
        }
        // the boot loaders a new one can be given, the usual one first (none where the firmware brings its own)
        m["boot_loaders"] = json!(firmware::boot_loaders(m));
        // the window's "Developer access" for it (`developer::access`)
        m["developer"] = crate::developer::access(m);
    }
    // A printer with several firmware lines (each a model of its own here, as its files and
    // settings differ): every model of it lists them all, the printer's first line first.
    let listed = all.clone();
    for m in all.as_array_mut().unwrap() {
        let of = m["line_of"].as_str().or(m["id"].as_str()).unwrap_or("").to_string();
        let lines: Vec<Value> = listed
            .as_array()
            .into_iter()
            .flatten()
            .filter(|o| o["id"] == of.as_str() || o["line_of"] == of.as_str())
            .map(|o| json!({"id": o["id"], "line": o["line"], "state": o["state"]}))
            .collect();
        if lines.len() > 1 {
            m["lines"] = json!(lines);
        }
    }
    all
}

fn now() -> f64 {
    SystemTime::now().duration_since(UNIX_EPOCH).map(|d| d.as_secs_f64()).unwrap_or(0.0)
}

fn valid_id(id: &str) -> bool {
    !id.is_empty() && id.len() <= 80 && id.chars().all(|c| c.is_ascii_lowercase() || c.is_ascii_digit() || c == '-')
}

pub(crate) fn slug(name: &str) -> String {
    let mut s = String::new();
    for c in name.to_lowercase().chars() {
        if c.is_ascii_alphanumeric() {
            s.push(c);
        } else if !s.ends_with('-') && !s.is_empty() {
            s.push('-');
        }
    }
    let s = s.trim_matches('-').chars().take(40).collect::<String>();
    let s = if s.is_empty() { "printer".to_string() } else { s };
    let mut out = s.clone();
    let mut n = 1;
    while paths::machines().join(&out).exists() {
        n += 1;
        out = format!("{s}-{n}");
    }
    out
}

fn tail(path: &Path, bytes: u64) -> Vec<u8> {
    let Ok(mut f) = std::fs::File::open(path) else { return Vec::new() };
    let len = f.seek(SeekFrom::End(0)).unwrap_or(0);
    let _ = f.seek(SeekFrom::Start(len.saturating_sub(bytes)));
    let mut out = Vec::new();
    let _ = f.read_to_end(&mut out);
    out
}

fn last_lines(text: &str, n: usize) -> String {
    let lines: Vec<&str> = text.lines().collect();
    lines[lines.len().saturating_sub(n)..].join("\n")
}

/// Fast heating's default: a heater at full power heats this many times faster.
pub const FAST_HEAT: f64 = 20.0;

/// The settings of the simulated heaters, checked: fast_heat (on|off, or how many times faster
/// a heater heats while Klipper holds it at full power, 2..100; on: FAST_HEAT) and heat_scale
/// (1..10: the whole heating and cooling curve that many times faster).
pub fn check_heat_setting(k: &str, v: &Value) -> Result<Value> {
    let n = v.as_f64().or_else(|| v.as_str().and_then(|s| s.trim().parse().ok()));
    if k == "fast_heat" {
        match (v.as_str().map(str::trim), v.as_bool(), n) {
            (Some("on"), ..) | (_, Some(true), _) => Ok(json!("on")),
            (Some("off"), ..) | (_, Some(false), _) => Ok(json!("off")),
            (_, _, Some(n)) if n == 1.0 => Ok(json!("off")),
            (_, _, Some(n)) if (2.0..=100.0).contains(&n) => Ok(json!(n)),
            _ => bail!("fast_heat: on (a heater at full power heats {FAST_HEAT} times faster, until Klipper backs it off near its target), off, or 2..100 (that many times)"),
        }
    } else {
        match n {
            Some(n) if (1.0..=10.0).contains(&n) => Ok(json!(n)),
            _ => bail!("heat_scale: 1..10 (every heater heats and cools that many times faster, at every power: its PID was not tuned for that; 1: real)"),
        }
    }
}

/// The description's "heat" from the settings (check_heat_setting), for the simulator's heaters
/// (printer_boards.c, heat_advance); none while both are as real.
pub fn heat_description(settings: &Value) -> Option<Value> {
    let fast = check_heat_setting("fast_heat", &settings["fast_heat"]).ok().map(|v| match v.as_str() {
        Some("on") => FAST_HEAT,
        Some(_) => 1.0,
        None => v.as_f64().unwrap_or(1.0),
    }).unwrap_or(1.0);
    let scale = check_heat_setting("heat_scale", &settings["heat_scale"]).ok().and_then(|v| v.as_f64()).unwrap_or(1.0);
    (fast > 1.0 || scale > 1.0).then(|| json!({"fast": fast, "scale": scale}))
}

pub struct Machine {
    pub id: String,
    pub dir: PathBuf,
    pub meta: Value,
}

pub fn list() -> Vec<Machine> {
    let mut ids: Vec<String> = std::fs::read_dir(paths::machines()).into_iter().flatten().flatten().map(|e| e.file_name().to_string_lossy().to_string()).collect();
    ids.sort();
    ids.iter().filter_map(|id| Machine::open(id).ok()).collect()
}

/// What ties a started printer to the program that started it (`Machine::start_tied`): the
/// writing end of a pipe the printer's `scribbler run` reads. Dropped - or the program gone
/// by a crash or a kill - the printer is switched off; `keep` lets it run on by itself.
pub struct Tie(std::process::ChildStdin);

impl Tie {
    /// The printer goes on running whatever becomes of this program.
    pub fn keep(mut self) {
        let _ = self.0.write_all(b"k");
        let _ = self.0.flush();
    }
}

impl Machine {
    pub fn open(id: &str) -> Result<Machine> {
        let dir = paths::machines().join(id);
        if !valid_id(id) {
            bail!("no such printer");
        }
        let meta = serde_json::from_slice(&std::fs::read(dir.join("machine.json")).map_err(|_| anyhow!("no such printer: {id}"))?)?;
        Ok(Machine { id: id.to_string(), dir, meta })
    }

    pub fn save(&self) -> Result<()> {
        let tmp = self.dir.join("machine.json.new");
        std::fs::write(&tmp, serde_json::to_vec_pretty(&self.meta)?)?;
        std::fs::rename(tmp, self.dir.join("machine.json"))?;
        Ok(())
    }

    pub fn name(&self) -> String {
        self.meta["name"].as_str().unwrap_or(&self.id).to_string()
    }

    pub fn model(&self) -> Value {
        // as the fitted hardware mods make it (the K1 CFS kit: a model that can have boxes)
        crate::hardware_mods::model_with(self.base_model(), &self.meta["settings"])
    }

    /// The printer's model as models.json has it, without what fitted mods add.
    fn base_model(&self) -> Value {
        model(self.meta["model"].as_str().unwrap_or("")).unwrap_or_else(|| json!({"name": self.meta["model"], "pad": "nebula"}))
    }

    /// The board its Linux runs on, by name: "nebula" (the Nebula Pad), "k1", "t113".
    pub fn pad(&self) -> String {
        self.model()["pad"].as_str().unwrap_or("nebula").to_string()
    }

    /// What the launcher knows of that board (boards.json).
    pub fn board(&self) -> Result<Board> {
        let pad = self.pad();
        Board::of_model(&self.model()).or_else(|| Board::by_id(&pad)).ok_or_else(|| anyhow!("unknown board \"{pad}\""))
    }

    /// Where printer_data is kept on a board that has it on its SD card (the K3: "/cxsw", the
    /// card being one file system with no partitions); "" where it is on a partition of the
    /// printer's own storage.
    fn data_dir(&self) -> String {
        self.board().ok().and_then(|b| b.data_card_dir().or(b.data_home().map(|(dir, _)| dir)).map(str::to_string)).unwrap_or_default()
    }

    /// The image file that printer_data is in: the SD card's, or the printer's storage.
    fn data_image(&self) -> PathBuf {
        match (self.data_dir().is_empty(), self.board().ok().and_then(|b| b.card().map(str::to_string))) {
            (false, Some(card)) => self.dir.join(card),
            _ => self.image(),
        }
    }

    fn data_fs<'a>(&self, image: &'a Path) -> Option<disk::Fs<'a>> {
        if let Some((_, n)) = self.board().ok().as_ref().and_then(|b| b.data_home()) {
            return disk::mbr_partition(image, n).map(|offset| disk::Fs { image, offset });
        }
        if self.data_dir().is_empty() {
            disk::Fs::open(image, &self.data_partition())
        } else {
            image.exists().then_some(disk::Fs { image, offset: 0 })
        }
    }

    /// A NAND printer's Klipper configuration: (UBIFS volume, its directory there).
    fn config_volume(&self) -> Option<(String, String)> {
        self.board().ok().and_then(|b| b.config_volume().map(|(v, d)| (v.to_string(), d.to_string())))
    }

    fn data_partition(&self) -> String {
        self.board().map(|b| b.data_partition().to_string()).unwrap_or_else(|_| "userdata".into())
    }

    /// A directory of printer_data, where it really is: the data file system and the path
    /// there, or - where it is a link into another partition of the image, named by the place
    /// that partition is mounted at (the Snapmaker U1: printer_data is on "oem", its gcodes and
    /// logs are links to /userdata/gcodes and /userdata/logs) - that partition's file system
    /// and the path in it.
    fn data_place<'a>(&self, image: &'a Path, dir: &str) -> Option<(disk::Fs<'a>, String)> {
        let fs = self.data_fs(image)?;
        let path = format!("{}/printer_data/{dir}", self.data_dir());
        if let Some(target) = fs.link_target(&path) {
            if let Some((part, rest)) = target.strip_prefix('/').and_then(|t| t.split_once('/')) {
                if let Some(other) = disk::Fs::open(image, part) {
                    return Some((other, format!("/{rest}")));
                }
            }
        }
        Some((fs, path))
    }

    /// A log the printer keeps in printer_data/logs ("moonraker.log"), as its storage has it;
    /// empty: not there. While the printer runs, what it has not yet written out is missing.
    pub fn stored_log(&self, name: &str) -> Vec<u8> {
        let image = self.data_image();
        let Some((fs, dir)) = self.data_place(&image, "logs") else { return Vec::new() };
        fs.read(&format!("{dir}/{name}"))
    }

    /// Before anything is written into, or read for writing back from, one of the image's file
    /// systems: only while the printer is off, and with what the file system's journal holds put
    /// in its place first (`disk::Fs::settle`: a printer here is switched off, never shut down,
    /// and its Linux would replay the journal over what is written now - seen on a K1 Max and
    /// the Hi).
    fn may_write(&self, fs: &disk::Fs) -> Result<()> {
        if self.running() {
            bail!("The printer is on: its storage is changed from outside only while it is off.");
        }
        fs.settle()
    }

    pub fn image(&self) -> PathBuf {
        self.dir.join("disk.img")
    }

    /// Where the emulators' sockets and logs go. Socket paths must stay short (about 100
    /// characters), so a printer deep in the file system runs in the temporary directory.
    pub fn run_dir(&self) -> PathBuf {
        let own = self.dir.join("run");
        if cfg!(windows) {
            return own;
        }
        let user = std::env::var("USER").unwrap_or_default();
        run_dir_among(own, &std::env::temp_dir(), &user, &self.id)
    }

    pub fn endpoints(&self) -> Endpoints {
        Endpoints::load(&self.run_dir())
    }

    pub fn running(&self) -> bool {
        self.endpoints().find("pad-qmp").map(|e| Qmp::connect(&e, Duration::from_secs(1)).is_ok()).unwrap_or(false)
    }

    pub fn desc(&self) -> Value {
        std::fs::read(self.dir.join("printer.json")).ok().and_then(|b| serde_json::from_slice(&b).ok()).unwrap_or(Value::Null)
    }

    fn chip_names(&self) -> Vec<String> {
        self.desc()["mcus"].as_array().into_iter().flatten().filter_map(|m| m["name"].as_str().map(str::to_string)).collect()
    }

    fn first_chip_qmp(&self) -> Result<crate::qmp::Endpoint> {
        let name = self.chip_names().into_iter().next().unwrap_or_else(|| "mcu".into());
        self.endpoints().find(&format!("{name}-qmp")).ok_or_else(|| anyhow!("the printer is not running"))
    }

    // ---- its configuration: the firmware's, or what the printer has made of it since

    /// printer.cfg and the files beside it, as the printer will read them; and whether they
    /// are the printer's own (true) or still the firmware's (it has never been started).
    pub fn read_config(&self) -> (IndexMap<String, String>, bool) {
        let mut files = IndexMap::new();
        let mut own = false;
        let image = self.data_image();
        // where it is: printer_data/config of the data file system, or (NAND) a UBIFS volume's
        let (store, dir): (Option<Box<dyn disk::Files>>, String) = match self.config_volume() {
            Some((volume, dir)) => (crate::nand::UbifsVolume::open(&self.image(), &volume).map(|v| Box::new(v) as Box<dyn disk::Files>), dir),
            None => (self.data_fs(&image).map(|f| Box::new(f) as Box<dyn disk::Files + '_>), format!("{}/printer_data/config", self.data_dir())),
        };
        if let Some(fs) = store {
            let entries: Vec<disk::Entry> = fs.list(&dir).into_iter().filter(|e| !e.dir).collect();
            // (Sovol's includes mainsail.cfg and timelapse.cfg are links into those programs' own directories)
            let links: Vec<String> = entries.iter().filter(|e| e.link).map(|e| e.name.clone()).collect();
            let names: Vec<String> = entries.into_iter().map(|e| e.name).collect();
            if names.iter().any(|n| n == "printer.cfg") {
                own = true;
                for n in names {
                    // printer-20260101_120000.cfg: Klipper's copies from before each SAVE_CONFIG
                    let backup = n.strip_prefix("printer-").map(|r| r.starts_with(|c: char| c.is_ascii_digit())).unwrap_or(false);
                    if n.ends_with(".cfg") && !backup {
                        let path = format!("{dir}/{n}");
                        let data = if links.contains(&n) { fs.read_following(&path) } else { fs.read(&path) };
                        files.insert(n.clone(), String::from_utf8_lossy(&data).to_string());
                    }
                }
            }
        }
        for f in cfg::matching(&self.dir.join("cfg"), "*.cfg") {
            let n = f.file_name().unwrap().to_string_lossy().to_string();
            if !files.contains_key(&n) {
                files.insert(n, String::from_utf8_lossy(&std::fs::read(&f).unwrap_or_default()).to_string());
            }
        }
        (files, own)
    }

    fn write_config(&self, name: &str, text: &str) -> Result<()> {
        if let Some((volume, dir)) = self.config_volume() {
            // a UBIFS volume (NAND): written anew, with what its journal holds
            return crate::nand::write_files(&self.image(), &volume, &[(format!("{dir}/{name}"), text.as_bytes().to_vec(), 0o644)]);
        }
        let image = self.data_image();
        let fs = self.data_fs(&image).ok_or_else(|| anyhow!("the printer's storage has no data partition"))?;
        self.may_write(&fs)?;
        let tmp = self.dir.join("cfg-write.tmp");
        std::fs::write(&tmp, text)?;
        let r = fs.write(&format!("{}/printer_data/config/{name}", self.data_dir()), &tmp);
        let _ = std::fs::remove_file(tmp);
        r
    }

    /// Klipper modules a mod needs and the firmware lacks, into the printer's overlay over its system.
    fn add_klippy_files(&self, files: &[(&str, &str)]) -> Result<()> {
        if let Some(volume) = self.board().ok().and_then(|b| b.overlay_volume().map(str::to_string)) {
            // the overlay is a UBIFS volume (NAND)
            let dir = "/upper/usr/share/klipper/klippy/extras";
            let Some(fs) = crate::nand::UbifsVolume::open(&self.image(), &volume) else { return Ok(()) };
            let there: Vec<String> = disk::Files::list(&fs, dir).into_iter().map(|e| e.name).collect();
            let mut new = Vec::new();
            for (name, url) in files.iter().filter(|(n, _)| !there.iter().any(|t| t == n)) {
                let src = firmware::fetched(name, url).with_context(|| format!("Klipper's {name} is needed for this mod"))?;
                new.push((format!("{dir}/{name}"), std::fs::read(&src)?, 0o644));
            }
            return if new.is_empty() { Ok(()) } else { crate::nand::write_files(&self.image(), &volume, &new) };
        }
        let image = self.image();
        let overlay = self.board().map(|b| b.overlay_partition().to_string()).unwrap_or_else(|_| "rootfs_data".into());
        let Some(fs) = disk::Fs::open(&image, &overlay) else { return Ok(()) };
        let dir = "/upper/usr/share/klipper/klippy/extras";
        if !files.is_empty() {
            // (what is there is read from the file system as the printer left it)
            self.may_write(&fs)?;
        }
        let there: Vec<String> = fs.list(dir).into_iter().map(|e| e.name).collect();
        for (name, url) in files {
            if there.iter().any(|n| n == name) {
                continue;
            }
            let src = firmware::fetched(name, url).with_context(|| format!("Klipper's {name} is needed for this mod"))?;
            fs.mkdirs(dir)?;
            fs.write(&format!("{dir}/{name}"), &src)?;
        }
        Ok(())
    }

    /// For mods: each chip with the pins its firmware keeps for itself and what its firmware can do.
    pub fn chip_table(&self) -> Vec<Value> {
        let fw = self.dir.join("fw");
        let mut out = Vec::new();
        for c in self.desc()["mcus"].as_array().into_iter().flatten() {
            let name = c["name"].as_str().unwrap_or("mcu");
            let d = c["firmware"].as_str().and_then(|f| firmware::dictionary(&fw.join(f)));
            let config = d.as_ref().map(|d| d["config"].clone()).unwrap_or(Value::Null);
            let mut reserved = Vec::new();
            for (k, v) in config.as_object().into_iter().flatten() {
                if k.starts_with("RESERVE_PINS") || k == "INITIAL_PINS" {
                    reserved.extend(v.as_str().unwrap_or("").split(',').map(|p| p.trim().trim_start_matches('!').to_string()));
                }
            }
            let mut commands: Vec<String> = d.as_ref().and_then(|d| d["commands"].as_object()).map(|c| c.keys().cloned().collect()).unwrap_or_default();
            commands.sort();
            let cfg_name = c["cfg_name"].as_str().unwrap_or(match name {
                "nozzle" => "nozzle_mcu",
                "bed" => "leveling_mcu",
                n => n,
            });
            out.push(json!({"name": name, "cfg_name": cfg_name, "reserved": reserved,
                            "chip": config["MCU"].as_str().or(c["family"].as_str()).unwrap_or(""),
                            "clock": config["CLOCK_FREQ"], "commands": commands, "firmware": c["firmware"],
                            "serial": c["serial"]}));
        }
        out
    }

    /// The description's "box" - what the simulated machine shares with filament boxes, or with
    /// a feed unit that has a filament for each hot end ("paths": 4) - for a printer whose
    /// settings fit it with one; from the configuration `prepare` left in cfg-now.
    pub fn box_member(&self) -> Option<Value> {
        self.box_member_in(&self.desc())
    }

    /// As `box_member`, with the simulated machine's description `d` (the K1 CFS kit's coupling is
    /// to switches of the description, not of a [box] in printer.cfg: hardware_mods.rs).
    pub fn box_member_in(&self, d: &Value) -> Option<Value> {
        let cfg = self.dir.join("cfg-now").join("printer.cfg");
        if crate::runner::units_test(&self.dir).is_none() && crate::hardware_mods::cfs_kit(&self.model(), &self.meta["settings"]).is_some() {
            if cfs::count(&self.model(), &self.meta["settings"]) == 0 && crate::units::wanted(&self.model(), &self.meta["settings"]).is_empty() {
                return None;
            }
            return crate::hardware_mods::box_coupling(d, &self.model(), &self.meta["settings"]);
        }
        if let Some(text) = crate::runner::units_test(&self.dir) {
            // a development test (runner.rs, UNITS_TEST): coupled as the units in the file want it
            let mut b = cfg::box_coupling(&cfg);
            if text.lines().any(|l| l.starts_with("unit ")) && !text.lines().any(|l| l.trim() == "heads 1") {
                b["paths"] = json!(4);
            }
            return Some(b);
        }
        if cfs::count(&self.model(), &self.meta["settings"]) > 0 || !crate::units::wanted(&self.model(), &self.meta["settings"]).is_empty() {
            // (a CFS mini alone, running its own program, is coupled as a box: units.rs)
            Some(cfg::box_coupling(&cfg))
        } else if nano::fitted(&self.model(), &self.meta["settings"]) {
            let mut b = cfg::box_coupling(&cfg);
            if !nano::one_head(&self.model()) {
                b["paths"] = json!(4);
            }
            Some(b)
        } else {
            None
        }
    }

    /// The feed unit's own program for this board ("300", "200"), of the firmware package this
    /// printer was made from: in the printer's directory, taken there from the package's
    /// unpacked files when it is not (a printer made before the launcher kept them).
    pub fn unit_program(&self, hardware: &str) -> Result<PathBuf> {
        let dir = self.dir.join(nano::UNIT_PROGRAMS);
        if let Some(name) = nano::program_in(&dir, hardware) {
            return Ok(dir.join(name));
        }
        let package = self.meta["firmware"].as_str().unwrap_or("");
        // (the K3's package has them in fw/cfs_nano, the i7's and i8's in fw/cfsnano)
        let in_root = |root: &std::path::Path| nano::PACKAGE_DIRS.iter().map(|d| root.join("usr/share/klipper/fw").join(d))
            .find(|d| nano::program_in(d, hardware).is_some()).unwrap_or_else(|| root.join("usr/share/klipper/fw/cfs_nano"));
        let mut from = in_root(&paths::cache().join(package).join("root"));
        if nano::program_in(&from, hardware).is_none() {
            // the package itself, if it is still where firmware is kept
            if let Some(file) = paths::firmware_dirs().into_iter().map(|d| d.join(package)).find(|f| !package.is_empty() && f.is_file()) {
                from = in_root(&firmware::unpacked(&file, &|_| {})?);
            }
        }
        let Some(name) = nano::program_in(&from, hardware) else {
            bail!("the feed unit's own program (cfs4_{hardware}_...bin) was not found: this printer's firmware package \"{package}\" is no longer at hand. \
                   Put the files of its usr/share/klipper/fw/cfs_nano into {}", dir.display());
        };
        std::fs::create_dir_all(&dir)?;
        std::fs::copy(from.join(&name), dir.join(&name))?;
        Ok(dir.join(name))
    }

    /// The own program of a unit of `units` (the lite, the mini), of the firmware package this printer was made from.
    pub fn units_program(&self, u: &crate::units::Unit) -> Result<PathBuf> {
        let package = self.meta["firmware"].as_str().unwrap_or("");
        let mut root = paths::cache().join(package).join("root");
        if crate::units::program_in(&root.join("usr/share/klipper/fw").join(u.package_dir), u.hardware).is_none() {
            if let Some(file) = paths::firmware_dirs().into_iter().map(|d| d.join(package)).find(|f| !package.is_empty() && f.is_file()) {
                root = firmware::unpacked(&file, &|_| {})?;
            }
        }
        if crate::units::program_in(&root.join("usr/share/klipper/fw").join(u.package_dir), u.hardware).is_none()
            && crate::hardware_mods::cfs_kit(&self.model(), &self.meta["settings"]).is_some() {
            // the K1 CFS kit: the K1's package has no box program - one of a Hi's or a K2's package unpacked here
            if let Some(other) = crate::hardware_mods::program_root(u.package_dir, u.hardware) {
                root = other;
            }
        }
        crate::units::program(u, &self.dir, Some(&root))
    }

    /// Where the simulated machine is described from, with setting "hardware" = "stock": the
    /// stock configuration the printer was made with (cfg/) and the mods fitted to it, in
    /// HARDWARE_CFG - not the printer's own printer.cfg, which another firmware replaces with
    /// one of its own (SimpleAF: Kalico's [load_cell_probe] for Creality's [prtouch_v2], its
    /// own includes): the bed's gauges and everything else stay what was fitted. None: from
    /// the printer's own configuration (cfg-now), as before ("config", the default).
    fn hardware_config(&self, mods: &serde_json::Map<String, Value>) -> Result<Option<PathBuf>> {
        if self.meta["settings"]["hardware"].as_str() != Some("stock") {
            return Ok(None);
        }
        let stock = self.dir.join("cfg");
        let mut text = std::fs::read_to_string(stock.join("printer.cfg")).context("hardware=stock: the printer's stock configuration (cfg/printer.cfg) is missing")?;
        for (id, values) in mods {
            if let Some(m) = mods::by_id(id).filter(|m| m.available()) {
                text = m.apply(&text, values);
            }
        }
        let dir = self.dir.join(HARDWARE_CFG);
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir)?;
        for f in cfg::matching(&stock, "*.cfg") {
            std::fs::copy(&f, dir.join(f.file_name().unwrap()))?;
        }
        std::fs::write(dir.join("printer.cfg"), text)?;
        Ok(Some(dir.join("printer.cfg")))
    }

    /// Before a start: the configuration with its mods, into the printer if it changed; the
    /// description. Returns something the user should know, if anything.
    pub fn prepare(&self) -> Result<Option<String>> {
        if self.config_volume().is_none() && !self.running() {
            // printer.cfg as the printer left it: what it saved last may be only in the journal
            // of a file system it did not unmount (`disk::Fs::settle`; a failure there stops
            // the writing below, not the start)
            let image = self.data_image();
            if let Some(fs) = self.data_fs(&image) {
                let _ = fs.settle();
            }
        }
        let (mut files, own) = self.read_config();
        let text = files.get("printer.cfg").cloned().unwrap_or_default();
        if text.is_empty() {
            bail!("this printer has no printer.cfg");
        }
        let want = self.meta["mods"].as_object().cloned().unwrap_or_default();
        let mut new = text.clone();
        for id in mods::installed(&text) {
            if !want.contains_key(&id) {
                new = mods::strip(&new, &id);
            }
        }
        for (id, values) in &want {
            if let Some(m) = mods::by_id(id).filter(|m| m.available()) {
                new = m.apply(&new, values);
                if own {
                    self.add_klippy_files(m.klippy_files)?;
                }
            }
        }
        let mut note = None;
        if new != text {
            if own {
                self.write_config("printer.cfg", &new)?;
            } else {
                note = Some("This printer has not been started yet, so it has no configuration of its own to put the mods into: start it once, power it off, and start it again.".to_string());
                new = text;
            }
        }
        files.insert("printer.cfg".into(), new);
        let now = self.dir.join("cfg-now");
        let _ = std::fs::remove_dir_all(&now);
        std::fs::create_dir_all(&now)?;
        for (n, t) in &files {
            std::fs::write(now.join(n), t)?;
        }
        if self.model()["controllers"] == "absent" {
            // a printer whose controller chips are not emulated yet: its board runs alone, the
            // serial lines to the chips silent, and there is no simulated machine to describe
            std::fs::write(self.dir.join("printer.json"), serde_json::to_vec_pretty(&json!({"mcus": [], "controllers": "absent"}))?)?;
            return Ok(note);
        }
        // chips whose firmware is a file of the maker's beside the image (the SV08's): into the printer's directory
        crate::sovol::chip_firmware(&self.model(), &self.dir.join("fw"))?;
        let hardware = self.hardware_config(&want)?.unwrap_or_else(|| now.join("printer.cfg"));
        let (d, guesses) = cfg::describe_with(&hardware, Some(&self.dir.join("fw")), &cfg::Hints::of_model(&self.model()))?;
        let mut d = d;
        // boards that hang behind one of the chips (the board's "behind"): into that chip's entry
        for (chip, boards) in self.board().map(|b| b.behind()).unwrap_or_default() {
            for m in d["mcus"].as_array_mut().into_iter().flatten() {
                let name = m["name"].as_str().unwrap_or("");
                if name == chip || Some(name) == chip.strip_suffix("_mcu") {
                    m["behind"] = json!(boards);
                }
            }
        }
        // the printer's machine file (hw.rs, printers from parts): made for a new printer; with the switch
        // on (SCRIBBLER_MACHINE_FILE=1, or machine_file=on) the description is made from it instead
        let (mut d, guesses) = crate::hw::at_start(self, d, guesses)?;
        // fitted hardware the configuration does not know (the K1 CFS kit's head: hardware_mods.rs)
        let mut guesses = guesses;
        guesses.extend(crate::hardware_mods::describe(&mut d, &self.model(), &self.meta["settings"]));
        if let Some(b) = self.box_member_in(&d) {
            d["box"] = b;
        }
        d["guesses"] = json!(guesses);
        if let Some(h) = heat_description(&self.meta["settings"]) {
            d["heat"] = h;
        }
        std::fs::write(self.dir.join("printer.json"), serde_json::to_vec_pretty(&d)?)?;
        Ok(note)
    }

    // ---- running it

    /// Starts the printer (a `scribbler run` of its own that outlives this program) and waits
    /// until its board's emulator answers.
    pub fn start(&mut self) -> Result<Option<String>> {
        self.start_with(false).map(|(note, _)| note)
    }

    /// As `start`, but the printer is tied to this program: should this program go without
    /// having said `Tie::keep` - a crash, a kill - the printer is switched off. For a program
    /// that stays (the launcher). No tie comes back for a printer that was running already.
    pub fn start_tied(&mut self) -> Result<(Option<String>, Option<Tie>)> {
        self.start_with(true)
    }

    /// Gives the printer the ports of this computer it does not have yet and needs, none that
    /// another printer has: net_port (and the three after it: GUEST_PORTS) and net_more
    /// (MORE_GUEST_PORTS) with a network, adb_port with the adb daemon. Ports it has stay; a
    /// copy of another printer has that one's, which are removed from it first to give it its
    /// own. Saved with the machine by the caller (`start` does at each start).
    pub fn allocate_ports(&mut self) {
        let others: Vec<Machine> = list().into_iter().filter(|m| m.id != self.id).collect();
        let mut used: Vec<u64> = Vec::new();
        for m in others.iter().chain(std::iter::once(&*self)) {
            if let Some(p) = m.meta["net_port"].as_u64() {
                used.extend(p..p + GUEST_PORTS.len() as u64);
            }
            used.extend(m.meta["net_more"].as_object().into_iter().flat_map(|o| o.values().filter_map(Value::as_u64)));
            used.extend(m.meta["adb_port"].as_u64());
            used.extend(m.meta["adb_uart_port"].as_u64());
        }
        // (nor one something else of this computer listens on: a printer of another work directory)
        let taken = |used: &Vec<u64>, p: u64| used.contains(&p) || std::net::TcpListener::bind(("127.0.0.1", p as u16)).is_err();
        let network = self.meta["settings"]["network"].as_str().unwrap_or("none").to_string();
        if network != "none" && !self.meta["net_port"].is_u64() {
            let mut port = 8401;
            while (port..port + GUEST_PORTS.len() as u64).any(|p| taken(&used, p)) {
                port += GUEST_PORTS.len() as u64;
            }
            self.meta["net_port"] = json!(port);
            used.extend(port..port + GUEST_PORTS.len() as u64);
        }
        if network != "none" {
            if !self.meta["net_more"].is_object() {
                self.meta["net_more"] = json!({});
            }
            for g in MORE_GUEST_PORTS {
                if !self.meta["net_more"][g.to_string()].is_u64() {
                    let mut port = MORE_PORTS_FROM;
                    while taken(&used, port) {
                        port += 1;
                    }
                    self.meta["net_more"][g.to_string()] = json!(port);
                    used.push(port);
                }
            }
        }
        // development: the adb daemon put on the printer, on a port of this computer
        let adb = self.board().ok().and_then(|b| b.adb().map(|_| ())).is_some() && self.meta["settings"]["adb"] == true;
        if adb && !self.meta["adb_port"].is_u64() {
            let mut port = 5555;
            while taken(&used, port) {
                port += 1;
            }
            self.meta["adb_port"] = json!(port);
            used.push(port);
        }
        // ... and the port on which its run serves the adb line of its spare UART (`adblink`)
        if self.meta["settings"]["adb_uart"].is_u64() && !self.meta["adb_uart_port"].is_u64() {
            let mut port = 5655;
            while taken(&used, port) {
                port += 1;
            }
            self.meta["adb_uart_port"] = json!(port);
        }
    }

    /// The printer's ports added since GUEST_PORTS that it was given (`allocate_ports`): (its
    /// port on the printer, the port of this computer).
    pub fn net_more(&self) -> Vec<(u16, u64)> {
        MORE_GUEST_PORTS.iter().filter_map(|g| self.meta["net_more"][g.to_string()].as_u64().map(|p| (*g, p))).collect()
    }

    fn start_with(&mut self, tied: bool) -> Result<(Option<String>, Option<Tie>)> {
        if self.running() {
            return Ok((None, None));
        }
        self.quit_emulators();
        // (a run just stopped by other means than `stop` may still be removing its sockets)
        crate::runner::wait_gone(&self.dir, Duration::from_secs(10));
        let note = self.prepare()?;
        self.allocate_ports();
        self.meta["started"] = json!(now());
        self.save()?;
        let run = self.run_dir();
        let _ = std::fs::remove_dir_all(&run);
        std::fs::create_dir_all(&run)?;
        let log_path = self.dir.join("launch.log");
        let log = std::fs::File::create(&log_path)?;
        let mut cmd = Command::new(paths::cli());
        cmd.arg("run").arg(&self.id).stdin(Stdio::null()).stdout(log.try_clone()?).stderr(log).current_dir(&self.dir);
        if tied {
            // the tie: `scribbler run`'s standard input is a pipe whose other end this program holds (runner::tied)
            cmd.stdin(Stdio::piped()).env("SCRIBBLER_TIED", "1");
        } else {
            cmd.env_remove("SCRIBBLER_TIED");
        }
        #[cfg(unix)]
        {
            use std::os::unix::process::CommandExt;
            cmd.process_group(0);
        }
        #[cfg(windows)]
        {
            use std::os::windows::process::CommandExt;
            cmd.creation_flags(0x0800_0000 | 0x0000_0200); // no console window; a process group of its own
        }
        let mut child = cmd.spawn().with_context(|| format!("starting {}", paths::cli().display()))?;
        let tie = child.stdin.take().map(Tie);
        let until = Instant::now() + Duration::from_secs(60);
        while !self.running() {
            if child.try_wait()?.is_some() || Instant::now() > until {
                let _ = child.kill();
                let text = String::from_utf8_lossy(&tail(&log_path, 2000)).trim().to_string();
                bail!("the printer did not start: {}", text.lines().last().unwrap_or("no reason given"));
            }
            std::thread::sleep(Duration::from_millis(150));
        }
        Ok((note, tie))
    }

    fn quit_emulators(&self) {
        for e in self.endpoints().all_qmp() {
            let _ = ask(&e, "quit", Value::Null);
        }
    }

    /// Pulls the plug.
    pub fn stop(&self) -> Result<()> {
        // USB sticks the printer may have written to: its Linux is asked to let go of them first
        crate::usb::before_stop(self);
        self.quit_emulators();
        for _ in 0..50 {
            if !self.running() {
                break;
            }
            std::thread::sleep(Duration::from_millis(100));
        }
        // ... and its `scribbler run` has ended: it removes its sockets last, and a start right
        // after this must not lose its own to that
        crate::runner::wait_gone(&self.dir, Duration::from_secs(10));
        Ok(())
    }

    /// Holds every emulator of the printer still, or lets them go on.
    pub fn pause(&self, on: bool) -> Result<()> {
        for e in self.endpoints().all_qmp() {
            ask(&e, if on { "stop" } else { "cont" }, Value::Null)?;
        }
        Ok(())
    }

    pub fn paused(&self) -> bool {
        self.endpoints().find("pad-qmp").and_then(|e| ask(&e, "query-status", Value::Null).ok()).map(|v| v["status"] == "paused").unwrap_or(false)
    }

    pub fn summary(&self) -> Value {
        let model = self.model();
        json!({"id": self.id, "name": self.name(), "model": self.meta["model"], "model_name": model["name"],
               "running": self.running(), "mods": self.meta["mods"].as_object().map(|m| m.keys().cloned().collect::<Vec<_>>()).unwrap_or_default()})
    }

    /// What it is and, when it runs, what the simulated machine is doing.
    pub fn status(&self) -> Value {
        let model = self.model();
        let running = self.running();
        let mut s = json!({"id": self.id, "name": self.name(), "model": self.meta["model"], "model_name": model["name"],
                           "about": model["about"], "state": model["state"], "proven": model["proven"],
                           "running": running, "mods": self.meta["mods"], "settings": self.meta["settings"],
                           "created": self.meta["created"], "started": self.meta["started"], "firmware": self.meta["firmware"],
                           "boot_loader": self.meta["boot_loader"],
                           "screen": model["screen"], "kinematics": model["kinematics"], "bed": model["bed"],
                           "networks": model.get("networks").cloned().unwrap_or_else(|| json!(["none", "wifi"])),
                           "net_port": self.meta["net_port"], "adb_port": self.meta["adb_port"], "adb_uart_port": self.meta["adb_uart_port"],
                           "adb_paths": crate::adb::paths(self), "dir": self.dir.display().to_string(),
                           "board": self.board().map(|b| b.summary()).unwrap_or(Value::Null),
                           "disk_bytes": disk_usage(&self.image())});
        // the controller chips, each simulated or emulated (`simchips`)
        s["chips"] = crate::simchips::status(self);
        // USB sticks plugged in by the user (`usb`), and this computer's devices given to the printer (`usbhost`)
        if ["sticks", "pc"].iter().any(|k| self.meta["usb"][*k].as_array().is_some_and(|s| !s.is_empty())) {
            s["usb"] = crate::usb::list(self);
        }
        // adapters and units the user attached (`attach`)
        if self.meta["attachments"].is_object() {
            s["attachments"] = crate::attach::tree(self, false);
        }
        // firmware that was not built by the printer's maker: what it says it is
        if let Some(f) = self.meta["firmware_says"].as_str() {
            s["firmware_says"] = json!(f);
        }
        // a small screen of the printer's own with a knob to turn and press (the description has one: the SV08's LCD)
        let lcd = &self.desc()["lcd"];
        let sovol = self.board().map(|b| b.image_kind() == crate::sovol::KIND).unwrap_or(false);
        if (lcd["encoder_a"].is_string() || lcd["click"].is_string()) && (!sovol || crate::sovol::knob_screen(&self.meta["settings"])) {
            s["knob"] = json!(true);
        }
        // the SV08's HDMI touch screen beside the knob LCD (screen=both): the endpoint it is shown at
        if let Some(b) = self.board().ok().filter(|_| sovol) {
            if let (Some(_), touch) = crate::runner::screen_ends(&b, &self.meta["settings"]) {
                if touch == crate::runner::TOUCH_VNC {
                    s["touch_screen"] = json!(touch);
                }
            }
        }
        // the description's strips of lights (names, colour order), in the order of the simulator's "leds"
        if let Some(l) = self.desc()["leds"].as_array().filter(|l| !l.is_empty()) {
            s["led_strips"] = json!(l.iter().map(|x| json!({"name": x["name"], "order": x["order"]})).collect::<Vec<_>>());
        }
        // the printer's own web page, by name, where it is a Klipper one (Mainsail on the SV08): at net_port
        if let Some(w) = model["web_ui"].as_str() {
            s["web_ui"] = json!(w);
        }
        // a screen that is not emulated yet (the U1's): what the window says in the picture's place
        if let Some(n) = model["screen_note"].as_str() {
            s["screen_note"] = json!(n);
        }
        // what really answers on its network while it runs (`services`), and its ports added since GUEST_PORTS
        s["net_more"] = self.meta["net_more"].clone();
        if running {
            if let Some(v) = self.services(false) {
                s["services"] = v;
            }
        }
        // with two networks at once (network=both): the one the printer's ports are forwarded to now
        if running && self.board().is_ok_and(|b| b.network_pair(self.meta["settings"]["network"].as_str().unwrap_or("none")).is_some()) {
            if let Ok(via) = std::fs::read_to_string(self.run_dir().join("net-via")) {
                s["net_via"] = json!(via.trim());
            }
        }
        // a board that was given a Wi-Fi chip by the printer's settings has that network too
        if let (Ok(b), Some(kinds)) = (self.board(), s["networks"].as_array_mut()) {
            if !kinds.iter().any(|k| k == "wifi") && b.network_with("wifi", &self.meta["settings"]).is_some() {
                kinds.push(json!("wifi"));
            }
        }
        if running {
            // what its buzzers have played since the start (`sound`)
            if let Some(v) = crate::sound::summary(&self.run_dir()) {
                s["sound"] = v;
            }
            s["paused"] = json!(self.paused());
            s["printer"] = self
                .first_chip_qmp()
                .and_then(|e| ask(&e, "qom-get", json!({"path": "/machine", "property": "status"})))
                .ok()
                .and_then(|v| serde_json::from_str::<Value>(v.as_str()?).ok())
                .unwrap_or(Value::Null);
            // the board's LED strip and its CAN bus, on a board that has them (the SPARKX i7):
            // the strip's colours as they were last sent, and what passed on the bus
            if let (Ok(b), Some(pad)) = (self.board(), self.endpoints().find("pad-qmp")) {
                let options: Vec<&str> = b.machine_options().split(',').collect();
                for (key, option, property) in [("leds", "ledc=on", "leds"), ("can", "can=", "can-status")] {
                    if options.iter().any(|o| if option.ends_with('=') { o.starts_with(option) } else { *o == option }) {
                        s[key] = ask(&pad, "qom-get", json!({"path": "/machine", "property": property})).ok()
                            .and_then(|v| serde_json::from_str::<Value>(v.as_str()?).ok())
                            .unwrap_or(Value::Null);
                    }
                }
            }
            // its filament boxes, which are on the board's RS-485 line (or the CFS-C kit's CAN bus)
            if cfs::count(&model, &self.meta["settings"]) > 0 {
                s["cfs"] = self.endpoints().find("pad-qmp")
                    .and_then(|e| ask(&e, "qom-get", json!({"path": cfs::qom_path(&model), "property": "cfs-status"})).ok())
                    .and_then(|v| serde_json::from_str::<Value>(v.as_str()?).ok())
                    .unwrap_or(Value::Null);
            }
            // boxes that run their own program (`units`): each in its box's place (the CFS boxes, the lite as box 1),
            // the mini after the boxes
            for u in crate::units::wanted(&model, &self.meta["settings"]) {
                let st = self.endpoints().find(&format!("{}-qmp", u.id))
                    .and_then(|e| ask(&e, "qom-get", json!({"path": "/machine", "property": "status"})).ok())
                    .and_then(|v| serde_json::from_str::<Value>(v.as_str()?).ok())
                    .unwrap_or(Value::Null);
                if !s["cfs"].is_object() {
                    s["cfs"] = json!({"at_toolhead": 0, "boxes": []});
                }
                let at = crate::units::box_at(&u);
                if let Some(list) = s["cfs"]["boxes"].as_array_mut() {
                    while list.len() < at {
                        list.push(Value::Null);
                    }
                    if list.len() == at {
                        list.push(Value::Null);
                    }
                    list[at] = crate::units::as_box(&st, u.board);
                }
                if st["at_toolhead"].as_i64().unwrap_or(0) > 0 {
                    s["cfs"]["at_toolhead"] = json!(st["at_toolhead"].as_i64().unwrap_or(0) + 4 * at as i64);
                }
            }
            // boxes the user attached (`attach`): after the printer's own
            crate::attach::status(self, &mut s);
            if nano::firmware(&model, &self.meta["settings"]) {
                // the unit runs its own program in an emulator of its own: the same words from there
                s["feed_unit"] = self.endpoints().find("unit-qmp")
                    .and_then(|e| ask(&e, "qom-get", json!({"path": "/machine", "property": "status"})).ok())
                    .and_then(|v| serde_json::from_str::<Value>(v.as_str()?).ok())
                    .unwrap_or(Value::Null);
            } else if nano::fitted(&model, &self.meta["settings"]) {
                s["feed_unit"] = self.endpoints().find("pad-qmp")
                    .and_then(|e| ask(&e, "qom-get", json!({"path": "/chardevs/rs485", "property": "nano-status"})).ok())
                    .and_then(|v| serde_json::from_str::<Value>(v.as_str()?).ok())
                    .unwrap_or(Value::Null);
            }
            // ... and the board that reads its spools' tags
            if nano::tag_board(&model, &self.meta["settings"]) {
                s["tags"] = self.endpoints().find("pad-qmp")
                    .and_then(|e| ask(&e, "qom-get", json!({"path": "/chardevs/rs485", "property": "tags-status"})).ok())
                    .and_then(|v| serde_json::from_str::<Value>(v.as_str()?).ok())
                    .unwrap_or(Value::Null);
            }
        }
        s
    }

    /// Something done to the simulated machine by hand: "filament0=out", "fan0=blocked", "bed_tilt_x=0.3" ...
    /// ... and to its filament boxes: "cfs1a=out" (a spool taken out), "=in", "=empty", "=jam", "=ok", "cfs1=off" (`cfs`).
    pub fn control(&self, words: &str) -> Result<()> {
        // words for the boxes that run their own program (`units`): to their emulators
        let mut words = words.to_string();
        for u in crate::units::wanted(&self.model(), &self.meta["settings"]) {
            let (mine, rest) = crate::units::control_words(&u, &words);
            if !mine.is_empty() {
                let own = self.endpoints().find(&format!("{}-qmp", u.id)).ok_or_else(|| anyhow!("the printer is not running"))?;
                ask(&own, "qom-set", json!({"path": "/machine", "property": "control", "value": mine}))?;
            }
            words = rest;
        }
        // ... and for the boxes the user attached (`attach`): to their bus or their emulator
        let words = crate::attach::control(self, &words)?;
        if words.trim().is_empty() {
            return Ok(());
        }
        let words = words.as_str();
        let (boxes, words) = cfs::control_words(words);
        let (unit, words) = nano::control_words(&words);
        let (tags, words) = nano::tag_control_words(&words).map_err(|e| anyhow!(e))?;
        if !tags.is_empty() {
            // the spools' tags: "tag_a=off", "=on", "tag_a=pla/FF0000/80", "tags=off"
            let pad = self.endpoints().find("pad-qmp").ok_or_else(|| anyhow!("the printer is not running"))?;
            ask(&pad, "qom-set", json!({"path": "/chardevs/rs485", "property": "tags-control", "value": tags}))?;
            if words.is_empty() && boxes.is_empty() && unit.is_empty() {
                return Ok(());
            }
        }
        if !unit.is_empty() {
            // the feed unit (CFS nano): "nano_a=out", "=in", "=empty", "=jam", "=ok", "nano=off"
            if nano::firmware(&self.model(), &self.meta["settings"]) {
                let own = self.endpoints().find("unit-qmp").ok_or_else(|| anyhow!("the printer is not running"))?;
                ask(&own, "qom-set", json!({"path": "/machine", "property": "control", "value": unit}))?;
            } else {
                let pad = self.endpoints().find("pad-qmp").ok_or_else(|| anyhow!("the printer is not running"))?;
                ask(&pad, "qom-set", json!({"path": "/chardevs/rs485", "property": "nano-control", "value": unit}))?;
            }
            if words.is_empty() && boxes.is_empty() {
                return Ok(());
            }
        }
        if !boxes.is_empty() {
            let pad = self.endpoints().find("pad-qmp").ok_or_else(|| anyhow!("the printer is not running"))?;
            ask(&pad, "qom-set", json!({"path": cfs::qom_path(&self.model()), "property": "cfs-control", "value": boxes}))?;
            if words.is_empty() {
                return Ok(());
            }
        }
        ask(&self.first_chip_qmp()?, "qom-set", json!({"path": "/machine", "property": "control", "value": words})).map(|_| ())
    }

    pub fn hardware(&self) -> Value {
        json!({"description": self.desc(), "chips": self.chip_table()})
    }

    // ---- mods

    pub fn mods(&self) -> Value {
        let (files, own) = self.read_config();
        let text = files.get("printer.cfg").cloned().unwrap_or_default();
        let chips = self.chip_table();
        let free = mods::free_pins(&text, &chips);
        let has = |need: &str| chips.iter().any(|c| c["commands"].as_array().into_iter().flatten().any(|k| k.as_str().unwrap_or("").starts_with(need)));
        let list: Vec<Value> = mods::MODS
            .iter()
            .map(|m| {
                let missing: Vec<&str> = m.needs.iter().copied().filter(|n| !has(n)).collect();
                let why = if !m.why_not.is_empty() {
                    m.why_not.to_string()
                } else if !missing.is_empty() {
                    format!("The chips' firmware lacks: {}", missing.join(", "))
                } else {
                    String::new()
                };
                json!({"id": m.id, "name": m.name, "group": m.group, "summary": m.summary, "simulated": m.simulated,
                       "available": m.available() && missing.is_empty(), "why_not": why, "params": (m.params)(),
                       "installed": self.meta["mods"].get(m.id).is_some(), "values": self.meta["mods"].get(m.id).cloned().unwrap_or(json!({}))})
            })
            .collect();
        let analogue: Vec<&String> = free.iter().filter(|p| mods::analogue(p)).collect();
        json!({"mods": list, "free_pins": free, "free_analogue_pins": analogue, "config_own": own, "in_config": mods::installed(&text)})
    }

    /// Fits a part (`values`: its parameters) or takes it off. It is in the configuration from the next start.
    pub fn set_mod(&mut self, id: &str, install: bool, values: Value) -> Result<()> {
        let m = mods::by_id(id).filter(|m| m.available()).ok_or_else(|| anyhow!("no such mod"))?;
        if !self.meta["mods"].is_object() {
            self.meta["mods"] = json!({});
        }
        if install {
            for p in (m.params)().as_array().into_iter().flatten() {
                if p["kind"] == "pin" && values[p["key"].as_str().unwrap_or("")].as_str().unwrap_or("").is_empty() {
                    bail!("{}: choose a pin", p["label"].as_str().unwrap_or("pin"));
                }
            }
            self.meta["mods"][id] = values;
        } else {
            self.meta["mods"].as_object_mut().unwrap().remove(id);
        }
        self.save()
    }

    /// Changes settings ("name", "network", "slow", "busy_slow", "probe_slow", "lag_slow", "rotate",
    /// "fast_heat", "heat_scale",
    /// "wifi": the Wi-Fi chip, one of the board's `wifi_chips`); null removes one.
    pub fn set_settings(&mut self, update: &Value) -> Result<()> {
        if !self.meta["settings"].is_object() {
            self.meta["settings"] = json!({});
        }
        for (k, v) in update.as_object().into_iter().flatten() {
            if k == "name" {
                if let Some(n) = v.as_str().map(str::trim).filter(|n| !n.is_empty()) {
                    self.meta["name"] = json!(n.chars().take(60).collect::<String>());
                }
            } else if k == "adb_path" && !v.is_null() {
                // which way adb takes to a printer that has two (`adb::Connection::to`)
                if !matches!(v.as_str(), Some("auto" | "serial" | "network")) {
                    bail!("adb_path: auto (the serial line, the network for large transfers when it is there), serial or network");
                }
                self.meta["settings"]["adb_path"] = v.clone();
            } else if matches!(k.as_str(), "shell" | "adb" | "without" | "adb_via" | "adb_uart") {
                // they are services in the printer's storage, not switches of the emulator
                bail!("\"{k}\" is chosen when a printer is made (create NAME MODEL {k}=...): its storage is not changed afterwards");
            } else if let Some((dial, preset)) = crate::tweaks::dial_of(k, v) {
                // a dial of the create dialog (print=accurate|balanced|fast, hardware=emulated|mixed|simulated): its settings
                for note in crate::tweaks::set_dial(self, dial, &preset)? {
                    eprintln!("{note}");
                }
            } else if v.is_null() {
                self.meta["settings"].as_object_mut().unwrap().remove(k);
            } else if crate::simchips::is_setting(k) {
                // a controller chip as our model of it, or as its firmware in emulation; from the next start
                // (a printer just made has no description yet: it is made now, as a start would)
                if !self.desc()["mcus"].is_array() {
                    let _ = self.prepare();
                }
                let set = crate::simchips::check_setting(&self.desc(), &self.meta["settings"], k, v).map_err(|e| anyhow!(e))?;
                for (key, value) in set.as_object().into_iter().flatten() {
                    if value.is_null() {
                        self.meta["settings"].as_object_mut().unwrap().remove(key);
                    } else {
                        self.meta["settings"][key] = value.clone();
                    }
                }
            } else if crate::hardware_mods::is_setting(k) {
                // a part fitted to the printer that its firmware does not know (the K1 CFS kit)
                crate::hardware_mods::check_setting(&self.base_model(), k, v).map_err(|e| anyhow!(e))?;
                self.meta["settings"][k] = v.clone();
                let _ = std::fs::remove_file(self.dir.join(cfs::STORE));
            } else if k == "cfs" || k == "cfs_slots" {
                // filament boxes: only on a printer whose firmware knows them
                cfs::check_setting(&self.model(), k, v).map_err(|e| anyhow!(e))?;
                self.meta["settings"][k] = v.clone();
                let _ = std::fs::remove_file(self.dir.join(cfs::STORE)); // other boxes, other spools: not as they were left
            } else if k == "feed_unit_tags" {
                // the tags of the feed unit's spools
                nano::check_setting(&self.model(), k, v).map_err(|e| anyhow!(e))?;
                self.meta["settings"][k] = v.clone();
                // other spools: not what the old ones' tags said was used (where the filaments are stays)
                let store = self.dir.join(cfs::STORE);
                if let Ok(text) = std::fs::read_to_string(&store) {
                    let kept: String = text.lines().filter(|l| !l.starts_with("tagused ")).map(|l| format!("{l}\n")).collect();
                    let _ = std::fs::write(&store, kept);
                }
            } else if matches!(k.as_str(), "feed_unit_emulation" | "feed_unit_hardware" | "feed_unit_program") {
                // the feed unit as its own program in an emulated chip (`nano`)
                nano::check_setting(&self.model(), k, v).map_err(|e| anyhow!(e))?;
                let was = nano::firmware(&self.model(), &self.meta["settings"]);
                self.meta["settings"][k] = v.clone();
                let now = nano::firmware(&self.model(), &self.meta["settings"]);
                if now {
                    self.unit_program(nano::hardware_of(&self.model(), &self.meta["settings"]))?;     // it must be there: said now, not at the start
                }
                if k != "feed_unit_emulation" {
                    let _ = std::fs::remove_file(self.dir.join(nano::UNIT_FLASH));  // another board, another program: the chip anew
                } else if was != now {
                    // the filaments stay where they were left: their "at" lines go over to the other kind's file
                    let (from, to) = if now { (cfs::STORE, nano::UNIT_STORE) } else { (nano::UNIT_STORE, cfs::STORE) };
                    let at: String = std::fs::read_to_string(self.dir.join(from)).unwrap_or_default().lines().filter(|l| l.starts_with("at ")).map(|l| format!("{l}\n")).collect();
                    let rest: String = std::fs::read_to_string(self.dir.join(to)).unwrap_or_default().lines().filter(|l| !l.starts_with("at ")).map(|l| format!("{l}\n")).collect();
                    if !at.is_empty() {
                        let _ = std::fs::write(self.dir.join(to), rest + &at);
                    }
                }
            } else if crate::units::is_setting(k) {
                // the filament units with their own program, besides the nano (`units`): the program must be there
                crate::units::check_setting(&self.model(), k, v).map_err(|e| anyhow!(e))?;
                self.meta["settings"][k] = v.clone();
                for u in crate::units::wanted(&self.model(), &self.meta["settings"]) {
                    self.units_program(&u)?;
                }
            } else if k == "feed_unit" || k == "feed_unit_spools" {
                // the filament feed unit (CFS nano): only on a printer that has one
                nano::check_setting(&self.model(), k, v).map_err(|e| anyhow!(e))?;
                self.meta["settings"][k] = v.clone();
                if k == "feed_unit_spools" {
                    // other filaments: not where the old ones were left (taking the unit off and
                    // putting it back leaves them where they are, as the printer remembers them)
                    let _ = std::fs::remove_file(self.dir.join(cfs::STORE));
                    let _ = std::fs::remove_file(self.dir.join(nano::UNIT_STORE));
                }
            } else if k == "screen" && self.board().map(|b| b.image_kind() == crate::sovol::KIND).unwrap_or(false) {
                // what is connected to an SV08: a change to this printer's copy of the image
                crate::sovol::check_screen(v.as_str().unwrap_or(""))?;
                if self.running() {
                    bail!("screen: the printer's storage is changed for it, so only while it is off");
                }
                let image = self.image();
                self.may_write(&crate::sovol::root(&image)?).map_err(|e| {
                    anyhow!("{e} For the screen: start the printer, shut its system down (Mainsail's power menu: Shutdown; \
                             or Moonraker's POST /machine/shutdown), wait until the console says \"reboot: Power down\", \
                             switch it off, then change the setting.")
                })?;
                crate::sovol::set_screen(&image, v.as_str().unwrap_or(""))?;
                self.meta["settings"][k] = v.clone();
            } else if k == "hardware" {
                // what the simulated machine is described from (`hardware_config`)
                if !matches!(v.as_str(), Some("stock" | "config")) {
                    bail!("hardware: stock (the stock configuration the printer was made with, and its mods: for another firmware that writes its own printer.cfg, such as SimpleAF) or config (the printer's own printer.cfg at each start, the default)");
                }
                self.meta["settings"][k] = v.clone();
            } else if k == "eth_fault" || k == "eth_trace" {
                // the Ethernet PHY of the X2000E boards (x2000_eth.c): a fault to reproduce, a trace; from the next start
                let ok = match k.as_str() {
                    "eth_fault" => matches!(v.as_str(), Some("off" | "pb28_phy_wedge")),
                    _ => matches!(v.as_str(), Some("on" | "off")),
                };
                if self.board().map(|b| b.machine() != "k1").unwrap_or(true) {
                    bail!("{k}: only on the K1 family's boards (their Ethernet PHY is modelled)");
                }
                if !ok {
                    bail!("{k}: {}", if k == "eth_fault" { "off or pb28_phy_wedge" } else { "on or off" });
                }
                self.meta["settings"][k] = v.clone();
            } else if k == "usb_hub" {
                // the hub on the board in front of its USB port (boards.json "usb": {"hub"}); from the next start
                if self.board().map(|b| b.usb_hub().is_none()).unwrap_or(true) {
                    bail!("usb_hub: only on the boards whose one USB port has a hub on the board (the K1 family, the Nebula Pad)");
                }
                if !matches!(v.as_str(), Some("usb2" | "usb1")) {
                    bail!("usb_hub: usb2 (a USB 2.0 hub: high speed, as on the board; the default) or usb1 (a USB 1.1 hub: everything on the socket at full speed, 12 Mb/s, as with a slow hub in between)");
                }
                self.meta["settings"][k] = v.clone();
            } else if k == "sound" {
                // the printer's buzzer on this computer's sound card (`sound`): the launcher's window plays it, at once
                if !matches!(v.as_str(), Some("on" | "off")) {
                    bail!("sound: on or off (not set: as the launcher's Preferences say)");
                }
                self.meta["settings"][k] = v.clone();
            } else if k == "sound_volume" {
                let n = v.as_u64().or_else(|| v.as_str().and_then(|s| s.parse().ok())).filter(|n| *n <= 100);
                let Some(n) = n else { bail!("sound_volume: 0..100 (not set: as the launcher's Preferences say)") };
                self.meta["settings"][k] = json!(n);
            } else if k == "fast_heat" || k == "heat_scale" {
                // the simulated heaters (heat_description): from the next start
                self.meta["settings"][k] = check_heat_setting(k, v)?;
            } else if crate::tweaks::is_setting(k) {
                // a live tweak (heat_soak, skip_bed_mesh): saved here, applied by `tweaks`
                self.meta["settings"][k] = crate::tweaks::check_setting(k, v).map_err(|e| anyhow!(e))?;
            } else if k == "network" && v.as_str() == Some("both") {
                // Ethernet and Wi-Fi at once: only where the model has both (the K1 Max)
                let model = self.model();
                let offered = model["networks"].as_array().is_some_and(|n| n.iter().any(|k| k == "both"));
                if !offered || self.board().map(|b| b.network_pair("both").is_none()).unwrap_or(true) {
                    bail!("network: \"both\" (Ethernet and Wi-Fi at once) only on a printer that has both (the K1 Max)");
                }
                self.meta["settings"][k] = v.clone();
            } else if k == "wifi" {
                let chips = self.board().map(|b| b.wifi_chips()).unwrap_or_default();
                if !chips.iter().any(|c| Some(c.as_str()) == v.as_str()) {
                    bail!("wifi: this printer's board can have {}", if chips.is_empty() { "no other Wi-Fi chip than its own".to_string() } else { chips.join(", ") });
                }
                self.meta["settings"][k] = v.clone();
            } else {
                self.meta["settings"][k] = v.clone();
            }
        }
        // (the machine file says how each chip runs: in step with the settings at once)
        if update.as_object().into_iter().flatten().any(|(k, _)| crate::simchips::is_setting(k) || k == "hardware") {
            crate::simchips::keep_machine_file(self);
        }
        self.save()
    }

    pub fn delete(self) -> Result<()> {
        if self.running() {
            bail!("power it off first");
        }
        let run = self.run_dir();
        if !run.starts_with(&self.dir) {
            let _ = std::fs::remove_dir_all(run);
        }
        std::fs::remove_dir_all(&self.dir)?;
        Ok(())
    }

    // ---- looking in

    /// The logs there are: [{"id", "name"}].
    pub fn logs(&self) -> Value {
        let mut out = vec![json!({"id": "klippy", "name": "Klipper (klippy.log)"}), json!({"id": "console", "name": "Board's serial console"})];
        for c in self.chip_names() {
            out.push(json!({"id": format!("wire-{c}"), "name": format!("Klipper and the chip \"{c}\", decoded")}));
        }
        for c in self.chip_names() {
            out.push(json!({"id": c, "name": format!("Emulator of the chip \"{c}\"")}));
        }
        if nano::firmware(&self.model(), &self.meta["settings"]) {
            out.push(json!({"id": "unit-console", "name": "Feed unit's own program: its log"}));
            out.push(json!({"id": "unit", "name": "Emulator of the feed unit"}));
        }
        out.push(json!({"id": "pad", "name": "Emulator of the board"}));
        out.push(json!({"id": "launch", "name": "Start"}));
        Value::Array(out)
    }

    pub fn log(&self, which: &str, lines: usize) -> String {
        let run = self.run_dir();
        let chips = self.chip_names();
        let path = match which {
            "console" => run.join("console.log"),
            "launch" => self.dir.join("launch.log"),
            "pad" => run.join("pad.err"),
            "unit" => run.join("unit.err"),
            "unit-console" => {
                // as the program writes it for a terminal: without the colours
                let text = String::from_utf8_lossy(&tail(&run.join(nano::UNIT_CONSOLE), 400_000)).replace('\r', "");
                let mut plain = String::new();
                let mut chars = text.chars();
                while let Some(c) = chars.next() {
                    if c == '\u{1b}' {
                        for d in chars.by_ref() {
                            if d.is_ascii_alphabetic() {
                                break;
                            }
                        }
                    } else {
                        plain.push(c);
                    }
                }
                return last_lines(&plain, lines);
            }
            "klippy" => {
                // read from the image: while the printer runs, what it has not yet written out is missing
                let image = self.data_image();
                let Some(fs) = self.data_fs(&image) else { return String::new() };
                let mut data = fs.read(&format!("{}/printer_data/logs/klippy.log", self.data_dir()));
                if data.is_empty() {
                    // (the Snapmaker U1: printer_data/logs is a link into another partition, and
                    // klippy.log there one back to this place)
                    data = fs.read(&format!("{}/klippylogs/klippy.log", self.data_dir()));
                }
                let text = String::from_utf8_lossy(&data[data.len().saturating_sub(400_000)..]).to_string();
                let keep: Vec<&str> = text.lines().filter(|l| !l.starts_with("Stats ") && !l.starts_with("Receive: ") && !l.starts_with("Sent ") && !l.get(..90).unwrap_or(l).contains("Stats ") && !l.contains("Resetting prediction variance")).collect();
                return keep[keep.len().saturating_sub(lines)..].join("\n");
            }
            w if w.starts_with("wire-") && chips.iter().any(|c| c == &w[5..]) => return self.wire(&w[5..], lines),
            w if chips.iter().any(|c| c == w) => run.join(format!("{w}.err")),
            _ => return String::new(),
        };
        last_lines(&String::from_utf8_lossy(&tail(&path, 200_000)).replace('\r', ""), lines)
    }

    /// The last messages between Klipper and a chip, decoded.
    fn wire(&self, chip: &str, lines: usize) -> String {
        let desc = self.desc();
        let fw = desc["mcus"].as_array().into_iter().flatten().find(|c| c["name"] == chip).and_then(|c| c["firmware"].as_str().map(str::to_string));
        let Some(d) = fw.and_then(|f| firmware::dictionary(&self.dir.join("fw").join(f))) else {
            return "no dictionary for this chip's firmware".into();
        };
        let dic = proto::Dictionary::new(&d);
        let raw = String::from_utf8_lossy(&tail(&self.run_dir().join(format!("tap-{chip}.log")), 60_000)).to_string();
        let (mut to, mut from) = (Vec::new(), Vec::new());
        let mut out = Vec::new();
        for line in raw.lines().skip(1) {
            let p: Vec<&str> = line.split_whitespace().collect();
            if p.len() != 3 {
                continue;
            }
            let Some(bytes) = proto::unhex(p[2]) else { continue };
            let buf = if p[1] == ">" { &mut to } else { &mut from };
            buf.extend(bytes);
            for payload in proto::split_blocks(buf) {
                for m in dic.decode(&payload) {
                    out.push(format!("{:>10.3}  {}  {m}", p[0].parse::<f64>().unwrap_or(0.0), if p[1] == ">" { "Klipper ->" } else { "<- chip   " }));
                }
            }
        }
        out[out.len().saturating_sub(lines)..].join("\n")
    }

    /// The ports of this computer that lead to the running printer's servers (`services::Ports`),
    /// when it has a network.
    fn service_ports(&self) -> Option<crate::services::Ports> {
        let network = self.meta["settings"]["network"].as_str().unwrap_or("none");
        let p = self.meta["net_port"].as_u64().filter(|_| network != "none")? as u16;
        let mut web = vec![(p, 80)];
        web.extend(self.net_more().into_iter().filter(|(g, _)| *g != SSH_GUEST_PORT).map(|(g, h)| (h as u16, g)));
        web.push((p + 2, 4408));
        Some(crate::services::Ports { web, moonraker: p + 3, creality: p + 1 })
    }

    /// Which services the running printer has (`services::detect`: "job", "web", "web_port",
    /// "pages", ...), with "at" (when asked). None without a network. Asked again when `fresh`,
    /// after a start (the run directory is new), and every so often: every 15 s while all
    /// answer, every 4 s while something does not (a printer coming up; SimpleAF installed
    /// over Creality's services restarts them).
    pub fn services(&self, fresh: bool) -> Option<Value> {
        let ports = self.service_ports()?;
        let file = self.run_dir().join("services.json");
        if !fresh {
            if let Some(v) = std::fs::read(&file).ok().and_then(|b| serde_json::from_slice::<Value>(&b).ok()) {
                let age = now() - v["at"].as_f64().unwrap_or(0.0);
                let whole = !v["job"].is_null() && !v["web"].is_null() && v["klippy"] != "startup";
                if (0.0..if whole { 15.0 } else { 4.0 }).contains(&age) {
                    let mut v = v;
                    crate::services::choose(&mut v);      // by the preference now (Mainsail or Fluidd first)
                    return Some(v);
                }
            }
        }
        let mut v = crate::services::detect(&ports);
        v["at"] = json!(now());
        if file.parent().is_some_and(Path::is_dir) {
            let tmp = file.with_extension(format!("tmp{}", std::process::id()));
            if std::fs::write(&tmp, v.to_string()).is_ok() {
                let _ = std::fs::rename(&tmp, &file);
            }
        }
        Some(v)
    }

    /// Something asked of the running printer over its network, as Mainsail or Creality Print
    /// would: through Moonraker where it has it, else through Creality's LAN service
    /// (`services`). "status"; "files" (the G-code files on it: "files"); "send" (arg: a G-code
    /// file of this computer; it is put on the printer and printed); "upload" (the same without
    /// printing); "print" (arg: a file on the printer); "pause", "resume", "stop"; "gcode" (arg:
    /// a command); "nozzle", "bed" (arg: degrees, 0: off). Always answers with the job's state
    /// after it ("job") and which service it went through ("via": "moonraker" | "creality");
    /// through Creality's, what was changed has "ack": whether the printer reported it done
    /// (`lan::Printer::set_within`). $SCRIBBLER_LAN_VIA (creality | moonraker) asks that service
    /// whatever else the printer has: the Hi, the K2 family and the K3 have both.
    pub fn lan(&self, action: &str, arg: &str) -> Result<Value> {
        self.lan_via(action, arg, &std::env::var("SCRIBBLER_LAN_VIA").unwrap_or_default())
    }

    /// `lan` through the service `via` ("creality" | "moonraker"), or the one chosen as ever ("").
    pub fn lan_via(&self, action: &str, arg: &str, via: &str) -> Result<Value> {
        let network = self.meta["settings"]["network"].as_str().unwrap_or("none");
        let Some(port) = self.meta["net_port"].as_u64().filter(|_| network != "none") else {
            bail!("This printer has no network (Settings), so nothing can be sent to it while it runs.");
        };
        let via = via.trim().to_lowercase();
        if !["", "creality", "moonraker"].contains(&via.as_str()) {
            bail!("no service \"{via}\" to ask (creality, moonraker)");
        }
        let mut found = self.services(false).unwrap_or(Value::Null);
        if found["job"].is_null() && action != "status" {
            found = self.services(true).unwrap_or(Value::Null);
        }
        if via == "moonraker" || (via.is_empty() && found["job"] == "moonraker") {
            let r = self.moonraker_lan(port as u16 + 3, action, arg);
            if r.is_err() && action == "status" {
                // gone since it was found (a restart, SimpleAF taken off): asked again next time
                let _ = std::fs::remove_file(self.run_dir().join("services.json"));
            }
            return r;
        }
        if via.is_empty() && found["job"].is_null() {
            bail!("Neither Moonraker (the printer's port 7125, here {}) nor Creality's service (its 9999, here {}) answers on the printer's network yet.", port + 3, port + 1);
        }
        let mut p = crate::lan::Printer::connect(port as u16 + 1, port as u16)?;
        let mut out = json!({"via": "creality"});
        let degrees = || arg.trim().parse::<f64>().map(|v| v.max(0.0).round() as i64).unwrap_or(0);
        match action {
            "status" => {}
            "files" => out["files"] = json!(p.files()?),
            "send" | "upload" => {
                let name = p.upload(Path::new(arg))?;
                if action == "send" {
                    out["ack"] = p.print(&name)?;
                }
                out["name"] = json!(name);
            }
            "print" => out["ack"] = p.print(arg)?,
            // as through Moonraker: until the printer says it has (it parks the head, heats again;
            // 44 s for a pause while a K1C was heating), 2 minutes at most
            "pause" => out["ack"] = p.set_within(json!({"pause": 1}), Duration::from_secs(120))?,
            "resume" => out["ack"] = p.set_within(json!({"pause": 0}), Duration::from_secs(120))?,
            "stop" => out["ack"] = p.set_within(json!({"stop": 1}), Duration::from_secs(120))?,
            "gcode" => {
                out["ack"] = p.set(json!({"gcodeCmd": arg}))?;
                out["answers"] = out["ack"]["answers"].clone();
            }
            "nozzle" => out["ack"] = p.set(json!({"nozzleTempControl": degrees()}))?,
            "bed" => out["ack"] = p.set(json!({"bedTempControl": {"num": 0, "val": degrees()}}))?,
            _ => bail!("unknown request: {action}"),
        }
        out["job"] = p.summary();
        Ok(out)
    }

    /// `lan` through Moonraker, at `port` of this computer.
    fn moonraker_lan(&self, port: u16, action: &str, arg: &str) -> Result<Value> {
        let m = crate::moonraker::Moonraker::at(port);
        let mut out = json!({"via": "moonraker"});
        let degrees = || arg.trim().parse::<f64>().map(|v| v.max(0.0)).unwrap_or(0.0);
        match action {
            "status" => {}
            "files" => out["files"] = m.files()?,
            "send" | "upload" => out["name"] = json!(m.upload(Path::new(arg), action == "send")?),
            "print" => m.start(arg)?,
            "pause" => m.pause()?,
            "resume" => m.resume()?,
            "stop" => m.cancel()?,
            "gcode" => {
                m.gcode(arg, Duration::from_secs(900))?;
                out["answers"] = json!(["ok"]);
            }
            "nozzle" => m.gcode(&format!("M104 S{}", degrees()), Duration::from_secs(30))?,
            "bed" => m.gcode(&format!("M140 S{}", degrees()), Duration::from_secs(30))?,
            _ => bail!("unknown request: {action}"),
        }
        out["job"] = m.job()?;
        // (the Snapmaker U1: a calibration step that waits for a hand, for the window to point at its control)
        if action == "status" && self.board().map(|b| b.image_kind() == crate::snapmaker::KIND).unwrap_or(false) {
            if let Some(asks) = m.asks() {
                out["asks"] = asks;
            }
        }
        Ok(out)
    }

    /// A G-code command given to the running printer's Klipper, and what Klipper said to it.
    /// Through Moonraker where the printer has it (the Allwinner printers, SimpleAF: its answer
    /// is Klipper's own, an error with its message), else as Creality Print would send it.
    /// Both go over the printer's network: it must have one and have joined it.
    pub fn gcode(&self, script: &str) -> Result<Value> {
        let network = self.meta["settings"]["network"].as_str().unwrap_or("none");
        let Some(port) = self.meta["net_port"].as_u64().filter(|_| network != "none") else {
            bail!("This printer has no network (Settings), so nothing can be sent to it while it runs.");
        };
        // the fourth of the forwarded ports is Moonraker's (GUEST_PORTS)
        let m = crate::moonraker::Moonraker::at(port as u16 + 3);
        if m.info(crate::services::WAIT).is_ok() {
            m.gcode(script, Duration::from_secs(900))?;
            return Ok(json!({"via": "moonraker", "answer": "ok"}));
        }
        let r = self.lan("gcode", script).context("The printer does not answer on its network. Has it joined it? (Its Wi-Fi page: \"scribbler-open\", or \"scribbler\" with the password scribbler.)")?;
        Ok(json!({"via": "lan", "answer": r["answers"]}))
    }

    /// What Klipper said and was told after `since` (Moonraker's time, s; 0 for all it keeps), as
    /// Mainsail's console shows it: Moonraker's gcode_store, the last 200 at most, oldest first -
    /// {"messages": [{"time", "type" ("command" | "response"), "message", "error" (bool:
    /// `message_is_error`)}], "via": "moonraker"}; the next call takes the last one's time. A printer without Moonraker
    /// (Creality's own LAN protocol only) has no such store: an error says so.
    pub fn gcode_messages(&self, since: f64) -> Result<Value> {
        let network = self.meta["settings"]["network"].as_str().unwrap_or("none");
        let Some(port) = self.meta["net_port"].as_u64().filter(|_| network != "none") else {
            bail!("This printer has no network (Settings): Klipper's messages come over it.");
        };
        let url = format!("http://127.0.0.1:{}/server/gcode_store?count=200", port + 3);
        let r = ureq::get(&url).timeout(std::time::Duration::from_secs(5)).call()
            .map_err(|_| anyhow!("Klipper's messages: no Moonraker answers on this printer's network (not up yet, or a printer without it)"))?;
        let v: Value = serde_json::from_str(&r.into_string()?)?;
        let all = v["result"]["gcode_store"].as_array().cloned().unwrap_or_default();
        let messages: Vec<Value> = all.into_iter().filter(|m| m["time"].as_f64().unwrap_or(0.0) > since).map(|mut m| {
            m["error"] = json!(m["type"] != "command" && message_is_error(m["message"].as_str().unwrap_or("")));
            m
        }).collect();
        Ok(json!({"via": "moonraker", "messages": messages}))
    }

    /// The G-code files on the printer.
    pub fn files(&self) -> Value {
        let image = self.data_image();
        let Some((fs, dir)) = self.data_place(&image, "gcodes") else { return json!([]) };
        fs.list(&dir)
            .into_iter()
            .filter(|e| !e.dir && (e.name.to_lowercase().ends_with(".gcode") || e.name.to_lowercase().ends_with(".g")))
            .map(|e| json!({"name": e.name, "bytes": e.bytes}))
            .collect()
    }

    /// Puts a G-code file on the printer, as from a USB stick. Only while it is off.
    pub fn upload(&self, file: &Path) -> Result<String> {
        if self.running() {
            bail!("Files can be put on the printer only while it is off.");
        }
        let name: String = file.file_name().unwrap_or_default().to_string_lossy().chars().map(|c| if c.is_ascii_alphanumeric() || "._-".contains(c) { c } else { '_' }).collect();
        let image = self.data_image();
        let fs = self.data_fs(&image).ok_or_else(|| anyhow!("the printer's storage has no data partition"))?;
        if fs.list(&format!("{}/printer_data", self.data_dir())).is_empty() {
            bail!("This printer has not been started yet: its storage is still empty. Start it once first.");
        }
        // (the Snapmaker U1's gcodes is a link to another partition: written there)
        let (fs, dir) = self.data_place(&image, "gcodes").ok_or_else(|| anyhow!("the printer's storage has no data partition"))?;
        self.may_write(&fs)?;
        fs.mkdirs(&dir)?;
        fs.write(&format!("{dir}/{name}"), file)?;
        Ok(name)
    }
}

/// A line of Klipper's console that reports an error: Klipper's own "!! ...", and Creality's
/// error codes ("{\"code\":\"key849\", ...}"; key61 is its "unknown command").
pub fn message_is_error(m: &str) -> bool {
    let m = m.trim_start();
    m.starts_with("!!") || m.starts_with("Error") || m.contains("\"code\":\"key")
}

/// Bytes a file takes on the disk (an image is mostly holes).
fn disk_usage(path: &Path) -> u64 {
    #[cfg(unix)]
    {
        use std::os::unix::fs::MetadataExt;
        std::fs::metadata(path).map(|m| m.blocks() * 512).unwrap_or(0)
    }
    #[cfg(not(unix))]
    {
        std::fs::metadata(path).map(|m| m.len()).unwrap_or(0)
    }
}

/// Copies an image, leaving holes where it is all zeroes.
fn copy_sparse(from: &Path, to: &Path, say: &dyn Fn(&str)) -> Result<()> {
    let mut src = std::fs::File::open(from)?;
    let len = src.metadata()?.len();
    let mut dst = std::fs::File::create(to)?;
    disk::make_sparse(&dst);
    dst.set_len(len)?;
    let mut buf = vec![0u8; 1 << 20];
    let (mut at, mut said) = (0u64, 0u64);
    while at < len {
        let n = src.read(&mut buf)?;
        if n == 0 {
            break;
        }
        if buf[..n].iter().any(|&b| b != 0) {
            dst.seek(SeekFrom::Start(at))?;
            dst.write_all(&buf[..n])?;
        }
        at += n as u64;
        if at - said >= 1 << 30 {
            said = at;
            say(&format!("copied {} of {} GiB", at >> 30, len >> 30));
        }
    }
    Ok(())
}

fn copy_dir(from: &Path, to: &Path) -> Result<()> {
    std::fs::create_dir_all(to)?;
    for e in std::fs::read_dir(from)? {
        let e = e?;
        if e.file_type()?.is_dir() {
            copy_dir(&e.path(), &to.join(e.file_name()))?;
        } else {
            std::fs::copy(e.path(), to.join(e.file_name()))?;
        }
    }
    Ok(())
}

/// The first of a printer's possible run directories whose socket paths are short enough
/// (the longest socket name has 26 characters with its separator; a socket's path may have
/// 103 on macOS, 107 on Linux): the printer's own "run"; the temporary directory; /tmp, as
/// macOS's own temporary directory is some 50 characters deep; and there under a short
/// name made from the id, for a printer with a long one.
fn run_dir_among(own: PathBuf, temp: &Path, user: &str, id: &str) -> PathBuf {
    let fits = |p: &Path| p.as_os_str().len() + 26 < 100;
    if fits(&own) {
        return own;
    }
    let named = format!("scribbler-{user}");
    // (FNV-1a: the same for every build of this program, which the launcher and a printer's run both ask)
    let short = format!("{:016x}", id.bytes().fold(0xcbf29ce484222325u64, |h, b| (h ^ b as u64).wrapping_mul(0x100000001b3)));
    let tmp = Path::new("/tmp");
    [temp.join(&named).join(id), tmp.join(&named).join(id), tmp.join(&named).join(&short)].into_iter().find(|p| fits(p)).unwrap_or_else(|| tmp.join(&named).join(&short))
}

#[cfg(test)]
mod run_dir_tests {
    use super::*;

    #[test]
    fn socket_paths_stay_short() {
        let deep = PathBuf::from("/Users/someone/Library/Application Support/scribbler/machines/my-k1c-cfs-c-firmware/run");
        let mac = Path::new("/var/folders/nw/3bw24bx56lb7ql_6s1j4z2vr0000gn/T");
        // a short place of its own: used
        assert_eq!(run_dir_among(PathBuf::from("/w/machines/k1/run"), mac, "someone", "k1"), PathBuf::from("/w/machines/k1/run"));
        // Linux's temporary directory is short
        assert_eq!(run_dir_among(deep.clone(), Path::new("/tmp"), "someone", "my-k1c-cfs-c-firmware"), PathBuf::from("/tmp/scribbler-someone/my-k1c-cfs-c-firmware"));
        // macOS's is not: a short id still fits there, a longer one goes to /tmp
        assert_eq!(run_dir_among(deep.clone(), mac, "someone", "k1"), mac.join("scribbler-someone/k1"));
        assert_eq!(run_dir_among(deep.clone(), mac, "someone", "my-k1c-cfs-c-firmware"), PathBuf::from("/tmp/scribbler-someone/my-k1c-cfs-c-firmware"));
        // a name of 60 characters: under a short name of its own, the same each time
        let long = "a".repeat(60);
        let d = run_dir_among(deep.clone(), mac, "someone", &long);
        assert!(d.starts_with("/tmp/scribbler-someone") && d.as_os_str().len() + 26 < 100, "{}", d.display());
        assert_eq!(d, run_dir_among(deep, mac, "someone", &long));
    }
}

/// Makes a printer: an image (new from the firmware, or a copy of an existing image), its
/// configuration and chip firmware. Returns its id. `say` gets lines about the progress.
pub fn create(name: &str, model_id: &str, source: Option<&Path>, say: &dyn Fn(&str)) -> Result<String> {
    create_with(name, model_id, source, &Value::Null, say)
}

fn chosen(v: &Value) -> bool {
    matches!(v, Value::Bool(true)) || matches!(v.as_str(), Some("on" | "true" | "yes" | "1")) || v.as_i64() == Some(1)
}

/// The same, with what can only be chosen now (`options`), for development on boards that
/// have it: "shell" (on: a shell on the board's spare UART), "adb" (the adb daemon to put on
/// the printer: "on" - the one that comes with this program, `developer` - or a file of this computer), "without" (start-up links of the firmware to switch
/// off: "S99app,S55klipper"). And for all: "boot" (the boot loader of a new image, one of
/// `firmware::boot_loaders`: "factory", "nocryboot").
pub fn create_with(name: &str, model_id: &str, source: Option<&Path>, options: &Value, say: &dyn Fn(&str)) -> Result<String> {
    let name = name.trim();
    let m = model(model_id).ok_or_else(|| anyhow!("unknown model"))?;
    if name.is_empty() {
        bail!("the printer needs a name");
    }
    if m["state"] == "not yet" || !m["pad"].is_string() {
        bail!("the {} cannot be emulated yet: {}", m["name"].as_str().unwrap_or("model"), m["why"].as_str().unwrap_or("its board is not emulated"));
    }
    let board = Board::of_model(&m).ok_or_else(|| anyhow!("the model's board is not known"))?;
    let allwinner = board.image_kind() == "creality-allwinner";
    // Creality's Ingenic boards: the services go into rootfs_data of the image nocry-core writes (`ingenic`)
    let ingenic = board.image_kind() == "creality-ingenic";
    let nand = board.nand();
    // a maker's whole disk image, used as it is (`sovol`): nothing unpacked, nothing built
    let whole = board.image_kind() == crate::sovol::KIND;
    // Snapmaker's update file, unpacked into an eMMC image, the kernel and the chips' firmware (`snapmaker`)
    let snapmaker = board.image_kind() == crate::snapmaker::KIND;
    // an update file given in the image's place (Snapmaker's own of another version, or one built
    // from it by someone else): the printer is made from it as from the model's own firmware
    let (update, source) = match source {
        Some(file) if snapmaker && crate::snapmaker::is_update(file) => (Some(file), None),
        other => (None, other),
    };
    let without: Vec<String> = match &options["without"] {
        Value::String(s) => s.split(',').map(str::trim).filter(|s| !s.is_empty()).map(str::to_string).collect(),
        Value::Array(a) => a.iter().filter_map(|s| s.as_str().map(str::to_string)).collect(),
        _ => Vec::new(),
    };
    let mut dev = allwinner::Options {
        model: m["identity"]["model"].as_str().unwrap_or("").to_string(),
        board: m["identity"]["board"].as_str().unwrap_or("").to_string(),
        shell: chosen(&options["shell"]),
        adb: crate::developer::adb_option(&options["adb"], &m, &board)?,
        adb_uart: None,
        adb_keep: false,
        adb_uart_node: None,
        without,
    };
    // adb on the board's spare UART besides (`adblink`), with a daemon that serves a serial line
    // (nocry-adbd since 0.2.0); an older one is started for the network alone, as it was
    if let (Some(adbd), Some((uart, _))) = (&dev.adb, board.adb_uart()) {
        if let (Some(node), true) = (board.adb_uart_node(), source.is_some()) {
            let _ = node;
            say("adb: a copy of an existing image keeps its kernel and device tree: adb over the network only");
        } else if crate::ingenic::adbd_serves_tty(adbd) {
            dev.adb_uart = Some(uart);
            dev.adb_uart_node = board.adb_uart_node().map(str::to_string);
            // its service holds the line open across the daemon's restarts, where the daemon lets it
            dev.adb_keep = crate::ingenic::adbd_keeps_line(adbd);
            if !dev.adb_keep {
                say("adb: this daemon refuses a serial line its service holds open (nocry-adbd before nocry 9ecca0f): the line closes whenever the daemon is restarted");
            }
        } else if board.adb().is_none() {
            bail!("{}: this adb daemon serves no serial line (--tty), and that is this printer's only way to it; build nocry-adbd 0.2.0 or newer (tools/hi/build-adbd.sh)", adbd.display());
        } else {
            say("adb: this daemon serves no serial line (nocry-adbd before 0.2.0): adb over the network only");
        }
    }
    for k in options.as_object().into_iter().flatten().map(|(k, _)| k) {
        if !matches!(k.as_str(), "shell" | "adb" | "without" | "adb_via" | "boot") {
            bail!("unknown option \"{k}\" (shell=on, adb=on|FILE, without=LINK,LINK..., adb_via=overlay|stick, boot=factory|nocryboot)");
        }
    }
    // the boot loader: chosen for a new image of a board that has a choice
    let loaders = firmware::boot_loaders(&m);
    let boot_loader = match options["boot"].as_str().filter(|b| !b.is_empty()) {
        Some(_) if source.is_some() => bail!("a copy of an existing image keeps the boot loader that is in it"),
        Some(_) if loaders.is_empty() => bail!("the {}'s boot loader comes with its firmware; there is none to choose", m["name"].as_str().unwrap_or("model")),
        Some(b) if !loaders.contains(&b) => bail!("unknown boot loader \"{b}\" ({})", loaders.join(" or ")),
        Some(b) => Some(b.to_string()),
        None => loaders.first().map(|b| b.to_string()),
    };
    // NAND printers: how the development services reach them (`nand::ADB_VIA`)
    let adb_via = options["adb_via"].as_str().unwrap_or(crate::nand::ADB_VIA[0]).to_string();
    if !crate::nand::ADB_VIA.contains(&adb_via.as_str()) || (options["adb_via"].is_string() && !nand) {
        bail!("adb_via: {} on a printer that starts from NAND", crate::nand::ADB_VIA.join(" or "));
    }
    if dev.shell || dev.adb.is_some() || !dev.without.is_empty() {
        if m["development"] == "initramfs" && !dev.without.is_empty() {
            // the K1 family's CFS-C line (`ingenic::initramfs_development`)
            bail!("without=: the {}'s start-up scripts are in its read-only squashfs; none can be switched off", m["name"].as_str().unwrap_or("model"));
        }
        if !(allwinner || nand || whole || ingenic || snapmaker) || (dev.shell && board.shell().is_none()) || (dev.adb.is_some() && !board.has_adb())
            || ((whole || snapmaker) && !dev.without.is_empty()) {
            bail!("the {} has no such development services", m["name"].as_str().unwrap_or("model"));
        }
        if source.is_some() && !nand && !whole {
            bail!("development services go into a new image only, not into a copy of an existing one");
        }
        if let (Some(adbd), Some(arch)) = (&dev.adb, board.adb_arch()) {
            // (said now, before minutes of making an image it would not run on)
            crate::ingenic::check_adbd(adbd, arch)?;
        }
    }
    std::fs::create_dir_all(paths::machines())?;
    let id = slug(name);
    let dir = paths::machines().join(&id);
    std::fs::create_dir_all(&dir)?;
    let made = (|| -> Result<()> {
        let os = match update {
            Some(file) => file.to_path_buf(),
            None => firmware::for_model(&m, say)?,
        };
        say(&format!("firmware: {}", os.file_name().unwrap_or_default().to_string_lossy()));
        let image = dir.join("disk.img");
        // the U1: the kernel, its device tree, the chips' firmware and the configuration come out of
        // the update whatever the eMMC is made from
        let snapmaker_made = if snapmaker { Some(crate::snapmaker::new_printer(&os, &dir, say)?) } else { None };
        match source {
            Some(src) => {
                say(&format!("copying {}", src.file_name().unwrap_or_default().to_string_lossy()));
                copy_sparse(src, &image, say)?;
            }
            None if allwinner => {
                allwinner::new_image(&image, &os, &dev, say)?;
            }
            None if nand => {
                crate::nand::new_image(&image, &os, &dev, &board.nand_layout(), say)?;
            }
            None if whole => {
                say("copying the image");
                copy_sparse(&os, &image, say)?;
            }
            None if snapmaker => {
                if m["network"] == "wifi" {
                    // where the printer's screen keeps the networks it has joined: joined by itself from the first start
                    crate::snapmaker::join_wifi(&image, &dir, dev.adb.is_some())?;
                    say(&format!("Wi-Fi: the network \"{}\" stored as the printer's screen stores one it has joined", crate::snapmaker::WIFI_SSID));
                }
                if let Some(adbd) = &dev.adb {
                    // only a printer made with adb: Snapmaker's debug switch, the daemon and its script in the kept overlay
                    crate::snapmaker::add_adb(&image, &dir, adbd, dev.adb_uart, dev.adb_keep)?;
                    say(&format!("adb: Snapmaker's debug switch is on (/oem/.debug: what is written to the root file system now stays); \
                                  nocry-adbd on port 5555 of the printer's network{}", allwinner::said_tty(dev.adb_uart)));
                }
            }
            None => {
                let opt = |flag: &str| -> Option<String> {
                    let args = m["restore"].as_array()?;
                    let at = args.iter().position(|a| a == flag)?;
                    args.get(at + 1)?.as_str().map(str::to_string)
                };
                let boot = firmware::boot_area(&m, boot_loader.as_deref().unwrap_or("factory"), &os, say)?;
                firmware::new_image(&image, &os, boot, opt("--model").as_deref(), opt("--board").as_deref(), say)?;
                if ingenic && (dev.shell || dev.adb.is_some() || !dev.without.is_empty()) {
                    if m["development"] == "initramfs" {
                        // the K1 family's CFS-C line: its system is the kernel's initramfs
                        crate::ingenic::initramfs_development(&image, &dev, &board, say)?;
                    } else {
                        crate::ingenic::development(&image, &dev, &board, say)?;
                    }
                }
            }
        }
        if let Some(card) = board.card() {
            let blank = board.nand_layout().blank_card;
            crate::nand::new_card(&dir.join(card), blank)?;
            say(&format!("an SD card of {} GiB, {}", crate::nand::CARD_BYTES >> 30, if blank { "blank (the printer partitions and formats it)" } else { "formatted" }));
            if dev.shell || dev.adb.is_some() || !dev.without.is_empty() {
                // the overlay is UBIFS here: the services go into it, or come on a USB stick
                let stick = board.adb_stick().map(|s| dir.join(s));
                crate::nand::development(&image, stick.as_deref(), &adb_via, &dev, say)?;
            }
        }
        if whole {
            // the size of the board's eMMC module; the screen that is connected; the stick with its network
            crate::sovol::fit_module(&image, firmware::IMAGE_BYTES)?;
            crate::sovol::set_screen(&image, crate::sovol::SCREENS[0])?;
            let one_port = dev.adb_uart.is_some() && dev.adb_uart == board.shell().map(|s| s.0);
            if dev.shell && one_port {
                say("shell: this board has one spare serial port, and adb has it: the shell is adb's (scribbler adb ID, the adb tab)");
            } else if dev.shell {
                crate::sovol::add_shell(&image, &dir)?;
                say("a development shell on the board's spare serial port");
            }
            if let Some(adbd) = &dev.adb {
                crate::sovol::add_adb(&image, &dir, adbd, dev.adb_uart, dev.adb_keep)?;
                say(&format!("adb: a unit on the printer runs nocry-adbd on port 5555 of its network{}", allwinner::said_tty(dev.adb_uart)));
            }
            if let Some(stick) = board.network_stick("wifi") {
                crate::sovol::wifi_stick(&dir.join(stick))?;
            }
        } else if snapmaker {
            // (cfg and fw are there: `snapmaker::new_printer`)
        } else {
        let root = firmware::unpacked(&os, say)?;
        // where the firmware keeps them, where it is not usr/share/klipper (the K1 family's CFS-C line: under apps/)
        let cfg = root.join(m["config_dir"].as_str().unwrap_or("usr/share/klipper/config")).join(m["config"].as_str().unwrap_or(""));
        let fw = root.join(m["fw_dir"].as_str().unwrap_or("usr/share/klipper/fw")).join(m["fwdir"].as_str().unwrap_or(""));
        if !cfg.is_dir() || !fw.is_dir() {
            bail!("this firmware has no configuration \"{}\" or chip firmware \"{}\"", m["config"].as_str().unwrap_or(""), m["fwdir"].as_str().unwrap_or(""));
        }
        copy_dir(&cfg, &dir.join("cfg"))?;
        copy_dir(&fw, &dir.join("fw"))?;
        for units in nano::PACKAGE_DIRS.iter().map(|d| root.join("usr/share/klipper/fw").join(d)).filter(|d| d.is_dir()) {
            if nano::supported(&m) {
                // the feed unit's own programs, for feed_unit_emulation=firmware
                copy_dir(&units, &dir.join(nano::UNIT_PROGRAMS))?;
            }
        }
        }
        if let Some(bios) = board.bios() {
            // what the emulator loads in boot0's place: the update's boot package
            std::fs::write(dir.join(bios), allwinner::member(&os, bios)?)?;
        }
        let mut meta = json!({"name": name, "model": model_id, "created": now(), "firmware": os.file_name().unwrap_or_default().to_string_lossy(),
                              "mods": {}, "settings": {"network": m["network"].as_str().unwrap_or("none")}});
        if whole {
            meta["settings"]["screen"] = json!(crate::sovol::SCREENS[0]);
        }
        if let Some(made) = &snapmaker_made {
            meta["firmware_version"] = json!(made.version);
            meta["chip_firmware_version"] = json!(made.chip_version);
            if !made.origin.makers() {
                // (a file that is not the maker's own build: what it says it is, for status and the window)
                meta["firmware_says"] = json!(made.origin.says);
            }
        }
        if let (Some(b), None) = (&boot_loader, source) {
            // (what the image was made with: nothing reads it back from the image)
            meta["boot_loader"] = json!(b);
        }
        if dev.shell && !(dev.adb_uart.is_some() && dev.adb_uart == board.shell().map(|s| s.0)) {
            meta["settings"]["shell"] = json!(true);
        }
        if dev.adb.is_some() {
            meta["settings"]["adb"] = json!(true);
        }
        if let Some(uart) = dev.adb_uart {
            // (the UART its daemon was told to serve: what the runner gives the adb line)
            meta["settings"]["adb_uart"] = json!(uart);
        }
        if nand && (dev.adb.is_some() || !dev.without.is_empty()) {
            meta["settings"]["adb_via"] = json!(adb_via);
        }
        if !dev.without.is_empty() {
            meta["settings"]["without"] = json!(dev.without.join(","));
        }
        let mach = Machine { id: id.clone(), dir: dir.clone(), meta };
        mach.save()?;
        mach.prepare()?;
        say("ready");
        Ok(())
    })();
    if let Err(e) = made {
        let _ = std::fs::remove_dir_all(&dir);
        return Err(e);
    }
    Ok(id)
}

/// Installs a firmware update file on a printer that exists and is switched off, keeping the
/// printer's own data (its settings, calibrations, files), as an update on the printer does:
/// for printers made from an update file (the Snapmaker U1: `snapmaker::install_update`) - an
/// update of another version, or one built from the maker's by someone else.
pub fn install_update(m: &mut Machine, update: &Path, say: &dyn Fn(&str)) -> Result<()> {
    let model = model(m.meta["model"].as_str().unwrap_or("")).ok_or_else(|| anyhow!("unknown model"))?;
    let board = Board::of_model(&model).ok_or_else(|| anyhow!("the model's board is not known"))?;
    if board.image_kind() != crate::snapmaker::KIND {
        bail!("the {} is not made from an update file that could be installed this way; it updates itself as the real printer does", model["name"].as_str().unwrap_or("printer"));
    }
    if !crate::snapmaker::is_update(update) {
        bail!("{} is not a Snapmaker update file", update.display());
    }
    if m.running() {
        bail!("Switch the printer off first (scribbler stop {}).", m.id);
    }
    if !crate::runner::wait_gone(&m.dir, std::time::Duration::from_secs(10)) {
        bail!("The printer's run has not ended yet; try again in a moment.");
    }
    say(&format!("firmware: {}", update.file_name().unwrap_or_default().to_string_lossy()));
    let made = crate::snapmaker::install_update(update, &m.dir, say)?;
    let adb = m.meta["settings"]["adb"] == true;
    if adb && m.meta["settings"]["network"] == "wifi" {
        // (with the debug switch the screen keeps its networks in the overlay, which is new)
        crate::snapmaker::join_wifi(&m.image(), &m.dir, true)?;
        say(&format!("Wi-Fi: the network \"{}\" stored again", crate::snapmaker::WIFI_SSID));
    }
    m.meta["firmware"] = json!(update.file_name().unwrap_or_default().to_string_lossy());
    m.meta["firmware_version"] = json!(made.version);
    m.meta["chip_firmware_version"] = json!(made.chip_version);
    // (what a file that is not the maker's own build says it is; gone with the maker's own)
    if made.origin.makers() {
        if let Some(o) = m.meta.as_object_mut() {
            o.remove("firmware_says");
        }
    } else {
        m.meta["firmware_says"] = json!(made.origin.says);
    }
    m.save()?;
    m.prepare()?;
    say("installed");
    Ok(())
}

/// What a firmware update file given for a model is, before anything is done with it - for a
/// dialog that takes such a file (`create ... FILE`, `install-update`): {"update": whether the
/// model is made from update files and this is one, "maker", "says" (what the firmware calls
/// itself), "base", "variant", "maker_built", "signs" (what in it is not as the maker's builds
/// have it), "warning": the line `create` and `install-update` say for a file that is not the
/// maker's own build (absent for the maker's)}. Recognition by what the file says, not a proof:
/// `snapmaker::Origin`.
pub fn update_file_info(model_id: &str, file: &Path) -> Result<Value> {
    let model = model(model_id).ok_or_else(|| anyhow!("unknown model {model_id}"))?;
    let board = Board::of_model(&model).ok_or_else(|| anyhow!("the model's board is not known"))?;
    if board.image_kind() != crate::snapmaker::KIND || !crate::snapmaker::is_update(file) {
        return Ok(json!({"update": false}));
    }
    let o = crate::snapmaker::origin(file)?;
    let mut v = json!({"update": true, "maker": crate::snapmaker::MAKER, "says": o.says, "base": o.base, "variant": o.profile,
                       "maker_built": o.makers(), "signs": o.signs});
    if let Some(w) = o.warning() {
        v["warning"] = json!(w);
    }
    Ok(v)
}

/// Whole eMMC images in the work directory's "images", to make printers from.
pub fn images() -> Vec<PathBuf> {
    cfg::matching(&paths::images(), "*.img")
}

#[cfg(test)]
mod update_file_tests {
    use super::*;

    #[test]
    fn a_file_that_is_no_update() {
        let f = std::env::temp_dir().join(format!("scribbler-no-update-{}", std::process::id()));
        std::fs::write(&f, b"not an update at all").unwrap();
        // a model that is made from update files, a file that is none; a model that is not
        assert_eq!(update_file_info("snapmaker-u1", &f).unwrap(), json!({"update": false}));
        assert_eq!(update_file_info("k1c", &f).unwrap(), json!({"update": false}));
        assert!(update_file_info("no-such-model", &f).is_err());
        let _ = std::fs::remove_file(f);
    }
}

#[cfg(test)]
mod heat_tests {
    use super::*;

    #[test]
    fn fast_heat_settings() {
        assert_eq!(check_heat_setting("fast_heat", &json!("on")).unwrap(), json!("on"));
        assert_eq!(check_heat_setting("fast_heat", &json!(1)).unwrap(), json!("off"));
        assert_eq!(check_heat_setting("fast_heat", &json!(30)).unwrap(), json!(30.0));
        assert!(check_heat_setting("fast_heat", &json!("fast")).is_err() && check_heat_setting("fast_heat", &json!(500)).is_err());
        assert!(check_heat_setting("heat_scale", &json!(0.5)).is_err() && check_heat_setting("heat_scale", &json!(11)).is_err());
        assert_eq!(heat_description(&json!({})), None);
        assert_eq!(heat_description(&json!({"fast_heat": "off", "heat_scale": 1})), None);
        assert_eq!(heat_description(&json!({"fast_heat": "on"})), Some(json!({"fast": FAST_HEAT, "scale": 1.0})));
        assert_eq!(heat_description(&json!({"heat_scale": 10})), Some(json!({"fast": 1.0, "scale": 10.0})));
    }
}
