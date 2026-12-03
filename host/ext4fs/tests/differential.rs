//! This crate against e2fsprogs, where that is installed (the tests skip themselves where it is
//! not): on file systems made by mke2fs with each set of features seen on the printers, a
//! seeded random sequence of changes is made through the crate - and some through debugfs -
//! and after every batch
//!   - `e2fsck -fn` must find nothing,
//!   - the crate must read back exactly what a model in memory says is there,
//!   - debugfs must read back the same (`rdump` for contents and links, `ls -p` for modes, owners
//!     and sizes).
//!
//! More by hand: EXT4FS_TEST_SEED=n EXT4FS_TEST_OPS=n cargo test -p ext4fs --test differential

use ext4fs::{ErrorKind, FileKind, Fs, Part};
use std::collections::BTreeMap;
use std::path::{Path, PathBuf};
use std::process::Command;

fn tool(name: &str) -> Option<PathBuf> {
    ["/usr/sbin", "/sbin", "/usr/bin", "/opt/homebrew/opt/e2fsprogs/sbin", "/usr/local/opt/e2fsprogs/sbin"].iter().map(|d| Path::new(d).join(name)).find(|p| p.is_file())
}

struct Tools {
    mke2fs: PathBuf,
    e2fsck: PathBuf,
    debugfs: PathBuf,
}

fn tools() -> Option<Tools> {
    match (tool("mke2fs"), tool("e2fsck"), tool("debugfs")) {
        (Some(mke2fs), Some(e2fsck), Some(debugfs)) => Some(Tools { mke2fs, e2fsck, debugfs }),
        _ => {
            eprintln!("no e2fsprogs here: not tried");
            None
        }
    }
}

struct Rng(u64);

impl Rng {
    fn next(&mut self) -> u64 {
        self.0 ^= self.0 << 13;
        self.0 ^= self.0 >> 7;
        self.0 ^= self.0 << 17;
        self.0
    }
    fn below(&mut self, n: u64) -> u64 {
        self.next() % n.max(1)
    }
    fn chance(&mut self, percent: u64) -> bool {
        self.below(100) < percent
    }
}

#[derive(Clone, Debug, PartialEq)]
enum Node {
    Dir,
    File(Vec<u8>),
    Link(Vec<u8>),
    Device(u16, u32, u32),
}

#[derive(Clone, Debug)]
struct Entry {
    node: Node,
    /// permission bits
    mode: u16,
    uid: u32,
    gid: u32,
}

/// What must be in the file system: every path but "/" and lost+found.
type Model = BTreeMap<String, Entry>;

struct Run<'a> {
    t: &'a Tools,
    image: PathBuf,
    dir: PathBuf,
    model: Model,
    rng: Rng,
    bs: usize,
    what: String,
    ops: usize,
    full: usize,
}

fn open(image: &Path) -> Fs {
    let mut fs = Fs::open_rw(Box::new(Part::open(image, 0, None, true).unwrap())).unwrap();
    fs.set_now(1_780_000_000);
    fs
}

impl Run<'_> {
    fn name(&mut self) -> String {
        const C: &[u8] = b"abcdefghijklmnopqrstuvwxyzABCDEFGH0123456789._-+";
        let len = match self.rng.below(20) {
            0 => 1,
            1 => 255,
            2 => 60 + self.rng.below(100),
            _ => 2 + self.rng.below(22),
        };
        let mut s: String = (0..len).map(|_| C[self.rng.below(C.len() as u64) as usize] as char).collect();
        if s.starts_with(['.', '-']) || s == "lost+found" {
            s.replace_range(0..1, "x");
        }
        s
    }

    fn dirs(&self) -> Vec<String> {
        std::iter::once(String::new()).chain(self.model.iter().filter(|(_, e)| e.node == Node::Dir).map(|(p, _)| p.clone())).collect()
    }

    fn pick(&mut self, f: impl Fn(&Entry) -> bool) -> Option<String> {
        let all: Vec<&String> = self.model.iter().filter(|(_, e)| f(e)).map(|(p, _)| p).collect();
        if all.is_empty() { None } else { Some(all[self.rng.below(all.len() as u64) as usize].clone()) }
    }

    fn new_path(&mut self) -> String {
        let dirs = self.dirs();
        let d = dirs[self.rng.below(dirs.len() as u64) as usize].clone();
        format!("{d}/{}", self.name())
    }

    /// Contents of many kinds: empty, tiny, around the block size and the limits of a block
    /// map's levels, large; whole, with holes, or data and holes block by block (many extents).
    fn contents(&mut self) -> Vec<u8> {
        let bs = self.bs as u64;
        let per = bs / 4;
        let size = match self.rng.below(16) {
            0 => 0,
            1 => 1 + self.rng.below(59),
            2 => bs - 1 + self.rng.below(3),
            3 => 12 * bs - 1 + self.rng.below(3),
            4 => (12 + per) * bs - 1 + self.rng.below(bs + 2),
            5 => (12 + per + 3) * bs + self.rng.below(40 * bs),
            6 => self.rng.below(3 << 20),
            7 => self.rng.below(40 * bs),
            _ => self.rng.below(6 * bs),
        } as usize;
        let mut data = vec![0u8; size];
        let mut x = self.rng.next();
        for b in data.iter_mut() {
            x = x.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
            *b = (x >> 33) as u8 | 1; // (never a block of zeroes by chance)
        }
        match self.rng.below(6) {
            0 => {
                // holes: runs of blocks of zeroes, the file's start and end among them
                for _ in 0..1 + self.rng.below(6) {
                    let blocks = size.div_ceil(self.bs).max(1) as u64;
                    let from = self.rng.below(blocks) as usize * self.bs;
                    let to = (from + (1 + self.rng.below(blocks / 2 + 1)) as usize * self.bs).min(size);
                    if from < to {
                        data[from..to].fill(0);
                    }
                }
            }
            1 => {
                // every other block a hole: an extent for each block that is there
                for (i, block) in data.chunks_mut(self.bs).enumerate() {
                    if i % 2 == 1 {
                        block.fill(0);
                    }
                }
            }
            _ => {}
        }
        data
    }

    fn mode(&mut self, dir: bool) -> u16 {
        (self.rng.below(0o1000) as u16) | if dir { 0o700 } else { 0o400 } | if self.rng.chance(5) { 0o4000 } else { 0 }
    }

    fn owner(&mut self) -> (u32, u32) {
        match self.rng.below(4) {
            0 => (0, 0),
            1 => (1000, 1000),
            2 => (self.rng.below(65536) as u32, self.rng.below(65536) as u32),
            _ => (70000 + self.rng.below(1000) as u32, 4_000_000_000), // beyond 16 bits
        }
    }

    /// How much is free, in percent: of the blocks or of the inodes, whichever is less.
    fn free(&self, fs: &Fs) -> u64 {
        let i = fs.info();
        (i.free_blocks * 100 / i.blocks).min(i.free_inodes * 100 / i.inodes)
    }

    /// An error that leaves everything as it was: the disk is full.
    fn full(&mut self, e: &ext4fs::Error) -> bool {
        if e.kind == ErrorKind::NoSpace {
            self.full += 1;
            return true;
        }
        false
    }

    fn remove_from_model(&mut self, path: &str) {
        let under = format!("{path}/");
        self.model.retain(|p, _| p != path && !p.starts_with(&under));
    }

    fn store(&mut self, fs: &mut Fs, path: &str) {
        let data = self.contents();
        let (mode, (uid, gid)) = (self.mode(false), self.owner());
        match fs.write_file(path, &mut &data[..], mode, uid, gid) {
            Ok(_) => drop(self.model.insert(path.to_string(), Entry { node: Node::File(data), mode, uid, gid })),
            Err(e) if self.full(&e) => {}
            Err(e) => panic!("{}: storing {path} ({} bytes): {e}", self.what, data.len()),
        }
    }

    fn step(&mut self, fs: &mut Fs) {
        self.ops += 1;
        match self.rng.below(100) {
            0..=29 => {
                let path = self.new_path();
                if path.len() < 3000 && !self.model.contains_key(&path) {
                    self.store(fs, &path);
                }
            }
            30..=39 => {
                // in place of a file, a link or a node
                if let Some(path) = self.pick(|e| e.node != Node::Dir) {
                    self.store(fs, &path);
                }
            }
            40..=51 => {
                let path = self.new_path();
                if path.len() < 2000 && !self.model.contains_key(&path) {
                    let (mode, (uid, gid)) = (self.mode(true), self.owner());
                    match fs.mkdir(&path, mode, uid, gid) {
                        Ok(_) => drop(self.model.insert(path, Entry { node: Node::Dir, mode, uid, gid })),
                        Err(e) if self.full(&e) => {}
                        Err(e) => panic!("{}: mkdir {path}: {e}", self.what),
                    }
                }
            }
            52..=66 => {
                if let Some(path) = self.pick(|e| e.node != Node::Dir) {
                    fs.remove(&path).unwrap_or_else(|e| panic!("{}: removing {path}: {e}", self.what));
                    self.model.remove(&path);
                }
            }
            67..=70 => {
                if let Some(path) = self.pick(|e| e.node == Node::Dir) {
                    let under = format!("{path}/");
                    if self.model.keys().any(|p| p.starts_with(&under)) {
                        let e = fs.rmdir(&path).expect_err("a directory with entries was removed");
                        assert_eq!(e.kind, ErrorKind::NotEmpty);
                        if self.rng.chance(40) {
                            fs.remove_all(&path).unwrap_or_else(|e| panic!("{}: removing the tree {path}: {e}", self.what));
                            self.remove_from_model(&path);
                        }
                    } else {
                        fs.rmdir(&path).unwrap_or_else(|e| panic!("{}: rmdir {path}: {e}", self.what));
                        self.model.remove(&path);
                    }
                }
            }
            71..=78 => {
                let path = self.new_path();
                if path.len() < 3000 && !self.model.contains_key(&path) {
                    // short ones live in the inode, long ones in a block
                    let len = if self.rng.chance(50) { 1 + self.rng.below(59) } else { 60 + self.rng.below(self.bs as u64 - 61) };
                    let target: Vec<u8> = (0..len).map(|i| b"abc/../x.y"[(i % 10) as usize]).collect();
                    let (uid, gid) = self.owner();
                    match fs.symlink(&path, &target, uid, gid) {
                        Ok(_) => drop(self.model.insert(path, Entry { node: Node::Link(target), mode: 0o777, uid, gid })),
                        Err(e) if self.full(&e) => {}
                        Err(e) => panic!("{}: symlink {path}: {e}", self.what),
                    }
                }
            }
            79..=82 => {
                let path = self.new_path();
                if path.len() < 3000 && !self.model.contains_key(&path) {
                    let (kind, major, minor) = match self.rng.below(5) {
                        0 => (0o020000, 0, 0), // an overlay's whiteout
                        1 => (0o020000, 4, 64),
                        2 => (0o060000, 179, 300), // numbers beyond the old 8 bits
                        3 => (0o010000, 0, 0),
                        _ => (0o140000, 0, 0),
                    };
                    let (mode, (uid, gid)) = (self.mode(false) & 0o777, self.owner());
                    match fs.mknod(&path, kind | mode, major, minor, uid, gid) {
                        Ok(_) => drop(self.model.insert(path, Entry { node: Node::Device(kind, major, minor), mode, uid, gid })),
                        Err(e) if self.full(&e) => {}
                        Err(e) => panic!("{}: mknod {path}: {e}", self.what),
                    }
                }
            }
            83..=89 => {
                if let Some(path) = self.pick(|e| !matches!(e.node, Node::Link(_))) {
                    let dir = self.model[&path].node == Node::Dir;
                    let (mode, (uid, gid)) = (self.mode(dir) & if matches!(self.model[&path].node, Node::Device(..)) { 0o777 } else { 0o7777 }, self.owner());
                    fs.set_mode(&path, mode).unwrap();
                    fs.set_owner(&path, Some(uid), Some(gid)).unwrap();
                    let e = self.model.get_mut(&path).unwrap();
                    (e.mode, e.uid, e.gid) = (mode, uid, gid);
                }
            }
            90..=93 => {
                // many names in one directory, most of them taken out again: the directory grows
                // by blocks (and its own map with it), entries are merged
                let dirs = self.dirs();
                let d = dirs[self.rng.below(dirs.len() as u64) as usize].clone();
                if d.len() < 1500 {
                    let n = 40 + self.rng.below(260);
                    let mut made = Vec::new();
                    for i in 0..n {
                        let path = format!("{d}/many-{}-{i}-{}", self.ops, "n".repeat(self.rng.below(40) as usize));
                        match fs.write_file(&path, &mut &b"x"[..], 0o644, 0, 0) {
                            Ok(_) => {
                                self.model.insert(path.clone(), Entry { node: Node::File(b"x".to_vec()), mode: 0o644, uid: 0, gid: 0 });
                                made.push(path);
                            }
                            Err(e) if self.full(&e) => break,
                            Err(e) => panic!("{}: {path}: {e}", self.what),
                        }
                    }
                    for path in made {
                        if self.rng.chance(70) {
                            fs.remove(&path).unwrap();
                            self.model.remove(&path);
                        }
                    }
                }
            }
            _ => {
                // what is not there, and what is of the wrong kind, is said so and changes nothing
                assert_eq!(fs.remove("/no/such/file").unwrap_err().kind, ErrorKind::NotFound);
                if let Some(path) = self.pick(|e| e.node == Node::Dir) {
                    assert_eq!(fs.remove(&path).unwrap_err().kind, ErrorKind::IsDir);
                    assert_eq!(fs.mkdir(&path, 0o755, 0, 0).unwrap_err().kind, ErrorKind::Exists);
                    assert_eq!(fs.write_file(&path, &mut &b"x"[..], 0o644, 0, 0).unwrap_err().kind, ErrorKind::IsDir);
                }
                if let Some(path) = self.pick(|e| matches!(e.node, Node::File(_))) {
                    assert_eq!(fs.rmdir(&path).unwrap_err().kind, ErrorKind::NotDir);
                    assert_eq!(fs.symlink(&path, b"x", 0, 0).unwrap_err().kind, ErrorKind::Exists);
                    assert!(matches!(fs.mkdir(&format!("{path}/under"), 0o755, 0, 0).unwrap_err().kind, ErrorKind::NotDir));
                }
            }
        }
    }

    fn debugfs(&self, write: bool, commands: &str) -> String {
        let script = self.dir.join("script");
        std::fs::write(&script, commands).unwrap();
        let out = Command::new(&self.t.debugfs).arg(if write { "-w" } else { "-c" }).arg("-f").arg(&script).arg(&self.image).output().unwrap();
        String::from_utf8_lossy(&out.stdout).to_string() + &String::from_utf8_lossy(&out.stderr)
    }

    /// Changes made by debugfs, for the crate to read and to build on: files (their extent
    /// trees and block maps as e2fsprogs makes them), directories, links.
    fn theirs(&mut self) {
        let mut script = String::new();
        for i in 0..1 + self.rng.below(4) {
            let path = self.new_path();
            if path.len() > 900 || self.model.contains_key(&path) || script.contains(&format!(" {path}\n")) {
                continue;
            }
            match self.rng.below(4) {
                0 => {
                    script += &format!("mkdir {path}\n");
                    self.model.insert(path, Entry { node: Node::Dir, mode: 0o755, uid: 0, gid: 0 });
                }
                1 => {
                    let target = format!("../t{}", self.rng.below(1000));
                    script += &format!("symlink {path} {target}\n");
                    self.model.insert(path, Entry { node: Node::Link(target.into_bytes()), mode: 0o777, uid: 0, gid: 0 });
                }
                _ => {
                    let data = self.contents();
                    let src = self.dir.join(format!("src{i}"));
                    std::fs::write(&src, &data).unwrap();
                    script += &format!("write {} {path}\n", src.display());
                    self.model.insert(path, Entry { node: Node::File(data), mode: 0o644, uid: 0, gid: 0 });
                }
            }
        }
        let said = self.debugfs(true, &script);
        // (a full disk: debugfs says so; this run then ends, the model no longer holds)
        assert!(!said.contains("Could not allocate") && !said.contains("No free space") && !said.contains("o space left"), "{}: debugfs could not write: {said}", self.what);
    }

    fn check(&mut self, after: &str) {
        let what = format!("{} after {} changes ({after})", self.what, self.ops);
        let out = Command::new(&self.t.e2fsck).arg("-fn").arg(&self.image).output().unwrap();
        assert!(out.status.success(), "{what}: e2fsck: {}{}", String::from_utf8_lossy(&out.stdout), String::from_utf8_lossy(&out.stderr));

        // the crate's own reading
        let mut fs = Fs::open(Box::new(Part::open(&self.image, 0, None, false).unwrap())).unwrap();
        let mut seen = 0;
        let mut todo = vec![(2u32, String::new())];
        while let Some((dir, at)) = todo.pop() {
            for e in fs.read_dir(dir).unwrap() {
                let path = format!("{at}/{}", e.name());
                if path == "/lost+found" {
                    continue;
                }
                let m = self.model.get(&path).unwrap_or_else(|| panic!("{what}: {path} is there and should not be"));
                let st = fs.stat(e.ino).unwrap();
                assert_eq!((st.mode & 0o7777, st.uid, st.gid), (m.mode, m.uid, m.gid), "{what}: {path}: mode and owner");
                match &m.node {
                    Node::Dir => {
                        assert_eq!(st.kind, FileKind::Dir, "{what}: {path}");
                        todo.push((e.ino, path.clone()));
                    }
                    Node::File(data) => {
                        assert_eq!(st.kind, FileKind::File, "{what}: {path}");
                        assert_eq!(st.size, data.len() as u64, "{what}: {path}: size");
                        assert!(fs.read_file(e.ino).unwrap() == *data, "{what}: {path}: contents differ");
                    }
                    Node::Link(target) => {
                        assert_eq!(st.kind, FileKind::Link, "{what}: {path}");
                        assert_eq!(fs.read_link(e.ino).unwrap(), *target, "{what}: {path}: target");
                    }
                    Node::Device(kind, major, minor) => {
                        assert_eq!(st.mode & 0xf000, *kind, "{what}: {path}");
                        if matches!(st.kind, FileKind::CharDevice | FileKind::BlockDevice) {
                            assert_eq!(st.device, Some((*major, *minor)), "{what}: {path}: device numbers");
                        }
                    }
                }
                assert_eq!(fs.lookup(&path).unwrap(), e.ino, "{what}: {path}: found by its path");
                seen += 1;
            }
        }
        assert_eq!(seen, self.model.len(), "{what}: entries missing");

        // debugfs's reading: contents and links by rdump, the rest by ls
        let out = self.dir.join("dump");
        let _ = std::fs::remove_dir_all(&out);
        std::fs::create_dir_all(&out).unwrap();
        let top: Vec<&String> = self.model.keys().filter(|p| p.matches('/').count() == 1).collect();
        let mut script = String::new();
        for chunk in top.chunks(20) {
            script += &format!("rdump {} {}\n", chunk.iter().map(|s| s.as_str()).collect::<Vec<_>>().join(" "), out.display());
        }
        for d in self.dirs() {
            script += &format!("ls -p {}\n", if d.is_empty() { "/" } else { &d });
        }
        let said = self.debugfs(false, &script);
        let mut listed: BTreeMap<String, (u32, u32, u32, String)> = BTreeMap::new();
        let mut dir = String::new();
        for l in said.lines() {
            if let Some(d) = l.strip_prefix("debugfs: ls -p ") {
                dir = if d == "/" { String::new() } else { d.to_string() };
            }
            let p: Vec<&str> = l.split('/').collect();
            let digits = |s: &str| !s.is_empty() && s.bytes().all(|c| c.is_ascii_digit());
            // (debugfs also lists a block's first entry when it is free: inode 0, with the name it had)
            if p.len() >= 7 && p[0].is_empty() && digits(p[1]) && p[1] != "0" && digits(p[2]) && digits(p[3].trim_start_matches('-')) && digits(p[4].trim_start_matches('-')) && !p[5].is_empty() && p[5] != "." && p[5] != ".." {
                listed.insert(format!("{dir}/{}", p[5]), (u32::from_str_radix(p[2], 8).unwrap(), p[3].parse::<i64>().unwrap() as u32, p[4].parse::<i64>().unwrap() as u32, p[6].to_string()));
            }
        }
        listed.remove("/lost+found");
        assert_eq!(listed.len(), self.model.len(), "{what}: debugfs lists other entries: {:?}, and not {:?}", listed.keys().filter(|k| !self.model.contains_key(*k)).take(5).collect::<Vec<_>>(), self.model.keys().filter(|k| !listed.contains_key(*k)).take(5).collect::<Vec<_>>());
        for (path, m) in &self.model {
            let (mode, uid, gid, size) = listed.get(path).unwrap_or_else(|| panic!("{what}: debugfs does not list {path}"));
            assert_eq!((mode & 0o7777, *uid, *gid), (m.mode as u32, m.uid, m.gid), "{what}: {path}: mode and owner as debugfs has them");
            let host = out.join(&path[1..]);
            match &m.node {
                Node::Dir => assert_eq!(mode & 0o170000, 0o040000, "{what}: {path}"),
                Node::File(data) => {
                    assert_eq!(size.parse::<usize>().unwrap(), data.len(), "{what}: {path}: size as debugfs has it");
                    assert!(std::fs::read(&host).unwrap_or_else(|e| panic!("{what}: {path}: debugfs's copy: {e}")) == *data, "{what}: {path}: contents as debugfs reads them differ");
                }
                Node::Link(target) => {
                    assert_eq!(mode & 0o170000, 0o120000, "{what}: {path}");
                    #[cfg(unix)]
                    {
                        use std::os::unix::ffi::OsStrExt;
                        assert_eq!(std::fs::read_link(&host).unwrap().as_os_str().as_bytes(), &target[..], "{what}: {path}: target as debugfs reads it");
                    }
                    let _ = target;
                }
                Node::Device(kind, ..) => assert_eq!(mode & 0o170000, *kind as u32, "{what}: {path}"),
            }
        }
        let _ = std::fs::remove_dir_all(&out);
    }
}

/// One file system: made, changed in batches, checked after each.
fn run(what: &str, size: &str, mke2fs: &[&str], seed: u64, prepare: impl FnOnce(&Tools, &Path)) -> (usize, usize) {
    run_filling(what, size, mke2fs, seed, false, prepare)
}

fn run_filling(what: &str, size: &str, mke2fs: &[&str], seed: u64, fill: bool, prepare: impl FnOnce(&Tools, &Path)) -> (usize, usize) {
    let Some(t) = tools() else { return (0, 0) };
    let ops: usize = std::env::var("EXT4FS_TEST_OPS").ok().and_then(|v| v.parse().ok()).unwrap_or(400);
    let seed = std::env::var("EXT4FS_TEST_SEED").ok().and_then(|v| v.parse().ok()).unwrap_or(seed);
    let dir = Path::new(env!("CARGO_TARGET_TMPDIR")).join(format!("ext4fs-diff-{}-{}", std::process::id(), what.replace([' ', ',', '/'], "_")));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).unwrap();
    let image = dir.join("fs.img");
    prepare(&t, &image);
    if !mke2fs.is_empty() {
        let out = Command::new(&t.mke2fs).args(["-q", "-F"]).args(mke2fs).arg(&image).arg(size).output().unwrap();
        assert!(out.status.success(), "{what}: mke2fs: {}", String::from_utf8_lossy(&out.stderr));
    }
    let bs = Fs::open(Box::new(Part::open(&image, 0, None, false).unwrap())).unwrap().info().block_size as usize;
    let mut r = Run { t: &t, image, dir: dir.clone(), model: Model::new(), rng: Rng(seed | 1), bs, what: format!("{what} (seed {seed})"), ops: 0, full: 0 };
    r.check("made");
    while r.ops < ops {
        let room = {
            let mut fs = open(&r.image);
            // (unless the disk is to fill up: trees are taken out when it gets tight)
            while !fill && r.free(&fs) < 45 {
                let Some(path) = r.pick(|_| true).map(|p| format!("/{}", p[1..].split('/').next().unwrap())) else { break };
                fs.remove_all(&path).unwrap_or_else(|e| panic!("{}: removing the tree {path}: {e}", r.what));
                r.remove_from_model(&path);
            }
            for _ in 0..25 + r.rng.below(30) {
                r.step(&mut fs);
            }
            r.free(&fs)
        };
        r.check("ours");
        if room > 35 && r.rng.chance(60) {
            r.theirs();
            r.check("debugfs's");
        }
    }
    // and all of it away again: every block and inode given back
    {
        let mut fs = open(&r.image);
        let top: Vec<String> = r.model.keys().filter(|p| p.matches('/').count() == 1).cloned().collect();
        for path in top {
            fs.remove_all(&path).unwrap();
        }
        r.model.clear();
    }
    r.check("emptied");
    let _ = std::fs::remove_dir_all(&dir);
    eprintln!("{}: {} changes, the disk full {} times", r.what, r.ops, r.full);
    (r.ops, r.full)
}

fn none(_: &Tools, _: &Path) {}

// The printers' own (the README's table says which is whose).

#[test]
fn ext4_plain_as_the_k1_and_the_hi_make_it() {
    run("ext4 plain", "96M", &["-t", "ext4", "-g", "8192", "-O", "^metadata_csum,^64bit,^flex_bg,^huge_file,^dir_index,^resize_inode,^dir_nlink,^uninit_bg"], 11, none);
}

#[test]
fn ext4_as_debian_made_the_sv08s() {
    run("ext4 flex_bg huge_file dir_index", "96M", &["-t", "ext4", "-g", "8192", "-O", "^metadata_csum,^64bit,^uninit_bg"], 12, none);
}

#[test]
fn ext4_with_checksums_as_the_u1_makes_it() {
    run("ext4 metadata_csum 64bit flex_bg", "96M", &["-t", "ext4", "-g", "8192"], 13, none);
}

#[test]
fn ext4_with_checksums_and_meta_bg() {
    run("ext4 metadata_csum meta_bg", "96M", &["-t", "ext4", "-g", "4096", "-O", "meta_bg,^resize_inode"], 14, none);
}

#[test]
fn ext2_as_the_k1s_userdata() {
    run("ext2", "96M", &["-t", "ext2", "-g", "8192"], 15, none);
}

#[test]
fn ext2_small_blocks_small_inodes() {
    run("ext2 1K blocks 128-byte inodes", "48M", &["-t", "ext2", "-b", "1024", "-I", "128"], 16, none);
}

// Others that Linux distributions and older tools make.

#[test]
fn ext4_small_blocks_with_checksums() {
    run("ext4 1K blocks metadata_csum", "48M", &["-t", "ext4", "-b", "1024"], 17, none);
}

#[test]
fn ext4_uninit_bg_crc16() {
    run("ext4 uninit_bg", "96M", &["-t", "ext4", "-g", "8192", "-O", "^metadata_csum,uninit_bg"], 18, none);
}

#[test]
fn ext3_journal_and_block_maps() {
    run("ext3", "64M", &["-t", "ext3", "-b", "2048"], 19, none);
}

#[test]
fn ext4_checksum_seed_and_one_group() {
    run("ext4 metadata_csum_seed", "64M", &["-t", "ext4", "-O", "metadata_csum_seed"], 20, none);
}

/// Inode tables never written (mke2fs's lazy_itable_init over whatever was on the disk
/// before): inodes beside a new one must be made zeroes, or e2fsck reads the rubbish.
#[test]
fn ext4_over_rubbish_with_lazy_inode_tables() {
    run("ext4 lazy tables over rubbish", "64M", &["-t", "ext4", "-g", "8192", "-E", "lazy_itable_init=1,nodiscard"], 21, |_, image| {
        let rubbish: Vec<u8> = (0..1u32 << 20).map(|i| (i.wrapping_mul(2654435761) >> 24) as u8 | 0x80).collect();
        let mut f = std::fs::File::create(image).unwrap();
        for _ in 0..64 {
            std::io::Write::write_all(&mut f, &rubbish).unwrap();
        }
    });
}

/// A small one: the disk is full again and again, and every refusal leaves it sound.
#[test]
fn ext4_small_and_full() {
    let (_, full) = run_filling("ext4 6M", "6M", &["-t", "ext4"], 22, true, none);
    if tools().is_some() {
        assert!(full > 0, "the disk was never full");
    }
}

/// This crate's own mkfs.
#[test]
fn our_own_mkfs() {
    for (size, seed) in [(200u64 << 20, 23), (40 << 20, 24)] {
        run("our mkfs", "", &[], seed, |_, image| {
            let mut f = std::fs::OpenOptions::new().read(true).write(true).create(true).truncate(true).open(image).unwrap();
            f.set_len(size).unwrap();
            ext4fs::mkfs::make(&mut f, 0, size, "test").unwrap();
        });
    }
}

/// Hashed directories (dir_index), as Linux makes them of any directory that outgrows a block:
/// here made by `e2fsck -D` of directories filled by debugfs. A name added goes into the block
/// its hash belongs to and the index stays - e2fsck checks every name's hash against the index;
/// when that block is full the index is dropped, and the directory must still be sound. Names
/// taken out leave the index alone.
#[test]
fn hashed_directories() {
    let Some(t) = tools() else { return };
    let mut kept_index = 0;
    for (what, args, files, hash) in [
        ("ext4 4K", &["-t", "ext4", "-O", "^metadata_csum,^64bit"][..], 900, ""),
        ("ext4 4K metadata_csum", &["-t", "ext4"][..], 900, ""),
        ("ext4 1K metadata_csum, two levels", &["-t", "ext4", "-b", "1024"][..], 4000, ""),
        ("ext2 1K", &["-t", "ext2", "-b", "1024", "-I", "128"][..], 1500, ""),
        ("ext3 tea", &["-t", "ext3"][..], 900, "ssv def_hash_version tea\n"),
        ("ext3 legacy", &["-t", "ext3"][..], 900, "ssv def_hash_version legacy\n"),
        // as made on a machine whose characters are unsigned (the ARM printers)
        ("ext4 unsigned half MD4", &["-t", "ext4"][..], 900, "ssv flags 2\n"),
        ("ext4 unsigned tea", &["-t", "ext4"][..], 900, "ssv flags 2\nssv def_hash_version tea\n"),
    ] {
        let dir = Path::new(env!("CARGO_TARGET_TMPDIR")).join(format!("ext4fs-hashed-{}-{}", std::process::id(), what.replace([' ', ','], "_")));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let image = dir.join("fs.img");
        let out = Command::new(&t.mke2fs).args(["-q", "-F"]).args(args).arg(&image).arg("64M").output().unwrap();
        assert!(out.status.success(), "{what}: mke2fs: {}", String::from_utf8_lossy(&out.stderr));
        let mut r = Run { t: &t, image: image.clone(), dir: dir.clone(), model: Model::new(), rng: Rng(77), bs: 0, what: what.to_string(), ops: 0, full: 0 };
        // names of many lengths, with bytes above 127 among them (signed and unsigned hashes differ there)
        let src = dir.join("one");
        std::fs::write(&src, b"1").unwrap();
        // (the kind of hash is the superblock's choice; half MD4 unless set)
        let mut script = hash.to_string();
        script += "mkdir /big\n";
        r.model.insert("/big".into(), Entry { node: Node::Dir, mode: 0o755, uid: 0, gid: 0 });
        for i in 0..files {
            let path = format!("/big/{}{i}{}", ["f", "né", "файл", "x"][i % 4], "y".repeat(i % 37));
            script += &format!("write {} {path}\n", src.display());
            r.model.insert(path, Entry { node: Node::File(b"1".to_vec()), mode: 0o644, uid: 0, gid: 0 });
        }
        r.debugfs(true, &script);
        let out = Command::new(&t.e2fsck).arg("-fyD").arg(&image).output().unwrap();
        assert!(out.status.code().is_some_and(|c| c <= 1), "{what}: e2fsck -D: {}", String::from_utf8_lossy(&out.stdout));
        r.check("hashed by e2fsck");
        let indexed = |image: &Path| {
            let mut fs = Fs::open(Box::new(Part::open(image, 0, None, false).unwrap())).unwrap();
            let ino = fs.lookup("/big").unwrap();
            fs.is_indexed(ino).unwrap()
        };
        assert!(indexed(&image), "{what}: e2fsck -D left the directory without an index");
        // a few names: there is room where they belong
        {
            let mut fs = open(&image);
            for i in 0..12 {
                let path = format!("/big/added-{i}-{}", ["a", "ü", "long-long-long-long"][i % 3]);
                fs.write_file(&path, &mut &b"2"[..], 0o600, 1, 2).unwrap();
                r.model.insert(path, Entry { node: Node::File(b"2".to_vec()), mode: 0o600, uid: 1, gid: 2 });
            }
            for i in (0..files).step_by(7) {
                let path = format!("/big/{}{i}{}", ["f", "né", "файл", "x"][i % 4], "y".repeat(i % 37));
                fs.remove(&path).unwrap();
                r.model.remove(&path);
            }
        }
        r.check("a few names added, many removed");
        if indexed(&image) {
            kept_index += 1;
        }
        // many more: some block fills up
        {
            let mut fs = open(&image);
            for i in 0..files {
                let path = format!("/big/more-{i}-{}", "z".repeat(i % 50));
                fs.write_file(&path, &mut &b"3"[..], 0o644, 0, 0).unwrap();
                r.model.insert(path, Entry { node: Node::File(b"3".to_vec()), mode: 0o644, uid: 0, gid: 0 });
            }
            fs.mkdir("/big/sub", 0o755, 0, 0).unwrap();
            r.model.insert("/big/sub".into(), Entry { node: Node::Dir, mode: 0o755, uid: 0, gid: 0 });
        }
        r.check("many names added");
        // and e2fsck can hash it again
        let out = Command::new(&t.e2fsck).arg("-fyD").arg(&image).output().unwrap();
        assert!(out.status.code().is_some_and(|c| c <= 1), "{what}: e2fsck -D again: {}", String::from_utf8_lossy(&out.stdout));
        r.check("hashed again");
        let _ = std::fs::remove_dir_all(&dir);
    }
    assert!(kept_index >= 7, "names were added to hashed directories and only {kept_index} of 8 kept their index");
}

/// A file system without a journal whose machine was switched off while files were being
/// written (the K1 family's userdata, ext2): on the disk the files have their blocks and
/// inodes, the bitmaps do not show them as taken yet. Made here with debugfs: files written,
/// then some of their blocks and inodes cleared in the bitmaps and the "clean" mark taken off.
/// Writing into that must not hand those blocks out again: nothing may be claimed twice, the
/// old files must keep their contents, and e2fsck must find the bitmaps right afterwards.
#[test]
fn no_journal_and_switched_off_in_use() {
    let Some(t) = tools() else { return };
    for (what, args) in [("ext2", &["-t", "ext2"][..]), ("ext2 1K", &["-t", "ext2", "-b", "1024", "-I", "128"][..]), ("ext4 without a journal", &["-t", "ext4", "-O", "^has_journal"][..])] {
        let dir = Path::new(env!("CARGO_TARGET_TMPDIR")).join(format!("ext4fs-unclean-{}-{}", std::process::id(), what.replace(' ', "_")));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let image = dir.join("fs.img");
        let out = Command::new(&t.mke2fs).args(["-q", "-F"]).args(args).arg(&image).arg("32M").output().unwrap();
        assert!(out.status.success(), "{what}: mke2fs: {}", String::from_utf8_lossy(&out.stderr));
        let mut r = Run { t: &t, image: image.clone(), dir: dir.clone(), model: Model::new(), rng: Rng(5), bs: 4096, what: what.to_string(), ops: 0, full: 0 };
        let mut script = "mkdir /log\n".to_string();
        r.model.insert("/log".into(), Entry { node: Node::Dir, mode: 0o755, uid: 0, gid: 0 });
        for i in 0..6 {
            let data: Vec<u8> = (0..150_000 + i * 70_001).map(|k| (k * 31 + i) as u8 | 1).collect();
            let src = dir.join(format!("log{i}"));
            std::fs::write(&src, &data).unwrap();
            script += &format!("write {} /log/log{i}\n", src.display());
            r.model.insert(format!("/log/log{i}"), Entry { node: Node::File(data), mode: 0o644, uid: 0, gid: 0 });
        }
        r.debugfs(true, &script);
        r.check("files by debugfs");
        // the bitmaps as a pulled plug leaves them: the blocks of three files and the inodes of two free again
        let mut script = String::new();
        for i in [1, 3, 4] {
            let said = r.debugfs(false, &format!("blocks /log/log{i}\n"));
            let blocks: Vec<u64> = said.lines().filter(|l| !l.starts_with("debugfs")).flat_map(|l| l.split_whitespace()).filter_map(|b| b.parse().ok()).collect();
            assert!(blocks.len() > 30, "{what}: debugfs named no blocks: {said}");
            for b in blocks.iter().step_by(if i == 3 { 1 } else { 5 }) {
                script += &format!("freeb {b}\n");
            }
        }
        script += "freei /log/log3\nfreei /log/log5\nssv state 0\n";
        r.debugfs(true, &script);
        let before = Command::new(&t.e2fsck).arg("-fn").arg(&image).output().unwrap();
        assert!(String::from_utf8_lossy(&before.stdout).contains("bitmap differences"), "{what}: the bitmaps were not made stale");
        // new files, as many as fill the file system three times over
        {
            let mut fs = open(&image);
            for round in 0..3 {
                let mut made = Vec::new();
                for i in 0..400 {
                    let data: Vec<u8> = (0..200_000).map(|k| (k * 7 + i + round) as u8 | 1).collect();
                    let path = format!("/new-{round}-{i}");
                    match fs.write_file(&path, &mut &data[..], 0o644, 0, 0) {
                        Ok(_) => made.push((path, data)),
                        Err(e) if e.kind == ErrorKind::NoSpace => break,
                        Err(e) => panic!("{what}: {path}: {e}"),
                    }
                }
                assert!(made.len() > 20 && made.len() < 400, "{what}: {} files fitted", made.len());
                if round < 2 {
                    for (path, _) in made {
                        fs.remove(&path).unwrap();
                    }
                } else {
                    for (path, data) in made {
                        r.model.insert(path, Entry { node: Node::File(data), mode: 0o644, uid: 0, gid: 0 });
                    }
                }
            }
        }
        r.check("written into after the bitmaps were completed");
        let _ = std::fs::remove_dir_all(&dir);
    }
}
