//! Looking into a printer's eMMC image, and putting files into it while the printer is off.
//!
//! The file systems are ext2 to ext4, read and written by this program's own code (the `ext4fs`
//! crate): no outside program, the same on Linux, macOS and Windows. For one release
//! SCRIBBLER_EXT4=debugfs still makes e2fsprogs' debugfs do the work, to compare.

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

/// SCRIBBLER_EXT4=debugfs: the file systems are read and written by e2fsprogs' debugfs, as
/// before this program had its own ext4 code - kept for one release, to compare the two.
fn by_debugfs() -> bool {
    static OLD: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    *OLD.get_or_init(|| std::env::var("SCRIBBLER_EXT4").is_ok_and(|v| v == "debugfs"))
}

impl<'a> Fs<'a> {
    pub fn open(image: &'a Path, part: &str) -> Option<Fs<'a>> {
        partition(image, part).map(|offset| Fs { image, offset })
    }

    /// The file system opened for reading (what a pending journal holds is not seen).
    fn reader(&self) -> Result<ext4fs::Fs> {
        let part = ext4fs::Part::open(self.image, self.offset, None, false).with_context(|| format!("opening {}", self.image.display()))?;
        Ok(ext4fs::Fs::open(Box::new(part))?)
    }

    /// The file system opened for writing, its journal put in place first (`settle`).
    fn writer(&self) -> Result<ext4fs::Fs> {
        self.settle()?;
        let part = ext4fs::Part::open(self.image, self.offset, None, true).with_context(|| format!("opening {}", self.image.display()))?;
        ext4fs::Fs::open_rw(Box::new(part)).map_err(|e| anyhow::anyhow!("The printer's storage cannot be written to here: {e}. Nothing was changed in it."))
    }

    fn run(&self, command: &str, write: bool) -> Result<Vec<u8>> {
        let mut c = Command::new(crate::paths::tool("debugfs"));
        c.arg(if write { "-w" } else { "-c" }).arg("-R").arg(command).arg(format!("{}?offset={}", self.image.display(), self.offset));
        let out = quiet(&mut c).output().context("debugfs (from e2fsprogs) is needed to look into a printer's storage and was not found")?;
        Ok(out.stdout)
    }

    /// The entries of a directory; empty when it is not there.
    pub fn list(&self, dir: &str) -> Vec<Entry> {
        if !by_debugfs() {
            let Ok(mut fs) = self.reader() else { return Vec::new() };
            let Ok(entries) = fs.lookup_following(dir).and_then(|ino| fs.read_dir(ino)) else { return Vec::new() };
            return entries
                .iter()
                .filter_map(|e| {
                    let st = fs.stat(e.ino).ok()?;
                    let dir = st.kind == ext4fs::FileKind::Dir;
                    Some(Entry { name: e.name(), dir, bytes: if dir { 0 } else { st.size }, link: st.kind == ext4fs::FileKind::Link })
                })
                .collect();
        }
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

    /// A file's contents; empty when it is not there (or is not a file).
    pub fn read(&self, path: &str) -> Vec<u8> {
        if !by_debugfs() {
            let Ok(mut fs) = self.reader() else { return Vec::new() };
            let Ok(st) = fs.stat_path(path) else { return Vec::new() };
            if st.kind != ext4fs::FileKind::File {
                return Vec::new();
            }
            return fs.read_file(st.ino).unwrap_or_default();
        }
        self.run(&format!("cat {path}"), false).unwrap_or_default()
    }

    /// Where a symbolic link points, as written in it; None: not a link.
    pub fn link_target(&self, path: &str) -> Option<String> {
        if !by_debugfs() {
            let mut fs = self.reader().ok()?;
            let st = fs.stat_path(path).ok()?;
            if st.kind != ext4fs::FileKind::Link {
                return None;
            }
            return Some(String::from_utf8_lossy(&fs.read_link(st.ino).ok()?).to_string());
        }
        let text = String::from_utf8_lossy(&self.run(&format!("stat {path}"), false).unwrap_or_default()).to_string();
        if !text.contains("Type: symlink") {
            return None;
        }
        // a short one is in the inode ("Fast link dest: "..."), a long one is the file's contents
        match text.lines().find_map(|l| l.trim().strip_prefix("Fast link dest: ")) {
            Some(t) => Some(t.trim().trim_matches('"').to_string()),
            None => Some(String::from_utf8_lossy(&self.run(&format!("cat {path}"), false).unwrap_or_default()).trim_end_matches('\0').to_string()),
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
                // beside the link; ".." steps are taken here, a plain path is looked up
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
    /// its file systems are left with their last changes only in their journals; Linux replays
    /// them at the next start over whatever was written in the meantime - that is lost, and the
    /// file system damaged (block bitmaps with bad checksums, seen on a K1 Max and the Hi).
    /// Where the journal cannot be replayed, nothing is written. Never while the printer runs:
    /// its Linux has the file system mounted (`Machine::may_write`).
    pub fn settle(&self) -> Result<()> {
        if !crate::ext4::needs_recovery(self.image, self.offset) {
            return Ok(());
        }
        if let Err(e) = crate::jbd2::replay_path(self.image, self.offset) {
            bail!("The printer was switched off while its storage was in use: its last changes are still only in the \
                   file system's journal, and they could not be put in place first ({e:#}). Nothing was written into \
                   its storage, as the printer would undo it at its next start and damage the file system.");
        }
        Ok(())
    }

    /// Stores a file, in place of one of that name: root's, with the permissions the file has here
    /// (0644 on Windows).
    pub fn write(&self, path: &str, from: &Path) -> Result<()> {
        if !by_debugfs() {
            let mut fs = self.writer()?;
            let mut file = File::open(from).with_context(|| format!("opening {}", from.display()))?;
            #[cfg(unix)]
            let mode = {
                use std::os::unix::fs::PermissionsExt;
                (file.metadata()?.permissions().mode() & 0o7777) as u16
            };
            #[cfg(not(unix))]
            let mode = 0o644;
            fs.write_file(path, &mut file, mode, 0, 0).map_err(|e| anyhow::anyhow!("could not store {path} in the printer's storage: {e}"))?;
            fs.sync()?;
            return Ok(());
        }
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

    /// Several changes in one go, for what the calls above cannot do (modes, links, nodes), each
    /// a line as debugfs takes it:
    ///   sif PATH mode OCTAL | sif PATH uid N | sif PATH gid N    permissions (the type stays), owner
    ///   rm PATH | unlink PATH | rmdir PATH                       nothing there: nothing done
    ///   mkdir PATH                                               there already: left as it is
    ///   symlink LINK TARGET                                      a name that is there is left as it is
    ///   cd DIR                                                   for the names that follow
    ///   mknod NAME c|b MAJOR MINOR | mknod NAME p                (c 0 0: an overlay's whiteout)
    pub fn script(&self, commands: &[String]) -> Result<()> {
        if !by_debugfs() {
            use ext4fs::ErrorKind::{Exists, NotFound};
            let mut fs = self.writer()?;
            let mut cwd = String::new();
            for line in commands {
                let w: Vec<&str> = line.split_whitespace().collect();
                let at = |p: &str| if p.starts_with('/') { p.to_string() } else { format!("{cwd}/{p}") };
                let number = |v: &str| v.parse::<u32>().map_err(|_| anyhow::anyhow!("not a number in: {line}"));
                let r = match w[..] {
                    ["sif", path, "mode", mode] => fs.set_mode(&at(path), (u32::from_str_radix(mode, 8).map_err(|_| anyhow::anyhow!("not a mode in: {line}"))? & 0o7777) as u16),
                    ["sif", path, "uid", uid] => fs.set_owner(&at(path), Some(number(uid)?), None),
                    ["sif", path, "gid", gid] => fs.set_owner(&at(path), None, Some(number(gid)?)),
                    ["rm", path] | ["unlink", path] => fs.remove(&at(path)).or_else(|e| if e.kind == NotFound { Ok(()) } else { Err(e) }),
                    ["rmdir", path] => fs.rmdir(&at(path)).or_else(|e| if e.kind == NotFound { Ok(()) } else { Err(e) }),
                    ["mkdir", path] => fs.mkdir(&at(path), 0o755, 0, 0).map(drop).or_else(|e| if e.kind == Exists { Ok(()) } else { Err(e) }),
                    ["symlink", link, target] => fs.symlink(&at(link), target.as_bytes(), 0, 0).map(drop).or_else(|e| if e.kind == Exists { Ok(()) } else { Err(e) }),
                    ["cd", dir] => {
                        let to = at(dir);
                        match fs.stat_path(&to) {
                            Ok(st) if st.kind == ext4fs::FileKind::Dir => {
                                cwd = to.trim_end_matches('/').to_string();
                                Ok(())
                            }
                            Ok(_) => bail!("{to} in the printer's storage is not a directory"),
                            Err(e) => Err(e),
                        }
                    }
                    ["mknod", name, kind, ..] if matches!(kind, "c" | "b" | "p") => {
                        let n = |i: usize| w.get(i).map(|v| number(v)).unwrap_or(Ok(0));
                        // (as debugfs makes them: no permission bits)
                        let mode = match kind {
                            "c" => 0o020000,
                            "b" => 0o060000,
                            _ => 0o010000,
                        };
                        fs.mknod(&at(name), mode, n(3)?, n(4)?, 0, 0).map(drop).or_else(|e| if e.kind == Exists { Ok(()) } else { Err(e) })
                    }
                    _ => bail!("not a change that can be made in a printer's storage: {line}"),
                };
                r.map_err(|e| anyhow::anyhow!("in the printer's storage, {line}: {e}"))?;
            }
            fs.sync()?;
            return Ok(());
        }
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

    /// Whether the file system can be read here.
    pub fn usable(&self) -> bool {
        if !by_debugfs() {
            return self.reader().is_ok();
        }
        !self.list("/").is_empty()
    }

    /// The same, with the reason when it cannot: no file system there, or one with features
    /// this program does not know (it then says which).
    pub fn check(&self) -> Result<()> {
        if !by_debugfs() {
            return self.reader().map(drop).map_err(|e| anyhow::anyhow!("the printer's storage cannot be read here: {e:#}"));
        }
        if !self.usable() {
            bail!("debugfs (from e2fsprogs) is needed to put files into the printer's storage (SCRIBBLER_EXT4=debugfs is set), and it was not found");
        }
        Ok(())
    }

    /// Makes a directory and those above it, those that are not there. (debugfs's mkdir of a name
    /// that is there already - 1.47.4 - leaves a directory of its own behind that is in no
    /// directory and no bitmap: the next file written got its block too, and both were damaged.)
    pub fn mkdirs(&self, path: &str) -> Result<()> {
        if !by_debugfs() {
            let mut fs = self.writer()?;
            fs.mkdir_all(path, 0o755, 0, 0).map_err(|e| anyhow::anyhow!("could not make {path} in the printer's storage: {e}"))?;
            fs.sync()?;
            return Ok(());
        }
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
/// (`Fs`) or UBIFS (`nand::UbifsVolume`, the NAND printers' volumes).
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

#[cfg(test)]
mod tests {
    use super::*;

    /// What the launcher does to a stopped printer's storage, on COPIES of real images, to be
    /// run once as it is and once with SCRIBBLER_EXT4=debugfs on other copies; the two results
    /// are then compared from outside (file by file, and by e2fsck):
    ///   SCRIBBLER_REAL_KIND=k1c|hi|sv08|u1 SCRIBBLER_REAL_IMAGE=copy.img SCRIBBLER_REAL_ADBD=nocry-adbd-ARCH \
    ///     cargo test -p scribbler-core --release -- --ignored on_a_copy_of_a_real_image
    #[test]
    #[ignore]
    fn on_a_copy_of_a_real_image() {
        let image = std::path::PathBuf::from(std::env::var("SCRIBBLER_REAL_IMAGE").expect("SCRIBBLER_REAL_IMAGE"));
        let adbd = std::path::PathBuf::from(std::env::var("SCRIBBLER_REAL_ADBD").expect("SCRIBBLER_REAL_ADBD"));
        let scratch = image.parent().unwrap().to_path_buf();
        let text = scratch.join(format!("{}.text.tmp", image.file_name().unwrap().to_string_lossy()));
        std::fs::write(&text, "#!/bin/sh\n# scribbler test\nexec /usr/bin/nocry-adbd\n").unwrap();
        let gcode = scratch.join(format!("{}.gcode.tmp", image.file_name().unwrap().to_string_lossy()));
        std::fs::write(&gcode, "G28\n".repeat(300_000)).unwrap();
        let all = |f: &str| vec![format!("sif {f} mode 0100755"), format!("sif {f} uid 0"), format!("sif {f} gid 0")];
        match std::env::var("SCRIBBLER_REAL_KIND").expect("SCRIBBLER_REAL_KIND").as_str() {
            // the K1 family: what `ingenic::development` puts into a new overlay, here into a used one;
            // a mod's Klipper file; an upload and a configuration file into userdata (ext2)
            "k1c" => {
                let fs = Fs::open(&image, "rootfs_data").unwrap();
                fs.check().unwrap();
                fs.mkdirs("/upper/etc/init.d").unwrap();
                fs.mkdirs("/upper/usr/bin").unwrap();
                fs.write("/upper/usr/bin/nocry-adbd", &adbd).unwrap();
                fs.script(&all("/upper/usr/bin/nocry-adbd")).unwrap();
                fs.write("/upper/etc/init.d/S99scribbler-adbd", &text).unwrap();
                fs.script(&all("/upper/etc/init.d/S99scribbler-adbd")).unwrap();
                fs.script(&["cd /upper/etc/init.d".to_string(), "mknod S99test_gone c 0 0".to_string(), "mknod S98other_gone c 0 0".to_string()]).unwrap();
                fs.mkdirs("/upper/usr/share/klipper/klippy/extras").unwrap();
                fs.write("/upper/usr/share/klipper/klippy/extras/scribbler_test.py", &text).unwrap();
                let data = Fs::open(&image, "userdata").unwrap();
                data.mkdirs("/printer_data/gcodes").unwrap();
                data.write("/printer_data/gcodes/scribbler-test.gcode", &gcode).unwrap();
                data.write("/printer_data/config/scribbler-test.cfg", &text).unwrap();
                data.mkdirs("/printer_data/gcodes").unwrap();
                data.write("/printer_data/gcodes/scribbler-test.gcode", &gcode).unwrap();
            }
            // the Hi: as `allwinner::development` (services with their links, whiteouts, programs), an upload
            "hi" => {
                let fs = Fs::open(&image, "rootfs_data").unwrap();
                fs.check().unwrap();
                for (name, order) in [("scribbler-shell", 99), ("scribbler-adbd", 98)] {
                    fs.mkdirs("/upper/etc/init.d").unwrap();
                    fs.mkdirs("/upper/etc/rc.d").unwrap();
                    fs.write(&format!("/upper/etc/init.d/{name}"), &text).unwrap();
                    fs.script(&[format!("sif /upper/etc/init.d/{name} mode 0100755"), format!("rm /upper/etc/rc.d/S{order}{name}"),
                                format!("symlink /upper/etc/rc.d/S{order}{name} ../init.d/{name}")]).unwrap();
                }
                fs.script(&["cd /upper/etc/rc.d".to_string(), "mknod S50test_gone c 0 0".to_string()]).unwrap();
                fs.mkdirs("/upper/usr/bin").unwrap();
                fs.write("/upper/usr/bin/nocry-adbd", &adbd).unwrap();
                fs.script(&["sif /upper/usr/bin/nocry-adbd mode 0100755".to_string()]).unwrap();
                let data = Fs::open(&image, "UDISK").unwrap();
                data.mkdirs("/printer_data/gcodes").unwrap();
                data.write("/printer_data/gcodes/scribbler-test.gcode", &gcode).unwrap();
            }
            // the SV08: the launcher's own functions, into Debian's root file system; a screen change; an upload
            "sv08" => {
                crate::sovol::add_shell(&image, &scratch).unwrap();
                crate::sovol::add_adb(&image, &scratch, &adbd, Some(3), true).unwrap();
                crate::sovol::set_screen(&image, "knob").unwrap();
                crate::sovol::set_screen(&image, "touch").unwrap();
                let fs = crate::sovol::root(&image).unwrap();
                fs.mkdirs("/home/sovol/printer_data/gcodes").unwrap();
                fs.write("/home/sovol/printer_data/gcodes/scribbler-test.gcode", &gcode).unwrap();
                // into hashed directories
                fs.write("/home/sovol/klipper/klippy/extras/scribbler_test.py", &text).unwrap();
                fs.write("/usr/bin/scribbler-test", &text).unwrap();
            }
            // the U1: the launcher's own functions, into oem (checksums, a journal to replay); an upload
            "u1" => {
                crate::snapmaker::add_adb(&image, &scratch, &adbd, Some(1), true).unwrap();
                crate::snapmaker::join_wifi(&image, &scratch, true).unwrap();
                let fs = Fs::open(&image, "oem").unwrap();
                // (its printer_data/gcodes is a link into another partition)
                assert!(fs.mkdirs("/printer_data/gcodes").is_err() || by_debugfs());
                fs.mkdirs("/printer_data/config/scribbler-test").unwrap();
                fs.write("/printer_data/config/scribbler-test/test.gcode", &gcode).unwrap();
                let data = Fs::open(&image, "userdata").unwrap();
                data.mkdirs("/scribbler-test/deep/er").unwrap();
                data.write("/scribbler-test/deep/er/file.gcode", &gcode).unwrap();
            }
            other => panic!("no kind {other}"),
        }
        let _ = std::fs::remove_file(text);
        let _ = std::fs::remove_file(gcode);
    }
}
