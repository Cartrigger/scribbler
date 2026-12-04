//! The file system as a whole: superblock, group descriptors, bitmaps, inodes; allocating and
//! freeing blocks and inodes; all their checksums.

use crate::bytes::*;
use crate::crc::{crc16, crc32c};
use crate::{fail, Result, Storage};
use std::collections::{BTreeMap, BTreeSet};

pub(crate) const COMPAT_HAS_JOURNAL: u32 = 0x4;
pub(crate) const COMPAT_SPARSE_SUPER2: u32 = 0x200;

pub(crate) const INCOMPAT_FILETYPE: u32 = 0x2;
pub(crate) const INCOMPAT_RECOVER: u32 = 0x4;
pub(crate) const INCOMPAT_META_BG: u32 = 0x10;
pub(crate) const INCOMPAT_EXTENTS: u32 = 0x40;
pub(crate) const INCOMPAT_64BIT: u32 = 0x80;
pub(crate) const INCOMPAT_FLEX_BG: u32 = 0x200;
pub(crate) const INCOMPAT_CSUM_SEED: u32 = 0x2000;
/// what is read and written here; anything else is refused when the file system is opened
const INCOMPAT_KNOWN: u32 = INCOMPAT_FILETYPE | INCOMPAT_RECOVER | INCOMPAT_META_BG | INCOMPAT_EXTENTS | INCOMPAT_64BIT | INCOMPAT_FLEX_BG | INCOMPAT_CSUM_SEED;

pub(crate) const RO_SPARSE_SUPER: u32 = 0x1;
pub(crate) const RO_LARGE_FILE: u32 = 0x2;
pub(crate) const RO_HUGE_FILE: u32 = 0x8;
pub(crate) const RO_GDT_CSUM: u32 = 0x10;
pub(crate) const RO_DIR_NLINK: u32 = 0x20;
pub(crate) const RO_EXTRA_ISIZE: u32 = 0x40;
pub(crate) const RO_METADATA_CSUM: u32 = 0x400;
/// what may be there when the file system is written to (0x4, btree_dir, was never used by Linux)
const RO_KNOWN: u32 = RO_SPARSE_SUPER | RO_LARGE_FILE | 0x4 | RO_HUGE_FILE | RO_GDT_CSUM | RO_DIR_NLINK | RO_EXTRA_ISIZE | RO_METADATA_CSUM;

const BG_INODE_UNINIT: u16 = 0x1;
const BG_BLOCK_UNINIT: u16 = 0x2;
const BG_INODE_ZEROED: u16 = 0x4;

pub(crate) const EXTENTS_FL: u32 = 0x8_0000;
pub(crate) const INDEX_FL: u32 = 0x1000;
/// inode flags of kinds of files not known here: compressed, encrypted, with their data or their
/// attributes in other places, verity, case-insensitive directories
pub(crate) const STRANGE_FL: u32 = 0x4 | 0x200 | 0x800 | 0x20_0000 | 0x10_0000 | 0x1000_0000 | 0x4000_0000;

const COMPAT_NAMES: [(u32, &str); 11] = [
    (0x1, "dir_prealloc"), (0x2, "imagic_inodes"), (0x4, "has_journal"), (0x8, "ext_attr"), (0x10, "resize_inode"), (0x20, "dir_index"),
    (0x200, "sparse_super2"), (0x400, "fast_commit"), (0x800, "stable_inodes"), (0x1000, "orphan_file"), (0x40, "lazy_bg"),
];
const INCOMPAT_NAMES: [(u32, &str); 16] = [
    (0x1, "compression"), (0x2, "filetype"), (0x4, "needs_recovery"), (0x8, "journal_dev"), (0x10, "meta_bg"), (0x40, "extents"), (0x80, "64bit"),
    (0x100, "mmp"), (0x200, "flex_bg"), (0x400, "ea_inode"), (0x1000, "dirdata"), (0x2000, "metadata_csum_seed"), (0x4000, "large_dir"),
    (0x8000, "inline_data"), (0x10000, "encrypt"), (0x20000, "casefold"),
];
const RO_NAMES: [(u32, &str); 17] = [
    (0x1, "sparse_super"), (0x2, "large_file"), (0x4, "btree_dir"), (0x8, "huge_file"), (0x10, "uninit_bg"), (0x20, "dir_nlink"), (0x40, "extra_isize"),
    (0x80, "has_snapshot"), (0x100, "quota"), (0x200, "bigalloc"), (0x400, "metadata_csum"), (0x800, "replica"), (0x1000, "read-only"),
    (0x2000, "project"), (0x4000, "shared_blocks"), (0x8000, "verity"), (0x10000, "orphan_present"),
];

fn names(bits: u32, table: &[(u32, &str)]) -> Vec<String> {
    (0..32).map(|i| 1u32 << i).filter(|b| bits & b != 0).map(|b| table.iter().find(|(v, _)| *v == b).map(|(_, n)| n.to_string()).unwrap_or(format!("{b:#x}"))).collect()
}

/// What a file system is, for a look at it (the README's table is made of these).
#[derive(Debug, Clone)]
pub struct Info {
    pub block_size: u32,
    pub inode_size: u32,
    pub blocks: u64,
    pub free_blocks: u64,
    pub inodes: u64,
    pub free_inodes: u64,
    pub groups: u64,
    pub compat: Vec<String>,
    pub incompat: Vec<String>,
    pub ro_compat: Vec<String>,
    pub label: String,
    /// its journal holds changes not yet put in place
    pub needs_recovery: bool,
}

struct Cached {
    data: Vec<u8>,
    dirty: bool,
}

/// One inode, as it is on the disk.
#[derive(Clone)]
pub(crate) struct Inode {
    pub ino: u32,
    pub raw: Vec<u8>,
}

impl Inode {
    pub fn mode(&self) -> u16 {
        le16(&self.raw, 0)
    }
    pub fn is_dir(&self) -> bool {
        self.mode() & 0xf000 == 0x4000
    }
    pub fn is_reg(&self) -> bool {
        self.mode() & 0xf000 == 0x8000
    }
    pub fn is_link(&self) -> bool {
        self.mode() & 0xf000 == 0xa000
    }
    pub fn size(&self) -> u64 {
        le32(&self.raw, 4) as u64 | (le32(&self.raw, 0x6c) as u64) << 32
    }
    pub fn set_size(&mut self, v: u64) {
        put32(&mut self.raw, 4, v as u32);
        put32(&mut self.raw, 0x6c, (v >> 32) as u32);
    }
    pub fn links(&self) -> u16 {
        le16(&self.raw, 26)
    }
    pub fn set_links(&mut self, v: u16) {
        put16(&mut self.raw, 26, v);
    }
    pub fn flags(&self) -> u32 {
        le32(&self.raw, 32)
    }
    pub fn set_flags(&mut self, v: u32) {
        put32(&mut self.raw, 32, v);
    }
    pub fn uid(&self) -> u32 {
        le16(&self.raw, 2) as u32 | (le16(&self.raw, 0x78) as u32) << 16
    }
    pub fn gid(&self) -> u32 {
        le16(&self.raw, 24) as u32 | (le16(&self.raw, 0x7a) as u32) << 16
    }
    pub fn set_owner(&mut self, uid: u32, gid: u32) {
        put16(&mut self.raw, 2, uid as u16);
        put16(&mut self.raw, 0x78, (uid >> 16) as u16);
        put16(&mut self.raw, 24, gid as u16);
        put16(&mut self.raw, 0x7a, (gid >> 16) as u16);
    }
    /// in 512-byte sectors (no file here has the flag that counts them in blocks)
    pub fn sectors(&self) -> u64 {
        le32(&self.raw, 28) as u64 | (le16(&self.raw, 0x74) as u64) << 32
    }
    pub fn set_sectors(&mut self, v: u64) {
        put32(&mut self.raw, 28, v as u32);
        put16(&mut self.raw, 0x74, (v >> 32) as u16);
    }
    pub fn generation(&self) -> u32 {
        le32(&self.raw, 0x64)
    }
    /// the block of extended attributes outside the inode
    pub fn file_acl(&self) -> u64 {
        le32(&self.raw, 0x68) as u64 | (le16(&self.raw, 0x76) as u64) << 32
    }
    pub fn i_block(&self) -> &[u8] {
        &self.raw[40..100]
    }
    pub fn set_times(&mut self, atime: Option<u32>, mtime: Option<u32>, ctime: Option<u32>) {
        let extra = if self.raw.len() > 128 { le16(&self.raw, 0x80) as usize } else { 0 };
        for (v, at, more) in [(atime, 8, 0x8c), (ctime, 12, 0x84), (mtime, 16, 0x88)] {
            if let Some(v) = v {
                put32(&mut self.raw, at, v);
                if 128 + extra >= more + 4 {
                    put32(&mut self.raw, more, 0);
                }
            }
        }
    }
}

/// An open file system.
pub struct Fs {
    pub(crate) dev: Box<dyn Storage>,
    pub(crate) sb: Vec<u8>,
    pub(crate) bs: usize,
    pub(crate) blocks: u64,
    first_data: u64,
    bpg: u64,
    pub(crate) ipg: u64,
    pub(crate) groups: u64,
    pub(crate) inode_size: usize,
    desc_size: usize,
    pub(crate) compat: u32,
    pub(crate) incompat: u32,
    pub(crate) ro_compat: u32,
    /// metadata_csum
    pub(crate) csum: bool,
    /// checksums of the group descriptors (metadata_csum's CRC32C or uninit_bg's CRC16)
    group_csum: bool,
    pub(crate) seed: u32,
    /// the blocks of the group descriptor table: where, what, changed
    gdt: Vec<(u64, Cached)>,
    dirty_groups: BTreeSet<u64>,
    bbm: BTreeMap<u64, Cached>,
    ibm: BTreeMap<u64, Cached>,
    sb_dirty: bool,
    pub(crate) writable: bool,
    pub(crate) now: u32,
    /// where the last block was taken: the next is looked for behind it
    cursor: u64,
    /// inodes the file system still has to finish removing or shortening (its orphan list)
    pub(crate) orphans: BTreeSet<u32>,
    pub(crate) next_generation: u32,
}

impl Fs {
    /// Opens the file system for reading. Nothing is ever written; what a pending journal holds
    /// is not seen (as with any reader that does not replay it).
    pub fn open(dev: Box<dyn Storage>) -> Result<Fs> {
        Fs::open_inner(dev, false)
    }

    /// Opens it for writing. A journal with changes not yet in place is replayed first, as Linux
    /// does when it mounts ([`crate::jbd2::replay`]); where that cannot be done, or the file
    /// system has a feature not known here, this fails and nothing is written. A file system
    /// without a journal that was not let go of cleanly has its bitmaps completed first from
    /// its inodes (`unclean.rs`).
    pub fn open_rw(mut dev: Box<dyn Storage>) -> Result<Fs> {
        if let Err(e) = crate::jbd2::replay(dev.as_mut()) {
            fail!(Journal, "the file system's journal could not be put in place: {e}");
        }
        let mut fs = Fs::open_inner(dev, true)?;
        if fs.unclean_without_journal() {
            fs.reconcile()?;
        } else {
            // the superblock's counts of what is free are only brought up to date when a file
            // system is let go of: they are the sums of the groups' (as Linux takes them at a mount)
            let blocks: u64 = (0..fs.groups).map(|g| fs.gd_count(g, 0x0c, 0x2c) as u64).sum();
            let inodes: u64 = (0..fs.groups).map(|g| fs.gd_count(g, 0x0e, 0x2e) as u64).sum();
            let i = fs.info();
            if (i.free_blocks, i.free_inodes) != (blocks, inodes) {
                put32(&mut fs.sb, 12, blocks as u32);
                if fs.incompat & INCOMPAT_64BIT != 0 {
                    put32(&mut fs.sb, 0x158, (blocks >> 32) as u32);
                }
                put32(&mut fs.sb, 16, inodes as u32);
                fs.sb_dirty = true;
            }
        }
        Ok(fs)
    }

    fn open_inner(mut dev: Box<dyn Storage>, write: bool) -> Result<Fs> {
        let mut sb = vec![0u8; 1024];
        dev.read_at(1024, &mut sb)?;
        if le16(&sb, 56) != 0xef53 {
            fail!(Corrupt, "no ext2/ext3/ext4 file system there");
        }
        let rev = le32(&sb, 76);
        let (compat, incompat, ro_compat) = if rev == 0 { (0, 0, 0) } else { (le32(&sb, 92), le32(&sb, 96), le32(&sb, 100)) };
        if incompat & !INCOMPAT_KNOWN != 0 {
            fail!(Unsupported, "the file system has features not known here: {}", names(incompat & !INCOMPAT_KNOWN, &INCOMPAT_NAMES).join(", "));
        }
        if write && ro_compat & !RO_KNOWN != 0 {
            fail!(Unsupported, "the file system has features it cannot be written with here: {}", names(ro_compat & !RO_KNOWN, &RO_NAMES).join(", "));
        }
        if write && incompat & INCOMPAT_RECOVER != 0 {
            fail!(Journal, "the file system's journal still holds changes");
        }
        let log = le32(&sb, 24);
        if log > 6 {
            fail!(Corrupt, "the superblock's block size is impossible");
        }
        let bs = 1024usize << log;
        let wide = incompat & INCOMPAT_64BIT != 0;
        let blocks = le32(&sb, 4) as u64 | if wide { (le32(&sb, 0x150) as u64) << 32 } else { 0 };
        let (first_data, bpg, ipg) = (le32(&sb, 20) as u64, le32(&sb, 32) as u64, le32(&sb, 40) as u64);
        let inode_size = if rev == 0 { 128 } else { le16(&sb, 88) as usize };
        let desc_size = if wide { le16(&sb, 254) as usize } else { 32 };
        let bits = bs as u64 * 8;
        if bpg == 0 || bpg > bits || ipg == 0 || ipg > bits || first_data >= blocks || first_data != if bs == 1024 { 1 } else { 0 } {
            fail!(Corrupt, "the superblock's numbers are impossible");
        }
        if inode_size < 128 || inode_size > bs || !inode_size.is_power_of_two() || !(32..=1024).contains(&desc_size) || !desc_size.is_power_of_two() {
            fail!(Corrupt, "the superblock's inode or descriptor size is impossible");
        }
        let groups = (blocks - first_data).div_ceil(bpg);
        if groups * ipg != le32(&sb, 0) as u64 {
            fail!(Corrupt, "the superblock's number of inodes is not that of its groups");
        }
        if dev.len().is_some_and(|len| blocks * bs as u64 > len) {
            fail!(Corrupt, "the file system is larger than its partition");
        }
        let csum = ro_compat & RO_METADATA_CSUM != 0;
        if csum && le32(&sb, 1020) != crc32c(!0, &sb[..1020]) {
            fail!(Corrupt, "the superblock's checksum is wrong");
        }
        if csum && sb[0x175] != 1 {
            fail!(Unsupported, "the file system's checksums are of a kind not known here ({})", sb[0x175]);
        }
        let seed = if incompat & INCOMPAT_CSUM_SEED != 0 { le32(&sb, 0x270) } else { crc32c(!0, &sb[104..120]) };
        let now = std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map(|d| d.as_secs() as u32).unwrap_or(0);
        let mut fs = Fs {
            dev, sb, bs, blocks, first_data, bpg, ipg, groups, inode_size, desc_size, compat, incompat, ro_compat, csum,
            group_csum: csum || ro_compat & RO_GDT_CSUM != 0, seed, gdt: Vec::new(), dirty_groups: BTreeSet::new(), bbm: BTreeMap::new(),
            ibm: BTreeMap::new(), sb_dirty: false, writable: write, now, cursor: 0, orphans: BTreeSet::new(), next_generation: now ^ 0x5bd1_e995,
        };
        // the group descriptors
        let per_block = (bs / desc_size) as u64;
        for n in 0..groups.div_ceil(per_block) {
            let at = fs.descriptor_block(n);
            if at >= blocks {
                fail!(Corrupt, "a block of group descriptors is outside the file system");
            }
            let data = fs.block(at)?;
            fs.gdt.push((at, Cached { data, dirty: false }));
        }
        for g in 0..groups {
            for (what, at, n) in [("block bitmap", fs.block_bitmap(g), 1), ("inode bitmap", fs.inode_bitmap(g), 1), ("inode table", fs.inode_table(g), fs.itable_blocks())] {
                if at < first_data || at + n > blocks {
                    fail!(Corrupt, "group {g}'s {what} is outside the file system");
                }
            }
        }
        if write && fs.group_csum {
            // (Linux does not mount a file system with a descriptor that fails this either)
            if let Some(g) = (0..groups).find(|&g| le16(fs.gd(g), 0x1e) != fs.gd_checksum(g)) {
                fail!(Corrupt, "the descriptor of group {g} has a wrong checksum");
            }
        }
        if write {
            // the list of inodes the file system has yet to finish with (files removed while open,
            // files being shortened): Linux goes through it at the next mount, so they are left alone
            let mut next = le32(&fs.sb, 0xe8);
            while next != 0 && fs.orphans.len() < 100_000 {
                if next as u64 > groups * ipg || !fs.orphans.insert(next) {
                    fail!(Corrupt, "the file system's list of inodes to finish removing is damaged");
                }
                next = le32(&fs.read_inode_unchecked(next)?.raw, 0x14);
            }
        }
        Ok(fs)
    }

    pub fn info(&self) -> Info {
        let wide = self.incompat & INCOMPAT_64BIT != 0;
        Info {
            block_size: self.bs as u32,
            inode_size: self.inode_size as u32,
            blocks: self.blocks,
            free_blocks: le32(&self.sb, 12) as u64 | if wide { (le32(&self.sb, 0x158) as u64) << 32 } else { 0 },
            inodes: self.groups * self.ipg,
            free_inodes: le32(&self.sb, 16) as u64,
            groups: self.groups,
            compat: names(self.compat, &COMPAT_NAMES),
            incompat: names(self.incompat, &INCOMPAT_NAMES),
            ro_compat: names(self.ro_compat, &RO_NAMES),
            label: String::from_utf8_lossy(&self.sb[120..136]).trim_end_matches('\0').to_string(),
            needs_recovery: self.incompat & INCOMPAT_RECOVER != 0,
        }
    }

    /// The time stamped on what is made and changed (seconds since 1970; the clock's unless set).
    pub fn set_now(&mut self, now: u32) {
        self.now = now;
    }

    /// What was written is on the medium.
    pub fn sync(&mut self) -> Result<()> {
        Ok(self.dev.sync()?)
    }

    pub(crate) fn has_extents(&self) -> bool {
        self.incompat & INCOMPAT_EXTENTS != 0
    }
    pub(crate) fn has_filetype(&self) -> bool {
        self.incompat & INCOMPAT_FILETYPE != 0
    }

    pub(crate) fn need_write(&self) -> Result<()> {
        if !self.writable {
            fail!(ReadOnly, "the file system was opened for reading only");
        }
        Ok(())
    }

    // ---- blocks ----

    pub(crate) fn block(&mut self, n: u64) -> Result<Vec<u8>> {
        if n >= self.blocks {
            fail!(Corrupt, "block {n} is outside the file system");
        }
        let mut b = vec![0u8; self.bs];
        self.dev.read_at(n * self.bs as u64, &mut b)?;
        Ok(b)
    }

    pub(crate) fn write_block(&mut self, n: u64, data: &[u8]) -> Result<()> {
        if n >= self.blocks || n < self.first_data || (n == 0 && self.bs > 1024) || !self.writable || data.len() != self.bs {
            fail!(Corrupt, "block {n} is not one to write");
        }
        self.dev.write_at(n * self.bs as u64, data)?;
        Ok(())
    }

    // ---- groups ----

    /// Groups 0, 1 and the powers of 3, 5 and 7 carry a copy of the superblock (sparse_super);
    /// all of them without it; two named ones with sparse_super2.
    fn has_super(&self, g: u64) -> bool {
        if g == 0 {
            return true;
        }
        if self.compat & COMPAT_SPARSE_SUPER2 != 0 {
            return g == le32(&self.sb, 0x24c) as u64 || g == le32(&self.sb, 0x250) as u64;
        }
        if self.ro_compat & RO_SPARSE_SUPER == 0 || g == 1 {
            return true;
        }
        let power = |n: u64| {
            let mut p = n;
            while p < g {
                p *= n;
            }
            p == g
        };
        power(3) || power(5) || power(7)
    }

    fn group_start(&self, g: u64) -> u64 {
        self.first_data + g * self.bpg
    }

    fn group_blocks(&self, g: u64) -> u64 {
        (self.blocks - self.group_start(g)).min(self.bpg)
    }

    /// Where the n-th block of group descriptors is (Linux's descriptor_loc).
    fn descriptor_block(&self, n: u64) -> u64 {
        if self.incompat & INCOMPAT_META_BG == 0 || n < le32(&self.sb, 0x104) as u64 {
            return self.first_data + 1 + n;
        }
        let g = n * (self.bs / self.desc_size) as u64;
        self.group_start(g) + self.has_super(g) as u64
    }

    fn gd(&self, g: u64) -> &[u8] {
        let per = (self.bs / self.desc_size) as u64;
        let at = (g % per) as usize * self.desc_size;
        &self.gdt[(g / per) as usize].1.data[at..at + self.desc_size]
    }

    fn gd_mut(&mut self, g: u64) -> &mut [u8] {
        let per = (self.bs / self.desc_size) as u64;
        let at = (g % per) as usize * self.desc_size;
        self.dirty_groups.insert(g);
        &mut self.gdt[(g / per) as usize].1.data[at..at + self.desc_size]
    }

    fn gd_wide(&self, g: u64, lo: usize, hi: usize) -> u64 {
        let d = self.gd(g);
        le32(d, lo) as u64 | if self.desc_size >= 64 { (le32(d, hi) as u64) << 32 } else { 0 }
    }
    fn block_bitmap(&self, g: u64) -> u64 {
        self.gd_wide(g, 0, 0x20)
    }
    fn inode_bitmap(&self, g: u64) -> u64 {
        self.gd_wide(g, 4, 0x24)
    }
    fn inode_table(&self, g: u64) -> u64 {
        self.gd_wide(g, 8, 0x28)
    }
    fn itable_blocks(&self) -> u64 {
        (self.ipg * self.inode_size as u64).div_ceil(self.bs as u64)
    }
    /// a 16-bit count of a descriptor, with its upper half where descriptors are large
    fn gd_count(&self, g: u64, lo: usize, hi: usize) -> u32 {
        let d = self.gd(g);
        le16(d, lo) as u32 | if self.desc_size >= 64 { (le16(d, hi) as u32) << 16 } else { 0 }
    }
    fn set_gd_count(&mut self, g: u64, lo: usize, hi: usize, v: u32) {
        let wide = self.desc_size >= 64;
        let d = self.gd_mut(g);
        put16(d, lo, v as u16);
        if wide {
            put16(d, hi, (v >> 16) as u16);
        }
    }
    fn gd_flags(&self, g: u64) -> u16 {
        if self.group_csum { le16(self.gd(g), 0x12) } else { 0 }
    }

    fn gd_checksum(&self, g: u64) -> u16 {
        let d = self.gd(g);
        let group = (g as u32).to_le_bytes();
        if self.csum {
            let mut c = crc32c(self.seed, &group);
            c = crc32c(c, &d[..0x1e]);
            c = crc32c(c, &[0, 0]);
            if self.desc_size > 0x20 {
                c = crc32c(c, &d[0x20..]);
            }
            c as u16
        } else {
            let mut c = crc16(!0, &self.sb[104..120]);
            c = crc16(c, &group);
            c = crc16(c, &d[..0x1e]);
            if self.incompat & INCOMPAT_64BIT != 0 && self.desc_size > 0x20 {
                c = crc16(c, &d[0x20..]);
            }
            c
        }
    }

    fn bitmap_checksum(&self, map: &[u8], bits: u64) -> u32 {
        crc32c(self.seed, &map[..(bits / 8) as usize])
    }

    /// What a group's block bitmap is when the file system has not written it yet (Linux's
    /// ext4_init_block_bitmap): the group's copy of the superblock and descriptors, any group's
    /// bitmaps and inode tables that lie in it, and what is beyond the file system's end.
    fn initial_block_bitmap(&self, g: u64) -> Vec<u8> {
        let mut map = vec![0u8; self.bs];
        let (start, count) = (self.group_start(g), self.group_blocks(g));
        let mut set = |from: u64, n: u64| {
            for b in from..from + n {
                if b >= start && b < start + count {
                    let i = (b - start) as usize;
                    map[i / 8] |= 1 << (i % 8);
                }
            }
        };
        let per = (self.bs / self.desc_size) as u64;
        let meta_bg = self.incompat & INCOMPAT_META_BG != 0;
        let first_meta = le32(&self.sb, 0x104) as u64;
        let mut base = self.has_super(g) as u64;
        if !meta_bg || g < first_meta * per {
            if base != 0 {
                base += if meta_bg { first_meta } else { self.groups.div_ceil(per) };
                base += le16(&self.sb, 0xce) as u64;
            }
        } else {
            let first = g / per * per;
            if g == first || g == first + 1 || g == first + per - 1 {
                base += 1;
            }
        }
        set(start, base);
        for other in 0..self.groups {
            set(self.block_bitmap(other), 1);
            set(self.inode_bitmap(other), 1);
            set(self.inode_table(other), self.itable_blocks());
        }
        for i in count as usize..self.bs * 8 {
            map[i / 8] |= 1 << (i % 8);
        }
        map
    }

    fn load_block_bitmap(&mut self, g: u64) -> Result<()> {
        if self.bbm.contains_key(&g) {
            return Ok(());
        }
        let data = if self.gd_flags(g) & BG_BLOCK_UNINIT != 0 {
            self.initial_block_bitmap(g)
        } else {
            let data = self.block(self.block_bitmap(g))?;
            if self.csum {
                let c = self.bitmap_checksum(&data, self.bpg);
                let d = self.gd(g);
                let stored = le16(d, 0x18) as u32 | if self.desc_size >= 64 { (le16(d, 0x38) as u32) << 16 } else { c & 0xffff_0000 };
                if c != stored {
                    fail!(Corrupt, "the block bitmap of group {g} has a wrong checksum");
                }
            }
            data
        };
        self.bbm.insert(g, Cached { data, dirty: false });
        Ok(())
    }

    fn load_inode_bitmap(&mut self, g: u64) -> Result<()> {
        if self.ibm.contains_key(&g) {
            return Ok(());
        }
        let data = if self.gd_flags(g) & BG_INODE_UNINIT != 0 {
            let mut map = vec![0u8; self.bs];
            for i in self.ipg as usize..self.bs * 8 {
                map[i / 8] |= 1 << (i % 8);
            }
            map
        } else {
            let data = self.block(self.inode_bitmap(g))?;
            if self.csum {
                let c = self.bitmap_checksum(&data, self.ipg);
                let d = self.gd(g);
                let stored = le16(d, 0x1a) as u32 | if self.desc_size >= 64 { (le16(d, 0x3a) as u32) << 16 } else { c & 0xffff_0000 };
                if c != stored {
                    fail!(Corrupt, "the inode bitmap of group {g} has a wrong checksum");
                }
            }
            data
        };
        self.ibm.insert(g, Cached { data, dirty: false });
        Ok(())
    }

    fn add_free_blocks(&mut self, g: u64, by: i64) {
        let v = self.gd_count(g, 0x0c, 0x2c) as i64 + by;
        self.set_gd_count(g, 0x0c, 0x2c, v as u32);
        let wide = self.incompat & INCOMPAT_64BIT != 0;
        let all = (le32(&self.sb, 12) as u64 | if wide { (le32(&self.sb, 0x158) as u64) << 32 } else { 0 }) as i64 + by;
        put32(&mut self.sb, 12, all as u32);
        if wide {
            put32(&mut self.sb, 0x158, (all >> 32) as u32);
        }
        self.sb_dirty = true;
    }

    /// Takes free blocks: one run of up to `want`, at `goal` or the next free place behind it
    /// (round the whole file system). In memory only until `flush_meta`.
    pub(crate) fn alloc_run(&mut self, goal: u64, want: u64) -> Result<(u64, u64)> {
        self.need_write()?;
        let goal = if goal >= self.first_data && goal < self.blocks { goal } else { self.cursor.clamp(self.first_data, self.blocks - 1) };
        let first = (goal - self.first_data) / self.bpg;
        for step in 0..=self.groups {
            let g = (first + step) % self.groups;
            let from = if step == 0 { (goal - self.group_start(g)) as usize } else { 0 };
            if self.gd_count(g, 0x0c, 0x2c) == 0 {
                continue;
            }
            self.load_block_bitmap(g)?;
            let count = self.group_blocks(g) as usize;
            let map = &mut self.bbm.get_mut(&g).unwrap().data;
            let mut i = from;
            while i < count && map[i / 8] & (1 << (i % 8)) != 0 {
                // whole bytes of taken blocks at a stride
                i += if i % 8 == 0 && map[i / 8] == 0xff { 8 } else { 1 };
            }
            if i >= count {
                continue;
            }
            let mut n = 0usize;
            while (n as u64) < want && i + n < count && map[(i + n) / 8] & (1 << ((i + n) % 8)) == 0 {
                map[(i + n) / 8] |= 1 << ((i + n) % 8);
                n += 1;
            }
            self.bbm.get_mut(&g).unwrap().dirty = true;
            if self.gd_flags(g) & BG_BLOCK_UNINIT != 0 {
                let f = self.gd_flags(g) & !BG_BLOCK_UNINIT;
                put16(self.gd_mut(g), 0x12, f);
            }
            self.add_free_blocks(g, -(n as i64));
            let start = self.group_start(g) + i as u64;
            self.cursor = start + n as u64;
            return Ok((start, n as u64));
        }
        fail!(NoSpace, "the file system is full");
    }

    /// Gives blocks back. In memory only until `flush_meta`; never before what pointed to them
    /// has been written without them.
    pub(crate) fn free_run(&mut self, start: u64, len: u64) -> Result<()> {
        self.need_write()?;
        if start < self.first_data || start + len > self.blocks {
            fail!(Corrupt, "blocks {start}+{len} to free are outside the file system");
        }
        let mut b = start;
        while b < start + len {
            let g = (b - self.first_data) / self.bpg;
            self.load_block_bitmap(g)?;
            let base = self.group_start(g);
            let end = (start + len).min(base + self.bpg);
            let map = self.bbm.get_mut(&g).unwrap();
            for x in b..end {
                let i = (x - base) as usize;
                if map.data[i / 8] & (1 << (i % 8)) == 0 {
                    fail!(Corrupt, "block {x} is in use by a file and free in the bitmap");
                }
                map.data[i / 8] &= !(1 << (i % 8));
            }
            map.dirty = true;
            self.add_free_blocks(g, (end - b) as i64);
            b = end;
        }
        Ok(())
    }

    /// Takes a free inode, in `goal`'s group or the next that has one. In memory only until
    /// `flush_meta` (but for the zeroes written over never-used inodes beside it).
    pub(crate) fn alloc_inode(&mut self, goal: u64, dir: bool) -> Result<u32> {
        self.need_write()?;
        let first_ino = if le32(&self.sb, 76) == 0 { 11 } else { le32(&self.sb, 84) as u64 };
        for step in 0..self.groups {
            let g = (goal + step) % self.groups;
            if self.gd_count(g, 0x0e, 0x2e) == 0 {
                continue;
            }
            self.load_inode_bitmap(g)?;
            let map = &mut self.ibm.get_mut(&g).unwrap();
            let Some(i) = (0..self.ipg as usize).find(|&i| map.data[i / 8] & (1 << (i % 8)) == 0 && g * self.ipg + i as u64 + 1 >= first_ino) else { continue };
            map.data[i / 8] |= 1 << (i % 8);
            map.dirty = true;
            let mut flags = self.gd_flags(g);
            if self.group_csum {
                // inodes behind the last one ever used have never been written: with those beside
                // the new one in its block they are zeroes from now on
                let unused = self.gd_count(g, 0x1c, 0x32) as u64;
                let known = self.ipg.saturating_sub(unused);
                if i as u64 >= known {
                    if flags & BG_INODE_ZEROED == 0 {
                        let per = (self.bs / self.inode_size) as u64;
                        let to = ((i as u64 / per + 1) * per).min(self.ipg);
                        let table = self.inode_table(g);
                        for blk in known / per..to.div_ceil(per) {
                            let mut data = self.block(table + blk)?;
                            let from = if blk == known / per { (known % per) as usize * self.inode_size } else { 0 };
                            data[from..].fill(0);
                            self.write_block(table + blk, &data)?;
                        }
                    }
                    self.set_gd_count(g, 0x1c, 0x32, (self.ipg - i as u64 - 1) as u32);
                }
                flags &= !BG_INODE_UNINIT;
                put16(self.gd_mut(g), 0x12, flags);
            }
            let free = self.gd_count(g, 0x0e, 0x2e) - 1;
            self.set_gd_count(g, 0x0e, 0x2e, free);
            if dir {
                let dirs = self.gd_count(g, 0x10, 0x30) + 1;
                self.set_gd_count(g, 0x10, 0x30, dirs);
            }
            let all = le32(&self.sb, 16) - 1;
            put32(&mut self.sb, 16, all);
            self.sb_dirty = true;
            return Ok((g * self.ipg + i as u64 + 1) as u32);
        }
        fail!(NoSpace, "the file system has no free inode");
    }

    pub(crate) fn free_inode(&mut self, ino: u32, dir: bool) -> Result<()> {
        self.need_write()?;
        let (g, i) = ((ino as u64 - 1) / self.ipg, ((ino as u64 - 1) % self.ipg) as usize);
        self.load_inode_bitmap(g)?;
        let map = self.ibm.get_mut(&g).unwrap();
        if map.data[i / 8] & (1 << (i % 8)) == 0 {
            fail!(Corrupt, "inode {ino} is in a directory and free in the bitmap");
        }
        map.data[i / 8] &= !(1 << (i % 8));
        map.dirty = true;
        let free = self.gd_count(g, 0x0e, 0x2e) + 1;
        self.set_gd_count(g, 0x0e, 0x2e, free);
        if dir {
            let dirs = self.gd_count(g, 0x10, 0x30).saturating_sub(1);
            self.set_gd_count(g, 0x10, 0x30, dirs);
        }
        let all = le32(&self.sb, 16) + 1;
        put32(&mut self.sb, 16, all);
        self.sb_dirty = true;
        Ok(())
    }

    /// A whole group's inodes, as they are on the disk (those never written, where the file
    /// system says so, as zeroes).
    pub(crate) fn read_inode_table(&mut self, g: u64) -> Result<Vec<u8>> {
        let mut table = vec![0u8; self.ipg as usize * self.inode_size];
        if self.gd_flags(g) & BG_INODE_UNINIT != 0 {
            return Ok(table);
        }
        let known = if self.group_csum { self.ipg.saturating_sub(self.gd_count(g, 0x1c, 0x32) as u64) as usize * self.inode_size } else { table.len() };
        let at = self.inode_table(g) * self.bs as u64;
        self.dev.read_at(at, &mut table[..known])?;
        Ok(table)
    }

    /// Marks blocks as taken where the bitmap has them free (`unclean`); how many it had so.
    pub(crate) fn mark_blocks(&mut self, start: u64, len: u64) -> Result<u64> {
        if start < self.first_data || start + len > self.blocks {
            fail!(Corrupt, "blocks {start}+{len} of a file are outside the file system");
        }
        let mut marked = 0;
        for b in start..start + len {
            let g = (b - self.first_data) / self.bpg;
            self.load_block_bitmap(g)?;
            let i = (b - self.group_start(g)) as usize;
            let map = self.bbm.get_mut(&g).unwrap();
            if map.data[i / 8] & (1 << (i % 8)) == 0 {
                map.data[i / 8] |= 1 << (i % 8);
                map.dirty = true;
                marked += 1;
            }
        }
        Ok(marked)
    }

    /// Marks an inode as taken where the bitmap has it free; whether it had.
    pub(crate) fn mark_inode(&mut self, ino: u32) -> Result<bool> {
        let (g, i) = ((ino as u64 - 1) / self.ipg, ((ino as u64 - 1) % self.ipg) as usize);
        self.load_inode_bitmap(g)?;
        let map = self.ibm.get_mut(&g).unwrap();
        if map.data[i / 8] & (1 << (i % 8)) != 0 {
            return Ok(false);
        }
        map.data[i / 8] |= 1 << (i % 8);
        map.dirty = true;
        Ok(true)
    }

    /// Makes the counts of every group and of the superblock those of the bitmaps; `dirs`: how
    /// many directories each group has.
    pub(crate) fn recount(&mut self, dirs: &[u32]) -> Result<()> {
        let (mut all_blocks, mut all_inodes) = (0u64, 0u64);
        for g in 0..self.groups {
            self.load_block_bitmap(g)?;
            self.load_inode_bitmap(g)?;
            let free = |map: &[u8], bits: u64| (0..bits as usize).filter(|i| map[i / 8] & (1 << (i % 8)) == 0).count() as u32;
            let (blocks, inodes) = (free(&self.bbm[&g].data, self.group_blocks(g)), free(&self.ibm[&g].data, self.ipg));
            all_blocks += blocks as u64;
            all_inodes += inodes as u64;
            if self.gd_count(g, 0x0c, 0x2c) != blocks {
                self.set_gd_count(g, 0x0c, 0x2c, blocks);
            }
            if self.gd_count(g, 0x0e, 0x2e) != inodes {
                self.set_gd_count(g, 0x0e, 0x2e, inodes);
            }
            if self.gd_count(g, 0x10, 0x30) != dirs[g as usize] {
                self.set_gd_count(g, 0x10, 0x30, dirs[g as usize]);
            }
            if self.group_csum && (self.bbm[&g].dirty || self.ibm[&g].dirty) {
                // (a bitmap that is written is no longer one the file system has yet to make)
                let f = self.gd_flags(g) & !(if self.bbm[&g].dirty { BG_BLOCK_UNINIT } else { 0 }) & !(if self.ibm[&g].dirty { BG_INODE_UNINIT } else { 0 });
                put16(self.gd_mut(g), 0x12, f);
            }
        }
        let wide = self.incompat & INCOMPAT_64BIT != 0;
        let had = (le32(&self.sb, 12) as u64 | if wide { (le32(&self.sb, 0x158) as u64) << 32 } else { 0 }, le32(&self.sb, 16) as u64);
        if had != (all_blocks, all_inodes) {
            put32(&mut self.sb, 12, all_blocks as u32);
            if wide {
                put32(&mut self.sb, 0x158, (all_blocks >> 32) as u32);
            }
            put32(&mut self.sb, 16, all_inodes as u32);
            self.sb_dirty = true;
        }
        Ok(())
    }

    /// Whether the bitmap has the inode as in use.
    pub(crate) fn inode_in_use(&mut self, ino: u32) -> Result<bool> {
        let (g, i) = ((ino as u64 - 1) / self.ipg, ((ino as u64 - 1) % self.ipg) as usize);
        self.load_inode_bitmap(g)?;
        Ok(self.ibm[&g].data[i / 8] & (1 << (i % 8)) != 0)
    }

    /// The group a block is in (for a place to look for more near it).
    pub(crate) fn group_of_inode(&self, ino: u32) -> u64 {
        (ino as u64 - 1) / self.ipg
    }
    pub(crate) fn goal_of_inode(&self, ino: u32) -> u64 {
        self.group_start(self.group_of_inode(ino))
    }

    /// Writes the bitmaps, group descriptors and superblock that changed: the bitmaps first, then
    /// what holds their checksums and counts.
    pub(crate) fn flush_meta(&mut self) -> Result<()> {
        for inodes in [false, true] {
            let dirty: Vec<u64> = if inodes { &self.ibm } else { &self.bbm }.iter().filter(|(_, c)| c.dirty).map(|(g, _)| *g).collect();
            for g in dirty {
                let at = if inodes { self.inode_bitmap(g) } else { self.block_bitmap(g) };
                let data = if inodes { &mut self.ibm } else { &mut self.bbm }.get_mut(&g).map(|c| {
                    c.dirty = false;
                    c.data.clone()
                }).unwrap();
                if self.csum {
                    let c = self.bitmap_checksum(&data, if inodes { self.ipg } else { self.bpg });
                    let wide = self.desc_size >= 64;
                    let d = self.gd_mut(g);
                    put16(d, if inodes { 0x1a } else { 0x18 }, c as u16);
                    if wide {
                        put16(d, if inodes { 0x3a } else { 0x38 }, (c >> 16) as u16);
                    }
                }
                self.write_block(at, &data)?;
            }
        }
        let per = (self.bs / self.desc_size) as u64;
        for g in std::mem::take(&mut self.dirty_groups) {
            if self.group_csum {
                let c = self.gd_checksum(g);
                put16(self.gd_mut(g), 0x1e, c);
            }
            self.gdt[(g / per) as usize].1.dirty = true;
        }
        self.dirty_groups.clear();
        for i in 0..self.gdt.len() {
            if self.gdt[i].1.dirty {
                self.gdt[i].1.dirty = false;
                let (at, data) = (self.gdt[i].0, self.gdt[i].1.data.clone());
                self.write_block(at, &data)?;
            }
        }
        if self.sb_dirty {
            self.sb_dirty = false;
            put32(&mut self.sb, 48, self.now); // written at
            if self.csum {
                let c = crc32c(!0, &self.sb[..1020]);
                put32(&mut self.sb, 1020, c);
            }
            let sb = self.sb.clone();
            self.dev.write_at(1024, &sb)?;
        }
        Ok(())
    }

    /// After a change that failed half way: what was changed in memory only is forgotten, the
    /// superblock and group descriptors are read again.
    pub(crate) fn reload(&mut self) -> Result<()> {
        self.bbm.clear();
        self.ibm.clear();
        self.dirty_groups.clear();
        self.sb_dirty = false;
        let mut sb = vec![0u8; 1024];
        self.dev.read_at(1024, &mut sb)?;
        self.sb = sb;
        self.ro_compat = if le32(&self.sb, 76) == 0 { 0 } else { le32(&self.sb, 100) };
        for i in 0..self.gdt.len() {
            let data = self.block(self.gdt[i].0)?;
            self.gdt[i].1 = Cached { data, dirty: false };
        }
        Ok(())
    }

    /// Sets a feature bit of the superblock that Linux sets by itself when it is first needed
    /// (large_file).
    pub(crate) fn set_ro_compat(&mut self, bit: u32) {
        if le32(&self.sb, 76) != 0 && self.ro_compat & bit == 0 {
            self.ro_compat |= bit;
            put32(&mut self.sb, 100, self.ro_compat);
            self.sb_dirty = true;
        }
    }

    // ---- inodes ----

    fn inode_place(&self, ino: u32) -> Result<(u64, usize)> {
        if ino == 0 || ino as u64 > self.groups * self.ipg {
            fail!(Corrupt, "there is no inode {ino}");
        }
        let (g, i) = ((ino as u64 - 1) / self.ipg, (ino as u64 - 1) % self.ipg);
        let at = i * self.inode_size as u64;
        Ok((self.inode_table(g) + at / self.bs as u64, (at % self.bs as u64) as usize))
    }

    /// The checksum's start for what belongs to an inode (its extent blocks, directory blocks).
    pub(crate) fn inode_seed(&self, ino: u32, generation: u32) -> u32 {
        crc32c(crc32c(self.seed, &ino.to_le_bytes()), &generation.to_le_bytes())
    }

    fn inode_checksum(&self, inode: &Inode) -> (u32, bool) {
        let mut raw = inode.raw.clone();
        let hi = raw.len() > 128 && le16(&raw, 0x80) >= 4;
        put16(&mut raw, 0x7c, 0);
        if hi {
            put16(&mut raw, 0x82, 0);
        }
        (crc32c(self.inode_seed(inode.ino, inode.generation()), &raw), hi)
    }

    fn read_inode_unchecked(&mut self, ino: u32) -> Result<Inode> {
        let (block, at) = self.inode_place(ino)?;
        let data = self.block(block)?;
        Ok(Inode { ino, raw: data[at..at + self.inode_size].to_vec() })
    }

    pub(crate) fn read_inode(&mut self, ino: u32) -> Result<Inode> {
        let inode = self.read_inode_unchecked(ino)?;
        if self.csum {
            let (c, hi) = self.inode_checksum(&inode);
            let stored = le16(&inode.raw, 0x7c) as u32 | if hi { (le16(&inode.raw, 0x82) as u32) << 16 } else { c & 0xffff_0000 };
            if c != stored {
                fail!(Corrupt, "inode {ino} has a wrong checksum");
            }
        }
        if inode.raw.len() > 128 && 128 + le16(&inode.raw, 0x80) as usize > inode.raw.len() {
            fail!(Corrupt, "inode {ino} is damaged");
        }
        Ok(inode)
    }

    pub(crate) fn write_inode(&mut self, inode: &mut Inode) -> Result<()> {
        self.need_write()?;
        if self.csum {
            let (c, hi) = self.inode_checksum(inode);
            put16(&mut inode.raw, 0x7c, c as u16);
            if hi {
                put16(&mut inode.raw, 0x82, (c >> 16) as u16);
            }
        }
        let (block, at) = self.inode_place(inode.ino)?;
        let mut data = self.block(block)?;
        data[at..at + self.inode_size].copy_from_slice(&inode.raw);
        self.write_block(block, &data)
    }

    /// A new inode's bytes: mode, owner, one link, the times now.
    pub(crate) fn new_inode(&mut self, ino: u32, mode: u16, uid: u32, gid: u32) -> Inode {
        let mut inode = Inode { ino, raw: vec![0u8; self.inode_size] };
        put16(&mut inode.raw, 0, mode);
        inode.set_owner(uid, gid);
        inode.set_links(1);
        for at in [8, 12, 16] {
            put32(&mut inode.raw, at, self.now);
        }
        self.next_generation = self.next_generation.wrapping_mul(0x9e37_79b1).wrapping_add(ino);
        put32(&mut inode.raw, 0x64, self.next_generation);
        if self.inode_size > 128 {
            // the fields beyond the first 128 bytes, as many as the file system asks for
            let (room, want) = (self.inode_size - 128, le16(&self.sb, 0x15c) as usize);
            let extra = if (4..=room).contains(&want) { want } else { room.min(32) } & !3;
            put16(&mut inode.raw, 0x80, extra as u16);
            if extra >= 24 {
                put32(&mut inode.raw, 0x90, self.now); // made at
            }
        }
        inode
    }
}
