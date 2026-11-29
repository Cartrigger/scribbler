#!/usr/bin/env python3
"""Makes an eMMC image for the emulated Creality Hi from Creality's firmware update.

  hi-image.py UPDATE.img IMAGE [--size BYTES]

UPDATE.img is the update as Creality offers it (a swupdate archive with kernel, rootfs,
uboot).  What an update does not carry is made up here, and will be wrong in details until
it has been compared with a real printer: the partition table (the names are those the
firmware's scripts use; the order and sizes are guesses) and U-Boot's environment (the usual
one of Allwinner's Tina SDK for a system in two slots on an eMMC).
"""
import io, os, struct, sys, uuid, zlib

SECTOR = 512
MiB = 1 << 20
# name, MiB (0: the rest)
PARTS = [('env', 1), ('env-redund', 1), ('bootA', 32), ('rootfsA', 384), ('bootB', 32), ('rootfsB', 384),
         ('rootfs_data', 512), ('sec_storage', 4), ('app', 256), ('app_sub', 256), ('UDISK', 0)]
FIRST = 0x12000                 # sectors: behind the loaders, where Allwinner's tools start
UBOOT_AT = 32800                # sector of the boot package, as U-Boot's header says
ENV_SIZE = 0x20000

ENV = {
    'earlycon': 'uart8250,mmio32,0x02500000', 'initcall_debug': '0', 'console': 'ttyS0,115200',
    'init': '/init', 'loglevel': '8', 'cma': '16M', 'bootdelay': '0',
    'boot_partition': 'bootA', 'root_partition': 'rootfsA', 'mmc_root': '/dev/mmcblk0p4',
    'setargs_mmc': 'setenv bootargs earlycon=${earlycon} initcall_debug=${initcall_debug} console=${console} '
                   'loglevel=${loglevel} root=${mmc_root} init=${init} cma=${cma} gpt=1',
    'boot_normal': 'sunxi_flash read 45000000 ${boot_partition};bootm 45000000',
    'bootcmd': 'run setargs_mmc boot_normal',
}

def cpio(data):
    """the files of a "new ASCII" cpio archive: {name: bytes}"""
    out, at = {}, 0
    while data[at:at + 6] in (b'070701', b'070702'):
        f = [int(data[at + 6 + i * 8:at + 14 + i * 8], 16) for i in range(13)]
        size, nlen = f[6], f[11]
        name = data[at + 110:at + 110 + nlen - 1].decode()
        start = (at + 110 + nlen + 3) & ~3
        if name == 'TRAILER!!!':
            break
        out[name] = data[start:start + size]
        at = (start + size + 3) & ~3
    return out

def gpt(total, parts):
    """primary and backup table for (name, first sector, sectors)"""
    entries = b''
    for name, first, count in parts:
        entries += (uuid.UUID('0fc63daf-8483-4772-8e79-3d69d8477de4').bytes_le + uuid.uuid4().bytes_le +
                    struct.pack('<QQQ', first, first + count - 1, 0) + name.encode('utf-16le').ljust(72, b'\0'))
    entries = entries.ljust(128 * 128, b'\0')
    disk = uuid.uuid4().bytes_le
    def header(me, other, table):
        h = struct.pack('<8sIIIIQQQQ16sQIII', b'EFI PART', 0x10000, 92, 0, 0, me, other, 34, total - 34, disk,
                        table, 128, 128, zlib.crc32(entries))
        return (h[:16] + struct.pack('<I', zlib.crc32(h)) + h[20:]).ljust(SECTOR, b'\0')
    mbr = bytearray(SECTOR)
    mbr[446:462] = struct.pack('<BBBBBBBBII', 0, 0, 2, 0, 0xee, 0xff, 0xff, 0xff, 1, min(total - 1, 0xffffffff))
    mbr[510:512] = b'\x55\xaa'
    return bytes(mbr) + header(1, total - 1, 2) + entries, entries + header(total - 1, 1, total - 33)

def environment(redundant):
    data = b''.join(('%s=%s' % kv).encode() + b'\0' for kv in ENV.items()) + b'\0'
    head = 5 if redundant else 4
    data = data.ljust(ENV_SIZE - head, b'\0')
    return struct.pack('<I', zlib.crc32(data)) + (b'\x01' if redundant else b'') + data

def main():
    a = sys.argv[1:]
    size = 7818182656
    if '--size' in a:
        i = a.index('--size'); size = int(a[i + 1], 0); del a[i:i + 2]
    if len(a) != 2:
        sys.exit(__doc__)
    files = cpio(open(a[0], 'rb').read())
    for need in ('kernel', 'rootfs', 'uboot'):
        if need not in files:
            sys.exit('%s: no "%s" in it - not a firmware update of this kind' % (a[0], need))
    total = size // SECTOR
    at, parts = FIRST, []
    for name, mib in PARTS:
        count = mib * MiB // SECTOR if mib else total - 34 - at
        parts.append((name, at, count)); at += count
    head, tail = gpt(total, parts)
    where = {n: f for n, f, c in parts}
    with open(a[1], 'wb') as f:
        f.truncate(size)
        f.write(head)
        f.seek((total - 33) * SECTOR); f.write(tail)
        f.seek(UBOOT_AT * SECTOR); f.write(files['uboot'])
        for name, redundant in (('env', True), ('env-redund', True)):
            f.seek(where[name] * SECTOR); f.write(environment(redundant))
        for slot in 'AB':
            f.seek(where['boot' + slot] * SECTOR); f.write(files['kernel'])
            f.seek(where['rootfs' + slot] * SECTOR); f.write(files['rootfs'])
    for n, (name, first, count) in enumerate(parts, 1):
        print('%2d %-12s %8.1f MiB at sector %d' % (n, name, count * SECTOR / MiB, first))

if __name__ == '__main__':
    main()
