//! Recipes: scripted setup steps that bring a printer made from the user's own firmware into a
//! useful state - first-start pages done, the self-check run, SimpleAF installed - and keep it
//! as a golden printer (a snapshot, `snapshot`). A snapshot holds Creality's or Sovol's firmware
//! and can never be shipped; a recipe holds only our steps, so every user makes the same golden
//! printers from their own firmware, and makes them again after an update of the emulators.
//!
//! A recipe is a small JSON file (host/core/recipes/, built into this program; a user's own in
//! `<work>/recipes/`, which take the place of shipped ones of the same id):
//!
//! ```json
//! {"id": "k1c-stock", "title": "...", "models": ["k1c"], "firmware": ["*1.3.3.5*"],
//!  "from": {"new": {"adb": true, "shell": true}},        // or {"recipe": ID}, {"snapshot": NAME}
//!  "settings": {"network": "ethernet"}, "speedups": {"fast_heat": "on"},
//!  "params": {"saf_ref": {"default": "main", "about": "..."}},
//!  "logs": {"screen": "/usr/data/creality/userdata/log/display-server.log"}, "screen": [800, 480],
//!  "steps": [{"start": true}, {"tap": [302, 118], "say": "English", "expect": {"log": "screen", "match": "change language"}}],
//!  "result": {"snapshot": "k1c-stock", "note": "..."}}
//! ```
//!
//! Step kinds (one per step): start, stop, power_cycle, wait (a state of `tools::wait`), gcode,
//! adb (a command; `until` repeats it), adb_bg (a long command left running on the printer, its
//! log followed), push, git (a repository on the printer, from a URL or a bundle file of this
//! computer), control, set, tap (with what must follow it: a line in one of the printer's logs,
//! or a change of the screen's picture, computed here at run time), wait_log, mark, message
//! (Klipper's), sleep, note (a line in the log), fetch (a file from an https address, kept only
//! if it has the SHA-256 the recipe names; "local": a file of this computer in its place),
//! install_update (a firmware update file installed on the switched-off printer, as
//! `scribbler install-update`). Common: say, timeout, tries, optional, if ("${param}" not empty),
//! when ({"log", "match", "within"}: only if that line comes). "${name}" in any string: a
//! parameter, a value captured by an earlier step, or id / name / model.
//!
//! Screen steps never compare against pictures of the firmware's screens: what a tap did is
//! read from the screen app's own log on the printer, or from the screen changing at all.

use crate::adb::Connection;
use crate::adbfiles;
use crate::machine::{self, Machine};
use crate::paths;
use crate::qmp;
use crate::snapshot::{self, Taking};
use crate::tools::{self, Outcome, Want, Waiting};
use anyhow::{anyhow, bail, Context, Result};
use serde_json::{json, Map, Value};
use std::collections::HashMap;
use std::io::Write;
use std::path::{Path, PathBuf};
use std::time::{Duration, Instant};

/// The recipes that come with this program.
const SHIPPED: &[(&str, &str)] = &[
    ("k1c-stock.json", include_str!("../recipes/k1c-stock.json")),
    ("k1-simpleaf.json", include_str!("../recipes/k1-simpleaf.json")),
    ("k1c-simpleaf-cfs-afc.json", include_str!("../recipes/k1c-simpleaf-cfs-afc.json")),
    ("hi-cfs-stock.json", include_str!("../recipes/hi-cfs-stock.json")),
    ("k3-stock.json", include_str!("../recipes/k3-stock.json")),
    ("k1max-cfsc-stock.json", include_str!("../recipes/k1max-cfsc-stock.json")),
    ("u1-stock.json", include_str!("../recipes/u1-stock.json")),
    ("u1-extended.json", include_str!("../recipes/u1-extended.json")),
];

/// The kinds of step.
const KINDS: &[&str] = &[
    "start", "stop", "power_cycle", "wait", "gcode", "adb", "adb_bg", "push", "git", "control", "set", "tap", "wait_log", "mark", "message", "sleep", "note",
    "fetch", "install_update",
];

/// What else a step may say.
const COMMON: &[&str] = &[
    "say", "timeout", "tries", "optional", "if", "when", "within", "expect", "capture", "until", "every", "settle", "grace", "log", "to", "ref", "origin",
    "match", "screen", "connect", "comment", "back", "file", "sha256", "size", "local",
];

const TOP: &[&str] = &["id", "title", "about", "models", "firmware", "from", "settings", "speedups", "params", "logs", "screen", "steps", "result", "comment"];

pub struct Recipe {
    pub id: String,
    pub v: Value,
    /// where it came from: "shipped" or a file of this computer
    pub source: String,
}

impl Recipe {
    pub fn models(&self) -> Vec<String> {
        self.v["models"].as_array().into_iter().flatten().filter_map(|m| m.as_str().map(str::to_string)).collect()
    }

    pub fn title(&self) -> String {
        self.v["title"].as_str().unwrap_or(&self.id).to_string()
    }

    /// The golden printer's (snapshot's) name for a model: result.snapshot, "${model}" put in.
    pub fn snapshot_name(&self, model: &str) -> String {
        self.v["result"]["snapshot"].as_str().unwrap_or(&self.id).replace("${model}", model)
    }

    /// What it starts from, in words.
    pub fn from_text(&self) -> String {
        let f = &self.v["from"];
        if let Some(r) = f["recipe"].as_str() {
            format!("recipe {r}")
        } else if let Some(s) = f["snapshot"].as_str() {
            format!("snapshot {s}")
        } else {
            "a new printer".into()
        }
    }

    pub fn summary(&self) -> Value {
        json!({"id": self.id, "title": self.title(), "models": self.models(), "from": self.from_text(), "source": self.source,
               "snapshots": self.models().iter().map(|m| json!({"model": m, "snapshot": self.snapshot_name(m),
                    "made": snapshot::Snapshot::open(&self.snapshot_name(m)).is_ok()})).collect::<Vec<_>>(),
               "steps": self.v["steps"].as_array().map(Vec::len).unwrap_or(0), "about": self.v["about"]})
    }
}

/// Whether a recipe file says only what is understood: an error naming what is not.
pub fn validate(v: &Value) -> Result<()> {
    let o = v.as_object().ok_or_else(|| anyhow!("a recipe is a JSON object"))?;
    for k in o.keys() {
        if !TOP.contains(&k.as_str()) {
            bail!("unknown key \"{k}\"");
        }
    }
    let id = v["id"].as_str().unwrap_or("");
    if !snapshot::valid_name(id) {
        bail!("its id: lower-case letters, digits, '-', '_' and '.'");
    }
    if v["models"].as_array().map_or(true, Vec::is_empty) {
        bail!("{id}: \"models\" names the models it is for");
    }
    for m in v["models"].as_array().into_iter().flatten() {
        if machine::model(m.as_str().unwrap_or("")).is_none() {
            bail!("{id}: unknown model {m}");
        }
    }
    let f = &v["from"];
    if !(f["new"].is_object() || f["recipe"].is_string() || f["snapshot"].is_string()) {
        bail!("{id}: \"from\" is {{\"new\": {{options}}}}, {{\"recipe\": ID}} or {{\"snapshot\": NAME}}");
    }
    let steps = v["steps"].as_array().ok_or_else(|| anyhow!("{id}: \"steps\" is a list"))?;
    for (i, s) in steps.iter().enumerate() {
        let o = s.as_object().ok_or_else(|| anyhow!("{id}: step {} is not an object", i + 1))?;
        let kinds: Vec<&String> = o.keys().filter(|k| KINDS.contains(&k.as_str())).collect();
        if kinds.len() != 1 {
            bail!("{id}: step {} has {} kinds of step (one of {})", i + 1, kinds.len(), KINDS.join(", "));
        }
        for k in o.keys() {
            if !KINDS.contains(&k.as_str()) && !COMMON.contains(&k.as_str()) {
                bail!("{id}: step {}: unknown key \"{k}\"", i + 1);
            }
        }
        for (k, re) in [("expect", &s["expect"]["match"]), ("until", &s["until"]), ("match", &s["match"]), ("when", &s["when"]["match"])] {
            if let Some(r) = re.as_str() {
                regex::Regex::new(r).map_err(|e| anyhow!("{id}: step {}: {k}: {e}", i + 1))?;
            }
        }
        for k in ["timeout", "within", "every", "settle", "grace", "sleep"] {
            if let Some(d) = s[k].as_str() {
                if !d.contains("${") && snapshot::parse_duration(d).is_none() {
                    bail!("{id}: step {}: {k}: a duration (90, 90s, 40m, 1h30m)", i + 1);
                }
            }
        }
        if let Some(l) = s["wait_log"].as_str().or(s["mark"].as_str()).or(s["expect"]["log"].as_str()).or(s["when"]["log"].as_str()) {
            if !v["logs"][l].is_string() {
                bail!("{id}: step {}: no log \"{l}\" in \"logs\"", i + 1);
            }
        }
        if s.get("wait").is_some() {
            s["wait"].as_str().unwrap_or("").parse::<Want>().map_err(|e| anyhow!("{id}: step {}: {e}", i + 1))?;
        }
        if s.get("fetch").is_some() {
            // only a file that is pinned: an address that always gives the same bytes, and their hash
            let sha = s["sha256"].as_str().unwrap_or("");
            if !s["fetch"].as_str().is_some_and(|u| u.starts_with("https://")) || s["file"].as_str().map_or(true, str::is_empty)
                || sha.len() != 64 || !sha.bytes().all(|c| c.is_ascii_hexdigit()) || !s["size"].is_u64() || !s["capture"].is_string() {
                bail!("{id}: step {}: fetch: an https address, with \"file\" (the name to keep it under), \"sha256\" (64 hex digits), \"size\" (bytes) and \"capture\" (the name the file's path gets)", i + 1);
            }
        }
    }
    if !v["result"]["snapshot"].is_string() {
        bail!("{id}: \"result\" has the snapshot's name (\"${{model}}\" may be in it)");
    }
    Ok(())
}

/// Every recipe: the shipped ones, and the user's own from `<work>/recipes/*.json` (which take
/// the place of a shipped one of the same id). One that cannot be read is left out, said on stderr.
pub fn all() -> Vec<Recipe> {
    let mut out: Vec<Recipe> = Vec::new();
    let mut add = |text: &str, source: String| match serde_json::from_str::<Value>(text).map_err(anyhow::Error::from).and_then(|v| validate(&v).map(|_| v)) {
        Ok(v) => {
            let id = v["id"].as_str().unwrap_or("").to_string();
            out.retain(|r| r.id != id);
            out.push(Recipe { id, v, source });
        }
        Err(e) => eprintln!("scribbler: the recipe {source} is left out: {e:#}"),
    };
    for (name, text) in SHIPPED {
        add(text, format!("shipped ({name})"));
    }
    let mut files: Vec<PathBuf> = std::fs::read_dir(paths::work().join("recipes")).into_iter().flatten().flatten().map(|e| e.path())
        .filter(|p| p.extension().is_some_and(|e| e == "json")).collect();
    files.sort();
    for f in files {
        if let Ok(text) = std::fs::read_to_string(&f) {
            add(&text, f.display().to_string());
        }
    }
    out
}

pub fn find(id: &str) -> Result<Recipe> {
    all().into_iter().find(|r| r.id == id).ok_or_else(|| anyhow!("no such recipe: {id} (scribbler recipe list)"))
}

/// `*` in a pattern stands for any run of characters.
fn glob(pattern: &str, s: &str) -> bool {
    let parts: Vec<&str> = pattern.split('*').collect();
    if parts.len() == 1 {
        return pattern == s;
    }
    let mut at = 0;
    for (i, p) in parts.iter().enumerate() {
        if i == 0 {
            if !s.starts_with(p) {
                return false;
            }
            at = p.len();
        } else if i == parts.len() - 1 {
            return s.len() >= at + p.len() && s.ends_with(p);
        } else {
            match s[at..].find(p) {
                Some(k) => at += k + p.len(),
                None => return false,
            }
        }
    }
    true
}

/// "${name}" put in from `vars`; an unknown name is an error.
fn subst(s: &str, vars: &HashMap<String, String>) -> Result<String> {
    let mut out = String::new();
    let mut rest = s;
    while let Some(i) = rest.find("${") {
        out.push_str(&rest[..i]);
        let after = &rest[i + 2..];
        let j = after.find('}').ok_or_else(|| anyhow!("\"${{\" without \"}}\" in {s}"))?;
        let name = &after[..j];
        out.push_str(vars.get(name).ok_or_else(|| anyhow!("nothing is called \"{name}\" (a parameter: name=value)"))?);
        rest = &after[j + 1..];
    }
    out.push_str(rest);
    Ok(out)
}

fn subst_value(v: &Value, vars: &HashMap<String, String>) -> Result<Value> {
    Ok(match v {
        Value::String(s) => Value::String(subst(s, vars)?),
        Value::Array(a) => Value::Array(a.iter().map(|x| subst_value(x, vars)).collect::<Result<_>>()?),
        Value::Object(o) => Value::Object(o.iter().map(|(k, x)| Ok((k.clone(), subst_value(x, vars)?))).collect::<Result<Map<_, _>>>()?),
        other => other.clone(),
    })
}

fn dur(v: &Value, default: f64) -> Duration {
    Duration::from_secs_f64(match v {
        Value::String(s) => snapshot::parse_duration(s).unwrap_or(default),
        Value::Number(n) => n.as_f64().unwrap_or(default),
        _ => default,
    })
}

fn text(v: &Value) -> String {
    match v {
        Value::String(s) => s.clone(),
        Value::Null => String::new(),
        other => other.to_string(),
    }
}

/// Asks the launcher that is open on this computer, if one is, to show the printer's window
/// (its "--show ID" request: a line in a file beside its lock).
pub fn show_in_launcher(id: &str) {
    let work = paths::work();
    if !work.join("launcher.lock").exists() {
        return;
    }
    if let Ok(mut f) = std::fs::OpenOptions::new().create(true).append(true).open(work.join("launcher-request")) {
        let _ = writeln!(f, "--show {id}");
    }
}

/// The adb daemon to put on a new printer of `model`: `given`, else the one that comes with
/// this program for the model's processor (`developer::find_adbd`).
pub fn find_adbd(model: &str, given: Option<&Path>) -> Result<PathBuf> {
    let m = machine::model(model).ok_or_else(|| anyhow!("unknown model {model}"))?;
    crate::developer::find_adbd(&m, given)
}

// ---- running a recipe

/// How a run goes.
#[derive(Default, Clone)]
pub struct Options {
    /// parameters (name=value), over the recipe's defaults
    pub params: Map<String, Value>,
    /// ask an open launcher to show the printer's window when it is started
    pub show: bool,
    /// every line of long commands' logs on the terminal too (always in the run's log file)
    pub verbose: bool,
}

struct Run<'a> {
    id: String,
    r: &'a Recipe,
    vars: HashMap<String, String>,
    /// per printer log: how many of its lines have been read
    cursors: HashMap<String, u64>,
    began: Instant,
    log: Option<std::fs::File>,
    say: &'a dyn Fn(&str),
    o: Options,
    shot: PathBuf,
}

/// Beside a printer: where its logs ended when a recipe last switched it off.
const CURSORS: &str = "recipe-cursors.json";

/// The run's log files: `<work>/recipe-logs/`.
pub fn logs_dir() -> PathBuf {
    paths::work().join("recipe-logs")
}

/// Where recipes keep what they fetch: beside the downloaded firmware, in a folder of its own.
pub fn fetch_dir() -> PathBuf {
    nocry_core::catalog::default_data_dir().join("firmware").join("recipes")
}

impl<'a> Run<'a> {
    fn line(&mut self, s: &str) {
        let t = self.began.elapsed().as_secs();
        let l = format!("[{:>2}:{:02}:{:02}] {s}", t / 3600, t / 60 % 60, t % 60);
        if let Some(f) = &mut self.log {
            let _ = writeln!(f, "{l}");
        }
        (self.say)(&l);
    }

    /// Only into the log file (and to the terminal with --verbose).
    fn quiet(&mut self, s: &str) {
        if let Some(f) = &mut self.log {
            let _ = writeln!(f, "    | {s}");
        }
        if self.o.verbose {
            (self.say)(&format!("    | {s}"));
        }
    }

    fn m(&self) -> Result<Machine> {
        Machine::open(&self.id)
    }

    fn s(&self, v: &Value) -> Result<String> {
        subst(&text(v), &self.vars)
    }

    // -- adb

    /// A connection to the printer's adb daemon, waiting up to `wait` for it to answer (a board
    /// still starting).
    fn adb(&self, wait: Duration) -> Result<Connection> {
        let until = Instant::now() + wait;
        loop {
            let m = self.m()?;
            match Connection::to(&m) {
                Ok(c) => return Ok(c),
                Err(e) if Instant::now() >= until || !m.running() => return Err(e.context("the printer's adb service")),
                Err(_) => std::thread::sleep(Duration::from_secs(3)),
            }
        }
    }

    /// A shell command on the printer: its output (status 0), else an error with what it wrote.
    /// Given up after `limit`.
    fn sh(&self, cmd: &str, limit: Duration, connect: Duration) -> Result<String> {
        let c = self.adb(connect)?;
        let (tx, rx) = std::sync::mpsc::channel();
        let (c2, cmd2) = (c.clone(), cmd.to_string());
        std::thread::spawn(move || {
            let _ = tx.send(adbfiles::sh(&c2, &cmd2));
        });
        match rx.recv_timeout(limit) {
            Ok(r) => r,
            Err(_) => {
                c.close();
                bail!("it had not ended after {}", snapshot::say_duration(limit.as_secs_f64()))
            }
        }
    }

    fn push_file(&self, from: &Path, to: &str) -> Result<u64> {
        let c = self.adb(Duration::from_secs(180))?;
        let mut f = std::fs::File::open(from).with_context(|| format!("{}", from.display()))?;
        let mtime = std::fs::metadata(from).ok().and_then(|m| m.modified().ok()).and_then(|t| t.duration_since(std::time::UNIX_EPOCH).ok()).map(|d| d.as_secs() as u32).unwrap_or(0);
        let mut s = adbfiles::Sync::open(&c)?;
        let n = s.send(to, 0o100644, mtime, &mut f, &mut |_| true)?;
        s.quit();
        Ok(n)
    }

    fn push_text(&self, text: &str, to: &str) -> Result<()> {
        let c = self.adb(Duration::from_secs(180))?;
        let mut s = adbfiles::Sync::open(&c)?;
        s.send(to, 0o100755, 0, &mut text.as_bytes(), &mut |_| true)?;
        s.quit();
        Ok(())
    }

    // -- the printer's logs, read through adb

    fn log_path(&self, name: &str) -> Result<String> {
        self.r.v["logs"][name].as_str().map(str::to_string).ok_or_else(|| anyhow!("the recipe has no log \"{name}\""))
    }

    /// How many whole lines the log has now (0: not there yet).
    fn log_lines(&self, name: &str) -> Result<u64> {
        let p = self.log_path(name)?;
        let out = self.sh(&format!("if [ -f {p} ]; then wc -l < {p}; else echo 0; fi"), Duration::from_secs(30), Duration::from_secs(600))?;
        Ok(out.trim().parse().unwrap_or(0))
    }

    /// Where the printer's logs end now, kept beside the printer (`CURSORS`, by path), so that a
    /// later run - on this printer or one made from its snapshot - reads only what comes after.
    fn keep_cursors(&mut self) {
        let names: Vec<String> = self.r.v["logs"].as_object().into_iter().flatten().map(|(k, _)| k.clone()).collect();
        let Ok(m) = self.m() else { return };
        let file = m.dir.join(CURSORS);
        let mut kept: Value = std::fs::read(&file).ok().and_then(|b| serde_json::from_slice(&b).ok()).unwrap_or_else(|| json!({}));
        for n in names {
            if let (Ok(path), Ok(lines)) = (self.log_path(&n), self.log_lines(&n)) {
                kept[path] = json!(lines);
            }
        }
        let _ = std::fs::write(&file, serde_json::to_vec_pretty(&kept).unwrap_or_default());
    }

    /// At the start of a run: a running printer's logs are read from where they end now; a
    /// switched-off one's from where they ended when a recipe last switched it off (a new
    /// printer's from their start).
    fn first_cursors(&mut self) {
        let names: Vec<String> = self.r.v["logs"].as_object().into_iter().flatten().map(|(k, _)| k.clone()).collect();
        let Ok(m) = self.m() else { return };
        if m.running() {
            for n in names {
                if self.mark(&n).is_err() {
                    self.quiet(&format!("(the {n} log could not be read yet: read from its start)"));
                }
            }
            return;
        }
        let kept: Value = std::fs::read(m.dir.join(CURSORS)).ok().and_then(|b| serde_json::from_slice(&b).ok()).unwrap_or_else(|| json!({}));
        for n in names {
            if let Some(c) = self.log_path(&n).ok().and_then(|p| kept[&p].as_u64()) {
                self.cursors.insert(n, c);
            }
        }
    }

    fn mark(&mut self, name: &str) -> Result<()> {
        let n = self.log_lines(name)?;
        self.cursors.insert(name.to_string(), n);
        Ok(())
    }

    /// The log's lines after the cursor (whole ones); the cursor moves past them.
    fn log_new(&mut self, name: &str) -> Result<Vec<String>> {
        let p = self.log_path(name)?;
        let at = *self.cursors.get(name).unwrap_or(&0);
        let n = self.log_lines(name)?;
        if n < at {
            // begun anew (a log that was cleared): from its start
            self.cursors.insert(name.to_string(), 0);
            return self.log_new(name);
        }
        if n == at {
            return Ok(Vec::new());
        }
        // each line marked, so that the output's trimming loses no empty ones and the count stays true
        let out = self.sh(&format!("tail -n +{} {p} | head -n {} | sed 's/^/|/'", at + 1, n - at), Duration::from_secs(60), Duration::from_secs(60))?;
        let lines: Vec<String> = out.lines().filter_map(|l| l.strip_prefix('|')).map(str::to_string).collect();
        self.cursors.insert(name.to_string(), at + lines.len() as u64);
        Ok(lines)
    }

    /// The cursor `back` lines back (a line that may have come just before the one waited for).
    fn back(&mut self, name: &str, back: &Value) {
        if let (Some(n), Some(c)) = (back.as_u64(), self.cursors.get_mut(name)) {
            *c = c.saturating_sub(n);
        }
    }

    /// Waits for a line of the log matching `re`, from the cursor; the cursor ends after it.
    /// Ok(None): not within `within`.
    fn seek(&mut self, name: &str, re: &regex::Regex, within: Duration) -> Result<Option<String>> {
        let until = Instant::now() + within;
        loop {
            let lines = match self.log_new(name) {
                Ok(l) => l,
                // the board restarting, adb not there for a moment: looked at again
                Err(e) if Instant::now() < until => {
                    self.quiet(&format!("(the log could not be read: {e:#})"));
                    Vec::new()
                }
                Err(e) => return Err(e),
            };
            let total = lines.len() as u64;
            if let Some(k) = lines.iter().position(|l| re.is_match(l)) {
                // the cursor right after the matching line: what follows it is still to be read
                let c = self.cursors.get_mut(name).unwrap();
                *c -= total - (k as u64 + 1);
                return Ok(Some(lines[k].clone()));
            }
            if Instant::now() >= until {
                return Ok(None);
            }
            std::thread::sleep(Duration::from_secs(2));
        }
    }

    // -- the screen

    fn screen_size(&self, step: &Value) -> (f64, f64) {
        let s = if step["screen"].is_array() { &step["screen"] } else if self.r.v["screen"].is_array() { &self.r.v["screen"] } else { &Value::Null };
        if let (Some(w), Some(h)) = (s[0].as_f64(), s[1].as_f64()) {
            return (w, h);
        }
        let m = self.m().map(|m| m.model()).unwrap_or(Value::Null);
        (m["screen"][0].as_f64().unwrap_or(800.0), m["screen"][1].as_f64().unwrap_or(480.0))
    }

    fn pad_qmp(&self) -> Result<qmp::Endpoint> {
        self.m()?.endpoints().find("pad-qmp").ok_or_else(|| anyhow!("the printer's board emulator does not answer (is it running?)"))
    }

    /// A touch at (x, y) of a w x h screen, as the window's touches are sent.
    fn touch(&self, x: f64, y: f64, w: f64, h: f64) -> Result<()> {
        let e = self.pad_qmp()?;
        let mut q = qmp::Qmp::connect(&e, Duration::from_secs(5))?;
        let ax = ((x * 32768.0 / w) as i64).clamp(0, 32767);
        let ay = ((y * 32768.0 / h) as i64).clamp(0, 32767);
        q.cmd("input-send-event", json!({"events": [{"type": "abs", "data": {"axis": "x", "value": ax}}, {"type": "abs", "data": {"axis": "y", "value": ay}}]}))?;
        q.cmd("input-send-event", json!({"events": [{"type": "btn", "data": {"button": "left", "down": true}}]}))?;
        std::thread::sleep(Duration::from_millis(250));
        q.cmd("input-send-event", json!({"events": [{"type": "btn", "data": {"button": "left", "down": false}}]}))?;
        Ok(())
    }

    /// A fingerprint of what the screen shows now (the board emulator's picture, here, at run
    /// time; nothing is kept).
    fn screen_print(&self) -> Result<u64> {
        use std::hash::{Hash, Hasher};
        let e = self.pad_qmp()?;
        let _ = std::fs::remove_file(&self.shot);
        qmp::ask(&e, "screendump", json!({"filename": self.shot.to_string_lossy()}))?;
        let b = std::fs::read(&self.shot).context("the screen's picture")?;
        let _ = std::fs::remove_file(&self.shot);
        let mut h = std::collections::hash_map::DefaultHasher::new();
        b.hash(&mut h);
        Ok(h.finish())
    }

    /// Until the screen has stayed the same for a moment (an animation ended), at most `limit`.
    fn settle(&self, limit: Duration) -> Result<()> {
        let until = Instant::now() + limit;
        let mut last = self.screen_print()?;
        while Instant::now() < until {
            std::thread::sleep(Duration::from_millis(700));
            let now = self.screen_print()?;
            if now == last {
                return Ok(());
            }
            last = now;
        }
        Ok(())
    }

    // -- the steps

    fn step(&mut self, i: usize, n: usize, s: &Value) -> Result<()> {
        let kind = KINDS.iter().find(|k| s.get(**k).is_some()).copied().unwrap_or("?");
        let label = match s["say"].as_str() {
            Some(t) => self.s(&json!(t))?,
            None => format!("{kind} {}", match &s[kind] { Value::String(t) => t.clone(), Value::Bool(_) => String::new(), v => v.to_string() }),
        };
        if let Some(cond) = s.get("if") {
            let c = self.s(cond)?;
            if c.trim().is_empty() || c == "false" || c == "0" || c == "off" {
                self.line(&format!("{}/{n} {label}: skipped (not asked for)", i + 1));
                return Ok(());
            }
        }
        if s["when"].is_object() {
            let w = &s["when"];
            let log = w["log"].as_str().unwrap_or("");
            let re = regex::Regex::new(&self.s(&w["match"])?)?;
            self.back(log, &w["back"]);
            if self.seek(log, &re, dur(&w["within"], 30.0))?.is_none() {
                self.line(&format!("{}/{n} {label}: skipped (the {log} log did not say /{}/)", i + 1, re.as_str()));
                return Ok(());
            }
        }
        self.line(&format!("{}/{n} {label}", i + 1));
        let t = Instant::now();
        let r = self.do_step(kind, s);
        match r {
            Ok(note) => {
                let took = t.elapsed().as_secs_f64();
                let extra = if note.is_empty() { String::new() } else { format!(": {note}") };
                if took >= 2.0 || !extra.is_empty() {
                    self.line(&format!("      ok{extra} ({})", snapshot::say_duration(took)));
                }
                Ok(())
            }
            Err(e) if s["optional"] == true => {
                self.line(&format!("      did not work, and may not: {e:#}"));
                Ok(())
            }
            Err(e) => Err(e.context(format!("step {}/{n} ({label})", i + 1))),
        }
    }

    fn do_step(&mut self, kind: &str, s: &Value) -> Result<String> {
        let v = &s[kind];
        match kind {
            "note" => Ok(String::new()),
            "sleep" => {
                std::thread::sleep(dur(&json!(self.s(v)?), 1.0));
                Ok(String::new())
            }
            "start" => self.start(),
            "stop" => self.stop(),
            "power_cycle" => {
                self.stop()?;
                self.start()
            }
            "wait" => {
                let want: Want = self.s(v)?.parse()?;
                let w = Waiting { timeout: dur(&s["timeout"], 1800.0), grace: dur(&s["grace"], 30.0) };
                let mut seen = Vec::new();
                let o = tools::wait(&self.id, want, w, &mut |x| seen.push(x.line()))?;
                for l in seen {
                    self.quiet(&l);
                }
                match o {
                    Outcome::Reached(x) => Ok(x.line()),
                    Outcome::TimedOut(x) => bail!("not there after {}: {}", snapshot::say_duration(w.timeout.as_secs_f64()), x.line()),
                    Outcome::Failed(why, _) => bail!("{why}"),
                }
            }
            "gcode" => {
                let list: Vec<Value> = match v { Value::Array(a) => a.clone(), x => vec![x.clone()] };
                for g in list {
                    let g = self.s(&g)?;
                    self.quiet(&format!("G-code: {g}"));
                    self.m()?.gcode(&g).with_context(|| format!("G-code {g}"))?;
                }
                Ok(String::new())
            }
            "control" => {
                self.m()?.control(&self.s(v)?)?;
                Ok(String::new())
            }
            "set" => {
                let x = subst_value(v, &self.vars)?;
                self.m()?.set_settings(&x)?;
                Ok(String::new())
            }
            "adb" => self.adb_step(s),
            "adb_bg" => self.adb_bg(s),
            "push" => {
                let from = PathBuf::from(self.s(v)?);
                let to = self.s(&s["to"])?;
                let n = self.push_file(&from, &to)?;
                Ok(format!("{} bytes", n))
            }
            "git" => self.git(s),
            "mark" => {
                let l = self.s(v)?;
                self.mark(&l)?;
                Ok(String::new())
            }
            "wait_log" => {
                let l = self.s(v)?;
                let re = regex::Regex::new(&self.s(&s["match"])?)?;
                let limit = dur(&s["timeout"], 600.0);
                self.back(&l, &s["back"]);
                match self.seek(&l, &re, limit)? {
                    Some(line) => {
                        self.quiet(&line);
                        if let Some(var) = s["capture"].as_str() {
                            let got = re.captures(&line).and_then(|c| c.get(1)).map(|g| g.as_str().to_string()).unwrap_or_else(|| line.trim().to_string());
                            self.vars.insert(var.to_string(), got.clone());
                            return Ok(format!("{var} = {got}"));
                        }
                        Ok(String::new())
                    }
                    None => bail!("the {l} log did not say /{}/ within {}", re.as_str(), snapshot::say_duration(limit.as_secs_f64())),
                }
            }
            "message" => self.message(s),
            "fetch" => self.fetch(s),
            "install_update" => {
                let file = PathBuf::from(self.s(v)?);
                let mut m = self.m()?;
                let lines = std::cell::RefCell::new(Vec::new());
                let r = machine::install_update(&mut m, &file, &|l| lines.borrow_mut().push(l.to_string()));
                for l in lines.into_inner() {
                    // (what the user is told about the file - not the maker's own build - is said here too)
                    if l.starts_with("note: ") { self.line(&format!("      {l}")) } else { self.quiet(&l) }
                }
                r?;
                Ok(format!("firmware {}", text(&m.meta["firmware_version"])))
            }
            "tap" => self.tap(s),
            _ => bail!("unknown step"),
        }
    }

    fn start(&mut self) -> Result<String> {
        let mut m = self.m()?;
        if m.running() {
            return Ok("it was on".into());
        }
        let note = m.start()?;
        if self.o.show {
            show_in_launcher(&self.id);
        }
        // a log's lines are counted afresh: an earlier run's tail is no news
        Ok(note.unwrap_or_default())
    }

    fn stop(&mut self) -> Result<String> {
        let m = self.m()?;
        if !m.running() {
            return Ok("it was off".into());
        }
        // what the printer has written reaches its storage first, as a person waits before pulling the plug
        if crate::adb::port(&m).is_some() {
            self.keep_cursors();
            if let Err(e) = self.sh("sync", Duration::from_secs(60), Duration::from_secs(10)) {
                self.quiet(&format!("(sync: {e:#})"));
            }
        }
        m.stop()?;
        match tools::wait(&self.id, Want::Off, Waiting { timeout: Duration::from_secs(120), grace: Duration::from_secs(1) }, &mut |_| {})? {
            Outcome::Reached(_) => Ok(String::new()),
            _ => bail!("the printer did not switch off"),
        }
    }

    fn adb_step(&mut self, s: &Value) -> Result<String> {
        let cmd = self.s(&s["adb"])?;
        let until = match s["until"].as_str() { Some(u) => Some(regex::Regex::new(&self.s(&json!(u))?)?), None => None };
        let limit = dur(&s["timeout"], if until.is_some() { 1800.0 } else { 600.0 });
        let connect = dur(&s["connect"], 600.0);
        let every = dur(&s["every"], 10.0);
        let deadline = Instant::now() + limit;
        let out = loop {
            let left = deadline.saturating_duration_since(Instant::now()).max(Duration::from_secs(5));
            let r = self.sh(&cmd, left, connect);
            match (&until, r) {
                (None, r) => break r?,
                (Some(re), Ok(out)) if re.is_match(&out) => break out,
                (Some(re), r) => {
                    let last = match r { Ok(o) => o, Err(e) => format!("{e:#}") };
                    if Instant::now() >= deadline {
                        bail!("its output did not say /{}/ within {}; last: {}", re.as_str(), snapshot::say_duration(limit.as_secs_f64()), last.chars().take(300).collect::<String>());
                    }
                    std::thread::sleep(every);
                }
            }
        };
        for l in out.lines().take(200) {
            self.quiet(l);
        }
        if let Some(e) = s["expect"].as_str() {
            let re = regex::Regex::new(&self.s(&json!(e))?)?;
            if !re.is_match(&out) {
                bail!("its output did not say /{}/: {}", re.as_str(), out.chars().take(400).collect::<String>());
            }
        }
        if let Some(var) = s["capture"].as_str() {
            let got = match s["expect"].as_str().and_then(|e| regex::Regex::new(e).ok()).and_then(|re| re.captures(&out).and_then(|c| c.get(1).map(|g| g.as_str().to_string()))) {
                Some(g) => g,
                None => out.trim().to_string(),
            };
            self.vars.insert(var.to_string(), got.clone());
            return Ok(format!("{var} = {}", got.chars().take(120).collect::<String>()));
        }
        Ok(String::new())
    }

    /// A long command (an installer), left running on the printer by itself with its output in
    /// `log` there; followed until it ends. An adb connection that breaks meanwhile (the
    /// installer restarting services) does not stop it.
    fn adb_bg(&mut self, s: &Value) -> Result<String> {
        let cmd = self.s(&s["adb_bg"])?;
        let log = self.s(&s["log"])?;
        if log.is_empty() || log.contains(char::is_whitespace) {
            bail!("adb_bg needs \"log\": a file on the printer for its output");
        }
        let limit = dur(&s["timeout"], 3600.0);
        let script = format!("/tmp/scribbler-recipe-{}.sh", std::process::id());
        self.push_text(&format!("#!/bin/sh\n# scribbler recipe {}: the command of one step, left running by itself\ncd /\n(\n{cmd}\n) > {log} 2>&1\necho \"SCRIBBLER-RECIPE-EXIT=$?\" >> {log}\n", self.r.id), &script)?;
        self.sh(&format!("rm -f {log}; nohup sh {script} > /dev/null 2>&1 & echo started"), Duration::from_secs(60), Duration::from_secs(60))?;
        let (deadline, mut at, mut tail): (Instant, u64, Vec<String>) = (Instant::now() + limit, 0, Vec::new());
        let mut said = Instant::now();
        let mut fails = 0;
        loop {
            std::thread::sleep(Duration::from_secs(10));
            // only whole lines, each marked (the output is trimmed: empty lines would be lost)
            let r = self.sh(&format!("if [ -f {log} ]; then n=$(wc -l < {log}); if [ $n -gt {at} ]; then tail -n +{} {log} | head -n $((n - {at})) | sed 's/^/|/'; fi; fi", at + 1),
                            Duration::from_secs(60), Duration::from_secs(120));
            match r {
                Ok(out) => {
                    fails = 0;
                    let lines: Vec<&str> = out.lines().filter_map(|l| l.strip_prefix('|')).collect();
                    for l in &lines {
                        if let Some(code) = l.strip_prefix("SCRIBBLER-RECIPE-EXIT=") {
                            let code: i32 = code.trim().parse().unwrap_or(-1);
                            let _ = self.sh(&format!("rm -f {script}"), Duration::from_secs(30), Duration::from_secs(30));
                            if code != 0 {
                                bail!("it ended with status {code}; its last lines (all in {log} on the printer):\n{}", tail.join("\n"));
                            }
                            return Ok(format!("ended well, its output in {log} on the printer"));
                        }
                        self.quiet(l);
                        tail.push(l.to_string());
                        if tail.len() > 25 {
                            tail.remove(0);
                        }
                    }
                    at += lines.len() as u64;
                    if said.elapsed() > Duration::from_secs(60) && !self.o.verbose {
                        if let Some(l) = tail.last().cloned() {
                            self.line(&format!("      ... {}", l.chars().take(150).collect::<String>()));
                        }
                        said = Instant::now();
                    }
                }
                Err(e) => {
                    fails += 1;
                    self.quiet(&format!("(its log could not be read: {e:#})"));
                    if fails > 60 {
                        bail!("its log could not be read for 10 minutes: {e:#}");
                    }
                }
            }
            if Instant::now() >= deadline {
                bail!("it had not ended after {}; its last lines:\n{}", snapshot::say_duration(limit.as_secs_f64()), tail.join("\n"));
            }
        }
    }

    /// A git repository on the printer at `to`: cloned (or, where one is, fetched) from a URL
    /// the printer reaches, or from a bundle file of this computer (`git bundle create`), put
    /// on the printer first; then `ref` checked out. `origin`: the URL to name as its origin
    /// when it came from a bundle (so that its updates come from there).
    fn git(&mut self, s: &Value) -> Result<String> {
        let repo = self.s(&s["git"])?;
        let to = self.s(&s["to"])?;
        let gref = self.s(&s["ref"])?;
        let origin = self.s(&s["origin"])?;
        if to.is_empty() || to.contains(char::is_whitespace) || gref.contains(char::is_whitespace) || repo.contains(char::is_whitespace) {
            bail!("git: \"to\" (a folder), \"ref\" and the repository without spaces");
        }
        let limit = dur(&s["timeout"], 1200.0);
        let local = Path::new(&repo);
        let src = if local.is_file() {
            let at = "/usr/data/scribbler-recipe.bundle";
            let n = self.push_file(local, at)?;
            self.quiet(&format!("bundle {} ({n} bytes) put on the printer as {at}", local.display()));
            at.to_string()
        } else if local.is_dir() {
            bail!("git: {repo} is a folder; make a bundle of it (git -C {repo} bundle create FILE BRANCH) and give the file");
        } else {
            repo.clone()
        };
        let branch = if gref.is_empty() { String::new() } else { gref.clone() };
        let mut cmd = format!("if [ -d {to}/.git ]; then cd {to} && git fetch {src} {b} && git checkout -B {name} FETCH_HEAD; else git clone {src} {to} && cd {to}{co}; fi",
            b = if branch.is_empty() { "HEAD".to_string() } else { branch.clone() },
            name = if branch.is_empty() { "main".to_string() } else { branch.rsplit('/').next().unwrap_or(&branch).to_string() },
            co = if branch.is_empty() { String::new() } else { format!(" && git checkout {branch}") });
        if src != repo || !origin.is_empty() {
            let o = if origin.is_empty() { repo.clone() } else { origin.clone() };
            if !Path::new(&o).exists() {
                cmd += &format!(" && git remote set-url origin {o}");
            }
        }
        if src != repo {
            cmd += &format!(" && rm -f {src}");
        }
        cmd += " && git log --oneline -1 | cat";
        let out = self.sh(&cmd, limit, Duration::from_secs(600))?;
        let last = out.lines().last().unwrap_or("").trim().to_string();
        for l in out.lines() {
            self.quiet(l);
        }
        if let Some(var) = s["capture"].as_str() {
            self.vars.insert(var.to_string(), last.split_whitespace().next().unwrap_or("").to_string());
        }
        Ok(format!("{to} at {last}"))
    }

    /// A file from an https address, kept only if it has the SHA-256 the recipe names (a copy
    /// fetched before is used as it is); its path on this computer becomes `capture`. "local":
    /// a file of this computer taken in its place, as it is (another build, given by the user).
    /// Downloads are kept in their own folder, apart from the models' own firmware, so that no
    /// model's file pattern finds them.
    fn fetch(&mut self, s: &Value) -> Result<String> {
        let var = s["capture"].as_str().unwrap_or("file").to_string();
        let local = self.s(&s["local"])?;
        if !local.trim().is_empty() {
            let p = PathBuf::from(local.trim());
            if !p.is_file() {
                bail!("no such file: {}", p.display());
            }
            self.vars.insert(var.clone(), p.to_string_lossy().to_string());
            return Ok(format!("{var} = {} (a file of this computer, taken as it is)", p.display()));
        }
        let (url, file, sha) = (self.s(&s["fetch"])?, self.s(&s["file"])?, self.s(&s["sha256"])?);
        // (its progress as it comes; the outcome is the step's line in the log)
        let say = self.say;
        let p = crate::firmware::fetch_checked(&url, &file, s["size"].as_u64().unwrap_or(0), &sha, None, &fetch_dir(), &|l| say(&format!("      {l}")))?;
        self.vars.insert(var.clone(), p.to_string_lossy().to_string());
        Ok(format!("{var} = {} (SHA-256 as the recipe names it)", p.display()))
    }

    fn message(&mut self, s: &Value) -> Result<String> {
        let re = regex::Regex::new(&self.s(&s["message"])?)?;
        let limit = dur(&s["timeout"], 600.0);
        let deadline = Instant::now() + limit;
        let m = self.m()?;
        // what Klipper said before this step is no news
        let mut since = tools::klipper_messages(&m, 0.0).ok().and_then(|v| v["messages"].as_array().and_then(|a| a.iter().filter_map(|x| x["time"].as_f64()).reduce(f64::max))).unwrap_or(0.0);
        loop {
            if let Ok(v) = tools::klipper_messages(&self.m()?, since) {
                for x in v["messages"].as_array().into_iter().flatten() {
                    since = since.max(x["time"].as_f64().unwrap_or(since));
                    let t = x["message"].as_str().unwrap_or("");
                    if re.is_match(t) {
                        return Ok(t.chars().take(150).collect());
                    }
                }
            }
            if Instant::now() >= deadline {
                bail!("Klipper did not say /{}/ within {}", re.as_str(), snapshot::say_duration(limit.as_secs_f64()));
            }
            std::thread::sleep(Duration::from_secs(2));
        }
    }

    /// A touch, then what must follow it: a line in a log ("expect": {"log", "match"}), or the
    /// screen's picture changing ("expect": "change"); touched again when nothing followed
    /// within "within" (a page that was still loading), "tries" times in all.
    fn tap(&mut self, s: &Value) -> Result<String> {
        let at = &s["tap"];
        let (x, y) = (at[0].as_f64().ok_or_else(|| anyhow!("tap: [x, y]"))?, at[1].as_f64().ok_or_else(|| anyhow!("tap: [x, y]"))?);
        let (w, h) = self.screen_size(s);
        let tries = s["tries"].as_u64().unwrap_or(3).max(1);
        let within = dur(&s["within"], 15.0);
        let expect = &s["expect"];
        let log = expect["log"].as_str().map(str::to_string);
        let re = match expect["match"].as_str() { Some(m) => Some(regex::Regex::new(&self.s(&json!(m))?)?), None => None };
        let change = expect == "change";
        if let Some(l) = &log {
            if !self.cursors.contains_key(l) {
                self.mark(l)?;
            }
            // only what this touch brings: the log read up to now
            self.log_new(l)?;
        }
        for k in 1..=tries {
            let before = if change { Some(self.screen_print()?) } else { None };
            self.touch(x, y, w, h)?;
            let ok = match (&log, &re, before) {
                (Some(l), Some(re), _) => self.seek(&l.clone(), re, within)?.map(|line| { self.quiet(&line); true }).unwrap_or(false),
                (_, _, Some(b)) => {
                    let until = Instant::now() + within;
                    let mut changed = false;
                    while Instant::now() < until {
                        std::thread::sleep(Duration::from_millis(500));
                        if self.screen_print()? != b {
                            changed = true;
                            break;
                        }
                    }
                    changed
                }
                _ => true,
            };
            if ok {
                if change || s["settle"].is_string() {
                    self.settle(dur(&s["settle"], 3.0))?;
                }
                return Ok(if k > 1 { format!("touched {k} times") } else { String::new() });
            }
            self.quiet(&format!("nothing followed touch {k} at ({x}, {y})"));
        }
        match (&log, &re) {
            (Some(l), Some(re)) => bail!("touched {tries} times at ({x}, {y}); the {l} log did not say /{}/", re.as_str()),
            _ => bail!("touched {tries} times at ({x}, {y}); the screen did not change"),
        }
    }
}

/// What a run did.
pub struct Done {
    pub took: Duration,
    pub vars: HashMap<String, String>,
    pub log: Option<PathBuf>,
}

/// Runs a recipe's steps on a printer that exists (it may be off or on).
pub fn run_on(id: &str, r: &Recipe, o: &Options, say: &dyn Fn(&str)) -> Result<Done> {
    let mut m = Machine::open(id)?;
    let model = m.meta["model"].as_str().unwrap_or("").to_string();
    if !r.models().contains(&model) {
        bail!("the recipe {} is for {}, not for this printer's model ({model})", r.id, r.models().join(", "));
    }
    let fw = m.meta["firmware"].as_str().unwrap_or("").to_string();
    if let Some(globs) = r.v["firmware"].as_array() {
        if !globs.iter().filter_map(Value::as_str).any(|g| glob(g, &fw)) {
            say(&format!("note: the recipe was written for firmware {}; this printer has {fw}", globs.iter().filter_map(Value::as_str).collect::<Vec<_>>().join(", ")));
        }
    }
    let mut vars: HashMap<String, String> = HashMap::new();
    for (k, p) in r.v["params"].as_object().into_iter().flatten() {
        vars.insert(k.clone(), text(&p["default"]));
    }
    for (k, v) in &o.params {
        if !r.v["params"][k].is_object() {
            bail!("the recipe {} has no parameter \"{k}\" ({})", r.id, r.v["params"].as_object().map(|p| p.keys().cloned().collect::<Vec<_>>().join(", ")).unwrap_or_default());
        }
        vars.insert(k.clone(), text(v));
    }
    vars.insert("id".into(), id.to_string());
    vars.insert("name".into(), m.name());
    vars.insert("model".into(), model.clone());
    // the settings the recipe needs, from the printer's next start
    let mut settings = subst_value(&r.v["settings"], &vars)?;
    if let Some(sp) = r.v["speedups"].as_object() {
        for (k, v) in sp {
            settings[k] = v.clone();
        }
    }
    if settings.as_object().is_some_and(|s| !s.is_empty()) {
        if m.running() && settings.as_object().unwrap().iter().any(|(k, v)| m.meta["settings"][k] != *v) {
            say("note: the recipe's settings are taken from the printer's next start");
        }
        m.set_settings(&settings)?;
    }
    std::fs::create_dir_all(logs_dir())?;
    let stamp = snapshot::date(std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map(|d| d.as_secs_f64()).unwrap_or(0.0))
        .replace([' ', ':'], "-").trim_end_matches("-UTC").to_string();
    let log_path = logs_dir().join(format!("{stamp}-{}-{id}.log", r.id));
    let log = std::fs::File::create(&log_path).ok();
    let mut run = Run {
        id: id.to_string(), r, vars, cursors: HashMap::new(), began: Instant::now(), log, say,
        o: o.clone(), shot: std::env::temp_dir().join(format!("scribbler-recipe-{}.ppm", std::process::id())),
    };
    run.line(&format!("recipe {} ({}) on {id}; its log: {}", r.id, r.title(), log_path.display()));
    run.first_cursors();
    let steps = r.v["steps"].as_array().cloned().unwrap_or_default();
    for (i, s) in steps.iter().enumerate() {
        if let Err(e) = run.step(i, steps.len(), s) {
            run.line(&format!("FAILED: {e:#}"));
            return Err(e);
        }
    }
    let took = run.began.elapsed();
    run.line(&format!("recipe {} done in {}", r.id, snapshot::say_duration(took.as_secs_f64())));
    Ok(Done { took, vars: run.vars, log: Some(log_path) })
}

// ---- golden printers

/// How a golden printer is made.
#[derive(Default, Clone)]
pub struct Make {
    pub recipe: String,
    pub model: Option<String>,
    /// the snapshot's name, in place of the recipe's
    pub name: Option<String>,
    /// one of that name is there: put this one in its place
    pub replace: bool,
    /// keep the printer it was made on (else deleted once the snapshot is taken)
    pub keep: bool,
    /// the recipe a recipe starts from has no golden printer yet: make that first
    pub with_base: bool,
    pub adbd: Option<PathBuf>,
    pub run: Options,
}

/// Makes a golden printer: a new printer (or one from the recipe's base snapshot), the recipe
/// run on it, a snapshot taken, the printer deleted. The snapshot's snapshot.json.
pub fn make(o: &Make, say: &dyn Fn(&str)) -> Result<Value> {
    let r = find(&o.recipe)?;
    let models = r.models();
    let model = match &o.model {
        Some(m) if models.contains(m) => m.clone(),
        Some(m) => bail!("the recipe {} is for {}, not {m}", r.id, models.join(", ")),
        None if models.len() == 1 => models[0].clone(),
        None => bail!("the recipe {} is for several models ({}): say which with --model", r.id, models.join(", ")),
    };
    let snap = o.name.clone().unwrap_or_else(|| r.snapshot_name(&model));
    if !snapshot::valid_name(&snap) {
        bail!("{snap}: not a snapshot's name");
    }
    if snapshot::Snapshot::open(&snap).is_ok() && !o.replace {
        bail!("there is a golden printer {snap} already (scribbler snapshots); --replace puts the new one in its place");
    }
    let began = Instant::now();
    let tag = format!("{:x}", std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map(|d| d.as_secs()).unwrap_or(0) % 0x10000);
    let printer_name = format!("recipe {} {tag}", r.id);
    // what it starts from: a new printer, or the golden printer of the recipe before it
    let f = &r.v["from"];
    let (id, base_took) = if let Some(opts) = f["new"].as_object() {
        let mut opts = Value::Object(opts.clone());
        if opts["adb"] == true {
            opts["adb"] = json!(find_adbd(&model, o.adbd.as_deref())?.to_string_lossy());
        }
        if opts["shell"] == true {
            opts["shell"] = json!("on");
        }
        say(&format!("a new {model} printer \"{printer_name}\" from its firmware"));
        let id = machine::create_with(&printer_name, &model, None, &opts, &|l| say(&format!("  {l}")))?;
        (id, 0.0)
    } else {
        let base = match (f["recipe"].as_str(), f["snapshot"].as_str()) {
            (Some(b), _) => find(b)?.snapshot_name(&model),
            (_, Some(s)) => s.replace("${model}", &model),
            _ => bail!("the recipe says nothing it starts from"),
        };
        if snapshot::Snapshot::open(&base).is_err() {
            match f["recipe"].as_str() {
                Some(b) if o.with_base => {
                    say(&format!("the golden printer {base} it starts from is not there: made first (recipe {b})"));
                    let mut first = o.clone();
                    first.recipe = b.to_string();
                    first.model = Some(model.clone());
                    first.name = None;
                    first.replace = false;
                    first.keep = false;
                    make(&first, say)?;
                }
                Some(b) => bail!("it starts from the golden printer {base}, which is not there: scribbler golden make {b}{} first (or --with-base)",
                                 if r.models().len() > 1 { format!(" --model {model}") } else { String::new() }),
                None => bail!("it starts from the snapshot {base}, which is not there"),
            }
        }
        let took = snapshot::Snapshot::open(&base)?.meta["took_s"].as_f64().unwrap_or(0.0);
        say(&format!("a printer \"{printer_name}\" from the golden printer {base}"));
        let id = snapshot::create_from(&printer_name, &base, &json!({}), &|l| say(&format!("  {l}")))?;
        (id, took)
    };
    let result = (|| -> Result<Value> {
        let done = run_on(&id, &r, &o.run, say)?;
        let mut m = Machine::open(&id)?;
        if m.running() {
            say("switching it off for the snapshot");
            let mut stop = Run {
                id: id.clone(), r: &r, vars: HashMap::new(), cursors: HashMap::new(), began: Instant::now(), log: None, say,
                o: o.run.clone(), shot: PathBuf::new(),
            };
            stop.stop()?;
            m = Machine::open(&id)?;
        }
        // the speed-ups were for making it: a printer made from it starts without them
        let mut off = json!({});
        for k in r.v["speedups"].as_object().into_iter().flatten().map(|(k, _)| k) {
            off[k] = Value::Null;
        }
        if off.as_object().is_some_and(|x| !x.is_empty()) {
            m.set_settings(&off)?;
        }
        let mut vars = done.vars.clone();
        vars.insert("took".into(), snapshot::say_duration(done.took.as_secs_f64()));
        let note = subst(r.v["result"]["note"].as_str().unwrap_or(""), &vars)?;
        let note = format!("{note} Made by recipe {} (scribbler golden make {}).", r.id, r.id);
        let speedups = match r.v["speedups"].as_object() {
            Some(s) if !s.is_empty() => s.iter().map(|(k, v)| format!("{k}={}", text(v))).collect::<Vec<_>>().join(", ") + " while it was made (off in it)",
            _ => "none".into(),
        };
        if o.replace && snapshot::Snapshot::open(&snap).is_ok() {
            snapshot::delete(&snap)?;
        }
        let meta = snapshot::take(&m, &snap, &Taking { note: Some(note), took: Some(base_took + began.elapsed().as_secs_f64()), speedups: Some(speedups) }, &|l| say(&format!("  {l}")))?;
        Ok(meta)
    })();
    match result {
        Ok(meta) => {
            if o.keep {
                say(&format!("the printer it was made on is kept: {id}"));
            } else if let Ok(m) = Machine::open(&id) {
                m.delete()?;
                say(&format!("the printer it was made on ({id}) is deleted"));
            }
            say(&format!("golden printer {snap} made in {} (from a new printer: {})", snapshot::say_duration(began.elapsed().as_secs_f64()),
                         snapshot::say_duration(base_took + began.elapsed().as_secs_f64())));
            Ok(meta)
        }
        Err(e) => {
            if let Ok(m) = Machine::open(&id) {
                if m.running() {
                    let _ = m.stop();
                }
            }
            Err(e.context(format!("the printer it was being made on is kept, switched off, to be looked at: {id} (scribbler delete {id})")))
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn shipped_recipes_are_valid() {
        for (name, text) in SHIPPED {
            let v: Value = serde_json::from_str(text).unwrap_or_else(|e| panic!("{name}: {e}"));
            validate(&v).unwrap_or_else(|e| panic!("{name}: {e:#}"));
            assert_eq!(format!("{}.json", v["id"].as_str().unwrap()), *name);
            // a recipe it starts from is shipped too, for the same models
            if let Some(b) = v["from"]["recipe"].as_str() {
                let base: Value = SHIPPED.iter().find(|(n, _)| *n == format!("{b}.json")).map(|(_, t)| serde_json::from_str(t).unwrap()).unwrap_or_else(|| panic!("{name}: no recipe {b}"));
                for m in v["models"].as_array().unwrap() {
                    assert!(base["models"].as_array().unwrap().contains(m), "{name}: {b} is not for {m}");
                }
            }
            // every ${name} is a parameter or a built-in (or captured by a step before it)
            let mut known: Vec<String> = ["id", "name", "model", "took"].iter().map(|s| s.to_string()).collect();
            known.extend(v["params"].as_object().into_iter().flatten().map(|(k, _)| k.clone()));
            for s in v["steps"].as_array().unwrap() {
                let t = s.to_string();
                for part in t.split("${").skip(1) {
                    let n = part.split('}').next().unwrap();
                    assert!(known.iter().any(|k| k == n), "{name}: ${{{n}}} in {t}");
                }
                if let Some(c) = s["capture"].as_str() {
                    known.push(c.to_string());
                }
            }
            for part in v["result"]["note"].as_str().unwrap_or("").split("${").skip(1) {
                let n = part.split('}').next().unwrap();
                assert!(known.iter().any(|k| k == n), "{name}: ${{{n}}} in the note");
            }
        }
    }

    #[test]
    fn substitution_and_globs() {
        let mut v = HashMap::new();
        v.insert("ref".to_string(), "main".to_string());
        assert_eq!(subst("git checkout ${ref}; ${ref}", &v).unwrap(), "git checkout main; main");
        assert!(subst("${nope}", &v).is_err());
        assert!(subst("${ref", &v).is_err());
        assert!(glob("CR4CU220812S11_*1.3.3.5*", "CR4CU220812S11_1.3.3.5.ingenic"));
        assert!(glob("*", "x"));
        assert!(!glob("*1.3.3.46*", "CR4CU220812S11_1.3.3.5.ingenic"));
        assert!(glob("a*b*c", "aXXbYYc") && !glob("a*b*c", "aXXcYYb"));
    }

    #[test]
    fn bad_recipes_are_refused() {
        let good = json!({"id": "x", "models": ["k1c"], "from": {"new": {}}, "steps": [{"start": true}], "result": {"snapshot": "x"}});
        validate(&good).unwrap();
        let mut b = good.clone();
        b["steps"] = json!([{"start": true, "stop": true}]);
        assert!(validate(&b).is_err());
        let mut b = good.clone();
        b["steps"] = json!([{"tap": [1, 2], "expect": {"log": "screen", "match": "x"}}]);
        assert!(validate(&b).is_err(), "a log not in \"logs\"");
        let mut b = good.clone();
        b["steps"] = json!([{"wait": "readyish"}]);
        assert!(validate(&b).is_err());
        let mut b = good.clone();
        b["models"] = json!(["no-such-printer"]);
        assert!(validate(&b).is_err());
        let mut b = good.clone();
        b["bogus"] = json!(1);
        assert!(validate(&b).is_err());
        // a fetch: only over https and only pinned by its hash and size
        let fetch = json!({"fetch": "https://example.invalid/a.bin", "file": "a.bin", "size": 3, "capture": "update",
                           "sha256": "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"});
        let with = |f: Value| { let mut b = good.clone(); b["steps"] = json!([f, {"install_update": "${update}"}]); b };
        validate(&with(fetch.clone())).unwrap();
        for (k, v) in [("fetch", json!("http://example.invalid/a.bin")), ("sha256", json!("ba78")), ("sha256", Value::Null), ("size", Value::Null), ("file", json!("")), ("capture", Value::Null)] {
            let mut f = fetch.clone();
            f[k] = v;
            assert!(validate(&with(f)).is_err(), "{k}");
        }
    }
}
