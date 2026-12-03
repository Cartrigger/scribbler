//! Makes an empty ext4 file system in a partition of an image, so that a printer whose firmware
//! formats its data partitions at its first start (minutes, in an emulator) finds them ready,
//! and so that files can be put there before that start (`disk::Fs`). No outside program.
//!
//! It is the plain kind every Linux mounts: 4 KiB blocks (1 KiB under 64 MiB), a journal, extents,
//! directory entries with types, no checksums, no 64-bit block numbers (so up to 16 TiB), no
//! resize reserve. The region must be zeroes (a new image is): inode tables are not written.
//! Checked against e2fsprogs' e2fsck in this file's tests where that is installed.

use anyhow::{bail, Result};
use std::fs::File;
use std::io::{Seek, SeekFrom, Write};

const COMPAT_HAS_JOURNAL: u32 = 0x4;
const COMPAT_EXT_ATTR: u32 = 0x8;
const INCOMPAT_FILETYPE: u32 = 0x2;
const INCOMPAT_EXTENTS: u32 = 0x40;
const RO_SPARSE_SUPER: u32 = 0x1;
const RO_LARGE_FILE: u32 = 0x2;
const RO_EXTRA_ISIZE: u32 = 0x40;
const INODE_SIZE: u64 = 256;
const EXTENTS_FL: u32 = 0x80000;

fn put16(b: &mut [u8], at: usize, v: u16) {
    b[at..at + 2].copy_from_slice(&v.to_le_bytes());
}

fn put32(b: &mut [u8], at: usize, v: u32) {
    b[at..at + 4].copy_from_slice(&v.to_le_bytes());
}

fn put32be(b: &mut [u8], at: usize, v: u32) {
    b[at..at + 4].copy_from_slice(&v.to_be_bytes());
}

/// groups 0, 1 and the powers of 3, 5 and 7 carry a copy of the superblock and the group table
fn has_super(g: u64) -> bool {
    let power = |n: u64| {
        let mut p = n;
        while p < g {
            p *= n;
        }
        p == g
    };
    g <= 1 || power(3) || power(5) || power(7)
}

fn set_bits(map: &mut [u8], from: u64, to: u64) {
    for i in from..to {
        map[(i / 8) as usize] |= 1 << (i % 8);
    }
}

/// An inode: mode, links, bytes, and its blocks as one run (first, count).
fn inode(mode: u16, links: u16, size: u64, first: u64, count: u64, bs: u64, now: u32) -> Vec<u8> {
    let mut i = vec![0u8; INODE_SIZE as usize];
    put16(&mut i, 0, mode);
    put32(&mut i, 4, size as u32);
    for at in [8, 12, 16] {
        put32(&mut i, at, now);
    }
    put16(&mut i, 26, links);
    put32(&mut i, 28, (count * bs / 512) as u32);
    put32(&mut i, 32, EXTENTS_FL);
    // the extent tree's root, in the inode: a header and one extent
    put16(&mut i, 40, 0xf30a);
    put16(&mut i, 42, 1);
    put16(&mut i, 44, 4);
    put16(&mut i, 46, 0);
    put32(&mut i, 52, 0);
    put16(&mut i, 56, count as u16);
    put16(&mut i, 58, (first >> 32) as u16);
    put32(&mut i, 60, first as u32);
    put32(&mut i, 108, (size >> 32) as u32);
    put16(&mut i, 128, 32); // the fields beyond the first 128 bytes that are in use
    put32(&mut i, 144, now); // creation time
    i
}

fn dir_entry(b: &mut [u8], at: usize, ino: u32, rec_len: usize, name: &str) {
    put32(b, at, ino);
    put16(b, at + 4, rec_len as u16);
    b[at + 6] = name.len() as u8;
    b[at + 7] = 2; // a directory
    b[at + 8..at + 8 + name.len()].copy_from_slice(name.as_bytes());
}

/// 16 bytes that differ from one call to the next (a file system's name for itself; nothing secret).
pub fn random16() -> [u8; 16] {
    use std::hash::{BuildHasher, Hasher};
    let mut out = [0u8; 16];
    for half in out.chunks_mut(8) {
        // each RandomState is keyed from the operating system's randomness
        let mut h = std::collections::hash_map::RandomState::new().build_hasher();
        h.write_u128(std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map(|d| d.as_nanos()).unwrap_or(0));
        half.copy_from_slice(&h.finish().to_le_bytes());
    }
    out
}

/// An empty file system in `bytes` of `image` from `offset` on.
pub fn make(image: &mut File, offset: u64, bytes: u64, label: &str) -> Result<()> {
    let bs: u64 = if bytes >= 64 << 20 { 4096 } else { 1024 };
    let first_data: u64 = if bs == 1024 { 1 } else { 0 };
    let bpg = 8 * bs;
    let mut blocks = bytes / bs;
    if blocks > u32::MAX as u64 {
        bail!("too large for this kind of file system");
    }
    let ratio = if bs == 4096 { 16384 } else { 4096 }; // bytes of the partition for each inode
    let journal: u64 = if bs == 4096 { (blocks / 32).clamp(1024, 16384) } else { 1024 };
    let (mut groups, mut ipg, mut itable, mut gdt);
    loop {
        groups = (blocks - first_data).div_ceil(bpg);
        ipg = ((bytes / ratio).div_ceil(groups.max(1))).clamp(16, bpg).div_ceil(bs / INODE_SIZE) * (bs / INODE_SIZE);
        ipg = ipg.div_ceil(8) * 8;
        itable = ipg * INODE_SIZE / bs;
        gdt = (groups * 32).div_ceil(bs);
        // a last group too small to hold its own tables is left off
        let last = blocks - first_data - (groups - 1) * bpg;
        if groups > 1 && last < 1 + gdt + 2 + itable + 50 {
            blocks = first_data + (groups - 1) * bpg;
            continue;
        }
        break;
    }
    let overhead = |g: u64| (if has_super(g) { 1 + gdt } else { 0 }) + 2 + itable;
    if groups == 0 || blocks < first_data + overhead(0) + 2 + journal + 16 {
        bail!("too small for a file system with a journal");
    }
    let start = |g: u64| first_data + g * bpg;
    let in_group = |g: u64| if g == groups - 1 { blocks - start(g) } else { bpg };
    let bitmap_at = |g: u64| start(g) + if has_super(g) { 1 + gdt } else { 0 };
    // in the first group, behind its tables: the root directory, lost+found, the journal
    let root_block = start(0) + overhead(0);
    let lost_block = root_block + 1;
    let journal_block = lost_block + 1;
    let used0 = overhead(0) + 2 + journal;
    let now = std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map(|d| d.as_secs() as u32).unwrap_or(0);
    let uuid = random16();

    let mut put_at = |at: u64, data: &[u8]| -> Result<()> {
        image.seek(SeekFrom::Start(offset + at))?;
        image.write_all(data)?;
        Ok(())
    };

    // the groups: their bitmaps, and the table of them
    let mut table = vec![0u8; (gdt * bs) as usize];
    let (mut free_blocks, mut free_inodes) = (0u64, 0u64);
    for g in 0..groups {
        let used = if g == 0 { used0 } else { overhead(g) };
        let mut map = vec![0u8; bs as usize];
        set_bits(&mut map, 0, used);
        set_bits(&mut map, in_group(g), bpg); // beyond the end of a short last group
        put_at((bitmap_at(g)) * bs, &map)?;
        let mut imap = vec![0u8; bs as usize];
        let used_inodes = if g == 0 { 11 } else { 0 }; // the reserved ones; the last of them is lost+found
        set_bits(&mut imap, 0, used_inodes);
        set_bits(&mut imap, ipg, bpg);
        put_at((bitmap_at(g) + 1) * bs, &imap)?;
        let d = (g * 32) as usize;
        put32(&mut table, d, bitmap_at(g) as u32);
        put32(&mut table, d + 4, bitmap_at(g) as u32 + 1);
        put32(&mut table, d + 8, bitmap_at(g) as u32 + 2);
        put16(&mut table, d + 12, (in_group(g) - used) as u16);
        put16(&mut table, d + 14, (ipg - used_inodes) as u16);
        put16(&mut table, d + 16, if g == 0 { 2 } else { 0 });
        free_blocks += in_group(g) - used;
        free_inodes += ipg - used_inodes;
    }

    // the inodes there are: the root directory (2), the journal (8), lost+found (11)
    let journal_inode = inode(0o100600, 1, journal * bs, journal_block, journal, bs, now);
    let mut inodes = vec![0u8; (12 * INODE_SIZE) as usize];
    for (n, i) in [(2, inode(0o040755, 3, bs, root_block, 1, bs, now)), (8, journal_inode.clone()), (11, inode(0o040700, 2, bs, lost_block, 1, bs, now))] {
        let at = ((n - 1) * INODE_SIZE) as usize;
        inodes[at..at + INODE_SIZE as usize].copy_from_slice(&i);
    }
    put_at((bitmap_at(0) + 2) * bs, &inodes)?;
    let mut dir = vec![0u8; bs as usize];
    dir_entry(&mut dir, 0, 2, 12, ".");
    dir_entry(&mut dir, 12, 2, 12, "..");
    dir_entry(&mut dir, 24, 11, bs as usize - 24, "lost+found");
    put_at((root_block) * bs, &dir)?;
    let mut dir = vec![0u8; bs as usize];
    dir_entry(&mut dir, 0, 11, 12, ".");
    dir_entry(&mut dir, 12, 2, bs as usize - 12, "..");
    put_at((lost_block) * bs, &dir)?;

    // the journal: empty, its own superblock in its first block (big-endian, as jbd2 has it)
    let mut j = vec![0u8; bs as usize];
    put32be(&mut j, 0, 0xc03b_3998);
    put32be(&mut j, 4, 4); // a superblock of the second version
    put32be(&mut j, 12, bs as u32);
    put32be(&mut j, 16, journal as u32);
    put32be(&mut j, 20, 1); // the first block of the log
    put32be(&mut j, 24, 1); // the first transaction's number
    j[48..64].copy_from_slice(&uuid);
    put32be(&mut j, 64, 1); // one file system uses it
    put_at((journal_block) * bs, &j)?;

    let mut sb = vec![0u8; 1024];
    put32(&mut sb, 0, (ipg * groups) as u32);
    put32(&mut sb, 4, blocks as u32);
    put32(&mut sb, 12, free_blocks as u32);
    put32(&mut sb, 16, free_inodes as u32);
    put32(&mut sb, 20, first_data as u32);
    put32(&mut sb, 24, if bs == 4096 { 2 } else { 0 });
    put32(&mut sb, 28, if bs == 4096 { 2 } else { 0 });
    put32(&mut sb, 32, bpg as u32);
    put32(&mut sb, 36, bpg as u32);
    put32(&mut sb, 40, ipg as u32);
    put32(&mut sb, 48, now);
    put16(&mut sb, 54, 0xffff); // never checked for the number of mounts
    put16(&mut sb, 56, 0xef53);
    put16(&mut sb, 58, 1); // unmounted cleanly
    put16(&mut sb, 60, 1); // on an error: go on
    put32(&mut sb, 64, now);
    put32(&mut sb, 76, 1); // the revision with features
    put32(&mut sb, 84, 11);
    put16(&mut sb, 88, INODE_SIZE as u16);
    put32(&mut sb, 92, COMPAT_HAS_JOURNAL | COMPAT_EXT_ATTR);
    put32(&mut sb, 96, INCOMPAT_FILETYPE | INCOMPAT_EXTENTS);
    put32(&mut sb, 100, RO_SPARSE_SUPER | RO_LARGE_FILE | RO_EXTRA_ISIZE);
    sb[104..120].copy_from_slice(&uuid);
    let name = label.as_bytes();
    sb[120..120 + name.len().min(16)].copy_from_slice(&name[..name.len().min(16)]);
    put32(&mut sb, 224, 8); // the journal's inode
    let seed = random16();
    sb[236..252].copy_from_slice(&seed);
    sb[252] = 1; // directory hash: half MD4
    sb[253] = 1; // further down: a copy of the journal inode's block map
    put32(&mut sb, 256, 0xc); // user attributes and access lists, as mke2fs sets
    put32(&mut sb, 264, now);
    sb[268..328].copy_from_slice(&journal_inode[40..100]);
    sb[328..332].copy_from_slice(&journal_inode[108..112]);
    sb[332..336].copy_from_slice(&journal_inode[4..8]);
    put16(&mut sb, 348, 32);
    put16(&mut sb, 350, 32);
    put32(&mut sb, 352, 1); // directory hashes of signed characters
    for g in (0..groups).filter(|g| has_super(*g)) {
        put16(&mut sb, 90, g as u16);
        if g == 0 {
            // always at byte 1024 of the partition, whatever the block size
            put_at(1024, &sb)?;
        } else {
            put_at((start(g)) * bs, &sb)?;
        }
        put_at((start(g) + 1) * bs, &table)?;
    }
    Ok(())
}

/// Whether the file system at `offset` was in use when it was last let go of (a printer that
/// was switched off, not shut down): what its journal holds has not been written to its place,
/// and writing into it from outside would be undone or mixed up at its next start.
pub fn needs_recovery(image: &std::path::Path, offset: u64) -> bool {
    use std::io::Read;
    let mut sb = [0u8; 128];
    let Ok(mut f) = File::open(image) else { return false };
    if f.seek(SeekFrom::Start(offset + 1024)).is_err() || f.read_exact(&mut sb).is_err() {
        return false;
    }
    u16::from_le_bytes([sb[56], sb[57]]) == 0xef53 && u32::from_le_bytes([sb[96], sb[97], sb[98], sb[99]]) & 0x4 != 0
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::process::Command;

    fn tool(name: &str) -> Option<std::path::PathBuf> {
        ["/usr/sbin", "/sbin", "/usr/bin"].iter().map(|d| std::path::Path::new(d).join(name)).find(|p| p.is_file())
    }

    /// Made in a file of its own, then looked over by e2fsck (which knows no offsets).
    fn check(bytes: u64) {
        let path = std::env::temp_dir().join(format!("scribbler-ext4-test-{}-{bytes}.img", std::process::id()));
        let mut f = std::fs::OpenOptions::new().read(true).write(true).create(true).truncate(true).open(&path).unwrap();
        f.set_len(bytes).unwrap();
        make(&mut f, 0, bytes, "test").unwrap();
        drop(f);
        assert!(!needs_recovery(&path, 0));
        if let Some(fsck) = tool("e2fsck") {
            let out = Command::new(fsck).arg("-fn").arg(&path).output().unwrap();
            assert!(out.status.success(), "e2fsck on {bytes} bytes: {}{}", String::from_utf8_lossy(&out.stdout), String::from_utf8_lossy(&out.stderr));
        } else {
            eprintln!("no e2fsck here: the file system was made but not checked");
        }
        // what the launcher itself does with such a file system: directories, a file, a link
        if tool("debugfs").is_some() {
            let fs = crate::disk::Fs { image: &path, offset: 0 };
            let src = path.with_extension("txt");
            std::fs::write(&src, b"hello\n").unwrap();
            fs.mkdirs("/upper/etc/init.d").unwrap();
            fs.write("/upper/etc/init.d/x", &src).unwrap();
            // made again, as each upload does: what is there stays as it is
            fs.mkdirs("/upper/etc/init.d").unwrap();
            fs.write("/upper/etc/init.d/y", &src).unwrap();
            fs.script(&["sif /upper/etc/init.d/x mode 0100755".into(), "mkdir /upper/etc/rc.d".into(),
                        "symlink /upper/etc/rc.d/S11x ../init.d/x".into(), "cd /upper/etc/rc.d".into(), "mknod S99app c 0 0".into()]).unwrap();
            assert_eq!(fs.read("/upper/etc/init.d/x"), b"hello\n");
            let names: Vec<String> = fs.list("/upper/etc/rc.d").into_iter().map(|e| e.name).collect();
            assert_eq!(names, ["S11x", "S99app"]);
            if let Some(fsck) = tool("e2fsck") {
                let out = Command::new(fsck).arg("-fn").arg(&path).output().unwrap();
                assert!(out.status.success(), "e2fsck after writing: {}", String::from_utf8_lossy(&out.stdout));
            }
            let _ = std::fs::remove_file(src);
        }
        let _ = std::fs::remove_file(path);
    }

    #[test]
    fn e2fsck_finds_nothing_wrong() {
        check(4 << 20); // the Hi's sec_storage: 1 KiB blocks
        check(512 << 20); // its rootfs_data
        check(5_300_000_000 / 4096 * 4096 + 512); // like its UDISK: many groups, a short last one
        check((128 << 20) * 3 + (2 << 20)); // a last group too small to keep
    }

    /// A printer switched off while its file system was mounted: the last changes to its
    /// metadata only in the journal. A file put in from outside must still be there once Linux
    /// has replayed the journal (e2fsck replays it as the kernel does), and the file system be
    /// sound. Without the replay before the write (`disk::Fs::settle`) the file was lost and
    /// e2fsck found the bitmaps wrong (seen with this test, and on a K1 Max).
    #[test]
    fn a_write_survives_the_journal_replay() {
        let (Some(debugfs), Some(fsck)) = (tool("debugfs"), tool("e2fsck")) else {
            eprintln!("no debugfs or e2fsck here: not tried");
            return;
        };
        let at: u64 = 1 << 20; // a partition of an image, as on the printers
        let bytes: u64 = 64 << 20;
        let path = std::env::temp_dir().join(format!("scribbler-journal-test-{}.img", std::process::id()));
        let mut f = std::fs::OpenOptions::new().read(true).write(true).create(true).truncate(true).open(&path).unwrap();
        f.set_len(at + bytes).unwrap();
        make(&mut f, at, bytes, "test").unwrap();
        drop(f);
        let dev = format!("{}?offset={at}", path.display());
        let fs = crate::disk::Fs { image: &path, offset: at };
        let src = path.with_extension("txt");
        std::fs::write(&src, b"kept\n").unwrap();
        fs.write("/kept", &src).unwrap();
        // the blocks a new file changes, as they are now, into the journal as one committed
        // transaction not yet written to its place (what a pulled plug leaves)
        let ask = |cmd: &str| String::from_utf8_lossy(&Command::new(&debugfs).args(["-c", "-R", cmd, &dev]).output().unwrap().stdout).to_string();
        let stats = ask("stats");
        let bs: u64 = stats.lines().find_map(|l| l.strip_prefix("Block size:")).unwrap().trim().parse().unwrap();
        let g0 = stats.lines().find(|l| l.trim_start().starts_with("Group  0:")).unwrap();
        let mut blocks: Vec<u64> = ["block bitmap at ", "inode bitmap at ", "inode table at "]
            .iter()
            .map(|k| g0.split(k).nth(1).unwrap().split(|c: char| !c.is_ascii_digit()).next().unwrap().parse().unwrap())
            .collect();
        blocks.push(ask("blocks /").split_whitespace().next().unwrap().parse().unwrap());
        let image = std::fs::read(&path).unwrap();
        let old: Vec<u8> = blocks.iter().flat_map(|b| image[(at + b * bs) as usize..(at + (b + 1) * bs) as usize].to_vec()).collect();
        let journaled = path.with_extension("blocks");
        std::fs::write(&journaled, old).unwrap();
        let list: Vec<String> = blocks.iter().map(u64::to_string).collect();
        let script = path.with_extension("debugfs");
        std::fs::write(&script, format!("jo\njw -b {} {}\njc\n", list.join(","), journaled.display())).unwrap();
        Command::new(&debugfs).arg("-w").arg("-f").arg(&script).arg(&dev).output().unwrap();
        assert!(needs_recovery(&path, at), "the journal was not left with a transaction to replay");
        // the launcher's write, then the printer's next start
        std::fs::write(&src, b"new\n").unwrap();
        fs.write("/new", &src).unwrap();
        assert!(!needs_recovery(&path, at));
        let replay = Command::new(&fsck).arg("-fy").arg(&dev).output().unwrap();
        let check = Command::new(&fsck).arg("-fn").arg(&dev).output().unwrap();
        let (new, kept) = (fs.read("/new"), fs.read("/kept"));
        for p in [&path, &src, &journaled, &script] {
            let _ = std::fs::remove_file(p);
        }
        assert!(replay.status.success() && check.status.success(), "e2fsck: {}{}", String::from_utf8_lossy(&replay.stdout), String::from_utf8_lossy(&check.stdout));
        assert_eq!(new, b"new\n");
        assert_eq!(kept, b"kept\n");
    }

    /// `disk::Fs::mkdirs` of directories that are there (each upload makes printer_data/gcodes),
    /// on a file system as the printers' mke2fs makes them: debugfs's own mkdir would leave a
    /// directory behind in no bitmap, and the file written next would share its block.
    #[test]
    fn a_directory_made_again_is_left_alone() {
        let (Some(mkfs), Some(fsck), Some(_)) = (tool("mke2fs"), tool("e2fsck"), tool("debugfs")) else {
            eprintln!("no e2fsprogs here: not tried");
            return;
        };
        let path = std::env::temp_dir().join(format!("scribbler-mkdirs-test-{}.img", std::process::id()));
        let _ = std::fs::remove_file(&path);
        let made = Command::new(mkfs).args(["-q", "-F", "-t", "ext4"]).arg(&path).arg("16M").output().unwrap();
        assert!(made.status.success());
        let fs = crate::disk::Fs { image: &path, offset: 0 };
        let src = path.with_extension("txt");
        std::fs::write(&src, b"G28\n").unwrap();
        // (checked before a file is written: in a file system this small the file may take the
        // left directory's inode as well as its block, which hides it; on a printer's it did not)
        fs.mkdirs("/printer_data/gcodes").unwrap();
        fs.mkdirs("/printer_data/gcodes").unwrap();
        let first = Command::new(&fsck).arg("-fn").arg(&path).output().unwrap();
        fs.write("/printer_data/gcodes/a.gcode", &src).unwrap();
        let then = Command::new(&fsck).arg("-fn").arg(&path).output().unwrap();
        let _ = std::fs::remove_file(&path);
        let _ = std::fs::remove_file(&src);
        for out in [first, then] {
            assert!(out.status.success(), "e2fsck: {}", String::from_utf8_lossy(&out.stdout));
        }
    }

    #[test]
    fn groups_with_a_superblock() {
        let with: Vec<u64> = (0..60).filter(|g| has_super(*g)).collect();
        assert_eq!(with, [0, 1, 3, 5, 7, 9, 25, 27, 49]);
    }
}
