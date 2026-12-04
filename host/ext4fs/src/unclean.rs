//! A file system without a journal that was in use when its machine was switched off (ext2, or
//! ext4 made without a journal: the K1 family's userdata): files the kernel was writing have
//! blocks, and may have inodes, that the bitmaps on the disk do not yet show as taken. Whoever
//! takes "free" blocks from such bitmaps gives a second file blocks that a first one has -
//! debugfs does, and so does Linux itself at the next mount unless e2fsck runs before.
//!
//! So before the first write into one: every inode in use is looked at, and what it holds is
//! marked taken where the bitmaps had it free; then the counts of free blocks and inodes are
//! made those of the bitmaps. Nothing is ever freed here (what the bitmaps have as taken and
//! nothing uses stays so: lost space until e2fsck runs, not damage). Where an inode in use
//! cannot be followed, nothing is written at all.

use crate::bytes::*;
use crate::fs::{Fs, Inode};
use crate::{fail, Result};

impl Fs {
    /// Whether this is such a file system: no journal, and not marked as let go of cleanly.
    pub(crate) fn unclean_without_journal(&self) -> bool {
        self.compat & crate::fs::COMPAT_HAS_JOURNAL == 0 && le16(&self.sb, 58) & 1 == 0
    }

    /// See the top. How many blocks and inodes the bitmaps did not have as taken.
    pub(crate) fn reconcile(&mut self) -> Result<(u64, u64)> {
        let first_ino = if le32(&self.sb, 76) == 0 { 11 } else { le32(&self.sb, 84) };
        let (mut blocks, mut inodes) = (0u64, 0u64);
        let mut dirs = vec![0u32; self.groups as usize];
        for g in 0..self.groups {
            let table = self.read_inode_table(g)?;
            for (i, raw) in table.chunks_exact(self.inode_size).enumerate() {
                let ino = (g * self.ipg + i as u64 + 1) as u32;
                // in use: it has names, was not deleted, and is a kind of file
                let kind = le16(raw, 0) & 0xf000;
                if (ino < first_ino && ino != 2) || le16(raw, 26) == 0 || le32(raw, 0x14) != 0 || !matches!(kind, 0x1000 | 0x2000 | 0x4000 | 0x6000 | 0x8000 | 0xa000 | 0xc000) {
                    continue;
                }
                let inode = Inode { ino, raw: raw.to_vec() };
                if kind == 0x4000 {
                    dirs[g as usize] += 1;
                }
                if self.mark_inode(ino)? {
                    inodes += 1;
                }
                let damaged = |e: crate::Error| {
                    crate::Error::new(crate::ErrorKind::Corrupt, format!("the file system has no journal and was in use when it was let go of, and its inode {ino} cannot be followed ({e}): nothing was written into it. It needs e2fsck (the machine it belongs to may run that at its next start)"))
                };
                if inode.flags() & crate::fs::STRANGE_FL != 0 {
                    return Err(damaged(crate::Error::new(crate::ErrorKind::Unsupported, "a kind of file not known here")));
                }
                if self.has_map(&inode) {
                    let map = self.map(&inode).map_err(damaged)?;
                    for r in &map.runs {
                        blocks += self.mark_blocks(r.pblk, r.len)?;
                    }
                    for m in &map.meta {
                        blocks += self.mark_blocks(*m, 1)?;
                    }
                }
                let acl = inode.file_acl();
                if acl != 0 {
                    if acl >= self.blocks {
                        fail!(Corrupt, "the file system has no journal and was in use when it was let go of, and its inode {ino} is damaged: nothing was written into it. It needs e2fsck");
                    }
                    blocks += self.mark_blocks(acl, 1)?;
                }
            }
        }
        self.recount(&dirs)?;
        self.flush_meta()?;
        Ok((blocks, inodes))
    }
}
