//! Creality's Allwinner printers (T113; the Hi first): their firmware update, and an eMMC image
//! made from it (what tools/hi-image.py did, which stays for use by hand).
//!
//! The update is a swupdate archive (cpio, "new ASCII") with `kernel`, `rootfs` (squashfs) and
//! `uboot` (Allwinner's boot package: U-Boot, OP-TEE, device tree). What an update does not
//! carry is made up here, and will be wrong in details until it has been compared with a real
//! printer: the identity (a made-up serial number and MAC address), the partition table (the
//! names are those the firmware's scripts use; the order and sizes are guesses) and U-Boot's
//! environment (the usual one of Allwinner's Tina SDK for a system in two slots on an eMMC).
//! boot0 is not in an update either: the emulator does its work, given `uboot` as -bios.
//!
//! For development a printer can be given start-up services, as if installed on it (one from
//! the factory has neither): a shell on its unused second UART, and an adb daemon on port 5555
//! of a USB network adapter (the daemon is one's own build, tools/hi/build-adbd.sh: the
//! firmware's will not do). Start-up services of the firmware can be switched off, to look at
//! the system with less running. All three go into the overlay partition with debugfs, and
//! only into an image that has never been started.

use anyhow::{anyhow, bail, Context, Result};
use indexmap::IndexMap;
use std::io::{Seek, SeekFrom, Write};
use std::path::{Path, PathBuf};

const SECTOR: u64 = 512;
const MIB: u64 = 1 << 20;
pub const IMAGE_BYTES: u64 = 7_818_182_656;
/// name, MiB (0: the rest).
/// The first one's name: U-Boot looks for "bootloader", then "boot-resource" (its start-up
/// picture; "Get bootloader and boot-resource partition number fail!" otherwise). The firmware's
/// fstab mounts /dev/by-name/boot-res, which is Allwinner's stock file and finds nothing on such
/// a layout. U-Boot's own code is the better witness; to be compared with a real printer.
const PARTS: [(&str, u64); 12] = [("boot-resource", 16), ("env", 1), ("env-redund", 1), ("bootA", 32), ("rootfsA", 384), ("bootB", 32),
                                  ("rootfsB", 384), ("rootfs_data", 512), ("sec_storage", 4), ("app", 256), ("app_sub", 256), ("UDISK", 0)];
/// The partitions the firmware formats at its first start, which takes minutes in an emulator:
/// made here, it finds them ready ("already format by ext4") and only mounts them.
const FORMATTED: [&str; 3] = ["rootfs_data", "sec_storage", "UDISK"];
const FIRST: u64 = 0x12000; // sectors: behind the loaders, where Allwinner's tools start
const UBOOT_AT: u64 = 32800; // sector of the boot package, as U-Boot's header says
pub(crate) const ENV_SIZE: usize = 0x20000;
/// Allwinner's "secure storage" (not secret here, only so called) at 6 MiB of the eMMC: 32
/// items of 4 KiB, each kept twice. Item 0 is the map, "name:length" for item 1, 2, ...; the
/// others are a header, the value, a checksum. The printer's /usr/bin/keybox reads them.
const SST_AT: u64 = 6 * MIB;
const SST_MAGIC: u32 = 0x1725_3948;

const ENV: [(&str, &str); 13] = [
    ("earlycon", "uart8250,mmio32,0x02500000"),
    ("initcall_debug", "0"),
    ("console", "ttyS0,115200"),
    ("init", "/init"),
    ("loglevel", "8"),
    ("cma", "16M"),
    ("bootdelay", "0"),
    ("boot_partition", "bootA"),
    ("root_partition", "rootfsA"),
    ("mmc_root", "/dev/mmcblk0p5"),
    ("setargs_mmc", "setenv bootargs earlycon=${earlycon} initcall_debug=${initcall_debug} console=${console} loglevel=${loglevel} root=${mmc_root} init=${init} partitions=${partitions} cma=${cma} snum=${snum} wifi_mac=${wifi_mac} gpt=1"),
    ("boot_normal", "sunxi_flash read 45000000 ${boot_partition};bootm 45000000"),
    ("bootcmd", "run setargs_mmc boot_normal"),
];

const SHELL_SERVICE: &str = "#!/bin/sh /etc/rc.common
# scribbler: a shell for development on the printer's unused second UART (chosen when the
# printer was made; the emulator switches that UART on with -M ...,debug-uart=on)
START=11
USE_PROCD=1
start_service() {
\tprocd_open_instance
\tprocd_set_param command /bin/sh -c \"stty -F /dev/ttyS1 115200 sane; [ -x /usr/bin/python3 ] && exec /usr/bin/python3 /usr/bin/scribbler-shell /dev/ttyS1; exec /bin/sh </dev/ttyS1 >/dev/ttyS1 2>&1\"
\tprocd_set_param respawn
\tprocd_close_instance
}
";

/// What the shell's service runs: the shell in a session of its own with the UART as its
/// terminal, so that it has job control and Ctrl+C stops a command (without that an endless
/// command could only be ended by switching the printer off). The firmware's busybox has no
/// setsid, cttyhack or getty; its Python can do it. Where there is no Python the service
/// starts the shell without (as it did before this helper: no job control).
const SHELL_HELPER: &str = "#!/usr/bin/python3
# scribbler: the development shell on the spare UART, with that UART as its controlling terminal
import fcntl, os, sys, termios
os.setsid()
fd = os.open(sys.argv[1], os.O_RDWR)
fcntl.ioctl(fd, termios.TIOCSCTTY, 1)
for i in (0, 1, 2):
    os.dup2(fd, i)
os.environ.setdefault(\"TERM\", \"xterm\")
os.execv(\"/bin/sh\", [\"/bin/sh\"])
";

/// A start-up script of the adb daemon, with the serial line it serves besides (`adblink`).
/// `keep`: the script's own shell opens the line first and holds it for as long as it runs,
/// starting the daemon again under it when the daemon ends (nocry's docs/serial.md: "the
/// daemon's own parent may hold the line open, and should"). A daemon that ends then leaves no
/// UART that nobody has open - on which the next bytes of a host that has not noticed would
/// arrive, the crash case of some of these kernels. Only for a daemon that takes such a line
/// (`ingenic::adbd_keeps_line`): an older one refuses a line anybody else has open.
pub(crate) fn with_tty(service: &str, uart: Option<u32>, keep: bool) -> String {
    let s = service.replace("--tcp 0.0.0.0:5555", &format!("--tcp 0.0.0.0:5555{}", crate::ingenic::tty_option(uart)));
    let Some(hold) = uart.filter(|_| keep).map(hold_line) else { return s };
    // a script with a loop of its own around the daemon: the line is opened before the loop
    for begin in ["while :; do ", "while true; do "] {
        if s.contains(begin) {
            return s.replacen(begin, &format!("{hold}{begin}"), 1);
        }
    }
    // procd's service, which starts the daemon again by itself: a shell with such a loop in the daemon's place
    let command = "procd_set_param command ";
    match s.find(command).map(|at| at + command.len()) {
        Some(at) => {
            let end = at + s[at..].find('\n').unwrap_or(s.len() - at);
            format!("{}/bin/sh -c '{hold}while :; do {}; sleep 1; done'{}", &s[..at], &s[at..end], &s[end..])
        }
        None => s,
    }
}

/// What a service's shell runs before its loop around the daemon to hold the daemon's serial
/// line open: it waits for the device (a script may run before the kernel has it), then opens it
/// as its descriptor 3, which stays open until that shell ends.
pub(crate) fn hold_line(uart: u32) -> String {
    format!("while ! [ -c /dev/ttyS{uart} ]; do sleep 1; done; exec 3<>/dev/ttyS{uart}; ")
}

/// ... and what is said of that when the printer is made.
pub(crate) fn said_tty(uart: Option<u32>) -> String {
    uart.map(|u| format!(", and on its spare UART (ttyS{u}): adb with or without a network")).unwrap_or_default()
}

pub(crate) const ADB_SERVICE: &str = "#!/bin/sh /etc/rc.common
# scribbler: adb over the network for development (chosen when the printer was made). This
# stands in the place of the firmware's own /etc/init.d/adbd, which starts the same daemon for
# USB only; two of them fight over a port, and the firmware's will not do anyway: its \"adb
# shell\" is a login prompt. The daemon is one's own build (tools/hi/build-adbd.sh, nocry-adbd):
# its shell is /bin/sh; it listens where it is told (nocry-adbd listens nowhere by default;
# android-tools' adbd, put on printers made before 2026-12, takes no options and listens on
# 5555 anyway). The network is a USB adapter in the printer's USB socket (-device usb-net),
# which its kernel has a driver for; 10.0.2.15 is the address QEMU's own network expects.
START=80
STOP=99
USE_PROCD=1
start_service() {
\t(while ! ifconfig usb0 >/dev/null 2>&1; do sleep 1; done
\t ifconfig usb0 10.0.2.15 netmask 255.255.255.0 up; route add default gw 10.0.2.2) &
\tprocd_open_instance
\tprocd_set_param command /usr/bin/nocry-adbd --tcp 0.0.0.0:5555
\tprocd_set_param stdout 1
\tprocd_set_param stderr 1
\tprocd_set_param respawn
\tprocd_close_instance
}
";

pub(crate) fn crc32(data: &[u8]) -> u32 {
    let mut c = flate2::Crc::new();
    c.update(data);
    c.sum()
}

/// The files of a "new ASCII" cpio archive, in their order.
pub fn cpio(data: &[u8]) -> IndexMap<String, &[u8]> {
    let mut out = IndexMap::new();
    let mut at = 0usize;
    while data.len() >= at + 110 && (&data[at..at + 6] == b"070701" || &data[at..at + 6] == b"070702") {
        let field = |i: usize| std::str::from_utf8(&data[at + 6 + i * 8..at + 14 + i * 8]).ok().and_then(|t| usize::from_str_radix(t, 16).ok());
        let (Some(size), Some(nlen)) = (field(6), field(11)) else { break };
        if nlen == 0 || data.len() < at + 110 + nlen {
            break;
        }
        let name = String::from_utf8_lossy(&data[at + 110..at + 110 + nlen - 1]).to_string();
        let start = (at + 110 + nlen + 3) & !3;
        if name == "TRAILER!!!" || data.len() < start + size {
            break;
        }
        out.insert(name, &data[start..start + size]);
        at = (start + size + 3) & !3;
    }
    out
}

/// One member of a firmware update file, read whole.
pub fn member(update: &Path, name: &str) -> Result<Vec<u8>> {
    let data = std::fs::read(update).with_context(|| format!("reading {}", update.display()))?;
    let files = cpio(&data);
    files.get(name).map(|m| m.to_vec()).ok_or_else(|| anyhow!("{}: no \"{name}\" in it - not a firmware update of this kind", update.display()))
}

pub struct Part {
    pub name: &'static str,
    pub first: u64,
    pub sectors: u64,
}

/// The partitions of an eMMC of `total` sectors.
pub fn layout(total: u64) -> Vec<Part> {
    let mut at = FIRST;
    PARTS
        .iter()
        .map(|&(name, mib)| {
            let sectors = if mib > 0 { mib * MIB / SECTOR } else { total - 34 - at };
            let p = Part { name, first: at, sectors };
            at += sectors;
            p
        })
        .collect()
}

fn guid() -> [u8; 16] {
    let mut g = crate::ext4::random16();
    g[7] = g[7] & 0x0f | 0x40; // a random one, version 4 (as stored, the third group's high byte)
    g[8] = g[8] & 0x3f | 0x80;
    g
}

/// The table at the start of the disk (with the sector before it) and the copy at its end.
pub fn gpt(total: u64, parts: &[Part]) -> (Vec<u8>, Vec<u8>) {
    // "Linux file system", 0fc63daf-8483-4772-8e79-3d69d8477de4, as stored
    const KIND: [u8; 16] = [0xaf, 0x3d, 0xc6, 0x0f, 0x83, 0x84, 0x72, 0x47, 0x8e, 0x79, 0x3d, 0x69, 0xd8, 0x47, 0x7d, 0xe4];
    let mut entries = Vec::with_capacity(128 * 128);
    for p in parts {
        entries.extend(KIND);
        entries.extend(guid());
        entries.extend(p.first.to_le_bytes());
        entries.extend((p.first + p.sectors - 1).to_le_bytes());
        entries.extend(0u64.to_le_bytes());
        let mut name: Vec<u8> = p.name.encode_utf16().flat_map(u16::to_le_bytes).collect();
        name.resize(72, 0);
        entries.extend(name);
    }
    entries.resize(128 * 128, 0);
    let disk = guid();
    let header = |me: u64, other: u64, table: u64| -> Vec<u8> {
        let mut h = Vec::with_capacity(SECTOR as usize);
        h.extend(b"EFI PART");
        for v in [0x10000u32, 92, 0, 0] {
            h.extend(v.to_le_bytes());
        }
        for v in [me, other, 34, total - 34] {
            h.extend(v.to_le_bytes());
        }
        h.extend(disk);
        h.extend(table.to_le_bytes());
        for v in [128u32, 128, crc32(&entries)] {
            h.extend(v.to_le_bytes());
        }
        let crc = crc32(&h);
        h[16..20].copy_from_slice(&crc.to_le_bytes());
        h.resize(SECTOR as usize, 0);
        h
    };
    let mut head = vec![0u8; SECTOR as usize];
    head[446..450].copy_from_slice(&[0, 0, 2, 0]);
    head[450..454].copy_from_slice(&[0xee, 0xff, 0xff, 0xff]);
    head[454..458].copy_from_slice(&1u32.to_le_bytes());
    head[458..462].copy_from_slice(&((total - 1).min(0xffff_ffff) as u32).to_le_bytes());
    head[510] = 0x55;
    head[511] = 0xaa;
    head.extend(header(1, total - 1, 2));
    head.extend(&entries);
    let mut tail = entries.clone();
    tail.extend(header(total - 1, 1, total - 33));
    (head, tail)
}

/// U-Boot's environment as it lies in its partition: checksum, (flag byte,) "name=value" each ended by a zero.
pub fn environment(vars: &[(String, String)], redundant: bool) -> Vec<u8> {
    let mut data = Vec::new();
    for (k, v) in vars {
        data.extend(format!("{k}={v}").as_bytes());
        data.push(0);
    }
    data.push(0);
    data.resize(ENV_SIZE - if redundant { 5 } else { 4 }, 0);
    let mut out = crc32(&data).to_le_bytes().to_vec();
    if redundant {
        out.push(1);
    }
    out.extend(data);
    out
}

/// The identity items as an eMMC's secure storage holds them: each twice in a row.
pub fn secure_storage(values: &[(&str, &str)]) -> Vec<u8> {
    secure_items(values).iter().flat_map(|i| i.iter().chain(i.iter()).copied()).collect()
}

/// The identity items, 4096 bytes each: the map of "name:length", then one for each value.
/// (The same items lie in a NAND's secure-storage blocks, placed another way: `nand`.)
pub fn secure_items(values: &[(&str, &str)]) -> Vec<Vec<u8>> {
    let mut body = Vec::new();
    for (k, _) in values {
        body.extend(format!("{k}:3176").as_bytes());
        body.push(0);
    }
    body.resize(4096 - 8, 0);
    body.extend(SST_MAGIC.to_le_bytes());
    let crc = crc32(&body);
    body.extend(crc.to_le_bytes());
    let mut items = vec![body];
    for (n, (key, value)) in values.iter().enumerate() {
        let mut obj = Vec::with_capacity(4096);
        obj.extend(SST_MAGIC.to_le_bytes());
        obj.extend((n as i32 + 1).to_le_bytes());
        let mut name = key.as_bytes().to_vec();
        name.resize(64, 0);
        obj.extend(name);
        obj.extend([0u8; 8 + 16]);
        obj.extend((value.len() as u32).to_le_bytes());
        let mut data = value.as_bytes().to_vec();
        data.resize(0xc00, 0);
        obj.extend(data);
        let crc = crc32(&obj);
        obj.extend(crc.to_le_bytes());
        obj.resize(4096, 0);
        items.push(obj);
    }
    items
}

/// The version an update says it is: the first `version = "..."` of its sw-description.
pub fn update_version(description: &str) -> Option<String> {
    let rest = &description[description.find("version")? + 7..];
    let rest = rest.trim_start().strip_prefix('=')?.trim_start().strip_prefix('"')?;
    let v = &rest[..rest.find('"')?];
    (!v.is_empty() && v.chars().all(|c| c.is_ascii_alphanumeric() || ".-_".contains(c))).then(|| v.to_string())
}

/// The members an update's sw-description writes as they are into a partition by name
/// (`filename = "X"; device = "/dev/by-name/Y"`), other than the system slots, which are
/// written anyway: (member, partition). The Ender-3 V4's update has one, "new_logo", a small FAT
/// file system with U-Boot's start-up picture (bootlogo.bmp) for boot-resource. Commented-out
/// entries (the boot0 of some updates) are left out.
pub fn direct_writes(description: &str) -> Vec<(String, String)> {
    let mut text = String::new();
    let mut rest = description;
    while let Some(i) = rest.find("/*") {
        text.push_str(&rest[..i]);
        rest = rest[i..].find("*/").map(|j| &rest[i + j + 2..]).unwrap_or("");
    }
    text.push_str(rest);
    let value = |entry: &str, key: &str| -> Option<String> {
        let at = entry.find(key)? + key.len();
        let v = entry[at..].trim_start().strip_prefix('=')?.trim_start().strip_prefix('"')?;
        Some(v[..v.find('"')?].to_string())
    };
    let mut out: Vec<(String, String)> = Vec::new();
    for entry in text.split('{') {
        let entry = entry.split('}').next().unwrap_or("");
        if let (Some(file), Some(dev)) = (value(entry, "filename"), value(entry, "device")) {
            if let Some(part) = dev.strip_prefix("/dev/by-name/") {
                let slot = ["bootA", "bootB", "rootfsA", "rootfsB"].contains(&part);
                if !slot && !out.iter().any(|(f, p)| *f == file && p == part) {
                    out.push((file, part.to_string()));
                }
            }
        }
    }
    out
}

/// What a new image is to be.
#[derive(Default, Clone, Debug)]
pub struct Options {
    /// as the firmware names the printer and its mainboard: "F018", "CR4NU200360C20"
    pub model: String,
    pub board: String,
    /// development: a shell on the board's spare UART (`shell_uart`)
    pub shell: bool,
    /// development: this adb daemon (a program for the printer) on port 5555
    pub adb: Option<PathBuf>,
    /// ... and on this UART of the board's too (`adblink`; a daemon that serves a serial line)
    pub adb_uart: Option<u32>,
    /// ... which the daemon's service holds open across the daemon's restarts (`with_tty`)
    pub adb_keep: bool,
    /// the node of that UART in the device tree inside the kernel's boot image, where it is to be switched on there (`fdt`)
    pub adb_uart_node: Option<String>,
    /// start-up services of the firmware switched off: the names of their links in /etc/rc.d
    pub without: Vec<String>,
}

pub struct Identity {
    pub serial: String,
    pub mac: String,
}

/// A serial number and a Wi-Fi address like no real printer's but of their form (14 hex
/// digits; Creality's prefix d0:31:10 and three bytes of its own).
pub fn made_up_identity() -> Identity {
    let r = crate::ext4::random16();
    let serial: String = r[..7].iter().map(|b| format!("{b:02X}")).collect();
    let mac = format!("d03110{:02x}{:02x}{:02x}", r[8], r[9], r[10]);
    Identity { serial, mac }
}

/// A new eMMC image from the update: the boot package, both system slots, a made-up identity,
/// empty data partitions, and what `o` asks for besides.
pub fn new_image(image: &Path, update: &Path, o: &Options, say: &dyn Fn(&str)) -> Result<Identity> {
    let data = std::fs::read(update).with_context(|| format!("reading {}", update.display()))?;
    let files = cpio(&data);
    for need in ["kernel", "rootfs", "uboot"] {
        if !files.contains_key(need) {
            bail!("{}: no \"{need}\" in it - not a firmware update of this kind", update.display());
        }
    }
    let total = IMAGE_BYTES / SECTOR;
    let parts = layout(total);
    let part = |name: &str| parts.iter().find(|p| p.name == name).expect("partition");
    for (slot, member) in [("bootA", "kernel"), ("rootfsA", "rootfs")] {
        if files[member].len() as u64 > part(slot).sectors * SECTOR {
            bail!("the update's {member} is larger than the room made for it ({} MiB)", part(slot).sectors * SECTOR / MIB);
        }
    }
    let id = made_up_identity();
    let (head, tail) = gpt(total, &parts);
    let mut f = std::fs::OpenOptions::new().read(true).write(true).create(true).truncate(true).open(image)?;
    crate::disk::make_sparse(&f);
    f.set_len(IMAGE_BYTES)?;
    let put = |f: &mut std::fs::File, at: u64, bytes: &[u8]| -> Result<()> {
        f.seek(SeekFrom::Start(at))?;
        f.write_all(bytes)?;
        Ok(())
    };
    say(&format!("writing {} MiB to a new eMMC image", (2 * (files["kernel"].len() + files["rootfs"].len()) + files["uboot"].len()) >> 20));
    put(&mut f, 0, &head)?;
    put(&mut f, SST_AT, &secure_storage(&[("sn", &id.serial), ("wifi_mac", &id.mac), ("model", &o.model), ("board", &o.board)]))?;
    put(&mut f, (total - 33) * SECTOR, &tail)?;
    put(&mut f, UBOOT_AT * SECTOR, files["uboot"])?;
    // The serial number and the Wi-Fi address reach the system on the kernel's command line.
    // U-Boot wants the address with colons ("format illegal" otherwise, and it makes one up).
    let mut env: Vec<(String, String)> = ENV.iter().map(|(k, v)| (k.to_string(), v.to_string())).collect();
    env.push(("snum".into(), id.serial.clone()));
    env.push(("wifi_mac".into(), id.mac.as_bytes().chunks(2).map(|c| String::from_utf8_lossy(c).to_string()).collect::<Vec<_>>().join(":")));
    // What an update leaves in the environment besides (its sw-description's "bootenv"), and
    // the firmware reads back: its own version (/etc/ota_bin/get_ota_current_version.sh) and
    // the board's name (get_ota_board_name.sh; the factory's doing - taken to be the identity's).
    if let Some(version) = files.get("sw-description").and_then(|d| update_version(&String::from_utf8_lossy(d))) {
        env.push(("version".into(), version));
    }
    if !o.board.is_empty() {
        env.push(("board".into(), o.board.clone()));
    }
    for name in ["env", "env-redund"] {
        put(&mut f, part(name).first * SECTOR, &environment(&env, true))?;
    }
    for slot in ["A", "B"] {
        put(&mut f, part(&format!("boot{slot}")).first * SECTOR, files["kernel"])?;
        put(&mut f, part(&format!("rootfs{slot}")).first * SECTOR, files["rootfs"])?;
    }
    // what else the update itself writes into a partition (the V4's start-up picture)
    let description = files.get("sw-description").map(|d| String::from_utf8_lossy(d).to_string()).unwrap_or_default();
    for (member, name) in direct_writes(&description) {
        match (files.get(member.as_str()), parts.iter().find(|p| p.name == name)) {
            (Some(bytes), Some(p)) if bytes.len() as u64 <= p.sectors * SECTOR => {
                put(&mut f, p.first * SECTOR, bytes)?;
                say(&format!("{member}: written into {name}, as the update does"));
            }
            _ => say(&format!("{member}: not written into {name} (no such member, partition or room)")),
        }
    }
    for name in FORMATTED {
        let p = part(name);
        if let Err(e) = crate::ext4::make(&mut f, p.first * SECTOR, p.sectors * SECTOR, "") {
            say(&format!("could not format {name} here (the printer will at its first start): {e}"));
        }
    }
    f.sync_all()?;
    drop(f);
    say(&format!("identity: model {}, board {}, a made-up serial number and MAC address", o.model, o.board));
    for (n, p) in parts.iter().enumerate() {
        say(&format!("{:2} {:<13} {:8.1} MiB at sector {}", n + 1, p.name, (p.sectors * SECTOR) as f64 / MIB as f64, p.first));
    }
    if o.shell || o.adb.is_some() || !o.without.is_empty() {
        development(image, o, say)?;
    }
    Ok(id)
}

/// Which UART the development shell goes on: the spare one of the board that the printer with
/// this identity has (boards.json "shell": ttyS1 on the Hi and the K2, which the emulator
/// switches on; ttyS2 on the SPARKX i7, whose ttyS1 is its mainboard chip's).
fn shell_uart(o: &Options) -> u32 {
    crate::machine::models().as_array().into_iter().flatten()
        .find(|m| m["identity"]["model"] == o.model.as_str() && m["identity"]["board"] == o.board.as_str())
        .and_then(crate::board::Board::of_model)
        .and_then(|b| b.shell().map(|(uart, _)| uart))
        .unwrap_or(1)
}

/// The development services and the switched-off start-up links, into the overlay partition
/// of an image that has never been started.
fn development(image: &Path, o: &Options, say: &dyn Fn(&str)) -> Result<()> {
    let fs = crate::disk::Fs::open(image, "rootfs_data").ok_or_else(|| anyhow!("the image has no settings partition"))?;
    if !fs.usable() {
        bail!("the development services need debugfs (from e2fsprogs) to be put on the printer, and it was not found");
    }
    let tmp = std::env::temp_dir().join(format!("scribbler-service-{}", std::process::id()));
    let service = |name: &str, order: u32, text: &str| -> Result<()> {
        std::fs::write(&tmp, text)?;
        fs.mkdirs("/upper/etc/init.d")?;
        fs.mkdirs("/upper/etc/rc.d")?;
        let r = fs.write(&format!("/upper/etc/init.d/{name}"), &tmp);
        let _ = std::fs::remove_file(&tmp);
        r?;
        fs.script(&[format!("sif /upper/etc/init.d/{name} mode 0100755"), format!("rm /upper/etc/rc.d/S{order}{name}"),
                    format!("symlink /upper/etc/rc.d/S{order}{name} ../init.d/{name}")])?;
        if !fs.list("/upper/etc/rc.d").iter().any(|e| e.name == format!("S{order}{name}")) {
            bail!("could not put the start-up service \"{name}\" on the printer");
        }
        Ok(())
    };
    if !o.without.is_empty() {
        for n in &o.without {
            if n.is_empty() || !n.chars().all(|c| c.is_ascii_alphanumeric() || "_.-".contains(c)) {
                bail!("\"{n}\" is not the name of a start-up link (S99app, S55klipper ...)");
            }
        }
        // Switched off the way deleting the links on the printer would: a mark in the settings
        // partition that hides each link of the system below. debugfs makes a node in the
        // directory it is in, whatever path the name has.
        fs.mkdirs("/upper/etc/rc.d")?;
        let mut script = vec!["cd /upper/etc/rc.d".to_string()];
        script.extend(o.without.iter().map(|n| format!("mknod {n} c 0 0")));
        fs.script(&script)?;
        say(&format!("without the start-up links: {}", o.without.join(" ")));
    }
    if o.shell && o.adb_uart == Some(shell_uart(o)) {
        say(&format!("shell: this board has one spare UART (ttyS{}), and adb has it: the shell is adb's (scribbler adb ID, the adb tab)", shell_uart(o)));
    } else if o.shell {
        let uart = shell_uart(o);
        std::fs::write(&tmp, SHELL_HELPER)?;
        fs.mkdirs("/upper/usr/bin")?;
        let r = fs.write("/upper/usr/bin/scribbler-shell", &tmp);
        let _ = std::fs::remove_file(&tmp);
        r?;
        fs.script(&["sif /upper/usr/bin/scribbler-shell mode 0100755".to_string()])?;
        service("scribbler-shell", 11, &SHELL_SERVICE.replace("ttyS1", &format!("ttyS{uart}")))?;
        say(&format!("shell: a service on the printer runs a shell on its spare UART (ttyS{uart})"));
    }
    if let Some(adbd) = &o.adb {
        if !adbd.is_file() {
            bail!("{}: the adb daemon to put on the printer was not found (tools/hi/build-adbd.sh builds one)", adbd.display());
        }
        fs.mkdirs("/upper/usr/bin")?;
        fs.write("/upper/usr/bin/nocry-adbd", adbd)?;
        fs.script(&["sif /upper/usr/bin/nocry-adbd mode 0100755".to_string()])?;
        service("adbd", 80, &with_tty(ADB_SERVICE, o.adb_uart, o.adb_keep))?;
        say(&format!("adb: a service on the printer runs adb on port 5555 of its USB network adapter{}", said_tty(o.adb_uart)));
    }
    Ok(())
}

#[cfg(test)]
pub(crate) mod tests {
    use super::*;

    #[test]
    fn the_adb_service_says_where_to_listen() {
        // nocry-adbd listens nowhere unless told; android-tools' adbd of older printers ignores the option
        let line = "\tprocd_set_param command /usr/bin/nocry-adbd --tcp 0.0.0.0:5555\n";
        assert!(ADB_SERVICE.contains(line));
        // tools/hi-image.py, which makes such an image by hand, has the same
        assert!(include_str!("../../../tools/hi-image.py").contains(line));
    }

    #[test]
    fn the_adb_service_holds_its_serial_line() {
        // without a line, or with a daemon that refuses a line its parent holds: as it was
        assert_eq!(with_tty(ADB_SERVICE, None, true), ADB_SERVICE);
        assert!(with_tty(ADB_SERVICE, Some(1), false).contains("\tprocd_set_param command /usr/bin/nocry-adbd --tcp 0.0.0.0:5555 --tty /dev/ttyS1\n"));
        // procd's service: a shell that opens the line, then the daemon again and again under it
        let s = with_tty(ADB_SERVICE, Some(1), true);
        assert!(s.contains("\tprocd_set_param command /bin/sh -c 'while ! [ -c /dev/ttyS1 ]; do sleep 1; done; exec 3<>/dev/ttyS1; \
                            while :; do /usr/bin/nocry-adbd --tcp 0.0.0.0:5555 --tty /dev/ttyS1; sleep 1; done'\n\tprocd_set_param stdout 1\n"), "{s}");
        // a script with its own loop: the line is opened once, before the loop
        let s = with_tty(crate::ingenic::ADB_SERVICE, Some(5), true);
        assert!(s.contains("2>&1; while ! [ -c /dev/ttyS5 ]; do sleep 1; done; exec 3<>/dev/ttyS5; while :; do /usr/bin/nocry-adbd --tcp 0.0.0.0:5555 --tty /dev/ttyS5; sleep 2; done'\n"), "{s}");
        let s = with_tty(crate::ingenic::INITRAMFS_ADB_SERVICE, Some(5), true);
        assert!(s.contains("\t\twhile ! [ -c /dev/ttyS5 ]; do sleep 1; done; exec 3<>/dev/ttyS5; while :; do $d/nocry-adbd --tcp 0.0.0.0:5555 --tty /dev/ttyS5; sleep 2; done'\n"), "{s}");
        assert_eq!(s.matches("exec 3<>").count(), 1);
    }

    #[test]
    fn version_of_an_update() {
        assert_eq!(update_version("software =\n{\n    version = \"1.1.7.1\";\n    description = \"x\";").as_deref(), Some("1.1.7.1"));
        assert_eq!(update_version("software = { description = \"x\"; }"), None);
        assert_eq!(update_version("version = \"a b; rm\";"), None);
    }

    #[test]
    fn what_an_update_writes_into_partitions() {
        // as the Ender-3 V4's 1.1.0.57 has it (both of its two halves), with the boot0 entry commented out
        let half = "images: ( { filename = \"kernel\"; device = \"/dev/by-name/bootB\"; installed-directly = true; },
            { filename = \"rootfs\"; device = \"/dev/by-name/rootfsB\"; installed-directly = true; },
            { filename = \"uboot\"; type = \"awuboot\"; },/*
            { filename = \"boot0\"; device = \"/dev/by-name/boot0\"; }*/
            { filename= \"new_logo\"; device=\"/dev/by-name/boot-resource\"; installed-directly= true; } );";
        let d = format!("software = {{ version = \"1.1.0.57\"; {half} {} }}", half.replace("bootB", "bootA").replace("rootfsB", "rootfsA"));
        assert_eq!(direct_writes(&d), [("new_logo".to_string(), "boot-resource".to_string())]);
        // the Hi's and the others': nothing besides the slots
        assert!(direct_writes(&half.replace("{ filename= \"new_logo\"; device=\"/dev/by-name/boot-resource\"; installed-directly= true; }", "")).is_empty());
    }

    fn entry(name: &str, data: &[u8]) -> Vec<u8> {
        let mut e = format!("070702{:08X}{:08X}{:08X}{:08X}{:08X}{:08X}{:08X}{:08X}{:08X}{:08X}{:08X}{:08X}{:08X}", 1, 0o100644, 0, 0, 1, 0, data.len(), 0, 0, 0, 0, name.len() + 1, 0).into_bytes();
        e.extend(name.as_bytes());
        e.push(0);
        while e.len() % 4 != 0 {
            e.push(0);
        }
        e.extend(data);
        while e.len() % 4 != 0 {
            e.push(0);
        }
        e
    }

    pub fn update(members: &[(&str, &[u8])]) -> Vec<u8> {
        let mut a: Vec<u8> = members.iter().flat_map(|(n, d)| entry(n, d)).collect();
        a.extend(entry("TRAILER!!!", b""));
        a
    }

    #[test]
    fn cpio_members() {
        let a = update(&[("sw-description", b"software = {}"), ("kernel", b"ANDROID!xyz"), ("rootfs", b"hsqs"), ("uboot", b"sunxi-package-")]);
        let files = cpio(&a);
        assert_eq!(files.keys().collect::<Vec<_>>(), ["sw-description", "kernel", "rootfs", "uboot"]);
        assert_eq!(files["kernel"], b"ANDROID!xyz");
        assert_eq!(files["uboot"], b"sunxi-package-");
        assert!(cpio(b"not an archive").is_empty());
        assert!(cpio(&a[..150]).len() <= 1); // cut short: no panic
    }

    #[test]
    fn partition_table() {
        let total = IMAGE_BYTES / SECTOR;
        let parts = layout(total);
        assert_eq!(parts.iter().map(|p| p.name).collect::<Vec<_>>(),
                   ["boot-resource", "env", "env-redund", "bootA", "rootfsA", "bootB", "rootfsB", "rootfs_data", "sec_storage", "app", "app_sub", "UDISK"]);
        assert_eq!(parts[0].first, 0x12000);
        assert_eq!(parts[4].first, 0x12000 + (16 + 1 + 1 + 32) * 2048); // rootfsA: the fifth, /dev/mmcblk0p5
        assert_eq!(parts[11].first + parts[11].sectors, total - 34);
        let (head, tail) = gpt(total, &parts);
        assert_eq!(head.len(), 512 * 34);
        assert_eq!(tail.len(), 512 * 33);
        assert_eq!(&head[510..512], [0x55, 0xaa]);
        for (h, me) in [(&head[512..1024], 1u64), (&tail[512 * 32..], total - 1)] {
            assert_eq!(&h[..8], b"EFI PART");
            assert_eq!(u64::from_le_bytes(h[24..32].try_into().unwrap()), me);
            let mut z = h[..92].to_vec();
            z[16..20].fill(0);
            assert_eq!(crc32(&z), u32::from_le_bytes(h[16..20].try_into().unwrap()));
            assert_eq!(crc32(&head[1024..]), u32::from_le_bytes(h[88..92].try_into().unwrap()));
        }
        assert_eq!(&tail[..512 * 32], &head[1024..]);
        // as the launcher's own reader finds them
        let path = std::env::temp_dir().join(format!("scribbler-gpt-test-{}.img", std::process::id()));
        std::fs::write(&path, &head).unwrap();
        assert_eq!(crate::disk::partition(&path, "rootfs_data"), Some(parts[7].first * 512));
        assert_eq!(crate::disk::partition(&path, "UDISK"), Some(parts[11].first * 512));
        assert_eq!(crate::disk::partition(&path, "userdata"), None);
        let _ = std::fs::remove_file(path);
    }

    #[test]
    fn environment_and_identity() {
        let e = environment(&[("bootdelay".into(), "0".into()), ("snum".into(), "0123456789ABCD".into())], true);
        assert_eq!(e.len(), ENV_SIZE);
        assert_eq!(e[4], 1);
        assert_eq!(u32::from_le_bytes(e[..4].try_into().unwrap()), crc32(&e[5..]));
        assert!(e[5..].starts_with(b"bootdelay=0\0snum=0123456789ABCD\0\0"));
        assert_eq!(environment(&[], false).len(), ENV_SIZE);

        let s = secure_storage(&[("sn", "0123456789ABCD"), ("wifi_mac", "d03110aabbcc"), ("model", "F018"), ("board", "CR4NU200360C20")]);
        assert_eq!(s.len(), 5 * 2 * 4096);
        assert_eq!(&s[..4096], &s[4096..8192]); // each item twice
        assert!(s.starts_with(b"sn:3176\0wifi_mac:3176\0model:3176\0board:3176\0\0"));
        assert_eq!(u32::from_le_bytes(s[4088..4092].try_into().unwrap()), SST_MAGIC);
        assert_eq!(u32::from_le_bytes(s[4092..4096].try_into().unwrap()), crc32(&s[..4092]));
        let item = &s[3 * 8192..3 * 8192 + 4096]; // the third value: model
        assert_eq!(u32::from_le_bytes(item[..4].try_into().unwrap()), SST_MAGIC);
        assert_eq!(u32::from_le_bytes(item[4..8].try_into().unwrap()), 3);
        assert!(item[8..].starts_with(b"model\0"));
        assert_eq!(u32::from_le_bytes(item[96..100].try_into().unwrap()), 4);
        assert_eq!(&item[100..104], b"F018");
        assert_eq!(u32::from_le_bytes(item[3172..3176].try_into().unwrap()), crc32(&item[..3172]));

        // the development shell's UART is the board's spare one
        let of = |model: &str, board: &str| shell_uart(&Options { model: model.into(), board: board.into(), ..Default::default() });
        assert_eq!((of("F018", "CR4NU200360C20"), of("F021", "CR0CN200400C10"), of("F022", "CR3CN250101C13"), of("", "")), (1, 1, 2, 1));

        let id = made_up_identity();
        assert_eq!(id.serial.len(), 14);
        assert!(id.serial.chars().all(|c| c.is_ascii_hexdigit() && !c.is_ascii_lowercase()));
        assert!(id.mac.starts_with("d03110") && id.mac.len() == 12);
        assert_ne!(made_up_identity().serial, id.serial);
    }
}
