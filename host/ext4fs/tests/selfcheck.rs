//! The crate against itself, with no outside program: what runs where e2fsprogs is not
//! installed (Windows above all). A file system made by `mkfs`, in a partition of an image
//! file and in memory: files, directories, links and nodes written, read back, replaced and
//! removed; at the end every block and inode must be free again.

use ext4fs::{ErrorKind, FileKind, Fs, Part};

fn contents(seed: u64, len: usize) -> Vec<u8> {
    let mut x = seed | 1;
    (0..len)
        .map(|_| {
            x = x.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
            (x >> 33) as u8 | 1
        })
        .collect()
}

fn exercise(open: &dyn Fn(bool) -> Fs, what: &str) {
    let at_first = open(false).info();
    let mut files: Vec<(String, Vec<u8>)> = Vec::new();
    {
        let mut fs = open(true);
        fs.mkdir_all("/upper/etc/init.d", 0o755, 0, 0).unwrap();
        fs.mkdir_all("/upper/etc/init.d", 0o755, 0, 0).unwrap();
        // sizes around the limits; one with holes; one with an extent for every block
        for (i, len) in [0usize, 1, 4095, 4096, 4097, 49_152, 200_000, 3_000_000].into_iter().enumerate() {
            let path = format!("/upper/file-{i}");
            let mut data = contents(i as u64, len);
            if i == 6 {
                data[8192..100_000].fill(0);
            }
            if i == 7 {
                for (n, block) in data.chunks_mut(4096).enumerate() {
                    if n % 2 == 1 {
                        block.fill(0);
                    }
                }
            }
            fs.write_file(&path, &mut &data[..], 0o640, 1000, 1000).unwrap();
            files.push((path, data));
        }
        // many names in one directory: it grows by blocks
        for i in 0..500 {
            let path = format!("/upper/etc/init.d/S{i:03}-a-name-of-some-length");
            fs.write_file(&path, &mut &b"#!/bin/sh\n"[..], 0o755, 0, 0).unwrap();
            files.push((path, b"#!/bin/sh\n".to_vec()));
        }
        fs.symlink("/upper/short", b"etc/init.d", 0, 0).unwrap();
        fs.symlink("/upper/long", &[b'x'; 200], 0, 0).unwrap();
        fs.mknod("/upper/whiteout", 0o020000, 0, 0, 0, 0).unwrap();
        fs.mknod("/upper/disk", 0o060660, 179, 300, 0, 6).unwrap();
        fs.set_mode("/upper/file-3", 0o4755).unwrap();
        fs.set_owner("/upper/file-3", Some(70_000), None).unwrap();
        // in place of a file; and what must fail
        let data = contents(99, 77_777);
        fs.write_file("/upper/file-5", &mut &data[..], 0o600, 0, 0).unwrap();
        files[5].1 = data;
        assert_eq!(fs.mkdir("/upper/etc", 0o755, 0, 0).unwrap_err().kind, ErrorKind::Exists, "{what}");
        assert_eq!(fs.remove("/upper/etc").unwrap_err().kind, ErrorKind::IsDir, "{what}");
        assert_eq!(fs.rmdir("/upper/etc").unwrap_err().kind, ErrorKind::NotEmpty, "{what}");
        assert_eq!(fs.remove("/upper/none").unwrap_err().kind, ErrorKind::NotFound, "{what}");
        fs.sync().unwrap();
    }
    {
        let mut fs = open(false);
        for (path, data) in &files {
            assert!(fs.read_path(path).unwrap() == *data, "{what}: {path} reads back differently");
        }
        // through the link
        let dir = fs.lookup_following("/upper/short").unwrap();
        assert_eq!(fs.read_dir(dir).unwrap().len(), 500, "{what}");
        assert!(fs.read_path("/upper/short/S007-a-name-of-some-length").unwrap() == b"#!/bin/sh\n", "{what}");
        let link = fs.lookup("/upper/long").unwrap();
        assert_eq!(fs.read_link(link).unwrap(), vec![b'x'; 200], "{what}");
        let st = fs.stat_path("/upper/disk").unwrap();
        assert_eq!((st.kind, st.device, st.mode & 0o7777, st.gid), (FileKind::BlockDevice, Some((179, 300)), 0o660, 6), "{what}");
        let st = fs.stat_path("/upper/file-3").unwrap();
        assert_eq!((st.mode, st.uid, st.gid, st.size), (0o104755, 70_000, 1000, 4096), "{what}");
        assert_eq!(fs.stat_path("/upper/whiteout").unwrap().device, Some((0, 0)), "{what}");
        assert_eq!(fs.write_file("/x", &mut &b""[..], 0o644, 0, 0).unwrap_err().kind, ErrorKind::ReadOnly, "{what}");
    }
    {
        let mut fs = open(true);
        fs.remove_all("/upper").unwrap();
        fs.remove_all("/upper").unwrap(); // nothing there: nothing done
    }
    let mut fs = open(false);
    let names: Vec<String> = fs.read_dir(2).unwrap().iter().map(|e| e.name()).collect();
    assert_eq!(names, ["lost+found"], "{what}");
    let now = fs.info();
    assert_eq!((now.free_blocks, now.free_inodes), (at_first.free_blocks, at_first.free_inodes), "{what}: not everything was given back");
}

#[test]
fn in_a_partition_of_an_image_file() {
    let path = std::path::Path::new(env!("CARGO_TARGET_TMPDIR")).join(format!("ext4fs-selfcheck-{}.img", std::process::id()));
    let (offset, bytes) = (3u64 << 20, 96u64 << 20);
    {
        let mut f = std::fs::OpenOptions::new().read(true).write(true).create(true).truncate(true).open(&path).unwrap();
        f.set_len(offset + bytes + (1 << 20)).unwrap();
        ext4fs::mkfs::make(&mut f, offset, bytes, "selfcheck").unwrap();
    }
    exercise(&|write| {
        let part = Part::open(&path, offset, Some(bytes), write).unwrap();
        if write { Fs::open_rw(Box::new(part)).unwrap() } else { Fs::open(Box::new(part)).unwrap() }
    }, "in a file");
    assert_eq!(Fs::open(Box::new(Part::open(&path, offset, Some(bytes), false).unwrap())).unwrap().info().label, "selfcheck");
    let _ = std::fs::remove_file(path);
}

/// What is not a file system, or one with a feature not known here, is refused by name.
#[test]
fn refusals() {
    let path = std::path::Path::new(env!("CARGO_TARGET_TMPDIR")).join(format!("ext4fs-refusals-{}.img", std::process::id()));
    let bytes = 16u64 << 20;
    let mut f = std::fs::OpenOptions::new().read(true).write(true).create(true).truncate(true).open(&path).unwrap();
    f.set_len(bytes).unwrap();
    ext4fs::mkfs::make(&mut f, 0, bytes, "").unwrap();
    drop(f);
    let image = std::fs::read(&path).unwrap();
    let _ = std::fs::remove_file(&path);
    let with = |at: usize, bit: u32| {
        let mut v = image.clone();
        let old = u32::from_le_bytes(v[1024 + at..1024 + at + 4].try_into().unwrap());
        v[1024 + at..1024 + at + 4].copy_from_slice(&(old | bit).to_le_bytes());
        v
    };
    // a file system in memory works as one in a file
    let mut fs = Fs::open_rw(Box::new(image.clone())).unwrap();
    fs.write_file("/a", &mut &b"a"[..], 0o644, 0, 0).unwrap();
    assert_eq!(fs.read_path("/a").unwrap(), b"a");
    // incompat: inline data, encryption, an unknown bit - not even read
    for (bit, name) in [(0x8000u32, "inline_data"), (0x10000, "encrypt"), (0x20000, "casefold"), (0x100, "mmp"), (0x400_0000, "0x4000000")] {
        let e = Fs::open(Box::new(with(96, bit))).err().expect("opened");
        assert_eq!(e.kind, ErrorKind::Unsupported);
        assert!(e.message.contains(name), "{}: no word of {name}", e.message);
    }
    // ro_compat: read, not written
    for (bit, name) in [(0x100u32, "quota"), (0x200, "bigalloc"), (0x8000, "verity")] {
        assert!(Fs::open(Box::new(with(100, bit))).is_ok());
        let e = Fs::open_rw(Box::new(with(100, bit))).err().expect("opened to write");
        assert_eq!(e.kind, ErrorKind::Unsupported);
        assert!(e.message.contains(name), "{}: no word of {name}", e.message);
    }
    // a journal said to hold changes that cannot be replayed (here: it is not to be found):
    // not opened to write; one that is merely empty replays to nothing and opens
    assert!(Fs::open_rw(Box::new(with(96, 0x4))).is_ok());
    let mut lost = with(96, 0x4);
    lost[1024 + 224..1024 + 228].fill(0);
    let e = Fs::open_rw(Box::new(lost.clone())).err().expect("opened with its journal pending");
    assert_eq!(e.kind, ErrorKind::Journal);
    assert!(Fs::open(Box::new(lost)).unwrap().info().needs_recovery);
    assert_eq!(Fs::open(Box::new(vec![0u8; 1 << 20])).err().unwrap().kind, ErrorKind::Corrupt);
}
