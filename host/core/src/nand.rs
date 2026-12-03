//! The storage of Allwinner printers that start from a SPI-NAND flash chip (the Creality K3;
//! the mBox and SPARKX i8 have the same): the chip's contents made from a firmware update,
//! laid out as Allwinner's "UBI on spinand" drivers of U-Boot and the kernel expect it. No
//! outside program (no ubinize, no mkfs.ubifs).
//!
//! From the study of the K3's binaries and Allwinner's sources, ~/scribbler-work/src/k3-board.md
//! section (c). In physical blocks of 64 pages of 2048 bytes (+ 64 spare bytes each):
//! - 0-7 boot0 (not in an update: left erased; the emulator does boot0's work);
//! - 8-31 the boot package, in as many whole copies as fit;
//! - 32-39 "secure storage", the identity: its items in blocks 32 and 33, each page with
//!   spare bytes that say it is one (a mark and the sum of the page's bytes);
//! - from 40 one UBI device. Both drivers pair the blocks: to UBI a page is 4096 bytes - a
//!   page of an even block followed by the same page of the next block - and an erase block
//!   256 KiB, with the EC header in the first half of its first page, the VID header in the
//!   second half and data from the second page on.
//! The partitions are UBI volumes, found by name; U-Boot numbers them by Allwinner's own
//! partition table, kept in a volume `mbr`. The two UBIFS volumes (rootfs_data, UDISK) are
//! left empty: the firmware formats them at its first start.
//!
//! What an update does not carry is made up, as for the eMMC printers (`allwinner`): the
//! identity, the order and sizes of the volumes, U-Boot's environment, which chip it is.
//!
//! The image file is what the emulator's chip model takes (qemu/hw/arm/t113_spi.c): page
//! after page, data then spare bytes, every byte inverted, so that erased flash is zeroes
//! and the file mostly holes.

use crate::allwinner::{self, crc32};
use anyhow::{anyhow, bail, Context, Result};
use std::collections::HashMap;
use std::io::{Read, Seek, SeekFrom, Write};
use std::path::Path;

pub const PAGE: usize = 2048;
pub const SPARE: usize = 64;
pub const RAW: usize = PAGE + SPARE;
/// pages in a block
pub const PAGES: u32 = 64;

/// A chip of the drivers' tables: what the image builder must know of it.
pub struct Chip {
    pub name: &'static str,
    pub id: [u8; 2],
    pub blocks: u32,
    /// where the drivers' 16 "OOB" bytes of a page lie among its spare bytes: from this
    /// offset in each group of 16, this many bytes (the first spare byte is the bad-block mark)
    pub oob_at: usize,
    pub oob_len: usize,
}

/// GigaDevice GD5F2GM7UEYIG, 256 MiB: the one the emulator has. (The GD5F4GQ6UEY1G, 512 MiB,
/// would be: id c8 55, 4096 blocks, OOB bytes 12 at offset 4 of each 16.)
pub const GD5F2GM7: Chip = Chip { name: "GD5F2GM7UEYIG", id: [0xc8, 0x92], blocks: 2048, oob_at: 0, oob_len: 16 };

const UBOOT_FIRST: u32 = 8;
const UBOOT_BLOCKS: u32 = 24;
const SECURE_FIRST: u32 = 32;
const SECURE_BLOCKS: u32 = 8;
/// the first block of the MTD part "sys", which is the UBI device
pub const UBI_FIRST: u32 = UBOOT_FIRST + UBOOT_BLOCKS + SECURE_BLOCKS;

/// A chip's contents, as its image file has them (inverted).
pub struct Image {
    pub chip: &'static Chip,
    raw: Vec<u8>,
}

impl Image {
    /// An erased chip.
    pub fn new(chip: &'static Chip) -> Image {
        Image { chip, raw: vec![0u8; chip.blocks as usize * PAGES as usize * RAW] }
    }

    pub(crate) fn at(&self, block: u32, page: u32) -> usize {
        assert!(block < self.chip.blocks && page < PAGES);
        (block as usize * PAGES as usize + page as usize) * RAW
    }

    /// Programs a page: `data` from its first byte on, `spare` from its first spare byte on
    /// (either may be shorter than the page has, or empty). As on flash, bits only go to 0.
    pub fn program(&mut self, block: u32, page: u32, data: &[u8], spare: &[u8]) {
        assert!(data.len() <= PAGE && spare.len() <= SPARE);
        let at = self.at(block, page);
        for (i, b) in data.iter().enumerate() {
            self.raw[at + i] |= !b;
        }
        for (i, b) in spare.iter().enumerate() {
            self.raw[at + PAGE + i] |= !b;
        }
    }

    pub fn data(&self, block: u32, page: u32) -> Vec<u8> {
        let at = self.at(block, page);
        self.raw[at..at + PAGE].iter().map(|b| !b).collect()
    }

    pub fn spare(&self, block: u32, page: u32) -> Vec<u8> {
        let at = self.at(block, page) + PAGE;
        self.raw[at..at + SPARE].iter().map(|b| !b).collect()
    }

    /// The drivers' OOB bytes of a page, out of its spare bytes.
    pub fn oob(&self, block: u32, page: u32) -> Vec<u8> {
        let s = self.spare(block, page);
        s.chunks(16).flat_map(|g| g[self.chip.oob_at..self.chip.oob_at + self.chip.oob_len].to_vec()).collect()
    }

    fn spare_of_oob(&self, oob: &[u8]) -> Vec<u8> {
        let mut s = vec![0xffu8; SPARE];
        for (i, b) in oob.iter().enumerate() {
            s[i / self.chip.oob_len * 16 + self.chip.oob_at + i % self.chip.oob_len] = *b;
        }
        s
    }

    pub fn bytes(&self) -> u64 {
        self.raw.len() as u64
    }

    /// Into a file, with holes where the flash is erased.
    pub fn save(&self, path: &Path) -> Result<()> {
        let mut f = std::fs::OpenOptions::new().read(true).write(true).create(true).truncate(true).open(path)?;
        crate::disk::make_sparse(&f);
        f.set_len(self.raw.len() as u64)?;
        for (n, chunk) in self.raw.chunks(1 << 16).enumerate() {
            if chunk.iter().any(|&b| b != 0) {
                f.seek(SeekFrom::Start((n as u64) << 16))?;
                f.write_all(chunk)?;
            }
        }
        f.sync_all()?;
        Ok(())
    }

    pub fn load(chip: &'static Chip, path: &Path) -> Result<Image> {
        let mut raw = Vec::new();
        std::fs::File::open(path).with_context(|| format!("reading {}", path.display()))?.read_to_end(&mut raw)?;
        if raw.len() != chip.blocks as usize * PAGES as usize * RAW {
            bail!("{}: not the contents of a {} ({} bytes)", path.display(), chip.name, raw.len());
        }
        Ok(Image { chip, raw })
    }
}

// ---- the raw areas

/// The boot package, page after page, from block 8, in as many whole copies as the area holds.
/// (An emulated start does not read it - the package comes as -bios - but an update rewrites it.)
pub fn write_boot_package(img: &mut Image, package: &[u8]) -> Result<u32> {
    let block_bytes = PAGES as usize * PAGE;
    let blocks = package.len().div_ceil(block_bytes) as u32;
    if blocks == 0 || blocks > UBOOT_BLOCKS {
        bail!("the boot package does not fit the flash chip's area for it");
    }
    let copies = UBOOT_BLOCKS / blocks;
    for c in 0..copies {
        for (n, page) in package.chunks(PAGE).enumerate() {
            let mut p = page.to_vec();
            p.resize(PAGE, 0xff);
            img.program(UBOOT_FIRST + c * blocks + n as u32 / PAGES, n as u32 % PAGES, &p, &[]);
        }
    }
    Ok(copies)
}

/// The spare bytes of a secure-storage page: no bad-block mark, the magic 0x5caa, the plain
/// sum of the page's bytes (seven of the drivers' OOB bytes).
fn secure_oob(page: &[u8]) -> [u8; 7] {
    let sum: u32 = page.iter().map(|&b| b as u32).sum();
    let s = sum.to_le_bytes();
    [0xff, 0xaa, 0x5c, s[0], s[1], s[2], s[3]]
}

/// The identity items (4096 bytes each: `allwinner::secure_items`): item i in pages 2i and
/// 2i + 1 of the first two blocks of the area, which the drivers keep as two copies.
pub fn write_secure_storage(img: &mut Image, items: &[Vec<u8>]) -> Result<()> {
    if items.len() > PAGES as usize / 2 {
        bail!("too many identity items");
    }
    for copy in 0..2 {
        for (i, item) in items.iter().enumerate() {
            for (half, page) in item.chunks(PAGE).enumerate() {
                let spare = img.spare_of_oob(&secure_oob(page));
                img.program(SECURE_FIRST + copy, (2 * i + half) as u32, page, &spare);
            }
        }
    }
    Ok(())
}

/// The items read back: those whose pages carry the mark and the right sum, in both copies alike.
pub fn read_secure_storage(img: &Image) -> Vec<Vec<u8>> {
    let mut out = Vec::new();
    for i in 0..PAGES / 2 {
        let read = |block: u32| -> Option<Vec<u8>> {
            let mut item = Vec::new();
            for page in [2 * i, 2 * i + 1] {
                let d = img.data(block, page);
                if img.oob(block, page)[..7] != secure_oob(&d) {
                    return None;
                }
                item.extend(d);
            }
            Some(item)
        };
        match (read(SECURE_FIRST), read(SECURE_FIRST + 1)) {
            (Some(a), Some(b)) if a == b => out.push(a),
            _ => break,
        }
    }
    out
}

// ---- UBI

/// a physical erase block of UBI: two blocks of the chip
pub const PEB: usize = 2 * PAGES as usize * PAGE;
/// what UBI calls a page here: the same page of both blocks
const SUPER: usize = 2 * PAGE;
/// a logical erase block: the first (double) page holds the two headers
pub const LEB: usize = PEB - SUPER;
const LAYOUT_VOLUME: u32 = 0x7fff_efff;
const VTBL_SLOTS: usize = 128;
const VTBL_RECORD: usize = 172;
/// 512-byte sectors of a logical erase block: the unit of Allwinner's partition table here
const LEB_SECTORS: u32 = (LEB / 512) as u32;

/// UBI's checksum: CRC-32 from 0xffffffff, not inverted at the end.
fn ubi_crc(data: &[u8]) -> u32 {
    !crc32(data)
}

pub fn ec_header(image_seq: u32) -> [u8; 64] {
    ec_header_count(image_seq, 1) // erased once
}

/// An EC header that says the erase block has been erased `count` times.
fn ec_header_count(image_seq: u32, count: u64) -> [u8; 64] {
    let mut h = [0u8; 64];
    h[..4].copy_from_slice(b"UBI#");
    h[4] = 1;
    h[8..16].copy_from_slice(&count.to_be_bytes());
    h[16..20].copy_from_slice(&(PAGE as u32).to_be_bytes()); // where the VID header is
    h[20..24].copy_from_slice(&(SUPER as u32).to_be_bytes()); // where the data begins
    h[24..28].copy_from_slice(&image_seq.to_be_bytes());
    let crc = ubi_crc(&h[..60]);
    h[60..].copy_from_slice(&crc.to_be_bytes());
    h
}

/// The header of an erase block that holds logical block `lnum` of a (dynamic) volume.
pub fn vid_header(vol_id: u32, lnum: u32, sqnum: u64) -> [u8; 64] {
    let mut h = [0u8; 64];
    h[..4].copy_from_slice(b"UBI!");
    h[4] = 1;
    h[5] = 1; // dynamic
    h[7] = if vol_id == LAYOUT_VOLUME { 5 } else { 0 }; // the layout volume: "reject what you do not know"
    h[8..12].copy_from_slice(&vol_id.to_be_bytes());
    h[12..16].copy_from_slice(&lnum.to_be_bytes());
    h[40..48].copy_from_slice(&sqnum.to_be_bytes());
    let crc = ubi_crc(&h[..60]);
    h[60..].copy_from_slice(&crc.to_be_bytes());
    h
}

/// A record of the volume table; `None`: an unused one.
pub fn vtbl_record(volume: Option<(&str, u32)>) -> [u8; VTBL_RECORD] {
    let mut r = [0u8; VTBL_RECORD];
    if let Some((name, lebs)) = volume {
        r[..4].copy_from_slice(&lebs.to_be_bytes());
        r[4..8].copy_from_slice(&1u32.to_be_bytes()); // alignment
        r[12] = 1; // dynamic
        r[14..16].copy_from_slice(&(name.len() as u16).to_be_bytes());
        r[16..16 + name.len()].copy_from_slice(name.as_bytes());
    }
    let crc = ubi_crc(&r[..168]);
    r[168..].copy_from_slice(&crc.to_be_bytes());
    r
}

pub struct Volume<'a> {
    pub name: &'a str,
    /// logical erase blocks reserved for it
    pub lebs: u32,
    /// what it holds, from its start; the rest is left unmapped (reads as ff)
    pub data: &'a [u8],
}

/// Erase blocks of the UBI device on this chip.
pub fn ubi_pebs(chip: &Chip) -> u32 {
    (chip.blocks - UBI_FIRST) / 2
}

/// Logical erase blocks there are for volumes: UBI keeps two erase blocks for its volume
/// table, one for wear levelling, one for atomic changes, and some against blocks going bad:
/// the K3's kernel wants 40 of every 1024 of the whole chip (seen: with 20 left, which is
/// what its U-Boot reserves, it warned "cannot reserve enough PEBs for bad PEB handling,
/// reserved 20, need 40").
pub fn ubi_usable_lebs(chip: &Chip) -> u32 {
    ubi_pebs(chip) - 4 - (chip.blocks / 2) / 1024 * 40
}

fn put_super(img: &mut Image, peb: u32, page: u32, data: &[u8]) {
    let block = UBI_FIRST + 2 * peb;
    img.program(block, page, &data[..data.len().min(PAGE)], &[]);
    if data.len() > PAGE {
        img.program(block + 1, page, &data[PAGE..], &[]);
    }
}

fn get_super(img: &Image, peb: u32, page: u32) -> Vec<u8> {
    let block = UBI_FIRST + 2 * peb;
    let mut d = img.data(block, page);
    d.extend(img.data(block + 1, page));
    d
}

/// The UBI device: every erase block with its EC header, the volume table twice, and each
/// volume's data in erase blocks one after another. A volume's number is its place in `volumes`.
pub fn write_ubi(img: &mut Image, volumes: &[Volume], image_seq: u32) -> Result<()> {
    let pebs = ubi_pebs(img.chip);
    if volumes.len() > VTBL_SLOTS {
        bail!("too many volumes");
    }
    let reserved: u32 = volumes.iter().map(|v| v.lebs).sum();
    if reserved > ubi_usable_lebs(img.chip) {
        bail!("the volumes take {reserved} erase blocks, the flash chip has {} for them", ubi_usable_lebs(img.chip));
    }
    let mut head = [0xffu8; SUPER];
    head[..64].copy_from_slice(&ec_header(image_seq));
    for peb in 0..pebs {
        put_super(img, peb, 0, &head[..PAGE]);
    }
    let mut table = Vec::with_capacity(VTBL_SLOTS * VTBL_RECORD);
    for n in 0..VTBL_SLOTS {
        let v = volumes.get(n);
        if let Some(v) = v {
            if v.name.is_empty() || v.name.len() > 127 || v.lebs == 0 || v.data.len() > v.lebs as usize * LEB {
                bail!("volume \"{}\": {} bytes do not fit its {} erase blocks", v.name, v.data.len(), v.lebs);
            }
        }
        table.extend(vtbl_record(v.map(|v| (v.name, v.lebs))));
    }
    table.resize(table.len().div_ceil(SUPER) * SUPER, 0xff);
    let mut peb = 0u32;
    let mut sqnum = 0u64;
    let mut put_leb = |img: &mut Image, vol_id: u32, lnum: u32, data: &[u8]| {
        let mut vid = [0xffu8; PAGE];
        vid[..64].copy_from_slice(&vid_header(vol_id, lnum, sqnum));
        img.program(UBI_FIRST + 2 * peb + 1, 0, &vid, &[]);
        for (n, chunk) in data.chunks(SUPER).enumerate() {
            // a last page that is not full is filled with zeroes, as Allwinner's tools do
            let mut page = chunk.to_vec();
            page.resize(SUPER, 0);
            put_super(img, peb, 1 + n as u32, &page);
        }
        peb += 1;
        sqnum += 1;
    };
    for copy in 0..2 {
        put_leb(img, LAYOUT_VOLUME, copy, &table);
    }
    for (id, v) in volumes.iter().enumerate() {
        for (lnum, data) in v.data.chunks(LEB).enumerate() {
            put_leb(img, id as u32, lnum as u32, data);
        }
    }
    Ok(())
}

/// A UBI device read back, the way the kernel's attach looks at it (for tests, and to look
/// into an image): every header's checksum, the two copies of the volume table.
pub struct Ubi {
    /// (name, logical erase blocks), by volume number; `None`: no such volume
    pub volumes: Vec<Option<(String, u32)>>,
    map: HashMap<(u32, u32), u32>,
    pub image_seq: u32,
    /// erase blocks with nothing mapped
    pub free: u32,
}

pub fn read_ubi(img: &Image) -> Result<Ubi> {
    let pebs = ubi_pebs(img.chip);
    let mut map: HashMap<(u32, u32), (u64, u32)> = HashMap::new();
    let (mut image_seq, mut free) = (None, 0);
    let be32 = |b: &[u8]| u32::from_be_bytes(b.try_into().unwrap());
    for peb in 0..pebs {
        let head = get_super(img, peb, 0);
        let (ec, vid) = (&head[..64], &head[PAGE..PAGE + 64]);
        if &ec[..4] != b"UBI#" || ec[4] != 1 || be32(&ec[60..]) != ubi_crc(&ec[..60]) {
            bail!("erase block {peb}: no sound EC header");
        }
        if be32(&ec[16..20]) != PAGE as u32 || be32(&ec[20..24]) != SUPER as u32 {
            bail!("erase block {peb}: header offsets not this device's");
        }
        if *image_seq.get_or_insert(be32(&ec[24..28])) != be32(&ec[24..28]) {
            bail!("erase block {peb}: of another image");
        }
        if head[PAGE..].iter().all(|&b| b == 0xff) {
            free += 1;
            continue;
        }
        if &vid[..4] != b"UBI!" || vid[4] != 1 || be32(&vid[60..]) != ubi_crc(&vid[..60]) {
            bail!("erase block {peb}: no sound VID header");
        }
        let key = (be32(&vid[8..12]), be32(&vid[12..16]));
        let sqnum = u64::from_be_bytes(vid[40..48].try_into().unwrap());
        if map.get(&key).map(|&(s, _)| s < sqnum).unwrap_or(true) {
            map.insert(key, (sqnum, peb));
        }
    }
    let map: HashMap<(u32, u32), u32> = map.into_iter().map(|(k, (_, peb))| (k, peb)).collect();
    let table = |copy: u32| -> Result<Vec<u8>> {
        let peb = *map.get(&(LAYOUT_VOLUME, copy)).ok_or_else(|| anyhow!("no volume table (copy {copy})"))?;
        let pages = (VTBL_SLOTS * VTBL_RECORD).div_ceil(SUPER) as u32;
        Ok((0..pages).flat_map(|p| get_super(img, peb, 1 + p)).collect())
    };
    let t = table(0)?;
    if t != table(1)? {
        bail!("the two copies of the volume table differ");
    }
    let mut volumes = Vec::new();
    for r in t.chunks(VTBL_RECORD).take(VTBL_SLOTS) {
        if be32(&r[168..]) != ubi_crc(&r[..168]) {
            bail!("volume table: a record's checksum is wrong");
        }
        let lebs = be32(&r[..4]);
        let len = u16::from_be_bytes([r[14], r[15]]) as usize;
        volumes.push((lebs > 0).then(|| (String::from_utf8_lossy(&r[16..16 + len.min(127)]).to_string(), lebs)));
    }
    while volumes.last() == Some(&None) {
        volumes.pop();
    }
    Ok(Ubi { volumes, map, image_seq: image_seq.unwrap_or(0), free })
}

impl Ubi {
    pub fn number(&self, name: &str) -> Option<u32> {
        self.volumes.iter().position(|v| v.as_ref().map(|(n, _)| n == name).unwrap_or(false)).map(|n| n as u32)
    }

    /// A volume's contents, whole: what is not mapped reads as ff.
    pub fn volume(&self, img: &Image, name: &str) -> Option<Vec<u8>> {
        let id = self.number(name)?;
        let lebs = self.volumes[id as usize].as_ref()?.1;
        let mut out = Vec::with_capacity(lebs as usize * LEB);
        for lnum in 0..lebs {
            match self.map.get(&(id, lnum)) {
                Some(&peb) => out.extend((1..PAGES).flat_map(|p| get_super(img, peb, p))),
                None => out.resize(out.len() + LEB, 0xff),
            }
        }
        Some(out)
    }
}

/// Puts new contents into a volume of the image's UBI device, as UBI itself would: its erase
/// blocks erased (their erase counters one up), and one taken for each logical erase block
/// that has something in it (`lebs[n]`, a multiple of UBI's page; empty: left unmapped), with
/// a VID header newer than any there is. Nothing is changed if anything is wrong.
pub fn rewrite_volume(img: &mut Image, name: &str, lebs: &[Vec<u8>]) -> Result<()> {
    let ubi = read_ubi(img)?;
    let id = ubi.number(name).ok_or_else(|| anyhow!("the flash chip has no volume \"{name}\""))?;
    let reserved = ubi.volumes[id as usize].as_ref().map(|v| v.1).unwrap_or(0);
    if lebs.len() > reserved as usize {
        bail!("{} erase blocks for the volume \"{name}\", which has {reserved}", lebs.len());
    }
    if lebs.iter().any(|l| l.len() > LEB || l.len() % SUPER != 0) {
        bail!("contents for the volume \"{name}\" that are not whole pages of an erase block");
    }
    let be32 = |b: &[u8]| u32::from_be_bytes(b.try_into().unwrap());
    let be64 = |b: &[u8]| u64::from_be_bytes(b.try_into().unwrap());
    // the erase blocks this volume has now, those that are free, and the newest sequence number
    let (mut mine, mut free, mut sqnum) = (Vec::new(), Vec::new(), 0u64);
    for peb in 0..ubi_pebs(img.chip) {
        let head = get_super(img, peb, 0);
        let ec = be64(&head[8..16]);
        if head[PAGE..].iter().all(|&b| b == 0xff) {
            free.push((peb, ec));
            continue;
        }
        let vid = &head[PAGE..PAGE + 64];
        sqnum = sqnum.max(be64(&vid[40..48]));
        if be32(&vid[8..12]) == id {
            mine.push((peb, ec));
        }
    }
    let needed = lebs.iter().filter(|l| !l.is_empty()).count();
    if needed > mine.len() + free.len() {
        bail!("the flash chip has no room left for the volume \"{name}\"");
    }
    let erase = |img: &mut Image, peb: u32, ec: u64| {
        for block in [UBI_FIRST + 2 * peb, UBI_FIRST + 2 * peb + 1] {
            let at = img.at(block, 0);
            img.raw[at..at + PAGES as usize * RAW].fill(0);
        }
        put_super(img, peb, 0, &ec_header_count(ubi.image_seq, ec + 1));
    };
    for &(peb, ec) in &mine {
        erase(img, peb, ec);
    }
    let free_was_erased = |img: &Image, peb: u32| -> bool {
        (0..PAGES).all(|p| get_super(img, peb, p)[if p == 0 { 64 } else { 0 }..].iter().all(|&b| b == 0xff))
    };
    // the volume's own erase blocks first, then free ones (UBI would pick by wear: all alike here)
    let mut pool = mine.into_iter().chain(free);
    for (lnum, data) in lebs.iter().enumerate().filter(|(_, l)| !l.is_empty()) {
        let (peb, ec) = pool.next().unwrap();
        if !free_was_erased(img, peb) {
            erase(img, peb, ec); // a free one that is not clean (a write cut short, say)
        }
        sqnum += 1;
        let mut vid = [0xffu8; PAGE];
        vid[..64].copy_from_slice(&vid_header(id, lnum as u32, sqnum));
        img.program(UBI_FIRST + 2 * peb + 1, 0, &vid, &[]);
        for (n, page) in data.chunks(SUPER).enumerate() {
            if page.iter().any(|&b| b != 0xff) {
                put_super(img, peb, 1 + n as u32, page);
            }
        }
    }
    Ok(())
}

/// The UBIFS in a volume of the image file.
pub fn read_ubifs(image: &Path, volume: &str) -> Result<crate::ubifs::Fs> {
    let img = Image::load(&GD5F2GM7, image)?;
    let ubi = read_ubi(&img)?;
    let data = ubi.volume(&img, volume).ok_or_else(|| anyhow!("the flash chip has no volume \"{volume}\""))?;
    crate::ubifs::Fs::read(data, LEB).with_context(|| format!("the volume \"{volume}\""))
}

/// Changes files in a UBIFS volume of an image: the whole file system read (with what its
/// journal holds), changed by `change`, and written anew into the volume - read back and
/// compared before the image is replaced. A volume that holds no file system yet gets a new
/// one. `say` hears what was done.
pub fn change_ubifs(image: &Path, volume: &str, change: &mut dyn FnMut(&mut crate::ubifs::Tree) -> Result<()>) -> Result<()> {
    use crate::ubifs::{self, Fs, Geometry, Tree};
    let mut img = Image::load(&GD5F2GM7, image)?;
    let ubi = read_ubi(&img)?;
    let data = ubi.volume(&img, volume).ok_or_else(|| anyhow!("the flash chip has no volume \"{volume}\""))?;
    let lebs = (data.len() / LEB) as u32;
    let (mut tree, geometry) = if ubifs::is_empty(&data) {
        (Tree::new(), Geometry::new(lebs, LEB as u32, SUPER as u32)?)
    } else {
        let fs = Fs::read(data, LEB).with_context(|| format!("the volume \"{volume}\""))?;
        (fs.to_tree()?, Geometry::of(&fs))
    };
    change(&mut tree)?;
    let new = ubifs::write(&tree, &geometry).with_context(|| format!("the volume \"{volume}\""))?;
    // what was made, read back as the printer will read it
    let mut whole = vec![0xffu8; new.len() * LEB];
    for (i, l) in new.iter().enumerate() {
        whole[i * LEB..i * LEB + l.len()].copy_from_slice(l);
    }
    let back = Fs::read(whole, LEB).and_then(|fs| fs.to_tree()).context("the new file system could not be read back")?;
    if !ubifs::same(&tree, &back) {
        bail!("the new file system did not read back as it was meant to be: nothing was changed");
    }
    rewrite_volume(&mut img, volume, &new)?;
    // into a file beside the image first, which then takes its place: never half an image
    let tmp = image.with_extension("img.new");
    img.save(&tmp)?;
    let back = read_ubi(&Image::load(&GD5F2GM7, &tmp)?);
    if let Err(e) = back {
        let _ = std::fs::remove_file(&tmp);
        return Err(e.context("the image could not be read back"));
    }
    std::fs::rename(&tmp, image).with_context(|| format!("replacing {}", image.display()))?;
    Ok(())
}

// ---- Allwinner's partition table, in the volume "mbr"

const MBR_COPY: usize = 16 * 1024;
const MBR_COPIES: usize = 4;

/// The table U-Boot reads from the volume `mbr`: four copies of 16 KiB. `parts`: the volumes
/// after `mbr` itself, in the order of their numbers, with their erase blocks. The addresses
/// are sectors of a made-up disk on which the volumes follow one another, `mbr` (one erase
/// block) first; U-Boot only takes names, order and lengths from it.
pub fn mbr(parts: &[(&str, u32)]) -> Result<Vec<u8>> {
    if parts.is_empty() || parts.len() > 120 || parts.iter().any(|(n, _)| n.is_empty() || n.len() > 15) {
        bail!("a partition table of 1 to 120 names of up to 15 characters");
    }
    let mut out = Vec::with_capacity(MBR_COPY * MBR_COPIES);
    for index in 0..MBR_COPIES as u32 {
        let mut m = vec![0u8; MBR_COPY];
        m[4..8].copy_from_slice(&0x200u32.to_le_bytes());
        m[8..16].copy_from_slice(b"softw411");
        m[16..20].copy_from_slice(&(MBR_COPIES as u32).to_le_bytes());
        m[20..24].copy_from_slice(&index.to_le_bytes());
        m[24..28].copy_from_slice(&(parts.len() as u32).to_le_bytes());
        let mut at = LEB_SECTORS;
        for (n, (name, lebs)) in parts.iter().enumerate() {
            let e = &mut m[32 + n * 128..32 + (n + 1) * 128];
            e[4..8].copy_from_slice(&at.to_le_bytes());
            e[12..16].copy_from_slice(&(lebs * LEB_SECTORS).to_le_bytes());
            e[16..20].copy_from_slice(b"DISK");
            e[32..32 + name.len()].copy_from_slice(name.as_bytes());
            at += lebs * LEB_SECTORS;
        }
        let crc = crc32(&m[4..]);
        m[..4].copy_from_slice(&crc.to_le_bytes());
        out.extend(m);
    }
    Ok(out)
}

/// (name, first sector, sectors) of each entry, as U-Boot checks and reads the first copy.
pub fn read_mbr(data: &[u8]) -> Result<Vec<(String, u32, u32)>> {
    let le32 = |at: usize| u32::from_le_bytes(data[at..at + 4].try_into().unwrap());
    if data.len() < MBR_COPY || &data[8..16] != b"softw411" {
        bail!("no partition table of Allwinner's");
    }
    if le32(0) != crc32(&data[4..MBR_COPY]) {
        bail!("the partition table's checksum is wrong");
    }
    let count = le32(24) as usize;
    if count == 0 || count > 120 {
        bail!("a partition table of {count} entries");
    }
    Ok((0..count)
        .map(|n| {
            let e = 32 + n * 128;
            let name = &data[e + 32..e + 48];
            let len = name.iter().position(|&b| b == 0).unwrap_or(16);
            (String::from_utf8_lossy(&name[..len]).to_string(), le32(e + 4), le32(e + 12))
        })
        .collect())
}

// ---- a whole image from an update

/// U-Boot's environment for a start from NAND. The factory's is not in an update: this is
/// the usual one of Allwinner's Tina for UBI on NAND, with what the K3's U-Boot needs:
/// - `bootcmd` exactly so: U-Boot itself puts "setargs_nand_ubi" where it says "setargs_nand";
/// - `nand_root` must begin with /dev/ubiblock (U-Boot compares it unchecked, then writes the
///   root volume's real number into it); `root_partition` names that volume;
/// - `ubi.mtd` and `ubi.block` are the kernel's parameters and come from nowhere else.
const NAND_ARGS: &str = "setenv bootargs ubi.mtd=${mtd_name} ubi.block=0,${root_partition} earlycon=${earlycon} initcall_debug=${initcall_debug} console=${console} loglevel=${loglevel} root=${nand_root} rootfstype=${rootfstype} init=${init} partitions=${partitions} cma=${cma} snum=${snum} wifi_mac=${wifi_mac} gpt=1";
const ENV: [(&str, &str); 16] = [
    ("earlycon", "uart8250,mmio32,0x02500000"),
    ("initcall_debug", "0"),
    ("console", "ttyS0,115200"),
    ("init", "/init"),
    ("loglevel", "8"),
    ("cma", "16M"),
    ("bootdelay", "0"),
    ("mtd_name", "sys"),
    ("rootfstype", "squashfs"),
    ("boot_partition", "boot"),
    ("root_partition", "rootfs"),
    ("nand_root", "/dev/ubiblock0_4"),
    ("setargs_nand", NAND_ARGS),
    ("setargs_nand_ubi", NAND_ARGS),
    ("boot_normal", "sunxi_flash read 45000000 ${boot_partition};bootm 45000000"),
    ("bootcmd", "run setargs_nand boot_normal"),
];

pub fn environment(id: &allwinner::Identity, version: Option<&str>, board: &str, layout: &Layout) -> Vec<(String, String)> {
    let mut env: Vec<(String, String)> = ENV.iter().map(|(k, v)| (k.to_string(), v.to_string())).collect();
    for (k, v) in &layout.env {
        match env.iter_mut().find(|(n, _)| n == k) {
            Some(e) => e.1 = v.clone(),
            None => env.push((k.clone(), v.clone())),
        }
    }
    env.push(("snum".into(), id.serial.clone()));
    env.push(("wifi_mac".into(), id.mac.as_bytes().chunks(2).map(|c| String::from_utf8_lossy(c).to_string()).collect::<Vec<_>>().join(":")));
    if let Some(v) = version {
        env.push(("version".into(), v.to_string()));
    }
    if !board.is_empty() {
        env.push(("board".into(), board.to_string()));
    }
    env
}

/// What differs between the boards that start from NAND (boards.json "nand"; the K3's are
/// the defaults): the UBIFS volume that takes what is left of the chip, the values of U-Boot's
/// environment that are the board's own, and whether the SD card is given blank (the firmware
/// partitions and formats it) or as one ext4 file system.
pub struct Layout {
    pub rest: String,
    pub env: Vec<(String, String)>,
    pub blank_card: bool,
}

impl Default for Layout {
    fn default() -> Layout {
        Layout { rest: "UDISK".into(), env: Vec::new(), blank_card: false }
    }
}

impl Layout {
    /// From a board's "nand": {"rest": VOLUME, "env": {NAME: VALUE, ...}, "card": "blank"}.
    pub fn of(v: &serde_json::Value) -> Layout {
        let mut l = Layout::default();
        if let Some(r) = v["rest"].as_str().filter(|r| !r.is_empty()) {
            l.rest = r.to_string();
        }
        l.env = v["env"].as_object().into_iter().flatten().filter_map(|(k, v)| Some((k.clone(), v.as_str()?.to_string()))).collect();
        l.blank_card = v["card"] == "blank";
        l
    }
}

/// The volumes after `mbr` and their erase blocks on this chip, for these members of an
/// update: (name, erase blocks, the member it holds). The factory's list is not known; the
/// names are those the firmware uses, the system volumes sized for the update with some room,
/// the overlay 64 erase blocks, the user's data (`rest`: UDISK on the K3, user_data on the
/// SPARKX i8's own board) what is left.
pub fn volumes<'a>(chip: &Chip, kernel: usize, rootfs: usize, recovery: usize, rest: &'a str) -> Result<Vec<(&'a str, u32, Option<&'static str>)>> {
    let room = |bytes: usize, least: u32, spare: u32| (bytes.div_ceil(LEB) as u32 + spare).max(least);
    let mut v = vec![("env", 1, None), ("env-redund", 1, None), ("boot", room(kernel, 40, 8), Some("kernel")),
                     ("rootfs", room(rootfs, 0, 38), Some("rootfs")), ("recovery", room(recovery, 48, 8), Some("recovery")),
                     ("rootfs_data", 64, None)];
    let used: u32 = 1 + v.iter().map(|p| p.1).sum::<u32>();
    let usable = ubi_usable_lebs(chip);
    if used + 64 > usable {
        bail!("the update does not fit a {} ({} of {} erase blocks before the user's data)", chip.name, used, usable);
    }
    v.push((rest, usable - used, None));
    Ok(v)
}

/// The kernel's boot image with the UART at `node` of its device tree switched on (`fdt`), its
/// pins left to whatever else the tree gives them to.
fn uart_on(kernel: &[u8], node: &str, say: &dyn Fn(&str)) -> Result<Vec<u8>> {
    let mut k = kernel.to_vec();
    let trees: Vec<(usize, usize)> = crate::fdt::find(&k).into_iter().filter(|&(at, len)| crate::fdt::has_node(&k[at..at + len], node)).collect();
    if trees.is_empty() {
        bail!("the kernel's boot image has no device tree with {node}: no adb on a spare UART for this firmware");
    }
    for &(at, len) in &trees {
        crate::fdt::switch_on(&mut k[at..at + len], node, &["pinctrl-names", "pinctrl-0", "pinctrl-1"])?;
    }
    say(&format!("the kernel's device tree: {node} switched on (the spare UART adb is given), in this printer's copy only"));
    Ok(k)
}

/// A new NAND image from the update: the boot package, the identity, and a UBI device with
/// the environment, the kernel, the system and the recovery system; the two UBIFS volumes
/// empty, for the firmware to format.
pub fn new_image(image: &Path, update: &Path, o: &allwinner::Options, layout: &Layout, say: &dyn Fn(&str)) -> Result<allwinner::Identity> {
    let data = std::fs::read(update).with_context(|| format!("reading {}", update.display()))?;
    let files = allwinner::cpio(&data);
    for need in ["kernel", "rootfs", "uboot"] {
        if !files.contains_key(need) {
            bail!("{}: no \"{need}\" in it - not a firmware update of this kind", update.display());
        }
    }
    // adb on a UART the printer's device tree has off: switched on in this printer's copy of the
    // kernel's boot image, whose tree is the one the kernel gets (not the boot package's)
    let mut files = files;
    let kernel = match &o.adb_uart_node {
        Some(node) => Some(uart_on(files["kernel"], node, say)?),
        None => None,
    };
    if let Some(k) = &kernel {
        files.insert("kernel".to_string(), k);
    }
    let chip = &GD5F2GM7;
    let recovery: &[u8] = files.get("recovery").copied().unwrap_or(&[]);
    let board_layout = layout;
    let layout = volumes(chip, files["kernel"].len(), files["rootfs"].len(), recovery.len(), &board_layout.rest)?;
    let id = allwinner::made_up_identity();
    let mut img = Image::new(chip);
    say(&format!("writing {} MiB to a new NAND image ({}, {} MiB)", (files["kernel"].len() + files["rootfs"].len() + recovery.len() + 2 * files["uboot"].len()) >> 20,
                 chip.name, (chip.blocks as usize * PAGES as usize * PAGE) >> 20));
    write_boot_package(&mut img, files["uboot"])?;
    write_secure_storage(&mut img, &allwinner::secure_items(&[("sn", &id.serial), ("wifi_mac", &id.mac), ("model", &o.model), ("board", &o.board)]))?;
    let version = files.get("sw-description").and_then(|d| allwinner::update_version(&String::from_utf8_lossy(d)));
    let env = allwinner::environment(&environment(&id, version.as_deref(), &o.board, board_layout), true);
    let table = mbr(&layout.iter().map(|&(name, lebs, _)| (name, lebs)).collect::<Vec<_>>())?;
    let mut vols = vec![Volume { name: "mbr", lebs: 1, data: &table }];
    for &(name, lebs, member) in &layout {
        let data: &[u8] = match (name, member) {
            ("env" | "env-redund", _) => &env,
            (_, Some("recovery")) => recovery,
            (_, Some(m)) => files[m],
            _ => &[],
        };
        vols.push(Volume { name, lebs, data });
    }
    let seq = u32::from_le_bytes(crate::ext4::random16()[..4].try_into().unwrap()) | 1;
    write_ubi(&mut img, &vols, seq)?;
    img.save(image)?;
    say(&format!("identity: model {}, board {}, a made-up serial number and MAC address", o.model, o.board));
    for (n, v) in vols.iter().enumerate() {
        say(&format!("{:2} {:<12} {:6.1} MiB{}", n, v.name, (v.lebs as usize * LEB) as f64 / (1 << 20) as f64, if v.data.is_empty() { "  (empty)" } else { "" }));
    }
    Ok(id)
}

/// The SD card such a printer has beside its flash chip: ext4 on the whole card, as the
/// firmware expects it at /dev/mmcblk0 (it formats a card that is anything else). 8 GiB: a
/// power of two, which the emulator's card must be, and not the size (about 30 GB) of the
/// factory's card, whose file system the firmware remakes unless it has a size of its choosing.
pub const CARD_BYTES: u64 = 8 << 30;

pub fn new_card(path: &Path, blank: bool) -> Result<()> {
    let mut f = std::fs::OpenOptions::new().read(true).write(true).create(true).truncate(true).open(path)?;
    crate::disk::make_sparse(&f);
    f.set_len(CARD_BYTES)?;
    if !blank {
        // (blank: the SPARKX i8's own board, whose firmware makes a partition table, an exFAT
        // partition and an ext4 one on a card that has not those two - etc/init.d/tf_fdisk)
        crate::ext4::make(&mut f, 0, CARD_BYTES, "SDCARD")?;
    }
    f.sync_all()?;
    Ok(())
}

/// What the development services' USB stick runs (the firmware's /usr/bin/udisk_auto_exec.sh
/// runs /mnt/exUDISK/.test/auto_exec.sh with /bin/sh whenever a stick with one is mounted):
/// the network adapter's address - nothing in the firmware gives usb0 one; 10.0.2.15 is what
/// QEMU's own network expects - and the adb daemon, from a copy off the stick.
const AUTO_EXEC: &str = "#!/bin/sh
# scribbler: development services (chosen when the printer was made). The printer's firmware
# runs this file from a USB stick by itself (udisk_auto_exec.sh); nothing on the printer is changed.
# The daemon (nocry-adbd) listens where it is told; android-tools' adbd of older sticks ignores it.
cp /mnt/exUDISK/.test/nocry-adbd /tmp/nocry-adbd && chmod 755 /tmp/nocry-adbd || exit 1
(while ! ifconfig usb0 >/dev/null 2>&1; do sleep 1; done
 ifconfig usb0 10.0.2.15 netmask 255.255.255.0 up; route add default gw 10.0.2.2) &
killall nocry-adbd 2>/dev/null
cd /
while true; do /tmp/nocry-adbd --tcp 0.0.0.0:5555; sleep 1; done
";

/// bytes of the development services' USB stick
const STICK_BYTES: u64 = 64 << 20;

/// Development access by a door the firmware has (the K3's version 4.0.3.3.17), for a printer
/// made with adb_via=stick: a USB stick (ext4 on the whole of it) with .test/auto_exec.sh,
/// which the firmware runs when the stick is mounted. `stick`: the image to make; the
/// emulator plugs it in beside the network adapter.
/// (The firmware's other door, /mnt/SDCARD/overlay/enable.txt with an overlay.img laid over
/// /etc and /usr, was tried first and does mount - "[virtual_overlay] mount /etc success" at
/// 30 s - but its start-up scripts are run side by side, the adbd one at 12 s, long before:
/// a start-up script put there in another's place is never run.)
fn development_stick(stick: &Path, o: &allwinner::Options, say: &dyn Fn(&str)) -> Result<()> {
    if !o.without.is_empty() {
        bail!("start-up links can be switched off only by the overlay (adb_via=overlay), not from a USB stick");
    }
    let Some(adbd) = &o.adb else { return Ok(()) };
    if !adbd.is_file() {
        bail!("{}: the adb daemon to put on the printer was not found (tools/hi/build-adbd.sh builds one)", adbd.display());
    }
    let mut f = std::fs::OpenOptions::new().read(true).write(true).create(true).truncate(true).open(stick)?;
    crate::disk::make_sparse(&f);
    f.set_len(STICK_BYTES)?;
    crate::ext4::make(&mut f, 0, STICK_BYTES, "scribbler-dev")?;
    f.sync_all()?;
    drop(f);
    let fs = crate::disk::Fs { image: stick, offset: 0 };
    if !fs.usable() {
        bail!("the development services need debugfs (from e2fsprogs) to be put on their USB stick, and it was not found");
    }
    let script = stick.with_extension("script.tmp");
    let auto_exec = allwinner::with_tty(AUTO_EXEC, o.adb_uart, o.adb_keep);
    std::fs::write(&script, &auto_exec)?;
    let made = (|| -> Result<()> {
        fs.mkdirs("/.test")?;
        fs.write("/.test/auto_exec.sh", &script)?;
        fs.write("/.test/nocry-adbd", adbd)?;
        fs.script(&["sif /.test/auto_exec.sh mode 0100755".to_string(), "sif /.test/nocry-adbd mode 0100755".to_string()])?;
        if fs.read("/.test/auto_exec.sh") != auto_exec.as_bytes() {
            bail!("could not put the development services on their USB stick");
        }
        Ok(())
    })();
    let _ = std::fs::remove_file(&script);
    made?;
    say(&format!("adb: a USB stick with the adb daemon, which the printer's firmware starts from it by itself, on port 5555 of its USB network adapter{}", allwinner::said_tty(o.adb_uart)));
    Ok(())
}

/// How a NAND printer's development services reach it: "overlay" - into its UBIFS overlay,
/// the eMMC printers' way (the default) - or "stick", the firmware's USB-stick door.
pub const ADB_VIA: [&str; 2] = ["overlay", "stick"];

/// Development services for a printer that starts from NAND, made from `image` (never
/// started): adb (its kernel gets the device tree from the boot image, so no shell on a spare
/// UART), and start-up links switched off. `via`: one of ADB_VIA; `stick`: the image of the
/// USB stick for "stick".
pub fn development(image: &Path, stick: Option<&Path>, via: &str, o: &allwinner::Options, say: &dyn Fn(&str)) -> Result<()> {
    if o.shell {
        bail!("this printer has no spare serial port that reaches its system: no shell (adb is there)");
    }
    match via {
        "stick" => development_stick(stick.ok_or_else(|| anyhow!("this board has no USB-stick door"))?, o, say),
        "overlay" => development_overlay(image, o, say),
        _ => bail!("adb_via: one of {}", ADB_VIA.join(", ")),
    }
}

/// The services into the overlay volume (rootfs_data), as the eMMC printers get them into
/// theirs (`allwinner::development`): the volume is given a UBIFS of this program's making
/// with upper/ (laid over the system) and work/ for overlayfs, and .fs_state saying it is
/// ready - else OpenWrt's mount_root takes a new overlay for unfinished and empties it. The
/// firmware formats only a volume that holds no UBIFS (lib/preinit/79_format_partition), so
/// it keeps this one.
fn development_overlay(image: &Path, o: &allwinner::Options, say: &dyn Fn(&str)) -> Result<()> {
    let adbd = match &o.adb {
        Some(a) => Some(std::fs::read(a).with_context(|| format!("{}: the adb daemon to put on the printer was not found (tools/hi/build-adbd.sh builds one)", a.display()))?),
        None => None,
    };
    for n in &o.without {
        if n.is_empty() || !n.chars().all(|c| c.is_ascii_alphanumeric() || "_.-".contains(c)) {
            bail!("\"{n}\" is not the name of a start-up link (S99app, S55klipper ...)");
        }
    }
    change_ubifs(image, OVERLAY, &mut |t| {
        if t.lookup("/.fs_state").is_none() {
            t.symlink("/.fs_state", "2")?;
        }
        t.mkdirs("/upper/etc/rc.d", 0o755)?;
        t.mkdirs("/work", 0o755)?;
        if let Some(adbd) = &adbd {
            t.write_file("/upper/usr/bin/nocry-adbd", adbd, 0o755)?;
            t.write_file("/upper/etc/init.d/adbd", allwinner::with_tty(allwinner::ADB_SERVICE, o.adb_uart, o.adb_keep).as_bytes(), 0o755)?;
            t.symlink("/upper/etc/rc.d/S80adbd", "../init.d/adbd")?;
        }
        // switched off as deleting the links on the printer would: a mark (a character device
        // 0, 0) that hides the link of the system below
        for n in &o.without {
            t.mknod(&format!("/upper/etc/rc.d/{n}"), crate::ubifs::S_IFCHR, 0, 0, 0)?;
        }
        Ok(())
    })?;
    if adbd.is_some() {
        say(&format!("adb: a service in the printer's overlay runs adb on port 5555 of its USB network adapter{}", allwinner::said_tty(o.adb_uart)));
    }
    if !o.without.is_empty() {
        say(&format!("without the start-up links: {}", o.without.join(" ")));
    }
    Ok(())
}

/// The volume that is laid over the system.
pub const OVERLAY: &str = "rootfs_data";

/// A UBIFS volume of a NAND image, read once, for what the launcher reads of a printer's
/// files (`disk::Files`).
pub struct UbifsVolume {
    fs: crate::ubifs::Fs,
}

impl UbifsVolume {
    /// None: no such volume, or no file system in it yet (a printer never started).
    pub fn open(image: &Path, volume: &str) -> Option<UbifsVolume> {
        read_ubifs(image, volume).ok().map(|fs| UbifsVolume { fs })
    }
}

impl crate::disk::Files for UbifsVolume {
    fn list(&self, dir: &str) -> Vec<crate::disk::Entry> {
        let Ok(entries) = self.fs.list(dir) else { return Vec::new() };
        entries.into_iter().map(|e| {
            let bytes = if e.is_dir() || e.is_link() { 0 } else { self.fs.inode(e.inum).map(|i| i.size).unwrap_or(0) };
            crate::disk::Entry { name: String::from_utf8_lossy(&e.name).to_string(), dir: e.is_dir(), bytes, link: e.is_link() }
        }).collect()
    }

    fn read(&self, path: &str) -> Vec<u8> {
        self.fs.read_file(path).unwrap_or_default()
    }

    fn read_following(&self, path: &str) -> Vec<u8> {
        let mut at = path.to_string();
        for _ in 0..8 {
            let Ok(target) = self.fs.read_link(&at) else { return self.read(&at) };
            at = if target.starts_with('/') {
                target
            } else {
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
}

/// Files put into a UBIFS volume of an image (each in place of one of that name, its
/// directories made): (path, contents, mode).
pub fn write_files(image: &Path, volume: &str, files: &[(String, Vec<u8>, u32)]) -> Result<()> {
    change_ubifs(image, volume, &mut |t| {
        for (path, data, mode) in files {
            t.write_file(path, data, *mode)?;
        }
        Ok(())
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn the_sticks_adb_says_where_to_listen() {
        // nocry-adbd listens nowhere unless told; android-tools' adbd of older sticks ignores the option
        assert!(AUTO_EXEC.contains("\nwhile true; do /tmp/nocry-adbd --tcp 0.0.0.0:5555; sleep 1; done\n"));
    }

    #[test]
    fn checksums_and_headers() {
        // linux-mtd's value for an unused record of the volume table
        assert_eq!(u32::from_be_bytes(vtbl_record(None)[168..].try_into().unwrap()), 0xf116_c36b);
        // CRC-32 of "123456789" is cbf43926; UBI's is that inverted
        assert_eq!(ubi_crc(b"123456789"), !0xcbf4_3926);
        let ec = ec_header(7);
        assert_eq!(&ec[..8], b"UBI#\x01\0\0\0");
        assert_eq!(&ec[8..28], [0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 8, 0, 0, 0, 16, 0, 0, 0, 0, 7]);
        assert_eq!(u32::from_be_bytes(ec[60..].try_into().unwrap()), ubi_crc(&ec[..60]));
        let vid = vid_header(4, 521, 9);
        assert_eq!(&vid[..16], b"UBI!\x01\x01\0\0\0\0\0\x04\0\0\x02\x09");
        assert_eq!(vid[47], 9);
        assert_eq!(vid_header(LAYOUT_VOLUME, 1, 0)[7], 5);
        let r = vtbl_record(Some(("rootfs", 560)));
        assert_eq!(&r[..24], b"\0\0\x02\x30\0\0\0\x01\0\0\0\0\x01\0\0\x06rootfs\0\0");
        assert_eq!((PEB, LEB, LEB_SECTORS), (262144, 258048, 504));
    }

    #[test]
    fn flash_pages() {
        let mut img = Image::new(&GD5F2GM7);
        assert_eq!(img.bytes(), 276_824_064);
        assert!(img.data(2047, 63).iter().all(|&b| b == 0xff)); // erased
        img.program(40, 3, &[0x12, 0x34], &[0xff, 0xaa]);
        assert_eq!(&img.data(40, 3)[..3], [0x12, 0x34, 0xff]);
        assert_eq!(&img.spare(40, 3)[..3], [0xff, 0xaa, 0xff]);
        img.program(40, 3, &[0xf0], &[]); // bits only go to 0
        assert_eq!(img.data(40, 3)[0], 0x10);
        // as the file has it: at page * 2112, inverted
        let at = (40 * 64 + 3) * RAW;
        assert_eq!(&img.raw[at..at + 2], [0xef, 0xcb]);
        assert_eq!(img.raw[at + PAGE + 1], 0x55);
        let path = std::env::temp_dir().join(format!("scribbler-nand-test-{}.img", std::process::id()));
        img.save(&path).unwrap();
        let back = Image::load(&GD5F2GM7, &path).unwrap();
        let _ = std::fs::remove_file(&path);
        assert!(back.raw == img.raw);
    }

    #[test]
    fn raw_areas() {
        let mut img = Image::new(&GD5F2GM7);
        // a boot package of 10 blocks, as the K3's: two copies, at blocks 8 and 18
        let package: Vec<u8> = (0..1_310_720u32).map(|i| (i * 7 + i / 2048) as u8).collect();
        assert_eq!(write_boot_package(&mut img, &package).unwrap(), 2);
        for first in [8, 18] {
            assert_eq!(img.data(first, 0), &package[..2048]);
            assert_eq!(img.data(first + 9, 63), &package[package.len() - 2048..]);
            assert!(img.spare(first, 0).iter().all(|&b| b == 0xff));
        }
        assert!(img.data(7, 63).iter().all(|&b| b == 0xff) && img.data(28, 0).iter().all(|&b| b == 0xff));

        let items = allwinner::secure_items(&[("sn", "0123456789ABCD"), ("wifi_mac", "d03110aabbcc"), ("model", "F039"), ("board", "CR0CUF039C13")]);
        write_secure_storage(&mut img, &items).unwrap();
        for block in [32, 33] {
            // item 3 (the model) in pages 6 and 7; spare: ff, aa 5c, the sum of the page
            assert_eq!(img.data(block, 6), &items[3][..2048]);
            assert_eq!(img.data(block, 7), &items[3][2048..]);
            let sum: u32 = items[3][..2048].iter().map(|&b| b as u32).sum();
            let s = img.spare(block, 6);
            assert_eq!(&s[..3], [0xff, 0xaa, 0x5c]);
            assert_eq!(u32::from_le_bytes(s[3..7].try_into().unwrap()), sum);
            assert!(s[7..].iter().all(|&b| b == 0xff));
            assert!(img.spare(block, 10).iter().all(|&b| b == 0xff)); // beyond the five items
        }
        assert!(img.data(34, 0).iter().all(|&b| b == 0xff));
        assert_eq!(read_secure_storage(&img), items);
        // one copy damaged: the reader, like the drivers, no longer takes the two as alike
        img.program(33, 6, &[0], &[]);
        assert_eq!(read_secure_storage(&img).len(), 3);
    }

    #[test]
    fn partition_table() {
        let layout = volumes(&GD5F2GM7, 5_240_832, 134_479_872, 9_310_208, "UDISK").unwrap();
        assert_eq!(layout.iter().map(|v| (v.0, v.1)).collect::<Vec<_>>(),
                   [("env", 1), ("env-redund", 1), ("boot", 40), ("rootfs", 560), ("recovery", 48), ("rootfs_data", 64), ("UDISK", 245)]);
        assert_eq!(ubi_pebs(&GD5F2GM7), 1004);
        assert_eq!(1 + layout.iter().map(|v| v.1).sum::<u32>(), 960);
        let m = mbr(&layout.iter().map(|v| (v.0, v.1)).collect::<Vec<_>>()).unwrap();
        assert_eq!(m.len(), 65536);
        assert_eq!(&m[8..16], b"softw411");
        assert_eq!(m[16384 + 20], 1); // the second copy says so
        assert_eq!(u32::from_le_bytes(m[..4].try_into().unwrap()), crc32(&m[4..16384]));
        let parts = read_mbr(&m).unwrap();
        // sectors of a disk on which the volumes follow one another (the study's numbers, but for the last's length)
        assert_eq!(parts, [("env".to_string(), 504, 504), ("env-redund".to_string(), 1008, 504), ("boot".to_string(), 1512, 20160),
                           ("rootfs".to_string(), 21672, 282240), ("recovery".to_string(), 303912, 24192),
                           ("rootfs_data".to_string(), 328104, 32256), ("UDISK".to_string(), 360360, 123480)]);
        assert!(read_mbr(&m[..100]).is_err());
        let mut bad = m.clone();
        bad[40] ^= 1;
        assert!(read_mbr(&bad).is_err());
        assert!(volumes(&GD5F2GM7, 5 << 20, 240 << 20, 9 << 20, "UDISK").is_err()); // a system too large for the chip
        // the SPARKX i8's own board (its update 2.0.1.5.1): the user's data in user_data, no UDISK volume
        let i8 = volumes(&GD5F2GM7, 7_094_272, 124_649_472, 10_700_800, "user_data").unwrap();
        assert_eq!(i8.iter().map(|v| (v.0, v.1)).collect::<Vec<_>>(),
                   [("env", 1), ("env-redund", 1), ("boot", 40), ("rootfs", 522), ("recovery", 50), ("rootfs_data", 64), ("user_data", 281)]);
    }

    #[test]
    fn ubi_device() {
        let mut img = Image::new(&GD5F2GM7);
        // a volume of two and a bit erase blocks, one of less than a page, an empty one
        let big: Vec<u8> = (0..2 * LEB as u32 + 5000).map(|i| (i ^ (i >> 8) ^ (i >> 16)) as u8).collect();
        let vols = [Volume { name: "mbr", lebs: 1, data: b"table" }, Volume { name: "boot", lebs: 5, data: &big },
                    Volume { name: "UDISK", lebs: 100, data: &[] }];
        write_ubi(&mut img, &vols, 0x1234_5679).unwrap();
        // where the pairing puts things: erase block n is blocks 40 + 2n and 41 + 2n
        assert_eq!(&img.data(40, 0)[..4], b"UBI#"); // EC header: first block, page 0
        assert_eq!(&img.data(41, 0)[..4], b"UBI!"); // VID header: second block, page 0
        assert!(img.data(40, 0)[64..].iter().all(|&b| b == 0xff));
        assert_eq!(&img.data(2046, 0)[..4], b"UBI#"); // the last erase block: a header and nothing else
        assert!(img.data(2047, 0).iter().all(|&b| b == 0xff));
        // "boot" follows the table's two copies and mbr's one: erase blocks 3, 4, 5
        let (b, second) = (40 + 2 * 3, 40 + 2 * 4);
        assert_eq!(img.data(b + 1, 0)[8..16], [0, 0, 0, 1, 0, 0, 0, 0]); // volume 1, logical block 0
        assert_eq!(img.data(b, 1), &big[..2048]);
        assert_eq!(img.data(b + 1, 1), &big[2048..4096]);
        assert_eq!(img.data(b, 2), &big[4096..6144]);
        assert_eq!(img.data(second + 1, 63), &big[2 * LEB - 2048..2 * LEB]);
        // the last, partial page: zero-filled to its end; nothing after it
        assert_eq!(&img.data(second + 2, 2)[..5000 - 4096], &big[2 * LEB + 4096..]);
        assert!(img.data(second + 2, 2)[5000 - 4096..].iter().all(|&b| b == 0));
        assert!(img.data(second + 3, 2).iter().all(|&b| b == 0));
        assert!(img.data(second + 2, 3).iter().all(|&b| b == 0xff));
        assert!(img.spare(b, 1).iter().all(|&b| b == 0xff));

        let ubi = read_ubi(&img).unwrap();
        assert_eq!(ubi.image_seq, 0x1234_5679);
        assert_eq!(ubi.volumes, [Some(("mbr".to_string(), 1)), Some(("boot".to_string(), 5)), Some(("UDISK".to_string(), 100))]);
        assert_eq!(ubi.free, 1004 - 2 - 1 - 3);
        let back = ubi.volume(&img, "boot").unwrap();
        assert_eq!(back.len(), 5 * LEB);
        assert_eq!(&back[..big.len()], &big[..]);
        assert!(back[3 * LEB..].iter().all(|&b| b == 0xff));
        assert!(ubi.volume(&img, "mbr").unwrap().starts_with(b"table\0"));
        assert!(ubi.volume(&img, "UDISK").unwrap().iter().all(|&b| b == 0xff));
        assert!(ubi.volume(&img, "nothing").is_none());
        // a damaged header is found
        img.program(40 + 2 * 500, 0, &[0], &[]);
        assert!(read_ubi(&img).is_err());
        // more than the chip holds is refused
        let mut img = Image::new(&GD5F2GM7);
        assert!(write_ubi(&mut img, &[Volume { name: "a", lebs: 961, data: &[] }], 1).is_err());
        assert!(write_ubi(&mut img, &[Volume { name: "a", lebs: 1, data: &big }], 1).is_err());
    }

    #[test]
    fn a_boards_own_layout() {
        let l = Layout::of(&serde_json::json!({"rest": "user_data", "card": "blank",
                                               "env": {"console": "ttyS3,115200", "earlycon": "uart8250,mmio32,0x02500c00"}}));
        assert_eq!((l.rest.as_str(), l.blank_card), ("user_data", true));
        let id = allwinner::Identity { serial: "0123456789ABCD".into(), mac: "d03110aabbcc".into() };
        let env = environment(&id, None, "CR3SUF030C10", &l);
        let get = |k: &str| env.iter().filter(|(n, _)| n == k).map(|(_, v)| v.as_str()).collect::<Vec<_>>();
        assert_eq!(get("console"), ["ttyS3,115200"]);
        assert_eq!(get("earlycon"), ["uart8250,mmio32,0x02500c00"]);
        assert_eq!(get("bootcmd"), ["run setargs_nand boot_normal"]);
        // the K3's: as before
        let k3 = Layout::of(&serde_json::Value::Null);
        assert_eq!((k3.rest.as_str(), k3.blank_card, k3.env.len()), ("UDISK", false, 0));
        assert_eq!(environment(&id, None, "", &k3).iter().find(|(n, _)| n == "console").unwrap().1, "ttyS0,115200");
    }

    #[test]
    fn whole_image_from_an_update() {
        let kernel: Vec<u8> = (0..700_000u32).map(|i| (i % 251) as u8).collect();
        let rootfs: Vec<u8> = (0..3_000_000u32).map(|i| (i % 241) as u8).collect();
        let recovery = b"ANDROID!recovery".to_vec();
        let mut uboot = b"sunxi-package".to_vec();
        uboot.resize(1_310_720, 0x5a);
        let desc = b"software =\n{\n    version = \"4.0.3.3.17\";\n}";
        let a = allwinner::tests::update(&[("sw-description", desc), ("kernel", &kernel), ("rootfs", &rootfs), ("recovery", &recovery), ("uboot", &uboot)]);
        let dir = std::env::temp_dir();
        let (update, image) = (dir.join(format!("scribbler-nand-test-{}.swu", std::process::id())), dir.join(format!("scribbler-nand-test-{}-whole.img", std::process::id())));
        std::fs::write(&update, a).unwrap();
        let o = allwinner::Options { model: "F039".into(), board: "CR0CUF039C13".into(), ..Default::default() };
        let id = new_image(&image, &update, &o, &Layout::default(), &|_| {}).unwrap();
        let img = Image::load(&GD5F2GM7, &image).unwrap();
        let _ = (std::fs::remove_file(&update), std::fs::remove_file(&image));

        assert_eq!(&img.data(8, 0)[..13], b"sunxi-package");
        assert_eq!(&img.data(18, 0)[..13], b"sunxi-package");
        let items = read_secure_storage(&img);
        assert_eq!(items.len(), 5);
        assert!(items[0].starts_with(b"sn:3176\0wifi_mac:3176\0model:3176\0board:3176\0\0"));
        assert_eq!(&items[3][100..104], b"F039");
        let ubi = read_ubi(&img).unwrap();
        let names: Vec<&str> = ubi.volumes.iter().map(|v| v.as_ref().unwrap().0.as_str()).collect();
        assert_eq!(names, ["mbr", "env", "env-redund", "boot", "rootfs", "recovery", "rootfs_data", "UDISK"]);
        assert_eq!(ubi.number("rootfs"), Some(4)); // nand_root=/dev/ubiblock0_4
        // U-Boot's table names the volumes after mbr, in their order, with their lengths
        let table = read_mbr(&ubi.volume(&img, "mbr").unwrap()).unwrap();
        for (n, (name, _, sectors)) in table.iter().enumerate() {
            assert_eq!(ubi.volumes[n + 1].as_ref().unwrap(), &(name.clone(), sectors / LEB_SECTORS));
        }
        assert_eq!(table[0].1, LEB_SECTORS);
        assert!(ubi.volume(&img, "boot").unwrap().starts_with(&kernel));
        assert!(ubi.volume(&img, "rootfs").unwrap().starts_with(&rootfs));
        assert!(ubi.volume(&img, "recovery").unwrap().starts_with(b"ANDROID!recovery\0"));
        assert!(ubi.volume(&img, "rootfs_data").unwrap().iter().all(|&b| b == 0xff));
        // the environment, in both volumes: U-Boot's format, and what it must say
        let env = ubi.volume(&img, "env").unwrap();
        assert_eq!(env[..0x20000], ubi.volume(&img, "env-redund").unwrap()[..0x20000]);
        assert_eq!(u32::from_le_bytes(env[..4].try_into().unwrap()), crc32(&env[5..0x20000]));
        let text = String::from_utf8_lossy(&env[5..0x20000]).to_string();
        let vars: Vec<&str> = text.split('\0').take_while(|v| !v.is_empty()).collect();
        for want in ["bootcmd=run setargs_nand boot_normal", "nand_root=/dev/ubiblock0_4", "boot_partition=boot", "root_partition=rootfs",
                     "mtd_name=sys", "version=4.0.3.3.17", "board=CR0CUF039C13"] {
            assert!(vars.contains(&want), "{want}");
        }
        assert!(vars.contains(&format!("snum={}", id.serial).as_str()));
        assert!(vars.iter().any(|v| v.starts_with("setargs_nand_ubi=setenv bootargs ubi.mtd=${mtd_name} ubi.block=0,${root_partition} ")));
    }

    /// A development check on a real printer's image (not run by default): set
    /// SCRIBBLER_UBIFS_IMAGE to a NAND image and SCRIBBLER_UBIFS_OUT to a directory; each UBIFS volume's
    /// files are listed there (as `find` on the printer would list them) and the named ones copied.
    #[test]
    #[ignore]
    fn a_real_printers_ubifs() {
        let (Ok(image), Ok(out)) = (std::env::var("SCRIBBLER_UBIFS_IMAGE"), std::env::var("SCRIBBLER_UBIFS_OUT")) else { return };
        let copy: Vec<String> = std::env::var("SCRIBBLER_UBIFS_COPY").unwrap_or_default().split(',').filter(|s| !s.is_empty()).map(str::to_string).collect();
        for volume in ["rootfs_data", "UDISK"] {
            let fs = read_ubifs(Path::new(&image), volume).unwrap();
            let mut lines = vec![format!("# {volume}: replayed {} nodes, in use when let go: {}, commit {}, {} main erase blocks", fs.replayed, fs.unclean,
                                         fs.master.cmt_no, fs.sb.leb_cnt - (3 + fs.sb.log_lebs + fs.sb.lpt_lebs + fs.sb.orph_lebs))];
            fn walk(fs: &crate::ubifs::Fs, path: &str, lines: &mut Vec<String>) {
                let shown = if path.is_empty() { ".".to_string() } else { format!(".{path}") };
                let i = fs.stat(path).unwrap();
                match i.mode & crate::ubifs::S_IFMT {
                    crate::ubifs::S_IFDIR => {
                        lines.push(format!("D {shown}"));
                        for e in fs.list(path).unwrap() {
                            walk(fs, &format!("{path}/{}", String::from_utf8_lossy(&e.name)), lines);
                        }
                    }
                    crate::ubifs::S_IFLNK => lines.push(format!("L {shown}")),
                    crate::ubifs::S_IFREG => lines.push(format!("F {shown} {}", i.size)),
                    _ => lines.push(format!("O {shown}")),
                }
            }
            walk(&fs, "", &mut lines);
            // every file's data read through (that it can be; nothing of it is shown)
            fs.to_tree().unwrap();
            std::fs::write(Path::new(&out).join(format!("{volume}-list.txt")), lines.join("\n") + "\n").unwrap();
            for c in &copy {
                if let Some(p) = c.strip_prefix(&format!("{volume}:")) {
                    std::fs::write(Path::new(&out).join(p.replace('/', "_")), fs.read_file(p).unwrap()).unwrap();
                }
            }
            let lp = fs.lprops().unwrap();
            eprintln!("{volume}: {} files and directories; LEB properties of {} erase blocks, {} index", lines.len() - 1, lp.len(), lp.iter().filter(|l| l.2).count());
        }
    }

    /// A development check that the printer's kernel takes what is written here (not run by
    /// default; it changes the image SCRIBBLER_UBIFS_IMAGE): a file added to rootfs_data and to
    /// UDISK, and the "recovery" volume made a UBIFS of everything the writer can do (the
    /// printer then boots without a recovery system), its files under SCRIBBLER_UBIFS_OUT/sample
    /// to compare with what the printer reads.
    #[test]
    #[ignore]
    fn write_into_a_real_printers_image() {
        let (Ok(image), Ok(out)) = (std::env::var("SCRIBBLER_UBIFS_IMAGE"), std::env::var("SCRIBBLER_UBIFS_OUT")) else { return };
        let image = Path::new(&image);
        change_ubifs(image, "rootfs_data", &mut |t| t.write_file("/upper/etc/scribbler-written-here", b"written by scribbler into the overlay\n", 0o644)).unwrap();
        change_ubifs(image, "UDISK", &mut |t| t.write_file("/printer_data/config/scribbler_written_here.cfg", b"[gcode_macro SCRIBBLER_WRITTEN]\ngcode:\n  M117 ok\n", 0o644)).unwrap();
        let t = if std::env::var_os("SCRIBBLER_UBIFS_SMALL").is_some() { crate::ubifs::tests::small() } else { crate::ubifs::tests::sample() };
        let mut img = Image::load(&GD5F2GM7, image).unwrap();
        let ubi = read_ubi(&img).unwrap();
        let lebs = ubi.volumes[ubi.number("recovery").unwrap() as usize].as_ref().unwrap().1;
        let g = crate::ubifs::Geometry::new(lebs, LEB as u32, SUPER as u32).unwrap();
        rewrite_volume(&mut img, "recovery", &crate::ubifs::write(&t, &g).unwrap()).unwrap();
        img.save(image).unwrap();
        let dir = Path::new(&out).join("sample");
        let mut todo = vec![String::new()];
        while let Some(p) = todo.pop() {
            for name in t.names(if p.is_empty() { "/" } else { &p }) {
                let q = format!("{p}/{name}");
                match &t.get(&q).unwrap().content {
                    crate::ubifs::Content::Dir(_) => todo.push(q),
                    crate::ubifs::Content::File(_) => {
                        let f = dir.join(&q[1..]);
                        std::fs::create_dir_all(f.parent().unwrap()).unwrap();
                        std::fs::write(f, t.read(&q).unwrap()).unwrap();
                    }
                    _ => {}
                }
            }
        }
        eprintln!("recovery: {} erase blocks", lebs);
    }

    #[test]
    fn sd_card() {
        let path = std::env::temp_dir().join(format!("scribbler-card-test-{}.img", std::process::id()));
        new_card(&path, false).unwrap();
        let mut sb = [0u8; 1024];
        let mut f = std::fs::File::open(&path).unwrap();
        assert_eq!(f.metadata().unwrap().len(), 8 << 30);
        f.seek(SeekFrom::Start(1024)).unwrap();
        f.read_exact(&mut sb).unwrap();
        let _ = std::fs::remove_file(&path);
        assert_eq!(u16::from_le_bytes([sb[56], sb[57]]), 0xef53);
        assert_eq!(&sb[120..127], b"SDCARD\0");
        // not the card the firmware remakes: that one has 58.0 to 62.6 million sectors
        assert!(CARD_BYTES / 512 < 58_000_000 && CARD_BYTES.is_power_of_two());
        assert_eq!(u32::from_le_bytes(sb[4..8].try_into().unwrap()) as u64, CARD_BYTES / 4096);
    }
}
