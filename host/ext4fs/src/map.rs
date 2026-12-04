//! Where a file's blocks are: extent trees (ext4) and the older block maps (ext2/ext3) - read,
//! built anew, and given back.

use crate::bytes::*;
use crate::crc::crc32c;
use crate::fs::{Fs, Inode, EXTENTS_FL};
use crate::{fail, Result};

/// A run of a file's blocks: `len` blocks from the file's block `lblk` on are at `pblk` on.
#[derive(Debug, Clone, Copy, PartialEq)]
pub(crate) struct Run {
    pub lblk: u64,
    pub len: u64,
    pub pblk: u64,
    /// set aside but never written: reads as zeroes
    pub uninit: bool,
}

/// All of a file's runs, in the file's order, and the blocks its map itself takes (extent tree
/// nodes, or blocks of block numbers).
#[derive(Debug, Default)]
pub(crate) struct Map {
    pub runs: Vec<Run>,
    pub meta: Vec<u64>,
}

impl Map {
    /// Where the file's block `lblk` is; None: a hole.
    pub fn find(&self, lblk: u64) -> Option<(u64, bool)> {
        let i = self.runs.partition_point(|r| r.lblk + r.len <= lblk);
        self.runs.get(i).filter(|r| r.lblk <= lblk).map(|r| (r.pblk + (lblk - r.lblk), r.uninit))
    }
    pub fn data_blocks(&self) -> u64 {
        self.runs.iter().map(|r| r.len).sum()
    }
    /// Whether any block from `from` on, `span` of them, is there.
    fn any(&self, from: u64, span: u64) -> bool {
        let i = self.runs.partition_point(|r| r.lblk + r.len <= from);
        self.runs.get(i).is_some_and(|r| r.lblk < from.saturating_add(span))
    }
    fn push(&mut self, lblk: u64, pblk: u64, len: u64, uninit: bool) {
        if let Some(last) = self.runs.last_mut() {
            if last.lblk + last.len == lblk && last.pblk + last.len == pblk && last.uninit == uninit {
                last.len += len;
                return;
            }
        }
        self.runs.push(Run { lblk, len, pblk, uninit });
    }
}

/// A map built for an inode: what goes into the inode's 60 bytes, and the blocks to write first.
pub(crate) struct Built {
    pub i_block: [u8; 60],
    pub writes: Vec<(u64, Vec<u8>)>,
}

const EXT_MAGIC: u16 = 0xf30a;
/// the longest extent; one more bit says "not yet written"
const EXT_MAX: u64 = 32768;

impl Fs {
    /// The checksum at the end of an extent tree's block.
    fn extent_checksum(&self, ino: u32, generation: u32, node: &[u8]) -> (usize, u32) {
        let at = 12 + 12 * le16(node, 4) as usize;
        (at, crc32c(self.inode_seed(ino, generation), &node[..at.min(node.len())]))
    }

    /// Where the blocks of a file (directory, long link) are.
    pub(crate) fn map(&mut self, inode: &Inode) -> Result<Map> {
        let mut map = Map::default();
        if inode.flags() & EXTENTS_FL != 0 {
            let root = inode.i_block().to_vec();
            let depth = le16(&root, 6);
            if depth > 5 {
                fail!(Corrupt, "inode {}: its extent tree is impossibly deep", inode.ino);
            }
            self.walk_extents(inode, &root, depth, &mut map)?;
            if map.runs.windows(2).any(|w| w[0].lblk + w[0].len > w[1].lblk) {
                fail!(Corrupt, "inode {}: its extents overlap", inode.ino);
            }
        } else {
            let per = (self.bs / 4) as u64;
            let mut lblk = 0u64;
            for i in 0..15 {
                let depth = if i < 12 { 0 } else { i as u32 - 11 };
                let at = le32(inode.i_block(), i * 4) as u64;
                self.walk_blockmap(inode.ino, at, depth, lblk, &mut map)?;
                lblk += per.pow(depth);
            }
        }
        Ok(map)
    }

    fn walk_extents(&mut self, inode: &Inode, node: &[u8], depth: u16, map: &mut Map) -> Result<()> {
        let ino = inode.ino;
        let (entries, max) = (le16(node, 2) as usize, le16(node, 4) as usize);
        if le16(node, 0) != EXT_MAGIC || le16(node, 6) != depth || entries > max || 12 + max * 12 > node.len() {
            fail!(Corrupt, "inode {ino}: its extent tree is damaged");
        }
        for i in 0..entries {
            let e = &node[12 + i * 12..24 + i * 12];
            if depth == 0 {
                let (lblk, mut len) = (le32(e, 0) as u64, le16(e, 4) as u64);
                let uninit = len > EXT_MAX;
                if uninit {
                    len -= EXT_MAX;
                }
                let pblk = (le16(e, 6) as u64) << 32 | le32(e, 8) as u64;
                if len == 0 || pblk == 0 || pblk + len > self.blocks {
                    fail!(Corrupt, "inode {ino}: an extent is outside the file system");
                }
                map.push(lblk, pblk, len, uninit);
            } else {
                let at = (le16(e, 8) as u64) << 32 | le32(e, 4) as u64;
                if at == 0 || at >= self.blocks || map.meta.len() as u64 > self.blocks.min(1 << 22) {
                    fail!(Corrupt, "inode {ino}: its extent tree leaves the file system");
                }
                let child = self.block(at)?;
                if self.csum && le16(&child, 0) == EXT_MAGIC {
                    let (tail, c) = self.extent_checksum(ino, inode.generation(), &child);
                    if tail + 4 > child.len() || le32(&child, tail) != c {
                        fail!(Corrupt, "inode {ino}: a block of its extent tree has a wrong checksum");
                    }
                }
                map.meta.push(at);
                self.walk_extents(inode, &child, depth - 1, map)?;
            }
        }
        Ok(())
    }

    fn walk_blockmap(&mut self, ino: u32, at: u64, depth: u32, lblk: u64, map: &mut Map) -> Result<()> {
        if at == 0 {
            return Ok(());
        }
        // (a map cannot have more blocks than the file system: rubbish that points in circles ends here)
        if at >= self.blocks || map.meta.len() as u64 > self.blocks.min(1 << 22) {
            fail!(Corrupt, "inode {ino}: a block of it is outside the file system");
        }
        if depth == 0 {
            map.push(lblk, at, 1, false);
            return Ok(());
        }
        map.meta.push(at);
        let b = self.block(at)?;
        let span = ((self.bs / 4) as u64).pow(depth - 1);
        for i in 0..self.bs / 4 {
            self.walk_blockmap(ino, le32(&b, i * 4) as u64, depth - 1, lblk + i as u64 * span, map)?;
        }
        Ok(())
    }

    /// Builds the map of a file from its runs: an extent tree where the file system has them,
    /// else a block map. The blocks the map needs are taken (near `goal`) and returned to be
    /// written before the inode; `runs.meta` is set to them.
    pub(crate) fn build_map(&mut self, ino: u32, generation: u32, map: &mut Map, extents: bool, goal: u64) -> Result<Built> {
        let mut built = Built { i_block: [0u8; 60], writes: Vec::new() };
        map.meta.clear();
        if map.runs.last().is_some_and(|r| r.lblk + r.len > u32::MAX as u64) {
            fail!(Invalid, "the file is too large for this file system");
        }
        if !extents {
            let per = (self.bs / 4) as u64;
            if map.runs.iter().any(|r| r.pblk + r.len > u32::MAX as u64 || r.uninit) {
                fail!(Invalid, "the file cannot be stored with a block map");
            }
            if map.runs.last().is_some_and(|r| r.lblk + r.len > 12 + per + per * per + per * per * per) {
                fail!(Invalid, "the file is too large for this file system");
            }
            let mut lblk = 0u64;
            for i in 0..15 {
                let depth = if i < 12 { 0 } else { i as u32 - 11 };
                let v = self.build_blockmap(depth, lblk, map, goal, &mut built)?;
                put32(&mut built.i_block, i * 4, v);
                lblk += per.pow(depth);
            }
            return Ok(built);
        }
        // the extents, none longer than an extent can be
        let mut level: Vec<(u64, Vec<u8>)> = Vec::new(); // (first block of the file it covers, its 12 bytes)
        for r in &map.runs {
            let max = if r.uninit { EXT_MAX - 1 } else { EXT_MAX };
            let mut done = 0;
            while done < r.len {
                let n = (r.len - done).min(max);
                let mut e = vec![0u8; 12];
                put32(&mut e, 0, (r.lblk + done) as u32);
                put16(&mut e, 4, (n + if r.uninit { EXT_MAX } else { 0 }) as u16);
                put16(&mut e, 6, ((r.pblk + done) >> 32) as u16);
                put32(&mut e, 8, (r.pblk + done) as u32);
                level.push((r.lblk + done, e));
                done += n;
            }
        }
        let per = (self.bs - 12) / 12;
        let mut depth = 0u16;
        while level.len() > 4 {
            // a level of blocks holding this one, and the entries that point to them
            let mut above = Vec::new();
            for chunk in level.chunks(per) {
                let (at, _) = self.alloc_run(goal, 1)?;
                let mut node = vec![0u8; self.bs];
                put16(&mut node, 0, EXT_MAGIC);
                put16(&mut node, 2, chunk.len() as u16);
                put16(&mut node, 4, per as u16);
                put16(&mut node, 6, depth);
                for (i, (_, e)) in chunk.iter().enumerate() {
                    node[12 + i * 12..24 + i * 12].copy_from_slice(e);
                }
                if self.csum {
                    let (tail, c) = self.extent_checksum(ino, generation, &node);
                    put32(&mut node, tail, c);
                }
                let mut e = vec![0u8; 12];
                put32(&mut e, 0, chunk[0].0 as u32);
                put32(&mut e, 4, at as u32);
                put16(&mut e, 8, (at >> 32) as u16);
                above.push((chunk[0].0, e));
                map.meta.push(at);
                built.writes.push((at, node));
            }
            level = above;
            depth += 1;
        }
        put16(&mut built.i_block, 0, EXT_MAGIC);
        put16(&mut built.i_block, 2, level.len() as u16);
        put16(&mut built.i_block, 4, 4);
        put16(&mut built.i_block, 6, depth);
        for (i, (_, e)) in level.iter().enumerate() {
            built.i_block[12 + i * 12..24 + i * 12].copy_from_slice(e);
        }
        Ok(built)
    }

    /// One pointer of a block map: the block itself (depth 0), or a block of pointers made for it.
    fn build_blockmap(&mut self, depth: u32, lblk: u64, map: &mut Map, goal: u64, built: &mut Built) -> Result<u32> {
        let per = (self.bs / 4) as u64;
        if depth == 0 {
            return Ok(map.find(lblk).map(|(at, _)| at as u32).unwrap_or(0));
        }
        if !map.any(lblk, per.pow(depth)) {
            return Ok(0);
        }
        let mut node = vec![0u8; self.bs];
        for i in 0..per {
            let v = self.build_blockmap(depth - 1, lblk + i * per.pow(depth - 1), map, goal, built)?;
            put32(&mut node, i as usize * 4, v);
        }
        let (at, _) = self.alloc_run(goal, 1)?;
        if at > u32::MAX as u64 {
            fail!(NoSpace, "no free block that a block map can name");
        }
        map.meta.push(at);
        built.writes.push((at, node));
        Ok(at as u32)
    }

    /// An inode's size in sectors: its blocks, its map's, and its attribute block.
    pub(crate) fn sectors_of(&self, inode: &Inode, map: &Map) -> u64 {
        (map.data_blocks() + map.meta.len() as u64 + (inode.file_acl() != 0) as u64) * (self.bs as u64 / 512)
    }

    /// Whether the inode's 60 bytes hold a map (and not a short link's text or a device's numbers).
    pub(crate) fn has_map(&self, inode: &Inode) -> bool {
        if inode.is_dir() || inode.is_reg() {
            return true;
        }
        let attr_sectors = if inode.file_acl() != 0 { self.bs as u64 / 512 } else { 0 };
        inode.is_link() && inode.sectors() != attr_sectors
    }
}
