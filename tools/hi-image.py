#!/usr/bin/env python3
"""Makes an eMMC image for the emulated Creality Hi from Creality's firmware update.

  hi-image.py UPDATE.img IMAGE [--size BYTES] [--shell] [--adb=ADBD] [--without S99app,S55klipper,...]

UPDATE.img is the update as Creality offers it (a swupdate archive with kernel, rootfs,
uboot).  What an update does not carry is made up here, and will be wrong in details until
it has been compared with a real printer: the identity (a made-up serial number and MAC
address, model F018), the partition table (the names are those the
firmware's scripts use; the order and sizes are guesses) and U-Boot's environment (the usual
one of Allwinner's Tina SDK for a system in two slots on an eMMC).

--shell and --adb add start-up services to the printer, as if installed on it, for development
(a printer from the factory offers neither): a shell on its unused second UART (-M
creality-hi,debug-uart=on switches that on), and the firmware's adb daemon on port 5555 of a
USB network adapter (-device usb-net: the kernel has the driver; the printer itself has only Wi-Fi).
--without switches start-up services of the firmware off (the names of their links in
/etc/rc.d), to look at the system with less running.
"""
import io, os, shutil, struct, subprocess, sys, tempfile, uuid, zlib

SECTOR = 512
MiB = 1 << 20
# name, MiB (0: the rest)
# The first one's name: U-Boot looks for "bootloader", then "boot-resource" (its start-up
# picture; "Get bootloader and boot-resource partition number fail!" otherwise).  The firmware's
# fstab mounts /dev/by-name/boot-res, which is Allwinner's stock file and finds nothing on such
# a layout.  U-Boot's own code is the better witness; to be compared with a real printer.
PARTS = [('boot-resource', 16), ('env', 1), ('env-redund', 1), ('bootA', 32), ('rootfsA', 384), ('bootB', 32), ('rootfsB', 384),
         ('rootfs_data', 512), ('sec_storage', 4), ('app', 256), ('app_sub', 256), ('UDISK', 0)]
FIRST = 0x12000                 # sectors: behind the loaders, where Allwinner's tools start
UBOOT_AT = 32800                # sector of the boot package, as U-Boot's header says
ENV_SIZE = 0x20000
MODEL, BOARD = 'F018', 'CR4NU200360C20'      # the Creality Hi and its mainboard, as the firmware names them

ENV = {
    'earlycon': 'uart8250,mmio32,0x02500000', 'initcall_debug': '0', 'console': 'ttyS0,115200',
    'init': '/init', 'loglevel': '8', 'cma': '16M', 'bootdelay': '0',
    'boot_partition': 'bootA', 'root_partition': 'rootfsA', 'mmc_root': '/dev/mmcblk0p5',
    'setargs_mmc': 'setenv bootargs earlycon=${earlycon} initcall_debug=${initcall_debug} console=${console} '
                   'loglevel=${loglevel} root=${mmc_root} init=${init} partitions=${partitions} cma=${cma} snum=${snum} wifi_mac=${wifi_mac} gpt=1',
    'boot_normal': 'sunxi_flash read 45000000 ${boot_partition};bootm 45000000',
    'bootcmd': 'run setargs_mmc boot_normal',
}

SHELL_SERVICE = """#!/bin/sh /etc/rc.common
# scribbler: a shell for development on the printer's unused second UART (tools/hi-image.py --shell;
# the emulator switches that UART on with -M creality-hi,debug-uart=on)
START=11
USE_PROCD=1
start_service() {
	procd_open_instance
	procd_set_param command /bin/sh -c "stty -F /dev/ttyS1 115200 raw -echo; exec /bin/sh </dev/ttyS1 >/dev/ttyS1 2>&1"
	procd_set_param respawn
	procd_close_instance
}
"""

ADB_SERVICE = """#!/bin/sh /etc/rc.common
# scribbler: adb over the network for development (tools/hi-image.py --adb).  This stands in
# the place of the firmware's own /etc/init.d/adbd, which starts the same daemon for USB only;
# two of them fight over a port, and the firmware's will not do anyway: its "adb shell" is a
# login prompt.  The daemon is our own build (tools/hi/build-adbd.sh, nocry-adbd): its shell is /bin/sh,
# and it listens where it is told (android-tools' adbd of older builds ignores the option).  The network is a USB adapter in the printer's USB socket
# (-device usb-net), which its kernel has a driver for; 10.0.2.15 is the address QEMU's own
# network expects.
START=80
STOP=99
USE_PROCD=1
start_service() {
	(while ! ifconfig usb0 >/dev/null 2>&1; do sleep 1; done
	 ifconfig usb0 10.0.2.15 netmask 255.255.255.0 up; route add default gw 10.0.2.2) &
	procd_open_instance
	procd_set_param command /usr/bin/nocry-adbd --tcp 0.0.0.0:5555
	procd_set_param stdout 1
	procd_set_param stderr 1
	procd_set_param respawn
	procd_close_instance
}
"""

def install_service(image, offset, name, order, text):
    """a start-up service into the settings partition, as if installed on the printer"""
    debugfs = shutil.which('debugfs') or shutil.which('debugfs', path='/usr/sbin:/sbin')
    with tempfile.NamedTemporaryFile('w', suffix='.sh') as t:
        t.write(text); t.flush()
        for c in ('mkdir /upper', 'mkdir /upper/etc', 'mkdir /upper/etc/init.d', 'mkdir /upper/etc/rc.d',
                  'rm /upper/etc/init.d/%s' % name, 'write %s /upper/etc/init.d/%s' % (t.name, name),
                  'sif /upper/etc/init.d/%s mode 0100755' % name,
                  'symlink /upper/etc/rc.d/S%d%s ../init.d/%s' % (order, name, name)):
            subprocess.run([debugfs, '-w', '-R', c, '%s?offset=%d' % (image, offset)], capture_output=True)

def install_file(image, offset, source, path, mode=0o755):
    """a file into the settings partition, which lies over the system: PATH from the root"""
    debugfs = shutil.which('debugfs') or shutil.which('debugfs', path='/usr/sbin:/sbin')
    parts, at, script = path.strip('/').split('/'), '/upper', ['mkdir /upper']
    for d in parts[:-1]:
        at += '/' + d; script.append('mkdir ' + at)
    script += ['write %s %s/%s' % (source, at, parts[-1]), 'sif %s/%s mode 0%o' % (at, parts[-1], 0o100000 | mode)]
    subprocess.run([debugfs, '-w', '-f', '-', '%s?offset=%d' % (image, offset)], input='\n'.join(script) + '\n',
                   capture_output=True, text=True)

def remove_services(image, offset, names):
    """start-up services of the firmware switched off, the way deleting their links on the
    printer would: a mark in the settings partition that hides each link of the system below"""
    debugfs = shutil.which('debugfs') or shutil.which('debugfs', path='/usr/sbin:/sbin')
    # debugfs makes a node in the directory it is in, whatever path the name has
    script = ['mkdir /upper', 'mkdir /upper/etc', 'mkdir /upper/etc/rc.d', 'cd /upper/etc/rc.d'] + ['mknod %s c 0 0' % n for n in names]
    subprocess.run([debugfs, '-w', '-f', '-', '%s?offset=%d' % (image, offset)], input='\n'.join(script) + '\n',
                   capture_output=True, text=True)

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

# The printer's identity: Allwinner's "secure storage" at 6 MiB of the eMMC (not secret here,
# only so called): 32 items of 4 KiB, each kept twice.  Item 0 is the map, "name:length" for
# item 1, 2, ...; the others are a header, the value, a checksum.  /usr/bin/keybox reads them.
SST_AT = 6 * MiB // SECTOR
SST_MAGIC = 0x17253948

def secure_storage(values):
    names = b''.join(b'%s:%d\0' % (k.encode(), 3176) for k in values)
    body = names.ljust(4096 - 8, b'\0') + struct.pack('<I', SST_MAGIC)
    items = [body + struct.pack('<I', zlib.crc32(body))]
    for n, (key, value) in enumerate(values.items(), 1):
        data = value.encode()
        obj = (struct.pack('<Ii64sII16xI', SST_MAGIC, n, key.encode(), 0, 0, len(data)) + data.ljust(0xc00, b'\0'))
        items.append((obj + struct.pack('<I', zlib.crc32(obj))).ljust(4096, b'\0'))
    return b''.join(i + i for i in items)

def main():
    a = sys.argv[1:]
    size = 7818182656
    if '--size' in a:
        i = a.index('--size'); size = int(a[i + 1], 0); del a[i:i + 2]
    shell = '--shell' in a
    adb = next((x[6:] for x in a if x.startswith('--adb=')), None)
    if '--adb' in a:
        sys.exit('--adb=ADBD: the adb daemon to put on the printer (tools/hi/build-adbd.sh builds it)')
    a = [x for x in a if x != '--shell' and not x.startswith('--adb=')]
    without = []
    if '--without' in a:
        i = a.index('--without'); without = a[i + 1].split(','); del a[i:i + 2]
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
    serial = '%014X' % (uuid.uuid4().int >> 72)
    identity = {'sn': serial, 'wifi_mac': 'd03110%06x' % (uuid.uuid4().int >> 104), 'model': MODEL, 'board': BOARD}
    with open(a[1], 'wb') as f:
        f.truncate(size)
        f.write(head)
        f.seek(SST_AT * SECTOR); f.write(secure_storage(identity))
        f.seek((total - 33) * SECTOR); f.write(tail)
        f.seek(UBOOT_AT * SECTOR); f.write(files['uboot'])
        # the serial number and the Wi-Fi address reach the system on the kernel's command line
        # U-Boot wants the address with colons ("format illegal" otherwise, and it makes one up)
        ENV.update(snum=serial, wifi_mac=':'.join(identity['wifi_mac'][i:i + 2] for i in range(0, 12, 2)))
        for name, redundant in (('env', True), ('env-redund', True)):
            f.seek(where[name] * SECTOR); f.write(environment(redundant))
        for slot in 'AB':
            f.seek(where['boot' + slot] * SECTOR); f.write(files['kernel'])
            f.seek(where['rootfs' + slot] * SECTOR); f.write(files['rootfs'])
    # The firmware formats its data partitions at its first start, which takes minutes in the
    # emulator; done here, it finds them ready ("already format by ext4") and only mounts them.
    mke2fs = shutil.which('mke2fs') or shutil.which('mke2fs', path='/usr/sbin:/sbin')
    for name, first, count in parts:
        if name in ('rootfs_data', 'sec_storage', 'UDISK') and mke2fs:
            r = subprocess.run([mke2fs, '-q', '-F', '-t', 'ext4', '-m', '0', '-O', '^orphan_file,^metadata_csum_seed',
                                '-E', 'offset=%d,lazy_itable_init=1,lazy_journal_init=1' % (first * SECTOR),
                                a[1], '%dk' % (count * SECTOR // 1024)], capture_output=True, text=True)
            if r.returncode:
                print('could not format %s here (the printer will at its first start): %s' % (name, r.stderr.strip()[:200]))
    if not mke2fs:
        print('no mke2fs here: the printer formats its data partitions at its first start (some minutes)')
    data_at = next(f for n, f, c in parts if n == 'rootfs_data') * SECTOR
    if without:
        remove_services(a[1], data_at, without)
        print('without the start-up links: %s' % ' '.join(without))
    if shell:
        install_service(a[1], data_at, 'scribbler-shell', 11, SHELL_SERVICE)
        print('shell: a service on the printer runs a shell on its second UART (start the emulator with debug-uart=on)')
    if adb:
        install_file(a[1], data_at, adb, '/usr/bin/nocry-adbd')
        install_service(a[1], data_at, 'adbd', 80, ADB_SERVICE)
        print('adb: a service on the printer runs adb on port 5555 of its USB network adapter (-device usb-net)')
    print('identity: model %s, board %s, a made-up serial number and MAC address' % (MODEL, BOARD))
    for n, (name, first, count) in enumerate(parts, 1):
        print('%2d %-12s %8.1f MiB at sector %d' % (n, name, count * SECTOR / MiB, first))

if __name__ == '__main__':
    main()
