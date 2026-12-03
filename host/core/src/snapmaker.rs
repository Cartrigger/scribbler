//! The Snapmaker U1: a printer made from Snapmaker's own update file as it is published
//! (`U1_<version>_<date>_upgrade.bin`; study: `~/scribbler-work/src/snapmaker-u1.md`).
//!
//! The file, outside in:
//! - Snapmaker's wrapper ("SNMK"): a 64-byte header and 32-byte entries, each byte put through a
//!   fixed substitution table, fields big-endian, an MD5 of every part. Its parts: Rockchip's
//!   update image for the Linux board and the three controller chips' firmware (`CHIP_FILES`).
//! - Rockchip's update image ("RKFW"): the loader and an "RKAF" archive of the partitions'
//!   contents, with `parameter.txt` - where each partition lies on the eMMC.
//! - `boot.img`: a FIT (a flattened device tree with the data behind it) holding the kernel
//!   (packed with LZ4), its device tree and Rockchip's resource image.
//! - `rootfs.img`: a squashfs (zstd), which has the printer's Klipper configuration.
//!
//! What is made of it (`new_printer`): the eMMC as a new board has it - a GPT laid out by
//! parameter.txt with both A/B slots filled, the root file system's partition with the identity
//! the kernel's command line asks for - and, beside it in the printer's directory, the kernel
//! unpacked and its device tree, which the emulator's machine `snapmaker-u1` is started with
//! (qemu/hw/arm/rk3562.c: no boot ROM, loader, BL31 or U-Boot is run yet), the chips' firmware
//! and the stock configuration. Nothing of the update is run on this computer; every length and
//! offset in it is checked against the file before it is used.
//!
//! One thing of our own goes into the image, into the `oem` partition (ext4): the Wi-Fi network
//! the printer joins by itself (`join_wifi`), where the printer's screen keeps the networks it
//! has joined. The root file system is read-only with an overlay that the firmware empties at
//! every start, so nothing else there would last.

use crate::disk;
use anyhow::{anyhow, bail, Context, Result};
use std::fs::File;
use std::io::{Read, Seek, SeekFrom, Write};
use std::path::Path;

/// The image kind of boards.json.
pub const KIND: &str = "snapmaker-update";

/// The board's eMMC: a 32 GB part, of which its loader says "UserCapSize=29880MB".
pub const EMMC_BYTES: u64 = 29880 << 20;

/// The kernel and its device tree in the printer's directory (boards.json "kernel", "dtb").
pub const KERNEL: &str = "kernel.img";
pub const DTB: &str = "board.dtb";

/// The controller chips' firmware in the update, kept in the printer's `fw` directory under
/// these names: the main chip of hardware version 1 (AT32F403A), the four tool heads' (AT32F415),
/// the main chip of hardware version 2 (GD32H757), and the version all three must report.
pub const CHIP_FILES: [&str; 4] = ["at32f403a.bin", "at32f415.bin", "gd32h757.bin", "MCU_DESC"];

/// Where the stock Klipper configuration is in the root file system.
const CONFIG_DIR: &str = "home/lava/origin_printer_data/config";

/// The emulator's own Wi-Fi network with a password (qemu/hw/misc/scribbler_wifi_ap.c).
pub const WIFI_SSID: &str = "scribbler";
pub const WIFI_PASSWORD: &str = "scribbler";
/// Where the printer's screen keeps its Wi-Fi networks: wpa_supplicant's own file, which the
/// screen program starts wpa_supplicant with (/home/lava/printer_data is /oem/printer_data).
const WIFI_STORE_DIR: &str = "/printer_data/gui";
const WIFI_STORE: &str = "/printer_data/gui/wpa_supplicant.conf";

/// The wrapper's byte substitution (a fact of the format: what each stored byte stands for).
const DATA_MAP: [u8; 256] = [
    0x00, 0xa2, 0xe9, 0x0e, 0xde, 0x64, 0xee, 0x12, 0x46, 0x3b, 0xe7, 0x79, 0xa5, 0x80, 0x55, 0x33,
    0x32, 0x3c, 0x0b, 0x7e, 0xce, 0xcc, 0x59, 0x37, 0x01, 0x9b, 0x4e, 0xc1, 0xab, 0x18, 0x72, 0x11,
    0x9c, 0x5b, 0xe5, 0x8d, 0xe8, 0x0d, 0x69, 0x97, 0x29, 0xd9, 0xc5, 0xaf, 0x4a, 0x61, 0x7a, 0x63,
    0x39, 0xc6, 0xbc, 0xd0, 0x92, 0xae, 0x7f, 0xdd, 0x6c, 0x07, 0x3a, 0xb9, 0x91, 0xf7, 0xc7, 0x45,
    0x34, 0x40, 0xb5, 0x28, 0x44, 0xe6, 0xcb, 0x4d, 0x3d, 0x9e, 0x94, 0x2b, 0x60, 0xd2, 0x2f, 0x3e,
    0x67, 0xd6, 0x52, 0xd3, 0xa8, 0xd4, 0xf8, 0x1a, 0xda, 0xec, 0x70, 0x7c, 0xa0, 0x1d, 0x06, 0x4f,
    0x6e, 0x2d, 0xb8, 0x36, 0xf0, 0x43, 0x22, 0xbd, 0xb4, 0x82, 0x9d, 0xeb, 0xa4, 0x56, 0x76, 0xe4,
    0x25, 0x15, 0x98, 0x71, 0xc3, 0x50, 0x49, 0x77, 0x08, 0xfb, 0x47, 0x23, 0xaa, 0x8a, 0x20, 0xfc,
    0xf6, 0x8c, 0x85, 0x30, 0x1e, 0xc9, 0x62, 0xba, 0x53, 0x0f, 0xf2, 0x57, 0x51, 0x7b, 0x13, 0x1f,
    0x96, 0xc0, 0x35, 0x73, 0x87, 0xdb, 0xb7, 0xa3, 0xed, 0x90, 0x5f, 0x9a, 0xdc, 0xe3, 0xe1, 0x0a,
    0x1b, 0x17, 0xea, 0x41, 0xfe, 0x58, 0x26, 0xcd, 0x05, 0xc2, 0x02, 0x88, 0x6a, 0x9f, 0x93, 0x74,
    0xe2, 0x2a, 0x09, 0xac, 0x81, 0x5c, 0x1c, 0xf3, 0x8b, 0xfa, 0x84, 0xa1, 0xd7, 0x5d, 0xbe, 0x75,
    0x38, 0xe0, 0xa6, 0x2c, 0x2e, 0x66, 0x86, 0xef, 0x54, 0x68, 0xb6, 0xa9, 0xf5, 0x0c, 0xf9, 0xb3,
    0xbf, 0x14, 0xb2, 0xfd, 0xbb, 0xd5, 0x04, 0xf4, 0xa7, 0x48, 0xf1, 0x6d, 0x6b, 0x99, 0x7d, 0x4b,
    0xb0, 0xad, 0x21, 0x95, 0xd1, 0xcf, 0xc4, 0x24, 0xca, 0x8e, 0xb1, 0x83, 0x16, 0xdf, 0x19, 0x10,
    0x27, 0x4c, 0x6f, 0x31, 0x3f, 0x5a, 0x65, 0x78, 0xc8, 0xd8, 0x03, 0x89, 0x5e, 0x8f, 0x42, 0xff,
];

fn decoded(b: &[u8]) -> Vec<u8> {
    b.iter().map(|&x| DATA_MAP[x as usize]).collect()
}

fn be16(b: &[u8], at: usize) -> u64 {
    u16::from_be_bytes([b[at], b[at + 1]]) as u64
}

fn be32(b: &[u8], at: usize) -> u64 {
    u32::from_be_bytes(b[at..at + 4].try_into().unwrap()) as u64
}

fn be64(b: &[u8], at: usize) -> u64 {
    u64::from_be_bytes(b[at..at + 8].try_into().unwrap())
}

fn le32(b: &[u8], at: usize) -> u64 {
    u32::from_le_bytes(b[at..at + 4].try_into().unwrap()) as u64
}

fn text(b: &[u8]) -> String {
    String::from_utf8_lossy(b).trim_matches(|c: char| c == '\0' || c.is_whitespace()).to_string()
}

fn read_at<R: Read + Seek>(r: &mut R, at: u64, len: usize) -> Result<Vec<u8>> {
    let mut b = vec![0u8; len];
    r.seek(SeekFrom::Start(at))?;
    r.read_exact(&mut b).map_err(|_| anyhow!("the file ends before {} bytes at {at}", len))?;
    Ok(b)
}

/// A stretch of the update file.
#[derive(Clone, Debug, PartialEq)]
pub struct Span {
    pub at: u64,
    pub len: u64,
}

/// A part of Snapmaker's wrapper.
#[derive(Clone, Debug)]
pub struct Part {
    pub name: String,
    pub span: Span,
    pub md5: [u8; 16],
}

/// Snapmaker's wrapper, read: the firmware's version and its parts.
#[derive(Clone, Debug)]
pub struct Wrapper {
    pub version: String,
    pub date: String,
    pub parts: Vec<Part>,
}

impl Wrapper {
    pub fn part(&self, name: &str) -> Option<&Part> {
        self.parts.iter().find(|p| p.name == name)
    }
}

/// Reads Snapmaker's wrapper: `len` is the file's length, which every part must lie within.
pub fn wrapper<R: Read + Seek>(r: &mut R, len: u64) -> Result<Wrapper> {
    // the four parts every update has, by their number; later ones come as named extensions
    const NAMES: [&str; 4] = ["update.img", "at32f403a.bin", "at32f415.bin", "MCU_DESC"];
    let h = decoded(&read_at(r, 0, 64).context("not a Snapmaker update file")?);
    if &h[..4] != b"SNMK" {
        bail!("not a Snapmaker update file (it does not begin with Snapmaker's mark)");
    }
    let count = be16(&h, 46) as usize;
    let (ext_at, ext_len) = (be32(&h, 48), be32(&h, 52) as usize);
    if count > NAMES.len() {
        bail!("a Snapmaker update file of a kind this program does not know ({count} parts)");
    }
    let inside = |s: &Span| s.at >= 64 && s.at.checked_add(s.len).is_some_and(|end| end <= len);
    let mut parts = Vec::new();
    for (i, name) in NAMES.iter().enumerate().take(count) {
        let e = decoded(&read_at(r, 64 + i as u64 * 32, 32)?);
        let span = Span { at: be64(&e, 4), len: be32(&e, 12) };
        if !inside(&span) {
            bail!("the update file is cut short or damaged (its part {name} lies outside it)");
        }
        parts.push(Part { name: name.to_string(), span, md5: e[16..32].try_into().unwrap() });
    }
    if ext_len >= 34 && ext_len <= 4096 {
        // one more file, with its name (the GD32H757's firmware, since 2.0.0)
        let e = decoded(&read_at(r, ext_at, ext_len)?);
        let name_len = be16(&e, 8) as usize;
        let span = Span { at: be32(&e, 10), len: be32(&e, 14) };
        let name = text(e.get(34..34 + name_len).ok_or_else(|| anyhow!("the update file's extension entry is damaged"))?);
        if name.is_empty() || name.contains(['/', '\\']) || name.starts_with('.') || !inside(&span) {
            bail!("the update file's extension entry is damaged");
        }
        parts.push(Part { name, span, md5: e[18..34].try_into().unwrap() });
    }
    Ok(Wrapper { version: text(&h[8..32]), date: text(&h[32..46]), parts })
}

/// Whether the file is a Snapmaker update (by its first bytes).
pub fn is_update(path: &Path) -> bool {
    let mut b = [0u8; 4];
    File::open(path).and_then(|mut f| f.read_exact(&mut b)).is_ok() && decoded(&b) == b"SNMK"
}

/// The MD5 of a stretch of the file.
fn md5_of<R: Read + Seek>(r: &mut R, span: &Span) -> Result<[u8; 16]> {
    use md5::{Digest, Md5};
    let mut h = Md5::new();
    r.seek(SeekFrom::Start(span.at))?;
    let mut left = span.len;
    let mut buf = vec![0u8; 1 << 20];
    while left > 0 {
        let n = left.min(buf.len() as u64) as usize;
        r.read_exact(&mut buf[..n])?;
        h.update(&buf[..n]);
        left -= n as u64;
    }
    Ok(h.finalize().into())
}

/// A partition's contents in Rockchip's archive.
#[derive(Clone, Debug)]
pub struct Content {
    pub name: String,
    pub span: Span,
}

/// Rockchip's update image, read: the partitions' contents by name (uboot_a, boot_a, system_a,
/// oem ...), each a stretch of the update file, and parameter.txt.
#[derive(Clone, Debug)]
pub struct Rockchip {
    /// The chip as the outer image's header names it ("3562"). Rockchip's own packer puts the
    /// chip's digits there; other packers (rk2918_tools' img_maker, which firmware built by
    /// others from Snapmaker's is packed with) leave a code that names no chip.
    pub chip: String,
    /// The board as the archive names it ("RK3562").
    pub model: String,
    pub contents: Vec<Content>,
    pub parameter: String,
}

impl Rockchip {
    /// Whether the image is for the U1's chip: by the outer header where it names a chip, else
    /// by the archive's board name.
    pub fn for_rk3562(&self) -> bool {
        if self.names_a_chip() { self.chip == "3562" } else { self.model.eq_ignore_ascii_case("RK3562") }
    }

    /// Whether the outer header names a chip by its four digits, as Rockchip's packer writes it.
    pub fn names_a_chip(&self) -> bool {
        self.chip.len() == 4 && self.chip.bytes().all(|c| c.is_ascii_digit())
    }

    pub fn content(&self, name: &str) -> Option<&Span> {
        self.contents.iter().find(|c| c.name == name).map(|c| &c.span)
    }
}

/// Reads Rockchip's update image ("RKFW" with an "RKAF" archive inside) in `span` of the file.
pub fn rockchip<R: Read + Seek>(r: &mut R, span: &Span) -> Result<Rockchip> {
    let bad = || anyhow!("the update's image for the Linux board is not a Rockchip update image this program can read");
    if span.len < 0x66 {
        return Err(bad());
    }
    let h = read_at(r, span.at, 0x66)?;
    if &h[..4] != b"RKFW" {
        return Err(bad());
    }
    // the chip's name as its digits ("3562", stored backwards in a word)
    let chip: String = h[21..25].iter().rev().map(|&c| c as char).filter(char::is_ascii_alphanumeric).collect();
    let (image_at, image_len) = (le32(&h, 33), le32(&h, 37));
    if image_at.checked_add(image_len).is_none_or(|end| end > span.len) || image_len < 0x8c {
        return Err(bad());
    }
    let base = span.at + image_at;
    let a = read_at(r, base, 0x8c)?;
    if &a[..4] != b"RKAF" {
        return Err(bad());
    }
    let model = text(&a[8..42]);
    let count = le32(&a, 0x88) as usize;
    if count > 64 || (0x8c + count * 112) as u64 > image_len {
        return Err(bad());
    }
    let table = read_at(r, base + 0x8c, count * 112)?;
    let mut contents = Vec::new();
    let mut parameter = String::new();
    for e in table.chunks(112) {
        let (name, file) = (text(&e[..32]), text(&e[32..92]));
        let (at, len) = (le32(e, 96), le32(e, 108));
        if file.is_empty() || file == "SELF" || file == "RESERVED" {
            continue;
        }
        if at.checked_add(len).is_none_or(|end| end > image_len) {
            return Err(bad());
        }
        if name == "parameter" {
            // (the text follows eight bytes of Rockchip's own: a mark and its length)
            if len > 65536 || at + 8 + len > image_len {
                return Err(bad());
            }
            parameter = String::from_utf8_lossy(&read_at(r, base + at + 8, len as usize)?).to_string();
        } else {
            contents.push(Content { name, span: Span { at: base + at, len } });
        }
    }
    if parameter.is_empty() {
        bail!("the update's image for the Linux board has no parameter.txt (its partition table)");
    }
    Ok(Rockchip { chip, model, contents, parameter })
}

/// A partition of parameter.txt: where it begins and how long it is, in 512-byte sectors
/// (None: the rest of the eMMC).
#[derive(Clone, Debug, PartialEq)]
pub struct Partition {
    pub name: String,
    pub first: u64,
    pub sectors: Option<u64>,
}

/// parameter.txt's partitions ("CMDLINE: mtdparts=...:0x00002000@0x00004000(uboot_a),...,
/// -@0x00356000(userdata:grow)") and the root file system's identity ("uuid:rootfs=...").
pub fn parameter(text: &str) -> Result<(Vec<Partition>, Option<[u8; 16]>)> {
    let hex = |s: &str| u64::from_str_radix(s.trim().trim_start_matches("0x").trim_start_matches("0X"), 16).ok();
    let mut parts = Vec::new();
    let mut root = None;
    for line in text.lines().map(str::trim) {
        if let Some(list) = line.strip_prefix("CMDLINE:").and_then(|l| l.split_once("mtdparts=")).and_then(|(_, l)| l.split_once(':')).map(|(_, l)| l) {
            for item in list.split(',').map(str::trim).filter(|i| !i.is_empty()) {
                let bad = || anyhow!("the update's partition table has an entry this program cannot read: {item}");
                let (size, rest) = item.split_once('@').ok_or_else(bad)?;
                let (first, name) = rest.split_once('(').ok_or_else(bad)?;
                let name = name.trim_end_matches(')').split(':').next().unwrap_or("").to_string();
                let sectors = if size == "-" { None } else { Some(hex(size).ok_or_else(bad)?) };
                if name.is_empty() || name.len() > 36 || !name.is_ascii() {
                    return Err(bad());
                }
                parts.push(Partition { name, first: hex(first).ok_or_else(bad)?, sectors });
            }
        } else if let Some(u) = line.strip_prefix("uuid:rootfs=") {
            root = guid(u);
        }
    }
    if parts.is_empty() {
        bail!("the update's parameter.txt names no partitions");
    }
    Ok((parts, root))
}

/// A GUID as text ("614e0000-0000-4b53-8000-1d28000054a9") in the byte order a GPT stores it in.
fn guid(text: &str) -> Option<[u8; 16]> {
    let h: String = text.trim().chars().filter(|c| *c != '-').collect();
    if h.len() != 32 || !h.is_ascii() {
        return None;
    }
    let mut b = [0u8; 16];
    for (i, o) in b.iter_mut().enumerate() {
        *o = u8::from_str_radix(&h[i * 2..i * 2 + 2], 16).ok()?;
    }
    b[..4].reverse();
    b[4..6].reverse();
    b[6..8].reverse();
    Some(b)
}

/// A GUID made from a name: the same for the same name each time (a printer's image is then
/// the same bytes whenever it is made from the same update).
fn named_guid(name: &str) -> [u8; 16] {
    use sha2::{Digest, Sha256};
    let d = Sha256::digest(format!("scribbler.snapmaker-u1.{name}").as_bytes());
    let mut b: [u8; 16] = d[..16].try_into().unwrap();
    b[7] = (b[7] & 0x0f) | 0x40; // (as stored: the version's place, "random")
    b[8] = (b[8] & 0x3f) | 0x80;
    b
}

fn crc32(b: &[u8]) -> u32 {
    let mut c = flate2::Crc::new();
    c.update(b);
    c.sum()
}

/// The first and the last sectors of a GPT disk of `total` sectors with these partitions:
/// (protective MBR + header + entries: 34 sectors; entries + header: 33 sectors), and the
/// partitions as (name, first sector, sectors).
pub fn gpt(parts: &[Partition], root: Option<[u8; 16]>, total: u64) -> Result<(Vec<u8>, Vec<u8>, Vec<(String, u64, u64)>)> {
    const LINUX_FS: [u8; 16] = [0xaf, 0x3d, 0xc6, 0x0f, 0x83, 0x84, 0x72, 0x47, 0x8e, 0x79, 0x3d, 0x69, 0xd8, 0x47, 0x7d, 0xe4];
    if total < 2048 || parts.len() > 128 {
        bail!("the partition table does not fit");
    }
    let last_usable = total - 34;
    let mut entries = vec![0u8; 128 * 128];
    let mut table = Vec::new();
    let mut end = 34;
    for (n, p) in parts.iter().enumerate() {
        let sectors = match p.sectors {
            Some(s) => s,
            None if n + 1 == parts.len() && p.first <= last_usable => last_usable + 1 - p.first,
            None => bail!("the update's partition table: only the last partition can take the rest of the eMMC"),
        };
        if p.first < end || sectors == 0 || p.first.checked_add(sectors).is_none_or(|e| e > last_usable + 1) {
            bail!("the update's partition table does not fit an eMMC of {} MiB (partition {})", total >> 11, p.name);
        }
        end = p.first + sectors;
        let e = &mut entries[n * 128..(n + 1) * 128];
        e[..16].copy_from_slice(&LINUX_FS);
        // the root file system's partition has the identity the kernel's command line asks for
        // (root=PARTUUID=614e0000-0000); the update calls it "rootfs", the slots are system_a/b
        let id = match root {
            Some(id) if p.name == "system_a" => id,
            _ => named_guid(&p.name),
        };
        e[16..32].copy_from_slice(&id);
        e[32..40].copy_from_slice(&p.first.to_le_bytes());
        e[40..48].copy_from_slice(&(p.first + sectors - 1).to_le_bytes());
        for (i, u) in p.name.encode_utf16().enumerate() {
            e[56 + i * 2..58 + i * 2].copy_from_slice(&u.to_le_bytes());
        }
        table.push((p.name.clone(), p.first, sectors));
    }
    let header = |me: u64, other: u64, entries_at: u64| -> Vec<u8> {
        let mut h = vec![0u8; 512];
        h[..8].copy_from_slice(b"EFI PART");
        h[8..12].copy_from_slice(&0x0001_0000u32.to_le_bytes());
        h[12..16].copy_from_slice(&92u32.to_le_bytes());
        h[24..32].copy_from_slice(&me.to_le_bytes());
        h[32..40].copy_from_slice(&other.to_le_bytes());
        h[40..48].copy_from_slice(&34u64.to_le_bytes());
        h[48..56].copy_from_slice(&last_usable.to_le_bytes());
        h[56..72].copy_from_slice(&named_guid("disk"));
        h[72..80].copy_from_slice(&entries_at.to_le_bytes());
        h[80..84].copy_from_slice(&128u32.to_le_bytes());
        h[84..88].copy_from_slice(&128u32.to_le_bytes());
        h[88..92].copy_from_slice(&crc32(&entries).to_le_bytes());
        let sum = crc32(&h[..92]);
        h[16..20].copy_from_slice(&sum.to_le_bytes());
        h
    };
    let mut head = vec![0u8; 512];
    // the protective MBR: one entry of type 0xee over the whole disk
    head[446..454].copy_from_slice(&[0, 0, 2, 0, 0xee, 0xff, 0xff, 0xff]);
    head[454..458].copy_from_slice(&1u32.to_le_bytes());
    head[458..462].copy_from_slice(&((total - 1).min(0xffff_ffff) as u32).to_le_bytes());
    head[510] = 0x55;
    head[511] = 0xaa;
    head.extend(header(1, total - 1, 2));
    head.extend(&entries);
    let mut tail = entries.clone();
    tail.extend(header(total - 1, 1, total - 33));
    Ok((head, tail, table))
}

// ---- the FIT (boot.img): a flattened device tree whose /images nodes name the data

/// An image of a FIT: its node's name, "type" and "compression", where its data is (from the
/// FIT's first byte) and its SHA-256 where the FIT states one.
#[derive(Clone, Debug)]
pub struct FitImage {
    pub name: String,
    pub kind: String,
    pub compression: String,
    pub span: Span,
    pub sha256: Option<Vec<u8>>,
}

/// The images of a FIT, given its tree (the first `totalsize` bytes are enough) and the FIT's
/// length. The data is in a property "data", or outside the tree ("data-position": from the
/// FIT's start; "data-offset": from the tree's end, rounded up to four bytes).
pub fn fit_images(tree: &[u8], len: u64) -> Result<Vec<FitImage>> {
    let bad = || anyhow!("the update's boot image is not a FIT this program can read");
    let word = |at: usize| -> Result<usize> { tree.get(at..at + 4).map(|b| u32::from_be_bytes(b.try_into().unwrap()) as usize).ok_or_else(bad) };
    if tree.len() < 40 || word(0)? != 0xd00d_feed {
        return Err(bad());
    }
    let (total, structs, strings) = (word(4)?, word(8)?, word(12)?);
    if total > tree.len() || structs >= total || strings >= total {
        return Err(bad());
    }
    let name_at = |off: usize| -> Result<&str> {
        let s = tree.get(strings + off..total).ok_or_else(bad)?;
        std::str::from_utf8(&s[..s.iter().position(|&c| c == 0).ok_or_else(bad)?]).map_err(|_| bad())
    };
    let mut path: Vec<String> = Vec::new();
    let mut images: Vec<FitImage> = Vec::new();
    // per image: (offset is from the tree's end, sha256 of a hash node that says "sha256")
    let mut relative: Vec<bool> = Vec::new();
    let mut algo = String::new();
    let mut value: Option<Vec<u8>> = None;
    let mut at = structs;
    loop {
        let token = word(at)?;
        at += 4;
        match token {
            1 => {
                let s = tree.get(at..total).ok_or_else(bad)?;
                let n = s.iter().position(|&c| c == 0).ok_or_else(bad)?;
                path.push(String::from_utf8_lossy(&s[..n]).to_string());
                at += (n + 4) & !3;
                if path.len() == 3 && path[1] == "images" {
                    images.push(FitImage { name: path[2].clone(), kind: String::new(), compression: String::new(), span: Span { at: 0, len: 0 }, sha256: None });
                    relative.push(false);
                }
                if path.len() == 4 {
                    algo.clear();
                    value = None;
                }
            }
            2 => {
                if path.len() == 4 && path[1] == "images" && algo == "sha256" {
                    if let (Some(i), Some(v)) = (images.last_mut(), value.take()) {
                        i.sha256 = Some(v);
                    }
                }
                if path.pop().is_none() {
                    return Err(bad());
                }
            }
            3 => {
                let (n, name) = (word(at)?, name_at(word(at + 4)?)?);
                let data = tree.get(at + 8..at + 8 + n).ok_or_else(bad)?;
                let number = || -> Result<u64> { Ok(u32::from_be_bytes(data.get(..4).ok_or_else(bad)?.try_into().unwrap()) as u64) };
                if path.len() == 3 && path[1] == "images" {
                    let (i, rel) = (images.last_mut().ok_or_else(bad)?, relative.last_mut().ok_or_else(bad)?);
                    match name {
                        "type" => i.kind = text(data),
                        "compression" => i.compression = text(data),
                        "data" => i.span = Span { at: (at + 8) as u64, len: n as u64 },
                        "data-position" => i.span.at = number()?,
                        "data-offset" => {
                            i.span.at = number()?;
                            *rel = true;
                        }
                        "data-size" => i.span.len = number()?,
                        _ => {}
                    }
                } else if path.len() == 4 && path[1] == "images" {
                    match name {
                        "algo" => algo = text(data),
                        "value" => value = Some(data.to_vec()),
                        _ => {}
                    }
                }
                at += 8 + ((n + 3) & !3);
            }
            4 => {}
            9 => break,
            _ => return Err(bad()),
        }
    }
    for (i, rel) in images.iter_mut().zip(relative) {
        if rel {
            i.span.at += ((total + 3) & !3) as u64;
        }
        if i.span.len == 0 || i.span.at.checked_add(i.span.len).is_none_or(|end| end > len) {
            return Err(bad());
        }
    }
    Ok(images)
}

// ---- LZ4 (the kernel in the FIT is an LZ4 frame)

fn xxh32(data: &[u8]) -> u32 {
    const P: [u32; 5] = [2654435761, 2246822519, 3266489917, 668265263, 374761393];
    let word = |b: &[u8]| u32::from_le_bytes(b[..4].try_into().unwrap());
    let round = |acc: u32, input: u32| acc.wrapping_add(input.wrapping_mul(P[1])).rotate_left(13).wrapping_mul(P[0]);
    let mut rest = data;
    let mut h = if data.len() >= 16 {
        let mut v = [P[0].wrapping_add(P[1]), P[1], 0, 0u32.wrapping_sub(P[0])];
        while rest.len() >= 16 {
            for (i, a) in v.iter_mut().enumerate() {
                *a = round(*a, word(&rest[i * 4..]));
            }
            rest = &rest[16..];
        }
        v[0].rotate_left(1).wrapping_add(v[1].rotate_left(7)).wrapping_add(v[2].rotate_left(12)).wrapping_add(v[3].rotate_left(18))
    } else {
        P[4]
    };
    h = h.wrapping_add(data.len() as u32);
    while rest.len() >= 4 {
        h = h.wrapping_add(word(rest).wrapping_mul(P[2])).rotate_left(17).wrapping_mul(P[3]);
        rest = &rest[4..];
    }
    for &b in rest {
        h = h.wrapping_add((b as u32).wrapping_mul(P[4])).rotate_left(11).wrapping_mul(P[0]);
    }
    h ^= h >> 15;
    h = h.wrapping_mul(P[1]);
    h ^= h >> 13;
    h = h.wrapping_mul(P[2]);
    h ^ (h >> 16)
}

/// One LZ4 block, unpacked onto the end of `out` (matches may reach back into what is there).
fn lz4_block(block: &[u8], out: &mut Vec<u8>, limit: usize) -> Result<()> {
    let bad = || anyhow!("the LZ4 data is damaged");
    let mut at = 0;
    let more = |at: &mut usize, n: &mut usize| -> Result<()> {
        loop {
            let b = *block.get(*at).ok_or_else(bad)?;
            *at += 1;
            *n += b as usize;
            if b != 255 {
                return Ok(());
            }
        }
    };
    while at < block.len() {
        let token = block[at];
        at += 1;
        let mut literals = (token >> 4) as usize;
        if literals == 15 {
            more(&mut at, &mut literals)?;
        }
        let lit = block.get(at..at + literals).ok_or_else(bad)?;
        if out.len() + literals > limit {
            bail!("the LZ4 data unpacks to more than expected");
        }
        out.extend_from_slice(lit);
        at += literals;
        if at == block.len() {
            break; // the last sequence has literals only
        }
        let offset = u16::from_le_bytes(block.get(at..at + 2).ok_or_else(bad)?.try_into().unwrap()) as usize;
        at += 2;
        let mut length = (token & 15) as usize;
        if length == 15 {
            more(&mut at, &mut length)?;
        }
        length += 4;
        if offset == 0 || offset > out.len() {
            return Err(bad());
        }
        if out.len() + length > limit {
            bail!("the LZ4 data unpacks to more than expected");
        }
        let from = out.len() - offset;
        if offset >= length {
            out.extend_from_within(from..from + length);
        } else {
            // the match runs into itself: a repeating pattern
            for i in 0..length {
                out.push(out[from + i]);
            }
        }
    }
    Ok(())
}

/// Unpacks an LZ4 frame (as the `lz4` program writes it), checking its header's and its
/// contents' check sums; `limit`: the most bytes it may unpack to.
pub fn unlz4(data: &[u8], limit: usize) -> Result<Vec<u8>> {
    let bad = || anyhow!("the LZ4 data is damaged");
    if data.len() < 7 || data[..4] != [0x04, 0x22, 0x4d, 0x18] {
        bail!("not LZ4 data (a frame)");
    }
    let flags = data[4];
    if flags >> 6 != 1 || flags & 0x02 != 0 {
        bail!("LZ4 data of a version this program does not know");
    }
    let (block_sums, has_size, has_sum, has_dict) = (flags & 0x10 != 0, flags & 0x08 != 0, flags & 0x04 != 0, flags & 0x01 != 0);
    let mut at = 6 + if has_size { 8 } else { 0 } + if has_dict { 4 } else { 0 };
    let header_sum = *data.get(at).ok_or_else(bad)?;
    if (xxh32(&data[4..at]) >> 8) as u8 != header_sum {
        return Err(bad());
    }
    if has_dict {
        bail!("LZ4 data that needs a dictionary");
    }
    at += 1;
    let mut out = Vec::new();
    loop {
        let size = u32::from_le_bytes(data.get(at..at + 4).ok_or_else(bad)?.try_into().unwrap());
        at += 4;
        if size == 0 {
            break;
        }
        let n = (size & 0x7fff_ffff) as usize;
        let block = data.get(at..at + n).ok_or_else(bad)?;
        at += n;
        if size >> 31 != 0 {
            if out.len() + n > limit {
                bail!("the LZ4 data unpacks to more than expected");
            }
            out.extend_from_slice(block);
        } else {
            lz4_block(block, &mut out, limit)?;
        }
        if block_sums {
            let sum = u32::from_le_bytes(data.get(at..at + 4).ok_or_else(bad)?.try_into().unwrap());
            at += 4;
            if xxh32(block) != sum {
                return Err(bad());
            }
        }
    }
    if has_sum && data.get(at..at + 4).map(|b| u32::from_le_bytes(b.try_into().unwrap())) != Some(xxh32(&out)) {
        return Err(bad());
    }
    Ok(out)
}

// ---- the root file system: a squashfs packed with zstd

/// zstd for the squashfs reader, unpacked by a decoder written in Rust (the reader's own zstd
/// is a C library); everything else is left to the reader's.
struct Zstd;

static ZSTD: Zstd = Zstd;

impl backhand::compression::CompressionAction for Zstd {
    type Error = backhand::BackhandError;
    type Compressor = backhand::compression::Compressor;
    type FilesystemCompressor = backhand::FilesystemCompressor;
    type SuperBlock = backhand::SuperBlock;

    fn decompress(&self, bytes: &[u8], out: &mut Vec<u8>, compressor: Self::Compressor) -> Result<(), Self::Error> {
        if compressor != backhand::compression::Compressor::Zstd {
            return backhand::compression::DefaultCompressor.decompress(bytes, out, compressor);
        }
        let mut d = ruzstd::decoding::StreamingDecoder::new(bytes).map_err(|_| backhand::BackhandError::CorruptedOrInvalidSquashfs)?;
        d.read_to_end(out).map_err(backhand::BackhandError::StdIo)?;
        Ok(())
    }

    fn compress(&self, bytes: &[u8], fc: Self::FilesystemCompressor, block_size: u32) -> Result<Vec<u8>, Self::Error> {
        backhand::compression::DefaultCompressor.compress(bytes, fc, block_size)
    }
}

/// The regular files of one directory of a squashfs that lies at `at` in the file: (name,
/// contents), files of at most a MiB (a printer's configuration files are a few KiB).
pub fn squashfs_dir(file: &Path, at: u64, dir: &str) -> Result<Vec<(String, Vec<u8>)>> {
    use backhand::{kind::Kind, FilesystemReader, InnerNode};
    let reader = std::io::BufReader::new(File::open(file)?);
    let fs = FilesystemReader::from_reader_with_offset_and_kind(reader, at, Kind::new_v4(&ZSTD))
        .map_err(|e| anyhow!("the update's root file system is not a system image this program can read: {e}"))?;
    let mut out = Vec::new();
    for node in fs.files() {
        let rel = node.fullpath.strip_prefix("/").unwrap_or(&node.fullpath);
        if rel.parent() != Some(Path::new(dir)) {
            continue;
        }
        if let (InnerNode::File(f), Some(name)) = (&node.inner, rel.file_name().and_then(|n| n.to_str())) {
            let mut data = Vec::new();
            fs.file(f).reader().take(1 << 20).read_to_end(&mut data).map_err(|e| anyhow!("reading {name} out of the update's root file system: {e}"))?;
            out.push((name.to_string(), data));
        }
    }
    Ok(out)
}

/// Regular files of a squashfs that lies at `at` in the file, by their paths ("etc/FULLVERSION",
/// no leading slash): (path, contents) of those that are there, at most 64 KiB of each.
pub fn squashfs_files(file: &Path, at: u64, paths: &[&str]) -> Result<Vec<(String, Vec<u8>)>> {
    use backhand::{kind::Kind, FilesystemReader, InnerNode};
    let reader = std::io::BufReader::new(File::open(file)?);
    let fs = FilesystemReader::from_reader_with_offset_and_kind(reader, at, Kind::new_v4(&ZSTD))
        .map_err(|e| anyhow!("the update's root file system is not a system image this program can read: {e}"))?;
    let mut out = Vec::new();
    for node in fs.files() {
        let rel = node.fullpath.strip_prefix("/").unwrap_or(&node.fullpath);
        let Some(path) = paths.iter().find(|p| rel == Path::new(p)) else { continue };
        if let InnerNode::File(f) = &node.inner {
            let mut data = Vec::new();
            fs.file(f).reader().take(64 << 10).read_to_end(&mut data).map_err(|e| anyhow!("reading {path} out of the update's root file system: {e}"))?;
            out.push((path.to_string(), data));
        }
    }
    Ok(out)
}

// ---- whose build an update file is

/// The printer's maker, as the messages name it.
pub const MAKER: &str = "Snapmaker";

/// The files of the root file system that say what a firmware is. Snapmaker's has the first
/// alone ("2.1.2.159_20261110113009": the version and the build's date, which the firmware
/// itself reads - the MQTT broker's certificates are dated from it); firmware built by others
/// from Snapmaker's puts its own name there and has been seen to keep Snapmaker's in the second
/// and to name its variant in the third.
const VERSION_FILES: [&str; 3] = ["etc/FULLVERSION", "etc/BASE_VERSION", "etc/BUILD_PROFILE"];

/// What an update file says about itself, and whether that is what Snapmaker's own builds say.
///
/// There is nothing in an update file that proves who built it: the wrapper carries MD5 sums,
/// no signature this program could check. So this is recognition by what the file says, not a
/// proof either way: a file that is told apart here says itself that it is something else; a
/// file that passes has the marks of Snapmaker's builds, which a careful rebuild could keep.
#[derive(Clone, Debug, Default, PartialEq)]
pub struct Origin {
    /// what the firmware calls itself (/etc/FULLVERSION; the wrapper's version where there is none)
    pub says: String,
    /// the maker's firmware it says it was built from (/etc/BASE_VERSION), or empty
    pub base: String,
    /// its variant, where it names one (/etc/BUILD_PROFILE), or empty
    pub profile: String,
    /// what in the file is not as the maker's builds have it; empty: nothing
    pub signs: Vec<String>,
}

/// "2.1.2.159": four numbers with dots between them, as Snapmaker numbers its builds.
fn maker_version(s: &str) -> bool {
    let parts: Vec<&str> = s.split('.').collect();
    parts.len() == 4 && parts.iter().all(|p| !p.is_empty() && p.len() <= 5 && p.bytes().all(|c| c.is_ascii_digit()))
}

/// "2.1.2.159_20261110113009": the version and the date of the build (14 digits).
fn maker_full_version(s: &str) -> bool {
    s.split_once('_').is_some_and(|(v, d)| maker_version(v) && d.len() == 14 && d.bytes().all(|c| c.is_ascii_digit()))
}

impl Origin {
    /// From what was read out of the file: the wrapper's version, whether the Rockchip image's
    /// header names its chip, and the root file system's version files (None: not there).
    pub fn from_parts(wrapper_version: &str, header_names_chip: bool, full: Option<&str>, base: Option<&str>, profile: Option<&str>) -> Origin {
        let clean = |s: &str| s.trim().chars().filter(|c| !c.is_control()).take(80).collect::<String>();
        let mut signs = Vec::new();
        if !maker_version(wrapper_version) {
            signs.push(format!("the version in the file's header (\"{}\") is not numbered as {MAKER}'s are", clean(wrapper_version)));
        }
        if !header_names_chip {
            signs.push("the image for the Linux board was not packed with Rockchip's packer (its header names no chip)".to_string());
        }
        match full {
            Some(f) if !maker_full_version(f.trim()) => signs.push(format!("the firmware calls itself \"{}\", which is not a {MAKER} version", clean(f))),
            Some(_) => {}
            None => signs.push("the firmware has no version file (/etc/FULLVERSION)".to_string()),
        }
        if let Some(b) = base {
            signs.push(format!("it names the {MAKER} firmware it was built from ({})", clean(b)));
        }
        if let Some(p) = profile {
            signs.push(format!("it names a build variant (\"{}\")", clean(p)));
        }
        Origin {
            says: full.map(clean).filter(|f| !f.is_empty()).unwrap_or_else(|| clean(wrapper_version)),
            base: base.map(clean).unwrap_or_default(),
            profile: profile.map(clean).unwrap_or_default(),
            signs,
        }
    }

    /// Added to `warning` when a new printer is made straight from such a file (`create NAME
    /// MODEL FILE`), not when it is installed over a printer that has run the maker's firmware.
    pub const NEW_PRINTER_NOTE: &'static str = "A printer made straight from such a file may not start: make one from Snapmaker's own update first and put this file on it with install-update, or use a recipe that does (`scribbler recipe list`).";

    /// Whether the file has the marks of the maker's own builds and none of another's.
    pub fn makers(&self) -> bool {
        self.signs.is_empty()
    }

    /// The one line for the user when the file is not the maker's own build; None when it is.
    /// Said and gone on with: nothing is refused.
    pub fn warning(&self) -> Option<String> {
        if self.makers() {
            return None;
        }
        let mut what = format!("this update file says it is \"{}\"", self.says);
        if !self.profile.is_empty() {
            what += &format!(" (variant \"{}\")", self.profile);
        }
        if !self.base.is_empty() {
            what += &format!(", built from {MAKER}'s {}", self.base);
        }
        Some(format!("note: {what}. It was not built by {MAKER}; scribbler goes on with it as it is."))
    }
}

/// Whose build the update file is, read out of it (`Origin`).
pub fn origin(update: &Path) -> Result<Origin> {
    let mut f = File::open(update).with_context(|| format!("opening {}", update.display()))?;
    let len = f.metadata()?.len();
    let w = wrapper(&mut f, len)?;
    let soc = w.part("update.img").ok_or_else(|| anyhow!("the update has no image for the Linux board"))?;
    let rk = rockchip(&mut f, &soc.span)?;
    origin_of(update, &w, &rk)
}

fn origin_of(update: &Path, w: &Wrapper, rk: &Rockchip) -> Result<Origin> {
    let rootfs = rk.content("system_a").or(rk.content("system_b")).ok_or_else(|| anyhow!("the update has no root file system"))?;
    let files = squashfs_files(update, rootfs.at, &VERSION_FILES)?;
    let of = |name: &str| files.iter().find(|(n, _)| n == name).map(|(_, d)| String::from_utf8_lossy(d).to_string());
    let (full, base, profile) = (of(VERSION_FILES[0]), of(VERSION_FILES[1]), of(VERSION_FILES[2]));
    Ok(Origin::from_parts(&w.version, rk.names_a_chip(), full.as_deref(), base.as_deref(), profile.as_deref()))
}

// ---- a printer from the update

/// `holes`: a stretch of zeros is left unwritten (a new image, which reads as zeros there).
fn copy_span<R: Read + Seek, W: Write + Seek>(from: &mut R, span: &Span, to: &mut W, at: u64, holes: bool) -> Result<()> {
    from.seek(SeekFrom::Start(span.at))?;
    to.seek(SeekFrom::Start(at))?;
    let mut left = span.len;
    let mut buf = vec![0u8; 1 << 20];
    while left > 0 {
        let n = left.min(buf.len() as u64) as usize;
        from.read_exact(&mut buf[..n])?;
        // (a stretch of zeros stays a hole of the image)
        if !holes || buf[..n].iter().any(|&b| b != 0) {
            to.write_all(&buf[..n])?;
        } else {
            to.seek(SeekFrom::Current(n as i64))?;
        }
        left -= n as u64;
    }
    Ok(())
}

/// What `new_printer` found in the update, for the printer's record.
pub struct Made {
    pub version: String,
    pub chip_version: String,
    /// whose build the update is, as far as it tells
    pub origin: Origin,
}

/// The partitions an update installed on a printer leaves as they are: the printer's own data
/// (`oem`: its settings, calibrations, Wi-Fi; `userdata`: its files) and the boot control block.
pub const KEPT: [&str; 3] = ["misc", "oem", "userdata"];

/// Makes a printer's files from the update file: `dir`/disk.img (the eMMC), the kernel and its
/// device tree, `dir`/fw (the chips' firmware) and `dir`/cfg (the stock Klipper configuration).
pub fn new_printer(update: &Path, dir: &Path, say: &dyn Fn(&str)) -> Result<Made> {
    unpack(update, dir, true, say)
}

/// Installs the update file on a printer that exists (switched off), as the printer's own
/// updater does: the boot and system partitions of both slots are written anew, the printer's
/// data (`KEPT`) stays; the kernel, its device tree, the chips' firmware and the stock
/// configuration in the printer's directory are the update's from then on (the chips are
/// emulated with the update's files: their re-flashing is not played). The root file system's
/// kept overlay goes, with Snapmaker's debug switch, as on the printer - an overlay made over
/// another root file system is refused by the kernel ("failed to verify upper root origin") and
/// the firmware then runs on a read-only root. A printer made with adb gets the switch, the
/// daemon and its script back in a new overlay.
///
/// This is how firmware built by others from Snapmaker's gets onto a printer: over one that has
/// run Snapmaker's. (One such firmware cannot make the MQTT broker's certificates on a printer
/// that has none - it has changed the version file their date is taken from - and Klipper then
/// stops at "Connection refused"; a printer that has run Snapmaker's firmware has them.)
pub fn install_update(update: &Path, dir: &Path, say: &dyn Fn(&str)) -> Result<Made> {
    let image = dir.join("disk.img");
    let fs = disk::Fs::open(&image, "oem").ok_or_else(|| anyhow!("the printer's storage has no oem partition"))?;
    fs.settle()?;
    // what a printer made with adb has in its overlay (`add_adb`)
    let (daemon, script) = (format!("{UPPER}{ADBD}"), format!("{UPPER}{ADB_SCRIPT}"));
    let switch = fs.list("/").iter().any(|e| e.name == DEBUG_SWITCH.trim_start_matches('/'));
    let (adbd, service) = (fs.read(&daemon), fs.read(&script));
    let adb = switch && !adbd.is_empty() && service.starts_with(b"#!/bin/sh\n") && String::from_utf8_lossy(&service).contains(ADBD);
    let made = unpack(update, dir, false, say)?;
    remove_tree(&fs, OVERLAY)?;
    fs.script(&[format!("rm {DEBUG_SWITCH}")])?;
    if !fs.list(OVERLAY).is_empty() || fs.list("/").iter().any(|e| e.name == DEBUG_SWITCH.trim_start_matches('/')) {
        bail!("could not clear the root file system's overlay in the printer's storage");
    }
    say("the root file system's overlay cleared, as an update on the printer clears it");
    if adb {
        let tmp = dir.join("adbd.tmp");
        std::fs::write(&tmp, &adbd)?;
        let r = put_adb(&fs, dir, &tmp, &String::from_utf8_lossy(&service));
        let _ = std::fs::remove_file(tmp);
        r?;
        say("adb: the debug switch, the daemon and its script put back");
    }
    Ok(made)
}

/// Removes all that is in a directory of the file system (as `rm -rf DIR/*`).
fn remove_tree(fs: &disk::Fs, dir: &str) -> Result<()> {
    fn walk(fs: &disk::Fs, dir: &str, depth: usize, commands: &mut Vec<String>) -> Result<()> {
        if depth > 64 {
            bail!("the printer's storage has directories nested too deep under {dir}");
        }
        for e in fs.list(dir) {
            let path = format!("{dir}/{}", e.name);
            if e.name.contains(char::is_whitespace) || e.name.contains('"') {
                bail!("a file name with spaces cannot be removed yet: {path}");
            }
            if e.dir {
                walk(fs, &path, depth + 1, commands)?;
                commands.push(format!("rmdir {path}"));
            } else {
                commands.push(format!("rm {path}"));
            }
        }
        Ok(())
    }
    let mut commands = Vec::new();
    walk(fs, dir.trim_end_matches('/'), 0, &mut commands)?;
    if commands.is_empty() {
        return Ok(());
    }
    fs.script(&commands)
}

/// `fresh`: a new eMMC image with the update's partition table and all its partitions; else the
/// image that is there, the update's partitions but `KEPT` written where its table has them.
fn unpack(update: &Path, dir: &Path, fresh: bool, say: &dyn Fn(&str)) -> Result<Made> {
    let mut f = File::open(update).with_context(|| format!("opening {}", update.display()))?;
    let len = f.metadata()?.len();
    let w = wrapper(&mut f, len)?;
    // (a version not numbered as Snapmaker's: not called Snapmaker's; what it is is said below)
    say(&format!("{} {} ({})", if maker_version(&w.version) { "Snapmaker's update" } else { "update" }, w.version, w.date));
    say("checking the update's parts");
    for p in &w.parts {
        if md5_of(&mut f, &p.span)? != p.md5 {
            bail!("the update file is damaged: its part {} does not have the check sum the file states for it", p.name);
        }
    }
    let soc = w.part("update.img").ok_or_else(|| anyhow!("the update has no image for the Linux board"))?;
    let rk = rockchip(&mut f, &soc.span)?;
    if !rk.for_rk3562() {
        bail!("the update's image is for another board (Rockchip \"{}\", not the U1's RK3562)", if rk.model.is_empty() { &rk.chip } else { &rk.model });
    }
    // said before anything is written: a file that is not the maker's own build (gone on with)
    let origin = origin_of(update, &w, &rk)?;
    if let Some(warning) = origin.warning() {
        if fresh {
            // (a new printer straight from it: firmware built by others expects one that has run the maker's)
            say(&format!("{warning} {}", Origin::NEW_PRINTER_NOTE));
        } else {
            say(&warning);
        }
    }
    let (parts, root) = parameter(&rk.parameter)?;
    let total = EMMC_BYTES / 512;
    let (head, tail, table) = gpt(&parts, root, total)?;

    // the eMMC: both slots filled, as the update fills them on a printer
    let image = dir.join("disk.img");
    let mut out = if fresh {
        let mut out = File::create(&image)?;
        disk::make_sparse(&out);
        out.set_len(EMMC_BYTES)?;
        out.write_all(&head)?;
        out.seek(SeekFrom::Start((total - 33) * 512))?;
        out.write_all(&tail)?;
        out
    } else {
        // (all looked at before anything is written)
        for (name, first, sectors) in table.iter().filter(|(n, _, _)| !KEPT.contains(&n.as_str()) && rk.content(n).is_some()) {
            if disk::partition_range(&image, name) != Some((first * 512, sectors * 512)) {
                bail!("the printer's storage is not laid out as this update expects (its partition {name}); nothing was changed");
            }
            if rk.content(name).is_some_and(|span| span.len > sectors * 512) {
                bail!("the update's {name} does not fit its partition; nothing was changed");
            }
        }
        std::fs::OpenOptions::new().write(true).open(&image).with_context(|| format!("opening {}", image.display()))?
    };
    for (name, first, sectors) in &table {
        if !fresh && KEPT.contains(&name.as_str()) {
            continue;
        }
        let Some(span) = rk.content(name) else { continue };
        if span.len > sectors * 512 {
            bail!("the update's {name} ({} bytes) does not fit its partition", span.len);
        }
        copy_span(&mut f, span, &mut out, first * 512, fresh)?;
        say(&format!("{name}: {:.1} MiB at {} MiB", span.len as f64 / 1048576.0, first >> 11));
    }
    out.flush()?;
    drop(out);

    // the kernel and its device tree, out of the boot image
    let boot = rk.content("boot_a").or(rk.content("boot_b")).ok_or_else(|| anyhow!("the update has no boot image"))?;
    let tree_len = be32(&read_at(&mut f, boot.at, 8)?, 4).min(boot.len).min(4 << 20);
    let tree = read_at(&mut f, boot.at, tree_len as usize)?;
    let images = fit_images(&tree, boot.len)?;
    let data_of = |f: &mut File, kind: &str| -> Result<Vec<u8>> {
        use sha2::{Digest, Sha256};
        let i = images.iter().find(|i| i.kind == kind).ok_or_else(|| anyhow!("the update's boot image has no {kind}"))?;
        if i.span.len > 256 << 20 {
            bail!("the update's boot image is damaged");
        }
        let packed = read_at(f, boot.at + i.span.at, i.span.len as usize)?;
        if i.sha256.as_ref().is_some_and(|s| s[..] != Sha256::digest(&packed)[..]) {
            bail!("the update's boot image is damaged: its {kind} does not have the check sum stated for it");
        }
        match i.compression.as_str() {
            "" | "none" => Ok(packed),
            "lz4" => unlz4(&packed, 256 << 20).with_context(|| format!("unpacking the {kind} of the update's boot image")),
            other => bail!("the update's {kind} is packed in a way this program does not know ({other})"),
        }
    };
    let kernel = data_of(&mut f, "kernel")?;
    // (an arm64 Linux image says so at byte 56)
    if kernel.get(56..60) != Some(b"ARM\x64") {
        bail!("the update's kernel is not a 64-bit ARM Linux image");
    }
    std::fs::write(dir.join(KERNEL), &kernel)?;
    std::fs::write(dir.join(DTB), data_of(&mut f, "flat_dt")?)?;
    say(&format!("the kernel ({:.1} MiB unpacked) and its device tree", kernel.len() as f64 / 1048576.0));

    // the chips' firmware, for when the chips are emulated
    std::fs::create_dir_all(dir.join("fw"))?;
    let mut chip_version = String::new();
    for name in CHIP_FILES {
        let Some(p) = w.part(name) else {
            // (an update without it: not the file of the firmware that was there before)
            let _ = std::fs::remove_file(dir.join("fw").join(name));
            continue;
        };
        if p.span.len > 16 << 20 {
            bail!("the update's {name} is too large to be a chip's firmware");
        }
        let data = read_at(&mut f, p.span.at, p.span.len as usize)?;
        if name == "MCU_DESC" {
            chip_version = text(&data);
        }
        std::fs::write(dir.join("fw").join(name), data)?;
    }

    // the stock Klipper configuration, out of the root file system
    let rootfs = rk.content("system_a").or(rk.content("system_b")).ok_or_else(|| anyhow!("the update has no root file system"))?;
    say("reading the firmware's Klipper files");
    let cfg = squashfs_dir(update, rootfs.at, CONFIG_DIR)?;
    if !cfg.iter().any(|(n, _)| n == "printer.cfg") {
        bail!("the update's root file system has no Klipper configuration ({CONFIG_DIR}/printer.cfg)");
    }
    std::fs::create_dir_all(dir.join("cfg"))?;
    for (name, data) in cfg.iter().filter(|(n, _)| n.ends_with(".cfg") && !n.contains(['/', '\\'])) {
        std::fs::write(dir.join("cfg").join(name), data)?;
    }
    Ok(Made { version: w.version, chip_version, origin })
}

/// wpa_supplicant's file with one network in it, as the printer's screen leaves it after
/// joining one (the first three lines are the firmware's own /etc/wpa_supplicant.conf).
pub fn wifi_store() -> String {
    format!("ctrl_interface=/var/run/wpa_supplicant\nap_scan=1\nupdate_config=1\n\nnetwork={{\n\tssid=\"{WIFI_SSID}\"\n\tpsk=\"{WIFI_PASSWORD}\"\n\tkey_mgmt=WPA-PSK\n}}\n")
}

/// Puts the emulator's Wi-Fi network where the printer's screen keeps its networks, in the
/// image's `oem` partition: the printer then joins it by itself at every start, as a printer
/// does that was joined to a network on its screen. The printer must be off.
/// `debug`: the printer has Snapmaker's debug switch (`DEBUG_SWITCH`: one made with adb). The
/// screen program then keeps its networks in /etc/wpa_supplicant.conf instead (seen in its
/// code: with /oem/.debug it hands that file to the Wi-Fi library, else its own) - which the
/// kept overlay makes last; the network goes there too.
pub fn join_wifi(image: &Path, scratch: &Path, debug: bool) -> Result<()> {
    let fs = disk::Fs::open(image, "oem").ok_or_else(|| anyhow!("the image has no oem partition"))?;
    let tmp = scratch.join("wifi-store.tmp");
    std::fs::write(&tmp, wifi_store())?;
    let mut r = fs.mkdirs(WIFI_STORE_DIR).and_then(|_| fs.write(WIFI_STORE, &tmp));
    if debug {
        r = r.and_then(|_| fs.mkdirs(&format!("{UPPER}/etc"))).and_then(|_| fs.write(&format!("{UPPER}{DEBUG_WIFI_STORE}"), &tmp));
    }
    let _ = std::fs::remove_file(tmp);
    r?;
    if fs.read(WIFI_STORE) != wifi_store().as_bytes() || (debug && fs.read(&format!("{UPPER}{DEBUG_WIFI_STORE}")) != wifi_store().as_bytes()) {
        bail!("could not put the Wi-Fi network into the printer's storage");
    }
    Ok(())
}

/// Snapmaker's debug switch, in the oem partition: with this file there the root file system's
/// overlay (/oem/overlay) is kept from one start to the next; without it the firmware empties
/// the overlay at every start (/etc/init.d/S01aoverlayfs). A firmware update and a factory
/// reset on the printer remove the file again.
pub const DEBUG_SWITCH: &str = "/.debug";
/// The root file system's overlay there, and its upper directory: what lies over the read-only root.
const OVERLAY: &str = "/overlay";
const UPPER: &str = "/overlay/upper";
/// Where the screen program keeps the networks it has joined while the debug switch is on.
const DEBUG_WIFI_STORE: &str = "/etc/wpa_supplicant.conf";
/// Where the adb daemon goes in the root file system.
pub const ADBD: &str = "/usr/bin/nocry-adbd";
/// The start-up script the daemon is started by. It takes the place of the firmware's own
/// script of this name (which starts Snapmaker's adbd, on factory debug builds only): init
/// makes its list of start-up scripts before the overlay is mounted, so a script under a name
/// the firmware does not have would never be run.
pub const ADB_SCRIPT: &str = "/etc/init.d/S48sm-adbd";

/// The script: nocry-adbd on port 5555 of the printer's network and, with a `uart`, on that
/// serial line (ttyS1, which the emulator switches on for a printer made with adb: `adblink`),
/// started again when it ends. `keep`: the line held open by the script's shell
/// (`allwinner::with_tty`). What the daemon says goes to /tmp/nocry-adbd.log.
fn adb_service(uart: Option<u32>, keep: bool) -> String {
    const SERVICE: &str = "#!/bin/sh
# scribbler: adb for development (chosen when the printer was made; not Snapmaker's). nocry-adbd
# is one's own build (tools/hi/build-adbd.sh --aarch64): no authentication, its shell /bin/sh.
# This file lies over the firmware's own S48sm-adbd, which starts Snapmaker's adbd on factory
# debug builds only; it is kept because /oem/.debug exists (see S01aoverlayfs). The emulator
# forwards the printer's port 5555 to this computer.
case \"$1\" in
start)
\tstart-stop-daemon -S -b -m -p /tmp/nocry-adbd.pid -a /bin/sh -- -c \\
\t\t'exec </dev/null >/tmp/nocry-adbd.log 2>&1; while :; do /usr/bin/nocry-adbd --tcp 0.0.0.0:5555; sleep 2; done'
\t;;
esac
exit 0
";
    crate::allwinner::with_tty(SERVICE, uart, keep)
}

/// adb on a U1 (only for a printer made with `adb=`; a plain one stays as Snapmaker's update
/// makes it): the debug switch, and in the overlay it keeps the daemon and its start-up script,
/// all in the image's `oem` partition. No password or key file is read or written. The printer
/// must be off.
pub fn add_adb(image: &Path, scratch: &Path, adbd: &Path, uart: Option<u32>, keep: bool) -> Result<()> {
    let fs = disk::Fs::open(image, "oem").ok_or_else(|| anyhow!("the image has no oem partition"))?;
    put_adb(&fs, scratch, adbd, &adb_service(uart, keep))
}

/// The debug switch, the daemon (the file `adbd`) and its start-up script `service` into `oem`.
fn put_adb(fs: &disk::Fs, scratch: &Path, adbd: &Path, service: &str) -> Result<()> {
    let (daemon, script) = (format!("{UPPER}{ADBD}"), format!("{UPPER}{ADB_SCRIPT}"));
    let tmp = scratch.join("adb-service.tmp");
    let empty = scratch.join("adb-switch.tmp");
    std::fs::write(&tmp, service)?;
    std::fs::write(&empty, b"")?;
    let r = fs.mkdirs(&format!("{UPPER}/usr/bin"))
        .and_then(|_| fs.mkdirs(&format!("{UPPER}/etc/init.d")))
        .and_then(|_| fs.write(&daemon, adbd))
        .and_then(|_| fs.write(&script, &tmp))
        .and_then(|_| fs.write(DEBUG_SWITCH, &empty))
        .and_then(|_| fs.script(&[daemon.as_str(), script.as_str()].iter().flat_map(|f| [format!("sif {f} mode 0100755"), format!("sif {f} uid 0"), format!("sif {f} gid 0")]).collect::<Vec<_>>()));
    let _ = std::fs::remove_file(tmp);
    let _ = std::fs::remove_file(empty);
    r?;
    if fs.read(&daemon) != std::fs::read(adbd)? || fs.read(&script) != service.as_bytes() || !fs.list("/").iter().any(|e| e.name == DEBUG_SWITCH.trim_start_matches('/')) {
        bail!("could not put the adb daemon on the printer");
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::Cursor;

    #[test]
    fn the_adb_script_on_a_u1() {
        // rcS runs it with "start" and waits for it: it must come back at once (as the Ingenic boards')
        let s = adb_service(None, true);
        assert!(s.starts_with("#!/bin/sh\n") && s.contains("\tstart-stop-daemon -S -b -m -p /tmp/nocry-adbd.pid -a /bin/sh -- -c \\\n") && !s.contains(" &\n"));
        assert!(s.contains("; while :; do /usr/bin/nocry-adbd --tcp 0.0.0.0:5555; sleep 2; done'\n") && !s.contains("ttyS"));
        // with the line: opened by the script's shell before the loop, and named to the daemon
        let s = adb_service(Some(1), true);
        assert!(s.contains("2>&1; while ! [ -c /dev/ttyS1 ]; do sleep 1; done; exec 3<>/dev/ttyS1; while :; do /usr/bin/nocry-adbd --tcp 0.0.0.0:5555 --tty /dev/ttyS1; sleep 2; done'\n"), "{s}");
        assert!(!adb_service(Some(1), false).contains("exec 3<>"));
        // in the place of a script the firmware has: only those are run
        assert!(ADB_SCRIPT.ends_with("/S48sm-adbd"));
    }

    fn encoded(b: &[u8]) -> Vec<u8> {
        let mut inverse = [0u8; 256];
        for (i, &m) in DATA_MAP.iter().enumerate() {
            inverse[m as usize] = i as u8;
        }
        b.iter().map(|&x| inverse[x as usize]).collect()
    }

    fn md5(b: &[u8]) -> [u8; 16] {
        use md5::{Digest, Md5};
        Md5::digest(b).into()
    }

    /// An update file as Snapmaker's: the wrapper around the given parts, the fifth as a named extension.
    fn wrapped(parts: &[(&str, Vec<u8>)]) -> Vec<u8> {
        let fixed = parts.len().min(4);
        let mut at = 64 + 32 * 4;
        let mut entries = Vec::new();
        let mut body: Vec<u8> = Vec::new();
        for (i, (_, data)) in parts.iter().take(4).enumerate() {
            let mut e = vec![0u8; 32];
            e[..2].copy_from_slice(&(i as u16).to_be_bytes());
            e[4..12].copy_from_slice(&(at as u64).to_be_bytes());
            e[12..16].copy_from_slice(&(data.len() as u32).to_be_bytes());
            e[16..32].copy_from_slice(&md5(data));
            entries.extend(encoded(&e));
            body.extend(data);
            at += data.len();
        }
        let mut h = vec![0u8; 64];
        h[..4].copy_from_slice(b"SNMK");
        h[4..6].copy_from_slice(&2u16.to_be_bytes());
        h[8..17].copy_from_slice(b"2.1.2.159");
        h[32..46].copy_from_slice(b"20261110113009");
        h[46..48].copy_from_slice(&(fixed as u16).to_be_bytes());
        let mut ext = Vec::new();
        if let Some((name, data)) = parts.get(4) {
            let mut e = vec![0u8; 34];
            e[6..8].copy_from_slice(&4u16.to_be_bytes());
            e[8..10].copy_from_slice(&(name.len() as u16).to_be_bytes());
            e[10..14].copy_from_slice(&((at + 34 + name.len()) as u32).to_be_bytes());
            e[14..18].copy_from_slice(&(data.len() as u32).to_be_bytes());
            e[18..34].copy_from_slice(&md5(data));
            e.extend(name.as_bytes());
            h[48..52].copy_from_slice(&(at as u32).to_be_bytes());
            h[52..56].copy_from_slice(&(e.len() as u32).to_be_bytes());
            ext = encoded(&e);
            ext.extend(data);
        }
        let mut out = encoded(&h);
        out.extend(entries);
        out.resize(64 + 32 * 4, 0);
        out.extend(body);
        out.extend(ext);
        out
    }

    /// A Rockchip update image: a loader, then an archive of these (partition, file, data, first sector).
    fn rkfw(parts: &[(&str, &str, Vec<u8>, u32)]) -> Vec<u8> {
        let mut a = vec![0u8; 0x8c + parts.len() * 112];
        a[..4].copy_from_slice(b"RKAF");
        a[8..14].copy_from_slice(b"RK3562");
        a[0x88..0x8c].copy_from_slice(&(parts.len() as u32).to_le_bytes());
        a.resize(0x800, 0);
        for (i, (name, file, data, first)) in parts.iter().enumerate() {
            let at = a.len();
            if *name == "parameter" {
                a.extend(b"PARM");
                a.extend((data.len() as u32).to_le_bytes());
            }
            a.extend(data);
            a.resize(a.len().div_ceil(0x800) * 0x800, 0);
            let e = &mut a[0x8c + i * 112..0x8c + (i + 1) * 112];
            e[..name.len()].copy_from_slice(name.as_bytes());
            e[32..32 + file.len()].copy_from_slice(file.as_bytes());
            e[96..100].copy_from_slice(&(at as u32).to_le_bytes());
            e[100..104].copy_from_slice(&first.to_le_bytes());
            e[108..112].copy_from_slice(&(data.len() as u32).to_le_bytes());
        }
        let len = a.len() as u32;
        a[4..8].copy_from_slice(&len.to_le_bytes());
        let loader = vec![0x5au8; 100];
        let mut h = vec![0u8; 0x66];
        h[..4].copy_from_slice(b"RKFW");
        h[4..6].copy_from_slice(&0x66u16.to_le_bytes());
        h[21..25].copy_from_slice(b"2653"); // "3562", as a word
        h[25..29].copy_from_slice(&0x66u32.to_le_bytes());
        h[29..33].copy_from_slice(&(loader.len() as u32).to_le_bytes());
        h[33..37].copy_from_slice(&(0x66 + loader.len() as u32).to_le_bytes());
        h[37..41].copy_from_slice(&len.to_le_bytes());
        h.extend(loader);
        h.extend(a);
        h
    }

    const PARAMETER: &str = "FIRMWARE_VER: 1.0\nMACHINE_MODEL: RK3562\nTYPE: GPT\nCMDLINE: mtdparts=:0x00002000@0x00004000(uboot_a),0x00002000@0x00006000(uboot_b),0x00002000@0x00008000(misc),0x00010000@0x0000a000(boot_a),0x00010000@0x0001a000(boot_b),0x00096000@0x0002a000(system_a),0x00096000@0x000c0000(system_b),0x00200000@0x00156000(oem),-@0x00356000(userdata:grow)\nuuid:rootfs=614e0000-0000-4b53-8000-1d28000054a9\n";

    #[test]
    fn the_wrapper_and_its_parts() {
        let parts = vec![("update.img", vec![1u8; 300]), ("at32f403a.bin", vec![2u8; 40]), ("at32f415.bin", vec![3u8; 50]), ("MCU_DESC", b"20261110105617-27a6d37c18\n".to_vec()),
                         ("gd32h757.bin", vec![5u8; 60])];
        let file = wrapped(&parts);
        let w = wrapper(&mut Cursor::new(&file), file.len() as u64).unwrap();
        assert_eq!((w.version.as_str(), w.date.as_str()), ("2.1.2.159", "20261110113009"));
        assert_eq!(w.parts.iter().map(|p| p.name.as_str()).collect::<Vec<_>>(), ["update.img", "at32f403a.bin", "at32f415.bin", "MCU_DESC", "gd32h757.bin"]);
        for (p, (_, data)) in w.parts.iter().zip(&parts) {
            assert_eq!(&file[p.span.at as usize..(p.span.at + p.span.len) as usize], &data[..], "{}", p.name);
            assert_eq!(md5_of(&mut Cursor::new(&file), &p.span).unwrap(), p.md5, "{}", p.name);
        }
        // cut short: a part lies outside the file
        assert!(wrapper(&mut Cursor::new(&file[..400]), 400).is_err());
        // not Snapmaker's
        assert!(wrapper(&mut Cursor::new(vec![0u8; 400]), 400).is_err());
        // a changed byte shows in the part's check sum
        let mut changed = file.clone();
        changed[64 + 32 * 4 + 10] ^= 1;
        let w = wrapper(&mut Cursor::new(&changed), changed.len() as u64).unwrap();
        assert_ne!(md5_of(&mut Cursor::new(&changed), &w.parts[0].span).unwrap(), w.parts[0].md5);
        // an extension entry with a path for a name is refused
        let evil = wrapped(&[parts[0].clone(), parts[1].clone(), parts[2].clone(), parts[3].clone(), ("../x", vec![1])]);
        assert!(wrapper(&mut Cursor::new(&evil), evil.len() as u64).is_err());
    }

    #[test]
    fn rockchips_image_and_its_partitions() {
        let image = rkfw(&[("package-file", "package-file", b"# NAME PATH\n".to_vec(), 0xffff_ffff), ("parameter", "parameter.txt", PARAMETER.as_bytes().to_vec(), 0),
                           ("uboot_a", "uboot.img", vec![7u8; 5000], 0x4000), ("uboot_b", "uboot.img", vec![7u8; 5000], 0x6000), ("oem", "oem.img", vec![9u8; 100], 0x156000)]);
        let mut file = vec![0xeeu8; 192];
        file.extend(&image);
        let span = Span { at: 192, len: image.len() as u64 };
        let rk = rockchip(&mut Cursor::new(&file), &span).unwrap();
        assert_eq!((rk.chip.as_str(), rk.model.as_str()), ("3562", "RK3562"));
        assert!(rk.for_rk3562());
        assert_eq!(rk.parameter, PARAMETER);
        // packed by rk2918_tools' img_maker (firmware others build from Snapmaker's): the outer
        // header's chip word is 0x50, which names none; the archive's board name decides
        let read = |chip: &[u8; 4], model: &[u8; 6]| {
            let mut other = file.clone();
            other[192 + 21..192 + 25].copy_from_slice(chip);
            other[192 + 0x66 + 100 + 8..192 + 0x66 + 100 + 14].copy_from_slice(model);
            rockchip(&mut Cursor::new(&other), &span).unwrap()
        };
        let rk2918 = read(&[0x50, 0, 0, 0], b"RK3562");
        assert_eq!(rk2918.chip, "P");
        assert!(rk2918.for_rk3562());
        assert!(!read(&[0x50, 0, 0, 0], b"RK3588").for_rk3562());
        assert!(!read(&[0x50, 0, 0, 0], b"\0\0\0\0\0\0").for_rk3562());
        // a header that names another chip is believed
        assert!(!read(b"8853", b"RK3562").for_rk3562());
        let oem = rk.content("oem").unwrap();
        assert_eq!(&file[oem.at as usize..(oem.at + oem.len) as usize], &[9u8; 100][..]);
        assert_eq!(rk.content("uboot_b").unwrap().len, 5000);
        assert!(rk.content("parameter").is_none() && rk.content("boot_a").is_none());
        // not Rockchip's; and one cut short
        assert!(rockchip(&mut Cursor::new(&file), &Span { at: 0, len: 192 }).is_err());
        assert!(rockchip(&mut Cursor::new(&file), &Span { at: 192, len: image.len() as u64 - 3000 }).is_err());

        let (parts, root) = parameter(&rk.parameter).unwrap();
        assert_eq!(parts.len(), 9);
        assert_eq!(parts[0], Partition { name: "uboot_a".into(), first: 0x4000, sectors: Some(0x2000) });
        assert_eq!(parts[8], Partition { name: "userdata".into(), first: 0x356000, sectors: None });
        assert_eq!(root.unwrap(), [0x00, 0x00, 0x4e, 0x61, 0x00, 0x00, 0x53, 0x4b, 0x80, 0x00, 0x1d, 0x28, 0x00, 0x00, 0x54, 0xa9]);
        assert!(parameter("TYPE: GPT\n").is_err());
        assert!(parameter("CMDLINE: mtdparts=:0x10(a),0x20@0x30(b)\n").is_err());
    }

    #[test]
    fn a_gpt_as_the_printer_has_it() {
        let (parts, root) = parameter(PARAMETER).unwrap();
        let total = EMMC_BYTES / 512;
        let (head, tail, table) = gpt(&parts, root, total).unwrap();
        assert_eq!((head.len(), tail.len()), (34 * 512, 33 * 512));
        assert_eq!((head[510], head[511], head[450]), (0x55, 0xaa, 0xee));
        let h = &head[512..1024];
        assert_eq!(&h[..8], b"EFI PART");
        // the header's check sum is over its 92 bytes with the sum's own place zero
        let mut z = h[..92].to_vec();
        z[16..20].fill(0);
        assert_eq!(u32::from_le_bytes(h[16..20].try_into().unwrap()), crc32(&z));
        assert_eq!(u32::from_le_bytes(h[88..92].try_into().unwrap()), crc32(&head[1024..]));
        assert_eq!(&tail[..128 * 128], &head[1024..]);
        let backup = &tail[128 * 128..];
        assert_eq!((u64::from_le_bytes(backup[24..32].try_into().unwrap()), u64::from_le_bytes(backup[72..80].try_into().unwrap())), (total - 1, total - 33));
        // userdata takes the rest, up to the backup table
        assert_eq!(table[8], ("userdata".to_string(), 0x356000, total - 34 + 1 - 0x356000));
        // system_a has the identity the kernel's command line names (PARTUUID=614e0000-0000)
        let e = &head[1024 + 5 * 128..1024 + 6 * 128];
        assert_eq!(&e[16..20], &[0x00, 0x00, 0x4e, 0x61]);
        assert_eq!(String::from_utf16_lossy(&e[56..72].chunks(2).map(|c| u16::from_le_bytes([c[0], c[1]])).collect::<Vec<_>>()), "system_a");
        // every partition its own identity, the same each time
        let ids: std::collections::HashSet<&[u8]> = (0..9).map(|n| &head[1024 + n * 128 + 16..1024 + n * 128 + 32]).collect();
        assert_eq!(ids.len(), 9);
        assert_eq!(gpt(&parts, root, total).unwrap().0, head);
        // the launcher's own reader finds the partitions in an image with this table
        let dir = std::env::temp_dir().join(format!("scribbler-u1-gpt-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let path = dir.join("disk.img");
        let mut f = File::create(&path).unwrap();
        f.set_len(EMMC_BYTES).unwrap();
        f.write_all(&head).unwrap();
        drop(f);
        assert_eq!(disk::partition_range(&path, "oem"), Some((0x156000 * 512, 0x200000 * 512)));
        assert_eq!(disk::partition(&path, "boot_b"), Some(0x1a000 * 512));
        let _ = std::fs::remove_dir_all(dir);
        // too small an eMMC, overlapping partitions
        assert!(gpt(&parts, root, 0x100000).is_err());
        let overlap = vec![Partition { name: "a".into(), first: 0x4000, sectors: Some(0x2000) }, Partition { name: "b".into(), first: 0x5000, sectors: Some(0x2000) }];
        assert!(gpt(&overlap, None, total).is_err());
    }

    /// A flattened device tree from nested nodes: (name, properties, children).
    struct Node(&'static str, Vec<(&'static str, Vec<u8>)>, Vec<Node>);

    fn fdt(root: &Node) -> Vec<u8> {
        fn put(n: &Node, s: &mut Vec<u8>, strings: &mut Vec<u8>) {
            s.extend(1u32.to_be_bytes());
            s.extend(n.0.as_bytes());
            s.push(0);
            s.resize(s.len().div_ceil(4) * 4, 0);
            for (name, data) in &n.1 {
                s.extend(3u32.to_be_bytes());
                s.extend((data.len() as u32).to_be_bytes());
                s.extend((strings.len() as u32).to_be_bytes());
                strings.extend(name.as_bytes());
                strings.push(0);
                s.extend(data);
                s.resize(s.len().div_ceil(4) * 4, 0);
            }
            for c in &n.2 {
                put(c, s, strings);
            }
            s.extend(2u32.to_be_bytes());
        }
        let (mut s, mut strings) = (Vec::new(), Vec::new());
        put(root, &mut s, &mut strings);
        s.extend(9u32.to_be_bytes());
        let mut t = vec![0u8; 40];
        t[..4].copy_from_slice(&0xd00d_feedu32.to_be_bytes());
        t[8..12].copy_from_slice(&40u32.to_be_bytes());
        t[12..16].copy_from_slice(&((40 + s.len()) as u32).to_be_bytes());
        t[20..24].copy_from_slice(&17u32.to_be_bytes());
        let total = (40 + s.len() + strings.len()) as u32;
        t[4..8].copy_from_slice(&total.to_be_bytes());
        t.extend(s);
        t.extend(strings);
        t
    }

    fn be(v: u32) -> Vec<u8> {
        v.to_be_bytes().to_vec()
    }

    #[test]
    fn a_fit_with_its_data_outside_and_inside() {
        use sha2::{Digest, Sha256};
        let (dtb, kernel) = (vec![0xd0u8; 100], vec![0x4bu8; 3000]);
        // as Rockchip's mkimage -E -p 0x800 leaves it: the data at stated places behind the tree
        let tree = fdt(&Node("", vec![("description", b"FIT\0".to_vec())], vec![
            Node("images", vec![], vec![
                Node("fdt", vec![("type", b"flat_dt\0".to_vec()), ("compression", b"none\0".to_vec()), ("data-size", be(100)), ("data-position", be(0x800))],
                     vec![Node("hash", vec![("algo", b"sha256\0".to_vec()), ("value", Sha256::digest(&dtb).to_vec())], vec![])]),
                Node("kernel", vec![("type", b"kernel\0".to_vec()), ("compression", b"lz4\0".to_vec()), ("data-size", be(3000)), ("data-position", be(0xa00))],
                     vec![Node("hash", vec![("algo", b"crc32\0".to_vec()), ("value", vec![1, 2, 3, 4])], vec![])]),
            ]),
            Node("configurations", vec![("default", b"conf\0".to_vec())], vec![Node("conf", vec![("kernel", b"kernel\0".to_vec())], vec![])]),
        ]));
        let mut fit = tree.clone();
        fit.resize(0x800, 0);
        fit.extend(&dtb);
        fit.resize(0xa00, 0);
        fit.extend(&kernel);
        let images = fit_images(&fit[..tree.len()], fit.len() as u64).unwrap();
        assert_eq!(images.len(), 2);
        assert_eq!((images[0].name.as_str(), images[0].kind.as_str(), images[0].compression.as_str(), &images[0].span), ("fdt", "flat_dt", "none", &Span { at: 0x800, len: 100 }));
        assert_eq!(images[0].sha256.as_deref(), Some(&Sha256::digest(&dtb)[..]));
        assert_eq!((images[1].kind.as_str(), images[1].compression.as_str(), &images[1].span, &images[1].sha256), ("kernel", "lz4", &Span { at: 0xa00, len: 3000 }, &None));
        // data that would lie outside the FIT
        assert!(fit_images(&fit[..tree.len()], 0xa00 + 2999).is_err());
        // the data in the tree itself, and counted from the tree's end
        let tree = fdt(&Node("", vec![], vec![Node("images", vec![], vec![
            Node("a", vec![("type", b"flat_dt\0".to_vec()), ("data", vec![1, 2, 3, 4, 5])], vec![]),
            Node("b", vec![("type", b"kernel\0".to_vec()), ("data-offset", be(8)), ("data-size", be(16))], vec![]),
        ])]));
        let images = fit_images(&tree, tree.len() as u64 + 100).unwrap();
        assert_eq!(&tree[images[0].span.at as usize..][..5], &[1, 2, 3, 4, 5]);
        assert_eq!(images[1].span, Span { at: (tree.len() as u64).div_ceil(4) * 4 + 8, len: 16 });
        assert!(fit_images(&[0u8; 64], 64).is_err());
        assert!(fit_images(&tree[..tree.len() - 8], tree.len() as u64).is_err());
    }

    #[test]
    fn lz4_frames() {
        // xxHash32's published values
        assert_eq!(xxh32(b""), 0x02cc5d05);
        assert_eq!(xxh32(b"a"), 0x550d7456);
        assert_eq!(xxh32(b"abc"), 0x32d153ff);
        assert_eq!(xxh32(b"Nobody inspects the spammish repetition"), 0xe2293b2f);
        // a frame made by hand: literals "abcd", a match of 8 that runs into itself (offset 4),
        // then the last literals "xyz"; content check sum on
        let block = [0x44u8, b'a', b'b', b'c', b'd', 4, 0, 0x30, b'x', b'y', b'z'];
        let want = b"abcdabcdabcdxyz";
        let mut frame = vec![0x04, 0x22, 0x4d, 0x18, 0x64, 0x40];
        frame.push((xxh32(&frame[4..6]) >> 8) as u8);
        frame.extend((block.len() as u32).to_le_bytes());
        frame.extend(block);
        // a second block, stored unpacked
        frame.extend((3u32 | 0x8000_0000).to_le_bytes());
        frame.extend(b"123");
        frame.extend(0u32.to_le_bytes());
        let mut all = want.to_vec();
        all.extend(b"123");
        frame.extend(xxh32(&all).to_le_bytes());
        assert_eq!(unlz4(&frame, 1000).unwrap(), all);
        // more than allowed; a wrong check sum; a match from before the start; cut short
        assert!(unlz4(&frame, 10).is_err());
        let mut wrong = frame.clone();
        *wrong.last_mut().unwrap() ^= 1;
        assert!(unlz4(&wrong, 1000).is_err());
        let mut before = frame.clone();
        before[7 + 4 + 5] = 9;
        assert!(unlz4(&before, 1000).is_err());
        assert!(unlz4(&frame[..frame.len() - 6], 1000).is_err());
        assert!(unlz4(b"not lz4 at all", 1000).is_err());
        // where the lz4 program is at hand, its own frame of something that compresses
        let dir = std::env::temp_dir().join(format!("scribbler-u1-lz4-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let text: Vec<u8> = (0..200_000u32).flat_map(|i| format!("line {} of the kernel\n", i % 977).into_bytes()).collect();
        std::fs::write(dir.join("plain"), &text).unwrap();
        if let Ok(o) = std::process::Command::new("lz4").arg("-9").arg("-f").arg("-q").arg(dir.join("plain")).arg(dir.join("packed")).output() {
            if o.status.success() {
                assert_eq!(unlz4(&std::fs::read(dir.join("packed")).unwrap(), 64 << 20).unwrap(), text);
            }
        }
        let _ = std::fs::remove_dir_all(dir);
    }

    #[test]
    fn the_wifi_store_is_wpa_supplicants() {
        let t = wifi_store();
        assert!(t.starts_with("ctrl_interface=/var/run/wpa_supplicant\nap_scan=1\nupdate_config=1\n"));
        assert!(t.contains("\tssid=\"scribbler\"\n") && t.contains("\tpsk=\"scribbler\"\n") && t.ends_with("}\n"));
    }

    #[test]
    fn a_partition_written_over_what_was_there() {
        // into a new image a stretch of zeros stays a hole; over an old partition it is written
        let mut src = vec![7u8; 100];
        src.extend(vec![0u8; 2 << 20]);
        src.extend(vec![9u8; 50]);
        let span = Span { at: 0, len: src.len() as u64 };
        let mut old = Cursor::new(vec![0xeeu8; (3 << 20) + 1000]);
        copy_span(&mut Cursor::new(&src), &span, &mut old, 500, false).unwrap();
        let old = old.into_inner();
        assert_eq!(&old[500..500 + src.len()], &src[..]);
        assert!(old[..500].iter().all(|&b| b == 0xee) && old[500 + src.len()..].iter().all(|&b| b == 0xee));
        let mut new = Cursor::new(vec![0xeeu8; (3 << 20) + 1000]);
        copy_span(&mut Cursor::new(&src), &span, &mut new, 0, true).unwrap();
        let new = new.into_inner();
        assert_eq!((&new[..100], &new[src.len() - 50..src.len()]), (&src[..100], &src[src.len() - 50..]));
        assert!(new[1 << 20..2 << 20].iter().all(|&b| b == 0xee));
    }

    /// The overlay cleared and adb put back, as `install_update` does it, in a file system made
    /// here: nothing else is touched and the file system stays whole.
    #[test]
    fn the_overlay_cleared_as_an_update_clears_it() {
        use std::process::Command;
        let tool = |name: &str| Some(crate::paths::tool(name)).filter(|t| Command::new(t).arg("-V").output().is_ok());
        let (Some(mkfs), Some(fsck), Some(_)) = (tool("mke2fs"), tool("e2fsck"), tool("debugfs")) else {
            eprintln!("no e2fsprogs here: not tried");
            return;
        };
        let dir = std::env::temp_dir().join(format!("scribbler-u1-overlay-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let path = dir.join("oem.img");
        assert!(Command::new(mkfs).args(["-q", "-F", "-t", "ext4"]).arg(&path).arg("16M").output().unwrap().status.success());
        let fs = disk::Fs { image: &path, offset: 0 };
        let adbd = dir.join("adbd");
        std::fs::write(&adbd, vec![0x7fu8; 70_000]).unwrap();
        put_adb(&fs, &dir, &adbd, &adb_service(Some(1), true)).unwrap();
        let some = dir.join("some");
        std::fs::write(&some, b"kept\n").unwrap();
        for d in ["/overlay/upper/etc/nginx/sites-enabled", "/overlay/upper/home/lava/a/b/c", "/overlay/work/work", "/printer_data/gui"] {
            fs.mkdirs(d).unwrap();
        }
        for f in ["/overlay/upper/etc/nginx/nginx.conf", "/overlay/upper/home/lava/a/b/c/x", "/overlay/upper/home/lava/a/y", "/printer_data/gui/wpa_supplicant.conf"] {
            fs.write(f, &some).unwrap();
        }
        // a link and a whiteout, as an overlay's upper directory has them
        fs.script(&["symlink /overlay/upper/etc/nginx/sites-enabled/fluidd /etc/nginx/sites-available/fluidd".to_string(), "cd /overlay/upper/etc".to_string(), "mknod gone c 0 0".to_string()]).unwrap();
        assert_eq!(fs.list("/overlay/upper/etc").len(), 3);
        remove_tree(&fs, OVERLAY).unwrap();
        fs.script(&[format!("rm {DEBUG_SWITCH}")]).unwrap();
        assert!(fs.list(OVERLAY).is_empty());
        assert_eq!(fs.list("/").iter().map(|e| e.name.as_str()).filter(|n| *n != "lost+found").collect::<Vec<_>>(), ["overlay", "printer_data"]);
        assert_eq!(fs.read("/printer_data/gui/wpa_supplicant.conf"), b"kept\n");
        let cleared = Command::new(&fsck).arg("-fn").arg(&path).output().unwrap();
        // an empty directory is left alone
        remove_tree(&fs, OVERLAY).unwrap();
        put_adb(&fs, &dir, &adbd, &adb_service(Some(1), true)).unwrap();
        assert_eq!(fs.read(&format!("{UPPER}{ADBD}")).len(), 70_000);
        let again = Command::new(&fsck).arg("-fn").arg(&path).output().unwrap();
        let _ = std::fs::remove_dir_all(&dir);
        for out in [cleared, again] {
            assert!(out.status.success(), "e2fsck: {}", String::from_utf8_lossy(&out.stdout));
        }
    }

    #[test]
    fn whose_build_an_update_is() {
        // Snapmaker's own: the header's version in four numbers, Rockchip's packer, the version with the build's date
        let own = Origin::from_parts("2.1.2.159", true, Some("2.1.2.159_20261110113009\n"), None, None);
        assert!(own.makers() && own.warning().is_none());
        assert_eq!(own.says, "2.1.2.159_20261110113009");
        // built by others from it, as two such files were seen: every sign
        let theirs = Origin::from_parts("2.0.0.2050de1a77", false, Some("2.0.0-paxx12-24\n"), Some("2.0.0.205_20260914173503\n"), Some("extended\n"));
        assert!(!theirs.makers());
        assert_eq!(theirs.signs.len(), 5);
        assert_eq!(theirs.warning().unwrap(),
            "note: this update file says it is \"2.0.0-paxx12-24\" (variant \"extended\"), built from Snapmaker's 2.0.0.205_20260914173503. It was not built by Snapmaker; scribbler goes on with it as it is.");
        // one sign is enough, each by itself
        assert!(!Origin::from_parts("2.1.2.159abc", true, Some("2.1.2.159_20261110113009"), None, None).makers());
        assert!(!Origin::from_parts("2.1.2.159", false, Some("2.1.2.159_20261110113009"), None, None).makers());
        assert!(!Origin::from_parts("2.1.2.159", true, Some("2.1.2.159"), None, None).makers());
        assert!(!Origin::from_parts("2.1.2.159", true, Some("2.1.2.159_20261110113009"), Some("2.1.2.159_20261110113009"), None).makers());
        assert!(!Origin::from_parts("2.1.2.159", true, Some("2.1.2.159_20261110113009"), None, Some("x")).makers());
        let none = Origin::from_parts("2.1.2.159", true, None, None, None);
        assert_eq!((none.makers(), none.says.as_str()), (false, "2.1.2.159"));
        assert_eq!(none.warning().unwrap(), "note: this update file says it is \"2.1.2.159\". It was not built by Snapmaker; scribbler goes on with it as it is.");
        // what a file says is shown without its control characters, and not at any length
        let odd = Origin::from_parts("1", true, Some(&format!("a\x1b[31mb\n{}", "x".repeat(500))), None, None);
        assert!(odd.says.starts_with("a[31mb") && odd.says.chars().count() == 80);
        assert!(maker_version("10.0.12.3") && !maker_version("2.1.2") && !maker_version("2.1.2.") && !maker_version("2.1.2.x"));
        assert!(maker_full_version("2.0.0.205_20260914173503") && !maker_full_version("2.0.0.205_2026") && !maker_full_version("2.0.0-paxx12-24"));
    }

    /// Whose build a real update file is: SCRIBBLER_U1_UPDATE=<the file> cargo test --release -- --ignored --nocapture a_real_updates_origin
    #[test]
    #[ignore]
    fn a_real_updates_origin() {
        let Some(path) = std::env::var_os("SCRIBBLER_U1_UPDATE").map(std::path::PathBuf::from) else { return };
        let t = std::time::Instant::now();
        let o = origin(&path).unwrap();
        println!("{o:#?}\n{:?}\n{:?}", o.warning(), t.elapsed());
        if let Ok(want) = std::env::var("SCRIBBLER_U1_MAKERS") {
            assert_eq!(o.makers(), want == "yes");
        }
    }

    /// Snapmaker's own update file, where one is at hand: SCRIBBLER_U1_UPDATE=<the file> cargo test --release -- --ignored a_real_update
    #[test]
    #[ignore]
    fn a_real_update() {
        let Some(path) = std::env::var_os("SCRIBBLER_U1_UPDATE").map(std::path::PathBuf::from) else { return };
        let dir = std::env::temp_dir().join(format!("scribbler-u1-real-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let made = new_printer(&path, &dir, &|l| println!("{l}")).unwrap();
        println!("version {} chips {}", made.version, made.chip_version);
        assert!(disk::partition(&dir.join("disk.img"), "system_a").is_some());
        assert!(dir.join(KERNEL).metadata().unwrap().len() > 8 << 20);
        assert_eq!(&std::fs::read(dir.join(DTB)).unwrap()[..4], &[0xd0, 0x0d, 0xfe, 0xed]);
        assert!(std::fs::read_to_string(dir.join("cfg/printer.cfg")).unwrap().contains("[mcu"));
        // (an update built by others from one before 2.0.0's last builds has no gd32h757.bin)
        for f in CHIP_FILES.iter().filter(|f| **f != "gd32h757.bin") {
            assert!(dir.join("fw").join(f).is_file(), "{f}");
        }
        // installed again over the printer it made: the printer's data stays, the system is the update's
        let image = dir.join("disk.img");
        let mark = dir.join("mark");
        std::fs::write(&mark, b"mine\n").unwrap();
        let oem = disk::Fs::open(&image, "oem").unwrap();
        oem.mkdirs("/printer_data/config").unwrap();
        oem.mkdirs("/overlay/upper/etc").unwrap();
        oem.write("/printer_data/config/printer.cfg", &mark).unwrap();
        oem.write("/overlay/upper/etc/stale", &mark).unwrap();
        let (at, _) = disk::partition_range(&image, "system_a").unwrap();
        let mut f = std::fs::OpenOptions::new().write(true).read(true).open(&image).unwrap();
        let before = read_at(&mut f, at, 4096).unwrap();
        f.seek(SeekFrom::Start(at)).unwrap();
        f.write_all(&[0x55u8; 4096]).unwrap();
        drop(f);
        install_update(&path, &dir, &|l| println!("{l}")).unwrap();
        assert_eq!(read_at(&mut File::open(&image).unwrap(), at, 4096).unwrap(), before);
        assert_eq!(oem.read("/printer_data/config/printer.cfg"), b"mine\n");
        assert!(oem.list("/overlay").is_empty());
        let _ = std::fs::remove_dir_all(dir);
    }
}
