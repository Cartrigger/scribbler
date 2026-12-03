//! Snapshots of printers, and printers made from them ("golden printers"). A snapshot is a copy
//! of a switched-off printer's directory - its disk, the chips' and units' flash and state, its
//! configuration and firmware copies, its settings - with what it is: when it was taken, of
//! which model, a note, and how long the state took to reach (what every printer made from it
//! saves). They are kept in the work directory's "snapshots", one directory each:
//! NAME/snapshot.json and NAME/printer/ (the printer's files). The catalogue's "kind" says what
//! a snapshot holds: "disk" (this: the printer's storage, switched off); a later "live" kind
//! (every emulator's state and the shared clock, resumed where it was) adds its files beside
//! printer/ under the same name, listed and used by the same commands.
//!
//! The copies are copy-on-write where the file system can (btrfs and XFS on Linux, APFS on
//! macOS): a snapshot, and a printer made from one, then take no room until they change. Elsewhere
//! they are plain copies, leaving holes where an image is all zeroes.

use crate::machine::{self, Machine};
use crate::paths;
use anyhow::{anyhow, bail, Context, Result};
use serde_json::{json, Value};
use std::io::{Read, Seek, SeekFrom, Write};
use std::path::{Path, PathBuf};
use std::time::{Duration, SystemTime, UNIX_EPOCH};

/// What a snapshot holds (`snapshot.json`'s "kind").
pub const KIND_DISK: &str = "disk";

/// The printer's files in a snapshot's directory.
const FILES: &str = "printer";
const META: &str = "snapshot.json";

/// Where the snapshots are: beside the printers.
pub fn root() -> PathBuf {
    paths::work().join("snapshots")
}

/// A snapshot's name: lower-case letters, digits, '-', '_' and '.', not starting with '.'.
pub fn valid_name(name: &str) -> bool {
    !name.is_empty() && name.len() <= 80 && !name.starts_with('.') && name.chars().all(|c| c.is_ascii_lowercase() || c.is_ascii_digit() || "-_.".contains(c))
}

fn now() -> f64 {
    SystemTime::now().duration_since(UNIX_EPOCH).map(|d| d.as_secs_f64()).unwrap_or(0.0)
}

/// A moment as "2026-12-01 22:48 UTC".
pub fn date(unix: f64) -> String {
    let secs = unix.max(0.0) as i64;
    let (days, rest) = (secs.div_euclid(86400), secs.rem_euclid(86400));
    // the civil date of a day count (H. Hinnant's algorithm)
    let z = days + 719_468;
    let era = z.div_euclid(146_097);
    let doe = z - era * 146_097;
    let yoe = (doe - doe / 1460 + doe / 36524 - doe / 146_096) / 365;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let d = doy - (153 * mp + 2) / 5 + 1;
    let m = if mp < 10 { mp + 3 } else { mp - 9 };
    let y = yoe + era * 400 + if m <= 2 { 1 } else { 0 };
    format!("{y:04}-{m:02}-{d:02} {:02}:{:02} UTC", rest / 3600, rest % 3600 / 60)
}

/// A duration as people write it: "40m", "1h30m", "90s", "2h", "600" (seconds).
pub fn parse_duration(s: &str) -> Option<f64> {
    let s = s.trim();
    if let Ok(n) = s.parse::<f64>() {
        return (n >= 0.0).then_some(n);
    }
    let (mut total, mut num) = (0.0, String::new());
    for c in s.chars() {
        if c.is_ascii_digit() || c == '.' {
            num.push(c);
            continue;
        }
        let n: f64 = num.parse().ok()?;
        num.clear();
        total += n * match c {
            'h' => 3600.0,
            'm' => 60.0,
            's' => 1.0,
            _ => return None,
        };
    }
    num.is_empty().then_some(total)
}

/// "1h 05m", "12m 30s", "45s".
pub fn say_duration(secs: f64) -> String {
    let s = secs.round() as u64;
    match (s / 3600, s % 3600 / 60, s % 60) {
        (0, 0, s) => format!("{s}s"),
        (0, m, s) => format!("{m}m {s:02}s"),
        (h, m, _) => format!("{h}h {m:02}m"),
    }
}

// ---- copying, copy-on-write where the file system can

/// What is not copied out of a printer's directory: what a run leaves (its run directory and
/// the note of who owns it, the start's log) and the terminals' locks.
fn left_out(name: &str) -> bool {
    matches!(name, "run" | "run.owner" | "launch.log" | "machine.json.new" | META) || name.ends_with(".hold") || name.ends_with(".holder")
}

#[cfg(target_os = "linux")]
fn reflink(from: &Path, to: &Path) -> bool {
    use std::os::unix::io::AsRawFd;
    // FICLONE: _IOW(0x94, 9, int), as the architectures of a desktop encode it
    #[cfg(any(target_arch = "mips", target_arch = "mips64", target_arch = "powerpc", target_arch = "powerpc64", target_arch = "sparc64"))]
    const FICLONE: u64 = 0x8004_9409;
    #[cfg(not(any(target_arch = "mips", target_arch = "mips64", target_arch = "powerpc", target_arch = "powerpc64", target_arch = "sparc64")))]
    const FICLONE: u64 = 0x4004_9409;
    let (Ok(src), Ok(dst)) = (std::fs::File::open(from), std::fs::File::create(to)) else { return false };
    let ok = unsafe { libc::ioctl(dst.as_raw_fd(), FICLONE as _, src.as_raw_fd()) } == 0;
    if !ok {
        drop(dst);
        let _ = std::fs::remove_file(to);
    }
    ok
}

#[cfg(target_os = "macos")]
fn reflink(from: &Path, to: &Path) -> bool {
    use std::ffi::CString;
    use std::os::unix::ffi::OsStrExt;
    let (Ok(a), Ok(b)) = (CString::new(from.as_os_str().as_bytes()), CString::new(to.as_os_str().as_bytes())) else { return false };
    let _ = std::fs::remove_file(to);
    unsafe { libc::clonefile(a.as_ptr(), b.as_ptr(), 0) == 0 }
}

#[cfg(not(any(target_os = "linux", target_os = "macos")))]
fn reflink(_from: &Path, _to: &Path) -> bool {
    false
}

/// Copies a large file, leaving holes where it is all zeroes.
fn copy_sparse(from: &Path, to: &Path) -> Result<()> {
    let mut src = std::fs::File::open(from)?;
    let len = src.metadata()?.len();
    let mut dst = std::fs::File::create(to)?;
    crate::disk::make_sparse(&dst);
    dst.set_len(len)?;
    let mut buf = vec![0u8; 1 << 20];
    let mut at = 0u64;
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
    }
    dst.flush()?;
    Ok(())
}

/// How the files went: copy-on-write or copied, and their bytes.
#[derive(Default, Debug)]
pub struct Copied {
    pub cloned: u64,
    pub copied: u64,
    pub bytes: u64,
}

impl Copied {
    fn how(&self) -> &'static str {
        match (self.cloned > 0, self.copied > 0) {
            (true, false) => "copy-on-write",
            (true, true) => "partly copy-on-write",
            _ => "copied",
        }
    }
}

fn copy_file(from: &Path, to: &Path, c: &mut Copied) -> Result<()> {
    let len = std::fs::metadata(from)?.len();
    c.bytes += len;
    if reflink(from, to) {
        c.cloned += 1;
        return Ok(());
    }
    c.copied += 1;
    if len >= 16 << 20 {
        copy_sparse(from, to)
    } else {
        std::fs::copy(from, to).map(drop).map_err(Into::into)
    }
    .with_context(|| format!("copying {}", from.display()))
}

/// A printer's directory, or a snapshot's files, into `to` (made), without what `left_out`.
fn copy_tree(from: &Path, to: &Path, top: bool, c: &mut Copied, say: &dyn Fn(&str)) -> Result<()> {
    std::fs::create_dir_all(to)?;
    let mut entries: Vec<_> = std::fs::read_dir(from).with_context(|| format!("reading {}", from.display()))?.collect::<std::io::Result<_>>()?;
    entries.sort_by_key(|e| e.file_name());
    for e in entries {
        let name = e.file_name().to_string_lossy().to_string();
        if top && left_out(&name) {
            continue;
        }
        let t = e.file_type()?;
        if t.is_dir() {
            copy_tree(&e.path(), &to.join(&name), false, c, say)?;
        } else if t.is_file() {
            if e.metadata()?.len() >= 1 << 30 {
                say(&format!("copying {name}"));
            }
            copy_file(&e.path(), &to.join(&name), c)?;
        }
        // (links: a printer's directory has none)
    }
    Ok(())
}

// ---- the catalogue

/// One snapshot: its directory and what snapshot.json says.
pub struct Snapshot {
    pub name: String,
    pub dir: PathBuf,
    pub meta: Value,
}

impl Snapshot {
    pub fn open(name: &str) -> Result<Snapshot> {
        if !valid_name(name) {
            bail!("no such snapshot: {name}");
        }
        let dir = root().join(name);
        let meta: Value = serde_json::from_slice(&std::fs::read(dir.join(META)).map_err(|_| anyhow!("no such snapshot: {name} (scribbler snapshots)"))?)?;
        Ok(Snapshot { name: name.to_string(), dir, meta })
    }

    /// The printer's files.
    pub fn files(&self) -> PathBuf {
        self.dir.join(FILES)
    }

    /// The printer's machine.json as it was taken.
    pub fn machine(&self) -> Result<Value> {
        Ok(serde_json::from_slice(&std::fs::read(self.files().join("machine.json")).context("the snapshot has no machine.json")?)?)
    }

    fn save(&self) -> Result<()> {
        let tmp = self.dir.join(format!("{META}.new"));
        std::fs::write(&tmp, serde_json::to_vec_pretty(&self.meta)?)?;
        std::fs::rename(tmp, self.dir.join(META))?;
        Ok(())
    }
}

/// The catalogue, by name: each snapshot's snapshot.json.
pub fn list() -> Vec<Value> {
    let mut names: Vec<String> = std::fs::read_dir(root()).into_iter().flatten().flatten().map(|e| e.file_name().to_string_lossy().to_string()).collect();
    names.sort();
    names.iter().filter_map(|n| Snapshot::open(n).ok()).map(|s| s.meta).collect()
}

/// What a snapshot is told when it is taken.
#[derive(Default, Clone)]
pub struct Taking {
    pub note: Option<String>,
    /// How long the state took to reach from a new printer, s (what each printer made from it saves).
    pub took: Option<f64>,
    /// What speed-ups were on while it was made, in words ("fast heating").
    pub speedups: Option<String>,
}

/// Takes a snapshot of a printer, which must be off.
pub fn take(m: &Machine, name: &str, t: &Taking, say: &dyn Fn(&str)) -> Result<Value> {
    if m.running() {
        bail!("Switch the printer off first: a snapshot is taken of a printer that is off (scribbler stop {}).", m.id);
    }
    if !crate::runner::wait_gone(&m.dir, Duration::from_secs(10)) {
        bail!("The printer's run has not ended yet; try again in a moment.");
    }
    let from = json!({"printer": m.id, "name": m.name()});
    store(&m.dir, name, t, from, say)
}

/// Takes a snapshot of a printer's directory kept elsewhere (a copy made by hand of a switched-off
/// printer: disk.img, machine.json, ...). The directory is only read.
pub fn import(dir: &Path, name: &str, t: &Taking, say: &dyn Fn(&str)) -> Result<Value> {
    if !dir.join("machine.json").is_file() {
        bail!("{} is not a printer's directory (it has no machine.json)", dir.display());
    }
    if paths::machines().join(dir.file_name().unwrap_or_default()).canonicalize().ok() == dir.canonicalize().ok() {
        if let Ok(m) = Machine::open(&dir.file_name().unwrap_or_default().to_string_lossy()) {
            return take(&m, name, t, say);
        }
    }
    let from = json!({"folder": dir.file_name().unwrap_or_default().to_string_lossy()});
    store(dir, name, t, from, say)
}

fn store(src: &Path, name: &str, t: &Taking, from: Value, say: &dyn Fn(&str)) -> Result<Value> {
    if !valid_name(name) {
        bail!("a snapshot's name: lower-case letters, digits, '-', '_' and '.' (e.g. k1c-stock-selfchecked)");
    }
    let dir = root().join(name);
    if dir.exists() {
        bail!("there is a snapshot \"{name}\" already (scribbler snapshot-delete {name})");
    }
    let machine: Value = serde_json::from_slice(&std::fs::read(src.join("machine.json"))?).context("its machine.json")?;
    std::fs::create_dir_all(root())?;
    let partial = root().join(format!(".{name}.partial"));
    let _ = std::fs::remove_dir_all(&partial);
    let mut c = Copied::default();
    let made = (|| -> Result<Value> {
        copy_tree(src, &partial.join(FILES), true, &mut c, say)?;
        let model_id = machine["model"].as_str().unwrap_or("");
        let model = machine::model(model_id).unwrap_or(Value::Null);
        let taken = now();
        let mut meta = json!({
            "name": name, "kind": KIND_DISK, "format": 1,
            "taken": taken, "date": date(taken),
            "model": model_id, "model_name": model["name"],
            "firmware": machine["firmware"], "settings": machine["settings"], "mods": machine["mods"],
            "printer_name": machine["name"], "from": from,
            "bytes": c.bytes, "copy": c.how(),
        });
        if let Some(n) = t.note.as_deref().filter(|n| !n.trim().is_empty()) {
            meta["note"] = json!(n.trim());
        }
        if let Some(s) = t.took {
            meta["took_s"] = json!(s.round());
            meta["took"] = json!(say_duration(s));
        }
        if let Some(s) = t.speedups.as_deref().filter(|s| !s.trim().is_empty()) {
            meta["speedups"] = json!(s.trim());
        }
        let s = Snapshot { name: name.to_string(), dir: partial.clone(), meta };
        s.save()?;
        Ok(s.meta)
    })();
    match made {
        Ok(meta) => {
            std::fs::rename(&partial, &dir).with_context(|| format!("putting the snapshot in place at {}", dir.display()))?;
            Ok(meta)
        }
        Err(e) => {
            let _ = std::fs::remove_dir_all(&partial);
            Err(e)
        }
    }
}

pub fn delete(name: &str) -> Result<()> {
    let s = Snapshot::open(name)?;
    // out of the catalogue at once, then away
    let gone = root().join(format!(".{name}.deleting"));
    let _ = std::fs::remove_dir_all(&gone);
    std::fs::rename(&s.dir, &gone)?;
    std::fs::remove_dir_all(&gone)?;
    Ok(())
}

/// What a printer made from (or put back to) a snapshot keeps of its own: nothing of the
/// printer it was taken of that ties it to that one - the ports of this computer (given anew,
/// `Machine::allocate_ports`), when it was started.
fn fresh_meta(mut meta: Value) -> Value {
    if let Some(o) = meta.as_object_mut() {
        for k in ["net_port", "net_more", "adb_port", "adb_uart_port", "started"] {
            o.remove(k);
        }
    }
    meta
}

/// A new printer from a snapshot: its own id (from `name`), its own ports at its first start,
/// the snapshot's state. `settings`: changed on it at once (as `scribbler set`). Its id.
pub fn create_from(name: &str, snapshot: &str, settings: &Value, say: &dyn Fn(&str)) -> Result<String> {
    let name = name.trim();
    if name.is_empty() {
        bail!("the printer needs a name");
    }
    let s = Snapshot::open(snapshot)?;
    let taken = s.machine()?;
    if machine::model(taken["model"].as_str().unwrap_or("")).is_none() {
        bail!("the snapshot's model \"{}\" is not known to this scribbler", taken["model"].as_str().unwrap_or(""));
    }
    std::fs::create_dir_all(paths::machines())?;
    let id = machine::slug(name);
    let dir = paths::machines().join(&id);
    // made beside, under a name no printer can have, and put in place whole
    let partial = paths::machines().join(format!(".{id}.partial"));
    let _ = std::fs::remove_dir_all(&partial);
    let mut c = Copied::default();
    let made = (|| -> Result<()> {
        say(&format!("from the snapshot {snapshot} ({}, {})", s.meta["model_name"].as_str().unwrap_or("?"), s.meta["date"].as_str().unwrap_or("")));
        copy_tree(&s.files(), &partial, true, &mut c, say)?;
        let mut meta = fresh_meta(taken.clone());
        meta["name"] = json!(name);
        meta["created"] = json!(now());
        meta["from_snapshot"] = json!({"name": snapshot, "taken": s.meta["taken"]});
        std::fs::write(partial.join("machine.json"), serde_json::to_vec_pretty(&meta)?)?;
        Ok(())
    })();
    if let Err(e) = made {
        let _ = std::fs::remove_dir_all(&partial);
        return Err(e);
    }
    std::fs::rename(&partial, &dir)?;
    say(&format!("{} ({})", c.how(), human_bytes(c.bytes)));
    let mut m = Machine::open(&id)?;
    if settings.as_object().is_some_and(|o| !o.is_empty()) {
        m.set_settings(settings)?;
    }
    // its own ports of this computer, none another printer has
    m.allocate_ports();
    m.save()?;
    Ok(id)
}

/// Puts a printer back to a snapshot of the same model: its storage, flash, configuration and
/// settings become the snapshot's; its name and ports stay its own. Only while it is off.
pub fn restore(m: &Machine, snapshot: &str, say: &dyn Fn(&str)) -> Result<()> {
    let s = Snapshot::open(snapshot)?;
    let taken = s.machine()?;
    if taken["model"] != m.meta["model"] {
        bail!("the snapshot is of another model ({}, the printer is a {}): make a new printer from it (scribbler create NAME from={snapshot})",
              taken["model"].as_str().unwrap_or("?"), m.meta["model"].as_str().unwrap_or("?"));
    }
    if m.running() {
        bail!("Switch the printer off first (scribbler stop {}).", m.id);
    }
    if !crate::runner::wait_gone(&m.dir, Duration::from_secs(10)) {
        bail!("The printer's run has not ended yet; try again in a moment.");
    }
    let staged = paths::machines().join(format!(".{}.restoring", m.id));
    let _ = std::fs::remove_dir_all(&staged);
    let mut c = Copied::default();
    if let Err(e) = copy_tree(&s.files(), &staged, true, &mut c, say) {
        let _ = std::fs::remove_dir_all(&staged);
        return Err(e);
    }
    let mut meta = fresh_meta(taken);
    for k in ["name", "net_port", "net_more", "adb_port", "adb_uart_port", "created"] {
        if !m.meta[k].is_null() {
            meta[k] = m.meta[k].clone();
        }
    }
    meta["from_snapshot"] = json!({"name": snapshot, "taken": s.meta["taken"], "restored": now()});
    std::fs::write(staged.join("machine.json"), serde_json::to_vec_pretty(&meta)?)?;
    // the printer's own files away (not what a run left, which the next start renews), the snapshot's in
    for e in std::fs::read_dir(&m.dir)?.flatten() {
        let name = e.file_name().to_string_lossy().to_string();
        if left_out(&name) {
            continue;
        }
        let p = e.path();
        if e.file_type()?.is_dir() { std::fs::remove_dir_all(&p) } else { std::fs::remove_file(&p) }.with_context(|| format!("removing {}", p.display()))?;
    }
    for e in std::fs::read_dir(&staged)?.flatten() {
        std::fs::rename(e.path(), m.dir.join(e.file_name()))?;
    }
    let _ = std::fs::remove_dir_all(&staged);
    say(&format!("{} ({})", c.how(), human_bytes(c.bytes)));
    Ok(())
}

pub fn human_bytes(n: u64) -> String {
    match n {
        n if n >= 1 << 30 => format!("{:.1} GiB", n as f64 / (1u64 << 30) as f64),
        n if n >= 1 << 20 => format!("{:.0} MiB", n as f64 / (1u64 << 20) as f64),
        n => format!("{n} bytes"),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn names_and_times() {
        assert!(valid_name("k1c-stock-selfchecked") && valid_name("saf_k1c.v2"));
        assert!(!valid_name("") && !valid_name(".hidden") && !valid_name("K1C") && !valid_name("a/b") && !valid_name("a b"));
        assert_eq!(parse_duration("40m"), Some(2400.0));
        assert_eq!(parse_duration("1h30m"), Some(5400.0));
        assert_eq!(parse_duration("90s"), Some(90.0));
        assert_eq!(parse_duration("600"), Some(600.0));
        assert_eq!(parse_duration("1x"), None);
        assert_eq!(parse_duration("5m3"), None);
        assert_eq!(say_duration(45.0), "45s");
        assert_eq!(say_duration(750.0), "12m 30s");
        assert_eq!(say_duration(3900.0), "1h 05m");
        assert_eq!(date(0.0), "1970-01-01 00:00 UTC");
        assert_eq!(date(1_796_164_689.0), "2026-12-01 22:38 UTC");
        assert!(left_out("run") && left_out("console.hold") && left_out("launch.log") && !left_out("disk.img") && !left_out("chip-flash"));
    }

    #[test]
    fn copies_and_meta() {
        let t = std::env::temp_dir().join(format!("scribbler-snapshot-test-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&t);
        let src = t.join("p");
        std::fs::create_dir_all(src.join("run")).unwrap();
        std::fs::create_dir_all(src.join("chip-flash")).unwrap();
        std::fs::write(src.join("machine.json"), r#"{"name":"A","model":"k1c","net_port":8401,"net_more":{"4409":8701},"adb_port":5555,"started":1,"settings":{"network":"ethernet"}}"#).unwrap();
        std::fs::write(src.join("chip-flash/mcu.bin"), b"flash").unwrap();
        std::fs::write(src.join("run/console.log"), b"x").unwrap();
        std::fs::write(src.join("shell.hold"), b"").unwrap();
        // an image with a hole, larger than the sparse copy's threshold
        let f = std::fs::File::create(src.join("disk.img")).unwrap();
        f.set_len(20 << 20).unwrap();
        drop(f);
        let mut f = std::fs::OpenOptions::new().write(true).open(src.join("disk.img")).unwrap();
        f.seek(SeekFrom::Start(5 << 20)).unwrap();
        f.write_all(b"data").unwrap();
        drop(f);
        let mut c = Copied::default();
        copy_tree(&src, &t.join("q"), true, &mut c, &|_| {}).unwrap();
        assert!(t.join("q/chip-flash/mcu.bin").is_file() && !t.join("q/run").exists() && !t.join("q/shell.hold").exists());
        let img = std::fs::read(t.join("q/disk.img")).unwrap();
        assert_eq!(img.len(), 20 << 20);
        assert_eq!(&img[5 << 20..(5 << 20) + 4], b"data");
        assert_eq!(c.cloned + c.copied, 3);
        let m = fresh_meta(serde_json::from_slice(&std::fs::read(t.join("q/machine.json")).unwrap()).unwrap());
        assert!(m["net_port"].is_null() && m["net_more"].is_null() && m["adb_port"].is_null() && m["started"].is_null());
        assert_eq!(m["settings"]["network"], "ethernet");
        let _ = std::fs::remove_dir_all(&t);
    }
}
