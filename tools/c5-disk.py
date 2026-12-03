#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""c5-disk.py DUMPS OUT: the Creator 5's eMMC image for the creator5 machine, from a printer's dumps.

DUMPS is a folder with the dumps of a printer's eMMC, as `dd` makes them on the printer:

    mmcblk0-first8M.img     the first 8 MiB: GPT, the SPL and the rest of the boot area
    mmcblk0p1.img ... p7    the partitions (kernel, rootfs, kernel2, rootfs2, ota, usershare,
                            userdata)

OUT gets the whole eMMC, as large as the GPT says it is (the backup header's place plus one
sector): the boot area (all before the first partition) from the 8 MiB dump, each partition's
dump at the partition's first sector, and the backup GPT at the end.  The file is sparse: runs
of zeros are not written.  A missing partition dump is left as zeros, with a warning; the
printer's own start-up (mount_mmc_ext4.sh) makes a fresh ext4 file system on usershare or
userdata when it finds none.  A dump larger than its partition is an error.

The result is the printer's disk as it was dumped, its firmware included; it never goes into
this repository.  Run the machine on it with

    qemu-system-mipsel -M creator5 -drive if=sd,format=raw,file=OUT -serial stdio ...
"""
import os
import struct
import sys
import zlib

SECTOR = 512
CHUNK = 1 << 20


def gpt(head):
    """GPT header and partition entries from the start of the disk."""
    h = head[SECTOR:SECTOR + 92]
    if h[:8] != b"EFI PART":
        sys.exit("no GPT in the first 8 MiB dump")
    alt_lba, = struct.unpack_from("<Q", h, 32)
    entries_lba, count, size = struct.unpack_from("<QII", h, 72)
    raw = head[entries_lba * SECTOR:entries_lba * SECTOR + count * size]
    parts = []
    for i in range(count):
        e = raw[i * size:(i + 1) * size]
        first, last = struct.unpack_from("<QQ", e, 32)
        if first:
            name = e[56:128].decode("utf-16le").split("\0")[0]
            parts.append((i + 1, first, last, name))
    return h, alt_lba, entries_lba, count, size, raw, parts


def backup_gpt(h, alt_lba, count, size, raw):
    """The backup header (at alt_lba) and its entries (just before it)."""
    entries_lba = alt_lba - (count * size + SECTOR - 1) // SECTOR
    b = bytearray(h)
    my_lba, = struct.unpack_from("<Q", h, 24)
    struct.pack_into("<QQ", b, 24, alt_lba, my_lba)
    struct.pack_into("<Q", b, 72, entries_lba)
    struct.pack_into("<I", b, 16, 0)
    struct.pack_into("<I", b, 16, zlib.crc32(bytes(b)) & 0xffffffff)
    return entries_lba, bytes(b)


def copy_sparse(src, out, at, limit, name):
    n = os.path.getsize(src)
    if n > limit:
        sys.exit(f"{name}: {n} bytes do not fit its {limit}")
    with open(src, "rb") as f:
        pos = 0
        while True:
            buf = f.read(CHUNK)
            if not buf:
                break
            if buf.count(0) != len(buf):
                out.seek(at + pos)
                out.write(buf)
            pos += len(buf)
    return n


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    dumps, outname = sys.argv[1:]
    with open(os.path.join(dumps, "mmcblk0-first8M.img"), "rb") as f:
        head = f.read()
    h, alt_lba, _, count, size, raw, parts = gpt(head)
    disk = (alt_lba + 1) * SECTOR
    with open(outname, "wb") as out:
        out.truncate(disk)
        out.write(head[:parts[0][1] * SECTOR])  # up to the first partition: the 8 MiB dump runs on into p1
        for num, first, last, name in parts:
            src = os.path.join(dumps, f"mmcblk0p{num}.img")
            limit = (last + 1 - first) * SECTOR
            if not os.path.exists(src):
                print(f"p{num} {name}: no dump, left empty", file=sys.stderr)
                continue
            n = copy_sparse(src, out, first * SECTOR, limit, f"p{num} {name}")
            if n < limit:
                print(f"p{num} {name}: dump {n} bytes of {limit} (the rest zeros)", file=sys.stderr)
            print(f"p{num} {name}: sector {first}, {n} bytes")
        entries_lba, b = backup_gpt(h, alt_lba, count, size, raw)
        out.seek(entries_lba * SECTOR)
        out.write(raw)
        out.seek(alt_lba * SECTOR)
        out.write(b)
    print(f"{outname}: {disk} bytes ({disk / 2**30:.2f} GiB)")


if __name__ == "__main__":
    main()
