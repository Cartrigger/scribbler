//! The file protocol against a daemon inside the test: `adb::tests::fake_daemon_with` with a
//! "sync:" service and a shell over a pretend file system that behaves as the old daemon does
//! where it matters (SEND replaces and removes its half file when the stream goes; RECV
//! follows links; LIST of what is no folder is just DONE; no exit status from the shell) -
//! and, as the new one, with large messages, no sums, the second version of STAT and LIST
//! and the shell protocol's exit status (`printer(true)`). Most tests run both ways.

use super::*;
use crate::adb::tests::{fake_daemon_with, Handler, Services};
use crate::adb::{shell_packet, MAX_PAYLOAD, SHELL_EXIT, SHELL_STDERR, SHELL_STDOUT, VERSION, VERSION_SUMS};
use std::collections::BTreeMap;
use std::sync::Arc;

#[derive(Clone, Default)]
struct Node {
    mode: u32,
    data: Vec<u8>,
    mtime: u32,
    link: String,
    /// a size to claim instead of the data's (a file too large to hold in a test)
    claim: Option<u64>,
}

type Fs = Arc<Mutex<BTreeMap<String, Node>>>;

fn dir() -> Node {
    Node { mode: S_IFDIR | 0o755, mtime: 1_700_000_000, ..Default::default() }
}

fn file(data: &[u8]) -> Node {
    Node { mode: S_IFREG | 0o644, data: data.to_vec(), mtime: 1_700_000_100, ..Default::default() }
}

fn link(to: &str) -> Node {
    Node { mode: S_IFLNK | 0o777, link: to.to_string(), ..Default::default() }
}

fn children(fs: &BTreeMap<String, Node>, of: &str) -> Vec<(String, Node)> {
    fs.iter().filter(|(p, _)| p.as_str() != "/" && parent(p) == of).map(|(p, n)| (base(p).to_string(), n.clone())).collect()
}

/// The node a path leads to, one link followed.
fn through(fs: &BTreeMap<String, Node>, path: &str) -> Option<(String, Node)> {
    let n = fs.get(path)?;
    if n.mode & S_IFMT == S_IFLNK {
        return fs.get(&n.link).map(|t| (n.link.clone(), t.clone()));
    }
    Some((path.to_string(), n.clone()))
}

struct FakeSync {
    fs: Fs,
    v2: bool,
    buf: Vec<u8>,
    /// a SEND under way: the path, and whether it was refused
    taking: Option<(String, bool)>,
}

impl FakeSync {
    fn stat2(n: Option<&Node>, id: &[u8; 4], name: Option<&str>) -> Vec<u8> {
        let mut o = id.to_vec();
        o.extend_from_slice(&(if n.is_some() { 0u32 } else { 2 }).to_le_bytes());
        o.extend_from_slice(&[0u8; 16]);
        let (mode, size, time) = n.map(|n| (n.mode, n.claim.unwrap_or(n.data.len() as u64), n.mtime as u64)).unwrap_or((0, 0, 0));
        o.extend_from_slice(&mode.to_le_bytes());
        o.extend_from_slice(&[0u8; 12]);
        o.extend_from_slice(&size.to_le_bytes());
        o.extend_from_slice(&time.to_le_bytes());
        o.extend_from_slice(&time.to_le_bytes());
        o.extend_from_slice(&time.to_le_bytes());
        if let Some(name) = name {
            o.extend_from_slice(&(name.len() as u32).to_le_bytes());
            o.extend_from_slice(name.as_bytes());
        }
        o
    }

    fn stat1(n: Option<&Node>, id: &[u8; 4], name: Option<&str>) -> Vec<u8> {
        let mut o = id.to_vec();
        let (mode, size, time) = n.map(|n| (n.mode, n.claim.unwrap_or(n.data.len() as u64) as u32, n.mtime)).unwrap_or((0, 0, 0));
        for v in [mode, size, time] {
            o.extend_from_slice(&v.to_le_bytes());
        }
        if let Some(name) = name {
            o.extend_from_slice(&(name.len() as u32).to_le_bytes());
            o.extend_from_slice(name.as_bytes());
        }
        o
    }

    fn fail(text: &str) -> Vec<u8> {
        let mut o = b"FAIL".to_vec();
        o.extend_from_slice(&(text.len() as u32).to_le_bytes());
        o.extend_from_slice(text.as_bytes());
        o
    }

    fn feed(&mut self, bytes: &[u8]) -> (Vec<u8>, bool) {
        self.buf.extend_from_slice(bytes);
        let mut out = Vec::new();
        loop {
            if self.buf.len() < 8 {
                return (out, false);
            }
            let id: [u8; 4] = self.buf[..4].try_into().unwrap();
            let n = word(&self.buf, 4) as usize;
            if let Some((path, refused)) = self.taking.clone() {
                if &id == b"DONE" {
                    self.buf.drain(..8);
                    self.taking = None;
                    if !refused {
                        self.fs.lock().unwrap().get_mut(&path).unwrap().mtime = n as u32;
                        out.extend_from_slice(b"OKAY\0\0\0\0");
                    }
                    continue;
                }
                assert_eq!(&id, b"DATA");
                assert!(n <= DATA_MAX);
                if self.buf.len() < 8 + n {
                    return (out, false);
                }
                let data: Vec<u8> = self.buf.drain(..8 + n).skip(8).collect();
                if !refused {
                    let mut fs = self.fs.lock().unwrap();
                    if path.contains("nospace") {
                        fs.remove(&path);
                        self.taking = Some((path, true));
                        out.extend(FakeSync::fail("No space left on device"));
                    } else {
                        fs.get_mut(&path).unwrap().data.extend(data);
                    }
                }
                continue;
            }
            if &id == b"QUIT" {
                return (out, true);
            }
            if self.buf.len() < 8 + n {
                return (out, false);
            }
            let path = String::from_utf8(self.buf.drain(..8 + n).skip(8).collect()).unwrap();
            let mut fs = self.fs.lock().unwrap();
            match &id {
                b"STAT" => out.extend(FakeSync::stat1(fs.get(&path), b"STAT", None)),
                b"LST2" if self.v2 => out.extend(FakeSync::stat2(fs.get(&path), b"LST2", None)),
                b"LIST" | b"LIS2" => {
                    let v2 = &id == b"LIS2";
                    assert!(!v2 || self.v2);
                    let path = if path.len() > 1 { path.trim_end_matches('/').to_string() } else { path };
                    if let Some((at, n)) = through(&fs, &path).filter(|(_, n)| n.mode & S_IFMT == S_IFDIR) {
                        let mut all = vec![(".".to_string(), n.clone()), ("..".to_string(), n)];
                        all.extend(children(&fs, &at));
                        for (name, n) in all {
                            out.extend(if v2 { FakeSync::stat2(Some(&n), b"DNT2", Some(&name)) } else { FakeSync::stat1(Some(&n), b"DENT", Some(&name)) });
                        }
                    }
                    out.extend(b"DONE");
                    out.extend(vec![0u8; if v2 { 72 } else { 16 }]);
                }
                b"RECV" => match through(&fs, &path) {
                    None => out.extend(FakeSync::fail("No such file or directory")),
                    Some((_, n)) if n.mode & S_IFMT == S_IFDIR => out.extend(FakeSync::fail("Is a directory")),
                    Some((_, n)) => {
                        let breaks = path.contains("breaks");
                        let data = if breaks { &n.data[..n.data.len() / 2] } else { &n.data[..] };
                        for piece in data.chunks(DATA_MAX) {
                            out.extend(b"DATA");
                            out.extend((piece.len() as u32).to_le_bytes());
                            out.extend(piece);
                        }
                        if breaks {
                            out.extend(FakeSync::fail("Input/output error"));
                        } else {
                            out.extend(b"DONE\0\0\0\0");
                        }
                    }
                },
                b"SEND" => {
                    let (path, mode) = path.rsplit_once(',').unwrap();
                    let mode: u32 = mode.parse().unwrap();
                    if path.starts_with("/ro/") {
                        out.extend(FakeSync::fail("Read-only file system"));
                        self.taking = Some((path.to_string(), true));
                    } else {
                        // the folders above it, as the daemon makes them
                        let mut up = parent(path).to_string();
                        while up != "/" && !fs.contains_key(&up) {
                            fs.insert(up.clone(), dir());
                            up = parent(&up).to_string();
                        }
                        // (the old daemon gives group and others what the owner has)
                        let mode = mode | (mode >> 3 & 0o070) | (mode >> 6 & 0o007);
                        fs.insert(path.to_string(), Node { mode: S_IFREG | mode, ..Default::default() });
                        self.taking = Some((path.to_string(), false));
                    }
                }
                other => panic!("the fake daemon was asked {:?}", String::from_utf8_lossy(other)),
            }
        }
    }
}

impl Drop for FakeSync {
    /// The stream went in the middle of a file: the daemon removes what it wrote.
    fn drop(&mut self) {
        if let Some((path, false)) = self.taking.take() {
            self.fs.lock().unwrap().remove(&path);
        }
    }
}

/// A command's words as a shell reads them: single quotes, a backslash before a character outside them.
fn words(command: &str) -> Vec<String> {
    let (mut out, mut word, mut quoted, mut any) = (Vec::new(), String::new(), false, false);
    let mut chars = command.chars();
    while let Some(c) = chars.next() {
        match c {
            '\'' => {
                quoted = !quoted;
                any = true;
            }
            '\\' if !quoted => {
                word.extend(chars.next());
                any = true;
            }
            c if c.is_whitespace() && !quoted => {
                if any {
                    out.push(std::mem::take(&mut word));
                }
                any = false;
            }
            c => {
                word.push(c);
                any = true;
            }
        }
    }
    assert!(!quoted, "a quote left open in: {command}");
    if any {
        out.push(word);
    }
    out
}

/// The busybox commands this file uses, on the pretend file system: (what they write, their status).
fn shell(fs: &Fs, command: &str) -> (String, i32) {
    let mut fs = fs.lock().unwrap();
    if let Some(rest) = command.strip_prefix("cd -- ") {
        // link_targets' loop
        let (dir, rest) = rest.split_once(" && for f in").unwrap();
        let (names, rest) = rest.split_once("; do ").unwrap();
        assert_eq!(rest, "readlink -- \"$f\" || echo; done");
        let dir = words(dir).remove(0);
        return (words(names).iter().map(|n| fs.get(&join(&dir, n)).map(|n| n.link.clone()).unwrap_or_default()).collect::<Vec<_>>().join("\n"), 0);
    }
    let w = words(command);
    let w: Vec<&str> = w.iter().map(String::as_str).collect();
    let ro = |p: &str| p.starts_with("/ro/");
    match w.as_slice() {
        ["mkdir", "--", p] if ro(p) => (format!("mkdir: can't create directory '{p}': Read-only file system"), 1),
        ["mkdir", "--", p] if fs.contains_key(*p) => (format!("mkdir: can't create directory '{p}': File exists"), 1),
        ["mkdir", "--", p] => {
            fs.insert(p.to_string(), dir());
            (String::new(), 0)
        }
        ["mkdir", "-p", "--", paths @ ..] => {
            for p in paths {
                if ro(p) {
                    return (format!("mkdir: can't create directory '{p}': Read-only file system"), 1);
                }
                let mut p = p.to_string();
                while p != "/" && !fs.contains_key(&p) {
                    fs.insert(p.clone(), dir());
                    p = parent(&p).to_string();
                }
            }
            (String::new(), 0)
        }
        ["mv", "--", a, b] => {
            let moved: Vec<String> = fs.keys().filter(|k| k == a || k.starts_with(&format!("{a}/"))).cloned().collect();
            for k in moved {
                let n = fs.remove(&k).unwrap();
                fs.insert(format!("{b}{}", &k[a.len()..]), n);
            }
            (String::new(), 0)
        }
        ["rm", "-rf", "--", p] if ro(p) => (format!("rm: can't remove '{p}': Read-only file system"), 1),
        ["rm", "-rf", "--", p] => {
            fs.retain(|k, _| k != p && !k.starts_with(&format!("{p}/")));
            (String::new(), 0)
        }
        ["chmod", mode, "--", p] => match fs.get_mut(*p) {
            Some(n) => {
                n.mode = n.mode & S_IFMT | u32::from_str_radix(mode, 8).unwrap();
                (String::new(), 0)
            }
            None => (format!("chmod: {p}: No such file or directory"), 1),
        },
        ["df", "-Pk", "--", _] => ("Filesystem           1024-blocks    Used Available Capacity Mounted on\n/dev/by-name/rootfs_data    499656      2604    486568   1% /overlay".to_string(), 0),
        _ => panic!("the fake shell was given: {command}"),
    }
}

fn services(fs: &Fs, v2: bool) -> Services {
    let fs = fs.clone();
    Arc::new(move |service: &str| -> Option<Handler> {
        if service == "sync:" {
            let mut s = FakeSync { fs: fs.clone(), v2, buf: Vec::new(), taking: None };
            return Some(Box::new(move |bytes| s.feed(bytes)));
        }
        if v2 {
            // the shell protocol: the command as it is, what it wrote apart from its errors, its status
            let command = service.strip_prefix("shell,v2,raw:")?;
            let (out, status) = shell(&fs, command);
            let mut text = out.into_bytes();
            if !text.is_empty() {
                text.push(b'\n');
            }
            let mut packets = shell_packet(if status == 0 { SHELL_STDOUT } else { SHELL_STDERR }, &text);
            packets.extend(shell_packet(SHELL_EXIT, &[status as u8]));
            return Some(Box::new(move |_| (std::mem::take(&mut packets), true)));
        }
        let command = service.strip_prefix("shell:")?;
        // "( COMMAND ) 2>&1; echo "MARKER:$?"": the command's output as a terminal gives it, then the status
        let inner = command.strip_prefix("( ")?;
        let (inner, tail) = inner.rsplit_once(" ) 2>&1; echo \"")?;
        let marker = tail.strip_suffix(":$?\"")?;
        let (out, status) = shell(&fs, inner);
        let mut text = out.replace('\n', "\r\n");
        if !text.is_empty() {
            text.push_str("\r\n");
        }
        text.push_str(&format!("{marker}:{status}\r\n"));
        Some(Box::new(move |_| (std::mem::take(&mut text).into_bytes(), true)))
    })
}

/// A printer with some files, and a connection to it.
fn printer(v2: bool) -> (Fs, Connection) {
    let mut fs = BTreeMap::new();
    for d in ["/", "/data", "/data/gcodes", "/data/gcodes/sub", "/data/empty", "/ro", "/tmp"] {
        fs.insert(d.to_string(), dir());
    }
    fs.insert("/data/gcodes/benchy.gcode".into(), file(b"G28\nG1 X10\n"));
    fs.insert("/data/gcodes/sub/it's \"quoted\" - né.gcode".into(), file(&[7u8; 200_000]));
    fs.insert("/data/gcodes/sub/.hidden".into(), file(b""));
    fs.insert("/data/gcodes/to-file".into(), link("/data/gcodes/benchy.gcode"));
    fs.insert("/data/gcodes/to-dir".into(), link("/data"));
    fs.insert("/data/gcodes/to-nothing".into(), link("/gone"));
    fs.insert("/data/pipe".into(), Node { mode: 0o010644, ..Default::default() });
    let fs = Arc::new(Mutex::new(fs));
    // the new daemon's way (version without sums, 1 MiB a message, its features), or the old one's
    let (port, _) = if v2 {
        fake_daemon_with(VERSION, MAX_PAYLOAD, false, "device::ro.product.name=x;features=shell_v2,stat_v2,ls_v2", Some(services(&fs, true)))
    } else {
        fake_daemon_with(VERSION_SUMS, 4096, false, "device::", Some(services(&fs, false)))
    };
    (fs, Connection::connect(port).unwrap())
}

fn scratch(name: &str) -> PathBuf {
    let d = std::env::temp_dir().join(format!("scribbler-files-test-{}-{name}", std::process::id()));
    let _ = std::fs::remove_dir_all(&d);
    std::fs::create_dir_all(&d).unwrap();
    d
}

const NASTY: &[&str] = &[
    "plain", "two words", "it's", "''", "'", "a'b'c", "\"double\"", "$HOME", "`id`", "$(reboot)", "a;b", "a&b", "a|b", "back\\slash", "tab\there",
    "line\nfeed", "-rf", "--", "-", " lead", "trail ", "*", "?", "[x]", "~", "#", "né ü 日本 🙂", "a\\'b", "!bang", "%s", "{a,b}", "<in>", "\r",
];

#[test]
fn quoting() {
    assert_eq!(quote("it's").unwrap(), "'it'\\''s'");
    assert_eq!(quote("-rf").unwrap(), "'./-rf'");
    assert_eq!(quote("/a b").unwrap(), "'/a b'");
    assert!(quote("").is_err() && quote("a\0b").is_err());
    // each name comes back as one word, the same (but for the "./" before a dash)
    let line = NASTY.iter().map(|n| quote(n).unwrap()).collect::<Vec<_>>().join(" ");
    let back = words(&line);
    assert_eq!(back.len(), NASTY.len());
    for (name, word) in NASTY.iter().zip(&back) {
        assert_eq!(word.strip_prefix("./").filter(|_| name.starts_with('-')).unwrap_or(word), *name);
    }
}

/// The same through a real shell, where there is one.
#[cfg(unix)]
#[test]
fn quoting_as_sh_reads_it() {
    let line = NASTY.iter().map(|n| quote(n).unwrap()).collect::<Vec<_>>().join(" ");
    let Ok(out) = std::process::Command::new("sh").arg("-c").arg(format!("for a in {line}; do printf '%s\\0' \"$a\"; done")).output() else { return };
    assert!(out.status.success(), "{}", String::from_utf8_lossy(&out.stderr));
    let back: Vec<&[u8]> = out.stdout.split(|b| *b == 0).collect();
    assert_eq!(back.len(), NASTY.len() + 1);
    for (name, word) in NASTY.iter().zip(&back) {
        let word = std::str::from_utf8(word).unwrap();
        assert_eq!(word.strip_prefix("./").filter(|_| name.starts_with('-')).unwrap_or(word), *name);
    }
}

#[test]
fn paths_names_and_answers() {
    assert_eq!(clean("//a///b/").unwrap(), "/a/b");
    assert_eq!(clean("/").unwrap(), "/");
    assert!(clean("a/b").is_err() && clean("/a/../b").is_err() && clean("/a/./b").is_err() && clean("/a\0").is_err());
    assert!(clean(&format!("/{}", "x".repeat(1100))).is_err());
    assert_eq!((parent("/a/b"), parent("/a"), parent("/"), base("/a/b"), base("/"), join("/", "a"), join("/a", "b")), ("/a", "/", "/", "b", "", "/a".to_string(), "/a/b".to_string()));
    assert_eq!((mode_text(0o040755), mode_text(0o100644), mode_text(0o120777), mode_text(0o041777), mode_text(0o104755)),
               ("drwxr-xr-x".to_string(), "-rw-r--r--".to_string(), "lrwxrwxrwx".to_string(), "drwxrwxrwt".to_string(), "-rwsr-xr-x".to_string()));
    // names this computer cannot have
    for bad in ["", ".", "..", "a/b"] {
        assert!(host_name_for(bad, false).is_err());
    }
    for fine in ["a:b", "con", "x.", "a?b", "né 日本"] {
        assert!(host_name_for(fine, false).is_ok());
    }
    for bad in ["a:b", "con", "CON.txt", "com1", "LPT9.x", "x.", "x ", "a?b", "a\\b", "a\tb", "a<b", "q\"q"] {
        assert!(host_name_for(bad, true).is_err(), "{bad}");
    }
    for fine in ["né 日本", "com0", "console", "a.b.c", ".hidden", "it's"] {
        assert!(host_name_for(fine, true).is_ok(), "{fine}");
    }
    // df, as busybox writes it (-P: one line for each file system)
    assert_eq!(space_from("Filesystem           1024-blocks    Used Available Capacity Mounted on\n/dev/by-name/rootfs_data    499656      2604    486568   1% /overlay").unwrap(), (499656 * 1024, 486568 * 1024));
    assert_eq!(space_from("Filesystem 1K-blocks Used Available Use% Mounted on\n/dev/by-name/UDISK\n   5520332 33884 5470064 1% /mnt/UDISK").unwrap().1, 5470064 * 1024);
    assert!(space_from("df: /x: No such file or directory").is_err());
    // a command's end: the marker's last appearance counts, the terminal's CR LF is undone
    assert_eq!(ended("a\r\nb\r\nM-1:0\r\n", "M-1").unwrap(), ("a\nb".to_string(), 0));
    assert_eq!(ended("rm: can't remove 'x': Read-only file system\r\nM-1:1\r\n", "M-1").unwrap(), ("rm: can't remove 'x': Read-only file system".to_string(), 1));
    assert_eq!(ended("M-1:7 is in the output\nM-1:0\n", "M-1").unwrap().1, 0);
    assert!(ended("half an answ", "M-1").is_err() && ended("M-1:\n", "M-1").is_err());
}

#[test]
fn stat_and_list() {
    let (_fs, c) = printer(false);
    let mut s = Sync::open(&c).unwrap();
    assert!(s.small_sizes());
    let e = s.stat("/data/gcodes/benchy.gcode").unwrap().unwrap();
    assert_eq!((e.kind(), e.size, e.mtime, e.mode & 0o777), ("file", 11, 1_700_000_100, 0o644));
    assert_eq!(s.stat("/data/gcodes").unwrap().unwrap().kind(), "dir");
    assert_eq!(s.stat("/data/gcodes/to-dir").unwrap().unwrap().kind(), "link");
    assert_eq!(s.stat("/data/pipe").unwrap().unwrap().kind(), "other");
    assert!(s.stat("/nothing").unwrap().is_none());
    let names = |l: Vec<Entry>| l.into_iter().map(|e| e.name).collect::<Vec<_>>();
    assert_eq!(names(s.list("/data/gcodes").unwrap()), ["benchy.gcode", "sub", "to-dir", "to-file", "to-nothing"]);
    assert_eq!(names(s.list("/").unwrap()), ["data", "ro", "tmp"]);
    assert!(s.list("/data/empty").unwrap().is_empty());
    // a link to a folder lists as that folder
    assert_eq!(names(s.list("/data/gcodes/to-dir").unwrap()), ["empty", "gcodes", "pipe"]);
    for (path, why) in [("/nothing", "no such folder"), ("/data/gcodes/benchy.gcode", "not a folder"), ("/data/gcodes/to-file", "leads to no folder")] {
        let e = s.list(path).unwrap_err().to_string();
        assert!(e.contains(why), "{e}");
    }
    // the stream is still good for the next question, and several streams go side by side
    let mut t = Sync::open(&c).unwrap();
    assert_eq!(t.stat("/tmp").unwrap().unwrap().kind(), "dir");
    assert_eq!(s.stat("/tmp").unwrap().unwrap().kind(), "dir");
    s.quit();
    // with targets, as the window shows it
    let l = list(&c, "/data/gcodes/").unwrap();
    assert_eq!((l.path.as_str(), l.entries.len()), ("/data/gcodes", 5));
    assert_eq!((l.targets["to-dir"].as_str(), l.targets["to-file"].as_str(), l.targets["to-nothing"].as_str()), ("/data", "/data/gcodes/benchy.gcode", "/gone"));
    assert_eq!(count(&c, "/data", 1000).unwrap(), (11, false));
    assert_eq!(count(&c, "/data", 4).unwrap(), (4, true));
    assert_eq!(count(&c, "/data/gcodes/benchy.gcode", 10).unwrap(), (1, false));
}

#[test]
fn the_second_version_where_the_daemon_has_it() {
    let (fs, c) = printer(true);
    assert!(c.has("stat_v2") && c.has("ls_v2") && !c.has("nothing"));
    fs.lock().unwrap().insert("/data/huge.img".into(), Node { claim: Some(5 << 30), ..file(b"") });
    let mut s = Sync::open(&c).unwrap();
    assert!(!s.small_sizes());
    assert_eq!(s.stat("/data/huge.img").unwrap().unwrap().size, 5 << 30);
    assert!(s.stat("/nothing").unwrap().is_none());
    let l = s.list("/data").unwrap();
    assert_eq!(l.iter().map(|e| (e.name.as_str(), e.kind(), e.size)).collect::<Vec<_>>(), [("empty", "dir", 0), ("gcodes", "dir", 0), ("huge.img", "file", 5 << 30), ("pipe", "other", 0)]);
    assert!(s.list("/nothing").is_err());
    // the first version wraps such a size
    let (fs, c) = printer(false);
    fs.lock().unwrap().insert("/data/huge.img".into(), Node { claim: Some(5 << 30), ..file(b"") });
    assert_eq!(stat(&c, "/data/huge.img").unwrap().unwrap().size, 1 << 30);
}

#[test]
fn shell_commands() {
    shell_commands_with(false);
    shell_commands_with(true);
}

fn shell_commands_with(v2: bool) {
    let (fs, c) = printer(v2);
    let has = |p: &str| fs.lock().unwrap().contains_key(p);
    mkdir(&c, "/data/new one").unwrap();
    assert!(has("/data/new one"));
    // the command's own words come back when it fails
    assert_eq!(mkdir(&c, "/data/new one").unwrap_err().to_string(), "mkdir: can't create directory '/data/new one': File exists");
    assert!(mkdir(&c, "/ro/x").unwrap_err().to_string().contains("Read-only file system"));
    mkdirs(&c, &["/data/a/b/c".to_string(), "/data/it's".to_string()]).unwrap();
    assert!(has("/data/a/b") && has("/data/it's"));
    rename(&c, "/data/it's", "/data/-dash 'n' \"quotes\"").unwrap();
    assert!(has("/data/-dash 'n' \"quotes\"") && !has("/data/it's"));
    // not onto something that is there, not what is not there
    assert!(rename(&c, "/data/a", "/data/gcodes").unwrap_err().to_string().contains("already"));
    assert!(rename(&c, "/data/nothing", "/data/x").unwrap_err().to_string().contains("not there"));
    rename(&c, "/data/gcodes/sub", "/data/moved").unwrap();
    assert!(has("/data/moved/.hidden") && !has("/data/gcodes/sub"));
    remove(&c, "/data/moved").unwrap();
    assert!(!has("/data/moved") && !has("/data/moved/.hidden"));
    remove(&c, "/data/gcodes/benchy.gcode").unwrap();
    assert!(!has("/data/gcodes/benchy.gcode"));
    assert!(remove(&c, "/ro/x").unwrap_err().to_string().contains("rm: can't remove '/ro/x': Read-only file system"));
    for never in ["/", "//", "relative", "/a/..", ""] {
        assert!(remove(&c, never).is_err(), "{never}");
    }
    chmod(&c, "/data/pipe", 0o600).unwrap();
    assert_eq!(fs.lock().unwrap()["/data/pipe"].mode & 0o777, 0o600);
    assert_eq!(space(&c, "/data").unwrap(), (499656 * 1024, 486568 * 1024));
}

fn tree(root: &Path) -> BTreeMap<String, Vec<u8>> {
    let mut out = BTreeMap::new();
    let mut todo = vec![root.to_path_buf()];
    while let Some(d) = todo.pop() {
        for e in std::fs::read_dir(&d).unwrap() {
            let p = e.unwrap().path();
            let name = p.strip_prefix(root).unwrap().to_string_lossy().replace('\\', "/");
            if p.is_symlink() && !p.is_file() {
                // (links to folders and to nothing: neither side copies them)
            } else if p.is_dir() {
                out.insert(format!("{name}/"), Vec::new());
                todo.push(p);
            } else {
                out.insert(name, std::fs::read(&p).unwrap());
            }
        }
    }
    out
}

#[test]
fn folders_there_and_back() {
    folders_there_and_back_with(false);
    folders_there_and_back_with(true);
}

fn folders_there_and_back_with(v2: bool) {
    let (fs, c) = printer(v2);
    let here = scratch(&format!("there-and-back-{v2}"));
    let src = here.join("my tree");
    std::fs::create_dir_all(src.join("deep/er")).unwrap();
    std::fs::create_dir_all(src.join("empty")).unwrap();
    let big: Vec<u8> = (0..300_000u32).map(|n| (n * 7 + n / 251) as u8).collect();
    std::fs::write(src.join("big.bin"), &big).unwrap();
    std::fs::write(src.join("deep/it's \"q\" né 日本.txt"), b"hello").unwrap();
    std::fs::write(src.join("deep/er/-dash"), b"").unwrap();
    std::fs::write(here.join("single.gcode"), b"G28\n").unwrap();
    #[cfg(unix)]
    {
        std::os::unix::fs::symlink("big.bin", src.join("to-big")).unwrap();
        std::os::unix::fs::symlink("deep", src.join("to-deep")).unwrap();
        std::os::unix::fs::symlink("nowhere", src.join("to-nowhere")).unwrap();
    }
    let never = |_: &Conflict| -> Answer { panic!("nothing is there to ask about") };
    let ctl = Control::new();
    push(&c, &[src.clone(), here.join("single.gcode"), here.join("not there")], "/tmp", &never, &ctl).unwrap();
    let p = ctl.progress();
    assert_eq!((p.phase, p.cancelled, p.fatal.as_str()), ("done", false, ""));
    let links = if cfg!(unix) { 1 } else { 0 };
    assert_eq!((p.items[0].state, p.items[0].files, p.items[0].files_total, p.items[0].bytes), ("done", 3 + links, 3 + links, 300_005 + links * 300_000));
    assert_eq!(p.items[0].notes.len() as u64, links * 2, "{:?}", p.items[0].notes);
    assert_eq!((p.items[1].state, p.items[1].files, p.items[1].bytes, p.items[1].bytes_total), ("done", 1, 4, 4));
    assert_eq!(p.items[2].state, "failed");
    assert_eq!(p.bytes().0, p.bytes().1);
    {
        let fs = fs.lock().unwrap();
        assert_eq!(fs["/tmp/my tree/big.bin"].data, big);
        assert_eq!(fs["/tmp/my tree/deep/it's \"q\" né 日本.txt"].data, b"hello");
        assert!(fs.contains_key("/tmp/my tree/deep/er/-dash") && fs["/tmp/my tree/empty"].mode & S_IFMT == S_IFDIR);
        assert_eq!(fs["/tmp/single.gcode"].data, b"G28\n");
        // the file's time went with it
        let t = std::fs::metadata(here.join("single.gcode")).unwrap().modified().unwrap().duration_since(std::time::UNIX_EPOCH).unwrap().as_secs();
        assert_eq!(fs["/tmp/single.gcode"].mtime as u64, t);
        // a link to a file went as the file, one to a folder did not go
        assert_eq!(fs.contains_key("/tmp/my tree/to-big"), cfg!(unix));
        assert!(!fs.contains_key("/tmp/my tree/to-deep") && !fs.contains_key("/tmp/my tree/to-nowhere"));
    }
    // and back, with what the printer had
    let back = here.join("back");
    std::fs::create_dir(&back).unwrap();
    let ctl = Control::new();
    pull(&c, &["/tmp/my tree".to_string(), "/data/gcodes".to_string(), "/data/pipe".to_string(), "/nothing".to_string()], &back, &never, &ctl).unwrap();
    let p = ctl.progress();
    assert_eq!(p.items.iter().map(|i| i.state).collect::<Vec<_>>(), ["done", "failed", "done", "failed"], "{p:?}");
    assert_eq!(tree(&back.join("my tree")), tree(&src));
    let got = tree(&back.join("gcodes"));
    assert_eq!(got.keys().map(String::as_str).collect::<Vec<_>>(), ["benchy.gcode", "sub/", "sub/.hidden", "sub/it's \"quoted\" - né.gcode", "to-file"]);
    // a link to a file came as the file; the one to a folder is noted, the one to nothing is an error in the daemon's words
    assert_eq!(got["to-file"], b"G28\nG1 X10\n");
    assert!(p.items[1].notes[0].contains("to-dir: a link to a folder, not followed"), "{:?}", p.items[1]);
    assert!(p.items[1].errors[0].contains("to-nothing: No such file or directory"), "{:?}", p.items[1]);
    assert!(p.items[2].notes[0].contains("not a file or folder"));
    assert!(p.items[3].errors[0].contains("not there"));
    assert_eq!((p.bytes().0, p.bytes().1), (300_005 + links * 300_000 + 200_000 + 22, p.bytes().0));
    // the time came along, and no half-written names are left
    let t = std::fs::metadata(back.join("gcodes/benchy.gcode")).unwrap().modified().unwrap().duration_since(std::time::UNIX_EPOCH).unwrap().as_secs();
    assert_eq!(t, 1_700_000_100);
    assert!(!tree(&back).keys().any(|k| k.contains("scribbler-part")));
    let _ = std::fs::remove_dir_all(&here);
}

#[test]
fn files_that_are_there_already() {
    files_that_are_there_already_with(false);
    files_that_are_there_already_with(true);
}

fn files_that_are_there_already_with(v2: bool) {
    let (fs, c) = printer(v2);
    let here = scratch(&format!("already-{v2}"));
    std::fs::write(here.join("benchy.gcode"), b"mine").unwrap();
    std::fs::create_dir(here.join("sub")).unwrap();
    std::fs::write(here.join("sub/.hidden"), b"mine too").unwrap();
    std::fs::write(here.join("gcodes"), b"a file where a folder is").unwrap();
    let asked = Mutex::new(Vec::new());
    let answer = |a: Answer| {
        let asked = &asked;
        move |c: &Conflict| {
            asked.lock().unwrap().push(c.clone());
            a
        }
    };
    // to the printer: asked for each file that is there; a folder that is there is added to
    let ctl = Control::new();
    push(&c, &[here.join("benchy.gcode"), here.join("sub")], "/data/gcodes", &answer(Answer::Skip), &ctl).unwrap();
    let p = ctl.progress();
    assert_eq!(p.items.iter().map(|i| (i.state, i.files, i.skipped)).collect::<Vec<_>>(), [("skipped", 0, 1), ("skipped", 0, 1)]);
    assert_eq!(asked.lock().unwrap().iter().map(|c| (c.to.clone(), c.upload)).collect::<Vec<_>>(), [("/data/gcodes/benchy.gcode".to_string(), true), ("/data/gcodes/sub/.hidden".to_string(), true)]);
    assert_eq!(fs.lock().unwrap()["/data/gcodes/benchy.gcode"].data, b"G28\nG1 X10\n");
    assert_eq!(p.bytes(), (0, 0));
    let ctl = Control::new();
    push(&c, &[here.join("benchy.gcode"), here.join("sub")], "/data/gcodes", &answer(Answer::Overwrite), &ctl).unwrap();
    assert_eq!(ctl.progress().items.iter().map(|i| (i.state, i.files)).collect::<Vec<_>>(), [("done", 1), ("done", 1)]);
    assert_eq!(fs.lock().unwrap()["/data/gcodes/benchy.gcode"].data, b"mine");
    assert_eq!(fs.lock().unwrap()["/data/gcodes/sub/.hidden"].data, b"mine too");
    // a file where the printer has a folder, a folder where it has a file: said, nothing replaced
    let ctl = Control::new();
    std::fs::create_dir(here.join("benchy")).unwrap();
    std::fs::rename(here.join("benchy.gcode"), here.join("benchy/x")).unwrap();
    fs.lock().unwrap().insert("/data/benchy".into(), file(b"in the way"));
    push(&c, &[here.join("gcodes"), here.join("benchy")], "/data", &answer(Answer::Overwrite), &ctl).unwrap();
    let p = ctl.progress();
    assert!(p.items[0].errors[0].contains("a folder of this name is in the way"), "{p:?}");
    assert!(p.items[1].errors[0].contains("something that is no folder has this name"), "{p:?}");
    assert_eq!(fs.lock().unwrap()["/data/benchy"].data, b"in the way");
    // from the printer: "cancel" at the first question stops it all
    asked.lock().unwrap().clear();
    let ctl = Control::new();
    pull(&c, &["/data/gcodes/sub".to_string(), "/data/gcodes/benchy.gcode".to_string()], &here, &answer(Answer::Cancel), &ctl).unwrap();
    let p = ctl.progress();
    assert_eq!((p.cancelled, p.items[0].state, p.items[1].state, asked.lock().unwrap().len()), (true, "cancelled", "cancelled", 1));
    assert!(p.left.contains("Stopped"));
    assert_eq!(std::fs::read(here.join("sub/.hidden")).unwrap(), b"mine too");
    // ... "skip" leaves what is here and brings the rest, "overwrite" replaces
    let ctl = Control::new();
    fs.lock().unwrap().get_mut("/data/gcodes/sub/.hidden").unwrap().data = b"the printer's".to_vec();
    pull(&c, &["/data/gcodes/sub".to_string()], &here, &answer(Answer::Skip), &ctl).unwrap();
    assert_eq!((ctl.progress().items[0].state, ctl.progress().items[0].files, ctl.progress().items[0].skipped), ("done", 1, 1));
    assert_eq!((std::fs::read(here.join("sub/.hidden")).unwrap().as_slice(), std::fs::read(here.join("sub/it's \"quoted\" - né.gcode")).unwrap().len()), (&b"mine too"[..], 200_000));
    let ctl = Control::new();
    pull(&c, &["/data/gcodes/sub".to_string()], &here, &answer(Answer::Overwrite), &ctl).unwrap();
    assert_eq!(std::fs::read(here.join("sub/.hidden")).unwrap(), b"the printer's");
    // a folder from the printer where a file is here
    let ctl = Control::new();
    pull(&c, &["/data/gcodes".to_string()], &here, &answer(Answer::Overwrite), &ctl).unwrap();
    assert_eq!(ctl.progress().items[0].state, "failed");
    assert_eq!(std::fs::read(here.join("gcodes")).unwrap(), b"a file where a folder is");
    let _ = std::fs::remove_dir_all(&here);
}

#[test]
fn a_failure_in_the_middle() {
    a_failure_in_the_middle_with(false);
    a_failure_in_the_middle_with(true);
}

fn a_failure_in_the_middle_with(v2: bool) {
    let (fs, c) = printer(v2);
    let here = scratch(&format!("failure-{v2}"));
    let never = |_: &Conflict| -> Answer { panic!("nothing is there to ask about") };
    // from the printer: a file that breaks half way, between two that are fine
    {
        let mut fs = fs.lock().unwrap();
        fs.insert("/data/set".into(), dir());
        fs.insert("/data/set/a".into(), file(&[1u8; 100_000]));
        fs.insert("/data/set/b-breaks".into(), file(&[2u8; 400_000]));
        fs.insert("/data/set/c".into(), file(&[3u8; 100_000]));
    }
    let ctl = Control::new();
    pull(&c, &["/data/set".to_string()], &here, &never, &ctl).unwrap();
    let p = ctl.progress();
    assert_eq!((p.items[0].state, p.items[0].files, p.items[0].files_total), ("failed", 2, 3));
    assert_eq!(p.items[0].errors, ["/data/set/b-breaks: Input/output error"]);
    assert_eq!(tree(&here).keys().map(String::as_str).collect::<Vec<_>>(), ["set/", "set/a", "set/c"]);
    assert_eq!(std::fs::read(here.join("set/c")).unwrap(), [3u8; 100_000]);
    assert_eq!(p.bytes(), (400_000, 400_000));
    // to the printer: a place that cannot be written to (the daemon says so at once), a
    // device that fills up in the middle, and a file that is fine after them
    // (large enough to be in the middle of it when the connection goes below, with 1 MiB a message too)
    let large = if v2 { 40_000_000 } else { 3_000_000 };
    std::fs::write(here.join("large"), vec![9u8; large]).unwrap();
    std::fs::write(here.join("nospace"), vec![9u8; 500_000]).unwrap();
    std::fs::write(here.join("fine"), b"fine").unwrap();
    let ctl = Control::new();
    push(&c, &[here.join("large")], "/ro", &never, &ctl).unwrap();
    let p = ctl.progress();
    assert_eq!((p.items[0].state, p.items[0].errors.clone()), ("failed", vec!["/ro/large: Read-only file system".to_string()]));
    // (it was not all sent first)
    assert!(p.items[0].bytes < large as u64, "{}", p.items[0].bytes);
    let ctl = Control::new();
    push(&c, &[here.join("nospace"), here.join("fine")], "/tmp", &never, &ctl).unwrap();
    let p = ctl.progress();
    assert_eq!((p.items[0].state, p.items[0].errors.clone()), ("failed", vec!["/tmp/nospace: No space left on device".to_string()]));
    assert_eq!((p.items[1].state, p.fatal.as_str()), ("done", ""));
    assert!(!fs.lock().unwrap().contains_key("/tmp/nospace") && fs.lock().unwrap()["/tmp/fine"].data == b"fine");
    // no such folder to copy into: said before anything is done
    assert!(push(&c, &[here.join("fine")], "/data/nothing", &never, &Control::new()).unwrap_err().to_string().contains("no such folder on the printer"));
    assert!(pull(&c, &["/tmp/fine".to_string()], &here.join("nothing"), &never, &Control::new()).is_err());
    // a file of 4 GiB or more is not sent to a daemon that counts in 32 bits (a sparse file: no such space is used);
    // to the new one it would be (not tried here: 4 GiB through the test)
    if let Some(f) = (!v2).then(|| std::fs::File::create(here.join("huge")).ok()).flatten() {
        if f.set_len(u32::MAX as u64 + 1).is_ok() {
            let ctl = Control::new();
            push(&c, &[here.join("huge")], "/tmp", &never, &ctl).unwrap();
            assert!(ctl.progress().items[0].errors[0].contains("4 GiB or larger"), "{:?}", ctl.progress());
            assert!(!fs.lock().unwrap().contains_key("/tmp/huge"));
        }
    }
    // the connection goes in the middle of a copy: it ends with that said, and does not hang
    let ctl = Arc::new(Control::new());
    let (c2, ctl2) = (c.clone(), ctl.clone());
    let closer = std::thread::spawn(move || {
        while ctl2.progress().bytes().0 < 200_000 {
            std::thread::sleep(Duration::from_millis(1));
        }
        c2.close();
    });
    push(&c, &[here.join("large"), here.join("fine")], "/tmp", &|_| Answer::Overwrite, &ctl).unwrap();
    closer.join().unwrap();
    let p = ctl.progress();
    assert!(p.fatal.contains("the connection to the printer ended"), "{p:?}");
    assert_eq!((p.items[0].state, p.items[1].state, p.cancelled), ("failed", "failed", false));
    let _ = std::fs::remove_dir_all(&here);
}

#[test]
fn a_cancel() {
    a_cancel_with(false);
    a_cancel_with(true);
}

fn a_cancel_with(v2: bool) {
    let (fs, c) = printer(v2);
    let here = scratch(&format!("cancel-{v2}"));
    std::fs::write(here.join("first"), b"first").unwrap();
    std::fs::write(here.join("large"), vec![9u8; 6_000_000]).unwrap();
    std::fs::write(here.join("last"), b"last").unwrap();
    fs.lock().unwrap().insert("/tmp/large".into(), file(b"what was there"));
    let cancel_at = |ctl: &Arc<Control>, bytes: u64| {
        let ctl = ctl.clone();
        std::thread::spawn(move || {
            while ctl.progress().bytes().0 < bytes {
                std::thread::sleep(Duration::from_millis(1));
            }
            ctl.cancel();
        })
    };
    // to the printer, in the middle of the large file
    let ctl = Arc::new(Control::new());
    let t = cancel_at(&ctl, 300_000);
    push(&c, &[here.join("first"), here.join("large"), here.join("last")], "/tmp", &|_| Answer::Overwrite, &ctl).unwrap();
    t.join().unwrap();
    let p = ctl.progress();
    assert_eq!((p.cancelled, p.fatal.as_str()), (true, ""));
    assert_eq!(p.items.iter().map(|i| i.state).collect::<Vec<_>>(), ["done", "cancelled", "cancelled"]);
    assert!(p.items[1].bytes >= 300_000 && p.items[1].bytes < 6_000_000);
    assert!(p.left.contains("1 file(s) sent before that stay on the printer"), "{}", p.left);
    // what went before stays; the daemon took the half file away (and what it replaced is gone)
    for _ in 0..200 {
        if !fs.lock().unwrap().contains_key("/tmp/large") {
            break;
        }
        std::thread::sleep(Duration::from_millis(10));
    }
    assert!(fs.lock().unwrap().contains_key("/tmp/first") && !fs.lock().unwrap().contains_key("/tmp/large") && !fs.lock().unwrap().contains_key("/tmp/last"));
    // the connection is as good as before
    assert_eq!(stat(&c, "/tmp/first").unwrap().unwrap().size, 5);
    // from the printer, in the middle of the large file: no half file here, what was here stays
    fs.lock().unwrap().insert("/tmp/large".into(), file(&vec![5u8; 6_000_000]));
    let back = here.join("back");
    std::fs::create_dir(&back).unwrap();
    std::fs::write(back.join("large"), b"what was here").unwrap();
    let ctl = Arc::new(Control::new());
    let t = cancel_at(&ctl, 300_000);
    pull(&c, &["/tmp/first".to_string(), "/tmp/large".to_string()], &back, &|_| Answer::Overwrite, &ctl).unwrap();
    t.join().unwrap();
    let p = ctl.progress();
    assert_eq!((p.cancelled, p.items[0].state, p.items[1].state), (true, "done", "cancelled"));
    assert_eq!(tree(&back).into_iter().map(|(k, v)| (k, v.len())).collect::<Vec<_>>(), [("first".to_string(), 5), ("large".to_string(), 13)]);
    // a cancel before it began
    let ctl = Control::new();
    ctl.cancel();
    pull(&c, &["/tmp/first".to_string()], &back, &|_| Answer::Overwrite, &ctl).unwrap();
    assert!(ctl.progress().cancelled);
    assert_eq!(stat(&c, "/tmp/first").unwrap().unwrap().size, 5);
    let _ = std::fs::remove_dir_all(&here);
}
