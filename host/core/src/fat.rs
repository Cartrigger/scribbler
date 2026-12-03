//! FAT32 of our own: a USB stick's image made from a folder of this computer (or blank), and
//! read back - its consistency checked first - once the printer has let go of it (`usb`).
//!
//! Made: a disk with an MBR and one FAT32 partition (type 0x0C) from sector 2048, as sticks come
//! from the shop, 512-byte sectors, two FATs, long file names (every name that is not a plain
//! upper-case 8.3 one gets them, with a `NAME~N.EXT` alias). Times are UTC: FAT keeps no time zone.
//! A file of 4 GiB or more cannot be on FAT32 (its size field has 32 bits): it is left out and
//! named in `Built::left_out`, as are names FAT cannot hold.
//!
//! Read: any FAT32 volume with or without a partition table. Whatever is in the image comes from
//! the printer and is not trusted: every chain is followed against the table with each cluster
//! owned once, sizes must match their chains, and names are handed out as they are - `usb`
//! decides which of them may become a path on this computer.

use anyhow::{anyhow, bail, Context, Result};
use sha2::{Digest, Sha256};
use std::fs::File;
use std::io::{Read, Seek, SeekFrom, Write};
use std::path::{Path, PathBuf};
use std::time::{SystemTime, UNIX_EPOCH};

const SECTOR: u64 = 512;
const PART_START: u64 = 2048;
const RESERVED: u64 = 32;
const EOC: u32 = 0x0FFF_FFFF;
/// FAT32's largest file: its size is a 32-bit number.
pub const MAX_FILE: u64 = u32::MAX as u64;
/// The smallest stick made here: FAT32 needs 65525 clusters.
pub const MIN_SIZE: u64 = 64 << 20;

/// A file put into an image: its path under the folder ('/' between the names), size, the
/// folder's time for it and what was in it.
#[derive(Clone, Debug, PartialEq)]
pub struct Put {
    pub path: String,
    pub size: u64,
    pub mtime: u64,
    pub sha256: String,
}

#[derive(Debug, Default)]
pub struct Built {
    pub files: Vec<Put>,
    pub dirs: Vec<String>,
    /// what could not go onto the stick, and why
    pub left_out: Vec<(String, String)>,
    pub bytes: u64,
    pub size: u64,
}

/// What `build_with` is at: the folder being read (names seen so far), the files being written
/// (bytes of them), the image being written out to its disk.
#[derive(Clone, Copy, Debug, PartialEq)]
pub enum Phase {
    Reading { files: u64 },
    Writing { done: u64, total: u64 },
    Finishing,
}

struct Node {
    name: String,
    host: PathBuf,
    path: String,
    dir: bool,
    size: u64,
    mtime: u64,
    children: Vec<Node>,
    short: [u8; 11],
    first: u32,
    clusters: u32,
}

/// Whether FAT's long names can hold this name.
pub fn name_ok(name: &str) -> bool {
    !name.is_empty() && name != "." && name != ".." && name.encode_utf16().count() <= 255
        && !name.chars().any(|c| (c as u32) < 0x20 || "\"*/:<>?\\|".contains(c) || c == '\u{7f}')
        && !name.ends_with(' ') && !name.ends_with('.') && !name.starts_with(' ')
}

fn plain_83(name: &str) -> Option<[u8; 11]> {
    let (base, ext) = match name.rsplit_once('.') {
        Some((b, e)) => (b, e),
        None => (name, ""),
    };
    let ok = |s: &str| s.bytes().all(|b| b.is_ascii_uppercase() || b.is_ascii_digit() || b"!#$%&'()-@^_`{}~".contains(&b));
    if base.is_empty() || base.len() > 8 || ext.len() > 3 || !ok(base) || !ok(ext) || (ext.is_empty() && name.contains('.')) {
        return None;
    }
    let mut s = [b' '; 11];
    s[..base.len()].copy_from_slice(base.as_bytes());
    s[8..8 + ext.len()].copy_from_slice(ext.as_bytes());
    Some(s)
}

/// An 8.3 alias for a long name, not one of `taken`.
fn alias(name: &str, taken: &[[u8; 11]]) -> [u8; 11] {
    let clean = |s: &str, n: usize| -> Vec<u8> {
        s.chars().filter(|c| *c != ' ' && *c != '.').map(|c| if c.is_ascii_alphanumeric() { c.to_ascii_uppercase() as u8 } else { b'_' }).take(n).collect()
    };
    let (base, ext) = match name.rsplit_once('.') {
        Some((b, e)) if !b.is_empty() => (b, e),
        _ => (name, ""),
    };
    let (base, ext) = (clean(base, 6), clean(ext, 3));
    for n in 1u32.. {
        let tail = format!("~{n}");
        let keep = base.len().min(8 - tail.len());
        let mut s = [b' '; 11];
        s[..keep].copy_from_slice(&base[..keep]);
        s[keep..keep + tail.len()].copy_from_slice(tail.as_bytes());
        s[8..8 + ext.len()].copy_from_slice(&ext);
        if !taken.contains(&s) {
            return s;
        }
    }
    unreachable!()
}

fn short_sum(short: &[u8]) -> u8 {
    short[..11].iter().fold(0u8, |s, b| (s >> 1 | s << 7).wrapping_add(*b))
}

/// Unix seconds as FAT's date and time (UTC).
fn fat_time(secs: u64) -> (u16, u16) {
    let days = (secs / 86400) as i64;
    let rem = secs % 86400;
    // days since 1970-01-01 to a date (Howard Hinnant's civil_from_days)
    let z = days + 719468;
    let era = z.div_euclid(146097);
    let doe = z.rem_euclid(146097);
    let yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let d = doy - (153 * mp + 2) / 5 + 1;
    let m = if mp < 10 { mp + 3 } else { mp - 9 };
    let y = yoe + era * 400 + i64::from(m <= 2);
    if !(1980..=2107).contains(&y) {
        return (0x21, 0); // 1980-01-01
    }
    ((((y - 1980) as u16) << 9) | ((m as u16) << 5) | d as u16, ((rem / 3600) as u16) << 11 | (((rem % 3600) / 60) as u16) << 5 | ((rem % 60) / 2) as u16)
}

fn entries_of(n: &Node) -> u64 {
    if plain_83(&n.name).is_some() { 1 } else { 1 + n.name.encode_utf16().count().div_ceil(13) as u64 }
}

fn walk(dir: &Path, path: &str, out: &mut Built, seen: &mut dyn FnMut()) -> Vec<Node> {
    let mut names: Vec<(String, PathBuf)> = match std::fs::read_dir(dir) {
        Ok(d) => d.flatten().map(|e| (e.file_name().to_string_lossy().into_owned(), e.path())).collect(),
        Err(e) => {
            out.left_out.push((path.to_string(), format!("cannot be read: {e}")));
            return Vec::new();
        }
    };
    names.sort();
    let mut nodes: Vec<Node> = Vec::new();
    let mut taken: Vec<[u8; 11]> = Vec::new();
    for (name, host) in names {
        let at = if path.is_empty() { name.clone() } else { format!("{path}/{name}") };
        let mut leave = |why: String| out.left_out.push((at.clone(), why));
        let Ok(meta) = std::fs::metadata(&host) else {
            leave("cannot be read".into());
            continue;
        };
        let link = std::fs::symlink_metadata(&host).map(|m| m.file_type().is_symlink()).unwrap_or(false);
        if !name_ok(&name) {
            leave("a name FAT cannot hold".into());
        } else if nodes.iter().any(|n| n.name.to_lowercase() == name.to_lowercase()) {
            leave("a second name that differs only in upper and lower case".into());
        } else if meta.is_dir() && link {
            leave("a link to a folder (not followed)".into());
        } else if !meta.is_dir() && !meta.is_file() {
            leave("not a file".into());
        } else if meta.is_file() && meta.len() > MAX_FILE {
            leave(format!("{:.1} GiB: FAT32 holds files under 4 GiB", meta.len() as f64 / (1u64 << 30) as f64));
        } else {
            let short = plain_83(&name).unwrap_or_else(|| alias(&name, &taken));
            taken.push(short);
            let mtime = meta.modified().ok().and_then(|t| t.duration_since(UNIX_EPOCH).ok()).map(|d| d.as_secs()).unwrap_or(0);
            nodes.push(Node { name, host, path: at, dir: meta.is_dir(), size: if meta.is_dir() { 0 } else { meta.len() }, mtime, children: Vec::new(), short, first: 0, clusters: 0 });
            seen();
        }
    }
    for n in nodes.iter_mut().filter(|n| n.dir) {
        n.children = walk(&n.host, &n.path, out, seen);
    }
    nodes
}

struct Geometry {
    spc: u64,
    fat_sectors: u64,
    clusters: u64,
    part_sectors: u64,
}

impl Geometry {
    fn of(size: u64) -> Result<Geometry> {
        if size < MIN_SIZE {
            bail!("a FAT32 stick is at least {} MiB", MIN_SIZE >> 20);
        }
        if size > 2 << 40 {
            bail!("a FAT32 stick is at most 2 TiB");
        }
        let part_sectors = size / SECTOR - PART_START;
        let spc: u64 = match size >> 20 {
            0..=260 => 1,
            261..=8192 => 8,
            8193..=16384 => 16,
            16385..=32768 => 32,
            _ => 64,
        };
        // Microsoft's formula: a little more than needed, never less
        let fat_sectors = (part_sectors - RESERVED).div_ceil((256 * spc + 2) / 2);
        let clusters = (part_sectors - RESERVED - 2 * fat_sectors) / spc;
        if clusters < 65525 {
            bail!("too small for FAT32");
        }
        Ok(Geometry { spc, fat_sectors, clusters, part_sectors })
    }
    fn cluster_bytes(&self) -> u64 {
        self.spc * SECTOR
    }
    fn offset(&self, cluster: u32) -> u64 {
        (PART_START + RESERVED + 2 * self.fat_sectors + (cluster as u64 - 2) * self.spc) * SECTOR
    }
}

/// How large a stick `build` makes for a folder when it is not told: what is in it and 1 GiB
/// to write to, in whole MiB.
pub fn size_for(folder: &Path) -> u64 {
    size_for_with(folder, &mut |_| {})
}

/// `size_for`, telling how far the reading of the folder is.
pub fn size_for_with(folder: &Path, on: &mut dyn FnMut(Phase)) -> u64 {
    let mut out = Built::default();
    let mut files = 0u64;
    fn sum(nodes: &[Node]) -> u64 {
        // each file's last cluster and each folder's own clusters, at the largest cluster size
        nodes.iter().map(|n| if n.dir { 65536 + 64 * (n.children.len() as u64 + 2) * 2 + sum(&n.children) } else { n.size.div_ceil(32768) * 32768 }).sum()
    }
    let content = sum(&walk(folder, "", &mut out, &mut || {
        files += 1;
        on(Phase::Reading { files });
    }));
    ((content + content / 64 + (1 << 30)).div_ceil(1 << 20) << 20).max(MIN_SIZE)
}

/// Whether a FAT32 stick can be that large.
pub fn size_ok(size: u64) -> Result<()> {
    Geometry::of(size).map(|_| ())
}

fn label_bytes(label: &str) -> [u8; 11] {
    let mut l = [b' '; 11];
    for (i, c) in label.chars().filter(|c| c.is_ascii_alphanumeric() || *c == '_' || *c == '-' || *c == ' ').take(11).enumerate() {
        l[i] = c.to_ascii_uppercase() as u8;
    }
    if l == [b' '; 11] {
        l.copy_from_slice(b"NO NAME    ");
    }
    l
}

/// Makes `image`, a stick of `size` bytes with a FAT32 volume named `label`, with all of
/// `folder` on it (None: blank).
pub fn build(folder: Option<&Path>, image: &Path, size: u64, label: &str) -> Result<Built> {
    build_with(folder, image, size, label, &mut |_| {})
}

/// `build`, telling what it is at as it goes (`on` is called for every name read and every
/// piece of a file written: the caller thins that out).
pub fn build_with(folder: Option<&Path>, image: &Path, size: u64, label: &str, on: &mut dyn FnMut(Phase)) -> Result<Built> {
    let g = Geometry::of(size)?;
    let mut out = Built { size, ..Built::default() };
    let mut root = Node { name: String::new(), host: PathBuf::new(), path: String::new(), dir: true, size: 0, mtime: 0, children: Vec::new(), short: [b' '; 11], first: 0, clusters: 0 };
    if let Some(f) = folder {
        if !f.is_dir() {
            bail!("{}: not a folder", f.display());
        }
        let mut files = 0u64;
        root.children = walk(f, "", &mut out, &mut || {
            files += 1;
            on(Phase::Reading { files });
        });
    }
    // every folder and file its clusters, one after the other
    let cb = g.cluster_bytes();
    let mut next: u64 = 2;
    fn allocate(n: &mut Node, root: bool, cb: u64, next: &mut u64) -> Result<()> {
        if n.dir {
            let entries = if root { 1 } else { 2 } + n.children.iter().map(entries_of).sum::<u64>() + 1;
            if entries > 65536 {
                bail!("{}: more names in one folder than FAT32 holds", if root { "the folder" } else { &n.path });
            }
            n.clusters = (entries * 32).div_ceil(cb) as u32;
        } else {
            n.clusters = n.size.div_ceil(cb) as u32;
        }
        n.first = if n.clusters == 0 { 0 } else { *next as u32 };
        *next += n.clusters as u64;
        for c in &mut n.children {
            allocate(c, false, cb, next)?;
        }
        Ok(())
    }
    allocate(&mut root, true, cb, &mut next)?;
    if next - 2 > g.clusters {
        bail!("the folder needs {} MiB, the stick holds {} MiB", ((next - 2) * cb) >> 20, (g.clusters * cb) >> 20);
    }
    let mut f = File::create(image).with_context(|| format!("{}", image.display()))?;
    f.set_len(size)?;
    let now = SystemTime::now().duration_since(UNIX_EPOCH).map(|d| d.as_secs()).unwrap_or(0);
    let serial = (now as u32) ^ (size as u32).rotate_left(13) ^ 0x5c81_bb1e;
    let label11 = label_bytes(label);

    // the partition table
    let mut mbr = [0u8; 512];
    mbr[440..444].copy_from_slice(&serial.to_le_bytes());
    mbr[446..450].copy_from_slice(&[0x00, 0xFE, 0xFF, 0xFF]);
    mbr[450] = 0x0C;
    mbr[451..454].copy_from_slice(&[0xFE, 0xFF, 0xFF]);
    mbr[454..458].copy_from_slice(&(PART_START as u32).to_le_bytes());
    mbr[458..462].copy_from_slice(&(g.part_sectors as u32).to_le_bytes());
    mbr[510..512].copy_from_slice(&[0x55, 0xAA]);
    f.write_all(&mbr)?;

    // the volume's boot sector, its information sector, and their copies
    let mut bs = [0u8; 512];
    bs[0..3].copy_from_slice(&[0xEB, 0x58, 0x90]);
    bs[3..11].copy_from_slice(b"MSDOS5.0");
    bs[11..13].copy_from_slice(&(SECTOR as u16).to_le_bytes());
    bs[13] = g.spc as u8;
    bs[14..16].copy_from_slice(&(RESERVED as u16).to_le_bytes());
    bs[16] = 2;
    bs[21] = 0xF8;
    bs[24..26].copy_from_slice(&63u16.to_le_bytes());
    bs[26..28].copy_from_slice(&255u16.to_le_bytes());
    bs[28..32].copy_from_slice(&(PART_START as u32).to_le_bytes());
    bs[32..36].copy_from_slice(&(g.part_sectors as u32).to_le_bytes());
    bs[36..40].copy_from_slice(&(g.fat_sectors as u32).to_le_bytes());
    bs[44..48].copy_from_slice(&2u32.to_le_bytes());
    bs[48..50].copy_from_slice(&1u16.to_le_bytes());
    bs[50..52].copy_from_slice(&6u16.to_le_bytes());
    bs[64] = 0x80;
    bs[66] = 0x29;
    bs[67..71].copy_from_slice(&serial.to_le_bytes());
    bs[71..82].copy_from_slice(&label11);
    bs[82..90].copy_from_slice(b"FAT32   ");
    bs[510..512].copy_from_slice(&[0x55, 0xAA]);
    let mut info = [0u8; 512];
    info[0..4].copy_from_slice(&0x4161_5252u32.to_le_bytes());
    info[484..488].copy_from_slice(&0x6141_7272u32.to_le_bytes());
    info[488..492].copy_from_slice(&((g.clusters - (next - 2)) as u32).to_le_bytes());
    info[492..496].copy_from_slice(&(next as u32).to_le_bytes());
    info[508..512].copy_from_slice(&0xAA55_0000u32.to_le_bytes());
    for copy in [0, 6] {
        f.seek(SeekFrom::Start((PART_START + copy) * SECTOR))?;
        f.write_all(&bs)?;
        f.write_all(&info)?;
    }

    // the table, twice
    let mut fat = vec![0u8; (next as usize) * 4];
    let mut set = |c: u64, v: u32| fat[c as usize * 4..c as usize * 4 + 4].copy_from_slice(&v.to_le_bytes());
    set(0, 0x0FFF_FFF8);
    set(1, EOC);
    fn chains(n: &Node, set: &mut dyn FnMut(u64, u32)) {
        for i in 0..n.clusters as u64 {
            set(n.first as u64 + i, if i + 1 == n.clusters as u64 { EOC } else { n.first + i as u32 + 1 });
        }
        for c in &n.children {
            chains(c, set);
        }
    }
    chains(&root, &mut set);
    for copy in 0..2 {
        f.seek(SeekFrom::Start((PART_START + RESERVED + copy * g.fat_sectors) * SECTOR))?;
        f.write_all(&fat)?;
    }

    // the folders' lists and the files
    fn entry(short: &[u8; 11], attr: u8, first: u32, size: u32, mtime: u64) -> [u8; 32] {
        let (date, time) = fat_time(mtime);
        let mut e = [0u8; 32];
        e[..11].copy_from_slice(short);
        e[11] = attr;
        e[14..16].copy_from_slice(&time.to_le_bytes());
        e[16..18].copy_from_slice(&date.to_le_bytes());
        e[18..20].copy_from_slice(&date.to_le_bytes());
        e[20..22].copy_from_slice(&((first >> 16) as u16).to_le_bytes());
        e[22..24].copy_from_slice(&time.to_le_bytes());
        e[24..26].copy_from_slice(&date.to_le_bytes());
        e[26..28].copy_from_slice(&(first as u16).to_le_bytes());
        e[28..32].copy_from_slice(&size.to_le_bytes());
        e
    }
    struct Ctx<'a> {
        f: &'a mut File,
        g: &'a Geometry,
        out: &'a mut Built,
        now: u64,
        done: u64,
        total: u64,
        on: &'a mut dyn FnMut(Phase),
    }
    fn write(n: &Node, parent: u32, label: Option<&[u8; 11]>, c: &mut Ctx) -> Result<()> {
        let mut list: Vec<u8> = Vec::new();
        if let Some(l) = label {
            list.extend(entry(l, 0x08, 0, 0, c.now));
        } else {
            list.extend(entry(b".          ", 0x10, n.first, 0, n.mtime));
            list.extend(entry(b"..         ", 0x10, parent, 0, n.mtime));
        }
        for ch in &n.children {
            if plain_83(&ch.name).is_none() {
                let mut units: Vec<u16> = ch.name.encode_utf16().collect();
                let parts = units.len().div_ceil(13);
                if units.len() % 13 != 0 {
                    units.push(0);
                }
                units.resize(parts * 13, 0xFFFF);
                let sum = short_sum(&ch.short);
                for p in (0..parts).rev() {
                    let u = &units[p * 13..p * 13 + 13];
                    let mut e = [0u8; 32];
                    e[0] = (p as u8 + 1) | if p + 1 == parts { 0x40 } else { 0 };
                    e[11] = 0x0F;
                    e[13] = sum;
                    for (i, at) in [1usize, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30].iter().enumerate() {
                        e[*at..*at + 2].copy_from_slice(&u[i].to_le_bytes());
                    }
                    list.extend(e);
                }
            }
            list.extend(entry(&ch.short, if ch.dir { 0x10 } else { 0x20 }, ch.first, ch.size as u32, ch.mtime));
        }
        c.f.seek(SeekFrom::Start(c.g.offset(n.first)))?;
        c.f.write_all(&list)?;
        for ch in &n.children {
            if ch.dir {
                c.out.dirs.push(ch.path.clone());
                write(ch, if label.is_some() { 0 } else { n.first }, None, c)?;
                continue;
            }
            // the file as long as it was when the folder was read: one that grew meanwhile is cut
            // there, one that shrank ends in zeros
            let mut hash = Sha256::new();
            let mut left = ch.size;
            if left > 0 {
                c.f.seek(SeekFrom::Start(c.g.offset(ch.first)))?;
            }
            let mut from = File::open(&ch.host).with_context(|| format!("{}", ch.host.display()))?;
            let mut buf = vec![0u8; 1 << 20];
            while left > 0 {
                let want = left.min(buf.len() as u64) as usize;
                let got = from.read(&mut buf[..want])?;
                if got == 0 {
                    buf[..want].fill(0);
                    hash.update(&buf[..want]);
                    left -= want as u64;
                    continue;
                }
                hash.update(&buf[..got]);
                c.f.write_all(&buf[..got])?;
                left -= got as u64;
                (c.on)(Phase::Writing { done: c.done + (ch.size - left), total: c.total });
            }
            c.done += ch.size;
            c.out.bytes += ch.size;
            c.out.files.push(Put { path: ch.path.clone(), size: ch.size, mtime: ch.mtime, sha256: hex(&hash.finalize()) });
        }
        Ok(())
    }
    fn sum(n: &Node) -> u64 {
        n.size + n.children.iter().map(sum).sum::<u64>()
    }
    let total = sum(&root);
    on(Phase::Writing { done: 0, total });
    write(&root, 0, Some(&label11), &mut Ctx { f: &mut f, g: &g, out: &mut out, now, done: 0, total, on: &mut *on })?;
    on(Phase::Finishing);
    f.sync_all()?;
    Ok(out)
}

pub fn hex(b: &[u8]) -> String {
    b.iter().map(|x| format!("{x:02x}")).collect()
}

/// A file or folder found in a volume.
#[derive(Clone, Debug)]
pub struct Item {
    /// its names from the root down, as the volume has them (not checked for anything)
    pub path: Vec<String>,
    pub dir: bool,
    pub size: u64,
    first: u32,
}

pub struct Volume {
    f: File,
    start: u64,
    bps: u64,
    spc: u64,
    reserved: u64,
    fats: u64,
    fat_sectors: u64,
    clusters: u64,
    root: u32,
    fat: Vec<u32>,
    /// the volume says it was in use and not let go of (Linux marks it so while it is mounted)
    pub dirty: bool,
    pub label: String,
}

/// What `Volume::check` found.
#[derive(Debug, Default)]
pub struct Checked {
    pub items: Vec<Item>,
    /// why the volume cannot be trusted; empty: it is consistent
    pub problems: Vec<String>,
}

impl Volume {
    pub fn open(image: &Path) -> Result<Volume> {
        let mut f = File::open(image).with_context(|| format!("{}", image.display()))?;
        let len = f.metadata()?.len();
        let mut s = [0u8; 512];
        f.read_exact(&mut s).map_err(|_| anyhow!("too short for a disk"))?;
        let boot = |s: &[u8; 512]| s[510] == 0x55 && s[511] == 0xAA && matches!(s[0], 0xEB | 0xE9) && u16::from_le_bytes([s[11], s[12]]).is_power_of_two() && s[16] > 0;
        let mut start = 0u64;
        if !boot(&s) {
            if s[510] != 0x55 || s[511] != 0xAA {
                bail!("no partition table and no FAT volume");
            }
            let part = (0..4).map(|i| &s[446 + 16 * i..462 + 16 * i]).find(|p| matches!(p[4], 0x0B | 0x0C | 0x0E | 0x06 | 0x01 | 0x04)).ok_or_else(|| anyhow!("no FAT partition in the partition table"))?;
            start = u32::from_le_bytes(part[8..12].try_into().unwrap()) as u64 * 512;
            if start == 0 || start + 512 > len {
                bail!("the partition table points outside the disk");
            }
            f.seek(SeekFrom::Start(start))?;
            f.read_exact(&mut s)?;
            if !boot(&s) {
                bail!("the partition has no FAT volume");
            }
        }
        let u16at = |o: usize| u16::from_le_bytes([s[o], s[o + 1]]) as u64;
        let u32at = |o: usize| u32::from_le_bytes([s[o], s[o + 1], s[o + 2], s[o + 3]]) as u64;
        let (bps, spc, reserved, fats) = (u16at(11), s[13] as u64, u16at(14), s[16] as u64);
        if u16at(17) != 0 || u16at(22) != 0 || u32at(36) == 0 {
            bail!("a FAT12 or FAT16 volume (only FAT32 is read here)");
        }
        let (fat_sectors, total, root) = (u32at(36), if u16at(19) != 0 { u16at(19) } else { u32at(32) }, u32at(44) as u32);
        if !(512..=4096).contains(&bps) || spc == 0 || !spc.is_power_of_two() || reserved == 0 || fats == 0 || fats > 4 {
            bail!("not a FAT32 volume (its first sector's numbers make no sense)");
        }
        let data = reserved + fats * fat_sectors;
        if total <= data || start + total * bps > len {
            bail!("the FAT32 volume is larger than the disk");
        }
        let clusters = ((total - data) / spc).min(fat_sectors * bps / 4 - 2.min(fat_sectors * bps / 4));
        if clusters == 0 || clusters > 0x0FFF_FFF5 || fat_sectors * bps > 1 << 31 {
            bail!("not a FAT32 volume (its table's size makes no sense)");
        }
        let mut raw = vec![0u8; ((clusters + 2) * 4) as usize];
        f.seek(SeekFrom::Start(start + reserved * bps))?;
        f.read_exact(&mut raw)?;
        let fat: Vec<u32> = raw.chunks_exact(4).map(|c| u32::from_le_bytes(c.try_into().unwrap()) & 0x0FFF_FFFF).collect();
        let label = String::from_utf8_lossy(&s[71..82]).trim().to_string();
        // Linux: bit 0 of the state byte while mounted; Windows: bit 27 of the table's second entry cleared
        let dirty = s[65] & 1 != 0 || fat[1] & 0x0800_0000 == 0;
        Ok(Volume { f, start, bps, spc, reserved, fats, fat_sectors, clusters, root, fat, dirty, label })
    }

    fn cluster_bytes(&self) -> u64 {
        self.bps * self.spc
    }

    fn offset(&self, cluster: u32) -> u64 {
        self.start + (self.reserved + self.fats * self.fat_sectors + (cluster as u64 - 2) * self.spc) * self.bps
    }

    /// The chain from `first`, each of its clusters marked as `owner`'s in `owned`.
    fn chain(&self, first: u32, owned: &mut [bool], limit: u64) -> std::result::Result<Vec<u32>, String> {
        let mut out = Vec::new();
        let mut c = first;
        loop {
            if c < 2 || c as u64 >= self.clusters + 2 {
                return Err(format!("its chain leaves the volume (cluster {c})"));
            }
            if owned[c as usize] {
                return Err(format!("its cluster {c} belongs to another file as well, or its chain is a loop"));
            }
            if out.len() as u64 >= limit {
                return Err("its chain is longer than its size".into());
            }
            owned[c as usize] = true;
            out.push(c);
            let next = self.fat[c as usize];
            if next >= 0x0FFF_FFF8 {
                return Ok(out);
            }
            if next == 0x0FFF_FFF7 || next < 2 {
                return Err(format!("its chain ends in a cluster marked {}", if next < 2 { "free" } else { "bad" }));
            }
            c = next;
        }
    }

    fn read_clusters(&mut self, chain: &[u32], want: u64, to: &mut dyn Write) -> Result<()> {
        let cb = self.cluster_bytes();
        let mut left = want;
        let mut buf = vec![0u8; cb as usize];
        for c in chain {
            if left == 0 {
                break;
            }
            let n = left.min(cb) as usize;
            self.f.seek(SeekFrom::Start(self.offset(*c)))?;
            self.f.read_exact(&mut buf[..n])?;
            to.write_all(&buf[..n])?;
            left -= n as u64;
        }
        Ok(())
    }

    /// Everything in the volume, and whether it is whole: both tables alike, every folder's list
    /// readable, every chain inside the volume and its own, every file as long as its chain.
    pub fn check(&mut self) -> Checked {
        let mut out = Checked::default();
        // the second table as the first
        if self.fats > 1 {
            let mut raw = vec![0u8; self.fat.len() * 4];
            let at = self.start + (self.reserved + self.fat_sectors) * self.bps;
            if self.f.seek(SeekFrom::Start(at)).and_then(|_| self.f.read_exact(&mut raw)).is_err() {
                out.problems.push("the second table cannot be read".into());
            } else if let Some(i) = raw.chunks_exact(4).zip(&self.fat).skip(2).position(|(c, a)| u32::from_le_bytes(c.try_into().unwrap()) & 0x0FFF_FFFF != *a) {
                out.problems.push(format!("the two copies of the table differ (from cluster {})", i + 2));
            }
        }
        let mut owned = vec![false; self.fat.len()];
        let mut todo: Vec<(Vec<String>, u32)> = vec![(Vec::new(), self.root)];
        let cb = self.cluster_bytes();
        while let Some((path, first)) = todo.pop() {
            let shown = if path.is_empty() { "the stick's top folder".to_string() } else { path.join("/") };
            if path.len() > 64 {
                out.problems.push(format!("{shown}: folders more than 64 deep"));
                continue;
            }
            let chain = match self.chain(first, &mut owned, 65536 * 32 / cb + 1) {
                Ok(c) => c,
                Err(e) => {
                    out.problems.push(format!("{shown}: {e}"));
                    continue;
                }
            };
            let mut list = Vec::new();
            if let Err(e) = self.read_clusters(&chain, chain.len() as u64 * cb, &mut list) {
                out.problems.push(format!("{shown}: cannot be read ({e})"));
                continue;
            }
            let mut long: Vec<(u8, u8, [u16; 13])> = Vec::new();
            for e in list.chunks_exact(32) {
                if e[0] == 0 {
                    break;
                }
                if e[0] == 0xE5 {
                    long.clear();
                    continue;
                }
                if e[11] & 0x3F == 0x0F {
                    if e[0] & 0x40 != 0 {
                        long.clear();
                    }
                    let mut u = [0u16; 13];
                    for (i, at) in [1usize, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30].iter().enumerate() {
                        u[i] = u16::from_le_bytes([e[*at], e[*at + 1]]);
                    }
                    long.push((e[0] & 0x3F, e[13], u));
                    continue;
                }
                let parts = std::mem::take(&mut long);
                if e[11] & 0x08 != 0 {
                    continue;
                }
                if &e[..11] == b".          " || &e[..11] == b"..         " {
                    continue;
                }
                // the long name, where its parts are all there in falling order with this entry's sum
                let sum = short_sum(e);
                let whole = !parts.is_empty() && parts.iter().enumerate().all(|(i, p)| p.0 as usize == parts.len() - i && p.1 == sum);
                let name = if whole {
                    let units: Vec<u16> = parts.iter().rev().flat_map(|p| p.2).take_while(|u| *u != 0).collect();
                    String::from_utf16_lossy(&units)
                } else {
                    let part = |b: &[u8], lower: bool| -> String {
                        let s: String = b.iter().map(|c| if c.is_ascii_graphic() { *c as char } else if *c == b' ' { ' ' } else { '_' }).collect();
                        let s = s.trim_end().to_string();
                        if lower { s.to_lowercase() } else { s }
                    };
                    let mut first8 = e[..8].to_vec();
                    if first8[0] == 0x05 {
                        first8[0] = 0xE5;
                    }
                    let (base, ext) = (part(&first8, e[12] & 0x08 != 0), part(&e[8..11], e[12] & 0x10 != 0));
                    if ext.is_empty() { base } else { format!("{base}.{ext}") }
                };
                let mut at = path.clone();
                at.push(name);
                let first = (u16::from_le_bytes([e[20], e[21]]) as u32) << 16 | u16::from_le_bytes([e[26], e[27]]) as u32;
                let size = u32::from_le_bytes(e[28..32].try_into().unwrap()) as u64;
                if e[11] & 0x10 != 0 {
                    out.items.push(Item { path: at.clone(), dir: true, size: 0, first });
                    todo.push((at, first));
                } else {
                    let item = Item { path: at, dir: false, size, first };
                    if size == 0 {
                        if first != 0 {
                            // (Linux leaves a chain on a file it is still writing)
                            out.problems.push(format!("{}: no size, but clusters", item.path.join("/")));
                        }
                    } else {
                        match self.chain(first, &mut owned, size.div_ceil(cb)) {
                            Ok(c) if c.len() as u64 != size.div_ceil(cb) => out.problems.push(format!("{}: {} bytes, but {} clusters", item.path.join("/"), size, c.len())),
                            Ok(_) => {}
                            Err(e) => out.problems.push(format!("{}: {e}", item.path.join("/"))),
                        }
                    }
                    out.items.push(item);
                }
            }
        }
        out
    }

    /// A file's contents (of an item of a `check` that found no problems).
    pub fn read(&mut self, item: &Item, to: &mut dyn Write) -> Result<()> {
        if item.dir || item.size == 0 {
            return Ok(());
        }
        let mut owned = vec![false; self.fat.len()];
        let chain = self.chain(item.first, &mut owned, item.size.div_ceil(self.cluster_bytes())).map_err(|e| anyhow!("{}: {e}", item.path.join("/")))?;
        self.read_clusters(&chain, item.size, to)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn temp(name: &str) -> PathBuf {
        let d = std::env::temp_dir().join(format!("scribbler-fat-{}-{name}", std::process::id()));
        let _ = std::fs::remove_dir_all(&d);
        std::fs::create_dir_all(&d).unwrap();
        d
    }

    #[test]
    fn names() {
        assert_eq!(plain_83("BENCHY.GCO").unwrap(), *b"BENCHY  GCO");
        assert!(plain_83("benchy.gcode").is_none() && plain_83("A.B.C").is_none() && plain_83("NOEXT").is_some());
        assert_eq!(alias("3DBenchy v2.gcode", &[]), *b"3DBENC~1GCO");
        assert_eq!(alias("3DBenchy v2.gcode", &[*b"3DBENC~1GCO"]), *b"3DBENC~2GCO");
        assert_eq!(alias(".hidden", &[]), *b"HIDDEN~1   ");
        assert!(name_ok("a b.gcode") && !name_ok("a:b") && !name_ok("..") && !name_ok("x.") && !name_ok("a/b"));
        // 2026-12-03 12:34:56 UTC
        assert_eq!(fat_time(1_796_301_296), ((46 << 9) | (12 << 5) | 3, (12 << 11) | (34 << 5) | 28));
    }

    #[test]
    fn folder_to_stick_and_back() {
        let d = temp("round");
        let folder = d.join("folder");
        std::fs::create_dir_all(folder.join("sub folder/deeper")).unwrap();
        std::fs::write(folder.join("PLAIN.TXT"), b"plain").unwrap();
        std::fs::write(folder.join("A long name with spaces and Ünïcode.gcode"), vec![7u8; 70_000]).unwrap();
        std::fs::write(folder.join("empty.bin"), b"").unwrap();
        std::fs::write(folder.join("sub folder/deeper/x.gcode"), b"G28\n").unwrap();
        std::fs::write(folder.join("bad:name"), b"").unwrap_or(());
        for i in 0..300 {
            std::fs::write(folder.join("sub folder").join(format!("file number {i}.txt")), format!("{i}")).unwrap();
        }
        let image = d.join("stick.img");
        let built = build(Some(&folder), &image, MIN_SIZE, "scribbler").unwrap();
        assert_eq!(built.files.len(), 304);
        assert_eq!(built.left_out.len(), usize::from(folder.join("bad:name").exists()));
        let mut v = Volume::open(&image).unwrap();
        assert!(!v.dirty);
        assert_eq!(v.label, "SCRIBBLER");
        let c = v.check();
        assert!(c.problems.is_empty(), "{:?}", c.problems);
        assert_eq!(c.items.iter().filter(|i| !i.dir).count(), 304);
        assert_eq!(c.items.iter().filter(|i| i.dir).count(), 2);
        let long = c.items.iter().find(|i| i.path == ["A long name with spaces and Ünïcode.gcode"]).unwrap();
        let mut got = Vec::new();
        v.read(long, &mut got).unwrap();
        assert_eq!(got, vec![7u8; 70_000]);
        let deep = c.items.iter().find(|i| i.path == ["sub folder", "deeper", "x.gcode"]).unwrap();
        let mut got = Vec::new();
        v.read(deep, &mut got).unwrap();
        assert_eq!(got, b"G28\n");
        assert!(c.items.iter().any(|i| i.path == ["PLAIN.TXT"] && i.size == 5));

        // a table that was cut: found, not followed
        let mut raw = std::fs::read(&image).unwrap();
        let fat_at = ((PART_START + RESERVED) * SECTOR) as usize;
        let first = long.first as usize;
        raw[fat_at + first * 4..fat_at + first * 4 + 4].copy_from_slice(&0u32.to_le_bytes());
        std::fs::write(&image, &raw).unwrap();
        let c = Volume::open(&image).unwrap().check();
        assert!(c.problems.iter().any(|p| p.contains("A long name")) && c.problems.iter().any(|p| p.contains("two copies")), "{:?}", c.problems);
        // marked as in use
        raw[(PART_START * SECTOR) as usize + 65] |= 1;
        std::fs::write(&image, &raw).unwrap();
        assert!(Volume::open(&image).unwrap().dirty);
        let _ = std::fs::remove_dir_all(&d);
    }

    #[test]
    fn blank_and_sizes() {
        let d = temp("blank");
        let image = d.join("blank.img");
        assert!(build(None, &image, 1 << 20, "x").is_err());
        let b = build(None, &image, 300 << 20, "").unwrap();
        assert!(b.files.is_empty());
        let mut v = Volume::open(&image).unwrap();
        assert_eq!((v.spc, v.label.as_str()), (8, "NO NAME"));
        assert!(v.check().problems.is_empty());
        assert!(size_for(&d) >= 1 << 30);
        let _ = std::fs::remove_dir_all(&d);
    }
}
