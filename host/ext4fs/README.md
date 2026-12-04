# ext4fs

Reads and writes ext2, ext3 and ext4 file systems in a file - or in a partition of a disk
image, by byte offset - without the kernel, without root and without e2fsprogs. Rust, the
standard library only; the same on Linux, macOS and Windows. GPL-2.0-or-later.

It was written for [scribbler](https://github.com/destinal/scribbler), which has to look
into and change the storage of a switched-off (emulated) 3D printer on computers that have
no `debugfs`, and is kept free of anything scribbler's so that other programs can use it
(nocry: `ext4fs = { git = "https://github.com/destinal/scribbler" }`, or a copy of this
folder - it depends on nothing).

```rust
use ext4fs::{Fs, Part};

// a partition of an image: the file, the partition's byte offset, its length if known
let part = Part::open(image, offset, None, true)?;
let mut fs = Fs::open_rw(Box::new(part))?;       // replays a pending journal first, or fails
fs.mkdir_all("/upper/etc/init.d", 0o755, 0, 0)?;
fs.write_file("/upper/etc/init.d/S50thing", &mut std::fs::File::open(src)?, 0o755, 0, 0)?;
fs.symlink("/upper/etc/rc.d/S50thing", b"../init.d/S50thing", 0, 0)?;
fs.mknod("/upper/etc/rc.d/S99app", 0o020000, 0, 0, 0, 0)?;   // an overlay's whiteout
fs.sync()?;

let mut fs = Fs::open(Box::new(Part::open(image, offset, None, false)?))?;   // reading only
let dir = fs.lookup("/upper/etc")?;
for e in fs.read_dir(dir)? {
    println!("{} {:o}", e.name(), fs.stat(e.ino)?.mode);
}
let text = fs.read_path("/upper/etc/init.d/S50thing")?;
```

`Storage` is the trait behind it (read_at, write_at, sync): `Part` is a file or a part of
one, `Vec<u8>` a file system in memory; anything else can implement it. `examples/ext4.rs`
is a small command-line tool on the crate (`info`, `survey`, `tree`, `ls`, `cat`, `write`,
`mkdir`, `rm`, `rmr`, `symlink`, `mknod`, `chmod`, `chown`, `replay`).

## What it does

**Reads:** the superblock and group descriptors (32- and 64-bit, `meta_bg`), inodes of 128
bytes and larger, extent trees and the older block maps (one, two and three levels),
directories - a hashed one (`dir_index`) is read block by block, as a plain one -, short
links (in the inode) and long ones (in a block), device nodes, sparse files, files with
several names. Extended attributes are not read; `Stat::xattrs` says whether an inode has
any. Paths follow symbolic links on the way, inside the file system.

**Writes:**

- `write_file`: a new file, or one in place of a file, link or node of that name. Blocks of
  zeroes become holes. Extent trees are built as deep as the file needs (4 extents in the
  inode, then blocks of 340 with 4 KiB blocks, then blocks of those); file systems without
  extents get block maps. The file replaces the old one whole (a new inode: the old one's
  owner, mode and attributes are not carried over).
- `mkdir`, `mkdir_all`, `symlink`, `mknod` (devices, FIFOs, sockets), `remove`, `rmdir`,
  `remove_all`, `set_mode`, `set_owner`, `set_times`. These change an inode in place, so
  its extended attributes stay as they are.
- Kept right throughout: block and inode bitmaps, the free counts in the group descriptors
  and the superblock, directories' link counts and each group's count of directories,
  `i_blocks`, and **every checksum the file system has**: with `metadata_csum` the
  superblock's, the group descriptors', both bitmaps', inodes', the tails of extent blocks
  and of directory blocks, an attribute block's when its user count changes; with the older
  `uninit_bg` the descriptors' CRC16. The superblock's, descriptors', bitmaps', inodes' and
  extent blocks' checksums are verified when they are read; a wrong one stops a change
  before anything is written.
- Groups whose bitmaps the file system has never written (`BLOCK_UNINIT`, `INODE_UNINIT`)
  get them as Linux makes them; inode tables never written (`lazy_itable_init`) are zeroed
  where a new inode goes; `bg_itable_unused` follows.
- **Hashed directories:** a name added goes into the block its hash belongs to (half MD4,
  TEA and the legacy hash, each for signed and unsigned characters, with the superblock's
  seed), and the index stays as it is. Only when that block is full - Linux would split it
  and grow the index - is the index dropped: the directory's flag is cleared and it is a
  plain one from then on, which Linux and e2fsck read as any other (Linux does the same
  when it finds an index damaged); with `metadata_csum` the index's own blocks get a
  directory block's checksum. `e2fsck -D` makes it hashed again. Removing never touches the
  index.
- **A journal** with changes not yet in place is replayed before anything else
  (`jbd2::replay`, as Linux's recovery does it: revoked and escaped blocks, checksums of all
  three versions, 64-bit tags; nothing written when a committed transaction's checksum is
  wrong). `Fs::open_rw` does it; where it cannot, it fails and nothing is written.
- **No journal, and not let go of cleanly** (ext2, ext4 without a journal: a machine switched
  off while it wrote): the bitmaps on the disk may have blocks and inodes as free that files
  already hold. Before the first write every inode in use is read and what it holds is
  marked taken; the counts are then made those of the bitmaps. Nothing is freed. An inode
  that cannot be followed: nothing is written, the error says the file system needs e2fsck.
- `mkfs::make`: an empty ext4 file system (4 KiB blocks, 1 KiB under 64 MiB; a journal,
  extents, no checksums, no 64-bit block numbers).

**The order of writes.** The file system is not mounted and our own changes do not go
through the journal; each is written in an order that leaves, when it is cut short (the
program killed, the disk full, an error), at worst blocks or an inode marked taken that
nothing uses - which e2fsck gives back - never a name, an inode or a map pointing at what
is not there or is someone else's:

- new file: data into free blocks; then bitmaps, group descriptors, superblock (the blocks
  and the inode are taken); then the blocks of its map; then its inode; last its name.
- replaced file: the new one whole, without a name; then the name's inode number changed in
  place (one block); then the old file given back.
- removed: the name first; then the inode marked deleted; then its blocks and itself freed
  in the bitmaps.
- a directory that needs another block: the block is taken and written, then the
  directory's inode gets it.

Two limits, said plainly. With `metadata_csum` a bitmap and the group descriptor holding
its checksum are two blocks: cut exactly between those two writes, that group's checksum is
wrong until e2fsck has run (dropping a hashed directory's index has the same window between
its blocks and its inode). And the order is the order of this program's writes: against the
host itself losing power it holds only as far as the host keeps that order (`Fs::sync` is
called by the caller, once, when a change is done). Writing our changes through the journal
would close both; it is not done.

## What it refuses

Opening fails, naming the feature, when the superblock has an *incompat* feature other than
`filetype`, `needs_recovery`, `meta_bg`, `extents`, `64bit`, `flex_bg`, `metadata_csum_seed`
- so: `compression`, `journal_dev` (an external journal), `mmp`, `ea_inode`, `dirdata`,
`large_dir`, `inline_data`, `encrypt`, `casefold`, and anything newer.

Opening **to write** also fails for a *ro_compat* feature other than `sparse_super`,
`large_file`, `huge_file`, `uninit_bg`, `dir_nlink`, `extra_isize`, `metadata_csum` - so:
`quota`, `bigalloc`, `project`, `verity`, `orphan_present`, `shared_blocks`, `read-only` ...;
such a file system can still be read. A journal with fast commits or other features the
replay does not know is refused, as is any journal that fails its checksums.

Single files and directories with the inode flags for compression, encryption, inline
data, attribute inodes, verity or case-folding are refused where they are met. A file the
file system itself was still removing or shortening when it was let go of (its orphan
list) is not replaced or removed. Block sizes above 4 KiB are read by the same code but
were never tested (Linux on these machines cannot mount them).

Not there at all: renaming, hard links, appending to or changing part of a file, extended
attributes (reading or setting), quotas, resizing, a check of the whole file system.

## The file systems it was written for

| where | made by | blocks / inodes | features (compat; incompat; ro_compat) | notes |
|---|---|---|---|---|
| K1 family `rootfs_data` (overlay), Hi/K2 `rootfs_data` and `UDISK`, a K3's SD card | the printer's mke2fs, or scribbler's `mkfs` | 4 KiB / 256 | has_journal, ext_attr; filetype, extents; sparse_super, large_file, extra_isize | plain ext4 |
| Hi `sec_storage` | scribbler's `mkfs` | 1 KiB / 256 | the same | |
| K1 family `userdata` | the printer's mke2fs | 4 KiB / 256 | ext_attr, resize_inode, dir_index; filetype; sparse_super, large_file | **ext2**: no journal, block maps; hashed directories once SimpleAF is installed (5 seen, 150 to 220 names) |
| an older K1's `rootfs_data` | the printer's mke2fs | 1 KiB / 128 | the same as its userdata | ext2 |
| K1 family on the CFS-C firmware, `userdata` | the printer's mke2fs (newer) | 4 KiB / 256 | has_journal, ext_attr, resize_inode, dir_index; filetype, extents, 64bit, flex_bg; sparse_super, large_file, huge_file, dir_nlink, extra_isize, metadata_csum | |
| Snapmaker U1 `oem` | Snapmaker's image, grown by the printer at its first start | 4 KiB / 256 | the same | |
| Snapmaker U1 `userdata` | the same | 4 KiB / 256 | the same, with meta_bg and without resize_inode | 28 GB, 221 groups |
| Sovol SV08 root | Debian (Armbian's image) | 4 KiB / 256 | has_journal, ext_attr, resize_inode, dir_index; filetype, extents, flex_bg; sparse_super, large_file, huge_file, dir_nlink, extra_isize | no checksums, no 64bit; 97,000 files, 68 hashed directories (/usr/bin, klipper/config ...), 162 files with several names, 102 long links |

In all of them: no `inline_data`, no `encrypt`, no file with a flag this crate refuses.
Extended attributes occur (an overlay's) and are left as they are.

## How it was tested

`tests/differential.rs` - against e2fsprogs where that is installed (it was 1.47.4); the
tests skip themselves where it is not:

- **Random changes, checked three ways.** On file systems made by `mke2fs` with each set of
  features above and some more - plain ext4; flex_bg + huge_file + dir_index without
  checksums; metadata_csum + 64bit + flex_bg; that with meta_bg; ext2 with 4 KiB blocks; ext2
  with 1 KiB blocks and 128-byte inodes; ext4 with 1 KiB blocks and checksums; uninit_bg
  (CRC16); ext3; metadata_csum_seed; lazy inode tables over a disk full of rubbish; a 6 MB
  one that is full again and again; this crate's own mkfs - a seeded random sequence:
  files of sizes around every limit (empty, one block, 12 blocks, one and two levels of a
  block map, megabytes), whole, with holes, and with every other block a hole (an extent
  per block: trees two levels deep); files replaced; directories, deep ones; 40 to 300 names
  into one directory and most of them out again; removals of files and whole trees; short
  and long links; device nodes, FIFOs, sockets; modes and owners (beyond 16 bits); and what
  must fail (a name that is taken, a file where a directory is wanted). After every batch of
  25 to 55 changes: `e2fsck -fn` must exit 0; the crate must read back exactly what a model
  in memory holds; and `debugfs` must too (`rdump` for contents and link targets, `ls -p`
  for modes, owners, sizes). Between batches `debugfs` itself writes files, directories and
  links, which the crate then reads, replaces and removes. At the end everything is
  removed and the file system checked once more. 400 changes per file system in `cargo
  test` (about 6,000 in all); run by hand with EXT4FS_TEST_OPS=2500 and other seeds, about
  35,000 a run.
- **Hashed directories**, made by `e2fsck -D` of directories filled by debugfs (900 to 4,000
  names; one and two levels; half MD4, TEA, legacy; signed and unsigned; names with bytes
  above 127): names added and removed, e2fsck clean - it checks every name's hash against
  the index, and a wrong hash was seen to fail it -, the index kept after the first
  additions, dropped after many, and hashed again by `e2fsck -D`.
- **No journal, switched off in use:** bitmaps made stale with debugfs (`freeb`, `freei`),
  then the disk filled three times over: nothing claimed twice, old contents intact.
- **The journal** (`jbd2.rs`): nine journals written by debugfs replayed here and by e2fsck,
  identical block for block; a write after a replay survives e2fsck's own.

And outside `cargo test`, in scribbler (2026-12-03): the same planting of services and
files on copies of a real K1C's, Hi's, SV08's and U1's storage by this crate and by debugfs,
compared file by file and by e2fsck - identical, but for an "Unattached inode" debugfs's
`unlink` left; and emulated printers made and changed with it, whose own kernels (Linux
4.4 on MIPS, 5.4 on ARM, 5.16 and 6.1 on 64-bit ARM) mounted, used and - the U1 - grew the
file systems without a complaint, found by name what was added to hashed directories, and
added to a directory whose index had been dropped.
