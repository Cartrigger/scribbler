//! A look into, and a hand on, a file system from the command line:
//!   cargo run -p ext4fs --example ext4 -- COMMAND IMAGE[@BYTE-OFFSET] [ARGUMENTS]
//! info | survey | tree [DIR] | ls DIR | cat FILE | write FILE FROM [MODE] | mkdir DIR | rm PATH | rmr PATH |
//! symlink PATH TARGET | mknod PATH c|b|p MAJOR MINOR | chmod PATH MODE | chown PATH UID GID

use ext4fs::{ErrorKind, FileKind, Fs, Part};
use std::io::Write;

fn open(spec: &str, write: bool) -> Fs {
    let (path, offset) = match spec.rsplit_once('@') {
        Some((p, o)) => (p, o.parse().expect("the offset is a number of bytes")),
        None => (spec, 0),
    };
    let part = Part::open(std::path::Path::new(path), offset, None, write).unwrap_or_else(|e| die(&format!("{path}: {e}")));
    let r = if write { Fs::open_rw(Box::new(part)) } else { Fs::open(Box::new(part)) };
    r.unwrap_or_else(|e| die(&e.to_string()))
}

fn die(why: &str) -> ! {
    eprintln!("{why}");
    std::process::exit(1)
}

#[derive(Default)]
struct Survey {
    dirs: u64,
    indexed: Vec<String>,
    files: u64,
    extent_files: u64,
    blockmap_files: u64,
    links: u64,
    long_links: u64,
    nodes: u64,
    xattrs: u64,
    strange: Vec<String>,
    hard_links: u64,
    largest_dir: (usize, String),
    largest_file: u64,
    errors: Vec<String>,
}

fn survey(fs: &mut Fs, dir: u32, path: &str, s: &mut Survey, depth: usize) {
    let entries = match fs.read_dir(dir) {
        Ok(e) => e,
        Err(e) => return s.errors.push(format!("{path}: {e}")),
    };
    if entries.len() > s.largest_dir.0 {
        s.largest_dir = (entries.len(), path.to_string());
    }
    if fs.is_indexed(dir).unwrap_or(false) {
        s.indexed.push(format!("{path} ({} entries)", entries.len()));
    }
    for e in entries {
        let p = format!("{}/{}", path.trim_end_matches('/'), e.name());
        let st = match fs.stat(e.ino) {
            Ok(st) => st,
            Err(err) => {
                s.errors.push(format!("{p}: {err}"));
                continue;
            }
        };
        if st.xattrs {
            s.xattrs += 1;
        }
        // compressed, encrypted, index-less huge, attribute inodes, verity, inline data, case-folding
        if st.flags & (0x4 | 0x200 | 0x800 | 0x20_0000 | 0x10_0000 | 0x1000_0000 | 0x4000_0000) != 0 {
            s.strange.push(format!("{p} (flags {:#x})", st.flags));
        }
        match st.kind {
            FileKind::Dir => {
                s.dirs += 1;
                if depth < 200 {
                    survey(fs, e.ino, &p, s, depth + 1);
                }
            }
            FileKind::File => {
                s.files += 1;
                if st.flags & 0x80000 != 0 { s.extent_files += 1 } else { s.blockmap_files += 1 }
                if st.links > 1 {
                    s.hard_links += 1;
                }
                s.largest_file = s.largest_file.max(st.size);
            }
            FileKind::Link => {
                s.links += 1;
                if st.sectors != 0 && st.size >= 60 {
                    s.long_links += 1;
                }
            }
            _ => s.nodes += 1,
        }
    }
}

fn tree(fs: &mut Fs, dir: u32, path: &str, out: &mut dyn Write) {
    let mut entries = fs.read_dir(dir).unwrap_or_else(|e| die(&format!("{path}: {e}")));
    entries.sort_by(|a, b| a.name.cmp(&b.name));
    for e in entries {
        let p = format!("{}/{}", path.trim_end_matches('/'), e.name());
        let st = fs.stat(e.ino).unwrap_or_else(|e| die(&format!("{p}: {e}")));
        let what = match st.kind {
            FileKind::Link => format!("-> {}", String::from_utf8_lossy(&fs.read_link(e.ino).unwrap_or_else(|e| die(&format!("{p}: {e}"))))),
            FileKind::File => {
                // a checksum of the contents, read in full
                struct Sum(u32);
                impl Write for Sum {
                    fn write(&mut self, b: &[u8]) -> std::io::Result<usize> {
                        self.0 = ext4fs::crc::crc32c(self.0, b);
                        Ok(b.len())
                    }
                    fn flush(&mut self) -> std::io::Result<()> {
                        Ok(())
                    }
                }
                let mut sum = Sum(!0);
                fs.read_to(e.ino, &mut sum).unwrap_or_else(|e| die(&format!("{p}: {e}")));
                format!("{} bytes {:08x}", st.size, !sum.0)
            }
            FileKind::Dir => "/".to_string(),
            _ => format!("node {:?}", st.device),
        };
        writeln!(out, "{p}\t{:o}\t{}:{}\t{}\t{what}", st.mode, st.uid, st.gid, st.links).unwrap();
        if st.kind == FileKind::Dir {
            tree(fs, e.ino, &p, out);
        }
    }
}

fn main() {
    let a: Vec<String> = std::env::args().skip(1).collect();
    let arg = |n: usize| a.get(n).map(String::as_str).unwrap_or_else(|| die("an argument is missing (see the top of examples/ext4.rs)"));
    let octal = |s: &str| u16::from_str_radix(s, 8).unwrap_or_else(|_| die("the mode is an octal number"));
    let done = |r: ext4fs::Result<()>| r.unwrap_or_else(|e| die(&e.to_string()));
    match arg(0) {
        "info" => println!("{:#?}", open(arg(1), false).info()),
        "survey" => {
            let mut fs = open(arg(1), false);
            let i = fs.info();
            println!("block {} inode {} blocks {} ({} free) inodes {} ({} free) groups {}", i.block_size, i.inode_size, i.blocks, i.free_blocks, i.inodes, i.free_inodes, i.groups);
            println!("compat: {}\nincompat: {}\nro_compat: {}", i.compat.join(","), i.incompat.join(","), i.ro_compat.join(","));
            let mut s = Survey::default();
            survey(&mut fs, 2, "/", &mut s, 0);
            println!("directories {} (hashed: {}), files {} (extents {}, block maps {}, with several names {}), links {} (long {}), nodes {}, with attributes {}",
                     s.dirs + 1, s.indexed.len(), s.files, s.extent_files, s.blockmap_files, s.hard_links, s.links, s.long_links, s.nodes, s.xattrs);
            println!("largest directory: {} entries, {}; largest file {} bytes", s.largest_dir.0, s.largest_dir.1, s.largest_file);
            for d in s.indexed.iter().take(12) {
                println!("  hashed: {d}");
            }
            for d in s.strange.iter().take(12) {
                println!("  STRANGE: {d}");
            }
            for d in s.errors.iter().take(12) {
                println!("  ERROR: {d}");
            }
            println!("strange {} errors {}", s.strange.len(), s.errors.len());
        }
        "tree" => {
            let mut fs = open(arg(1), false);
            let at = a.get(2).map(String::as_str).unwrap_or("/");
            let dir = fs.lookup(at).unwrap_or_else(|e| die(&e.to_string()));
            let mut out = std::io::BufWriter::new(std::io::stdout().lock());
            tree(&mut fs, dir, at, &mut out);
        }
        "ls" => {
            let mut fs = open(arg(1), false);
            let dir = fs.lookup_following(arg(2)).unwrap_or_else(|e| die(&e.to_string()));
            for e in fs.read_dir(dir).unwrap_or_else(|e| die(&e.to_string())) {
                let st = fs.stat(e.ino).unwrap_or_else(|e| die(&e.to_string()));
                println!("{:>7} {:06o} {:>5} {:>5} {:>10} {}", e.ino, st.mode, st.uid, st.gid, st.size, e.name());
            }
        }
        "cat" => {
            let mut fs = open(arg(1), false);
            let ino = fs.lookup_following(arg(2)).unwrap_or_else(|e| die(&e.to_string()));
            fs.read_to(ino, &mut std::io::stdout().lock()).unwrap_or_else(|e| die(&e.to_string()));
        }
        "write" => {
            let mut from = std::fs::File::open(arg(3)).unwrap_or_else(|e| die(&e.to_string()));
            let mode = a.get(4).map(|m| octal(m)).unwrap_or(0o644);
            done(open(arg(1), true).write_file(arg(2), &mut from, mode, 0, 0).map(drop));
        }
        "mkdir" => done(open(arg(1), true).mkdir_all(arg(2), 0o755, 0, 0)),
        "rm" => done(open(arg(1), true).remove(arg(2))),
        "rmdir" => done(open(arg(1), true).rmdir(arg(2))),
        "rmr" => done(open(arg(1), true).remove_all(arg(2))),
        "symlink" => done(open(arg(1), true).symlink(arg(2), arg(3).as_bytes(), 0, 0).map(drop)),
        "mknod" => {
            let kind = match arg(3) {
                "c" => 0o020000,
                "b" => 0o060000,
                "p" => 0o010000,
                _ => die("c, b or p"),
            };
            let n = |i: usize| a.get(i).and_then(|v| v.parse().ok()).unwrap_or(0);
            done(open(arg(1), true).mknod(arg(2), kind | 0o600, n(4), n(5), 0, 0).map(drop));
        }
        "chmod" => done(open(arg(1), true).set_mode(arg(2), octal(arg(3)))),
        "chown" => done(open(arg(1), true).set_owner(arg(2), arg(3).parse().ok(), arg(4).parse().ok())),
        "replay" => {
            let (path, offset) = arg(1).rsplit_once('@').map(|(p, o)| (p, o.parse().unwrap_or(0))).unwrap_or((arg(1), 0));
            match ext4fs::jbd2::replay_path(std::path::Path::new(path), offset) {
                Ok(did) => println!("{}", if did { "replayed" } else { "nothing to replay" }),
                Err(e) if e.kind == ErrorKind::Journal => die(&format!("not replayed: {e}")),
                Err(e) => die(&e.to_string()),
            }
        }
        other => die(&format!("no command {other}")),
    }
}
