//! The kernel image of Creality's X2000E printers on the CFS-C firmware line (the K1 family,
//! V1.1.0.27, Linux 5.10), read and rebuilt with files added to its initramfs - where that
//! firmware keeps its whole root file system. The recipe is the one of the owner's on-printer
//! fix (github.com/destinal/k1-cfsc-fix, docs/kernel-repack.md and payload/kimage.py), here
//! in Rust so that it runs on every computer the launcher does, with nothing to install:
//!
//! 1. uImage: 64-byte header (magic 27051956, header CRC, data CRC), a MIPS Linux kernel, not
//!    compressed. Its data is an Ingenic xImage.
//! 2. xImage: a self-unpacking loader that calls its gunzip with `lui a0 / addiu a0` = where the
//!    gzip data starts and `lui a1 / ori a1` = its exact length. The loader is not changed: the
//!    new gzip data has exactly the old length, made up with spaces after the file name in its
//!    header (FNAME), which the loader skips.
//! 3. vmlinux: the initramfs is the XZ stream whose length is stored right after it at the next
//!    8-byte boundary (`__initramfs_size`). The new stream goes in the same place and must not be
//!    longer; the size word is set to its length and the rest of the room is zeroed.
//! 4. initramfs: the original newc cpio byte for byte, then a second cpio with the added files.
//!    The kernel unpacks both; a file of the second replaces one of the same name.
//! 5. XZ as the kernel's decompressor takes it: CRC32 check (not CRC64), LZMA2 alone (it has no
//!    MIPS BCJ filter). lc=0 lp=2 pb=2 suit 32-bit MIPS code and make the stream about 19 KB
//!    shorter than Creality's, which is the room for additions (about 12-20 KB).
//!
//! The encoder is lzma-rust2 (pure Rust, a port of XZ for Java's encoder: the same LZMA2 "normal"
//! mode with a binary-tree match finder as liblzma's presets), already in the program through
//! sevenz-rust2: no C library to build for each system, no xz program at run time.
//! Everything built is read back the long way before it is used (`rebuild`).

use anyhow::{anyhow, bail, Context, Result};
use std::io::{Read, Write};

const UIMAGE_MAGIC: u32 = 0x2705_1956;
const XZ_MAGIC: &[u8] = b"\xfd7zXZ\x00";
/// The LZMA2 filter's id in an XZ block header.
const XZ_FILTER_LZMA2: u8 = 0x21;

fn crc32(d: &[u8]) -> u32 {
    let mut c = flate2::Crc::new();
    c.update(d);
    c.sum()
}

fn be32(b: &[u8], o: usize) -> u32 {
    u32::from_be_bytes(b[o..o + 4].try_into().unwrap())
}

fn le32(b: &[u8], o: usize) -> u32 {
    u32::from_le_bytes(b[o..o + 4].try_into().unwrap())
}

fn find(hay: &[u8], needle: &[u8], from: usize) -> Option<usize> {
    if from >= hay.len() {
        return None;
    }
    hay[from..].windows(needle.len()).position(|w| w == needle).map(|p| p + from)
}

/// A kernel image taken apart.
pub struct Image {
    header: [u8; 64],
    pub name: String,
    pub load: u32,
    /// the uImage's data: the xImage
    payload: Vec<u8>,
    gzip_at: usize,
    gzip_len: usize,
    mtime: [u8; 4],
    pub vmlinux: Vec<u8>,
    /// (start, length, where `__initramfs_size` is) in vmlinux
    pub initramfs: (usize, usize, usize),
    /// the uImage's whole length (header + data); what follows in a partition is not its
    pub len: usize,
}

/// A file (or directory) for the initramfs: its path without the leading "/", its mode with the
/// type bits (0o100755, 0o040755), its contents.
#[derive(Clone, Debug, PartialEq)]
pub struct Entry {
    pub name: String,
    pub mode: u32,
    pub data: Vec<u8>,
}

impl Entry {
    pub fn file(name: &str, mode: u32, data: &[u8]) -> Entry {
        Entry { name: name.trim_start_matches('/').to_string(), mode: 0o100000 | (mode & 0o7777), data: data.to_vec() }
    }
}

/// What `rebuild` did.
#[derive(Debug)]
pub struct Report {
    /// the initramfs's old and new XZ length: the room, and how much of it is used
    pub old_xz: usize,
    pub new_xz: usize,
    pub added: usize,
}

fn uimage(d: &[u8]) -> Result<([u8; 64], u32, String, &[u8])> {
    if d.len() < 64 || be32(d, 0) != UIMAGE_MAGIC {
        bail!("not a uImage");
    }
    let mut h: [u8; 64] = d[..64].try_into().unwrap();
    let hcrc = be32(&h, 4);
    h[4..8].fill(0);
    if crc32(&h) != hcrc {
        bail!("the uImage header's CRC is wrong");
    }
    let size = be32(d, 12) as usize;
    let load = be32(d, 16);
    if d.len() < 64 + size {
        bail!("the uImage is cut short");
    }
    let data = &d[64..64 + size];
    if crc32(data) != be32(d, 24) {
        bail!("the uImage data's CRC is wrong");
    }
    if (d[28], d[29], d[30], d[31]) != (5, 5, 2, 0) {
        bail!("not an uncompressed MIPS Linux kernel uImage (os {} arch {} type {} comp {})", d[28], d[29], d[30], d[31]);
    }
    let name = String::from_utf8_lossy(d[32..64].split(|&b| b == 0).next().unwrap_or(&[])).to_string();
    Ok((d[..64].try_into().unwrap(), load, name, data))
}

fn make_uimage(old_header: &[u8; 64], payload: &[u8]) -> Vec<u8> {
    let mut h = *old_header;
    h[12..16].copy_from_slice(&(payload.len() as u32).to_be_bytes());
    h[24..28].copy_from_slice(&crc32(payload).to_be_bytes());
    h[4..8].fill(0);
    let c = crc32(&h);
    h[4..8].copy_from_slice(&c.to_be_bytes());
    let mut out = h.to_vec();
    out.extend_from_slice(payload);
    out
}

/// Where the xImage loader's gunzip reads from: (offset in the payload, length, where the
/// instructions are).
fn find_gzip(payload: &[u8], load: u32) -> Result<(usize, usize)> {
    let end = payload.len().min(0x400).saturating_sub(16);
    for i in (0..end).step_by(4) {
        let w: Vec<u32> = (0..4).map(|k| le32(payload, i + 4 * k)).collect();
        if w[0] >> 16 == 0x3c04 && w[1] >> 16 == 0x2484 && w[2] >> 16 == 0x3c05 && w[3] >> 16 == 0x34a5 {
            let start = ((w[0] & 0xffff) << 16).wrapping_add((w[1] & 0xffff) as i16 as i32 as u32);
            let length = (((w[2] & 0xffff) << 16) | (w[3] & 0xffff)) as usize;
            let off = start.wrapping_sub(load) as usize;
            if off > 0 && off < payload.len() && payload[off..].starts_with(b"\x1f\x8b\x08") && off + length <= payload.len() {
                return Ok((off, length));
            }
        }
    }
    bail!("the xImage loader does not say where its gzip data is (an unknown loader)")
}

/// The data of a gzip member that must end exactly at the end of `g`; and its mtime.
fn gunzip_exact(g: &[u8]) -> Result<(Vec<u8>, [u8; 4])> {
    if !g.starts_with(b"\x1f\x8b\x08") {
        bail!("not gzip data");
    }
    let flags = g[3];
    if flags & !0x08 != 0 {
        bail!("a gzip header with fields other than a file name (flags {flags:#x})");
    }
    let mut p = 10;
    if flags & 0x08 != 0 {
        p = find(g, b"\0", 10).ok_or_else(|| anyhow!("gzip file name without an end"))? + 1;
    }
    let mut dec = flate2::bufread::DeflateDecoder::new(&g[p..]);
    let mut out = Vec::with_capacity(16 << 20);
    dec.read_to_end(&mut out).map_err(|e| anyhow!("the kernel's gzip data is damaged: {e}"))?;
    let end = p + dec.total_in() as usize;
    if end + 8 != g.len() {
        bail!("the gzip data does not end where the loader says");
    }
    if crc32(&out) != le32(g, end) || out.len() as u32 != le32(g, end + 4) {
        bail!("the gzip data's CRC or size is wrong");
    }
    Ok((out, g[4..8].try_into().unwrap()))
}

/// gzip of `data` exactly `length` bytes long: FNAME "vmlinux.bin" and as many spaces as fill it.
fn gzip_to_length(data: &[u8], length: usize, mtime: [u8; 4]) -> Result<Vec<u8>> {
    let mut e = flate2::write::DeflateEncoder::new(Vec::new(), flate2::Compression::best());
    e.write_all(data)?;
    let body = e.finish()?;
    let base = b"vmlinux.bin";
    let fixed = 10 + base.len() + 1 + body.len() + 8;
    if fixed > length {
        bail!("the rebuilt kernel does not fit: its gzip data is {} bytes too long", fixed - length);
    }
    let mut out = Vec::with_capacity(length);
    out.extend_from_slice(b"\x1f\x8b\x08\x08");
    out.extend_from_slice(&mtime);
    out.extend_from_slice(b"\x02\x03");
    out.extend_from_slice(base);
    out.resize(out.len() + (length - fixed), b' ');
    out.push(0);
    out.extend_from_slice(&body);
    out.extend_from_slice(&crc32(data).to_le_bytes());
    out.extend_from_slice(&(data.len() as u32).to_le_bytes());
    debug_assert_eq!(out.len(), length);
    Ok(out)
}

/// (start, length, where its size is) of the XZ initramfs in vmlinux: the stream whose length
/// is stored right after it, at the next 8-byte boundary - or, after a rebuild that made it
/// shorter, after the zeros that fill the rest of the old room.
fn find_initramfs(v: &[u8]) -> Result<(usize, usize, usize)> {
    let mut found = None;
    let mut i = find(v, XZ_MAGIC, 0);
    while let Some(s) = i {
        if s + 12 <= v.len() && crc32(&v[s + 6..s + 8]) == le32(v, s + 8) {
            let flags = [v[s + 6], v[s + 7]];
            let mut j = find(v, b"YZ", s + 24);
            while let Some(y) = j {
                if y + 8 > v.len() {
                    break;
                }
                let end = y + 2;
                let mut so = (end + 3) & !3;
                while so + 4 <= v.len() && so - end < (1 << 20) && le32(v, so) == 0 {
                    so += 4;
                }
                if (end - s) % 4 == 0 && so % 8 == 0 && so + 4 <= v.len() && le32(v, so) as usize == end - s
                    && v[end - 4..end - 2] == flags && crc32(&v[end - 8..end - 2]) == le32(v, end - 12)
                {
                    if found.is_some() {
                        bail!("more than one XZ stream could be the initramfs");
                    }
                    found = Some((s, end - s, so));
                    break;
                }
                j = find(v, b"YZ", y + 1);
            }
        }
        i = find(v, XZ_MAGIC, s + 1);
    }
    let found = found.ok_or_else(|| anyhow!("no XZ initramfs with its size after it in this kernel"))?;
    if v[found.0 + 7] != 0x01 {
        bail!("the initramfs does not use a CRC32 check");
    }
    Ok(found)
}

fn varint(o: &mut Vec<u8>, mut v: u64) {
    while v >= 0x80 {
        o.push(v as u8 | 0x80);
        v >>= 7;
    }
    o.push(v as u8);
}

/// LZMA2's dictionary property: the smallest size of its kind that holds `d`.
fn dict_prop(d: u32) -> u8 {
    (0u8..40).find(|&p| ((2 | (p as u64 & 1)) << (p / 2 + 11)) >= d as u64).unwrap_or(40)
}

fn dict_size(prop: u8) -> Result<u32> {
    match prop {
        0..=39 => Ok(((2 | (prop as u64 & 1)) << (prop / 2 + 11)) as u32),
        40 => Ok(u32::MAX),
        _ => bail!("the XZ stream's dictionary size is not valid"),
    }
}

/// An XZ stream around LZMA2 data (ending with its end marker) for `data`, as the kernel's
/// decoder (lib/xz) takes it: CRC32 check, one block, LZMA2 its only filter. Written here, not
/// by a library, so that there is nothing else in it.
fn xz_stream(lzma2: &[u8], data: &[u8], prop: u8) -> Vec<u8> {
    let mut x = XZ_MAGIC.to_vec();
    x.extend_from_slice(&[0, 1]);
    x.extend_from_slice(&crc32(&[0, 1]).to_le_bytes());
    // block header: 12 bytes (size byte 2), no sizes in it, one filter
    let bh = [2u8, 0, XZ_FILTER_LZMA2, 1, prop, 0, 0, 0];
    x.extend_from_slice(&bh);
    x.extend_from_slice(&crc32(&bh).to_le_bytes());
    x.extend_from_slice(lzma2);
    let unpadded = 12 + lzma2.len() + 4;
    x.resize((x.len() + 3) & !3, 0);
    x.extend_from_slice(&crc32(data).to_le_bytes());
    let mut idx = vec![0u8];
    varint(&mut idx, 1);
    varint(&mut idx, unpadded as u64);
    varint(&mut idx, data.len() as u64);
    idx.resize((idx.len() + 3) & !3, 0);
    let c = crc32(&idx);
    idx.extend_from_slice(&c.to_le_bytes());
    x.extend_from_slice(&idx);
    let mut foot = ((idx.len() / 4 - 1) as u32).to_le_bytes().to_vec();
    foot.extend_from_slice(&[0, 1]);
    x.extend_from_slice(&crc32(&foot).to_le_bytes());
    x.extend_from_slice(&foot);
    x.extend_from_slice(b"YZ");
    x
}

/// XZ for the kernel's initramfs (see the top): LZMA2 by lzma-rust2's encoder, the strongest
/// settings it has (nothing is too slow or too big on a computer), lc=0 lp=2 pb=2.
pub fn xz(data: &[u8]) -> Result<Vec<u8>> {
    use lzma_rust2::{Lzma2Options, Lzma2Writer, LzmaOptions};
    let mut l = LzmaOptions::with_preset(9);
    // the dictionary: as Creality's (xz -6: 8 MiB), smaller for a smaller input
    l.dict_size = (data.len().max(4096).next_power_of_two() as u32).min(8 << 20);
    l.lc = 0;
    l.lp = 2;
    l.pb = 2;
    l.nice_len = LzmaOptions::NICE_LEN_MAX;
    let prop = dict_prop(l.dict_size);
    let mut w = Lzma2Writer::new(Vec::with_capacity(data.len() / 3), Lzma2Options { lzma_options: l, ..Default::default() });
    w.write_all(data)?;
    let body = w.finish().map_err(|e| anyhow!("XZ: {e}"))?;
    Ok(xz_stream(&body, data, prop))
}

/// An XZ stream unpacked, refused unless the kernel could unpack it too: CRC32 check, LZMA2 as
/// each block's only filter; every checksum (header, blocks, index, footer, data) checked.
pub fn unxz(x: &[u8]) -> Result<Vec<u8>> {
    let bad = |what: &str| anyhow!("the initramfs's XZ stream: {what}");
    if x.len() < 32 || !x.starts_with(XZ_MAGIC) || crc32(&x[6..8]) != le32(x, 8) {
        return Err(bad("no XZ stream header"));
    }
    if x[6] != 0 || x[7] != 0x01 {
        return Err(bad("not a CRC32 check, which the kernel's decoder needs"));
    }
    let f = x.len() - 12;
    if &x[f + 10..] != b"YZ" || x[f + 8..f + 10] != x[6..8] || crc32(&x[f + 4..f + 10]) != le32(x, f) {
        return Err(bad("no valid stream footer"));
    }
    let isize = (le32(x, f + 4) as usize + 1) * 4;
    let ix = f.checked_sub(isize).filter(|&i| i >= 12).ok_or_else(|| bad("the index is out of place"))?;
    if x[ix] != 0 || crc32(&x[ix..f - 4]) != le32(x, f - 4) {
        return Err(bad("the index is damaged"));
    }
    let mut p = ix + 1;
    let get = |p: &mut usize| -> Result<u64> {
        let mut v = 0u64;
        for k in 0..9 {
            let c = *x.get(*p).ok_or_else(|| bad("the index is cut short"))?;
            *p += 1;
            v |= ((c & 0x7f) as u64) << (7 * k);
            if c & 0x80 == 0 {
                return Ok(v);
            }
        }
        Err(bad("a number in the index is too long"))
    };
    let count = get(&mut p)?;
    let mut records = Vec::new();
    for _ in 0..count {
        records.push((get(&mut p)? as usize, get(&mut p)? as usize));
    }
    let mut out = Vec::with_capacity(records.iter().map(|r| r.1).sum());
    let mut b = 12;
    for (unpadded, size) in records {
        let hs = (x[b] as usize + 1) * 4;
        if x[b] == 0 || b + hs > ix || crc32(&x[b..b + hs - 4]) != le32(x, b + hs - 4) {
            return Err(bad("a block header is damaged"));
        }
        let flags = x[b + 1];
        if flags & 0x03 != 0 {
            return Err(bad("a filter before LZMA2, which the kernel's decoder cannot undo"));
        }
        if flags & 0x3c != 0 {
            return Err(bad("unknown block flags"));
        }
        let mut q = b + 2;
        if flags & 0x40 != 0 {
            get(&mut q)?;
        }
        if flags & 0x80 != 0 {
            get(&mut q)?;
        }
        if get(&mut q)? != XZ_FILTER_LZMA2 as u64 || get(&mut q)? != 1 {
            return Err(bad("the filter is not LZMA2"));
        }
        let dict = dict_size(x[q])?;
        let end = b + unpadded.checked_sub(4).ok_or_else(|| bad("a block is too short"))?;
        if end <= b + hs || end > ix {
            return Err(bad("a block is out of place"));
        }
        let at = out.len();
        lzma_rust2::Lzma2Reader::new(&x[b + hs..end], dict, None).read_to_end(&mut out).map_err(|e| bad(&format!("does not unpack ({e})")))?;
        let check = (end + 3) & !3;
        if out.len() - at != size || crc32(&out[at..]) != le32(x, check) {
            return Err(bad("a block's size or CRC32 is wrong"));
        }
        b = check + 4;
    }
    if b != ix {
        return Err(bad("the blocks do not end where the index begins"));
    }
    Ok(out)
}

/// The entries of a newc cpio, all of its archives one after the other (zeros between them):
/// (name, mode, offset of the data, its length).
pub fn cpio_entries(c: &[u8]) -> Result<Vec<(String, u32, usize, usize)>> {
    let mut out = Vec::new();
    let mut p = 0;
    loop {
        while p < c.len() && c[p] == 0 {
            p += 1;
        }
        if p >= c.len() {
            return Ok(out);
        }
        if p % 4 != 0 || !c[p..].starts_with(b"070701") {
            bail!("initramfs: no newc header at {p:#x}");
        }
        loop {
            if p + 110 > c.len() || !c[p..].starts_with(b"070701") {
                bail!("initramfs: no newc header at {p:#x}");
            }
            let field = |k: usize| -> Result<usize> {
                let s = std::str::from_utf8(&c[p + 6 + 8 * k..p + 14 + 8 * k])?;
                Ok(usize::from_str_radix(s, 16)?)
            };
            let (mode, size, nsize) = (field(1)? as u32, field(6)?, field(11)?);
            if nsize == 0 || p + 110 + nsize > c.len() {
                bail!("initramfs: a damaged entry at {p:#x}");
            }
            let name = String::from_utf8_lossy(&c[p + 110..p + 110 + nsize - 1]).to_string();
            let dp = (p + 110 + nsize + 3) & !3;
            if name == "TRAILER!!!" {
                p = dp;
                break;
            }
            if dp + size > c.len() {
                bail!("initramfs: {name} is cut short");
            }
            out.push((name, mode, dp, size));
            p = (dp + size + 3) & !3;
        }
    }
}

fn cpio_entry(out: &mut Vec<u8>, name: &str, mode: u32, data: &[u8], ino: u32) {
    let nb = name.len() + 1;
    let fields = [ino, mode, 0, 0, 1, 0, data.len() as u32, 0, 0, 0, 0, nb as u32, 0];
    out.extend_from_slice(b"070701");
    for f in fields {
        out.extend_from_slice(format!("{f:08X}").as_bytes());
    }
    out.extend_from_slice(name.as_bytes());
    out.push(0);
    out.resize((out.len() + 3) & !3, 0);
    out.extend_from_slice(data);
    out.resize((out.len() + 3) & !3, 0);
}

/// A newc cpio of these entries, ended and padded to 512 bytes.
pub fn make_cpio(items: &[Entry]) -> Vec<u8> {
    let mut out = Vec::new();
    for (n, e) in items.iter().enumerate() {
        cpio_entry(&mut out, &e.name, e.mode, &e.data, 0x5c72_0000 + n as u32);
    }
    cpio_entry(&mut out, "TRAILER!!!", 0, &[], 0);
    out.resize((out.len() + 511) & !511, 0);
    out
}

/// A kernel image taken apart (`d` may go on after it: a partition's contents).
pub fn open(d: &[u8]) -> Result<Image> {
    let (header, load, name, payload) = uimage(d)?;
    let (gzip_at, gzip_len) = find_gzip(payload, load)?;
    let (vmlinux, mtime) = gunzip_exact(&payload[gzip_at..gzip_at + gzip_len])?;
    let initramfs = find_initramfs(&vmlinux)?;
    Ok(Image { header, name, load, len: 64 + payload.len(), payload: payload.to_vec(), gzip_at, gzip_len, mtime, vmlinux, initramfs })
}

impl Image {
    /// The initramfs, unpacked: one cpio archive or more.
    pub fn cpio(&self) -> Result<Vec<u8>> {
        let (s, n, _) = self.initramfs;
        unxz(&self.vmlinux[s..s + n])
    }

    /// A file of the initramfs (the last of that name: the one the kernel leaves).
    pub fn file(&self, name: &str) -> Result<Option<Vec<u8>>> {
        let c = self.cpio()?;
        let name = name.trim_start_matches('/');
        Ok(cpio_entries(&c)?.into_iter().filter(|e| e.0 == name).last().map(|(_, _, at, n)| c[at..at + n].to_vec()))
    }
}

/// The image `d` with `items` added to its initramfs (after what is there), the same length;
/// read back and checked before it is returned: uImage CRCs, the loader and everything around
/// the gzip data unchanged, gunzip with CRC and size, the initramfs found again, unpacked and
/// equal to what was built, vmlinux unchanged outside the initramfs's room.
pub fn rebuild(d: &[u8], items: &[Entry]) -> Result<(Vec<u8>, Report)> {
    if items.is_empty() {
        bail!("nothing to add to the initramfs");
    }
    let img = open(d)?;
    let (s, n, so) = img.initramfs;
    let mut c = img.cpio().context("reading the kernel's initramfs")?;
    cpio_entries(&c).context("reading the kernel's initramfs")?;
    c.extend_from_slice(&make_cpio(items));
    let blob = xz(&c)?;
    if blob.len() > n {
        bail!("the initramfs with the added files is {} bytes longer than the room for it ({} bytes)", blob.len() - n, n);
    }
    let mut v = img.vmlinux.clone();
    v[s..s + blob.len()].copy_from_slice(&blob);
    v[s + blob.len()..s + n].fill(0);
    v[so..so + 4].copy_from_slice(&(blob.len() as u32).to_le_bytes());
    let g = gzip_to_length(&v, img.gzip_len, img.mtime)?;
    let mut payload = img.payload.clone();
    payload[img.gzip_at..img.gzip_at + img.gzip_len].copy_from_slice(&g);
    let out = make_uimage(&img.header, &payload);

    // read back, the long way
    let chk = open(&out).context("the rebuilt kernel does not read back")?;
    let same_header = |a: &[u8; 64], b: &[u8; 64]| a[8..24] == b[8..24] && a[28..] == b[28..];
    if out.len() != img.len || !same_header(&chk.header, &img.header) || chk.initramfs.0 != s || chk.initramfs.1 != blob.len()
        || chk.initramfs.2 != so || chk.gzip_at != img.gzip_at || chk.gzip_len != img.gzip_len
        || chk.payload[..img.gzip_at] != img.payload[..img.gzip_at]
        || chk.payload[img.gzip_at + img.gzip_len..] != img.payload[img.gzip_at + img.gzip_len..]
    {
        bail!("the rebuilt kernel's layout is not the old one");
    }
    if chk.vmlinux[..s] != img.vmlinux[..s] || chk.vmlinux[so + 4..] != img.vmlinux[so + 4..] || chk.vmlinux[s..so + 4] != v[s..so + 4] {
        bail!("the rebuilt kernel differs outside its initramfs");
    }
    if chk.cpio()? != c {
        bail!("the rebuilt initramfs does not unpack to what was built");
    }
    Ok((out, Report { old_xz: n, new_xz: blob.len(), added: items.len() }))
}

#[cfg(test)]
mod tests {
    use super::*;

    /// An XZ stream that stores `data` in LZMA2's uncompressed chunks: an "old" initramfs
    /// with room to spare, made without the encoder under test.
    fn stored_xz(data: &[u8]) -> Vec<u8> {
        let mut body = Vec::new();
        for (k, chunk) in data.chunks(65536).enumerate() {
            body.push(if k == 0 { 1 } else { 2 });
            body.extend_from_slice(&((chunk.len() - 1) as u16).to_be_bytes());
            body.extend_from_slice(chunk);
        }
        body.push(0);
        xz_stream(&body, data, dict_prop(8 << 20))
    }

    /// A small kernel image laid out as Creality's: uImage, xImage loader with its gunzip's
    /// address and length, gzip (stored, so there is room), vmlinux with an XZ initramfs and its
    /// size word, padding after the gzip data.
    fn synthetic() -> (Vec<u8>, Vec<u8>) {
        let load = 0x80f0_0000u32;
        let mut cpio = Vec::new();
        let items: Vec<Entry> = (0..40).map(|k| Entry::file(&format!("bin/tool{k}"), 0o755,
            format!("#!/bin/sh\n# tool {k}\necho {}\n", "busybox applet ".repeat(k + 3)).as_bytes())).collect();
        cpio.extend_from_slice(&make_cpio(&items));
        let x = stored_xz(&cpio);
        // vmlinux: code, the initramfs, zeros up to the 8-byte boundary, its size, more code
        let mut v: Vec<u8> = (0..20000u32).flat_map(|i| (i.wrapping_mul(2654435761) >> 7).to_le_bytes()).collect();
        let s = v.len();
        v.extend_from_slice(&x);
        v.resize((v.len() + 7) & !7, 0);
        v.extend_from_slice(&(x.len() as u32).to_le_bytes());
        v.extend((0..5000u32).flat_map(|i| (i * 3).to_le_bytes()));
        assert_eq!(find_initramfs(&v).unwrap().0, s);
        // gzip, stored (level 0): there is room for the rebuilt one
        let mut e = flate2::write::DeflateEncoder::new(Vec::new(), flate2::Compression::none());
        e.write_all(&v).unwrap();
        let body = e.finish().unwrap();
        let mut g = b"\x1f\x8b\x08\x08\x11\x22\x33\x44\x02\x03vmlinux.bin\0".to_vec();
        g.extend_from_slice(&body);
        g.extend_from_slice(&crc32(&v).to_le_bytes());
        g.extend_from_slice(&(v.len() as u32).to_le_bytes());
        // xImage: a loader whose instructions say where the gzip data is (0x200), padding after
        let at = 0x200u32;
        let start = load + at;
        let hi = (start >> 16) + if start & 0x8000 != 0 { 1 } else { 0 };
        let mut p = vec![0u8; 0x40];
        for w in [0x3c04_0000 | hi, 0x2484_0000 | (start & 0xffff), 0x3c05_0000 | (g.len() as u32 >> 16), 0x34a5_0000 | (g.len() as u32 & 0xffff)] {
            p.extend_from_slice(&w.to_le_bytes());
        }
        p.resize(at as usize, 0x55);
        p.extend_from_slice(&g);
        p.resize(p.len() + 1000, 0);
        let mut h = [0u8; 64];
        h[0..4].copy_from_slice(&UIMAGE_MAGIC.to_be_bytes());
        h[8..12].copy_from_slice(&0x6900_0000u32.to_be_bytes());
        h[16..20].copy_from_slice(&load.to_be_bytes());
        h[20..24].copy_from_slice(&load.to_be_bytes());
        h[28..32].copy_from_slice(&[5, 5, 2, 0]);
        h[32..46].copy_from_slice(b"Linux-5.10.186");
        let mut img = make_uimage(&h, &p);
        // a partition goes on after the image
        img.extend_from_slice(&[0xab; 300]);
        (img, cpio)
    }

    #[test]
    fn a_kernel_rebuilt_reads_back() {
        let (img, cpio) = synthetic();
        let k = open(&img).unwrap();
        assert_eq!(k.name, "Linux-5.10.186");
        assert_eq!(k.cpio().unwrap(), cpio);
        assert_eq!(k.file("bin/tool7").unwrap().unwrap(), b"#!/bin/sh\n# tool 7\necho busybox applet busybox applet busybox applet busybox applet busybox applet busybox applet busybox applet busybox applet busybox applet busybox applet \n");
        let add = [Entry::file("/etc/init.d/S11test", 0o755, b"#!/bin/sh\necho hi\n"), Entry::file("bin/tool7", 0o755, b"replaced\n")];
        let (new, rep) = rebuild(&img, &add).unwrap();
        assert_eq!(new.len(), k.len);
        assert!(rep.new_xz < rep.old_xz && rep.added == 2);
        // checksums as a boot loader sees them
        let (h, _, _, data) = uimage(&new).unwrap();
        assert_eq!(be32(&h, 24), crc32(data));
        let k2 = open(&new).unwrap();
        assert_eq!(k2.initramfs.0, k.initramfs.0);
        assert_eq!(k2.initramfs.2, k.initramfs.2, "the size word stays where it was");
        assert_eq!(le32(&k2.vmlinux, k2.initramfs.2) as usize, rep.new_xz);
        // the original archive byte for byte, then ours; the later file wins
        let c2 = k2.cpio().unwrap();
        assert_eq!(&c2[..cpio.len()], &cpio[..]);
        assert_eq!(k2.file("bin/tool7").unwrap().unwrap(), b"replaced\n");
        let e = cpio_entries(&c2).unwrap();
        assert!(e.iter().any(|(n, m, _, _)| n == "etc/init.d/S11test" && *m == 0o100755));
        assert_eq!(k2.file("bin/tool3").unwrap().unwrap(), k.file("bin/tool3").unwrap().unwrap());
        // the loader and the gzip length are unchanged
        assert_eq!(k2.gzip_len, k.gzip_len);
        assert_eq!(&new[64..64 + 0x200], &img[64..64 + 0x200]);
        // a damaged image is refused
        let mut bad = img.clone();
        bad[64 + 0x300] ^= 1;
        assert!(open(&bad).err().unwrap().to_string().contains("CRC"));
    }

    #[test]
    fn what_does_not_fit_is_refused() {
        let (img, _) = synthetic();
        // random data does not compress: more than the room
        let mut r = 0x1234_5678u32;
        let noise: Vec<u8> = (0..200_000).map(|_| { r ^= r << 13; r ^= r >> 17; r ^= r << 5; r as u8 }).collect();
        let e = rebuild(&img, &[Entry::file("big", 0o644, &noise)]).unwrap_err().to_string();
        assert!(e.contains("longer than the room"), "{e}");
    }

    #[test]
    fn the_stream_is_one_the_kernel_takes() {
        let text = b"hello hello hello hello".repeat(1000);
        let x = xz(&text).unwrap();
        assert_eq!(unxz(&x).unwrap(), text);
        assert_eq!(x[12 + 2], XZ_FILTER_LZMA2);
        assert_eq!((dict_prop(8 << 20), dict_size(22).unwrap(), dict_prop(3 << 20), dict_prop(4097)), (22, 8 << 20, 19, 1));
        // CRC64 (xz's default), a BCJ filter before LZMA2, a damaged byte: refused
        let mut c64 = x.clone();
        c64[7] = 4;
        let c = crc32(&c64[6..8]);
        c64[8..12].copy_from_slice(&c.to_le_bytes());
        assert!(unxz(&c64).unwrap_err().to_string().contains("CRC32"));
        let mut bcj = x.clone();
        bcj[13] = 1;
        let c = crc32(&bcj[12..20]);
        bcj[20..24].copy_from_slice(&c.to_le_bytes());
        assert!(unxz(&bcj).unwrap_err().to_string().contains("filter before LZMA2"));
        let mut hurt = x.clone();
        hurt[40] ^= 0x10;
        assert!(unxz(&hurt).is_err());
    }

    /// The real thing: SCRIBBLER_CFSC_KERNEL=a kernel partition's contents (or uImage) of the
    /// CFS-C line; rebuilt with a small file, the sizes printed.
    #[test]
    #[ignore]
    fn a_real_kernel() {
        let Ok(path) = std::env::var("SCRIBBLER_CFSC_KERNEL") else { return };
        let d = std::fs::read(path).unwrap();
        let k = open(&d).unwrap();
        let c = k.cpio().unwrap();
        let e = cpio_entries(&c).unwrap();
        eprintln!("{} entries, cpio {} bytes, initramfs {:?}", e.len(), c.len(), k.initramfs);
        assert!(e.iter().any(|x| x.0 == "bin/seed.sh"));
        let t = std::time::Instant::now();
        let (new, rep) = rebuild(&d, &[Entry::file("etc/init.d/S11test", 0o755, b"#!/bin/sh\necho hi\n")]).unwrap();
        eprintln!("{rep:?} room left {} in {:?}", rep.old_xz - rep.new_xz, t.elapsed());
        if let Ok(out) = std::env::var("SCRIBBLER_CFSC_KERNEL_OUT") {
            std::fs::write(out, &new).unwrap();
        }
    }
}
