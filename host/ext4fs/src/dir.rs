//! Directories: their entries read (a hashed directory read block by block, as a plain one),
//! added, changed and removed.

use crate::bytes::*;
use crate::crc::crc32c;
use crate::fs::{Fs, Inode, EXTENTS_FL, INDEX_FL, STRANGE_FL};
use crate::{fail, Result};

/// One entry of a directory's block.
pub(crate) struct Raw {
    pub at: usize,
    pub rec_len: usize,
    pub ino: u32,
    pub name: Vec<u8>,
    pub kind: u8,
}

/// The bytes an entry with a name of `n` bytes needs.
fn need(n: usize) -> usize {
    (8 + n + 3) & !3
}

impl Fs {
    fn rec_len(&self, b: &[u8], at: usize) -> usize {
        let v = le16(b, at + 4) as usize;
        if self.bs < 65536 {
            v
        } else if v == 0 || v == 65535 {
            self.bs
        } else {
            (v & 65532) | ((v & 3) << 16)
        }
    }

    fn put_rec_len(&self, b: &mut [u8], at: usize, len: usize) {
        let v = if len < 65536 { len } else if len == 65536 { 0 } else { (len & 65532) | ((len >> 16) & 3) };
        put16(b, at + 4, v as u16);
    }

    /// Whether the block ends with the 12 bytes that hold its checksum.
    fn has_tail(&self, b: &[u8]) -> bool {
        let t = self.bs - 12;
        self.csum && le32(b, t) == 0 && le16(b, t + 4) == 12 && b[t + 6] == 0 && b[t + 7] == 0xde
    }

    fn put_tail(&self, b: &mut [u8]) {
        let t = self.bs - 12;
        b[t..].fill(0);
        put16(b, t + 4, 12);
        b[t + 7] = 0xde;
    }

    /// Sets the block's checksum, where it has room for one.
    fn seal(&self, dir: &Inode, b: &mut [u8]) {
        if self.has_tail(b) {
            let c = crc32c(self.inode_seed(dir.ino, dir.generation()), &b[..self.bs - 12]);
            put32(b, self.bs - 4, c);
        }
    }

    /// The entries of one block, free ones too (inode 0), without the checksum's.
    pub(crate) fn entries(&self, dir: u32, b: &[u8]) -> Result<Vec<Raw>> {
        let end = if self.has_tail(b) { self.bs - 12 } else { self.bs };
        let (mut at, mut out) = (0usize, Vec::new());
        while at < end {
            let rec_len = if at + 8 <= end { self.rec_len(b, at) } else { 0 };
            let name_len = if rec_len >= 8 { b[at + 6] as usize + if self.has_filetype() { 0 } else { (b[at + 7] as usize) << 8 } } else { 0 };
            if rec_len < 8 || rec_len % 4 != 0 || at + rec_len > end || 8 + name_len > rec_len {
                fail!(Corrupt, "directory {dir} is damaged");
            }
            let kind = if self.has_filetype() { b[at + 7] } else { 0 };
            out.push(Raw { at, rec_len, ino: le32(b, at), name: b[at + 8..at + 8 + name_len].to_vec(), kind });
            at += rec_len;
        }
        Ok(out)
    }

    /// Where the blocks of a directory are, in its order.
    pub(crate) fn dir_blocks(&mut self, dir: &Inode) -> Result<Vec<u64>> {
        if !dir.is_dir() {
            fail!(NotDir, "inode {} is not a directory", dir.ino);
        }
        if dir.flags() & STRANGE_FL != 0 {
            fail!(Unsupported, "directory {} is of a kind not known here (inode flags {:#x}: encrypted, inline data or case-insensitive)", dir.ino, dir.flags() & STRANGE_FL);
        }
        let map = self.map(dir)?;
        let n = dir.size() / self.bs as u64;
        if n > 1 << 22 {
            fail!(Corrupt, "directory {} is impossibly large", dir.ino);
        }
        (0..n).map(|l| map.find(l).map(|(at, _)| at).ok_or_else(|| crate::Error::new(crate::ErrorKind::Corrupt, format!("directory {} has a hole", dir.ino)))).collect()
    }

    /// All entries in use, "." and ".." among them.
    pub(crate) fn dir_entries(&mut self, dir: &Inode) -> Result<Vec<Raw>> {
        let mut out = Vec::new();
        for at in self.dir_blocks(dir)? {
            let b = self.block(at)?;
            out.extend(self.entries(dir.ino, &b)?.into_iter().filter(|e| e.ino != 0));
        }
        Ok(out)
    }

    pub(crate) fn dir_lookup(&mut self, dir: &Inode, name: &[u8]) -> Result<Option<(u32, u8)>> {
        for at in self.dir_blocks(dir)? {
            let b = self.block(at)?;
            if let Some(e) = self.entries(dir.ino, &b)?.into_iter().find(|e| e.ino != 0 && e.name == name) {
                return Ok(Some((e.ino, e.kind)));
            }
        }
        Ok(None)
    }

    fn put_entry(&self, b: &mut [u8], at: usize, rec_len: usize, ino: u32, name: &[u8], kind: u8) {
        b[at..at + need(name.len())].fill(0);
        put32(b, at, ino);
        self.put_rec_len(b, at, rec_len);
        b[at + 6] = name.len() as u8;
        b[at + 7] = if self.has_filetype() { kind } else { 0 };
        b[at + 8..at + 8 + name.len()].copy_from_slice(name);
    }

    /// The hash of a name as a hashed directory files it (Linux's ext4fs_dirhash), for the kinds
    /// of hash there are without case-folding; None: a kind not known here.
    fn name_hash(&self, version: u8, name: &[u8]) -> Option<u32> {
        // the superblock says whether the one who made the file system had signed characters
        let version = if version <= 2 && le32(&self.sb, 0x160) & 2 != 0 { version + 3 } else { version };
        let unsigned = version >= 3;
        let ch = |c: u8| if unsigned { c as u32 } else { c as i8 as i32 as u32 };
        let mut buf = [0x6745_2301u32, 0xefcd_ab89, 0x98ba_dcfe, 0x1032_5476];
        let seed: Vec<u32> = (0..4).map(|i| le32(&self.sb, 0xec + i * 4)).collect();
        if seed.iter().any(|&v| v != 0) {
            buf.copy_from_slice(&seed);
        }
        // a stretch of the name as 32-bit words, padded with its length
        let words = |msg: &[u8], out: &mut [u32]| {
            let len = msg.len() as u32;
            let mut pad = len | (len << 8);
            pad |= pad << 16;
            let mut val = pad;
            let mut k = 0;
            for (i, &c) in msg.iter().take(out.len() * 4).enumerate() {
                val = ch(c).wrapping_add(val << 8);
                if i % 4 == 3 {
                    out[k] = val;
                    k += 1;
                    val = pad;
                }
            }
            if k < out.len() {
                out[k] = val;
                k += 1;
            }
            while k < out.len() {
                out[k] = pad;
                k += 1;
            }
        };
        let hash = match version % 3 {
            0 => {
                let (mut h0, mut h1) = (0x12a3_fe2du32, 0x37ab_e8f9u32);
                for &c in name {
                    let mut h = h1.wrapping_add(h0 ^ ch(c).wrapping_mul(7152373));
                    if h & 0x8000_0000 != 0 {
                        h = h.wrapping_sub(0x7fff_ffff);
                    }
                    h1 = h0;
                    h0 = h;
                }
                h0 << 1
            }
            1 => {
                // half of MD4
                let mut rest = name;
                loop {
                    let mut x = [0u32; 8];
                    words(rest, &mut x);
                    let [mut a, mut b, mut c, mut d] = buf;
                    let f = |x: u32, y: u32, z: u32| z ^ (x & (y ^ z));
                    let g = |x: u32, y: u32, z: u32| (x & y).wrapping_add((x ^ y) & z);
                    let h = |x: u32, y: u32, z: u32| x ^ y ^ z;
                    macro_rules! round {
                        ($f:ident, $a:ident, $b:ident, $c:ident, $d:ident, $x:expr, $s:expr) => {
                            $a = $a.wrapping_add($f($b, $c, $d)).wrapping_add($x).rotate_left($s);
                        };
                    }
                    for (i, s) in [(0, 3), (1, 7), (2, 11), (3, 19), (4, 3), (5, 7), (6, 11), (7, 19)] {
                        round!(f, a, b, c, d, x[i], s);
                        (a, b, c, d) = (d, a, b, c);
                    }
                    for (i, s) in [(1, 3), (3, 5), (5, 9), (7, 13), (0, 3), (2, 5), (4, 9), (6, 13)] {
                        round!(g, a, b, c, d, x[i].wrapping_add(0x5a82_7999), s);
                        (a, b, c, d) = (d, a, b, c);
                    }
                    for (i, s) in [(3, 3), (7, 9), (2, 11), (6, 15), (1, 3), (5, 9), (0, 11), (4, 15)] {
                        round!(h, a, b, c, d, x[i].wrapping_add(0x6ed9_eba1), s);
                        (a, b, c, d) = (d, a, b, c);
                    }
                    buf = [buf[0].wrapping_add(a), buf[1].wrapping_add(b), buf[2].wrapping_add(c), buf[3].wrapping_add(d)];
                    if rest.len() <= 32 {
                        break;
                    }
                    rest = &rest[32..];
                }
                buf[1]
            }
            _ => {
                // TEA
                let mut rest = name;
                loop {
                    let mut x = [0u32; 4];
                    words(rest, &mut x);
                    let (mut b0, mut b1, mut sum) = (buf[0], buf[1], 0u32);
                    for _ in 0..16 {
                        sum = sum.wrapping_add(0x9e37_79b9);
                        b0 = b0.wrapping_add(((b1 << 4).wrapping_add(x[0])) ^ (b1.wrapping_add(sum)) ^ ((b1 >> 5).wrapping_add(x[1])));
                        b1 = b1.wrapping_add(((b0 << 4).wrapping_add(x[2])) ^ (b0.wrapping_add(sum)) ^ ((b0 >> 5).wrapping_add(x[3])));
                    }
                    buf[0] = buf[0].wrapping_add(b0);
                    buf[1] = buf[1].wrapping_add(b1);
                    if rest.len() <= 16 {
                        break;
                    }
                    rest = &rest[16..];
                }
                buf[0]
            }
        };
        if version > 5 {
            return None;
        }
        let hash = hash & !1;
        Some(if hash == 0xffff_fffe { 0xffff_fffc } else { hash })
    }

    /// In a hashed directory: which of its blocks holds the names with this name's hash. None
    /// where the index is of a kind not known here or not as expected (the caller then drops it).
    fn hashed_block(&mut self, blocks: &[u64], name: &[u8]) -> Result<Option<usize>> {
        let Some(&root_at) = blocks.first() else { return Ok(None) };
        let root = self.block(root_at)?;
        // ".", "..", then: zero, the kind of hash, 8, the levels below the root
        if le16(&root, 4) != 12 || self.rec_len(&root, 12) != self.bs - 12 || le32(&root, 0x18) != 0 || root[0x1d] != 8 || root[0x1e] > 1 {
            return Ok(None);
        }
        let Some(hash) = self.name_hash(root[0x1c], name) else { return Ok(None) };
        let root_levels = root[0x1e] as u32;
        let (mut node, mut at, levels) = (root, 0x20usize, 1 + root_levels);
        let mut found = 0usize;
        for level in 0..levels {
            let (limit, count) = (le16(&node, at) as usize, le16(&node, at + 2) as usize);
            if count == 0 || count > limit || at + limit * 8 > self.bs {
                return Ok(None);
            }
            // the last entry whose hash is not above the name's (the first has none: it takes all below the second)
            let mut i = 0;
            while i + 1 < count && le32(&node, at + (i + 1) * 8) <= hash {
                i += 1;
            }
            found = (le32(&node, at + i * 8 + 4) & 0x0fff_ffff) as usize;
            if found == 0 || found >= blocks.len() {
                return Ok(None);
            }
            if level + 1 < levels {
                node = self.block(blocks[found])?;
                if le32(&node, 0) != 0 || self.rec_len(&node, 0) != self.bs {
                    return Ok(None);
                }
                at = 8;
            }
        }
        Ok(Some(found))
    }

    /// Puts a new entry into one block of a directory, where it has the room. True: done.
    fn add_to_block(&mut self, dir: &Inode, at: u64, name: &[u8], ino: u32, kind: u8) -> Result<bool> {
        let want = need(name.len());
        let mut b = self.block(at)?;
        for e in self.entries(dir.ino, &b)? {
            let used = if e.ino == 0 { 0 } else { need(e.name.len()) };
            if e.rec_len - used < want {
                continue;
            }
            if used != 0 {
                self.put_rec_len(&mut b, e.at, used);
            }
            self.put_entry(&mut b, e.at + used, e.rec_len - used, ino, name, kind);
            self.seal(dir, &mut b);
            self.write_block(at, &b)?;
            return Ok(true);
        }
        Ok(false)
    }

    /// A hashed directory made a plain one: its index is dropped. Linux and e2fsck read the
    /// result as any directory without an index (Linux does the same when it finds an index
    /// damaged); its blocks of entries are not touched. With checksums, the index's blocks get
    /// the checksum of a block of entries in place of the index's own.
    fn drop_index(&mut self, dir: &mut Inode) -> Result<()> {
        if dir.flags() & INDEX_FL == 0 {
            return Ok(());
        }
        if self.csum {
            for (n, at) in self.dir_blocks(dir)?.into_iter().enumerate() {
                let mut b = self.block(at)?;
                if n == 0 {
                    // ".", "..", and behind them the index's root
                    if le16(&b, 4) != 12 || self.rec_len(&b, 12) != self.bs - 12 || b[12 + 6] != 2 {
                        fail!(Corrupt, "directory {}: its index is damaged", dir.ino);
                    }
                    b[24..].fill(0);
                    self.put_rec_len(&mut b, 12, self.bs - 24);
                } else if le32(&b, 0) == 0 && self.rec_len(&b, 0) == self.bs {
                    // a block of the index: one free entry over the whole block
                    b.fill(0);
                    self.put_rec_len(&mut b, 0, self.bs - 12);
                } else {
                    continue;
                }
                self.put_tail(&mut b);
                self.seal(dir, &mut b);
                self.write_block(at, &b)?;
            }
        }
        dir.set_flags(dir.flags() & !INDEX_FL);
        self.write_inode(dir)
    }

    /// Adds a name to a directory (the caller has seen that it is not there). The inode it
    /// names must be on the disk already.
    pub(crate) fn add_entry(&mut self, dir: &mut Inode, name: &[u8], ino: u32, kind: u8) -> Result<()> {
        let blocks = self.dir_blocks(dir)?;
        dir.set_times(None, Some(self.now), Some(self.now));
        if dir.flags() & INDEX_FL != 0 {
            // a hashed directory: into the block its hash belongs to, where that has room - the
            // index stays as it is; else (the block would have to be split) the index goes
            if let Some(i) = self.hashed_block(&blocks, name)? {
                if self.add_to_block(dir, blocks[i], name, ino, kind)? {
                    return self.write_inode(dir);
                }
            }
            self.drop_index(dir)?;
        }
        for at in &blocks {
            if self.add_to_block(dir, *at, name, ino, kind)? {
                return self.write_inode(dir);
            }
        }
        // a new block at the directory's end: the block first, then the inode that has it
        let goal = blocks.last().map(|b| b + 1).unwrap_or_else(|| self.goal_of_inode(dir.ino));
        let (at, _) = self.alloc_run(goal, 1)?;
        let mut map = self.map(dir)?;
        let old_meta = std::mem::take(&mut map.meta);
        let n = blocks.len() as u64;
        if map.runs.iter().any(|r| r.lblk + r.len > n) {
            fail!(Unsupported, "directory {} has blocks beyond its end", dir.ino);
        }
        map.runs.push(crate::map::Run { lblk: n, len: 1, pblk: at, uninit: false });
        let built = self.build_map(dir.ino, dir.generation(), &mut map, dir.flags() & EXTENTS_FL != 0, goal)?;
        self.flush_meta()?;
        let mut b = vec![0u8; self.bs];
        let room = if self.csum { self.bs - 12 } else { self.bs };
        self.put_entry(&mut b, 0, room, ino, name, kind);
        if self.csum {
            self.put_tail(&mut b);
            self.seal(dir, &mut b);
        }
        self.write_block(at, &b)?;
        for (at, data) in &built.writes {
            self.write_block(*at, data)?;
        }
        dir.raw[40..100].copy_from_slice(&built.i_block);
        dir.set_size(dir.size() + self.bs as u64);
        let sectors = self.sectors_of(dir, &map);
        dir.set_sectors(sectors);
        self.write_inode(dir)?;
        if !old_meta.is_empty() {
            for m in old_meta {
                self.free_run(m, 1)?;
            }
            self.flush_meta()?;
        }
        Ok(())
    }

    /// Makes a name point to another inode, in place.
    pub(crate) fn change_entry(&mut self, dir: &mut Inode, name: &[u8], ino: u32, kind: u8) -> Result<()> {
        for at in self.dir_blocks(dir)? {
            let mut b = self.block(at)?;
            if let Some(e) = self.entries(dir.ino, &b)?.into_iter().find(|e| e.ino != 0 && e.name == name) {
                put32(&mut b, e.at, ino);
                if self.has_filetype() {
                    b[e.at + 7] = kind;
                }
                self.seal(dir, &mut b);
                self.write_block(at, &b)?;
                dir.set_times(None, Some(self.now), Some(self.now));
                return self.write_inode(dir);
            }
        }
        fail!(NotFound, "no such entry");
    }

    /// Takes a name out of a directory: its room goes to the entry before it.
    pub(crate) fn remove_entry(&mut self, dir: &mut Inode, name: &[u8]) -> Result<()> {
        for at in self.dir_blocks(dir)? {
            let mut b = self.block(at)?;
            let entries = self.entries(dir.ino, &b)?;
            if let Some(i) = entries.iter().position(|e| e.ino != 0 && e.name == name) {
                if i == 0 {
                    put32(&mut b, 0, 0);
                } else {
                    let (p, e) = (&entries[i - 1], &entries[i]);
                    self.put_rec_len(&mut b, p.at, p.rec_len + e.rec_len);
                    b[e.at..e.at + 8].fill(0);
                }
                self.seal(dir, &mut b);
                self.write_block(at, &b)?;
                dir.set_times(None, Some(self.now), Some(self.now));
                return self.write_inode(dir);
            }
        }
        fail!(NotFound, "no such entry");
    }

    /// The first block of a new directory.
    pub(crate) fn first_dir_block(&self, dir: &Inode, parent: u32) -> Vec<u8> {
        let mut b = vec![0u8; self.bs];
        let room = if self.csum { self.bs - 12 } else { self.bs };
        self.put_entry(&mut b, 0, 12, dir.ino, b".", 2);
        self.put_entry(&mut b, 12, room - 12, parent, b"..", 2);
        if self.csum {
            self.put_tail(&mut b);
            self.seal(dir, &mut b);
        }
        b
    }
}
