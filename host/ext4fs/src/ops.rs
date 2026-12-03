//! What is done with a file system, by path: looking, reading, storing, removing.
//!
//! The order of the writes of every change is chosen so that a change cut short - the program
//! killed, the disk full - leaves blocks or an inode taken that nothing uses (e2fsck gives them
//! back), never a directory entry, an inode or a map that points at something that is not
//! there or belongs to another file:
//!
//! - a new file: its data into free blocks; the bitmaps, group descriptors and superblock that
//!   say those blocks and its inode are taken; the blocks of its map; its inode; last its name.
//! - a file replaced: the new one whole, as above, without a name; then the name's inode number
//!   changed in place (one block); then the old file given back.
//! - removed: the name first; then the inode marked deleted; then its blocks and itself free in
//!   the bitmaps.
//!
//! (With metadata_csum a bitmap and the descriptor that holds its checksum are two blocks: cut
//! between those two writes, the group's checksum is wrong until e2fsck has seen it.)

use crate::bytes::*;
use crate::crc::crc32c;
use crate::fs::{Fs, Inode, EXTENTS_FL, RO_DIR_NLINK, RO_LARGE_FILE, STRANGE_FL};
use crate::map::{Map, Run};
use crate::{fail, Error, ErrorKind, Result};
use std::io::{Read, Write};

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Kind {
    File,
    Dir,
    Link,
    CharDevice,
    BlockDevice,
    Fifo,
    Socket,
    Unknown,
}

impl Kind {
    fn of_mode(mode: u16) -> Kind {
        match mode & 0xf000 {
            0x8000 => Kind::File,
            0x4000 => Kind::Dir,
            0xa000 => Kind::Link,
            0x2000 => Kind::CharDevice,
            0x6000 => Kind::BlockDevice,
            0x1000 => Kind::Fifo,
            0xc000 => Kind::Socket,
            _ => Kind::Unknown,
        }
    }
    /// as directory entries have it
    fn code(self) -> u8 {
        match self {
            Kind::File => 1,
            Kind::Dir => 2,
            Kind::CharDevice => 3,
            Kind::BlockDevice => 4,
            Kind::Fifo => 5,
            Kind::Socket => 6,
            Kind::Link => 7,
            Kind::Unknown => 0,
        }
    }
}

#[derive(Debug, Clone)]
pub struct Stat {
    pub ino: u32,
    /// type and permissions, as Unix has them (0o100644 ...)
    pub mode: u16,
    pub kind: Kind,
    pub uid: u32,
    pub gid: u32,
    pub size: u64,
    pub links: u16,
    pub atime: u32,
    pub mtime: u32,
    pub ctime: u32,
    pub flags: u32,
    /// the file's own blocks and its map's, in 512-byte sectors
    pub sectors: u64,
    /// a device node's numbers
    pub device: Option<(u32, u32)>,
    /// whether it has extended attributes (in the inode or in a block of their own)
    pub xattrs: bool,
}

#[derive(Debug, Clone)]
pub struct DirEntry {
    pub ino: u32,
    pub name: Vec<u8>,
}

impl DirEntry {
    pub fn name(&self) -> String {
        String::from_utf8_lossy(&self.name).to_string()
    }
}

fn not_found(path: &str) -> Error {
    Error::new(ErrorKind::NotFound, format!("{path}: no such file or directory"))
}

impl Fs {
    // ---- paths ----

    fn walk(&mut self, path: &str, follow_last: bool) -> Result<u32> {
        let mut todo: Vec<Vec<u8>> = path.split('/').rev().map(|p| p.as_bytes().to_vec()).collect();
        let (mut at, mut hops) = (2u32, 0);
        while let Some(part) = todo.pop() {
            if part.is_empty() || part == b"." {
                continue;
            }
            let dir = self.read_inode(at)?;
            if !dir.is_dir() {
                fail!(NotDir, "{path}: not a directory on the way");
            }
            let Some((ino, _)) = self.dir_lookup(&dir, &part)? else { return Err(not_found(path)) };
            let inode = self.read_inode(ino)?;
            if inode.is_link() && (follow_last || todo.iter().any(|p| !p.is_empty())) {
                hops += 1;
                if hops > 16 {
                    fail!(Invalid, "{path}: too many symbolic links on the way");
                }
                let target = self.link_of(&inode)?;
                if target.first() == Some(&b'/') {
                    at = 2;
                }
                todo.extend(target.split(|c| *c == b'/').rev().map(|p| p.to_vec()));
                continue;
            }
            at = ino;
        }
        Ok(at)
    }

    /// The inode of a path. Symbolic links on the way are followed (inside the file system),
    /// one at the end is not.
    pub fn lookup(&mut self, path: &str) -> Result<u32> {
        self.walk(path, false)
    }

    /// The same, through a link at the end too.
    pub fn lookup_following(&mut self, path: &str) -> Result<u32> {
        self.walk(path, true)
    }

    pub fn exists(&mut self, path: &str) -> Result<bool> {
        match self.walk(path, false) {
            Ok(_) => Ok(true),
            Err(e) if matches!(e.kind, ErrorKind::NotFound | ErrorKind::NotDir) => Ok(false),
            Err(e) => Err(e),
        }
    }

    /// The directory a path's last part is (to be) in, and that part.
    fn parent<'p>(&mut self, path: &'p str) -> Result<(Inode, &'p [u8])> {
        let trimmed = path.trim_end_matches('/');
        let (dir, name) = trimmed.rsplit_once('/').unwrap_or(("", trimmed));
        if name.is_empty() || name == "." || name == ".." || name.len() > 255 || name.contains('\0') {
            fail!(Invalid, "{path}: not a name a file can have");
        }
        let at = self.walk(dir, true)?;
        let inode = self.read_inode(at)?;
        if !inode.is_dir() {
            fail!(NotDir, "{path}: not in a directory");
        }
        Ok((inode, name.as_bytes()))
    }

    // ---- reading ----

    pub fn stat(&mut self, ino: u32) -> Result<Stat> {
        let i = self.read_inode(ino)?;
        let kind = Kind::of_mode(i.mode());
        let device = matches!(kind, Kind::CharDevice | Kind::BlockDevice).then(|| {
            let (old, new) = (le32(i.i_block(), 0), le32(i.i_block(), 4));
            if old != 0 || new == 0 { (old >> 8 & 0xff, old & 0xff) } else { ((new & 0xfff00) >> 8, (new & 0xff) | ((new >> 12) & 0xfff00)) }
        });
        // attributes in the inode begin with a magic number behind its fixed fields
        let extra = if i.raw.len() > 128 { 128 + le16(&i.raw, 0x80) as usize } else { i.raw.len() };
        let inside = extra + 4 <= i.raw.len() && le32(&i.raw, extra) == 0xea02_0000;
        Ok(Stat {
            ino, mode: i.mode(), kind, uid: i.uid(), gid: i.gid(), size: i.size(), links: i.links(), atime: le32(&i.raw, 8), ctime: le32(&i.raw, 12),
            mtime: le32(&i.raw, 16), flags: i.flags(), sectors: i.sectors(), device, xattrs: inside || i.file_acl() != 0,
        })
    }

    pub fn stat_path(&mut self, path: &str) -> Result<Stat> {
        let ino = self.lookup(path)?;
        self.stat(ino)
    }

    /// The entries of a directory, in its own order, without "." and "..".
    pub fn read_dir(&mut self, ino: u32) -> Result<Vec<DirEntry>> {
        let dir = self.read_inode(ino)?;
        Ok(self.dir_entries(&dir)?.into_iter().filter(|e| e.name != b"." && e.name != b"..").map(|e| DirEntry { ino: e.ino, name: e.name }).collect())
    }

    /// Whether a directory is hashed (dir_index: its first block is the root of a tree).
    pub fn is_indexed(&mut self, ino: u32) -> Result<bool> {
        Ok(self.read_inode(ino)?.flags() & crate::fs::INDEX_FL != 0)
    }

    fn link_of(&mut self, inode: &Inode) -> Result<Vec<u8>> {
        if !inode.is_link() {
            fail!(Invalid, "inode {} is not a symbolic link", inode.ino);
        }
        let size = inode.size() as usize;
        if !self.has_map(inode) {
            if size > 60 {
                fail!(Corrupt, "symbolic link {} is damaged", inode.ino);
            }
            return Ok(inode.i_block()[..size].to_vec());
        }
        if size > self.bs {
            fail!(Corrupt, "symbolic link {} is damaged", inode.ino);
        }
        let mut out = Vec::new();
        self.contents(inode, &mut out)?;
        Ok(out)
    }

    /// Where a symbolic link points, as written in it.
    pub fn read_link(&mut self, ino: u32) -> Result<Vec<u8>> {
        let inode = self.read_inode(ino)?;
        self.link_of(&inode)
    }

    fn contents(&mut self, inode: &Inode, out: &mut dyn Write) -> Result<u64> {
        if inode.flags() & STRANGE_FL != 0 {
            fail!(Unsupported, "inode {} is of a kind not known here (inode flags {:#x}: compressed, encrypted or inline data)", inode.ino, inode.flags() & STRANGE_FL);
        }
        let map = self.map(inode)?;
        let (size, bs) = (inode.size(), self.bs as u64);
        let zeroes = vec![0u8; self.bs];
        let mut buf = vec![0u8; self.bs];
        let mut at = 0u64;
        let mut runs = map.runs.iter().peekable();
        while at < size {
            let lblk = at / bs;
            while runs.peek().is_some_and(|r| r.lblk + r.len <= lblk) {
                runs.next();
            }
            let n = (size - at).min(bs) as usize;
            match runs.peek() {
                Some(r) if r.lblk <= lblk && !r.uninit => {
                    self.dev.read_at((r.pblk + lblk - r.lblk) * bs, &mut buf)?;
                    out.write_all(&buf[..n])?;
                }
                Some(r) if r.lblk > lblk => {
                    // a hole: zeroes up to the next run, or the file's end
                    let mut left = ((r.lblk - lblk) * bs).min(size - at);
                    at += left;
                    while left > 0 {
                        let n = left.min(bs) as usize;
                        out.write_all(&zeroes[..n])?;
                        left -= n as u64;
                    }
                    continue;
                }
                None if at + (1 << 30) < size => {
                    // a long hole at the end
                    let mut left = size - at;
                    at = size;
                    while left > 0 {
                        let n = left.min(bs) as usize;
                        out.write_all(&zeroes[..n])?;
                        left -= n as u64;
                    }
                    continue;
                }
                _ => out.write_all(&zeroes[..n])?,
            }
            at += n as u64;
        }
        Ok(size)
    }

    /// A file's contents into `out` (holes as zeroes); how many bytes. Of a link: where it points.
    pub fn read_to(&mut self, ino: u32, out: &mut dyn Write) -> Result<u64> {
        let inode = self.read_inode(ino)?;
        if inode.is_link() {
            let t = self.link_of(&inode)?;
            out.write_all(&t)?;
            return Ok(t.len() as u64);
        }
        if !inode.is_reg() {
            fail!(Invalid, "inode {ino} is not a file");
        }
        self.contents(&inode, out)
    }

    pub fn read_file(&mut self, ino: u32) -> Result<Vec<u8>> {
        let mut out = Vec::new();
        self.read_to(ino, &mut out)?;
        Ok(out)
    }

    pub fn read_path(&mut self, path: &str) -> Result<Vec<u8>> {
        let ino = self.lookup(path)?;
        self.read_file(ino)
    }

    // ---- writing ----

    /// What was changed in memory and not yet written is forgotten after a failure: the
    /// bitmaps and counts are read again when next needed.
    fn guarded<T>(&mut self, f: impl FnOnce(&mut Fs) -> Result<T>) -> Result<T> {
        self.need_write()?;
        let r = f(self);
        if r.is_err() && self.reload().is_err() {
            self.writable = false;
        }
        r
    }

    /// Before an inode is taken out of the file system: it must be one that can be given back
    /// whole. Its map, read here, is returned.
    fn removable(&mut self, inode: &Inode, path: &str) -> Result<Map> {
        if self.orphans.contains(&inode.ino) {
            fail!(Unsupported, "{path}: the file system was still at work on this file when the printer was switched off (it is on its list of inodes to finish); it is left alone");
        }
        if inode.flags() & STRANGE_FL != 0 {
            fail!(Unsupported, "{path} is of a kind not known here (inode flags {:#x})", inode.flags() & STRANGE_FL);
        }
        if inode.ino < 11 && inode.ino != 2 {
            fail!(Invalid, "{path} is one of the file system's own inodes");
        }
        if !self.inode_in_use(inode.ino)? {
            fail!(Corrupt, "{path}: its inode {} is free in the bitmap", inode.ino);
        }
        if self.has_map(inode) { self.map(inode) } else { Ok(Map::default()) }
    }

    /// One name less for an inode; with its last name (a directory: always) it is given back:
    /// marked deleted first, then its blocks and itself freed.
    fn drop_inode(&mut self, mut inode: Inode, map: Map) -> Result<()> {
        if !inode.is_dir() && inode.links() > 1 {
            inode.set_links(inode.links() - 1);
            inode.set_times(None, None, Some(self.now));
            return self.write_inode(&mut inode);
        }
        self.drop_inode_whole(inode, map)
    }

    fn drop_inode_whole(&mut self, mut inode: Inode, map: Map) -> Result<()> {
        let dir = inode.is_dir();
        let acl = inode.file_acl();
        inode.set_links(0);
        put32(&mut inode.raw, 0x14, self.now); // deleted at
        inode.set_size(0);
        inode.set_sectors(0);
        inode.raw[40..100].fill(0);
        if inode.flags() & EXTENTS_FL != 0 {
            put16(&mut inode.raw, 40, 0xf30a);
            put16(&mut inode.raw, 44, 4);
        }
        put32(&mut inode.raw, 0x68, 0);
        put16(&mut inode.raw, 0x76, 0);
        self.write_inode(&mut inode)?;
        for r in &map.runs {
            self.free_run(r.pblk, r.len)?;
        }
        for m in &map.meta {
            self.free_run(*m, 1)?;
        }
        if acl != 0 {
            // a block of attributes may be shared: one user less, or the block free
            let mut b = self.block(acl)?;
            let users = le32(&b, 4);
            if le32(&b, 0) == 0xea02_0000 && users > 1 {
                put32(&mut b, 4, users - 1);
                if self.csum {
                    put32(&mut b, 16, 0);
                    let c = crc32c(crc32c(self.seed, &acl.to_le_bytes()), &b);
                    put32(&mut b, 16, c);
                }
                self.write_block(acl, &b)?;
            } else {
                self.free_run(acl, 1)?;
            }
        }
        self.free_inode(inode.ino, dir)?;
        self.flush_meta()
    }

    /// A new inode whose name could not be stored (the directory could not grow: the disk is
    /// full) is given back, with its blocks.
    fn give_back(&mut self, inode: Inode, map: Map) {
        if self.reload().is_err() || self.drop_inode_whole(inode, map).is_err() {
            self.writable = false;
        }
    }

    /// Whether a directory can take entries here.
    fn writable_dir(&self, dir: &Inode, path: &str) -> Result<()> {
        if dir.flags() & STRANGE_FL != 0 {
            fail!(Unsupported, "{path}: its directory is of a kind not known here (inode flags {:#x}: encrypted, inline data or case-insensitive)", dir.flags() & STRANGE_FL);
        }
        Ok(())
    }

    /// Stores a file, in place of a file (link, node) of that name. `mode`: its permission bits.
    /// Blocks of zeroes are not stored (holes). Returns its inode.
    pub fn write_file(&mut self, path: &str, data: &mut dyn Read, mode: u16, uid: u32, gid: u32) -> Result<u32> {
        self.guarded(|fs| {
            let (mut dir, name) = fs.parent(path)?;
            fs.writable_dir(&dir, path)?;
            let old = match fs.dir_lookup(&dir, name)? {
                Some((ino, _)) => {
                    let inode = fs.read_inode(ino)?;
                    if inode.is_dir() {
                        fail!(IsDir, "{path} is a directory");
                    }
                    let map = fs.removable(&inode, path)?;
                    Some((inode, map))
                }
                None => None,
            };
            let ino = fs.alloc_inode(fs.group_of_inode(dir.ino), false)?;
            let mut inode = fs.new_inode(ino, 0x8000 | (mode & 0o7777), uid, gid);
            let extents = fs.has_extents();
            // the data, into free blocks
            let bs = fs.bs;
            let mut map = Map::default();
            let mut goal = fs.goal_of_inode(ino);
            let mut buf = vec![0u8; bs * 256];
            let (mut size, mut lblk) = (0u64, 0u64);
            loop {
                let mut got = 0;
                while got < buf.len() {
                    match data.read(&mut buf[got..]) {
                        Ok(0) => break,
                        Ok(n) => got += n,
                        Err(e) if e.kind() == std::io::ErrorKind::Interrupted => {}
                        Err(e) => return Err(e.into()),
                    }
                }
                if got == 0 {
                    break;
                }
                size += got as u64;
                buf[got..].fill(0);
                let blocks = got.div_ceil(bs);
                let mut i = 0;
                while i < blocks {
                    let zero = |k: usize| buf[k * bs..(k + 1) * bs].iter().all(|&x| x == 0);
                    if zero(i) {
                        i += 1;
                        continue;
                    }
                    let mut n = 1;
                    while i + n < blocks && !zero(i + n) {
                        n += 1;
                    }
                    let mut done = 0;
                    while done < n {
                        let (at, len) = fs.alloc_run(goal, (n - done) as u64)?;
                        fs.dev.write_at(at * bs as u64, &buf[(i + done) * bs..(i + done + len as usize) * bs])?;
                        let l = lblk + (i + done) as u64;
                        match map.runs.last_mut() {
                            Some(last) if last.lblk + last.len == l && last.pblk + last.len == at => last.len += len,
                            _ => map.runs.push(Run { lblk: l, len, pblk: at, uninit: false }),
                        }
                        goal = at + len;
                        done += len as usize;
                    }
                    i += n;
                }
                lblk += blocks as u64;
            }
            let built = fs.build_map(ino, inode.generation(), &mut map, extents, goal)?;
            if size > i32::MAX as u64 {
                fs.set_ro_compat(RO_LARGE_FILE);
            }
            fs.flush_meta()?;
            for (at, node) in &built.writes {
                fs.write_block(*at, node)?;
            }
            inode.raw[40..100].copy_from_slice(&built.i_block);
            if extents {
                inode.set_flags(EXTENTS_FL);
            }
            inode.set_size(size);
            let sectors = fs.sectors_of(&inode, &map);
            inode.set_sectors(sectors);
            fs.write_inode(&mut inode)?;
            // its name
            match old {
                Some((old, old_map)) => {
                    fs.change_entry(&mut dir, name, ino, Kind::File.code())?;
                    fs.drop_inode(old, old_map)?;
                }
                None => {
                    if let Err(e) = fs.add_entry(&mut dir, name, ino, Kind::File.code()) {
                        fs.give_back(inode, map);
                        return Err(e);
                    }
                }
            }
            Ok(ino)
        })
    }

    /// Makes a directory in one that is there. `mode`: its permission bits.
    pub fn mkdir(&mut self, path: &str, mode: u16, uid: u32, gid: u32) -> Result<u32> {
        self.guarded(|fs| {
            let (mut parent, name) = fs.parent(path)?;
            fs.writable_dir(&parent, path)?;
            if fs.dir_lookup(&parent, name)?.is_some() {
                fail!(Exists, "{path} is there already");
            }
            // (a directory's links count its subdirectories; beyond 64998 of them the count stays at 1)
            let links = match parent.links() {
                1 => 1,
                l if l < 64999 => l + 1,
                _ if fs.ro_compat & RO_DIR_NLINK != 0 => 1,
                _ => fail!(NoSpace, "{path}: its directory has as many directories as it can have"),
            };
            let ino = fs.alloc_inode(fs.group_of_inode(parent.ino), true)?;
            let mut inode = fs.new_inode(ino, 0x4000 | (mode & 0o7777), uid, gid);
            let goal = fs.goal_of_inode(ino);
            let (at, _) = fs.alloc_run(goal, 1)?;
            let mut map = Map { runs: vec![Run { lblk: 0, len: 1, pblk: at, uninit: false }], meta: Vec::new() };
            let built = fs.build_map(ino, inode.generation(), &mut map, fs.has_extents(), goal)?;
            fs.flush_meta()?;
            let block = fs.first_dir_block(&inode, parent.ino);
            fs.write_block(at, &block)?;
            inode.raw[40..100].copy_from_slice(&built.i_block);
            if fs.has_extents() {
                inode.set_flags(EXTENTS_FL);
            }
            inode.set_links(2);
            inode.set_size(fs.bs as u64);
            let sectors = fs.sectors_of(&inode, &map);
            inode.set_sectors(sectors);
            fs.write_inode(&mut inode)?;
            let before = parent.links();
            parent.set_links(links);
            fs.write_inode(&mut parent)?;
            if let Err(e) = fs.add_entry(&mut parent, name, ino, Kind::Dir.code()) {
                fs.give_back(inode, map);
                if let Ok(mut parent) = fs.read_inode(parent.ino) {
                    parent.set_links(before);
                    let _ = fs.write_inode(&mut parent);
                }
                return Err(e);
            }
            Ok(ino)
        })
    }

    /// Makes a directory and those above it that are not there; what is there is left as it is.
    pub fn mkdir_all(&mut self, path: &str, mode: u16, uid: u32, gid: u32) -> Result<()> {
        let mut at = String::new();
        for part in path.split('/').filter(|p| !p.is_empty()) {
            at.push('/');
            at.push_str(part);
            match self.lookup_following(&at) {
                Ok(ino) => {
                    if !self.read_inode(ino)?.is_dir() {
                        fail!(NotDir, "{at} is not a directory");
                    }
                }
                Err(e) if e.kind == ErrorKind::NotFound => {
                    if self.exists(&at)? {
                        fail!(NotDir, "{at} is a symbolic link that leads nowhere in this file system");
                    }
                    self.mkdir(&at, mode, uid, gid)?;
                }
                Err(e) => return Err(e),
            }
        }
        Ok(())
    }

    /// A new inode without blocks of its own, and its name: links short enough, device nodes.
    fn make_small(&mut self, path: &str, mode: u16, uid: u32, gid: u32, fill: impl FnOnce(&mut Fs, &mut Inode) -> Result<Map>) -> Result<u32> {
        self.guarded(|fs| {
            let (mut dir, name) = fs.parent(path)?;
            fs.writable_dir(&dir, path)?;
            if fs.dir_lookup(&dir, name)?.is_some() {
                fail!(Exists, "{path} is there already");
            }
            let ino = fs.alloc_inode(fs.group_of_inode(dir.ino), false)?;
            let mut inode = fs.new_inode(ino, mode, uid, gid);
            let map = fill(fs, &mut inode)?;
            fs.flush_meta()?;
            fs.write_inode(&mut inode)?;
            if let Err(e) = fs.add_entry(&mut dir, name, ino, Kind::of_mode(mode).code()) {
                fs.give_back(inode, map);
                return Err(e);
            }
            Ok(ino)
        })
    }

    /// Makes a symbolic link at `path` that points to `target`.
    pub fn symlink(&mut self, path: &str, target: &[u8], uid: u32, gid: u32) -> Result<u32> {
        if target.is_empty() || target.len() >= self.bs || target.contains(&0) {
            fail!(Invalid, "{path}: a link cannot point there");
        }
        self.make_small(path, 0o120777, uid, gid, |fs, inode| {
            inode.set_size(target.len() as u64);
            if target.len() < 60 {
                inode.raw[40..40 + target.len()].copy_from_slice(target);
                return Ok(Map::default());
            }
            // a long one: in a block of its own
            let goal = fs.goal_of_inode(inode.ino);
            let (at, _) = fs.alloc_run(goal, 1)?;
            let mut block = vec![0u8; fs.bs];
            block[..target.len()].copy_from_slice(target);
            fs.dev.write_at(at * fs.bs as u64, &block)?;
            let mut map = Map { runs: vec![Run { lblk: 0, len: 1, pblk: at, uninit: false }], meta: Vec::new() };
            let built = fs.build_map(inode.ino, inode.generation(), &mut map, fs.has_extents(), goal)?;
            inode.raw[40..100].copy_from_slice(&built.i_block);
            if fs.has_extents() {
                inode.set_flags(EXTENTS_FL);
            }
            let sectors = fs.sectors_of(inode, &map);
            inode.set_sectors(sectors);
            Ok(map)
        })
    }

    /// Makes a device node, a FIFO or a socket: `mode` with its type (0o020000 a character
    /// device ...) and permissions. An overlay's whiteout is the character device 0, 0.
    pub fn mknod(&mut self, path: &str, mode: u16, major: u32, minor: u32, uid: u32, gid: u32) -> Result<u32> {
        let kind = Kind::of_mode(mode);
        if !matches!(kind, Kind::CharDevice | Kind::BlockDevice | Kind::Fifo | Kind::Socket) || major > 0xfff || minor > 0xf_ffff {
            fail!(Invalid, "{path}: no such kind of node");
        }
        self.make_small(path, mode, uid, gid, |_, inode| {
            if matches!(kind, Kind::CharDevice | Kind::BlockDevice) {
                if major < 256 && minor < 256 {
                    put32(&mut inode.raw, 40, major << 8 | minor);
                } else {
                    put32(&mut inode.raw, 44, (minor & 0xff) | (major << 8) | ((minor & !0xff) << 12));
                }
            }
            Ok(Map::default())
        })
    }

    /// Removes a file, link or node (not a directory).
    pub fn remove(&mut self, path: &str) -> Result<()> {
        self.guarded(|fs| {
            let (mut dir, name) = fs.parent(path)?;
            let Some((ino, _)) = fs.dir_lookup(&dir, name)? else { return Err(not_found(path)) };
            let inode = fs.read_inode(ino)?;
            if inode.is_dir() {
                fail!(IsDir, "{path} is a directory");
            }
            let map = fs.removable(&inode, path)?;
            fs.remove_entry(&mut dir, name)?;
            fs.drop_inode(inode, map)
        })
    }

    /// Removes an empty directory.
    pub fn rmdir(&mut self, path: &str) -> Result<()> {
        self.guarded(|fs| {
            let (mut parent, name) = fs.parent(path)?;
            let Some((ino, _)) = fs.dir_lookup(&parent, name)? else { return Err(not_found(path)) };
            let inode = fs.read_inode(ino)?;
            if !inode.is_dir() {
                fail!(NotDir, "{path} is not a directory");
            }
            if fs.dir_entries(&inode)?.iter().any(|e| e.name != b"." && e.name != b"..") {
                fail!(NotEmpty, "{path} is not empty");
            }
            let map = fs.removable(&inode, path)?;
            fs.remove_entry(&mut parent, name)?;
            fs.drop_inode(inode, map)?;
            if parent.links() > 2 {
                parent.set_links(parent.links() - 1);
                fs.write_inode(&mut parent)?;
            }
            Ok(())
        })
    }

    /// Removes a file, or a directory with all that is in it. Nothing there: nothing done.
    pub fn remove_all(&mut self, path: &str) -> Result<()> {
        fn tree(fs: &mut Fs, path: &str, depth: usize) -> Result<()> {
            if depth > 256 {
                fail!(Invalid, "{path}: directories nested too deep");
            }
            let ino = fs.lookup(path)?;
            if !fs.read_inode(ino)?.is_dir() {
                return fs.remove(path);
            }
            for e in fs.read_dir(ino)? {
                let Ok(name) = std::str::from_utf8(&e.name) else { fail!(Invalid, "{path}: a name in it is not text") };
                tree(fs, &format!("{}/{name}", path.trim_end_matches('/')), depth + 1)?;
            }
            fs.rmdir(path)
        }
        match tree(self, path, 0) {
            Err(e) if e.kind == ErrorKind::NotFound => Ok(()),
            r => r,
        }
    }

    fn change(&mut self, path: &str, f: impl FnOnce(&mut Inode)) -> Result<()> {
        self.guarded(|fs| {
            let ino = fs.lookup(path)?;
            let mut inode = fs.read_inode(ino)?;
            f(&mut inode);
            inode.set_times(None, None, Some(fs.now));
            fs.write_inode(&mut inode)
        })
    }

    /// Sets the permission bits (the file's type stays).
    pub fn set_mode(&mut self, path: &str, mode: u16) -> Result<()> {
        self.change(path, |i| {
            let v = (i.mode() & 0xf000) | (mode & 0o7777);
            put16(&mut i.raw, 0, v);
        })
    }

    pub fn set_owner(&mut self, path: &str, uid: Option<u32>, gid: Option<u32>) -> Result<()> {
        self.change(path, |i| i.set_owner(uid.unwrap_or(i.uid()), gid.unwrap_or(i.gid())))
    }

    /// Sets the times of last access and last change of the contents (seconds since 1970).
    pub fn set_times(&mut self, path: &str, atime: Option<u32>, mtime: Option<u32>) -> Result<()> {
        self.change(path, |i| i.set_times(atime, mtime, None))
    }
}
