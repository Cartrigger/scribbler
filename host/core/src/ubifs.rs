//! UBIFS, the file system of the writable volumes of printers that start from a NAND flash chip
//! (the K3's overlay `rootfs_data` and its `UDISK`; the mBox and the SPARKX i8 have the same):
//! read and written here, with no outside program, the same on Linux, macOS and Windows.
//!
//! Reading takes a volume's contents (`nand` gets them out of the UBI device): the superblock,
//! the newest master node, the index tree it points at, then the journal replayed over it as
//! the kernel does at mount - a printer is switched off, never shut down, so what it wrote last
//! is only in its journal. Files, directories, links, device nodes, extended attributes; data
//! stored plain, with LZO (all the firmwares' kernels have) or zlib.
//!
//! Writing is what mkfs.ubifs does: a whole new file system from a tree of files (`Tree`), into
//! the same volume - leaf nodes, an index over them, the LEB properties tree, two master nodes,
//! an empty log. A volume that holds a file system already keeps its geometry and its UUID. Data
//! read is written back as it was stored; new data is compressed with LZO, the compressor of the
//! printers' kernels (and their mkfs.ubifs's choice, `-x lzo`), where that saves space.
//!
//! Not supported, refused: authentication, encryption, zstd. The format as Linux's
//! fs/ubifs/ubifs-media.h describes it; notes in ~/scribbler-work/src/ubifs.md.

use anyhow::{anyhow, bail, Context, Result};
use std::collections::{BTreeMap, HashMap, HashSet};

// ---- the on-flash format

const MAGIC: u32 = 0x0610_1831;
const CH: usize = 24;
const INO_SZ: usize = 160;
const DENT_SZ: usize = 56;
const DATA_SZ: usize = 48;
const TRUN_SZ: usize = 56;
const PAD_SZ: usize = 28;
const SB_SZ: usize = 4096;
const MST_SZ: usize = 512;
const REF_SZ: usize = 64;
const CS_SZ: usize = 32;
const IDX_SZ: usize = 28;
/// a branch of an index node: LEB, offset, length and an 8-byte key
const BRANCH: usize = 20;
/// the unit of file data
pub const BLOCK: usize = 4096;
const MAX_INO_DATA: usize = 4096;
const MAX_NLEN: usize = 255;
const ROOT_INO: u32 = 1;
const FIRST_INO: u64 = 64;
const LOG_LNUM: u32 = 3;
/// what the kernel writes at least: a data node and a little (MIN_WRITE_SZ)
const MIN_WRITE: u32 = DATA_SZ as u32 + 8;
/// the largest node: an inode node with all its inline data
const MAX_NODE: u32 = (INO_SZ + MAX_INO_DATA) as u32;

const N_INO: u8 = 0;
const N_DATA: u8 = 1;
const N_DENT: u8 = 2;
const N_XENT: u8 = 3;
const N_TRUN: u8 = 4;
const N_PAD: u8 = 5;
const N_SB: u8 = 6;
const N_MST: u8 = 7;
const N_REF: u8 = 8;
const N_IDX: u8 = 9;
const N_CS: u8 = 10;
const N_ORPH: u8 = 11;
const N_TYPES: u8 = 14;

const K_INO: u32 = 0;
const K_DATA: u32 = 1;
const K_DENT: u32 = 2;
const K_XENT: u32 = 3;

pub const COMPR_NONE: u16 = 0;
pub const COMPR_LZO: u16 = 1;
pub const COMPR_ZLIB: u16 = 2;
const COMPR_ZSTD: u16 = 3;

const MST_DIRTY: u32 = 1;
const MST_NO_ORPHS: u32 = 2;

const FL_COMPR: u32 = 0x01;
const FL_XATTR: u32 = 0x20;

const SB_BIGLPT: u32 = 0x02;
const SB_SPACE_FIXUP: u32 = 0x04;
const SB_DOUBLE_HASH: u32 = 0x08;
const SB_ENCRYPTION: u32 = 0x10;
const SB_AUTHENTICATION: u32 = 0x20;

const GROUP_NONE: u8 = 0;
const GROUP_IN: u8 = 1;
const GROUP_LAST: u8 = 2;

/// inode types of directory entries
const IT_REG: u8 = 0;
const IT_DIR: u8 = 1;
const IT_LNK: u8 = 2;
const IT_BLK: u8 = 3;
const IT_CHR: u8 = 4;
const IT_FIFO: u8 = 5;
const IT_SOCK: u8 = 6;

pub const S_IFMT: u32 = 0o170000;
pub const S_IFDIR: u32 = 0o040000;
pub const S_IFREG: u32 = 0o100000;
pub const S_IFLNK: u32 = 0o120000;
pub const S_IFCHR: u32 = 0o020000;
pub const S_IFBLK: u32 = 0o060000;
pub const S_IFIFO: u32 = 0o010000;
pub const S_IFSOCK: u32 = 0o140000;

fn le16(b: &[u8], at: usize) -> u16 {
    u16::from_le_bytes([b[at], b[at + 1]])
}

fn le32(b: &[u8], at: usize) -> u32 {
    u32::from_le_bytes(b[at..at + 4].try_into().unwrap())
}

fn le64(b: &[u8], at: usize) -> u64 {
    u64::from_le_bytes(b[at..at + 8].try_into().unwrap())
}

fn put16(b: &mut [u8], at: usize, v: u16) {
    b[at..at + 2].copy_from_slice(&v.to_le_bytes());
}

fn put32(b: &mut [u8], at: usize, v: u32) {
    b[at..at + 4].copy_from_slice(&v.to_le_bytes());
}

fn put64(b: &mut [u8], at: usize, v: u64) {
    b[at..at + 8].copy_from_slice(&v.to_le_bytes());
}

fn align(v: usize, a: usize) -> usize {
    v.div_ceil(a) * a
}

/// UBIFS's node checksum: CRC-32 from 0xffffffff, not inverted at the end (as UBI's).
fn crc32(data: &[u8]) -> u32 {
    !crate::allwinner::crc32(data)
}

/// The LEB properties tree's checksum: Linux's crc16 (polynomial 0x8005, reflected) from 0xffff.
fn crc16(data: &[u8]) -> u16 {
    let mut crc = 0xffffu16;
    for &b in data {
        crc ^= b as u16;
        for _ in 0..8 {
            crc = if crc & 1 != 0 { (crc >> 1) ^ 0xa001 } else { crc >> 1 };
        }
    }
    crc
}

/// The hash of a name in directory and attribute keys (reiserfs's "r5"); 0, 1 and 2 are kept
/// for ".", ".." and the end of a directory listing.
fn r5(name: &[u8]) -> u32 {
    let mut a = 0u32;
    for &c in name {
        let c = c as i8 as i32;
        a = a.wrapping_add((c << 4) as u32);
        a = a.wrapping_add((c >> 4) as u32);
        a = a.wrapping_mul(11);
    }
    mask_hash(a)
}

/// The other hash a superblock may name, for testing: the first four bytes of the name.
fn test_hash(name: &[u8]) -> u32 {
    let mut b = [0u8; 4];
    let n = name.len().min(4);
    b[..n].copy_from_slice(&name[..n]);
    mask_hash(u32::from_le_bytes(b))
}

fn mask_hash(h: u32) -> u32 {
    let h = h & 0x1fff_ffff;
    if h <= 2 {
        h + 3
    } else {
        h
    }
}

/// A key: the inode number, then three bits of type and 29 of hash or block number. Ordered as
/// the index orders them.
#[derive(Clone, Copy, PartialEq, Eq, PartialOrd, Ord, Hash, Debug)]
pub struct Key {
    inum: u32,
    rest: u32,
}

impl Key {
    fn new(inum: u32, kind: u32, value: u32) -> Key {
        Key { inum, rest: kind << 29 | (value & 0x1fff_ffff) }
    }
    fn ino(inum: u32) -> Key {
        Key::new(inum, K_INO, 0)
    }
    fn kind(&self) -> u32 {
        self.rest >> 29
    }
    fn value(&self) -> u32 {
        self.rest & 0x1fff_ffff
    }
    fn hashed(&self) -> bool {
        matches!(self.kind(), K_DENT | K_XENT)
    }
    fn read(b: &[u8], at: usize) -> Key {
        Key { inum: le32(b, at), rest: le32(b, at + 4) }
    }
    fn write(&self, b: &mut [u8], at: usize) {
        put32(b, at, self.inum);
        put32(b, at + 4, self.rest);
    }
}

/// Fills in a node's common header (the node is the whole of `node`) and its checksum.
fn seal(node: &mut [u8], kind: u8, sqnum: u64, group: u8) {
    put32(node, 0, MAGIC);
    put64(node, 8, sqnum);
    put32(node, 16, node.len() as u32);
    node[20] = kind;
    node[21] = group;
    node[22] = 0;
    node[23] = 0;
    let crc = crc32(&node[8..]);
    put32(node, 4, crc);
}

/// The lengths a node of each kind may have (the kernel's checks).
fn length_ok(kind: u8, len: usize, leb_size: usize) -> bool {
    match kind {
        N_INO => (INO_SZ..=INO_SZ + MAX_INO_DATA).contains(&len),
        N_DATA => (DATA_SZ..=DATA_SZ + BLOCK).contains(&len),
        N_DENT | N_XENT => (DENT_SZ..=DENT_SZ + MAX_NLEN + 1).contains(&len),
        N_TRUN => len == TRUN_SZ,
        N_PAD => len == PAD_SZ,
        N_SB => len == SB_SZ,
        N_MST => len == MST_SZ,
        N_REF => len == REF_SZ,
        N_IDX => len >= IDX_SZ + BRANCH && len <= leb_size,
        N_CS => len == CS_SZ,
        N_ORPH => len >= CS_SZ + 8 && len <= leb_size,
        _ => false,
    }
}

/// The node at `offs` of a LEB, checked (magic, kind, length, checksum): (kind, length).
fn node_at(leb: &[u8], offs: usize) -> Option<(u8, usize)> {
    if offs % 8 != 0 || offs + CH > leb.len() || le32(leb, offs) != MAGIC {
        return None;
    }
    let (kind, len) = (leb[offs + 20], le32(leb, offs + 16) as usize);
    if kind >= N_TYPES || !length_ok(kind, len, leb.len()) || offs + len > leb.len() {
        return None;
    }
    (le32(leb, offs + 4) == crc32(&leb[offs + 8..offs + len])).then_some((kind, len))
}

#[derive(Clone, Copy, Debug)]
struct Scanned {
    offs: usize,
    kind: u8,
    len: usize,
    sqnum: u64,
    group: u8,
}

/// The nodes of a LEB from `from` on, as the kernel's scan finds them: padding skipped, up to
/// the empty space. The flag: whether it ended cleanly (empty space all ff, or the LEB's end).
fn scan(leb: &[u8], from: usize) -> (Vec<Scanned>, bool) {
    let mut out = Vec::new();
    let mut offs = from;
    loop {
        if offs >= leb.len() {
            return (out, offs == leb.len());
        }
        if offs + 4 > leb.len() {
            return (out, false);
        }
        let magic = le32(leb, offs);
        if magic == 0xffff_ffff {
            return (out, leb[offs..].iter().all(|&b| b == 0xff));
        }
        if magic != MAGIC {
            // padding bytes, too few for a padding node
            let n = leb[offs..].iter().take_while(|&&b| b == 0xce).count();
            if n == 0 || n % 8 != 0 {
                return (out, false);
            }
            offs += n;
            continue;
        }
        let Some((kind, len)) = node_at(leb, offs) else { return (out, false) };
        if kind == N_PAD {
            let pad = le32(leb, offs + CH) as usize;
            if offs + len + pad > leb.len() || (len + pad) % 8 != 0 {
                return (out, false);
            }
            offs += len + pad;
            continue;
        }
        out.push(Scanned { offs, kind, len, sqnum: le64(leb, offs + 8), group: leb[offs + 21] });
        offs = align(offs + len, 8);
    }
}

// ---- LZO (LZO1X, the stream Linux's lzo1x_decompress_safe takes), read here in plain Rust:
// a damaged stream is an error, never a read out of bounds

fn lzo_decompress(src: &[u8], want: usize) -> Result<Vec<u8>> {
    let bad = || anyhow!("damaged LZO data");
    let mut out: Vec<u8> = Vec::with_capacity(want);
    let mut ip = 0usize;
    let byte = |ip: &mut usize| -> Result<usize> {
        let b = *src.get(*ip).ok_or_else(bad)?;
        *ip += 1;
        Ok(b as usize)
    };
    // a length that goes on in bytes of zeroes: `bits` of the instruction, all zero, mean more
    let extend = |ip: &mut usize, base: usize| -> Result<usize> {
        let mut n = base;
        loop {
            let b = *src.get(*ip).ok_or_else(bad)?;
            *ip += 1;
            if b != 0 {
                return Ok(n + b as usize);
            }
            n += 255;
            if n > want + 255 {
                return Err(bad());
            }
        }
    };
    let literals = |ip: &mut usize, out: &mut Vec<u8>, n: usize| -> Result<()> {
        let s = src.get(*ip..*ip + n).ok_or_else(bad)?;
        if out.len() + n > want {
            return Err(bad());
        }
        out.extend_from_slice(s);
        *ip += n;
        Ok(())
    };
    let copy = |out: &mut Vec<u8>, dist: usize, n: usize| -> Result<()> {
        if dist == 0 || dist > out.len() || out.len() + n > want {
            return Err(bad());
        }
        let from = out.len() - dist;
        for i in 0..n {
            let b = out[from + i];
            out.push(b);
        }
        Ok(())
    };
    let mut version = 0u8;
    if src.len() >= 5 && src[0] == 17 {
        version = src[1];
        ip = 2;
    }
    // literals copied by the instruction before: 0, 1-3, or 4 for "a run of literals"
    let mut state = 0usize;
    if ip < src.len() && src[ip] > 17 {
        let t = src[ip] as usize - 17;
        ip += 1;
        literals(&mut ip, &mut out, t)?;
        state = if t < 4 { t } else { 4 };
    }
    loop {
        let t = byte(&mut ip)?;
        let (len, dist, next);
        if t < 16 {
            if state == 0 {
                let n = if t == 0 { extend(&mut ip, 15)? } else { t } + 3;
                literals(&mut ip, &mut out, n)?;
                state = 4;
                continue;
            }
            let h = byte(&mut ip)?;
            next = t & 3;
            if state < 4 {
                len = 2;
                dist = (h << 2) + (t >> 2) + 1;
            } else {
                len = 3;
                dist = (h << 2) + (t >> 2) + 2049;
            }
        } else if t < 32 {
            let mut n = t & 7;
            if n == 0 {
                n = extend(&mut ip, 7)?;
            }
            let d = byte(&mut ip)? | byte(&mut ip)? << 8;
            if version > 0 && t & 8 != 0 && (d & 0xfffc) == 0xfffc {
                // (LZO-RLE) a run of zeroes
                let run = ((n & 7) | byte(&mut ip)? << 3) + 4;
                if out.len() + run > want {
                    return Err(bad());
                }
                out.resize(out.len() + run, 0);
                next = d & 3;
                literals(&mut ip, &mut out, next)?;
                state = next;
                continue;
            }
            let far = ((t & 8) << 11) + (d >> 2);
            if far == 0 {
                // the end of the stream
                if ip != src.len() || out.len() != want {
                    return Err(bad());
                }
                return Ok(out);
            }
            len = n + 2;
            dist = far + 16384;
            next = d & 3;
        } else if t < 64 {
            let n = if t & 31 == 0 { extend(&mut ip, 31)? } else { t & 31 };
            let d = byte(&mut ip)? | byte(&mut ip)? << 8;
            len = n + 2;
            dist = (d >> 2) + 1;
            next = d & 3;
        } else {
            let h = byte(&mut ip)?;
            len = if t < 128 { 3 + ((t >> 5) & 1) } else { 5 + ((t >> 5) & 3) };
            dist = (h << 3) + ((t >> 2) & 7) + 1;
            next = t & 3;
        }
        copy(&mut out, dist, len)?;
        literals(&mut ip, &mut out, next)?;
        state = next;
    }
}

/// LZO1X-1 as Linux's crypto "lzo" (the code is Linux's, in the rust-lzo crate).
fn lzo_compress(data: &[u8]) -> Option<Vec<u8>> {
    let mut out = Vec::with_capacity(rust_lzo::worst_compress(data.len()));
    let mut ctx = rust_lzo::LZOContext::new();
    (ctx.compress(data, &mut out) == rust_lzo::LZOError::OK).then_some(out)
}

/// A block's data as stored, made plain.
fn decompress(compr: u16, data: &[u8], size: usize) -> Result<Vec<u8>> {
    let out = match compr {
        COMPR_NONE => data.to_vec(),
        COMPR_LZO => lzo_decompress(data, size)?,
        COMPR_ZLIB => {
            use std::io::Read;
            let mut out = Vec::with_capacity(size);
            flate2::read::DeflateDecoder::new(data).take(size as u64 + 1).read_to_end(&mut out).map_err(|_| anyhow!("damaged zlib data"))?;
            out
        }
        COMPR_ZSTD => bail!("data compressed with zstd, which this program does not read"),
        c => bail!("unknown compressor {c}"),
    };
    if out.len() != size {
        bail!("a data block uncompresses to {} bytes, not {size}", out.len());
    }
    Ok(out)
}

// ---- reading

/// What the superblock says.
#[derive(Clone, Debug, PartialEq)]
pub struct Super {
    pub key_hash: u8,
    pub flags: u32,
    pub min_io: u32,
    pub leb_size: u32,
    pub leb_cnt: u32,
    pub max_leb_cnt: u32,
    pub max_bud_bytes: u64,
    pub log_lebs: u32,
    pub lpt_lebs: u32,
    pub orph_lebs: u32,
    pub jhead_cnt: u32,
    pub fanout: u32,
    pub lsave_cnt: u32,
    pub fmt_version: u32,
    pub default_compr: u16,
    pub rp_uid: u32,
    pub rp_gid: u32,
    pub rp_size: u64,
    pub time_gran: u32,
    pub uuid: [u8; 16],
}

impl Super {
    fn parse(n: &[u8]) -> Super {
        Super {
            key_hash: n[26],
            flags: le32(n, 28),
            min_io: le32(n, 32),
            leb_size: le32(n, 36),
            leb_cnt: le32(n, 40),
            max_leb_cnt: le32(n, 44),
            max_bud_bytes: le64(n, 48),
            log_lebs: le32(n, 56),
            lpt_lebs: le32(n, 60),
            orph_lebs: le32(n, 64),
            jhead_cnt: le32(n, 68),
            fanout: le32(n, 72),
            lsave_cnt: le32(n, 76),
            fmt_version: le32(n, 80),
            default_compr: le16(n, 84),
            rp_uid: le32(n, 88),
            rp_gid: le32(n, 92),
            rp_size: le64(n, 96),
            time_gran: le32(n, 104),
            uuid: n[108..124].try_into().unwrap(),
        }
    }

    fn main_first(&self) -> u32 {
        3u32.saturating_add(self.log_lebs).saturating_add(self.lpt_lebs).saturating_add(self.orph_lebs)
    }

    /// The checks the kernel makes (sb.c validate_sb), and what this program cannot do.
    fn check(&self, n: &[u8], volume_lebs: u32) -> Result<()> {
        if self.flags & SB_AUTHENTICATION != 0 {
            bail!("an authenticated UBIFS, which this program does not handle");
        }
        if self.flags & SB_ENCRYPTION != 0 {
            bail!("a UBIFS with encryption, which this program does not handle");
        }
        if self.flags & !(SB_BIGLPT | SB_SPACE_FIXUP | SB_DOUBLE_HASH) != 0 {
            bail!("UBIFS features unknown to this program ({:#x})", self.flags);
        }
        if n[27] != 0 || self.key_hash > 1 {
            bail!("a UBIFS key format unknown to this program");
        }
        if !(3..=5).contains(&self.fmt_version) || le32(n, 124) > 0 {
            bail!("UBIFS format version {} (this program knows 3 to 5)", self.fmt_version);
        }
        let leb = self.leb_size as usize;
        if !self.min_io.is_power_of_two() || self.min_io < 8 || self.min_io > self.leb_size || leb % self.min_io as usize != 0 {
            bail!("a minimal I/O unit of {} bytes", self.min_io);
        }
        if self.log_lebs < 2 || self.lpt_lebs < 2 || self.orph_lebs < 1 || self.jhead_cnt < 1 || self.fanout < 3
            || idx_size(self.fanout as usize) > leb || self.max_leb_cnt < self.leb_cnt || self.max_leb_cnt > 1 << 20
            || self.lsave_cnt > 1 << 20
            || self.leb_cnt < self.main_first() + 9 || self.leb_cnt > volume_lebs || self.default_compr > COMPR_ZSTD
            || self.time_gran == 0 || self.time_gran > 1_000_000_000 {
            bail!("a UBIFS superblock that does not make sense (or a volume too small for it)");
        }
        Ok(())
    }
}

/// The newest master node.
#[derive(Clone, Debug)]
pub struct Master {
    pub sqnum: u64,
    pub highest_inum: u64,
    pub cmt_no: u64,
    pub flags: u32,
    pub log_lnum: u32,
    pub root: (u32, u32, u32),
    pub gc_lnum: u32,
    pub ihead: (u32, u32),
    pub index_size: u64,
    pub lpt: (u32, u32),
    pub nhead: (u32, u32),
    pub ltab: (u32, u32),
    pub lsave: (u32, u32),
    /// free, dirty, used, dead and dark bytes of the main area
    pub totals: [u64; 5],
    pub lscan_lnum: u32,
    pub empty_lebs: u32,
    pub idx_lebs: u32,
    pub leb_cnt: u32,
}

impl Master {
    fn parse(n: &[u8]) -> Master {
        let p = |at: usize| (le32(n, at), le32(n, at + 4));
        Master {
            sqnum: le64(n, 8),
            highest_inum: le64(n, 24),
            cmt_no: le64(n, 32),
            flags: le32(n, 40),
            log_lnum: le32(n, 44),
            root: (le32(n, 48), le32(n, 52), le32(n, 56)),
            gc_lnum: le32(n, 60),
            ihead: p(64),
            index_size: le64(n, 72),
            totals: [le64(n, 80), le64(n, 88), le64(n, 96), le64(n, 104), le64(n, 112)],
            lpt: p(120),
            nhead: p(128),
            ltab: p(136),
            lsave: p(144),
            lscan_lnum: le32(n, 152),
            empty_lebs: le32(n, 156),
            idx_lebs: le32(n, 160),
            leb_cnt: le32(n, 164),
        }
    }
}

/// Where a node is.
#[derive(Clone, Copy, Debug, PartialEq)]
struct Zbr {
    lnum: u32,
    offs: u32,
    len: u32,
}

/// An inode as its node says it.
#[derive(Clone, Debug, Default)]
pub struct Inode {
    pub inum: u64,
    pub creat_sqnum: u64,
    pub size: u64,
    pub atime: (u64, u32),
    pub ctime: (u64, u32),
    pub mtime: (u64, u32),
    pub nlink: u32,
    pub uid: u32,
    pub gid: u32,
    pub mode: u32,
    pub flags: u32,
    pub compr_type: u16,
    /// what is kept in the node itself: a symbolic link's target, a device's number, an
    /// extended attribute's value
    pub data: Vec<u8>,
}

impl Inode {
    fn parse(n: &[u8]) -> Result<Inode> {
        let data_len = le32(n, 112) as usize;
        if INO_SZ + data_len != n.len() {
            bail!("an inode node of the wrong length");
        }
        Ok(Inode {
            inum: le32(n, CH) as u64,
            creat_sqnum: le64(n, 40),
            size: le64(n, 48),
            atime: (le64(n, 56), le32(n, 80)),
            ctime: (le64(n, 64), le32(n, 84)),
            mtime: (le64(n, 72), le32(n, 88)),
            nlink: le32(n, 92),
            uid: le32(n, 96),
            gid: le32(n, 100),
            mode: le32(n, 104),
            flags: le32(n, 108),
            compr_type: le16(n, 132),
            data: n[INO_SZ..].to_vec(),
        })
    }

    pub fn is_dir(&self) -> bool {
        self.mode & S_IFMT == S_IFDIR
    }
}

/// A replayed journal node, to be put over the index in the order of the sequence numbers.
struct Replay {
    sqnum: u64,
    key: Key,
    name: Vec<u8>,
    at: Zbr,
    deletion: bool,
    kind: u8,
    /// inode: its size; data: the end of its block; truncation: the new size
    new_size: u64,
    old_size: u64,
}

/// A UBIFS volume read: the index with the journal replayed over it.
pub struct Fs {
    vol: Vec<u8>,
    pub sb: Super,
    pub master: Master,
    /// every node in the file system by key (and name, for directory and attribute entries)
    tnc: BTreeMap<(Key, Vec<u8>), Zbr>,
    /// the highest sequence number and inode number seen
    pub max_sqnum: u64,
    pub highest_inum: u64,
    /// nodes taken from the journal, and whether the volume was in use when it was let go of
    pub replayed: usize,
    pub unclean: bool,
    hash: fn(&[u8]) -> u32,
    /// inodes whose data reaches further than their size says (after a power cut): the size
    /// the kernel gives them at its next mount
    sizes: HashMap<u64, u64>,
}

/// A volume that holds no file system yet (all ff: never formatted, or formatted away).
pub fn is_empty(vol: &[u8]) -> bool {
    vol.iter().all(|&b| b == 0xff)
}

/// The superblock of a volume, if it has one.
pub fn superblock(vol: &[u8], leb_size: usize) -> Option<Super> {
    let leb0 = vol.get(..leb_size)?;
    let (kind, _) = node_at(leb0, 0)?;
    (kind == N_SB).then(|| Super::parse(&leb0[..SB_SZ]))
}

impl Fs {
    /// Reads a volume: `vol` its whole contents (unmapped erase blocks as ff), in logical
    /// erase blocks of `leb_size` bytes.
    pub fn read(vol: Vec<u8>, leb_size: usize) -> Result<Fs> {
        if leb_size < 15 * 1024 || leb_size % 8 != 0 || vol.len() % leb_size != 0 {
            bail!("not a UBI volume's contents");
        }
        let lebs = (vol.len() / leb_size) as u32;
        if is_empty(&vol) {
            bail!("the volume holds no file system yet");
        }
        let sb_node = vol.get(..SB_SZ).filter(|_| node_at(&vol[..leb_size], 0) == Some((N_SB, SB_SZ)))
            .ok_or_else(|| anyhow!("no UBIFS superblock"))?;
        let sb = Super::parse(sb_node);
        if sb.leb_size as usize != leb_size {
            bail!("the UBIFS was made for erase blocks of {} bytes, the volume has {leb_size}", sb.leb_size);
        }
        sb.check(sb_node, lebs)?;
        let hash: fn(&[u8]) -> u32 = if sb.key_hash == 0 { r5 } else { test_hash };
        let master = Self::find_master(&vol, leb_size)?;
        let mut fs = Fs { vol, master: master.clone(), tnc: BTreeMap::new(), max_sqnum: master.sqnum, highest_inum: master.highest_inum,
                          replayed: 0, unclean: master.flags & MST_DIRTY != 0, sb, hash, sizes: HashMap::new() };
        fs.check_master()?;
        fs.read_index().context("the index")?;
        fs.replay().context("the journal")?;
        Ok(fs)
    }

    fn leb(&self, lnum: u32) -> Result<&[u8]> {
        if lnum >= self.sb.leb_cnt {
            bail!("a reference to erase block {lnum}, beyond the file system");
        }
        let at = lnum as usize * self.sb.leb_size as usize;
        Ok(&self.vol[at..at + self.sb.leb_size as usize])
    }

    /// The last master node of each of the two master erase blocks; the newer if they differ
    /// (a power cut between the two writes).
    fn find_master(vol: &[u8], leb_size: usize) -> Result<Master> {
        let mut best: Option<&[u8]> = None;
        for lnum in 1..3 {
            let leb = &vol[lnum * leb_size..(lnum + 1) * leb_size];
            let (nodes, _) = scan(leb, 0);
            if let Some(n) = nodes.iter().rev().find(|n| n.kind == N_MST) {
                let node = &leb[n.offs..n.offs + n.len];
                if best.map(|b| le64(b, 8) < n.sqnum).unwrap_or(true) {
                    best = Some(node);
                }
            }
        }
        Ok(Master::parse(best.ok_or_else(|| anyhow!("no UBIFS master node"))?))
    }

    fn check_master(&self) -> Result<()> {
        let (m, s) = (&self.master, &self.sb);
        let log_last = LOG_LNUM + s.log_lebs;
        if m.log_lnum < LOG_LNUM || m.log_lnum >= log_last || m.root.0 < s.main_first() || m.root.0 >= s.leb_cnt
            || m.root.1 % 8 != 0 || m.root.1 as usize + m.root.2 as usize > s.leb_size as usize || m.cmt_no >= m.sqnum.max(1) {
            bail!("a master node that does not make sense");
        }
        Ok(())
    }

    /// A node, checked, of the kind its key says.
    fn node(&self, at: Zbr, kind: u8) -> Result<&[u8]> {
        let leb = self.leb(at.lnum)?;
        let offs = at.offs as usize;
        match node_at(leb, offs) {
            Some((k, len)) if k == kind && len == at.len as usize => Ok(&leb[offs..offs + len]),
            _ => bail!("no sound node where one is expected (erase block {}, offset {})", at.lnum, at.offs),
        }
    }

    fn leaf_kind(key: &Key) -> u8 {
        match key.kind() {
            K_INO => N_INO,
            K_DATA => N_DATA,
            K_DENT => N_DENT,
            _ => N_XENT,
        }
    }

    /// A directory or attribute entry node, checked as the kernel does: (name, inode, type).
    fn entry(n: &[u8]) -> Result<(Vec<u8>, u64, u8)> {
        let nlen = le16(n, 50) as usize;
        let (inum, kind) = (le64(n, 40), n[49]);
        if n.len() != DENT_SZ + nlen + 1 || nlen > MAX_NLEN || n[DENT_SZ + nlen] != 0 || kind > IT_SOCK || inum > u32::MAX as u64 {
            bail!("a damaged directory entry");
        }
        let name = n[DENT_SZ..DENT_SZ + nlen].to_vec();
        if name.contains(&0) || name.contains(&b'/') {
            bail!("a damaged directory entry");
        }
        Ok((name, inum, kind))
    }

    /// The whole index into `tnc`, from the root the master node names.
    fn read_index(&mut self) -> Result<()> {
        let (lnum, offs, len) = self.master.root;
        let mut stack = vec![(Zbr { lnum, offs, len }, None::<u16>)];
        // every index node is read once at most: a damaged tree cannot make this go on for ever
        let mut budget = self.vol.len() / (IDX_SZ + BRANCH) + 1;
        let mut tnc = BTreeMap::new();
        while let Some((at, level)) = stack.pop() {
            budget = budget.checked_sub(1).ok_or_else(|| anyhow!("an index that does not end"))?;
            let n = self.node(at, N_IDX)?;
            let (count, lvl) = (le16(n, CH) as usize, le16(n, CH + 2));
            if count == 0 || count > self.sb.fanout as usize || n.len() != idx_size(count) || lvl > 512 || level.is_some_and(|l| l != lvl) {
                bail!("a damaged index node (erase block {}, offset {})", at.lnum, at.offs);
            }
            let mut last: Option<Key> = None;
            for i in 0..count {
                let b = IDX_SZ + i * BRANCH;
                let child = Zbr { lnum: le32(n, b), offs: le32(n, b + 4), len: le32(n, b + 8) };
                let key = Key::read(n, b + 12);
                if child.lnum < self.sb.main_first() || child.lnum >= self.sb.leb_cnt || child.offs % 8 != 0
                    || child.offs as usize + child.len as usize > self.sb.leb_size as usize || key.kind() > K_XENT
                    || last.is_some_and(|l| l > key || (l == key && !key.hashed())) {
                    bail!("a damaged index node (erase block {}, offset {})", at.lnum, at.offs);
                }
                last = Some(key);
                if lvl > 0 {
                    stack.push((child, Some(lvl - 1)));
                    continue;
                }
                let leaf = self.node(child, Self::leaf_kind(&key))?;
                if Key::read(leaf, CH) != key {
                    bail!("an index entry and its node disagree (erase block {}, offset {})", child.lnum, child.offs);
                }
                let name = if key.hashed() { Self::entry(leaf)?.0 } else { Vec::new() };
                tnc.insert((key, name), child);
            }
        }
        self.tnc = tnc;
        Ok(())
    }

    /// The journal: the erase blocks the log names ("buds") from where it names them, their
    /// nodes put over the index in the order they were written (replay.c).
    fn replay(&mut self) -> Result<()> {
        let s = self.sb.clone();
        let (log_first, log_lebs) = (LOG_LNUM, s.log_lebs);
        let (mut max_sqnum, mut highest, mut unclean) = (self.max_sqnum, self.highest_inum, self.unclean);
        let mut lnum = self.master.log_lnum;
        let mut cs_sqnum: Option<u64> = None;
        let mut buds: Vec<(u32, u32)> = Vec::new();
        loop {
            let leb = self.leb(lnum)?;
            let (nodes, _) = scan(leb, 0);
            let Some(first) = nodes.first() else {
                if cs_sqnum.is_none() {
                    bail!("the log has no commit start");
                }
                break;
            };
            let cs = match cs_sqnum {
                None => {
                    if first.kind != N_CS || le64(leb, first.offs + CH) != self.master.cmt_no || first.offs != 0 {
                        bail!("the log does not begin with this commit's start");
                    }
                    cs_sqnum = Some(first.sqnum);
                    first.sqnum
                }
                Some(c) => c,
            };
            if first.sqnum < cs {
                break; // an older log erase block: the end of the log
            }
            if first.offs != 0 {
                bail!("a log erase block that does not begin at its start");
            }
            for n in &nodes {
                if n.sqnum < cs {
                    bail!("an old node in the log");
                }
                match n.kind {
                    N_REF => {
                        let r = &leb[n.offs..n.offs + n.len];
                        let (bl, bo, jhead) = (le32(r, CH), le32(r, CH + 4), le32(r, CH + 8));
                        if bl < s.main_first() || bl >= s.leb_cnt || bo as usize >= s.leb_size as usize || bo % s.min_io != 0 || jhead >= s.jhead_cnt + 2 {
                            bail!("a damaged reference in the log");
                        }
                        if !buds.iter().any(|&(l, _)| l == bl) {
                            buds.push((bl, bo));
                        }
                        max_sqnum = max_sqnum.max(n.sqnum);
                    }
                    N_CS if n.offs == 0 => {}
                    _ => bail!("an unexpected node in the log"),
                }
            }
            lnum = log_first + (lnum - log_first + 1) % log_lebs;
            if lnum == self.master.log_lnum {
                break;
            }
        }
        let mut entries = Vec::new();
        for &(bl, bo) in &buds {
            let leb = self.leb(bl)?;
            let (mut nodes, clean) = scan(leb, bo as usize);
            if !clean {
                unclean = true;
            }
            // a group of nodes (an operation's) cut short by the power going: left out
            if let Some(cut) = nodes.iter().rposition(|n| n.group != GROUP_IN) {
                if nodes[cut].group == GROUP_NONE || nodes[cut].group == GROUP_LAST {
                    nodes.truncate(cut + 1);
                }
            } else {
                nodes.clear();
            }
            for n in nodes {
                let node = &leb[n.offs..n.offs + n.len];
                let at = Zbr { lnum: bl, offs: n.offs as u32, len: n.len as u32 };
                max_sqnum = max_sqnum.max(n.sqnum);
                let key = if n.kind == N_TRUN { Key::ino(le32(node, CH)) } else { Key::read(node, CH) };
                let mut e = Replay { sqnum: n.sqnum, key, name: Vec::new(), at, deletion: false, kind: n.kind, new_size: 0, old_size: 0 };
                match n.kind {
                    N_INO if key.kind() == K_INO => {
                        e.deletion = le32(node, 92) == 0;
                        e.new_size = le64(node, 48);
                        highest = highest.max(key.inum as u64);
                    }
                    N_DATA if key.kind() == K_DATA => {
                        e.new_size = key.value() as u64 * BLOCK as u64 + le32(node, CH + 16) as u64;
                    }
                    N_DENT | N_XENT if key.kind() == if n.kind == N_DENT { K_DENT } else { K_XENT } => {
                        let (name, inum, _) = Self::entry(node)?;
                        e.deletion = inum == 0;
                        e.name = name;
                    }
                    N_TRUN => {
                        let (old, new) = (le64(node, 40), le64(node, 48));
                        if old <= new {
                            bail!("a damaged truncation node");
                        }
                        (e.old_size, e.new_size) = (old, new);
                    }
                    N_PAD | N_CS | N_REF => continue,
                    _ => bail!("an unexpected node in the journal (erase block {bl}, offset {})", n.offs),
                }
                entries.push(e);
            }
        }
        entries.sort_by_key(|e| e.sqnum);
        (self.max_sqnum, self.highest_inum, self.unclean) = (max_sqnum, highest, unclean);
        self.replayed = entries.len();
        // the inodes whose last word in the journal is that they are gone
        let mut last_ino: HashMap<u32, bool> = HashMap::new();
        for e in &entries {
            if e.kind == N_INO {
                last_ino.insert(e.key.inum, e.deletion);
            }
        }
        // sizes as the kernel puts them right after a power cut (recovery.c): an inode's data
        // may have reached the journal without the inode's new size
        let mut sizes: BTreeMap<u32, (u64, u64, bool)> = BTreeMap::new(); // i_size, d_size, inode seen
        for e in &entries {
            let inum = e.key.inum;
            match e.kind {
                N_INO if e.deletion => {
                    if !last_ino.get(&inum).copied().unwrap_or(true) {
                        // linked again later: kept (inode_still_linked)
                    } else {
                        self.remove_ino(inum)?;
                    }
                }
                N_INO | N_DATA => {
                    self.tnc.insert((e.key, Vec::new()), e.at);
                }
                N_DENT | N_XENT => {
                    if e.deletion {
                        self.tnc.remove(&(e.key, e.name.clone()));
                    } else {
                        self.tnc.insert((e.key, e.name.clone()), e.at);
                    }
                }
                _ => {
                    // truncation: the blocks wholly beyond the new size go
                    let first = e.new_size.div_ceil(BLOCK as u64);
                    let last = (e.old_size - 1) / BLOCK as u64;
                    if first <= last {
                        let lo = (Key::new(inum, K_DATA, first.min(0x1fff_ffff) as u32), Vec::new());
                        let hi = (Key::new(inum, K_DATA, last.min(0x1fff_ffff) as u32), Vec::new());
                        let gone: Vec<_> = self.tnc.range(lo..=hi).map(|(k, _)| k.clone()).collect();
                        for k in gone {
                            self.tnc.remove(&k);
                        }
                    }
                }
            }
            if self.unclean {
                match e.kind {
                    N_INO if e.deletion => drop(sizes.remove(&inum)),
                    N_INO => {
                        let s = sizes.entry(inum).or_insert((e.new_size, 0, true));
                        s.0 = e.new_size;
                        s.2 = true;
                    }
                    N_DATA => {
                        let s = sizes.entry(inum).or_insert((0, 0, false));
                        s.1 = s.1.max(e.new_size);
                    }
                    N_TRUN => {
                        if let Some(s) = sizes.get_mut(&inum) {
                            s.1 = e.new_size;
                        }
                    }
                    _ => {}
                }
            }
        }
        let mut sized = HashMap::new();
        for (inum, (mut i_size, d_size, seen)) in sizes {
            if !seen {
                match self.inode(inum as u64) {
                    Ok(i) => i_size = i.size,
                    Err(_) => {
                        // data with no inode
                        self.remove_ino(inum)?;
                        continue;
                    }
                }
            }
            if i_size < d_size {
                sized.insert(inum as u64, d_size);
            }
        }
        self.sizes = sized;
        Ok(())
    }

    /// An inode and all that is its: entries, data, attributes (tnc.c ubifs_tnc_remove_ino).
    fn remove_ino(&mut self, inum: u32) -> Result<()> {
        let lo = (Key::new(inum, K_XENT, 0), Vec::new());
        let hi = (Key { inum, rest: u32::MAX }, Vec::new());
        let xents: Vec<Zbr> = self.tnc.range(lo..=hi).filter(|(k, _)| k.0.kind() == K_XENT).map(|(_, z)| *z).collect();
        for z in xents {
            if let Ok(n) = self.node(z, N_XENT) {
                let x = le64(n, 40) as u32;
                self.remove_range(x);
            }
        }
        self.remove_range(inum);
        Ok(())
    }

    fn remove_range(&mut self, inum: u32) {
        let lo = (Key::new(inum, 0, 0), Vec::new());
        let gone: Vec<_> = self.tnc.range(lo..).take_while(|(k, _)| k.0.inum == inum).map(|(k, _)| k.clone()).collect();
        for k in gone {
            self.tnc.remove(&k);
        }
    }
}

/// What a directory listing gives of an entry.
#[derive(Clone, Debug, PartialEq)]
pub struct DirEntry {
    pub name: Vec<u8>,
    pub inum: u64,
    /// the inode's type as the entry says it (IT_REG, IT_DIR, IT_LNK ...)
    pub kind: u8,
}

impl DirEntry {
    pub fn is_dir(&self) -> bool {
        self.kind == IT_DIR
    }
    pub fn is_link(&self) -> bool {
        self.kind == IT_LNK
    }
}

/// Files larger than this are not read whole (a damaged size must not take all memory).
const READ_LIMIT: u64 = 1 << 30;

fn path_parts(path: &str) -> impl Iterator<Item = &str> {
    path.split('/').filter(|p| !p.is_empty() && *p != ".")
}

impl Fs {
    /// An inode, with its size as the kernel will have it.
    pub fn inode(&self, inum: u64) -> Result<Inode> {
        let z = self.tnc.get(&(Key::ino(inum as u32), Vec::new())).ok_or_else(|| anyhow!("no inode {inum}"))?;
        let mut i = Inode::parse(self.node(*z, N_INO)?)?;
        if i.inum != inum {
            bail!("inode {inum}: its node says it is {}", i.inum);
        }
        if let Some(&s) = self.sizes.get(&inum) {
            i.size = s;
        }
        Ok(i)
    }

    /// A directory's entries (or, `xattrs`, an inode's attribute entries): (name, inode, type).
    fn entries(&self, inum: u64, xattrs: bool) -> Result<Vec<(Vec<u8>, u64, u8)>> {
        let (kind, node) = if xattrs { (K_XENT, N_XENT) } else { (K_DENT, N_DENT) };
        let lo = (Key::new(inum as u32, kind, 0), Vec::new());
        let hi = (Key { inum: inum as u32, rest: (kind + 1) << 29 }, Vec::new());
        let mut out = Vec::new();
        for (_, z) in self.tnc.range(lo..hi) {
            out.push(Self::entry(self.node(*z, node)?)?);
        }
        Ok(out)
    }

    /// The inode number at a path ("/" or "" is the root).
    pub fn lookup(&self, path: &str) -> Result<u64> {
        let mut at = ROOT_INO as u64;
        for part in path_parts(path) {
            if !self.inode(at)?.is_dir() {
                bail!("{path}: not a directory on the way");
            }
            let name = part.as_bytes().to_vec();
            let key = Key::new(at as u32, K_DENT, (self.hash)(&name));
            let z = self.tnc.get(&(key, name)).ok_or_else(|| anyhow!("{path}: no such file"))?;
            at = Self::entry(self.node(*z, N_DENT)?)?.1;
        }
        Ok(at)
    }

    pub fn stat(&self, path: &str) -> Result<Inode> {
        self.inode(self.lookup(path)?)
    }

    pub fn exists(&self, path: &str) -> bool {
        self.lookup(path).is_ok()
    }

    /// A directory's entries, by name.
    pub fn list(&self, path: &str) -> Result<Vec<DirEntry>> {
        let inum = self.lookup(path)?;
        if !self.inode(inum)?.is_dir() {
            bail!("{path}: not a directory");
        }
        let mut out: Vec<DirEntry> = self.entries(inum, false)?.into_iter().map(|(name, inum, kind)| DirEntry { name, inum, kind }).collect();
        out.sort_by(|a, b| a.name.cmp(&b.name));
        Ok(out)
    }

    /// A regular file's contents.
    pub fn read_file(&self, path: &str) -> Result<Vec<u8>> {
        let i = self.stat(path)?;
        if i.mode & S_IFMT != S_IFREG {
            bail!("{path}: not a regular file");
        }
        self.data(&i)
    }

    fn data(&self, i: &Inode) -> Result<Vec<u8>> {
        if i.size > READ_LIMIT {
            bail!("a file of {} bytes: too large to read here", i.size);
        }
        let size = i.size as usize;
        let mut out = vec![0u8; size];
        let lo = (Key::new(i.inum as u32, K_DATA, 0), Vec::new());
        let hi = (Key::new(i.inum as u32, K_DENT, 0), Vec::new());
        for ((key, _), z) in self.tnc.range(lo..hi) {
            let at = key.value() as usize * BLOCK;
            if at >= size {
                break;
            }
            let n = self.node(*z, N_DATA)?;
            let len = le32(n, CH + 16) as usize;
            if len > BLOCK {
                bail!("a damaged data node");
            }
            let plain = decompress(le16(n, CH + 20), &n[DATA_SZ..], len)?;
            let take = plain.len().min(size - at);
            out[at..at + take].copy_from_slice(&plain[..take]);
        }
        Ok(out)
    }

    /// Where a symbolic link points.
    pub fn read_link(&self, path: &str) -> Result<String> {
        let i = self.stat(path)?;
        if i.mode & S_IFMT != S_IFLNK {
            bail!("{path}: not a symbolic link");
        }
        Ok(String::from_utf8_lossy(&i.data).to_string())
    }

    /// An inode's extended attributes: (name, value).
    pub fn xattrs(&self, inum: u64) -> Result<Vec<(Vec<u8>, Vec<u8>)>> {
        let mut out = Vec::new();
        for (name, x, _) in self.entries(inum, true)? {
            let xi = self.inode(x)?;
            if xi.flags & FL_XATTR == 0 {
                bail!("an extended attribute whose inode is not one");
            }
            out.push((name, xi.data));
        }
        Ok(out)
    }

    /// The whole file system as a tree to change and write back: everything reachable from
    /// the root, data as it is stored.
    pub fn to_tree(&self) -> Result<Tree> {
        let mut nodes = BTreeMap::new();
        let mut todo = vec![ROOT_INO as u64];
        let mut dirs_seen = HashSet::new();
        while let Some(inum) = todo.pop() {
            if nodes.contains_key(&inum) {
                continue;
            }
            let i = self.inode(inum)?;
            let content = match i.mode & S_IFMT {
                S_IFDIR => {
                    if !dirs_seen.insert(inum) {
                        bail!("a directory linked twice");
                    }
                    let mut d = BTreeMap::new();
                    for (name, child, _) in self.entries(inum, false)? {
                        d.insert(name, child);
                        todo.push(child);
                    }
                    Content::Dir(d)
                }
                S_IFREG => {
                    let mut blocks = BTreeMap::new();
                    let lo = (Key::new(inum as u32, K_DATA, 0), Vec::new());
                    let hi = (Key::new(inum as u32, K_DENT, 0), Vec::new());
                    for ((key, _), z) in self.tnc.range(lo..hi) {
                        if key.value() as u64 * BLOCK as u64 >= i.size {
                            break;
                        }
                        let n = self.node(*z, N_DATA)?;
                        let (size, compr) = (le32(n, CH + 16), le16(n, CH + 20));
                        if size as usize > BLOCK {
                            bail!("a damaged data node");
                        }
                        // read through once: what cannot be read is not carried into a new volume
                        decompress(compr, &n[DATA_SZ..], size as usize).with_context(|| format!("inode {inum}"))?;
                        blocks.insert(key.value(), Block { size, compr, data: n[DATA_SZ..].to_vec() });
                    }
                    Content::File(blocks)
                }
                _ => Content::Other(i.data.clone()),
            };
            let xattrs = self.xattrs(inum)?.into_iter().collect();
            nodes.insert(inum, TNode { mode: i.mode, uid: i.uid, gid: i.gid, atime: i.atime, ctime: i.ctime, mtime: i.mtime, flags: i.flags & !FL_XATTR,
                                        creat_sqnum: i.creat_sqnum, compr_type: i.compr_type, size: i.size, content, xattrs });
        }
        let next = nodes.keys().max().copied().unwrap_or(0).max(self.highest_inum).max(FIRST_INO).saturating_add(1);
        Ok(Tree { nodes, next })
    }

    /// The LEB properties tree as written: (free, dirty, index) of each main-area erase block.
    pub fn lprops(&self) -> Result<Vec<(u32, u32, bool)>> {
        let s = &self.sb;
        let main = s.leb_cnt - s.main_first();
        let geo = LptGeo::new(s, main, s.flags & SB_BIGLPT != 0);
        let lpt_first = 3 + s.log_lebs;
        let mut out = vec![(0, 0, false); geo.pnode_cnt * 4];
        // (lnum, offs, level, pnode number of the subtree's first)
        let mut stack = vec![(self.master.lpt.0, self.master.lpt.1, geo.hght, 0usize)];
        while let Some((lnum, offs, level, first)) = stack.pop() {
            if lnum < lpt_first || lnum >= lpt_first + s.lpt_lebs {
                bail!("the LEB properties tree points outside its area");
            }
            let leb = self.leb(lnum)?;
            let sz = if level == 0 { geo.pnode_sz } else { geo.nnode_sz };
            let b = leb.get(offs as usize..offs as usize + sz).ok_or_else(|| anyhow!("the LEB properties tree points outside its area"))?;
            let mut r = BitReader::new(b)?;
            if r.get(4) != if level == 0 { 0 } else { 1 } {
                bail!("a damaged node of the LEB properties tree");
            }
            if geo.big {
                r.get(geo.pcnt_bits);
            }
            if level == 0 {
                for i in 0..4 {
                    let (free, dirty, idx) = (r.get(geo.space_bits) << 3, r.get(geo.space_bits) << 3, r.get(1) == 1);
                    if let Some(o) = out.get_mut(first * 4 + i) {
                        *o = (free, dirty, idx);
                    }
                }
                continue;
            }
            let span = 4usize.pow(level - 1);
            for i in 0..4 {
                let (l, o) = (r.get(geo.lpt_lnum_bits) + lpt_first, r.get(geo.lpt_offs_bits));
                if l < lpt_first + s.lpt_lebs && first + i * span < geo.pnode_cnt {
                    stack.push((l, o, level - 1, first + i * span));
                }
            }
        }
        out.truncate(main as usize);
        Ok(out)
    }
}

/// Reads bit fields as the LEB properties tree packs them (after its checksum, which is checked).
struct BitReader<'a> {
    b: &'a [u8],
    pos: usize,
}

impl<'a> BitReader<'a> {
    fn new(b: &'a [u8]) -> Result<BitReader<'a>> {
        if b.len() < 3 || le16(b, 0) != crc16(&b[2..]) {
            bail!("a node of the LEB properties tree with a wrong checksum");
        }
        Ok(BitReader { b, pos: 16 })
    }
    fn get(&mut self, n: u32) -> u32 {
        let mut v = 0u32;
        for i in 0..n {
            let bit = self.b.get(self.pos / 8).map(|x| (x >> (self.pos % 8)) & 1).unwrap_or(0);
            v |= (bit as u32) << i;
            self.pos += 1;
        }
        v
    }
}

struct BitWriter {
    b: Vec<u8>,
    pos: usize,
}

impl BitWriter {
    fn new(size: usize) -> BitWriter {
        BitWriter { b: vec![0; size], pos: 16 }
    }
    fn put(&mut self, v: u32, n: u32) {
        for i in 0..n {
            if (v >> i) & 1 == 1 {
                self.b[self.pos / 8] |= 1 << (self.pos % 8);
            }
            self.pos += 1;
        }
    }
    fn finish(mut self) -> Vec<u8> {
        let crc = crc16(&self.b[2..]);
        put16(&mut self.b, 0, crc);
        self.b
    }
}

fn fls(x: u32) -> u32 {
    32 - x.leading_zeros()
}

/// The LEB properties tree's shape and field sizes (lpt.c do_calc_lpt_geom).
#[derive(Debug, Clone)]
struct LptGeo {
    big: bool,
    hght: u32,
    pnode_cnt: usize,
    space_bits: u32,
    lpt_lnum_bits: u32,
    lpt_offs_bits: u32,
    lpt_spc_bits: u32,
    pcnt_bits: u32,
    lnum_bits: u32,
    pnode_sz: usize,
    nnode_sz: usize,
    ltab_sz: usize,
    lsave_sz: usize,
    /// the bytes it takes, with what is wasted at the ends of erase blocks
    lpt_sz: usize,
}

impl LptGeo {
    fn new(s: &Super, main_lebs: u32, big: bool) -> LptGeo {
        Self::calc(main_lebs, s.leb_cnt, s.max_leb_cnt, s.lpt_lebs, s.leb_size, s.min_io, s.lsave_cnt, big)
    }

    #[allow(clippy::too_many_arguments)]
    fn calc(main_lebs: u32, leb_cnt: u32, max_leb_cnt: u32, lpt_lebs: u32, leb_size: u32, min_io: u32, lsave_cnt: u32, big: bool) -> LptGeo {
        let max_pnode_cnt = (main_lebs + max_leb_cnt - leb_cnt).div_ceil(4);
        let mut hght = 1;
        let mut n = 4;
        while n < max_pnode_cnt {
            hght += 1;
            n <<= 2;
        }
        let pnode_cnt = main_lebs.div_ceil(4);
        let mut n = pnode_cnt.div_ceil(4);
        let mut nnode_cnt = n;
        for _ in 1..hght {
            n = n.div_ceil(4);
            nnode_cnt += n;
        }
        let space_bits = fls(leb_size) - 3;
        let lpt_lnum_bits = fls(lpt_lebs);
        let lpt_offs_bits = fls(leb_size - 1);
        let lpt_spc_bits = fls(leb_size);
        let pcnt_bits = fls(max_leb_cnt.div_ceil(4) - 1);
        let lnum_bits = fls(max_leb_cnt - 1);
        let num = if big { pcnt_bits } else { 0 };
        let bytes = |bits: u32| bits.div_ceil(8) as usize;
        let pnode_sz = bytes(16 + 4 + num + (space_bits * 2 + 1) * 4);
        let nnode_sz = bytes(16 + 4 + num + (lpt_lnum_bits + lpt_offs_bits) * 4);
        let ltab_sz = bytes(16 + 4 + lpt_lebs * lpt_spc_bits * 2);
        let lsave_sz = bytes(16 + 4 + lnum_bits * lsave_cnt);
        let mut lpt_sz = pnode_cnt as usize * pnode_sz + nnode_cnt as usize * nnode_sz + ltab_sz + if big { lsave_sz } else { 0 };
        let per = pnode_sz.max(nnode_sz);
        let mut sz = lpt_sz + per;
        let mut waste = per;
        while sz > leb_size as usize {
            sz += per;
            sz -= leb_size as usize;
            waste += per;
        }
        waste += align(sz, min_io as usize) - sz;
        lpt_sz += waste;
        LptGeo { big, hght, pnode_cnt: pnode_cnt as usize, space_bits, lpt_lnum_bits, lpt_offs_bits, lpt_spc_bits, pcnt_bits, lnum_bits,
                 pnode_sz, nnode_sz, ltab_sz, lsave_sz, lpt_sz }
    }
}

fn calc_nnode_num(mut row: u32, mut col: usize) -> u32 {
    let mut num = 1u32;
    while row > 0 {
        row -= 1;
        num = num << 2 | (col & 3) as u32;
        col >>= 2;
    }
    num
}

fn idx_size(children: usize) -> usize {
    IDX_SZ + BRANCH * children
}

// ---- a tree of files, to be written

/// A block of a file's data as stored: its plain length, its compressor, the bytes.
#[derive(Clone, Debug, PartialEq)]
pub struct Block {
    pub size: u32,
    pub compr: u16,
    pub data: Vec<u8>,
}

impl Block {
    /// A block of plain data, compressed with LZO where that saves enough (as the kernel decides).
    pub fn of(plain: &[u8]) -> Block {
        if plain.len() >= 128 {
            if let Some(c) = lzo_compress(plain) {
                if plain.len() >= c.len() + 64 {
                    return Block { size: plain.len() as u32, compr: COMPR_LZO, data: c };
                }
            }
        }
        Block { size: plain.len() as u32, compr: COMPR_NONE, data: plain.to_vec() }
    }
}

#[derive(Clone, Debug, PartialEq)]
pub enum Content {
    /// name -> inode number
    Dir(BTreeMap<Vec<u8>, u64>),
    /// block number -> block (missing blocks are holes)
    File(BTreeMap<u32, Block>),
    /// what the inode itself holds: a link's target, a device's number; nothing for a fifo
    Other(Vec<u8>),
}

#[derive(Clone, Debug, PartialEq)]
pub struct TNode {
    pub mode: u32,
    pub uid: u32,
    pub gid: u32,
    pub atime: (u64, u32),
    pub ctime: (u64, u32),
    pub mtime: (u64, u32),
    pub flags: u32,
    pub creat_sqnum: u64,
    pub compr_type: u16,
    /// files and the rest (a directory's is worked out)
    pub size: u64,
    pub content: Content,
    pub xattrs: BTreeMap<Vec<u8>, Vec<u8>>,
}

/// Files by inode number, the root directory 1.
#[derive(Clone, Debug, PartialEq)]
pub struct Tree {
    pub nodes: BTreeMap<u64, TNode>,
    next: u64,
}

fn now() -> (u64, u32) {
    std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map(|d| (d.as_secs(), 0)).unwrap_or((0, 0))
}

fn itype(mode: u32) -> u8 {
    match mode & S_IFMT {
        S_IFDIR => IT_DIR,
        S_IFLNK => IT_LNK,
        S_IFBLK => IT_BLK,
        S_IFCHR => IT_CHR,
        S_IFIFO => IT_FIFO,
        S_IFSOCK => IT_SOCK,
        _ => IT_REG,
    }
}

impl Default for Tree {
    fn default() -> Self {
        Self::new()
    }
}

impl Tree {
    /// An empty file system: a root directory.
    pub fn new() -> Tree {
        let mut nodes = BTreeMap::new();
        nodes.insert(ROOT_INO as u64, Self::fresh(S_IFDIR | 0o755, Content::Dir(BTreeMap::new())));
        Tree { nodes, next: FIRST_INO + 1 }
    }

    fn fresh(mode: u32, content: Content) -> TNode {
        let t = now();
        TNode { mode, uid: 0, gid: 0, atime: t, ctime: t, mtime: t, flags: FL_COMPR, creat_sqnum: 0, compr_type: COMPR_LZO, size: 0, content, xattrs: BTreeMap::new() }
    }

    /// The inode number at a path.
    pub fn lookup(&self, path: &str) -> Option<u64> {
        let mut at = ROOT_INO as u64;
        for part in path_parts(path) {
            match &self.nodes.get(&at)?.content {
                Content::Dir(d) => at = *d.get(part.as_bytes())?,
                _ => return None,
            }
        }
        Some(at)
    }

    pub fn get(&self, path: &str) -> Option<&TNode> {
        self.nodes.get(&self.lookup(path)?)
    }

    /// The directory a path is in (made, with those above it, if `make`) and the last name.
    fn parent(&mut self, path: &str, make: bool) -> Result<(u64, Vec<u8>)> {
        let parts: Vec<&str> = path_parts(path).collect();
        let Some((last, dirs)) = parts.split_last() else { bail!("{path}: no name") };
        if parts.iter().any(|p| *p == ".." || p.len() > MAX_NLEN) {
            bail!("{path}: not a name this program puts into a file system");
        }
        let mut at = ROOT_INO as u64;
        for d in dirs {
            let next = match &self.nodes[&at].content {
                Content::Dir(entries) => entries.get(d.as_bytes()).copied(),
                _ => bail!("{path}: not a directory on the way"),
            };
            at = match next {
                Some(n) => n,
                None if make => self.add(at, d.as_bytes(), Self::fresh(S_IFDIR | 0o755, Content::Dir(BTreeMap::new())))?,
                None => bail!("{path}: no such directory"),
            };
            if !matches!(self.nodes[&at].content, Content::Dir(_)) {
                bail!("{path}: not a directory on the way");
            }
        }
        Ok((at, last.as_bytes().to_vec()))
    }

    fn add(&mut self, dir: u64, name: &[u8], node: TNode) -> Result<u64> {
        let inum = self.next;
        if inum > u32::MAX as u64 - 1 {
            bail!("no inode numbers left");
        }
        self.next += 1;
        self.nodes.insert(inum, node);
        self.link(dir, name, inum)?;
        Ok(inum)
    }

    fn link(&mut self, dir: u64, name: &[u8], inum: u64) -> Result<()> {
        let t = now();
        let d = self.nodes.get_mut(&dir).ok_or_else(|| anyhow!("no such directory"))?;
        let Content::Dir(entries) = &mut d.content else { bail!("not a directory") };
        entries.insert(name.to_vec(), inum);
        d.mtime = t;
        d.ctime = t;
        Ok(())
    }

    /// Makes a directory and those above it.
    pub fn mkdirs(&mut self, path: &str, mode: u32) -> Result<u64> {
        if path_parts(path).next().is_none() {
            return Ok(ROOT_INO as u64);
        }
        let (dir, name) = self.parent(path, true)?;
        let existing = match &self.nodes[&dir].content {
            Content::Dir(d) => d.get(&name).copied(),
            _ => None,
        };
        match existing {
            Some(n) if matches!(self.nodes[&n].content, Content::Dir(_)) => Ok(n),
            Some(_) => bail!("{path}: there is a file of that name"),
            None => self.add(dir, &name, Self::fresh(S_IFDIR | (mode & 0o7777), Content::Dir(BTreeMap::new()))),
        }
    }

    /// Puts something at a path in place of what is there (not in place of a directory).
    fn put(&mut self, path: &str, node: TNode) -> Result<u64> {
        let (dir, name) = self.parent(path, true)?;
        let existing = match &self.nodes[&dir].content {
            Content::Dir(d) => d.get(&name).copied(),
            _ => None,
        };
        if let Some(old) = existing {
            if matches!(self.nodes[&old].content, Content::Dir(_)) {
                bail!("{path}: a directory is there");
            }
        }
        self.add(dir, &name, node)
    }

    /// A regular file with these contents (in place of one of that name: its owner and
    /// attributes are kept).
    pub fn write_file(&mut self, path: &str, data: &[u8], mode: u32) -> Result<()> {
        let blocks: BTreeMap<u32, Block> = data.chunks(BLOCK).enumerate().map(|(n, c)| (n as u32, Block::of(c))).collect();
        if let Some(inum) = self.lookup(path) {
            let n = self.nodes.get_mut(&inum).unwrap();
            if n.mode & S_IFMT == S_IFREG {
                let t = now();
                n.content = Content::File(blocks);
                n.size = data.len() as u64;
                n.mode = S_IFREG | (mode & 0o7777);
                n.mtime = t;
                n.ctime = t;
                return Ok(());
            }
        }
        let mut node = Self::fresh(S_IFREG | (mode & 0o7777), Content::File(blocks));
        node.size = data.len() as u64;
        self.put(path, node).map(|_| ())
    }

    pub fn symlink(&mut self, path: &str, target: &str) -> Result<()> {
        if target.is_empty() || target.len() > MAX_INO_DATA {
            bail!("{path}: a link to nothing, or to too long a path");
        }
        let mut node = Self::fresh(S_IFLNK | 0o777, Content::Other(target.as_bytes().to_vec()));
        node.size = target.len() as u64;
        self.put(path, node).map(|_| ())
    }

    /// A device node (`kind`: S_IFCHR or S_IFBLK), or a fifo; a character device 0, 0 is what
    /// overlayfs takes for a file deleted from the system below.
    pub fn mknod(&mut self, path: &str, kind: u32, mode: u32, major: u32, minor: u32) -> Result<()> {
        let data = match kind {
            S_IFCHR | S_IFBLK => ((minor & 0xff) | (major & 0xfff) << 8 | (minor & !0xff) << 12).to_le_bytes().to_vec(),
            S_IFIFO | S_IFSOCK => Vec::new(),
            _ => bail!("{path}: not a kind of node"),
        };
        let mut node = Self::fresh(kind | (mode & 0o7777), Content::Other(data.clone()));
        node.size = data.len() as u64;
        node.flags = FL_COMPR;
        self.put(path, node).map(|_| ())
    }

    /// Takes a name out of its directory (a directory with all in it); whether it was there.
    pub fn remove(&mut self, path: &str) -> Result<bool> {
        let Ok((dir, name)) = self.parent(path, false) else { return Ok(false) };
        let t = now();
        let d = self.nodes.get_mut(&dir).unwrap();
        let Content::Dir(entries) = &mut d.content else { return Ok(false) };
        let gone = entries.remove(&name).is_some();
        if gone {
            d.mtime = t;
            d.ctime = t;
        }
        Ok(gone)
    }

    pub fn set_xattr(&mut self, path: &str, name: &[u8], value: &[u8]) -> Result<()> {
        if name.is_empty() || name.len() > MAX_NLEN || name.contains(&0) || value.len() > MAX_INO_DATA {
            bail!("an extended attribute this file system cannot hold");
        }
        let inum = self.lookup(path).ok_or_else(|| anyhow!("{path}: no such file"))?;
        self.nodes.get_mut(&inum).unwrap().xattrs.insert(name.to_vec(), value.to_vec());
        Ok(())
    }

    pub fn set_mode(&mut self, path: &str, mode: u32) -> Result<()> {
        let inum = self.lookup(path).ok_or_else(|| anyhow!("{path}: no such file"))?;
        let n = self.nodes.get_mut(&inum).unwrap();
        n.mode = n.mode & S_IFMT | (mode & 0o7777);
        Ok(())
    }

    /// A regular file's contents.
    pub fn read(&self, path: &str) -> Result<Vec<u8>> {
        let n = self.get(path).ok_or_else(|| anyhow!("{path}: no such file"))?;
        let Content::File(blocks) = &n.content else { bail!("{path}: not a regular file") };
        if n.size > READ_LIMIT {
            bail!("{path}: too large");
        }
        let mut out = vec![0u8; n.size as usize];
        for (&b, blk) in blocks {
            let at = b as usize * BLOCK;
            if at >= out.len() {
                break;
            }
            let plain = decompress(blk.compr, &blk.data, blk.size as usize)?;
            let take = plain.len().min(out.len() - at);
            out[at..at + take].copy_from_slice(&plain[..take]);
        }
        Ok(out)
    }

    /// A directory's names.
    pub fn names(&self, path: &str) -> Vec<String> {
        match self.get(path).map(|n| &n.content) {
            Some(Content::Dir(d)) => d.keys().map(|k| String::from_utf8_lossy(k).to_string()).collect(),
            _ => Vec::new(),
        }
    }
}

// ---- writing

/// The shape of a file system to write: a volume's own (`of`) or a new one's (`new`).
#[derive(Clone, Debug, PartialEq)]
pub struct Geometry {
    pub sb: Super,
    /// the first sequence number to give, the commit number, the highest inode number used:
    /// beyond those of the file system written over, so nothing goes backwards
    pub sqnum: u64,
    pub cmt_no: u64,
    pub highest_inum: u64,
}

impl Geometry {
    /// That of a volume's file system, to write over it.
    pub fn of(fs: &Fs) -> Geometry {
        let mut sb = fs.sb.clone();
        // the free space has been put right by now if it was asked for (the kernel clears it too)
        sb.flags &= !SB_SPACE_FIXUP;
        Geometry { sb, sqnum: fs.max_sqnum.saturating_add(1), cmt_no: fs.master.cmt_no.saturating_add(1), highest_inum: fs.highest_inum }
    }

    /// That of a new file system on a volume of `leb_cnt` erase blocks of `leb_size` bytes,
    /// written `min_io` bytes at a time: the sizes Linux gives a file system it makes itself
    /// (sb.c create_default_filesystem), in the format the printers' mkfs.ubifs writes (version
    /// 4, LZO, no space reserved for root).
    pub fn new(leb_cnt: u32, leb_size: u32, min_io: u32) -> Result<Geometry> {
        if leb_size < 15 * 1024 || !min_io.is_power_of_two() || min_io < 8 || leb_size % min_io != 0 || leb_cnt < 17 {
            bail!("a volume too small for a UBIFS ({leb_cnt} erase blocks of {leb_size} bytes)");
        }
        let mut min_leb_cnt = 17;
        let mut jnl = (leb_cnt * 5 / 100).max(5);
        if jnl as u64 * leb_size as u64 > 32 << 20 {
            jnl = (32 << 20) / leb_size;
        }
        let ref_alsz = align(REF_SZ, min_io as usize) as u64;
        let mut log_lebs = ((2 * ref_alsz * jnl as u64 + leb_size as u64 - 1) / leb_size as u64) as u32 + 1;
        if leb_cnt - min_leb_cnt > 8 {
            log_lebs += 1;
            min_leb_cnt += 1;
        }
        let max_buds = jnl.saturating_sub(log_lebs).max(3);
        let orph_lebs = if leb_cnt - min_leb_cnt > 1 { 2 } else { 1 };
        let main0 = leb_cnt - 3 - log_lebs - orph_lebs;
        // the LEB properties tree: two erase blocks at least, four times its size, the small model if it fits one
        let mut lpt_lebs = 2;
        let mut big = false;
        let mut geo = LptGeo::calc(main0 - lpt_lebs, leb_cnt, leb_cnt, lpt_lebs, leb_size, min_io, 256, big);
        if geo.lpt_sz > leb_size as usize {
            big = true;
            geo = LptGeo::calc(main0 - lpt_lebs, leb_cnt, leb_cnt, lpt_lebs, leb_size, min_io, 256, big);
        }
        for _ in 0..64 {
            let need = (geo.lpt_sz * 4).div_ceil(leb_size as usize) as u32;
            if need <= lpt_lebs {
                break;
            }
            lpt_lebs = need;
            if lpt_lebs + 9 >= main0 {
                bail!("a volume too small for a UBIFS");
            }
            geo = LptGeo::calc(main0 - lpt_lebs, leb_cnt, leb_cnt, lpt_lebs, leb_size, min_io, 256, big);
        }
        if geo.ltab_sz > leb_size as usize {
            bail!("a volume too large for a UBIFS of this program's making");
        }
        let main = main0 - lpt_lebs;
        let mut uuid = crate::ext4::random16();
        uuid[6] = uuid[6] & 0x0f | 0x40;
        uuid[8] = uuid[8] & 0x3f | 0x80;
        let sb = Super { key_hash: 0, flags: if big { SB_BIGLPT } else { 0 }, min_io, leb_size, leb_cnt, max_leb_cnt: leb_cnt,
                         max_bud_bytes: max_buds as u64 * leb_size as u64, log_lebs, lpt_lebs, orph_lebs, jhead_cnt: 1, fanout: 8,
                         lsave_cnt: 256, fmt_version: 4, default_compr: COMPR_LZO, rp_uid: 0, rp_gid: 0, rp_size: 0,
                         time_gran: 1_000_000_000, uuid };
        if main < 9 || max_buds as u64 * leb_size as u64 > main as u64 * leb_size as u64 {
            bail!("a volume too small for a UBIFS");
        }
        Ok(Geometry { sb, sqnum: 1, cmt_no: 0, highest_inum: FIRST_INO })
    }
}

/// Erase blocks being filled with nodes one after another, each node whole in one erase block.
struct Area {
    leb_size: usize,
    min_io: usize,
    lebs: Vec<Vec<u8>>,
    /// bytes of nodes in each (aligned to 8)
    used: Vec<usize>,
}

impl Area {
    fn new(leb_size: usize, min_io: usize) -> Area {
        Area { leb_size, min_io, lebs: Vec::new(), used: Vec::new() }
    }

    /// Where the node goes: (erase block of the area, offset).
    fn put(&mut self, node: &[u8]) -> (usize, usize) {
        let fits = self.lebs.last().map(|l| align(l.len(), 8) + node.len() <= self.leb_size).unwrap_or(false);
        if !fits {
            self.lebs.push(Vec::new());
            self.used.push(0);
        }
        let leb = self.lebs.last_mut().unwrap();
        leb.resize(align(leb.len(), 8), 0);
        let offs = leb.len();
        leb.extend_from_slice(node);
        *self.used.last_mut().unwrap() += align(node.len(), 8);
        (self.lebs.len() - 1, offs)
    }

    /// Each erase block padded to its next unit of writing: (contents, free, dirty).
    fn finish(self) -> Vec<(Vec<u8>, u32, u32)> {
        let (leb_size, min_io) = (self.leb_size, self.min_io);
        self.lebs.into_iter().zip(self.used).map(|(mut l, used)| {
            l.resize(align(l.len(), 8), 0);
            let end = align(l.len(), min_io);
            pad(&mut l, end);
            ((l), (leb_size - end) as u32, (end - used) as u32)
        }).collect()
    }
}

/// Fills `buf` to `to` bytes as the kernel pads (io.c ubifs_pad): a padding node where one
/// fits, else bytes 0xce. `buf`'s length is a multiple of 8.
fn pad(buf: &mut Vec<u8>, to: usize) {
    let n = to - buf.len();
    if n >= PAD_SZ {
        let mut p = vec![0u8; PAD_SZ];
        put32(&mut p, CH, (n - PAD_SZ) as u32);
        seal(&mut p, N_PAD, 0, GROUP_NONE);
        buf.extend_from_slice(&p);
        buf.resize(to, 0);
    } else {
        buf.resize(to, 0xce);
    }
}

/// A node in a buffer of its own: the common header left to `seal`.
fn new_node(len: usize, key: Key) -> Vec<u8> {
    let mut n = vec![0u8; len];
    key.write(&mut n, CH);
    n
}

/// What the writer makes of a tree's inode besides what the tree says.
struct InodeOut<'a> {
    inum: u64,
    node: &'a TNode,
    nlink: u32,
    size: u64,
    data: &'a [u8],
    xattr_cnt: u32,
    xattr_size: u32,
    xattr_names: u32,
}

fn ino_node(i: &InodeOut, sqnum: u64) -> Vec<u8> {
    let mut n = new_node(INO_SZ + i.data.len(), Key::ino(i.inum as u32));
    let t = i.node;
    put64(&mut n, 40, if t.creat_sqnum != 0 { t.creat_sqnum } else { sqnum });
    put64(&mut n, 48, i.size);
    put64(&mut n, 56, t.atime.0);
    put64(&mut n, 64, t.ctime.0);
    put64(&mut n, 72, t.mtime.0);
    put32(&mut n, 80, t.atime.1);
    put32(&mut n, 84, t.ctime.1);
    put32(&mut n, 88, t.mtime.1);
    put32(&mut n, 92, i.nlink);
    put32(&mut n, 96, t.uid);
    put32(&mut n, 100, t.gid);
    put32(&mut n, 104, t.mode);
    put32(&mut n, 108, t.flags);
    put32(&mut n, 112, i.data.len() as u32);
    put32(&mut n, 116, i.xattr_cnt);
    put32(&mut n, 120, i.xattr_size);
    put32(&mut n, 128, i.xattr_names);
    put16(&mut n, 132, t.compr_type);
    n[INO_SZ..].copy_from_slice(i.data);
    n
}

fn entry_node(key: Key, inum: u64, kind: u8, name: &[u8]) -> Vec<u8> {
    let mut n = new_node(DENT_SZ + name.len() + 1, key);
    put64(&mut n, 40, inum);
    n[49] = kind;
    put16(&mut n, 50, name.len() as u16);
    n[DENT_SZ..DENT_SZ + name.len()].copy_from_slice(name);
    n
}

/// directory entry bytes counted in a directory's size (ubifs.h CALC_DENT_SIZE)
fn dent_size(name_len: usize) -> u64 {
    align(DENT_SZ + name_len + 1, 8) as u64
}

/// The file system made from `tree`, as the volume's erase blocks: each one's contents, up to
/// the end of what is written in it (empty: an erase block left unmapped). Refused, with
/// nothing made, if the tree does not fit.
pub fn write(tree: &Tree, g: &Geometry) -> Result<Vec<Vec<u8>>> {
    let s = &g.sb;
    let (leb_size, min_io) = (s.leb_size as usize, s.min_io as usize);
    let main_first = s.main_first();
    let main_lebs = s.leb_cnt.checked_sub(main_first).filter(|m| *m >= 9).ok_or_else(|| anyhow!("a geometry without room for files"))?;
    let hash: fn(&[u8]) -> u32 = if s.key_hash == 0 { r5 } else { test_hash };
    // the kernel's end of sequence numbers is far: what is written must leave it room
    if g.sqnum > 0xffff_ff00_0000_0000 || g.highest_inum > u32::MAX as u64 / 2 {
        bail!("a file system at the end of its numbers");
    }

    // what is reachable from the root, and how often each is linked
    let mut links: HashMap<u64, u32> = HashMap::new();
    let mut order = Vec::new();
    let mut todo = vec![ROOT_INO as u64];
    links.insert(ROOT_INO as u64, 0);
    while let Some(inum) = todo.pop() {
        let n = tree.nodes.get(&inum).ok_or_else(|| anyhow!("an entry for inode {inum}, which is not in the tree"))?;
        order.push(inum);
        if let Content::Dir(d) = &n.content {
            if n.mode & S_IFMT != S_IFDIR {
                bail!("inode {inum}: a directory's contents in an inode that is not one");
            }
            for (name, &child) in d {
                if name.is_empty() || name.len() > MAX_NLEN || name.contains(&0) || name.contains(&b'/') {
                    bail!("a name this file system cannot hold: {}", String::from_utf8_lossy(name));
                }
                let c = tree.nodes.get(&child).ok_or_else(|| anyhow!("an entry for inode {child}, which is not in the tree"))?;
                let seen = links.contains_key(&child);
                *links.entry(child).or_insert(0) += 1;
                if matches!(c.content, Content::Dir(_)) {
                    if seen || child == ROOT_INO as u64 {
                        bail!("a directory linked twice");
                    }
                    *links.get_mut(&inum).unwrap() += 1; // its ".."
                }
                if !seen {
                    todo.push(child);
                }
            }
        }
    }
    order.sort();
    if order.iter().any(|&i| i == 0 || i > u32::MAX as u64 - 1) {
        bail!("an inode number this file system cannot hold");
    }
    let mut next_inum = order.iter().copied().max().unwrap_or(1).max(g.highest_inum).max(FIRST_INO) + 1;

    // the leaf nodes, by key
    let mut leaves: Vec<(Key, Vec<u8>, u8, Vec<u8>)> = Vec::new(); // key, name, kind, node
    let mut sq = g.sqnum + 1; // g.sqnum: the superblock's
    for &inum in &order {
        let t = &tree.nodes[&inum];
        let mut size = t.size;
        let mut nlink = links[&inum];
        let data: &[u8] = match &t.content {
            Content::Dir(d) => {
                // 2 and one for each directory in it ("links" counted those and its own entry)
                nlink = 2 + links[&inum] - if inum == ROOT_INO as u64 { 0 } else { 1 };
                size = INO_SZ as u64 + d.keys().map(|k| dent_size(k.len())).sum::<u64>();
                for (name, &child) in d {
                    let key = Key::new(inum as u32, K_DENT, hash(name));
                    leaves.push((key, name.clone(), N_DENT, entry_node(key, child, itype(tree.nodes[&child].mode), name)));
                }
                &[]
            }
            Content::File(blocks) => {
                if let Some((&last, _)) = blocks.iter().next_back() {
                    if last as u64 * BLOCK as u64 >= size.max(1) || last > 0x1fff_ffff {
                        bail!("inode {inum}: data beyond its size");
                    }
                }
                for (&b, blk) in blocks {
                    if blk.size as usize > BLOCK || blk.data.len() > BLOCK || (blk.compr == COMPR_NONE && blk.data.len() != blk.size as usize) {
                        bail!("inode {inum}: a block this file system cannot hold");
                    }
                    let key = Key::new(inum as u32, K_DATA, b);
                    let mut n = new_node(DATA_SZ + blk.data.len(), key);
                    put32(&mut n, CH + 16, blk.size);
                    put16(&mut n, CH + 20, blk.compr);
                    n[DATA_SZ..].copy_from_slice(&blk.data);
                    leaves.push((key, Vec::new(), N_DATA, n));
                }
                &[]
            }
            Content::Other(d) => {
                if d.len() > MAX_INO_DATA {
                    bail!("inode {inum}: too much data in the inode");
                }
                d
            }
        };
        let (mut xcnt, mut xsize, mut xnames) = (0u32, 0u64, 0u32);
        for (name, value) in &t.xattrs {
            if name.is_empty() || name.len() > MAX_NLEN || value.len() > MAX_INO_DATA {
                bail!("inode {inum}: an extended attribute this file system cannot hold");
            }
            let x = next_inum;
            next_inum += 1;
            let key = Key::new(inum as u32, K_XENT, hash(name));
            leaves.push((key, name.clone(), N_XENT, entry_node(key, x, IT_REG, name)));
            let xnode = TNode { mode: S_IFREG | 0o777, uid: t.uid, gid: t.gid, atime: t.ctime, ctime: t.ctime, mtime: t.ctime, flags: FL_XATTR,
                                creat_sqnum: 0, compr_type: t.compr_type, size: value.len() as u64, content: Content::Other(Vec::new()), xattrs: BTreeMap::new() };
            let xi = InodeOut { inum: x, node: &xnode, nlink: 1, size: value.len() as u64, data: value, xattr_cnt: 0, xattr_size: 0, xattr_names: 0 };
            leaves.push((Key::ino(x as u32), Vec::new(), N_INO, ino_node(&xi, sq)));
            xcnt += 1;
            xsize += dent_size(name.len()) + align(INO_SZ + value.len() + 1, 8) as u64;
            xnames += name.len() as u32;
        }
        if x_too_many(xcnt, xnames) {
            bail!("inode {inum}: too many extended attributes");
        }
        let io = InodeOut { inum, node: t, nlink, size, data, xattr_cnt: xcnt, xattr_size: xsize as u32, xattr_names: xnames };
        leaves.push((Key::ino(inum as u32), Vec::new(), N_INO, ino_node(&io, sq)));
        sq += 1;
    }
    if next_inum > u32::MAX as u64 {
        bail!("no inode numbers left");
    }
    leaves.sort_by(|a, b| (a.0, &a.1).cmp(&(b.0, &b.1)));

    // the main area: the leaves, then the index over them
    let mut area = Area::new(leb_size, min_io);
    let mut branches: Vec<(Key, (usize, usize, usize))> = Vec::with_capacity(leaves.len());
    for (key, _, kind, mut node) in leaves {
        seal(&mut node, kind, sq, GROUP_NONE);
        sq += 1;
        let (l, o) = area.put(&node);
        branches.push((key, (l, o, node.len())));
    }
    let leaf_lebs = area.finish();
    let first_idx = main_first + leaf_lebs.len() as u32;
    let mut idx = Area::new(leb_size, min_io);
    let mut level_nodes: Vec<(Key, (u32, u32, u32))> = branches.iter().map(|(k, (l, o, n))| (*k, (main_first + *l as u32, *o as u32, *n as u32))).collect();
    let fanout = s.fanout as usize;
    let mut level = 0u16;
    let mut index_size = 0u64;
    let root = loop {
        let mut up = Vec::new();
        for group in level_nodes.chunks(fanout) {
            let mut n = vec![0u8; idx_size(group.len())];
            put16(&mut n, CH, group.len() as u16);
            put16(&mut n, CH + 2, level);
            for (i, (key, (l, o, len))) in group.iter().enumerate() {
                let b = IDX_SZ + i * BRANCH;
                put32(&mut n, b, *l);
                put32(&mut n, b + 4, *o);
                put32(&mut n, b + 8, *len);
                key.write(&mut n, b + 12);
            }
            seal(&mut n, N_IDX, sq, GROUP_NONE);
            sq += 1;
            let (l, o) = idx.put(&n);
            index_size += align(n.len(), 8) as u64;
            up.push((group[0].0, (first_idx + l as u32, o as u32, n.len() as u32)));
        }
        if up.len() == 1 {
            break up[0].1;
        }
        level_nodes = up;
        level += 1;
    };
    let idx_lebs = idx.finish();
    let gc_lnum = first_idx + idx_lebs.len() as u32;
    let used = leaf_lebs.len() + idx_lebs.len() + 1;
    // room for the journal's heads to begin with, besides
    if used + 3 > main_lebs as usize {
        bail!("the files do not fit the volume: {} erase blocks of {} KiB are needed for them, it has {} for files",
              used + 3, leb_size / 1024, main_lebs);
    }

    // the LEB properties of the main area, and the tree that holds them
    let mut lprops: Vec<(u32, u32, bool)> = Vec::with_capacity(main_lebs as usize);
    lprops.extend(leaf_lebs.iter().map(|(_, f, d)| (*f, *d, false)));
    lprops.extend(idx_lebs.iter().map(|(_, f, d)| (*f, *d, true)));
    lprops.resize(main_lebs as usize, (leb_size as u32, 0, false));
    let lpt = write_lpt(s, &lprops)?;

    let dead_wm = align(MIN_WRITE as usize, min_io) as u32;
    let dark_wm = align(MAX_NODE as usize, min_io) as u32;
    let dark = |spc: u32| if spc < dark_wm { spc } else if spc - dark_wm < MIN_WRITE { spc - MIN_WRITE } else { dark_wm };
    let (mut free, mut dirty, mut used_b, mut dead, mut darkb, mut empty, mut nidx) = (0u64, 0u64, 0u64, 0u64, 0u64, 0u32, 0u32);
    for &(f, d, i) in &lprops {
        free += f as u64;
        dirty += d as u64;
        if f as usize == leb_size {
            empty += 1;
        }
        if i {
            nidx += 1;
        } else {
            used_b += (leb_size as u32 - f - d) as u64;
            let spc = f + d;
            if spc < dead_wm {
                dead += spc as u64;
            } else {
                darkb += dark(spc) as u64;
            }
        }
    }

    // the log: a commit start; the master node, twice; the superblock
    let mut out: Vec<Vec<u8>> = vec![Vec::new(); s.leb_cnt as usize];
    let mut cs = vec![0u8; CS_SZ];
    put64(&mut cs, CH, g.cmt_no);
    seal(&mut cs, N_CS, sq, GROUP_NONE);
    sq += 1;
    let mut log = cs;
    pad(&mut log, min_io);
    out[LOG_LNUM as usize] = log;

    let mut m = vec![0u8; MST_SZ];
    put64(&mut m, 24, next_inum - 1);
    put64(&mut m, 32, g.cmt_no);
    put32(&mut m, 40, MST_NO_ORPHS);
    put32(&mut m, 44, LOG_LNUM);
    put32(&mut m, 48, root.0);
    put32(&mut m, 52, root.1);
    put32(&mut m, 56, root.2);
    put32(&mut m, 60, gc_lnum);
    let last_idx = idx_lebs.last().map(|(l, _, _)| l.len()).unwrap_or(0);
    put32(&mut m, 64, gc_lnum - 1);
    put32(&mut m, 68, last_idx as u32);
    put64(&mut m, 72, index_size);
    for (i, v) in [free, dirty, used_b, dead, darkb].iter().enumerate() {
        put64(&mut m, 80 + 8 * i, *v);
    }
    for (i, (l, o)) in [lpt.root, lpt.nhead, lpt.ltab, lpt.lsave].iter().enumerate() {
        put32(&mut m, 120 + 8 * i, *l);
        put32(&mut m, 124 + 8 * i, *o);
    }
    put32(&mut m, 152, main_first);
    put32(&mut m, 156, empty);
    put32(&mut m, 160, nidx);
    put32(&mut m, 164, s.leb_cnt);
    seal(&mut m, N_MST, sq, GROUP_NONE);
    pad(&mut m, align(MST_SZ, min_io));
    out[1] = m.clone();
    out[2] = m;

    let mut sbn = vec![0u8; SB_SZ];
    sbn[26] = s.key_hash;
    put32(&mut sbn, 28, s.flags);
    put32(&mut sbn, 32, s.min_io);
    put32(&mut sbn, 36, s.leb_size);
    put32(&mut sbn, 40, s.leb_cnt);
    put32(&mut sbn, 44, s.max_leb_cnt);
    put64(&mut sbn, 48, s.max_bud_bytes);
    for (i, v) in [s.log_lebs, s.lpt_lebs, s.orph_lebs, s.jhead_cnt, s.fanout, s.lsave_cnt, s.fmt_version].iter().enumerate() {
        put32(&mut sbn, 56 + 4 * i, *v);
    }
    put16(&mut sbn, 84, s.default_compr);
    put32(&mut sbn, 88, s.rp_uid);
    put32(&mut sbn, 92, s.rp_gid);
    put64(&mut sbn, 96, s.rp_size);
    put32(&mut sbn, 104, s.time_gran);
    sbn[108..124].copy_from_slice(&s.uuid);
    seal(&mut sbn, N_SB, g.sqnum, GROUP_NONE);
    pad(&mut sbn, align(SB_SZ, min_io));
    out[0] = sbn;

    let lpt_first = 3 + s.log_lebs as usize;
    for (i, l) in lpt.lebs.into_iter().enumerate() {
        out[lpt_first + i] = l;
    }
    for (i, (l, _, _)) in leaf_lebs.into_iter().chain(idx_lebs).enumerate() {
        out[main_first as usize + i] = l;
    }
    Ok(out)
}

/// The kernel's limits on an inode's attributes (xattr.c): their count, and their names'
/// length with a terminator each, within what a listing returns (64 KiB).
fn x_too_many(count: u32, names: u32) -> bool {
    names + count > 65536
}

struct LptOut {
    lebs: Vec<Vec<u8>>,
    root: (u32, u32),
    nhead: (u32, u32),
    ltab: (u32, u32),
    lsave: (u32, u32),
}

/// The LEB properties tree of a main area with these properties (lpt.c ubifs_create_dflt_lpt,
/// for any properties): leaf nodes ("pnodes", four erase blocks each), the nodes above them
/// level by level up to the root, the save table (big model), the table of the tree's own
/// erase blocks.
fn write_lpt(s: &Super, lprops: &[(u32, u32, bool)]) -> Result<LptOut> {
    let main = lprops.len() as u32;
    let big = s.flags & SB_BIGLPT != 0;
    let geo = LptGeo::new(s, main, big);
    if !big && geo.lpt_sz > s.leb_size as usize || geo.lpt_sz * 2 > (s.lpt_lebs * s.leb_size) as usize || geo.ltab_sz > s.leb_size as usize {
        bail!("the LEB properties do not fit this file system's room for them");
    }
    let (leb_size, min_io) = (s.leb_size as usize, s.min_io as usize);
    let lpt_first = 3 + s.log_lebs;
    let lpt_end = lpt_first + s.lpt_lebs; // "lpt_last + 1": a branch to nothing
    let mut lebs: Vec<Vec<u8>> = Vec::new();
    let mut cur: Vec<u8> = Vec::new();
    let mut ltab: Vec<(u32, u32)> = vec![(s.leb_size, 0); s.lpt_lebs as usize];
    // a node's place: in this erase block, or (if it does not fit) at the start of the next
    let place = |cur: &mut Vec<u8>, lebs: &mut Vec<Vec<u8>>, ltab: &mut Vec<(u32, u32)>, len: usize| -> Result<(u32, u32)> {
        if cur.len() + len > leb_size {
            let alen = align(cur.len(), min_io);
            ltab[lebs.len()] = ((leb_size - alen) as u32, (alen - cur.len()) as u32);
            cur.resize(alen, 0xff);
            lebs.push(std::mem::take(cur));
            if lebs.len() >= s.lpt_lebs as usize {
                bail!("the LEB properties do not fit this file system's room for them");
            }
        }
        Ok((lpt_first + lebs.len() as u32, cur.len() as u32))
    };
    let mut below = Vec::with_capacity(geo.pnode_cnt);
    for p in 0..geo.pnode_cnt {
        let mut b = BitWriter::new(geo.pnode_sz);
        b.put(0, 4);
        if big {
            b.put(p as u32, geo.pcnt_bits);
        }
        for i in 0..4 {
            let (free, dirty, idx) = lprops.get(p * 4 + i).copied().unwrap_or((s.leb_size, 0, false));
            if free % s.min_io != 0 || dirty % 8 != 0 || free + dirty > s.leb_size {
                bail!("LEB properties that do not make sense");
            }
            b.put(free >> 3, geo.space_bits);
            b.put(dirty >> 3, geo.space_bits);
            b.put(idx as u32, 1);
        }
        let at = place(&mut cur, &mut lebs, &mut ltab, geo.pnode_sz)?;
        cur.extend(b.finish());
        below.push(at);
    }
    for level in 1..=geo.hght {
        let row = geo.hght - level;
        let mut this = Vec::new();
        for (col, group) in below.chunks(4).enumerate() {
            let mut b = BitWriter::new(geo.nnode_sz);
            b.put(1, 4);
            if big {
                b.put(calc_nnode_num(row, col), geo.pcnt_bits);
            }
            for j in 0..4 {
                let (l, o) = group.get(j).copied().unwrap_or((lpt_end, 0));
                b.put(l - lpt_first, geo.lpt_lnum_bits);
                b.put(o, geo.lpt_offs_bits);
            }
            let at = place(&mut cur, &mut lebs, &mut ltab, geo.nnode_sz)?;
            cur.extend(b.finish());
            this.push(at);
        }
        below = this;
    }
    if below.len() != 1 {
        bail!("the LEB properties tree came out without one root");
    }
    let root = below[0];
    let mut lsave = (0, 0);
    if big {
        let mut b = BitWriter::new(geo.lsave_sz);
        b.put(3, 4);
        let main_first = s.main_first();
        for i in 0..s.lsave_cnt {
            b.put(if i < main { main_first + i } else { main_first }, geo.lnum_bits);
        }
        lsave = place(&mut cur, &mut lebs, &mut ltab, geo.lsave_sz)?;
        cur.extend(b.finish());
    }
    let at = place(&mut cur, &mut lebs, &mut ltab, geo.ltab_sz)?;
    let len = cur.len() + geo.ltab_sz;
    let alen = align(len, min_io);
    ltab[lebs.len()] = ((leb_size - alen) as u32, (alen - len) as u32);
    let mut b = BitWriter::new(geo.ltab_sz);
    b.put(2, 4);
    for &(f, d) in &ltab {
        b.put(f, geo.lpt_spc_bits);
        b.put(d, geo.lpt_spc_bits);
    }
    cur.extend(b.finish());
    cur.resize(alen, 0xff);
    let nhead = (lpt_first + lebs.len() as u32, alen as u32);
    lebs.push(cur);
    Ok(LptOut { lebs, root, nhead, ltab: at, lsave })
}

/// Whether two trees hold the same files: names, inode numbers, metadata, data as stored,
/// attributes - all that the writer keeps (not the sequence numbers it gives).
pub fn same(a: &Tree, b: &Tree) -> bool {
    let norm = |n: &TNode| {
        let mut n = n.clone();
        n.creat_sqnum = 0;
        if matches!(n.content, Content::Dir(_)) {
            n.size = 0;
        }
        n
    };
    let mut todo = vec![ROOT_INO as u64];
    let mut seen = HashSet::new();
    while let Some(i) = todo.pop() {
        if !seen.insert(i) {
            continue;
        }
        let (Some(x), Some(y)) = (a.nodes.get(&i), b.nodes.get(&i)) else { return false };
        if norm(x) != norm(y) {
            return false;
        }
        if let Content::Dir(d) = &x.content {
            todo.extend(d.values());
        }
    }
    true
}

#[cfg(test)]
pub(crate) mod tests {
    use super::*;

    /// A volume's contents from the writer's erase blocks.
    pub fn volume(lebs: &[Vec<u8>], leb_size: usize) -> Vec<u8> {
        let mut v = vec![0xffu8; lebs.len() * leb_size];
        for (i, l) in lebs.iter().enumerate() {
            v[i * leb_size..i * leb_size + l.len()].copy_from_slice(l);
        }
        v
    }

    /// A little pseudo-random generator, the same every run.
    pub struct Rng(u64);
    impl Rng {
        pub fn new(seed: u64) -> Rng {
            Rng(seed)
        }
        pub fn next(&mut self) -> u64 {
            self.0 ^= self.0 << 13;
            self.0 ^= self.0 >> 7;
            self.0 ^= self.0 << 17;
            self.0
        }
        pub fn bytes(&mut self, n: usize) -> Vec<u8> {
            (0..n).map(|_| self.next() as u8).collect()
        }
    }

    /// Text-like data that compresses.
    fn text(n: usize, seed: u64) -> Vec<u8> {
        let mut r = Rng::new(seed);
        let words = ["G1 ", "X", "Y", "E", "0.", "12", "345", "\n", "F3000 ", ";comment ", "M104 S", "220"];
        let mut out = Vec::new();
        while out.len() < n {
            out.extend_from_slice(words[(r.next() % words.len() as u64) as usize].as_bytes());
        }
        out.truncate(n);
        out
    }

    /// A tree with a bit of everything.
    pub fn sample() -> Tree {
        let mut t = Tree::new();
        t.write_file("/.fs_state_not", b"", 0o644).unwrap();
        t.symlink("/.fs_state", "2").unwrap();
        t.mkdirs("/upper/etc/init.d", 0o755).unwrap();
        t.mkdirs("/work", 0o755).unwrap();
        t.write_file("/upper/etc/init.d/adbd", b"#!/bin/sh /etc/rc.common\nSTART=80\n", 0o755).unwrap();
        t.symlink("/upper/etc/rc.d/S80adbd", "../init.d/adbd").unwrap();
        t.mknod("/upper/etc/rc.d/S99app", S_IFCHR, 0, 0, 0).unwrap(); // an overlayfs whiteout
        t.mknod("/dev-null", S_IFCHR, 0o666, 1, 3).unwrap();
        t.mknod("/fifo", S_IFIFO, 0o644, 0, 0).unwrap();
        t.set_xattr("/upper/etc", b"trusted.overlay.opaque", b"y").unwrap();
        t.set_xattr("/upper/etc/init.d/adbd", b"user.a", &[7u8; 300]).unwrap();
        t.write_file("/big.gcode", &text(300_000, 1), 0o644).unwrap();
        t.write_file("/random.bin", &Rng::new(5).bytes(20_000), 0o600).unwrap();
        t.write_file("/block", &[0x5a; 4096], 0o644).unwrap();
        t.write_file("/block-and-1", &[0x5b; 4097], 0o644).unwrap();
        t.mkdirs("/many", 0o700).unwrap();
        for i in 0..150 {
            t.write_file(&format!("/many/file-{i:03}-{}", "x".repeat(i % 60)), format!("number {i}\n").as_bytes(), 0o644).unwrap();
        }
        t.mkdirs("/many/sub/deeper", 0o755).unwrap();
        // a hard link: two names, one inode
        let inum = t.lookup("/block").unwrap();
        t.link(t.lookup("/many/sub").unwrap(), b"block-again", inum).unwrap();
        // a file with a hole: blocks 0 and 3 only
        let mut blocks = BTreeMap::new();
        blocks.insert(0, Block::of(&[1u8; 4096]));
        blocks.insert(3, Block::of(&[2u8; 100]));
        let mut n = Tree::fresh(S_IFREG | 0o644, Content::File(blocks));
        n.size = 3 * 4096 + 100;
        t.put("/sparse", n).unwrap();
        t
    }

    /// A few files, for a volume the printer's kernel then writes a journal into (the fixture).
    pub fn small() -> Tree {
        let mut t = Tree::new();
        t.mkdirs("/d/e", 0o755).unwrap();
        t.write_file("/d/text.gcode", &text(20_000, 11), 0o644).unwrap();
        t.write_file("/d/e/keep", b"kept\n", 0o644).unwrap();
        t.write_file("/gone", b"to be deleted\n", 0o644).unwrap();
        t.write_file("/shrink", &text(9000, 12), 0o644).unwrap();
        t.symlink("/link", "d/text.gcode").unwrap();
        t
    }

    fn k3() -> Geometry {
        Geometry::new(64, 258_048, 4096).unwrap()
    }

    /// The writer's output read back, and checked the way the kernel would see it.
    fn round_trip(t: &Tree, g: &Geometry) -> Fs {
        let lebs = write(t, g).unwrap();
        assert_eq!(lebs.len(), g.sb.leb_cnt as usize);
        let ls = g.sb.leb_size as usize;
        for l in &lebs {
            assert!(l.len() <= ls && l.len() % g.sb.min_io as usize == 0);
        }
        let fs = Fs::read(volume(&lebs, ls), ls).unwrap();
        assert_eq!(fs.replayed, 0);
        assert!(!fs.unclean);
        check_space(&fs);
        let back = fs.to_tree().unwrap();
        same_files(t, &back);
        assert!(same(t, &back));
        fs
    }

    /// Everything reachable, with its metadata and data, alike in both.
    fn same_files(a: &Tree, b: &Tree) {
        fn walk(t: &Tree, inum: u64, path: String, out: &mut Vec<(String, u32, u64, Vec<u8>, BTreeMap<Vec<u8>, Vec<u8>>)>) {
            let n = &t.nodes[&inum];
            let data = match &n.content {
                Content::File(_) => t.read(&path).unwrap(),
                Content::Other(d) => d.clone(),
                Content::Dir(_) => Vec::new(),
            };
            out.push((path.clone(), n.mode, if matches!(n.content, Content::Dir(_)) { 0 } else { n.size }, data, n.xattrs.clone()));
            if let Content::Dir(d) = &n.content {
                for (name, &c) in d {
                    walk(t, c, format!("{path}/{}", String::from_utf8_lossy(name)), out);
                }
            }
        }
        let (mut x, mut y) = (Vec::new(), Vec::new());
        walk(a, 1, String::new(), &mut x);
        walk(b, 1, String::new(), &mut y);
        assert_eq!(x.len(), y.len());
        for (p, q) in x.iter().zip(&y) {
            assert_eq!(p, q, "{}", p.0);
        }
    }

    /// The LEB properties tree, the master node's totals and the erase blocks' contents agree.
    fn check_space(fs: &Fs) {
        let s = &fs.sb;
        let ls = s.leb_size as usize;
        let lp = fs.lprops().unwrap();
        assert_eq!(lp.len() as u32, s.leb_cnt - s.main_first());
        // the live nodes: those in the index and the index nodes
        let mut live: HashMap<u32, usize> = HashMap::new();
        for z in fs.tnc.values() {
            *live.entry(z.lnum).or_default() += align(z.len as usize, 8);
        }
        let mut idx_bytes = 0u64;
        let mut stack = vec![fs.master.root];
        while let Some((l, o, n)) = stack.pop() {
            *live.entry(l).or_default() += align(n as usize, 8);
            idx_bytes += align(n as usize, 8) as u64;
            let node = fs.node(Zbr { lnum: l, offs: o, len: n }, N_IDX).unwrap();
            if le16(node, CH + 2) > 0 {
                for i in 0..le16(node, CH) as usize {
                    let b = IDX_SZ + i * BRANCH;
                    stack.push((le32(node, b), le32(node, b + 4), le32(node, b + 8)));
                }
            }
        }
        assert_eq!(idx_bytes, fs.master.index_size);
        let (mut free, mut dirty) = (0u64, 0u64);
        for (i, &(f, d, _)) in lp.iter().enumerate() {
            let lnum = s.main_first() + i as u32;
            let leb = fs.leb(lnum).unwrap();
            let end = ls - leb.iter().rev().take_while(|&&b| b == 0xff).count();
            assert_eq!(f as usize, ls - align(end, s.min_io as usize), "free of {lnum}");
            assert_eq!((ls as u32 - f - d) as usize, live.get(&lnum).copied().unwrap_or(0), "used of {lnum}");
            let (nodes, clean) = scan(leb, 0);
            assert!(clean, "erase block {lnum} scans cleanly");
            assert_eq!(nodes.iter().map(|n| align(n.len, 8)).sum::<usize>(), live.get(&lnum).copied().unwrap_or(0));
            free += f as u64;
            dirty += d as u64;
        }
        assert_eq!((free, dirty), (fs.master.totals[0], fs.master.totals[1]));
        assert!(lp[(fs.master.gc_lnum - s.main_first()) as usize].0 as usize == ls);
        assert!(lp[(fs.master.ihead.0 - s.main_first()) as usize].2);
    }

    #[test]
    fn checksums_and_hashes() {
        assert_eq!(crc16(b"123456789"), 0x4b37); // CRC-16/MODBUS: Linux's crc16 from 0xffff
        assert_eq!(crc32(b"123456789"), !0xcbf4_3926);
        assert_eq!(mask_hash(0), 3);
        assert_eq!(mask_hash(0x2000_0001), 4);
        // r5 as the kernel's C has it: each byte taken as a signed char (key.h)
        assert_eq!(r5(b""), 3);
        assert_eq!(r5(b"a"), mask_hash(((97 << 4) + (97 >> 4)) * 11));
        assert_eq!(r5(&[0xe4]), mask_hash(((-28i32 << 4) as u32).wrapping_add((-28i32 >> 4) as u32).wrapping_mul(11)));
        assert_eq!(calc_nnode_num(0, 0), 1);
        assert_eq!(calc_nnode_num(1, 2), 6);
        assert_eq!(calc_nnode_num(2, 5), 0b1_01_01);
    }

    #[test]
    fn lzo_both_ways() {
        let mut r = Rng::new(9);
        let mut cases: Vec<Vec<u8>> = vec![Vec::new(), vec![0], vec![0; 4096], text(4096, 2), text(130, 3), r.bytes(4096), b"abcabcabcabcabcabcabc".to_vec()];
        for n in [1, 2, 3, 4, 17, 18, 21, 238, 239, 255, 256, 1000, 3000] {
            cases.push(text(n, n as u64));
            cases.push(r.bytes(n));
        }
        // long runs: the lengths that go on in bytes of zeroes
        let mut runs = vec![b'x'; 2000];
        runs.extend(r.bytes(300));
        runs.extend(vec![b'y'; 1700]);
        cases.push(runs);
        for c in cases {
            let z = lzo_compress(&c).unwrap();
            assert_eq!(lzo_decompress(&z, c.len()).unwrap(), c, "{} bytes", c.len());
            // damaged: an error, never a panic, never the wrong length
            for cut in [0, 1, z.len() / 2, z.len().saturating_sub(1)] {
                if cut < z.len() {
                    assert!(lzo_decompress(&z[..cut], c.len()).is_err());
                }
            }
            if !c.is_empty() {
                assert!(lzo_decompress(&z, c.len() - 1).is_err());
            }
        }
        let mut r = Rng::new(77);
        for _ in 0..3000 {
            let n = (r.next() % 64) as usize;
            let junk = r.bytes(n);
            let _ = lzo_decompress(&junk, 4096);
        }
    }

    #[test]
    fn written_and_read_back() {
        let t = sample();
        let fs = round_trip(&t, &k3());
        // what the reader's own calls say
        let names: Vec<String> = fs.list("/").unwrap().iter().map(|e| String::from_utf8_lossy(&e.name).to_string()).collect();
        assert_eq!(names, [".fs_state", ".fs_state_not", "big.gcode", "block", "block-and-1", "dev-null", "fifo", "many", "random.bin", "sparse", "upper", "work"]);
        assert_eq!(fs.read_link("/.fs_state").unwrap(), "2");
        assert_eq!(fs.read_link("/upper/etc/rc.d/S80adbd").unwrap(), "../init.d/adbd");
        assert_eq!(fs.read_file("/big.gcode").unwrap(), text(300_000, 1));
        assert_eq!(fs.read_file("/many/file-007-xxxxxxx").unwrap(), b"number 7\n");
        let mut sparse = vec![1u8; 4096];
        sparse.extend(vec![0u8; 2 * 4096]);
        sparse.extend(vec![2u8; 100]);
        assert_eq!(fs.read_file("/sparse").unwrap(), sparse);
        assert!(fs.read_file("/upper").is_err());
        assert!(fs.read_file("/nothing").is_err());
        assert!(fs.list("/big.gcode").is_err());
        // inodes: modes, link counts, sizes as the kernel keeps them
        let root = fs.stat("/").unwrap();
        assert_eq!((root.inum, root.nlink, root.mode), (1, 2 + 3, S_IFDIR | 0o755));
        let many = fs.stat("/many").unwrap();
        assert_eq!(many.nlink, 3);
        let names: u64 = fs.list("/many").unwrap().iter().map(|e| dent_size(e.name.len())).sum();
        assert_eq!(many.size, INO_SZ as u64 + names);
        let block = fs.stat("/block").unwrap();
        assert_eq!((block.nlink, block.size), (2, 4096));
        assert_eq!(fs.lookup("/many/sub/block-again").unwrap(), block.inum);
        let wh = fs.stat("/upper/etc/rc.d/S99app").unwrap();
        assert_eq!((wh.mode, wh.data.clone(), wh.size), (S_IFCHR, vec![0, 0, 0, 0], 4));
        assert_eq!(fs.stat("/dev-null").unwrap().data, (1u32 << 8 | 3).to_le_bytes());
        assert_eq!(fs.stat("/fifo").unwrap().mode, S_IFIFO | 0o644);
        let etc = fs.lookup("/upper/etc").unwrap();
        assert_eq!(fs.xattrs(etc).unwrap(), [(b"trusted.overlay.opaque".to_vec(), b"y".to_vec())]);
        let adbd = fs.stat("/upper/etc/init.d/adbd").unwrap();
        assert_eq!(adbd.mode, S_IFREG | 0o755);
        assert_eq!(fs.xattrs(adbd.inum).unwrap()[0].1, vec![7u8; 300]);
        let raw = fs.node(fs.tnc[&(Key::ino(adbd.inum as u32), Vec::new())], N_INO).unwrap();
        assert_eq!((le32(raw, 116), le32(raw, 120), le32(raw, 128)), (1, (dent_size(6) + align(INO_SZ + 300 + 1, 8) as u64) as u32, 6));
        assert!(fs.highest_inum > FIRST_INO);
        // the text compressed, the random data not
        let gz = fs.lookup("/big.gcode").unwrap();
        let first = fs.node(fs.tnc[&(Key::new(gz as u32, K_DATA, 0), Vec::new())], N_DATA).unwrap();
        assert_eq!(le16(first, CH + 20), COMPR_LZO);
        let rnd = fs.lookup("/random.bin").unwrap();
        let first = fs.node(fs.tnc[&(Key::new(rnd as u32, K_DATA, 0), Vec::new())], N_DATA).unwrap();
        assert_eq!(le16(first, CH + 20), COMPR_NONE);
        // more than one level of index
        let root_idx = fs.node(Zbr { lnum: fs.master.root.0, offs: fs.master.root.1, len: fs.master.root.2 }, N_IDX).unwrap();
        assert!(le16(root_idx, CH + 2) >= 2);
        // written again from what was read: the same files, newer sequence numbers
        let g2 = Geometry::of(&fs);
        assert_eq!((g2.sb.uuid, g2.cmt_no), (fs.sb.uuid, fs.master.cmt_no + 1));
        assert!(g2.sqnum > fs.master.sqnum);
        let fs2 = round_trip(&fs.to_tree().unwrap(), &g2);
        assert!(fs2.master.sqnum > fs.master.sqnum);
        assert_eq!(fs2.sb.uuid, fs.sb.uuid);
    }

    #[test]
    fn geometries() {
        // the K3's two volumes as its firmware's mkfs.ubifs made them: log 4, LPT 2, orphans 1
        // (seen); ours from the kernel's rules
        let g = k3();
        assert_eq!((g.sb.log_lebs, g.sb.lpt_lebs, g.sb.orph_lebs, g.sb.main_first()), (3, 2, 2, 10));
        assert_eq!(g.sb.flags & SB_BIGLPT, 0);
        let g = Geometry::new(245, 258_048, 4096).unwrap();
        assert_eq!(g.sb.lpt_lebs, 2);
        // small erase blocks, many of them: the big model, and an empty tree written and read
        for (cnt, leb, io) in [(17, 15 * 1024, 512), (40, 16384, 2048), (6000, 15360, 512), (300, 131_072, 2048)] {
            let g = Geometry::new(cnt, leb, io).unwrap();
            if cnt == 6000 {
                assert!(g.sb.flags & SB_BIGLPT != 0);
            }
            let mut t = Tree::new();
            t.write_file("/a", b"hello", 0o644).unwrap();
            round_trip(&t, &g);
        }
        assert!(Geometry::new(16, 16384, 2048).is_err());
    }

    #[test]
    fn big_lpt_and_full_index() {
        let g = Geometry::new(6000, 15360, 512).unwrap();
        let mut t = Tree::new();
        for d in 0..20 {
            for f in 0..60 {
                t.write_file(&format!("/d{d}/f{f}"), &text(5000 + f * 13, (d * 100 + f) as u64), 0o644).unwrap();
            }
        }
        let fs = round_trip(&t, &g);
        assert!(fs.sb.flags & SB_BIGLPT != 0);
    }

    #[test]
    fn what_does_not_fit_is_refused() {
        let g = Geometry::new(20, 16384, 2048).unwrap();
        let mut t = Tree::new();
        t.write_file("/random", &Rng::new(3).bytes(200_000), 0o644).unwrap();
        let e = write(&t, &g).unwrap_err().to_string();
        assert!(e.contains("do not fit"), "{e}");
        // names and attributes the format cannot hold
        let mut t = Tree::new();
        assert!(t.write_file(&format!("/{}", "n".repeat(256)), b"", 0o644).is_err());
        assert!(t.set_xattr("/", b"user.x", &[0; 4097]).is_err());
        assert!(t.write_file("/a/../b", b"", 0o644).is_err());
        t.write_file("/f", b"x", 0o644).unwrap();
        assert!(t.write_file("/f/g", b"", 0o644).is_err());
        assert!(t.mkdirs("/f", 0o755).is_err());
    }

    /// The fixture: a volume of 48 erase blocks the writer made from `small()`, which the K3's
    /// own kernel then mounted and changed, and which was switched off with the changes only
    /// in its journal (~/scribbler-work/src/ubifs.md, "the journal fixture").
    pub fn k3_journal() -> (Vec<u8>, usize) {
        use std::io::Read;
        let mut raw = Vec::new();
        flate2::read::GzDecoder::new(&include_bytes!("testdata/k3-journal.ubifs.gz")[..]).read_to_end(&mut raw).unwrap();
        assert_eq!(&raw[..8], b"UBIFSFIX");
        let (leb, lebs) = (le32(&raw, 8) as usize, le32(&raw, 12) as usize);
        let mut vol = vec![0xffu8; leb * lebs];
        let mut at = 16;
        while at < raw.len() {
            let (lnum, len) = (le32(&raw, at) as usize, le32(&raw, at + 4) as usize);
            vol[lnum * leb..lnum * leb + len].copy_from_slice(&raw[at + 8..at + 8 + len]);
            at += 8 + len;
        }
        (vol, leb)
    }

    #[test]
    fn a_journal_the_k3s_kernel_wrote() {
        let (vol, leb) = k3_journal();
        let fs = Fs::read(vol.clone(), leb).unwrap();
        assert!(fs.unclean && fs.replayed > 50, "replayed {}", fs.replayed);
        // what the printer did (k3run/fixture.sh), as it read it back before the power went
        let mut gcode = String::new();
        for i in 0..2000 {
            gcode.push_str(&format!("G1 X{i} Y{} ; journal {i}\n", i * 7));
        }
        assert_eq!(fs.read_file("/d/new.gcode").unwrap(), gcode.as_bytes());
        assert_eq!(fs.read_file("/shrink").unwrap(), &text(9000, 12)[..5000]);
        let mut t = text(20_000, 11);
        t[8190..8194].copy_from_slice(b"ZZZZ");
        assert_eq!(fs.read_file("/d/text.gcode").unwrap(), t);
        assert_eq!(fs.read_file("/d/kept").unwrap(), b"kept\n");
        let kept = fs.stat("/d/kept").unwrap();
        assert_eq!((kept.nlink, fs.lookup("/hard").unwrap()), (2, kept.inum));
        assert_eq!(fs.xattrs(kept.inum).unwrap(), [(b"user.fixture".to_vec(), b"journal value".to_vec())]);
        assert_eq!(fs.read_file("/d/f/inner").unwrap(), b"inner\n");
        assert_eq!(fs.read_link("/d/link2").unwrap(), "kept");
        assert_eq!(fs.read_link("/link").unwrap(), "d/text.gcode");
        assert!(fs.lookup("/gone").is_err() && fs.lookup("/d/e").is_err());
        let names: Vec<_> = fs.list("/d").unwrap().into_iter().map(|e| String::from_utf8(e.name).unwrap()).collect();
        assert_eq!(names, ["f", "kept", "link2", "new.gcode", "text.gcode"]);
        // made a clean file system again, with all of it
        let again = round_trip(&fs.to_tree().unwrap(), &Geometry::of(&fs));
        assert_eq!(again.read_file("/d/new.gcode").unwrap(), gcode.as_bytes());
    }

    /// Damage anywhere: an error or a reading, never a panic, never more memory than is sane.
    #[test]
    fn damaged_volumes() {
        let lebs = write(&sample(), &k3()).unwrap();
        let clean = volume(&lebs, 258_048);
        let (journal, _) = k3_journal();
        let mut r = Rng::new(1234);
        for (n, base) in [clean, journal].into_iter().enumerate() {
            let used: Vec<usize> = (0..base.len() / 4096).filter(|p| base[p * 4096..(p + 1) * 4096].iter().any(|&b| b != 0xff)).collect();
            for round in 0..400 {
                let mut v = base.clone();
                let hits = 1 + r.next() % 4;
                for _ in 0..hits {
                    let page = used[(r.next() % used.len() as u64) as usize];
                    let at = page * 4096 + (r.next() % 4096) as usize;
                    let end = v.len();
                    match r.next() % 3 {
                        0 => v[at] ^= 1 << (r.next() % 8),
                        1 => v[at..(at + 64).min(end)].fill(0xff),
                        _ => {
                            let junk = r.bytes(8);
                            let n = (end - at).min(8);
                            v[at..at + n].copy_from_slice(&junk[..n]);
                        }
                    }
                }
                if let Ok(fs) = Fs::read(v, 258_048) {
                    let _ = fs.to_tree();
                    let _ = fs.list("/");
                    let _ = fs.read_file("/big.gcode");
                    let _ = fs.read_file("/d/new.gcode");
                    let _ = fs.lprops();
                }
                let _ = (n, round);
            }
        }
        // not a file system at all
        assert!(Fs::read(vec![0xff; 20 * 258_048], 258_048).is_err());
        assert!(Fs::read(vec![0; 20 * 258_048], 258_048).is_err());
        assert!(Fs::read(vec![0; 100], 258_048).is_err());
    }

    #[test]
    fn tree_changes() {
        let mut t = sample();
        t.write_file("/upper/etc/init.d/adbd", b"new", 0o700).unwrap();
        assert_eq!(t.read("/upper/etc/init.d/adbd").unwrap(), b"new");
        // the file's attribute stays with it
        assert_eq!(t.get("/upper/etc/init.d/adbd").unwrap().xattrs.len(), 1);
        assert!(t.remove("/many").unwrap());
        assert!(!t.remove("/many").unwrap());
        assert!(t.remove("/block").unwrap()); // one of its two names
        t.symlink("/fifo", "elsewhere").unwrap(); // in place of the fifo
        assert!(t.write_file("/upper", b"", 0o644).is_err()); // not in place of a directory
        let fs = round_trip(&t, &k3());
        assert!(fs.lookup("/many").is_err());
        assert!(fs.lookup("/block").is_err());
        assert_eq!(fs.read_link("/fifo").unwrap(), "elsewhere");
        assert_eq!(fs.read_file("/upper/etc/init.d/adbd").unwrap(), b"new");
    }
}
