//! An ext4 file system's journal (jbd2) put in place from outside, as Linux does when it mounts
//! a file system that was not unmounted: the transactions committed to the journal and not yet
//! written to their places are written there, the journal is marked empty, and the file system
//! no longer needs recovery. A printer here is switched off, never shut down, so its file
//! systems are always left needing it; whatever is written into one from outside before this is
//! undone by the printer's Linux at its next start, and the file system damaged
//! (`disk::Fs::settle`).
//!
//! e2fsprogs does the same (e2fsck, debugfs's journal_run), but not in a partition of an image:
//! after the replay both open the file system anew by its file name without the "?offset=", and
//! fail before they clear the file system's flag (1.47.4; with the journal already emptied).
//!
//! As Linux's fs/jbd2/recovery.c: the log is read from its start, transaction by transaction,
//! until a block is not the next one expected (another number, no journal block, a commit block
//! whose checksum is wrong); a revoked block is not written from the transactions up to the one
//! that revoked it; the blocks are written in the order of the log. Everything is read and checked
//! first: where a checksum of a committed transaction is wrong nothing is written (Linux then does
//! not mount the file system).

use anyhow::{bail, Context, Result};
use std::collections::HashMap;
use std::fs::File;
use std::io::{Read, Seek, SeekFrom, Write};
use std::path::Path;

const MAGIC: u32 = 0xc03b_3998;
const DESCRIPTOR: u32 = 1;
const COMMIT: u32 = 2;
const SUPERBLOCK_V1: u32 = 3;
const SUPERBLOCK_V2: u32 = 4;
const REVOKE: u32 = 5;

/// the first version's checksums: one CRC32 over each transaction's blocks, in its commit block
const J_COMPAT_CHECKSUM: u32 = 0x1;
const J_INCOMPAT_REVOKE: u32 = 0x1;
const J_INCOMPAT_64BIT: u32 = 0x2;
const J_INCOMPAT_ASYNC_COMMIT: u32 = 0x4;
const J_INCOMPAT_CSUM_V2: u32 = 0x8;
const J_INCOMPAT_CSUM_V3: u32 = 0x10;
/// (fast commits, Linux 5.10 on, are not known here: such a journal is left alone)
const J_INCOMPAT_KNOWN: u32 = J_INCOMPAT_REVOKE | J_INCOMPAT_64BIT | J_INCOMPAT_ASYNC_COMMIT | J_INCOMPAT_CSUM_V2 | J_INCOMPAT_CSUM_V3;

const TAG_ESCAPE: u16 = 0x1;
const TAG_SAME_UUID: u16 = 0x2;
const TAG_LAST: u16 = 0x8;

const FS_INCOMPAT_RECOVER: u32 = 0x4;
const FS_INCOMPAT_JOURNAL_DEV: u32 = 0x8;
const FS_INCOMPAT_64BIT: u32 = 0x80;
const FS_RO_METADATA_CSUM: u32 = 0x400;
const EXTENTS_FL: u32 = 0x80000;

fn le16(b: &[u8], at: usize) -> u16 {
    u16::from_le_bytes([b[at], b[at + 1]])
}
fn le32(b: &[u8], at: usize) -> u32 {
    u32::from_le_bytes(b[at..at + 4].try_into().unwrap())
}
fn be16(b: &[u8], at: usize) -> u16 {
    u16::from_be_bytes([b[at], b[at + 1]])
}
fn be32(b: &[u8], at: usize) -> u32 {
    u32::from_be_bytes(b[at..at + 4].try_into().unwrap())
}
fn be64(b: &[u8], at: usize) -> u64 {
    u64::from_be_bytes(b[at..at + 8].try_into().unwrap())
}

/// CRC32C as Linux computes it for ext4 and jbd2: from `crc`, without the final inversion.
pub fn crc32c(mut crc: u32, data: &[u8]) -> u32 {
    static TABLE: std::sync::OnceLock<[u32; 256]> = std::sync::OnceLock::new();
    let t = TABLE.get_or_init(|| {
        let mut t = [0u32; 256];
        for (i, v) in t.iter_mut().enumerate() {
            let mut c = i as u32;
            for _ in 0..8 {
                c = if c & 1 != 0 { (c >> 1) ^ 0x82f6_3b78 } else { c >> 1 };
            }
            *v = c;
        }
        t
    });
    for &b in data {
        crc = t[((crc ^ b as u32) & 0xff) as usize] ^ (crc >> 8);
    }
    crc
}

/// The first version's checksum of a whole transaction (a CRC32 as Linux's crc32_be, from `crc`).
fn crc32_be(mut crc: u32, data: &[u8]) -> u32 {
    static TABLE: std::sync::OnceLock<[u32; 256]> = std::sync::OnceLock::new();
    let t = TABLE.get_or_init(|| {
        let mut t = [0u32; 256];
        for (i, v) in t.iter_mut().enumerate() {
            let mut c = (i as u32) << 24;
            for _ in 0..8 {
                c = if c & 0x8000_0000 != 0 { (c << 1) ^ 0x04c1_1db7 } else { c << 1 };
            }
            *v = c;
        }
        t
    });
    for &b in data {
        crc = (crc << 8) ^ t[((crc >> 24) ^ b as u32) as usize & 0xff];
    }
    crc
}

/// Transaction numbers wrap around: whether `a` is after `b`.
fn tid_gt(a: u32, b: u32) -> bool {
    (a.wrapping_sub(b) as i32) > 0
}

/// The file system in a partition of an image, block by block.
struct Part {
    f: File,
    offset: u64,
    bs: u64,
}

impl Part {
    fn read_at(&mut self, at: u64, buf: &mut [u8]) -> Result<()> {
        self.f.seek(SeekFrom::Start(self.offset + at))?;
        self.f.read_exact(buf)?;
        Ok(())
    }
    fn block(&mut self, n: u64) -> Result<Vec<u8>> {
        let mut b = vec![0u8; self.bs as usize];
        self.read_at(n * self.bs, &mut b).with_context(|| format!("reading block {n}"))?;
        Ok(b)
    }
    fn write_block(&mut self, n: u64, data: &[u8]) -> Result<()> {
        self.f.seek(SeekFrom::Start(self.offset + n * self.bs))?;
        self.f.write_all(data)?;
        Ok(())
    }
}

/// Where each block of a file is, from its inode: an extent tree, or (ext3) the block map.
fn file_blocks(p: &mut Part, inode: &[u8], count: u64) -> Result<Vec<u64>> {
    let mut map = vec![0u64; count as usize];
    if le32(inode, 32) & EXTENTS_FL != 0 {
        fn walk(p: &mut Part, node: &[u8], map: &mut [u64], depth: u32) -> Result<()> {
            if le16(node, 0) != 0xf30a || depth > 5 {
                bail!("the journal's extent tree is damaged");
            }
            let leaf = le16(node, 6) == 0;
            for i in 0..le16(node, 2) as usize {
                let e = &node[12 + i * 12..24 + i * 12];
                if leaf {
                    let (first, mut len) = (le32(e, 0) as u64, le16(e, 4) as u64);
                    if len > 32768 {
                        len -= 32768; // not yet written: still the journal's
                    }
                    let start = (le16(e, 6) as u64) << 32 | le32(e, 8) as u64;
                    for k in 0..len {
                        if let Some(m) = map.get_mut((first + k) as usize) {
                            *m = start + k;
                        }
                    }
                } else {
                    let child = p.block((le16(e, 8) as u64) << 32 | le32(e, 4) as u64)?;
                    walk(p, &child, map, depth + 1)?;
                }
            }
            Ok(())
        }
        walk(p, &inode[40..100], &mut map, 0)?;
    } else {
        // twelve blocks, then one, two and three levels of blocks of block numbers
        fn level(p: &mut Part, at: u64, depth: u32, map: &mut Vec<u64>, n: &mut usize) -> Result<()> {
            if at == 0 || *n >= map.len() {
                return Ok(());
            }
            if depth == 0 {
                map[*n] = at;
                *n += 1;
                return Ok(());
            }
            let b = p.block(at)?;
            for i in 0..b.len() / 4 {
                if *n >= map.len() {
                    break;
                }
                level(p, le32(&b, i * 4) as u64, depth - 1, map, n)?;
            }
            Ok(())
        }
        let mut n = 0;
        for i in 0..15 {
            level(p, le32(inode, 40 + i * 4) as u64, if i < 12 { 0 } else { i as u32 - 11 }, &mut map, &mut n)?;
        }
    }
    Ok(map)
}

/// One block a committed transaction writes: where, from which block of the journal, whether
/// its first four bytes were the journal's magic number (escaped in the journal), and the
/// checksum its tag gives (when the journal has them).
struct Tagged {
    block: u64,
    from: u64,
    escaped: bool,
    sum: Option<u32>,
}

struct Transaction {
    seq: u32,
    tags: Vec<Tagged>,
    revoked: Vec<u64>,
    /// descriptor and revoke blocks whose own checksum is wrong
    bad_blocks: usize,
}

/// Puts the journal of the ext4 file system at `offset` in its place, when the file system
/// needs that (`ext4::needs_recovery`). True: it did.
pub fn replay(image: &Path, offset: u64) -> Result<bool> {
    let f = std::fs::OpenOptions::new().read(true).write(true).open(image).with_context(|| format!("opening {}", image.display()))?;
    let mut p = Part { f, offset, bs: 1024 };
    let mut sb = vec![0u8; 1024];
    p.read_at(1024, &mut sb)?;
    if le16(&sb, 56) != 0xef53 {
        bail!("no ext4 file system there");
    }
    let incompat = le32(&sb, 96);
    if incompat & FS_INCOMPAT_RECOVER == 0 {
        return Ok(false);
    }
    let inum = le32(&sb, 224) as u64;
    if incompat & FS_INCOMPAT_JOURNAL_DEV != 0 || inum == 0 {
        bail!("the file system's journal is on another device");
    }
    p.bs = 1024u64 << le32(&sb, 24).min(6);
    let bs = p.bs;
    let blocks = le32(&sb, 4) as u64 | if incompat & FS_INCOMPAT_64BIT != 0 { (le32(&sb, 0x150) as u64) << 32 } else { 0 };
    let inode_size = if le32(&sb, 76) == 0 { 128 } else { le16(&sb, 88) as u64 };
    let desc_size = if incompat & FS_INCOMPAT_64BIT != 0 { (le16(&sb, 254) as u64).max(32) } else { 32 };
    let ipg = le32(&sb, 40) as u64;
    if ipg == 0 || inode_size < 128 {
        bail!("the file system's superblock is damaged");
    }

    // the journal's inode, and where its blocks are
    let (group, index) = ((inum - 1) / ipg, (inum - 1) % ipg);
    let gdt = le32(&sb, 20) as u64 + 1;
    let mut desc = vec![0u8; desc_size as usize];
    p.read_at(gdt * bs + group * desc_size, &mut desc)?;
    let table = le32(&desc, 8) as u64 | if desc_size >= 64 { (le32(&desc, 0x28) as u64) << 32 } else { 0 };
    let mut inode = vec![0u8; inode_size as usize];
    p.read_at(table * bs + index * inode_size, &mut inode)?;
    let size = le32(&inode, 4) as u64 | (le32(&inode, 108) as u64) << 32;
    let map = file_blocks(&mut p, &inode, size / bs)?;

    let mut jsb = p.block(*map.first().context("the journal is empty")?)?;
    let kind = be32(&jsb, 4);
    if be32(&jsb, 0) != MAGIC || !(kind == SUPERBLOCK_V1 || kind == SUPERBLOCK_V2) {
        bail!("the file system's journal has no superblock");
    }
    if be32(&jsb, 12) as u64 != bs {
        bail!("the journal's blocks are not the file system's");
    }
    let (maxlen, first, sequence, start) = (be32(&jsb, 16) as u64, be32(&jsb, 20) as u64, be32(&jsb, 24), be32(&jsb, 28) as u64);
    let jincompat = if kind == SUPERBLOCK_V2 { be32(&jsb, 40) } else { 0 };
    if jincompat & !J_INCOMPAT_KNOWN != 0 {
        bail!("the journal has features not known here ({:#x})", jincompat & !J_INCOMPAT_KNOWN);
    }
    if maxlen > map.len() as u64 || first == 0 || first >= maxlen || map[..maxlen as usize].contains(&0) {
        bail!("the journal is larger than its file");
    }
    let csum = jincompat & (J_INCOMPAT_CSUM_V2 | J_INCOMPAT_CSUM_V3) != 0;
    let v1 = !csum && kind == SUPERBLOCK_V2 && be32(&jsb, 36) & J_COMPAT_CHECKSUM != 0;
    if jincompat & J_INCOMPAT_ASYNC_COMMIT != 0 && !csum && !v1 {
        // (only checksums tell a commit block written early from one after a whole transaction)
        bail!("the journal's commits are asynchronous, without checksums");
    }
    if csum && crc32c(!0, &[&jsb[..0xfc], &[0u8; 4][..], &jsb[0x100..1024]].concat()) != be32(&jsb, 0xfc) {
        bail!("the journal's superblock has a wrong checksum");
    }
    let v3 = jincompat & J_INCOMPAT_CSUM_V3 != 0;
    let wide = jincompat & J_INCOMPAT_64BIT != 0;
    let seed = crc32c(!0, &jsb[48..64]);
    let tag_bytes: usize = if v3 { 16 } else { 8 + if csum { 2 } else { 0 } + if wide { 4 } else { 0 } };
    let tail = if csum { 4 } else { 0 };
    let wrap = |n: u64| if n >= maxlen { n - (maxlen - first) } else { n };
    let jblock = |p: &mut Part, n: u64| p.block(map[n as usize]);
    // a block's checksum in its last four bytes, over the block with those zero
    let tail_ok = |b: &[u8]| {
        let mut c = b.to_vec();
        let n = c.len();
        c[n - 4..].fill(0);
        crc32c(seed, &c) == be32(b, n - 4)
    };

    // the log: the committed transactions from its start
    let mut done: Vec<Transaction> = Vec::new();
    let mut end = sequence;
    if start != 0 {
        if start < first || start >= maxlen {
            bail!("the journal's start is outside it");
        }
        let mut next = start;
        let mut now = Transaction { seq: end, tags: Vec::new(), revoked: Vec::new(), bad_blocks: 0 };
        let mut read = 0u64;
        let mut sum1 = !0u32;
        loop {
            read += 1;
            if read > maxlen {
                break; // (all the way round)
            }
            let b = jblock(&mut p, next)?;
            next = wrap(next + 1);
            if be32(&b, 0) != MAGIC || be32(&b, 8) != end {
                break;
            }
            match be32(&b, 4) {
                DESCRIPTOR => {
                    if csum && !tail_ok(&b) {
                        now.bad_blocks += 1;
                    }
                    let before = now.tags.len();
                    let mut at = 12;
                    while at + tag_bytes <= b.len() - tail {
                        let flags = be16(&b, at + 6);
                        let mut block = be32(&b, at) as u64;
                        if wide {
                            block |= (be32(&b, at + 8) as u64) << 32;
                        }
                        let sum = if v3 { Some(be32(&b, at + 12)) } else if csum { Some(be16(&b, at + 4) as u32) } else { None };
                        now.tags.push(Tagged { block, from: next, escaped: flags & TAG_ESCAPE != 0, sum });
                        next = wrap(next + 1);
                        at += tag_bytes + if flags & TAG_SAME_UUID == 0 { 16 } else { 0 };
                        if flags & TAG_LAST != 0 {
                            break;
                        }
                    }
                    if v1 {
                        sum1 = crc32_be(sum1, &b);
                        for g in &now.tags[before..] {
                            sum1 = crc32_be(sum1, &jblock(&mut p, g.from)?);
                        }
                    }
                }
                COMMIT => {
                    if csum {
                        // the checksum in the first of its h_chksum, over the block with that and its type and size zero
                        let mut c = b.clone();
                        c[12..14].fill(0);
                        c[16..20].fill(0);
                        if crc32c(seed, &c) != be32(&b, 16) {
                            break; // not committed whole: the log ends before it
                        }
                    }
                    if v1 {
                        // CRC32 (1) of 4 bytes, or none at all
                        let (kind, size, found) = (b[12], b[13], be32(&b, 16));
                        if !((kind == 1 && size == 4 && found == sum1) || (kind == 0 && size == 0 && found == 0)) {
                            break;
                        }
                        sum1 = !0;
                    }
                    end = end.wrapping_add(1);
                    done.push(std::mem::replace(&mut now, Transaction { seq: end, tags: Vec::new(), revoked: Vec::new(), bad_blocks: 0 }));
                }
                REVOKE => {
                    if csum && !tail_ok(&b) {
                        now.bad_blocks += 1;
                    }
                    let count = (be32(&b, 12) as usize).min(b.len() - tail);
                    let len = if wide { 8 } else { 4 };
                    let mut at = 16;
                    while at + len <= count {
                        now.revoked.push(if wide { be64(&b, at) } else { be32(&b, at) as u64 });
                        at += len;
                    }
                }
                _ => break,
            }
        }
    }

    // checked before anything is written
    let mut revoked: HashMap<u64, u32> = HashMap::new();
    for t in &done {
        if t.bad_blocks > 0 {
            bail!("a block of the journal's transaction {} has a wrong checksum", t.seq);
        }
        for r in &t.revoked {
            let e = revoked.entry(*r).or_insert(t.seq);
            if tid_gt(t.seq, *e) {
                *e = t.seq;
            }
        }
        for g in &t.tags {
            if g.block >= blocks {
                bail!("the journal's transaction {} writes block {} of a file system of {blocks}", t.seq, g.block);
            }
            if let Some(want) = g.sum {
                let data = jblock(&mut p, g.from)?;
                let c = crc32c(crc32c(seed, &t.seq.to_be_bytes()), &data);
                if (v3 && c != want) || (!v3 && c as u16 as u32 != want) {
                    bail!("block {} in the journal's transaction {} has a wrong checksum", g.block, t.seq);
                }
            }
        }
    }

    // the blocks to their places, in the order of the log
    for t in &done {
        for g in &t.tags {
            if revoked.get(&g.block).is_some_and(|r| !tid_gt(t.seq, *r)) {
                continue;
            }
            let mut data = jblock(&mut p, g.from)?;
            if g.escaped {
                data[..4].copy_from_slice(&MAGIC.to_be_bytes());
            }
            p.write_block(g.block, &data)?;
        }
    }
    p.f.sync_data()?;

    // the journal empty, its next transaction after the last one found (as Linux and e2fsck)
    if start != 0 {
        jsb[24..28].copy_from_slice(&end.wrapping_add(1).to_be_bytes());
        jsb[28..32].copy_from_slice(&0u32.to_be_bytes());
        if csum {
            jsb[0xfc..0x100].fill(0);
            let c = crc32c(!0, &jsb[..1024]);
            jsb[0xfc..0x100].copy_from_slice(&c.to_be_bytes());
        }
        p.write_block(map[0], &jsb)?;
        p.f.sync_data()?;
    }

    // and the file system no longer in need of it (its superblock may have been in the journal)
    p.read_at(1024, &mut sb)?;
    let incompat = le32(&sb, 96) & !FS_INCOMPAT_RECOVER;
    sb[96..100].copy_from_slice(&incompat.to_le_bytes());
    if le32(&sb, 100) & FS_RO_METADATA_CSUM != 0 {
        let c = crc32c(!0, &sb[..1020]);
        sb[1020..1024].copy_from_slice(&c.to_le_bytes());
    }
    p.f.seek(SeekFrom::Start(offset + 1024))?;
    p.f.write_all(&sb)?;
    p.f.sync_data()?;
    Ok(true)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn crc32c_as_everyone_has_it() {
        assert_eq!(!crc32c(!0, b"123456789"), 0xe306_9283);
        assert_eq!(crc32_be(!0, b"123456789"), 0x0376_e6e7); // CRC-32/MPEG-2
    }

    fn tool(name: &str) -> Option<std::path::PathBuf> {
        ["/usr/sbin", "/sbin", "/usr/bin"].iter().map(|d| Path::new(d).join(name)).find(|p| p.is_file())
    }

    /// Journals written by debugfs (transactions that overwrite each other's blocks, a revoked
    /// block, an escaped one, one transaction not committed; without checksums and with all three
    /// kinds; on 1 and 4 KiB blocks, with and without 64-bit numbers and metadata checksums),
    /// replayed here and by e2fsck: the same file system, block for block.
    #[test]
    fn replays_as_e2fsck_does() {
        let (Some(mkfs), Some(debugfs), Some(fsck)) = (tool("mke2fs"), tool("debugfs"), tool("e2fsck")) else {
            eprintln!("no e2fsprogs here: not tried");
            return;
        };
        let dir = std::env::temp_dir().join(format!("scribbler-jbd2-test-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let run = |c: &mut std::process::Command| {
            let out = c.output().unwrap();
            assert!(out.status.success(), "{c:?}: {}", String::from_utf8_lossy(&out.stderr));
            out
        };
        let (mut tried, mut replayed_whole) = (0, 0);
        for (bs, features) in [(1024, "^64bit,^metadata_csum"), (4096, "64bit,metadata_csum"), (1024, "64bit,metadata_csum")] {
            for open in ["jo", "jo -c -v 2", "jo -c -v 3"] {
                let img = dir.join("fs.img");
                let _ = std::fs::remove_file(&img);
                run(std::process::Command::new(&mkfs).args(["-q", "-F", "-t", "ext4", "-b", &bs.to_string(), "-O", features]).arg(&img).arg("16M"));
                let blocks = 16 * 1024 * 1024 / bs as u64;
                let free = blocks - 20; // free blocks near the end: what is in them matters to nobody but this test
                // contents: A, B, C (escaped: it begins with the journal's magic), D
                let mut data = Vec::new();
                for (i, name) in ["a", "b", "c", "d"].iter().enumerate() {
                    let mut v: Vec<u8> = (0..2 * bs).map(|k| (k * 7 + i * 31) as u8).collect();
                    if i == 2 {
                        v[..4].copy_from_slice(&MAGIC.to_be_bytes());
                    }
                    std::fs::write(dir.join(name), &v).unwrap();
                    data.push(v);
                }
                // A to 0 and 1; B to 1 and 2; 0 and 1 revoked; C to 3 and 1 (after the revoke: written); D to
                // 5 and 6, not committed
                let b = |k: u64| (free + k).to_string();
                let file = |n: &str| dir.join(n).display().to_string();
                let script = format!(
                    "{open}\njw -b {},{} {}\njw -b {},{} {}\njw -r {},{}\njw -b {},{} {}\njw -b {},{} -c {}\njc\n",
                    b(0), b(1), file("a"), b(1), b(2), file("b"), b(0), b(1), b(3), b(1), file("c"), b(5), b(6), file("d")
                );
                std::fs::write(dir.join("script"), script).unwrap();
                run(std::process::Command::new(&debugfs).arg("-w").arg("-f").arg(dir.join("script")).arg(&img));
                assert!(crate::ext4::needs_recovery(&img, 0), "{bs} {features} {open}: nothing to replay");
                let theirs = dir.join("theirs.img");
                std::fs::copy(&img, &theirs).unwrap();
                let said = std::process::Command::new(&fsck).args(["-E", "journal_only", "-y"]).arg(&theirs).output().unwrap();
                // (debugfs gives a transaction of revoke records alone a first-version checksum that is
                // wrong: there e2fsck - and Linux, and this - end the log)
                let whole = !String::from_utf8_lossy(&said.stdout).contains("corrupt");
                assert!(replay(&img, 0).unwrap());
                assert!(!crate::ext4::needs_recovery(&img, 0) && !crate::ext4::needs_recovery(&theirs, 0));
                let (mine, theirs_now) = (std::fs::read(&img).unwrap(), std::fs::read(&theirs).unwrap());
                let at = |k: u64| &mine[((free + k) * bs as u64) as usize..((free + k + 1) * bs as u64) as usize];
                let what = format!("{bs}-byte blocks, {features}, {open}");
                if whole {
                    assert!(at(0).iter().all(|&x| x == 0), "{what}: a revoked block written");
                    assert_eq!(at(1), &data[2][bs..], "{what}: block 1");
                    assert_eq!(at(2), &data[1][bs..], "{what}: block 2");
                    assert_eq!(at(3), &data[2][..bs], "{what}: the escaped block");
                    replayed_whole += 1;
                }
                assert!(at(5).iter().all(|&x| x == 0), "{what}: an uncommitted transaction written");
                // block for block as e2fsck has it, but for the superblock's block (e2fsck counts what it wrote there)
                for (n, (x, y)) in mine.chunks(bs).zip(theirs_now.chunks(bs)).enumerate() {
                    if n as u64 != 1024 / bs as u64 {
                        assert!(x == y, "{what}: block {n} differs from e2fsck's");
                    }
                }
                let out = run(std::process::Command::new(&fsck).arg("-fn").arg(&img));
                assert!(out.status.success());
                tried += 1;
            }
        }
        let _ = std::fs::remove_dir_all(&dir);
        assert_eq!(tried, 9);
        assert!(replayed_whole >= 7, "only {replayed_whole} journals replayed whole");
    }

    /// A file system of a printer's (a partition taken out of its image) replayed here, to compare
    /// with e2fsck's replay of another copy: SCRIBBLER_JBD2_IMAGE=FILE cargo test -- --ignored replay_a_file
    #[test]
    #[ignore]
    fn replay_a_file() {
        let path = std::env::var("SCRIBBLER_JBD2_IMAGE").expect("SCRIBBLER_JBD2_IMAGE");
        println!("replayed: {}", replay(Path::new(&path), 0).unwrap());
    }

    #[test]
    fn transaction_numbers_wrap() {
        assert!(tid_gt(1, 0));
        assert!(tid_gt(0, u32::MAX));
        assert!(!tid_gt(5, 5));
    }
}
