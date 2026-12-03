//! Looking into a printer's eMMC image, and putting files into it while the printer is off.
//!
//! The file systems are ext4; e2fsprogs' debugfs does the work (on the PATH, or shipped beside
//! this program).

use anyhow::{bail, Context, Result};
use std::fs::File;
use std::io::{Read, Seek, SeekFrom};
use std::path::Path;
use std::process::{Command, Stdio};

/// Byte offset of a GPT partition of the image, by name.
pub fn partition(image: &Path, name: &str) -> Option<u64> {
    partition_range(image, name).map(|(at, _)| at)
}

/// Byte offset and length of a GPT partition of the image, by name.
pub fn partition_range(image: &Path, name: &str) -> Option<(u64, u64)> {
    let mut f = File::open(image).ok()?;
    let mut h = [0u8; 92];
    f.seek(SeekFrom::Start(512)).ok()?;
    f.read_exact(&mut h).ok()?;
    if &h[..8] != b"EFI PART" {
        return None;
    }
    let lba = u64::from_le_bytes(h[72..80].try_into().unwrap());
    let count = u32::from_le_bytes(h[80..84].try_into().unwrap());
    let size = u32::from_le_bytes(h[84..88].try_into().unwrap()) as usize;
    if !(128..=4096).contains(&size) || count > 1024 {
        return None;
    }
    f.seek(SeekFrom::Start(lba * 512)).ok()?;
    let mut e = vec![0u8; size];
    for _ in 0..count {
        f.read_exact(&mut e).ok()?;
        let first = u64::from_le_bytes(e[32..40].try_into().unwrap());
        let last = u64::from_le_bytes(e[40..48].try_into().unwrap());
        let units: Vec<u16> = e[56..128].chunks(2).map(|c| u16::from_le_bytes([c[0], c[1]])).take_while(|&c| c != 0).collect();
        if first != 0 && String::from_utf16_lossy(&units) == name {
            return Some((first * 512, (last + 1).saturating_sub(first) * 512));
        }
    }
    None
}

/// Byte offset of a partition of an image with an MBR partition table: the first is 1.
pub fn mbr_partition(image: &Path, n: usize) -> Option<u64> {
    let mut f = File::open(image).ok()?;
    let mut s = [0u8; 512];
    f.read_exact(&mut s).ok()?;
    if s[510] != 0x55 || s[511] != 0xaa || !(1..=4).contains(&n) {
        return None;
    }
    let e = &s[446 + (n - 1) * 16..446 + n * 16];
    let first = u32::from_le_bytes(e[8..12].try_into().unwrap()) as u64;
    (e[4] != 0 && e[4] != 0xee && first != 0).then_some(first * 512)
}

/// One file system of an image.
pub struct Fs<'a> {
    pub image: &'a Path,
    pub offset: u64,
}

pub struct Entry {
    pub name: String,
    pub dir: bool,
    pub bytes: u64,
    /// a symbolic link (`Fs::read_following` reads what it points to)
    pub link: bool,
}

fn quiet(cmd: &mut Command) -> &mut Command {
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        cmd.creation_flags(0x0800_0000); // no console window
    }
    cmd.stdin(Stdio::null())
}

impl<'a> Fs<'a> {
    pub fn open(image: &'a Path, part: &str) -> Option<Fs<'a>> {
        partition(image, part).map(|offset| Fs { image, offset })
    }

    fn run(&self, command: &str, write: bool) -> Result<Vec<u8>> {
        let mut c = Command::new(crate::paths::tool("debugfs"));
        c.arg(if write { "-w" } else { "-c" }).arg("-R").arg(command).arg(format!("{}?offset={}", self.image.display(), self.offset));
        let out = quiet(&mut c).output().context("debugfs (from e2fsprogs) is needed to look into a printer's storage and was not found")?;
        Ok(out.stdout)
    }

    /// The entries of a directory; empty when it is not there.
    pub fn list(&self, dir: &str) -> Vec<Entry> {
        // ls -p: /inode/mode/uid/gid/name/size/
        let text = String::from_utf8_lossy(&self.run(&format!("ls -p {dir}"), false).unwrap_or_default()).to_string();
        text.lines()
            .filter_map(|l| {
                let p: Vec<&str> = l.split('/').collect();
                if p.len() < 7 || p[5] == "." || p[5] == ".." || p[5].is_empty() {
                    return None;
                }
                Some(Entry { name: p[5].to_string(), dir: p[2].starts_with("04"), bytes: p[6].parse().unwrap_or(0), link: p[2].starts_with("12") })
            })
            .collect()
    }

    pub fn read(&self, path: &str) -> Vec<u8> {
        self.run(&format!("cat {path}"), false).unwrap_or_default()
    }

    /// Where a symbolic link points, as written in it; None: not a link.
    pub fn link_target(&self, path: &str) -> Option<String> {
        let text = String::from_utf8_lossy(&self.run(&format!("stat {path}"), false).unwrap_or_default()).to_string();
        if !text.contains("Type: symlink") {
            return None;
        }
        // a short one is in the inode ("Fast link dest: "..."), a long one is the file's contents
        match text.lines().find_map(|l| l.trim().strip_prefix("Fast link dest: ")) {
            Some(t) => Some(t.trim().trim_matches('"').to_string()),
            None => Some(String::from_utf8_lossy(&self.read(path)).trim_end_matches('\0').to_string()),
        }
    }

    /// A file's contents, through symbolic links inside this file system (a few of them at most).
    pub fn read_following(&self, path: &str) -> Vec<u8> {
        let mut at = path.to_string();
        for _ in 0..8 {
            let Some(target) = self.link_target(&at) else { return self.read(&at) };
            if target.is_empty() || target.contains(char::is_whitespace) {
                break;
            }
            at = if target.starts_with('/') {
                target
            } else {
                // beside the link; ".." steps are taken here, debugfs is given a plain path
                let mut parts: Vec<&str> = at.split('/').filter(|p| !p.is_empty()).collect();
                parts.pop();
                for p in target.split('/') {
                    match p {
                        "" | "." => {}
                        ".." => drop(parts.pop()),
                        p => parts.push(p),
                    }
                }
                format!("/{}", parts.join("/"))
            };
        }
        Vec::new()
    }

    /// Before anything is written: what the file system's journal holds is put in its place, as
    /// Linux does when it mounts it (`jbd2`). A printer here is switched off, not shut down, so
    /// its file systems are left with their last changes only in their journals; debugfs neither
    /// applies nor heeds them, and Linux replays them at the next start over whatever was
    /// written in the meantime - that is lost, and the file system damaged (block bitmaps with
    /// bad checksums, seen on a K1 Max and the Hi). Where the journal cannot be replayed, nothing
    /// is written. Never while the printer runs: its Linux has the file system mounted
    /// (`Machine::may_write`).
    pub fn settle(&self) -> Result<()> {
        if !crate::ext4::needs_recovery(self.image, self.offset) {
            return Ok(());
        }
        if let Err(e) = crate::jbd2::replay(self.image, self.offset) {
            bail!("The printer was switched off while its storage was in use: its last changes are still only in the \
                   file system's journal, and they could not be put in place first ({e:#}). Nothing was written into \
                   its storage, as the printer would undo it at its next start and damage the file system.");
        }
        Ok(())
    }

    /// Stores a file, in place of one of that name.
    pub fn write(&self, path: &str, from: &Path) -> Result<()> {
        if path.contains(char::is_whitespace) || from.to_string_lossy().contains('"') {
            bail!("file names with spaces cannot be stored yet: {path}");
        }
        self.settle()?;
        self.run(&format!("rm {path}"), true)?;
        self.run(&format!("write \"{}\" {path}", from.display()), true)?;
        let name = path.rsplit('/').next().unwrap_or(path);
        let dir = path.rsplit_once('/').map(|(d, _)| d).filter(|d| !d.is_empty()).unwrap_or("/");
        if !self.list(dir).iter().any(|e| e.name == name) {
            bail!("could not store {path} in the printer's storage");
        }
        Ok(())
    }

    /// Several debugfs commands in one go, for what the calls above cannot do (modes, links, nodes).
    pub fn script(&self, commands: &[String]) -> Result<()> {
        if !self.usable() {
            bail!("debugfs (from e2fsprogs) is needed to put files into a printer's storage and was not found");
        }
        self.settle()?;
        let file = std::env::temp_dir().join(format!("scribbler-debugfs-{}-{:x}.txt", std::process::id(), self.offset));
        std::fs::write(&file, commands.join("\n") + "\n")?;
        let mut c = Command::new(crate::paths::tool("debugfs"));
        c.arg("-w").arg("-f").arg(&file).arg(format!("{}?offset={}", self.image.display(), self.offset));
        let r = quiet(&mut c).output();
        let _ = std::fs::remove_file(&file);
        r.context("debugfs (from e2fsprogs) is needed to put files into a printer's storage and was not found")?;
        Ok(())
    }

    /// Whether debugfs is there and reads this file system.
    pub fn usable(&self) -> bool {
        !self.list("/").is_empty()
    }

    /// Makes a directory and those above it, those that are not there. (debugfs's mkdir of a name
    /// that is there already - 1.47.4 - leaves a directory of its own behind that is in no
    /// directory and no bitmap: the next file written got its block too, and both were damaged.)
    pub fn mkdirs(&self, path: &str) -> Result<()> {
        self.settle()?;
        let mut at = String::new();
        for part in path.split('/').filter(|p| !p.is_empty()) {
            let there = self.list(if at.is_empty() { "/" } else { &at }).iter().any(|e| e.name == part);
            at.push('/');
            at.push_str(part);
            if !there {
                self.run(&format!("mkdir {at}"), true)?;
            }
        }
        Ok(())
    }
}

/// What the launcher reads of a file system in a printer's storage, whatever kind it is: ext4
/// (`Fs`, through debugfs) or UBIFS (`nand::UbifsVolume`, the NAND printers' volumes).
pub trait Files {
    /// The entries of a directory; empty when it is not there.
    fn list(&self, dir: &str) -> Vec<Entry>;
    /// A file's contents; empty when it is not there.
    fn read(&self, path: &str) -> Vec<u8>;
    /// The same, through symbolic links inside the file system.
    fn read_following(&self, path: &str) -> Vec<u8>;
}

impl Files for Fs<'_> {
    fn list(&self, dir: &str) -> Vec<Entry> {
        Fs::list(self, dir)
    }
    fn read(&self, path: &str) -> Vec<u8> {
        Fs::read(self, path)
    }
    fn read_following(&self, path: &str) -> Vec<u8> {
        Fs::read_following(self, path)
    }
}

/// Tells the file system that the file will be mostly holes. Unix file systems need no telling;
/// on Windows a file is stored in full otherwise, all 8 GB of an image.
pub fn make_sparse(f: &File) {
    #[cfg(windows)]
    {
        use std::os::windows::io::AsRawHandle;
        use std::ptr::null_mut;
        #[link(name = "kernel32")]
        extern "system" {
            fn DeviceIoControl(h: *mut std::ffi::c_void, code: u32, inb: *mut std::ffi::c_void, inl: u32, outb: *mut std::ffi::c_void, outl: u32, ret: *mut u32, ov: *mut std::ffi::c_void) -> i32;
        }
        let mut ret = 0u32;
        // FSCTL_SET_SPARSE
        unsafe { DeviceIoControl(f.as_raw_handle() as *mut _, 0x0009_00C4, null_mut(), 0, null_mut(), 0, &mut ret, null_mut()) };
    }
    let _ = f;
}
