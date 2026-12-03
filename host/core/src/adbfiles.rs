//! Files on a printer through its adb service: adb's "sync:" protocol on a stream of the
//! connection (`adb::Connection`), and one-shot shell commands for what that protocol lacks.
//!
//! "sync:" - requests and answers of a 4-byte id and little-endian 32-bit numbers:
//! STAT path -> STAT mode size mtime (a path that is not there: all zero; links are not
//! followed); LIST path -> DENT mode size mtime namelen name ... DONE; RECV path -> DATA len
//! bytes ... DONE, or FAIL len text; SEND "path,mode", DATA len bytes (at most 64 KiB each)
//! ..., DONE mtime -> OKAY, or FAIL len text; QUIT. That is the first version, all the old
//! daemon (android-tools 4.2.2, printers made before 2026-12) has: sizes and times of 32 bits.
//! A daemon that says "stat_v2" / "ls_v2" among its features (nocry-adbd) is asked LST2 / LIS2
//! instead (64-bit sizes and times, an error number for each entry); `Sync::open` is where
//! that is chosen. SEND and RECV are the same with both: their data carries no size, so a file
//! of any size goes (SND2 / RCV2 of the second version differ only by compression, which
//! neither side has).
//!
//! What the daemons do that shapes this file: SEND writes the new file in the place of the one
//! that is there (no temporary name), creates missing folders above it, and removes what it
//! wrote when the stream ends before DONE (nocry-adbd: only a file it created - one it
//! replaces is left cut short); the old daemon gives group and others the owner's permission
//! bits; RECV follows links, STAT and LIST do not; the old daemon does not pass a shell
//! command's exit status on (`sh` then prints it behind a marker), nocry-adbd does (the shell
//! protocol).
//!
//! Rename, delete, new folder, chmod, free space and link targets are shell commands (`sh`),
//! their paths always through `quote`. Only what the busybox of Creality's firmwares has is
//! used: mv, rm -rf, mkdir [-p], chmod, df -Pk, readlink (it has no stat).

use crate::adb::{AdbStream, Connection};
use crate::machine::Machine;
use crate::qmp::Stream;
use anyhow::{anyhow, bail, Result};
use std::collections::{HashMap, HashSet};
use std::io::{Read, Write};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::Mutex;
use std::time::Duration;

/// The most bytes in one DATA piece.
pub const DATA_MAX: usize = 64 * 1024;
/// The longest path the daemon takes.
const PATH_MAX: usize = 1024;

pub const S_IFMT: u32 = 0o170000;
pub const S_IFDIR: u32 = 0o040000;
pub const S_IFREG: u32 = 0o100000;
pub const S_IFLNK: u32 = 0o120000;

/// One name in a folder of the printer (or what STAT says of a path).
#[derive(Clone, Debug, Default, PartialEq)]
pub struct Entry {
    /// The name; bytes that are no UTF-8 replaced (then `name_ok` is false, and the entry
    /// cannot be named back to the printer).
    pub name: String,
    pub name_ok: bool,
    pub mode: u32,
    pub size: u64,
    /// seconds since 1970
    pub mtime: i64,
}

impl Entry {
    pub fn is_dir(&self) -> bool {
        self.mode & S_IFMT == S_IFDIR
    }
    pub fn is_file(&self) -> bool {
        self.mode & S_IFMT == S_IFREG
    }
    pub fn is_link(&self) -> bool {
        self.mode & S_IFMT == S_IFLNK
    }
    /// "dir", "file", "link" or "other" (devices, pipes, sockets; an entry the daemon could not look at).
    pub fn kind(&self) -> &'static str {
        match self.mode & S_IFMT {
            S_IFDIR => "dir",
            S_IFREG => "file",
            S_IFLNK => "link",
            _ => "other",
        }
    }
}

/// A mode as `ls -l` writes it: "drwxr-xr-x".
pub fn mode_text(mode: u32) -> String {
    let kind = match mode & S_IFMT {
        S_IFDIR => 'd',
        S_IFREG => '-',
        S_IFLNK => 'l',
        0o060000 => 'b',
        0o020000 => 'c',
        0o010000 => 'p',
        0o140000 => 's',
        _ => '?',
    };
    let mut s = String::from(kind);
    for (n, special, low, up) in [(6, 0o4000, 's', 'S'), (3, 0o2000, 's', 'S'), (0, 0o1000, 't', 'T')] {
        let bits = mode >> n;
        s.push(if bits & 4 != 0 { 'r' } else { '-' });
        s.push(if bits & 2 != 0 { 'w' } else { '-' });
        s.push(match (bits & 1 != 0, mode & special != 0) {
            (true, false) => 'x',
            (false, false) => '-',
            (true, true) => low,
            (false, true) => up,
        });
    }
    s
}

// ---- paths on the printer

/// A path on the printer as this file takes it: absolute, no NUL, "//" and a "/" at the end
/// taken out, no "." or ".." in it.
pub fn clean(path: &str) -> Result<String> {
    if path.contains('\0') {
        bail!("a path with a NUL byte in it");
    }
    if !path.starts_with('/') {
        bail!("a path on the printer starts with / (this one does not: \"{path}\")");
    }
    let mut out = String::new();
    for part in path.split('/').filter(|p| !p.is_empty()) {
        if part == "." || part == ".." {
            bail!("a path on the printer without \".\" and \"..\" in it, please: \"{path}\"");
        }
        out.push('/');
        out.push_str(part);
    }
    if out.is_empty() {
        out.push('/');
    }
    if out.len() > PATH_MAX {
        bail!("the path is longer than the printer's adb service takes ({PATH_MAX} bytes)");
    }
    Ok(out)
}

pub fn join(dir: &str, name: &str) -> String {
    if dir.ends_with('/') {
        format!("{dir}{name}")
    } else {
        format!("{dir}/{name}")
    }
}

/// The folder a (clean) path is in; "/" for "/".
pub fn parent(path: &str) -> &str {
    match path.trim_end_matches('/').rfind('/') {
        Some(0) | None => "/",
        Some(n) => &path[..n],
    }
}

/// The last name of a path; empty for "/".
pub fn base(path: &str) -> &str {
    path.trim_end_matches('/').rsplit('/').next().unwrap_or("")
}

/// A path as one word of a shell command: in single quotes, a ' in it as '\'' ; "./" before a
/// name that starts with a dash, so that no command takes it for an option (commands are
/// given "--" besides). Line feeds and every other byte stand for themselves inside the
/// quotes. A NUL cannot be in a command, an empty path names nothing: both are refused.
pub fn quote(path: &str) -> Result<String> {
    if path.is_empty() {
        bail!("an empty name");
    }
    if path.contains('\0') {
        bail!("a name with a NUL byte in it");
    }
    let mut out = String::with_capacity(path.len() + 4);
    out.push('\'');
    if path.starts_with('-') {
        out.push_str("./");
    }
    for c in path.chars() {
        if c == '\'' {
            out.push_str("'\\''");
        } else {
            out.push(c);
        }
    }
    out.push('\'');
    Ok(out)
}

/// Whether this computer can have a file of that name, and why not. `windows`: by Windows'
/// rules (its forbidden characters and device names, no dot or space at the end).
pub fn host_name_for(name: &str, windows: bool) -> Result<()> {
    if name.is_empty() || name == "." || name == ".." || name.contains('/') || name.contains('\0') {
        bail!("\"{name}\" cannot be a file's name here");
    }
    if windows {
        if let Some(c) = name.chars().find(|c| "<>:\"\\|?*".contains(*c) || (*c as u32) < 32) {
            bail!("Windows cannot have a file named \"{name}\" (the character {c:?})");
        }
        if name.ends_with(' ') || name.ends_with('.') {
            bail!("Windows cannot have a file named \"{name}\" (it ends with a space or a dot)");
        }
        let stem = name.split('.').next().unwrap_or("").to_ascii_uppercase();
        let numbered = |p: &str| stem.len() == 4 && stem.starts_with(p) && stem.as_bytes()[3].is_ascii_digit() && stem.as_bytes()[3] != b'0';
        if matches!(stem.as_str(), "CON" | "PRN" | "AUX" | "NUL") || numbered("COM") || numbered("LPT") {
            bail!("Windows cannot have a file named \"{name}\" (the name of a device)");
        }
    }
    Ok(())
}

pub fn host_name(name: &str) -> Result<()> {
    host_name_for(name, cfg!(windows))
}

// ---- the file protocol

fn word(b: &[u8], at: usize) -> u32 {
    u32::from_le_bytes(b[at..at + 4].try_into().unwrap())
}

fn long(b: &[u8], at: usize) -> u64 {
    u64::from_le_bytes(b[at..at + 8].try_into().unwrap())
}

/// The numbers a newer daemon sends for an error, as words.
fn errno_text(n: u32) -> String {
    match n {
        1 => "Operation not permitted".into(),
        2 => "No such file or directory".into(),
        13 => "Permission denied".into(),
        20 => "Not a directory".into(),
        40 => "Too many levels of symbolic links".into(),
        n => format!("error {n}"),
    }
}

/// A "sync:" stream: one request at a time.
pub struct Sync {
    s: AdbStream,
    /// the daemon has LST2 / STA2 (64-bit sizes and times, an error number)
    pub stat2: bool,
    /// the daemon has LIS2
    pub list2: bool,
}

impl Sync {
    pub fn open(c: &Connection) -> Result<Sync> {
        let s = c.open("sync:")?;
        s.set_timeout(Some(Duration::from_secs(60)))?;
        // The seam for the newer file protocol: a daemon that names these features is asked the
        // second version of STAT and LIST. (RECV and SEND are the same in both: their data
        // carries no size. "sendrecv_v2" - compression - is not asked for.)
        Ok(Sync { stat2: c.has("stat_v2"), list2: c.has("ls_v2"), s })
    }

    /// The stream once more, for closing it from elsewhere (a cancel): reads and writes then end.
    pub fn handle(&self) -> Option<Box<dyn Stream>> {
        self.s.try_clone_box().ok()
    }

    /// Whether sizes are of 32 bits only (the first version of the protocol).
    pub fn small_sizes(&self) -> bool {
        !self.stat2
    }

    fn why(&self, e: std::io::Error) -> anyhow::Error {
        if let Some(why) = self.s.connection_ended() {
            return anyhow!("the connection to the printer ended: {}", if why.is_empty() { "closed" } else { &why });
        }
        match e.kind() {
            std::io::ErrorKind::TimedOut | std::io::ErrorKind::WouldBlock => anyhow!("the printer's adb service stopped answering"),
            std::io::ErrorKind::UnexpectedEof | std::io::ErrorKind::BrokenPipe => anyhow!("the file stream to the printer was closed"),
            _ => anyhow!("the file stream to the printer broke: {e}"),
        }
    }

    fn put(&mut self, bytes: &[u8]) -> Result<()> {
        self.s.write_all(bytes).map_err(|e| self.why(e))
    }

    fn get(&mut self, buf: &mut [u8]) -> Result<()> {
        self.s.read_exact(buf).map_err(|e| self.why(e))
    }

    fn ask(&mut self, id: &[u8; 4], path: &str) -> Result<()> {
        if path.len() > PATH_MAX {
            bail!("the path is longer than the printer's adb service takes ({PATH_MAX} bytes)");
        }
        if path.contains('\0') {
            bail!("a path with a NUL byte in it");
        }
        let mut m = id.to_vec();
        m.extend_from_slice(&(path.len() as u32).to_le_bytes());
        m.extend_from_slice(path.as_bytes());
        self.put(&m)
    }

    /// What a FAIL says.
    fn complaint(&mut self, len: u32) -> Result<String> {
        let mut text = vec![0u8; len.min(4096) as usize];
        self.get(&mut text)?;
        Ok(String::from_utf8_lossy(&text).trim().to_string())
    }

    /// What the path is, links not followed; None if nothing is there.
    pub fn stat(&mut self, path: &str) -> Result<Option<Entry>> {
        let name = base(path).to_string();
        if self.stat2 {
            self.ask(b"LST2", path)?;
            let mut b = [0u8; 72];
            self.get(&mut b)?;
            if &b[..4] != b"LST2" {
                bail!("the printer's adb service answered a question about a file with something else");
            }
            return match word(&b, 4) {
                0 => Ok(Some(Entry { name, name_ok: true, mode: word(&b, 24), size: long(&b, 40), mtime: long(&b, 56) as i64 })),
                2 | 20 => Ok(None),
                n => bail!("{path}: {}", errno_text(n)),
            };
        }
        self.ask(b"STAT", path)?;
        let mut b = [0u8; 16];
        self.get(&mut b)?;
        if &b[..4] != b"STAT" {
            bail!("the printer's adb service answered a question about a file with something else");
        }
        let (mode, size, time) = (word(&b, 4), word(&b, 8), word(&b, 12));
        Ok((mode != 0).then_some(Entry { name, name_ok: true, mode, size: size as u64, mtime: time as i64 }))
    }

    /// The names in a folder ("." and ".." left out), or None when the daemon could not open
    /// it as one (not there, not a folder, not allowed: it does not say which). A link to a
    /// folder is opened as that folder.
    pub fn list_raw(&mut self, path: &str) -> Result<Option<Vec<Entry>>> {
        let v2 = self.list2;
        self.ask(if v2 { b"LIS2" } else { b"LIST" }, path)?;
        let (mut out, mut any) = (Vec::new(), false);
        loop {
            let mut b = [0u8; 76];
            let head = if v2 { 76 } else { 20 };
            self.get(&mut b[..head])?;
            if &b[..4] == b"DONE" {
                break;
            }
            if &b[..4] != if v2 { b"DNT2" } else { b"DENT" } {
                bail!("the printer's adb service answered a folder's listing with something else");
            }
            let len = word(&b, head - 4) as usize;
            if len > 4096 {
                bail!("the printer's adb service sent a name of {len} bytes");
            }
            let mut name = vec![0u8; len];
            self.get(&mut name)?;
            any = true;
            if name == b"." || name == b".." {
                continue;
            }
            let (name, name_ok) = match String::from_utf8(name) {
                Ok(n) => (n, true),
                Err(e) => (String::from_utf8_lossy(e.as_bytes()).to_string(), false),
            };
            out.push(if v2 {
                // (an entry the daemon could not look at has its error number and no mode)
                Entry { name, name_ok, mode: if word(&b, 4) == 0 { word(&b, 24) } else { 0 }, size: long(&b, 40), mtime: long(&b, 56) as i64 }
            } else {
                Entry { name, name_ok, mode: word(&b, 4), size: word(&b, 8) as u64, mtime: word(&b, 12) as i64 }
            });
        }
        Ok(any.then_some(out))
    }

    /// The names in a folder; an error that says what is wrong when it cannot be listed.
    pub fn list(&mut self, path: &str) -> Result<Vec<Entry>> {
        if let Some(entries) = self.list_raw(path)? {
            return Ok(entries);
        }
        match self.stat(path)? {
            None => bail!("{path}: there is no such folder on the printer"),
            Some(e) if e.is_dir() => bail!("{path}: the folder cannot be read"),
            Some(e) if e.is_link() => bail!("{path}: a link that leads to no folder"),
            Some(_) => bail!("{path}: not a folder"),
        }
    }

    /// A file's bytes into `out` (a link is followed). `on` is told of each piece's size and
    /// says whether to go on. An error leaves the stream in the middle of things: open another.
    pub fn recv(&mut self, path: &str, out: &mut dyn Write, on: &mut dyn FnMut(u64) -> bool) -> Result<u64> {
        self.ask(b"RECV", path)?;
        let mut total = 0u64;
        let mut buf = vec![0u8; DATA_MAX];
        loop {
            let mut h = [0u8; 8];
            self.get(&mut h)?;
            let n = word(&h, 4);
            match &h[..4] {
                b"DATA" => {
                    if n as usize > DATA_MAX {
                        bail!("the printer's adb service sent a piece of {n} bytes");
                    }
                    self.get(&mut buf[..n as usize])?;
                    out.write_all(&buf[..n as usize]).map_err(|e| anyhow!("writing on this computer: {e}"))?;
                    total += n as u64;
                    if !on(n as u64) {
                        bail!("stopped");
                    }
                }
                b"DONE" => return Ok(total),
                b"FAIL" => bail!("{}", self.complaint(n)?),
                _ => bail!("the printer's adb service answered with something else in the middle of a file"),
            }
        }
    }

    /// What the daemon says of a file sent to it.
    fn verdict(&mut self) -> Result<()> {
        let mut h = [0u8; 8];
        self.get(&mut h)?;
        match &h[..4] {
            b"OKAY" => Ok(()),
            b"FAIL" => bail!("{}", self.complaint(word(&h, 4))?),
            _ => bail!("the printer's adb service answered a file with something else"),
        }
    }

    /// A file from `from` to `path`, with these permission bits and this time. A file that is
    /// there is replaced. An error leaves the stream in the middle of things: open another (the
    /// daemon removes what it had written when the stream is closed).
    ///
    /// The request, the DATA pieces and DONE go out in as few messages as the connection
    /// takes (each message waits for the daemon's OKAY to the one before): with large messages
    /// (nocry-adbd: 1 MiB) a small file is one message, a large one 16 pieces a message.
    pub fn send(&mut self, path: &str, mode: u32, mtime: u32, from: &mut dyn Read, on: &mut dyn FnMut(u64) -> bool) -> Result<u64> {
        let spec = format!("{path},{}", mode & 0o777);
        if spec.len() > PATH_MAX {
            bail!("the path is longer than the printer's adb service takes ({PATH_MAX} bytes)");
        }
        if spec.contains('\0') {
            bail!("a path with a NUL byte in it");
        }
        // a message's worth (at least one whole piece: the old daemon's 4096 a message are then four of them)
        let fill = self.s.max_payload().max(8 + DATA_MAX);
        let mut out = Vec::with_capacity(fill + 8 + spec.len());
        out.extend_from_slice(b"SEND");
        out.extend_from_slice(&(spec.len() as u32).to_le_bytes());
        out.extend_from_slice(spec.as_bytes());
        let mut total = 0u64;
        let mut end = false;
        while !end {
            let mut bytes = 0u64;
            // pieces until the message is full or the file ends
            while !end && out.len() + 8 < fill {
                let want = DATA_MAX.min(fill - out.len() - 8);
                let at = out.len();
                out.extend_from_slice(b"DATA\0\0\0\0");
                out.resize(at + 8 + want, 0);
                let mut n = 0;
                while n < want {
                    match from.read(&mut out[at + 8 + n..]) {
                        Ok(0) => break,
                        Ok(k) => n += k,
                        Err(e) if e.kind() == std::io::ErrorKind::Interrupted => {}
                        Err(e) => bail!("reading on this computer: {e}"),
                    }
                }
                if n == 0 {
                    out.truncate(at);
                    end = true;
                } else {
                    out.truncate(at + 8 + n);
                    out[at + 4..at + 8].copy_from_slice(&(n as u32).to_le_bytes());
                    bytes += n as u64;
                }
            }
            total += bytes;
            if end {
                out.extend_from_slice(b"DONE");
                out.extend_from_slice(&mtime.to_le_bytes());
            }
            self.put(&out)?;
            out.clear();
            if bytes > 0 {
                // the daemon says FAIL as soon as it knows (the old one: a place it cannot write to): no need to send the rest
                if !end && self.s.pending() >= 8 {
                    return self.verdict().and(Err(anyhow!("the printer's adb service answered before the file's end")));
                }
                // (a stop after the last piece, which went with DONE, is too late: the file is whole)
                if !on(bytes) && !end {
                    bail!("stopped");
                }
            }
        }
        self.verdict()?;
        Ok(total)
    }

    /// Ends the stream politely.
    pub fn quit(mut self) {
        let _ = self.put(b"QUIT\0\0\0\0");
    }
}

// ---- shell commands

/// Runs a command on the printer; its output when it ended with status 0, else an error with
/// what it wrote. Where the daemon has the shell protocol (nocry-adbd) its exit status says
/// how it ended, and the output is what it wrote to its output (the error, what it wrote to
/// its errors, else to its output). The old daemon does not pass a command's status on, so the
/// shell prints it behind a marker that is new each time: `( COMMAND ) 2>&1; echo "MARKER:$?"`.
pub fn sh(c: &Connection, command: &str) -> Result<String> {
    if c.shell_v2() {
        let (mut out, mut err) = (Vec::new(), Vec::new());
        let status = c.exec(command, &mut |e, b| if e { err.extend_from_slice(b) } else { out.extend_from_slice(b) })?;
        let Some(status) = status else { bail!("the command's end was not seen (the connection to the printer ended?)") };
        let text = |b: &[u8]| String::from_utf8_lossy(b).trim().to_string();
        if status != 0 {
            let why = [text(&err), text(&out)].into_iter().find(|t| !t.is_empty());
            bail!("{}", why.unwrap_or_else(|| format!("the command on the printer failed ({status})")));
        }
        return Ok(text(&out));
    }
    static N: AtomicU64 = AtomicU64::new(1);
    let t = std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map(|d| d.as_nanos() as u64).unwrap_or(0);
    let marker = format!("SCRIBBLER-{:x}{:x}{:x}", std::process::id(), t, N.fetch_add(1, Ordering::SeqCst));
    let out = c.run(&format!("( {command} ) 2>&1; echo \"{marker}:$?\""))?;
    let (text, status) = ended(&String::from_utf8_lossy(&out), &marker)?;
    if status != 0 {
        bail!("{}", if text.is_empty() { format!("the command on the printer failed ({status})") } else { text });
    }
    Ok(text)
}

/// A command's output and status out of what `sh` got back (the daemon's terminal writes CR LF for LF).
fn ended(out: &str, marker: &str) -> Result<(String, i32)> {
    let out = out.replace("\r\n", "\n");
    let key = format!("{marker}:");
    let Some(at) = out.rfind(&key) else { bail!("the command's end was not seen (the connection to the printer ended?)") };
    let status = out[at + key.len()..].trim().parse::<i32>().map_err(|_| anyhow!("the command's end was not understood"))?;
    Ok((out[..at].trim().to_string(), status))
}

/// A new folder; an error if something of that name is there.
pub fn mkdir(c: &Connection, path: &str) -> Result<()> {
    sh(c, &format!("mkdir -- {}", quote(&clean(path)?)?)).map(drop)
}

/// Folders and the ones above them, those that are not there yet.
pub fn mkdirs(c: &Connection, paths: &[String]) -> Result<()> {
    let mut command = String::new();
    for (n, p) in paths.iter().enumerate() {
        if command.is_empty() {
            command.push_str("mkdir -p --");
        }
        command.push(' ');
        command.push_str(&quote(&clean(p)?)?);
        if command.len() > 2500 || n + 1 == paths.len() {
            sh(c, &command)?;
            command.clear();
        }
    }
    Ok(())
}

/// A new name or place for a file or folder. Refused if something is at `to` already (mv
/// would replace a file, and move into a folder).
pub fn rename(c: &Connection, from: &str, to: &str) -> Result<()> {
    let (from, to) = (clean(from)?, clean(to)?);
    if from == "/" || to == "/" {
        bail!("not the top folder");
    }
    let mut s = Sync::open(c)?;
    if s.stat(&from)?.is_none() {
        bail!("{from}: not there");
    }
    if s.stat(&to)?.is_some() {
        bail!("{to}: there is something of that name already");
    }
    s.quit();
    sh(c, &format!("mv -- {} {}", quote(&from)?, quote(&to)?)).map(drop)
}

/// Removes a file, or a folder with all in it. Never "/" itself.
pub fn remove(c: &Connection, path: &str) -> Result<()> {
    let path = clean(path)?;
    if path == "/" {
        bail!("not the top folder");
    }
    sh(c, &format!("rm -rf -- {}", quote(&path)?)).map(drop)
}

pub fn chmod(c: &Connection, path: &str, mode: u32) -> Result<()> {
    sh(c, &format!("chmod {:o} -- {}", mode & 0o7777, quote(&clean(path)?)?)).map(drop)
}

/// (bytes in all, bytes free) of the file system a path is on.
pub fn space(c: &Connection, path: &str) -> Result<(u64, u64)> {
    space_from(&sh(c, &format!("df -Pk -- {}", quote(&clean(path)?)?))?)
}

fn space_from(df: &str) -> Result<(u64, u64)> {
    // "Filesystem 1024-blocks Used Available Capacity Mounted on", then the line of the file system
    let words: Vec<&str> = df.lines().skip(1).flat_map(str::split_whitespace).collect();
    let at = words.iter().position(|w| w.ends_with('%')).filter(|at| *at >= 3).ok_or_else(|| anyhow!("df on the printer answered: {df}"))?;
    let n = |w: &str| w.parse::<u64>().map_err(|_| anyhow!("df on the printer answered: {df}"));
    Ok((n(words[at - 3])? * 1024, n(words[at - 1])? * 1024))
}

/// Where the links among `names` in the folder `dir` lead (as written in them). Best effort:
/// names that cannot be asked about, or an answer that does not fit, are left out.
pub fn link_targets(c: &Connection, dir: &str, names: &[String]) -> HashMap<String, String> {
    let mut out = HashMap::new();
    let Ok(dir) = clean(dir).and_then(|d| quote(&d)) else { return out };
    let mut batch: Vec<&String> = Vec::new();
    let mut words = String::new();
    for (n, name) in names.iter().enumerate() {
        // (a link's text with a line feed in it would put the lines out of step: then the batch is dropped)
        if let Ok(q) = quote(name) {
            if !name.contains('\n') {
                words.push(' ');
                words.push_str(&q);
                batch.push(name);
            }
        }
        if words.len() > 2500 || n + 1 == names.len() {
            if let Ok(text) = sh(c, &format!("cd -- {dir} && for f in{words}; do readlink -- \"$f\" || echo; done")) {
                let lines: Vec<&str> = text.split('\n').collect();
                if lines.len() == batch.len() {
                    out.extend(batch.iter().zip(lines).filter(|(_, l)| !l.is_empty()).map(|(n, l)| (n.to_string(), l.to_string())));
                }
            }
            batch.clear();
            words.clear();
        }
    }
    out
}

/// A folder's listing for showing: the entries, the links' targets, whether a link leads to a folder.
pub struct Listing {
    pub path: String,
    pub entries: Vec<Entry>,
    pub targets: HashMap<String, String>,
}

pub fn list(c: &Connection, path: &str) -> Result<Listing> {
    let path = clean(path)?;
    let mut s = Sync::open(c)?;
    let entries = s.list(&path)?;
    s.quit();
    let links: Vec<String> = entries.iter().filter(|e| e.is_link() && e.name_ok).map(|e| e.name.clone()).take(400).collect();
    let targets = if links.is_empty() { HashMap::new() } else { link_targets(c, &path, &links) };
    Ok(Listing { path, entries, targets })
}

pub fn stat(c: &Connection, path: &str) -> Result<Option<Entry>> {
    let mut s = Sync::open(c)?;
    let e = s.stat(&clean(path)?)?;
    s.quit();
    Ok(e)
}

/// How many files and folders a path is, itself counted; counting stops at `cap` (then true).
pub fn count(c: &Connection, path: &str, cap: u64) -> Result<(u64, bool)> {
    let mut s = Sync::open(c)?;
    let path = clean(path)?;
    let mut n = 1u64;
    if s.stat(&path)?.is_some_and(|e| e.is_dir()) {
        let mut todo = vec![path];
        while let Some(dir) = todo.pop() {
            for e in s.list_raw(&dir)?.unwrap_or_default() {
                n += 1;
                if n >= cap {
                    return Ok((n, true));
                }
                if e.is_dir() && e.name_ok {
                    todo.push(join(&dir, &e.name));
                }
            }
        }
    }
    s.quit();
    Ok((n, false))
}

/// The folders of a printer worth a shortcut: (what, path). Where printer_data is follows
/// from the board (boards.json's "data"); whether they are there is for the asker to see.
pub fn places(m: &Machine) -> Vec<(String, String)> {
    let mut out = Vec::new();
    if let Ok(b) = m.board() {
        // (seen on a Hi: /mnt/UDISK/printer_data; on a K3, whose data is on its SD card: /mnt/SDCARD/cxsw/printer_data)
        let root = match (b.data_card_dir().map(|dir| format!("/mnt/SDCARD{dir}")).or(b.data_home().map(|(dir, _)| dir.to_string())), b.data_partition()) {
            (Some(dir), _) => Some(dir),
            (None, "UDISK") => Some("/mnt/UDISK".to_string()),
            (None, "userdata") => Some("/usr/data".to_string()),
            _ => None,
        };
        if let Some(root) = root {
            out.push(("G-code files".to_string(), format!("{root}/printer_data/gcodes")));
            out.push(("Klipper configuration".to_string(), format!("{root}/printer_data/config")));
            out.push(("Logs".to_string(), format!("{root}/printer_data/logs")));
        }
    }
    out.push(("Temporary files".to_string(), "/tmp".to_string()));
    out.push(("Top folder".to_string(), "/".to_string()));
    out
}

// ---- copying, folders and all

/// What to do about a file that is there already.
#[derive(Clone, Copy, Debug, PartialEq)]
pub enum Answer {
    Overwrite,
    Skip,
    /// stop the whole copy
    Cancel,
}

/// A file that is there already: asked of the caller for each.
#[derive(Clone, Debug, Default, PartialEq)]
pub struct Conflict {
    pub from: String,
    pub to: String,
    /// to the printer (else from it)
    pub upload: bool,
}

/// One of the things asked to be copied (a file, or a folder with all in it).
#[derive(Clone, Debug, Default, PartialEq)]
pub struct Item {
    pub name: String,
    /// "waiting", "copying", "done", "failed" (something of it was not copied: `errors`),
    /// "skipped" (nothing of it was copied, by choice), "cancelled"
    pub state: &'static str,
    pub bytes: u64,
    pub bytes_total: u64,
    pub files: u64,
    pub files_total: u64,
    pub skipped: u64,
    /// what was not copied and why, in the daemon's or the system's words
    pub errors: Vec<String>,
    /// what was left out on purpose (links to folders, devices)
    pub notes: Vec<String>,
}

#[derive(Clone, Debug, Default, PartialEq)]
pub struct Progress {
    /// "looking" (finding out what there is to copy), "copying", "done"
    pub phase: &'static str,
    pub items: Vec<Item>,
    /// the file being copied
    pub current: String,
    pub cancelled: bool,
    /// why the whole copy ended early (the connection went)
    pub fatal: String,
    /// what a cancel left behind, in words
    pub left: String,
    /// the way the files themselves went, where the printer has two (`adb::Connection::bulk`):
    /// "network", "serial"; "" where there is one way only
    pub path: &'static str,
    /// the network way broke in the middle and the copy went on over the serial line
    pub fell_back: bool,
}

impl Progress {
    pub fn bytes(&self) -> (u64, u64) {
        (self.items.iter().map(|i| i.bytes).sum(), self.items.iter().map(|i| i.bytes_total).sum())
    }
    pub fn files(&self) -> (u64, u64) {
        (self.items.iter().map(|i| i.files).sum(), self.items.iter().map(|i| i.files_total).sum())
    }
    pub fn failed(&self) -> bool {
        !self.fatal.is_empty() || self.items.iter().any(|i| !i.errors.is_empty())
    }
}

/// A copy as seen from outside it: how far it is, and the way to stop it.
#[derive(Default)]
pub struct Control {
    cancel: AtomicBool,
    live: Mutex<Option<Box<dyn Stream>>>,
    progress: Mutex<Progress>,
    generation: AtomicU64,
}

impl Control {
    pub fn new() -> Control {
        Control::default()
    }

    /// Stops the copy: the stream is closed under it, so it does not wait for the printer.
    pub fn cancel(&self) {
        self.cancel.store(true, Ordering::SeqCst);
        if let Some(s) = self.live.lock().unwrap().as_ref() {
            s.shutdown();
        }
    }

    pub fn cancelled(&self) -> bool {
        self.cancel.load(Ordering::SeqCst)
    }

    pub fn progress(&self) -> Progress {
        self.progress.lock().unwrap().clone()
    }

    /// Goes up with every change of the progress.
    pub fn generation(&self) -> u64 {
        self.generation.load(Ordering::SeqCst)
    }

    fn edit<T>(&self, f: impl FnOnce(&mut Progress) -> T) -> T {
        let r = f(&mut self.progress.lock().unwrap());
        self.generation.fetch_add(1, Ordering::SeqCst);
        r
    }

    fn item<T>(&self, n: usize, f: impl FnOnce(&mut Item) -> T) -> T {
        self.edit(|p| f(&mut p.items[n]))
    }

    fn watch(&self, s: &Sync) {
        *self.live.lock().unwrap() = s.handle();
        // (a cancel that came just before)
        if self.cancelled() {
            if let Some(s) = self.live.lock().unwrap().as_ref() {
                s.shutdown();
            }
        }
    }

    fn start(&self, names: Vec<String>) {
        self.edit(|p| {
            p.phase = "looking";
            p.items = names.into_iter().map(|name| Item { name, state: "waiting", ..Default::default() }).collect();
        });
    }

    fn finish(&self, left: impl Fn(u64) -> String) {
        let cancelled = self.cancelled();
        self.edit(|p| {
            let fatal = !p.fatal.is_empty();
            for i in p.items.iter_mut() {
                let unfinished = i.files + i.skipped < i.files_total || matches!(i.state, "waiting");
                i.state = if !i.errors.is_empty() {
                    "failed"
                } else if cancelled && unfinished {
                    "cancelled"
                } else if fatal && unfinished {
                    "failed"
                } else if i.files == 0 && i.skipped > 0 {
                    "skipped"
                } else {
                    "done"
                };
            }
            p.cancelled = cancelled;
            p.current.clear();
            if cancelled {
                p.left = left(p.files().0);
            }
            p.phase = "done";
        });
        *self.live.lock().unwrap() = None;
    }
}

/// A piece of a file went over: `before` of its bytes had, `size` was expected of it.
fn account(i: &mut Item, size: u64, before: u64, n: u64) {
    i.bytes += n;
    i.bytes_total += (before + n).max(size) - before.max(size);
}

/// A file ended (well or not) after `got` of the `size` bytes expected.
fn settle(i: &mut Item, size: u64, got: u64) {
    i.bytes_total = i.bytes_total.saturating_sub(size.saturating_sub(got));
}

/// Copies of less than this stay on the connection they were asked on (the serial line).
const BULK_FROM: u64 = 256 * 1024;

/// The faster way for the files themselves, from a connection on the printer's serial line: a
/// second connection, over the network to the same daemon, when there is one (`Connection::bulk`)
/// and the copy is large enough to be worth asking. Lists and questions stay on the line.
struct Bulk {
    _c: Connection,
    s: Sync,
}

fn bulk_for(c: &Connection, ctl: &Control, bytes: u64) -> Option<Bulk> {
    if c.via() != crate::adb::VIA_SERIAL {
        return None;
    }
    let found = (bytes >= BULK_FROM && !ctl.cancelled()).then(|| c.bulk()).flatten().and_then(|b| {
        let s = Sync::open(&b).ok()?;
        // (a network that went away is noticed sooner than a printer that is slow)
        let _ = s.s.set_timeout(Some(Duration::from_secs(20)));
        Some(Bulk { _c: b, s })
    });
    ctl.edit(|p| p.path = if found.is_some() { crate::adb::VIA_NETWORK } else { crate::adb::VIA_SERIAL });
    found
}

/// The network way broke under a file after `done` of its `size` bytes: the count goes back,
/// and the file is copied again over the serial line.
fn fall_back(ctl: &Control, item: usize, size: u64, done: u64, why: &anyhow::Error) {
    ctl.edit(|p| {
        let i = &mut p.items[item];
        i.bytes = i.bytes.saturating_sub(done);
        i.bytes_total = i.bytes_total.saturating_sub(done.max(size) - size);
        i.notes.push(format!("the network way to the printer's adb broke ({why:#}); going on over its serial line"));
        p.path = crate::adb::VIA_SERIAL;
        p.fell_back = true;
    });
}

struct Todo {
    item: usize,
    remote: String,
    local: PathBuf,
    size: u64,
    mode: u32,
    mtime: i64,
}

/// A new stream after something went wrong on the old one; when none can be had, the copy ends with that said.
fn again(c: &Connection, ctl: &Control, sync: &mut Option<Sync>) {
    *sync = None;
    match Sync::open(c) {
        Ok(s) => {
            ctl.watch(&s);
            *sync = Some(s);
        }
        Err(e) => {
            let why = if c.alive() { format!("{e:#}") } else { format!("the connection to the printer ended: {}", c.ended()) };
            ctl.edit(|p| p.fatal = why);
        }
    }
}

/// Files and folders of the printer (`sources`) into the folder `dest` of this computer.
///
/// Folders are copied with all in them; a folder that is there is added to. A file that is
/// there is asked about (`decide`). A link to a file comes as the file it leads to (that is
/// how the daemon serves it); a link to a folder is not followed (it could lead anywhere,
/// also back up) and noted; devices, pipes and sockets are left out and noted. Each file is
/// written beside its place under another name and moved there when it is whole, so a failure
/// or a cancel leaves no half file and what was there stays. Times are kept, permission bits
/// too where the system has them.
///
/// The outcome of each item is in `ctl`'s progress; the error returned is for a copy that
/// could not begin.
pub fn pull(c: &Connection, sources: &[String], dest: &Path, decide: &dyn Fn(&Conflict) -> Answer, ctl: &Control) -> Result<()> {
    if !dest.is_dir() {
        bail!("{}: no such folder on this computer", dest.display());
    }
    ctl.start(sources.iter().map(|s| base(s).to_string()).collect());
    let mut sync = Some(Sync::open(c)?);
    ctl.watch(sync.as_ref().unwrap());
    let (mut todo, mut dirs) = (Vec::new(), Vec::new());
    for (n, source) in sources.iter().enumerate() {
        let Some(s) = sync.as_mut() else { break };
        if ctl.cancelled() {
            break;
        }
        let r = clean(source).and_then(|remote| {
            host_name(base(&remote))?;
            let e = s.stat(&remote)?.ok_or_else(|| anyhow!("not there"))?;
            let local = dest.join(base(&remote));
            walk_remote(s, &remote, &e, &local, n, &mut todo, &mut dirs, ctl)
        });
        if let Err(e) = r {
            ctl.item(n, |i| i.errors.push(format!("{source}: {e:#}")));
            again(c, ctl, &mut sync);
        }
    }
    ctl.edit(|p| p.phase = "copying");
    for (n, dir) in &dirs {
        if let Err(e) = std::fs::create_dir_all(dir) {
            ctl.item(*n, |i| i.errors.push(format!("{}: {e}", dir.display())));
        }
    }
    let mut bulk = bulk_for(c, ctl, todo.iter().map(|t| t.size).sum());
    for t in &todo {
        if sync.is_none() {
            break;
        }
        if ctl.cancelled() {
            break;
        }
        ctl.edit(|p| {
            p.current = t.remote.clone();
            p.items[t.item].state = "copying";
        });
        let left_out = |ctl: &Control| ctl.item(t.item, |i| i.bytes_total = i.bytes_total.saturating_sub(t.size));
        match t.local.symlink_metadata() {
            Ok(m) if m.is_dir() => {
                ctl.item(t.item, |i| i.errors.push(format!("{}: a folder of this name is in the way", t.local.display())));
                left_out(ctl);
                continue;
            }
            Ok(_) => match decide(&Conflict { from: t.remote.clone(), to: t.local.display().to_string(), upload: false }) {
                Answer::Overwrite => {}
                Answer::Skip => {
                    ctl.item(t.item, |i| i.skipped += 1);
                    left_out(ctl);
                    continue;
                }
                Answer::Cancel => {
                    ctl.cancel();
                    break;
                }
            },
            Err(_) => {}
        }
        let part = t.local.with_file_name(format!(".{}.scribbler-part", t.local.file_name().and_then(|n| n.to_str()).unwrap_or("file")));
        let mut got = 0u64;
        let r = loop {
        let over_network = bulk.is_some();
        let s = match bulk.as_mut() {
            Some(b) => &mut b.s,
            None => sync.as_mut().unwrap(),
        };
        ctl.watch(s);
        let r = (|| -> Result<()> {
            let mut f = std::fs::File::create(&part).map_err(|e| anyhow!("{}: {e}", t.local.display()))?;
            s.recv(&t.remote, &mut f, &mut |n| {
                ctl.item(t.item, |i| account(i, t.size, got, n));
                got += n;
                !ctl.cancelled()
            })?;
            f.flush()?;
            if t.mtime > 0 {
                let _ = f.set_modified(std::time::UNIX_EPOCH + Duration::from_secs(t.mtime as u64));
            }
            drop(f);
            #[cfg(unix)]
            if t.mode & 0o777 != 0 {
                use std::os::unix::fs::PermissionsExt;
                let _ = std::fs::set_permissions(&part, std::fs::Permissions::from_mode(t.mode & 0o777));
            }
            std::fs::rename(&part, &t.local).map_err(|e| anyhow!("{}: {e}", t.local.display()))
        })();
        match r {
            Err(e) if over_network && !ctl.cancelled() => {
                // the same file again, over the serial line
                fall_back(ctl, t.item, t.size, got, &e);
                got = 0;
                bulk = None;
            }
            r => break r,
        }
        };
        match r {
            Ok(()) => ctl.item(t.item, |i| {
                i.files += 1;
                settle(i, t.size, got);
            }),
            Err(e) => {
                let _ = std::fs::remove_file(&part);
                if ctl.cancelled() {
                    break;
                }
                ctl.item(t.item, |i| {
                    i.errors.push(format!("{}: {e:#}", t.remote));
                    settle(i, t.size, got);
                });
                again(c, ctl, &mut sync);
            }
        }
    }
    if let Some(s) = sync {
        s.quit();
    }
    ctl.finish(|files| format!("Stopped. {files} file(s) copied before that stay on this computer; the file that was being copied is not left half."));
    Ok(())
}

#[allow(clippy::too_many_arguments)]
fn walk_remote(s: &mut Sync, remote: &str, e: &Entry, local: &Path, item: usize, todo: &mut Vec<Todo>, dirs: &mut Vec<(usize, PathBuf)>, ctl: &Control) -> Result<()> {
    if ctl.cancelled() {
        bail!("stopped");
    }
    match e.kind() {
        "dir" => {
            dirs.push((item, local.to_path_buf()));
            let mut entries = s.list(remote)?;
            entries.sort_by(|a, b| a.name.cmp(&b.name));
            for child in entries {
                let path = join(remote, &child.name);
                if !child.name_ok {
                    ctl.item(item, |i| i.errors.push(format!("{path}: its name is not text (UTF-8) and cannot be asked for")));
                } else if let Err(e) = host_name(&child.name) {
                    ctl.item(item, |i| i.errors.push(format!("{path}: {e}")));
                } else {
                    walk_remote(s, &path, &child, &local.join(&child.name), item, todo, dirs, ctl)?;
                }
            }
        }
        "file" => {
            ctl.item(item, |i| {
                i.files_total += 1;
                i.bytes_total += e.size;
            });
            todo.push(Todo { item, remote: remote.to_string(), local: local.to_path_buf(), size: e.size, mode: e.mode, mtime: e.mtime });
        }
        "link" => {
            if s.list_raw(remote)?.is_some() {
                ctl.item(item, |i| i.notes.push(format!("{remote}: a link to a folder, not followed")));
            } else {
                // as the file it leads to (its size is not known before it comes; one that leads nowhere fails then)
                ctl.item(item, |i| i.files_total += 1);
                todo.push(Todo { item, remote: remote.to_string(), local: local.to_path_buf(), size: 0, mode: 0, mtime: 0 });
            }
        }
        _ => ctl.item(item, |i| i.notes.push(format!("{remote}: not a file or folder (a device, pipe or socket), left out"))),
    }
    Ok(())
}

/// Files and folders of this computer (`sources`) into the folder `dest` of the printer.
///
/// Folders are copied with all in them; a folder that is there is added to. A file that is
/// there is asked about (`decide`); the daemon then replaces it in place, so a failure or a
/// cancel in the middle of a file leaves neither the old nor the new one there whole (the old
/// daemon removes the half-written file; nocry-adbd removes it when it made it, and leaves one
/// it replaced cut short - from its source, not tried). A link to a file goes as the file it leads to; a link to a
/// folder is not followed and noted. Times are kept; of the permission bits the old daemon
/// keeps the owner's and gives group and others the same.
pub fn push(c: &Connection, sources: &[PathBuf], dest: &str, decide: &dyn Fn(&Conflict) -> Answer, ctl: &Control) -> Result<()> {
    let dest = clean(dest)?;
    let mut sync = Some(Sync::open(c)?);
    ctl.watch(sync.as_ref().unwrap());
    if sync.as_mut().unwrap().list_raw(&dest)?.is_none() {
        bail!("{dest}: no such folder on the printer");
    }
    let small = sync.as_ref().unwrap().small_sizes();
    ctl.start(sources.iter().map(|s| s.file_name().map(|n| n.to_string_lossy().to_string()).unwrap_or_else(|| s.display().to_string())).collect());
    let (mut todo, mut dirs) = (Vec::new(), Vec::new());
    for (n, source) in sources.iter().enumerate() {
        if ctl.cancelled() {
            break;
        }
        let r = match source.file_name().map(|name| name.to_str()) {
            Some(Some(name)) => walk_local(source, &join(&dest, name), n, small, &mut todo, &mut dirs, ctl),
            Some(None) => Err(anyhow!("its name is not text (UTF-8) and cannot be sent")),
            None => Err(anyhow!("not a file or folder with a name")),
        };
        if let Err(e) = r {
            ctl.item(n, |i| i.errors.push(format!("{}: {e:#}", source.display())));
        }
    }
    ctl.edit(|p| p.phase = "copying");
    // What is there already: each folder of the printer listed once. `fresh`: folders that
    // were not there (nothing in them to ask about); `blocked`: names taken by something else.
    let mut listed: HashMap<String, HashMap<String, u32>> = HashMap::new();
    let (mut fresh, mut blocked): (HashSet<String>, HashSet<String>) = Default::default();
    let mut there = |s: &mut Sync, dir: &str, name: &str| -> Result<Option<u32>> {
        if !listed.contains_key(dir) {
            let names = s.list_raw(dir)?.unwrap_or_default().into_iter().map(|e| (e.name, e.mode)).collect();
            listed.insert(dir.to_string(), names);
        }
        Ok(listed[dir].get(name).copied())
    };
    let mut make = Vec::new();
    for (n, dir) in &dirs {
        let Some(s) = sync.as_mut() else { break };
        let up = parent(dir);
        if fresh.contains(up) {
            fresh.insert(dir.clone());
            make.push(dir.clone());
        } else if blocked.contains(up) {
            blocked.insert(dir.clone());
        } else {
            match there(s, up, base(dir)) {
                Ok(None) => {
                    fresh.insert(dir.clone());
                    make.push(dir.clone());
                }
                Ok(Some(mode)) if mode & S_IFMT == S_IFDIR || mode & S_IFMT == S_IFLNK => {}
                Ok(Some(_)) => {
                    blocked.insert(dir.clone());
                    ctl.item(*n, |i| i.errors.push(format!("{dir}: something that is no folder has this name on the printer")));
                }
                Err(e) => {
                    ctl.item(*n, |i| i.errors.push(format!("{dir}: {e:#}")));
                    again(c, ctl, &mut sync);
                }
            }
        }
    }
    if sync.is_some() && !ctl.cancelled() {
        if let Err(e) = mkdirs(c, &make) {
            // (said once, with the first item: the files below then fail with the daemon's own words)
            ctl.item(dirs.first().map(|d| d.0).unwrap_or(0), |i| i.errors.push(format!("{e:#}")));
        }
    }
    let mut bulk = bulk_for(c, ctl, todo.iter().map(|t| t.size).sum());
    for t in &todo {
        let Some(s) = sync.as_mut() else { break };
        if ctl.cancelled() {
            break;
        }
        ctl.edit(|p| {
            p.current = t.local.display().to_string();
            p.items[t.item].state = "copying";
        });
        let left_out = |ctl: &Control| ctl.item(t.item, |i| i.bytes_total = i.bytes_total.saturating_sub(t.size));
        let up = parent(&t.remote);
        if blocked.contains(up) {
            left_out(ctl);
            continue;
        }
        let exists = if fresh.contains(up) { Ok(None) } else { there(s, up, base(&t.remote)) };
        match exists {
            Ok(None) => {}
            Ok(Some(mode)) if mode & S_IFMT == S_IFDIR => {
                ctl.item(t.item, |i| i.errors.push(format!("{}: a folder of this name is in the way on the printer", t.remote)));
                left_out(ctl);
                continue;
            }
            Ok(Some(_)) => match decide(&Conflict { from: t.local.display().to_string(), to: t.remote.clone(), upload: true }) {
                Answer::Overwrite => {}
                Answer::Skip => {
                    ctl.item(t.item, |i| i.skipped += 1);
                    left_out(ctl);
                    continue;
                }
                Answer::Cancel => {
                    ctl.cancel();
                    break;
                }
            },
            Err(e) => {
                ctl.item(t.item, |i| i.errors.push(format!("{}: {e:#}", t.remote)));
                left_out(ctl);
                again(c, ctl, &mut sync);
                continue;
            }
        }
        let mut sent = 0u64;
        let r = loop {
        let over_network = bulk.is_some();
        let s = match bulk.as_mut() {
            Some(b) => &mut b.s,
            None => sync.as_mut().unwrap(),
        };
        ctl.watch(s);
        let r = (|| -> Result<()> {
            let mut f = std::fs::File::open(&t.local).map_err(|e| anyhow!("{e}"))?;
            s.send(&t.remote, t.mode, t.mtime.clamp(0, u32::MAX as i64) as u32, &mut f, &mut |n| {
                ctl.item(t.item, |i| account(i, t.size, sent, n));
                sent += n;
                !ctl.cancelled()
            })?;
            Ok(())
        })();
        match r {
            Err(e) if over_network && !ctl.cancelled() => {
                // the same file again, over the serial line
                fall_back(ctl, t.item, t.size, sent, &e);
                sent = 0;
                bulk = None;
            }
            r => break r,
        }
        };
        match r {
            Ok(()) => ctl.item(t.item, |i| {
                i.files += 1;
                settle(i, t.size, sent);
            }),
            Err(e) => {
                if ctl.cancelled() {
                    break;
                }
                ctl.item(t.item, |i| {
                    i.errors.push(format!("{}: {e:#}", t.remote));
                    settle(i, t.size, sent);
                });
                again(c, ctl, &mut sync);
            }
        }
    }
    if let Some(s) = sync {
        s.quit();
    }
    ctl.finish(|files| format!("Stopped. {files} file(s) sent before that stay on the printer; the file that was being sent is not there whole (the printer's adb service removes it - or, where it replaced one, leaves it cut short - and what it replaced is gone)."));
    Ok(())
}

fn walk_local(local: &Path, remote: &str, item: usize, small: bool, todo: &mut Vec<Todo>, dirs: &mut Vec<(usize, String)>, ctl: &Control) -> Result<()> {
    if ctl.cancelled() {
        bail!("stopped");
    }
    clean(remote)?;
    let mut md = local.symlink_metadata().map_err(|e| anyhow!("{e}"))?;
    if md.file_type().is_symlink() {
        match std::fs::metadata(local) {
            Ok(m) if m.is_dir() => {
                ctl.item(item, |i| i.notes.push(format!("{}: a link to a folder, not followed", local.display())));
                return Ok(());
            }
            Ok(m) => md = m,
            Err(_) => {
                ctl.item(item, |i| i.notes.push(format!("{}: a link that leads nowhere, left out", local.display())));
                return Ok(());
            }
        }
    }
    if md.is_dir() {
        dirs.push((item, remote.to_string()));
        let mut children: Vec<PathBuf> = std::fs::read_dir(local).map_err(|e| anyhow!("{e}"))?.filter_map(|e| e.ok().map(|e| e.path())).collect();
        children.sort();
        for child in children {
            let r = match child.file_name().and_then(|n| n.to_str()) {
                Some(name) => walk_local(&child, &join(remote, name), item, small, todo, dirs, ctl),
                None => Err(anyhow!("its name is not text (UTF-8) and cannot be sent")),
            };
            if let Err(e) = r {
                if ctl.cancelled() {
                    bail!("stopped");
                }
                ctl.item(item, |i| i.errors.push(format!("{}: {e:#}", child.display())));
            }
        }
    } else if md.is_file() {
        if small && md.len() > u32::MAX as u64 {
            bail!("4 GiB or larger: the file protocol of the printer's adb service counts sizes in 32 bits, and this file is not sent to it");
        }
        #[cfg(unix)]
        let mode = {
            use std::os::unix::fs::PermissionsExt;
            md.permissions().mode() & 0o777
        };
        #[cfg(not(unix))]
        let mode = 0o644;
        let mtime = md.modified().ok().and_then(|t| t.duration_since(std::time::UNIX_EPOCH).ok()).map(|d| d.as_secs() as i64).unwrap_or(0);
        ctl.item(item, |i| {
            i.files_total += 1;
            i.bytes_total += md.len();
        });
        todo.push(Todo { item, remote: remote.to_string(), local: local.to_path_buf(), size: md.len(), mode, mtime });
    } else {
        ctl.item(item, |i| i.notes.push(format!("{}: not a file or folder (a device, pipe or socket), left out", local.display())));
    }
    Ok(())
}

#[cfg(test)]
mod tests;
