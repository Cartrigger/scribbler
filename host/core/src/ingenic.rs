//! The development services on Creality's Ingenic printers (Nebula Pad: Ender-3 V3 KE,
//! CR-10 SE; the K1 mainboard: K1, K1 Max, K1C), chosen when a printer is made, as on the
//! Allwinner ones (`allwinner`): a root shell on a spare UART, nocry-adbd on port 5555, start-up
//! scripts of the firmware switched off.
//!
//! What the firmware does (KE 1.1.0.12, CR-10 SE 1.1.0.28, K1 family 1.3.3.5 - the same files):
//! BusyBox init; inittab's sysinit runs /etc/init.d/rcS, which first calls
//! /etc/mount_mmc_ext4_overlay.sh: the partition rootfs_data is checked (`fsck -y -t ext4`),
//! mounted as ext4 on /overlay - formatted with mke2fs only when it does not mount - and laid
//! over the squashfs as an overlayfs (upper /overlay/upper, work /overlay/work), with a
//! pivot_root into it. Then rcS runs every /etc/init.d/S??* of the merged system in order,
//! each with "start". So a script put into rootfs_data's /upper/etc/init.d is a start-up
//! service like the firmware's own, and an overlay whiteout there (a character device 0/0)
//! hides one of the firmware's. Factory reset (Creality's wipe_data) empties /overlay/upper,
//! and the services with it.
//!
//! The image nocry-core writes leaves rootfs_data blank (the firmware formats it at its first
//! start); for the services it is formatted here as ext4 (`ext4::make`), which the firmware
//! then only checks and mounts, and the files are written with debugfs (`disk::Fs`), as on the
//! Allwinner boards. The firmware's own /usr/bin/adbd is Android's for USB (TCP only as a
//! fall-back), with /bin/login as its shell, and nothing starts it; ours is another file.
//!
//! The emulator has no USB on these boards, so adb goes over the printer's own network (the
//! port forwarded on its -nic, boards.json "adb": {"network": true}): from the start with
//! Ethernet, on Wi-Fi once the printer has joined, not at all with network "none".
//!
//! The K1 family's CFS-C firmware line (V1.1.0.27, Linux 5.10) is different: its root file system
//! is an initramfs inside the kernel image, /usr/apps and /usr/deplibs are read-only squashfs,
//! rootfs_data is never mounted and only userdata (/usr/data) persists - which seed.sh empties at
//! the first start (x2000e_version). Its models say `"development": "initramfs"`: the start-up
//! scripts go into the kernel's initramfs (`kimage`: the kernel image of the printer's own disk
//! image rebuilt, both slots), and the daemon, too large for the room there, onto rootfs_data,
//! formatted here as ext4, which nothing of that firmware touches - neither its first start,
//! nor a factory reset, nor an update (`initramfs_development`).

use crate::allwinner::Options;
use crate::board::Board;
use anyhow::{anyhow, bail, Context, Result};
use std::path::Path;

/// The start-up script of the adb daemon. It is started again when it ends; what it says goes
/// to /tmp/nocry-adbd.log (memory: begun anew at each start). Started by start-stop-daemon
/// rather than with "&": a shell without job control starts "&" commands with Ctrl+C's and
/// Ctrl+\'s signals ignored, and every program below would inherit that.
pub(crate) const ADB_SERVICE: &str = "#!/bin/sh
# scribbler: adb over the network for development (chosen when the printer was made). The
# daemon is one's own build (tools/hi/build-adbd.sh --mips: nocry-adbd, no authentication, its
# shell /bin/sh); the firmware's /usr/bin/adbd is Android's for USB and is left alone. The
# emulator forwards the printer's port 5555 to this computer on the printer's own network.
case \"$1\" in
start)
\tstart-stop-daemon -S -b -m -p /tmp/nocry-adbd.pid -a /bin/sh -- -c \\
\t\t'exec </dev/null >/tmp/nocry-adbd.log 2>&1; while :; do /usr/bin/nocry-adbd --tcp 0.0.0.0:5555; sleep 2; done'
\t;;
esac
exit 0
";

/// The start-up script of the development shell: BusyBox's getty on the spare UART, asking for
/// no name and starting /bin/sh in the place of login, so the shell has the UART as its
/// terminal (job control, Ctrl+C); again when it ends.
pub(crate) const SHELL_SERVICE: &str = "#!/bin/sh
# scribbler: a root shell for development on the board's spare UART (chosen when the printer was
# made): no login, nothing asked. The emulator gives that UART to the launcher's Shell tab.
case \"$1\" in
start)
\tstart-stop-daemon -S -b -m -p /tmp/scribbler-shell.pid -a /bin/sh -- -c \\
\t\t'while :; do getty -n -l /bin/sh -L 115200 ttyS5 vt100; sleep 1; done'
\t;;
esac
exit 0
";

/// Where they go: early, so that they run even when a later script of the firmware's hangs.
pub(crate) const ADB_SCRIPT: &str = "S09nocry_adbd";
pub(crate) const SHELL_SCRIPT: &str = "S09scribbler_shell";

const EM_MIPS: u16 = 8;
const EM_ARM: u16 = 40;
const EM_AARCH64: u16 = 183;
const EF_MIPS_NAN2008: u32 = 0x400;

/// Whether the daemon serves a serial line (nocry-adbd since 0.2.0: `--tty`), as its usage
/// text says. One that does not is started for the network only, as before (`adblink`).
pub fn adbd_serves_tty(file: &Path) -> bool {
    std::fs::read(file).is_ok_and(|d| d.windows(9).any(|w| w == b"--tty DEV"))
}

/// Whether the daemon takes a serial line that its own parent holds open (nocry-adbd since
/// nocry 9ecca0f; its usage text says so): then its service keeps the line open across the
/// daemon's restarts (`allwinner::with_tty`). An older one refuses a line anybody has open.
pub fn adbd_keeps_line(file: &Path) -> bool {
    const SAYS: &[u8] = b"parent may hold the line open";
    std::fs::read(file).is_ok_and(|d| d.windows(SAYS.len()).any(|w| w == SAYS))
}

/// The daemon's options for a serial line beside what it had: " --tty /dev/ttyS<uart>", or nothing.
pub(crate) fn tty_option(uart: Option<u32>) -> String {
    uart.map(|u| format!(" --tty /dev/ttyS{u}")).unwrap_or_default()
}

/// Whether `file` is a program for `arch` ("arm", "mips", "aarch64"): its ELF header, and for MIPS the
/// NaN-2008 flag (the X2000E kernels refuse a legacy-NaN program).
pub fn check_adbd(file: &Path, arch: &str) -> Result<()> {
    let mut head = [0u8; 52];
    let n = {
        use std::io::Read;
        let mut f = std::fs::File::open(file).with_context(|| format!("{}: the adb daemon to put on the printer was not found", file.display()))?;
        f.read(&mut head)?
    };
    let build = match arch {
        "mips" => "tools/hi/build-adbd.sh --mips",
        "aarch64" => "tools/hi/build-adbd.sh --aarch64",
        _ => "tools/hi/build-adbd.sh",
    };
    if arch == "aarch64" {
        // (a 64-bit header: the machine is at the same place)
        if n < 52 || &head[..4] != b"\x7fELF" || head[4] != 2 || head[5] != 1 || u16::from_le_bytes([head[18], head[19]]) != EM_AARCH64 {
            bail!("{}: not a 64-bit ARM Linux program; the adb daemon for this printer is built by {build}", file.display());
        }
        return Ok(());
    }
    if n < 52 || &head[..4] != b"\x7fELF" || head[4] != 1 || head[5] != 1 {
        bail!("{}: not a 32-bit little-endian Linux program; the adb daemon for this printer is built by {build}", file.display());
    }
    let machine = u16::from_le_bytes([head[18], head[19]]);
    let flags = u32::from_le_bytes(head[36..40].try_into().unwrap());
    match (arch, machine) {
        ("mips", EM_MIPS) if flags & EF_MIPS_NAN2008 == 0 => {
            bail!("{}: a MIPS program for legacy NaN; this printer's kernel starts NaN-2008 programs only ({build})", file.display())
        }
        ("mips", EM_MIPS) | ("arm", EM_ARM) => Ok(()),
        _ => bail!("{}: a program for another processor than this printer's ({arch}); the adb daemon for it is built by {build}", file.display()),
    }
}

/// The development services and the switched-off start-up scripts, into rootfs_data of a new
/// image (blank there: nocry-core's quick wipe of a new, sparse image).
pub fn development(image: &Path, o: &Options, board: &Board, say: &dyn Fn(&str)) -> Result<()> {
    let (offset, bytes) = crate::disk::partition_range(image, board.overlay_partition())
        .ok_or_else(|| anyhow!("the image has no partition {}", board.overlay_partition()))?;
    {
        use std::io::{Read, Seek, SeekFrom};
        let mut f = std::fs::OpenOptions::new().read(true).write(true).open(image)?;
        let mut sb = [0u8; 2];
        f.seek(SeekFrom::Start(offset + 1024 + 56))?;
        f.read_exact(&mut sb)?;
        if sb == [0x53, 0xef] {
            bail!("{} of this image already holds a file system: the services go into a new image only", board.overlay_partition());
        }
        crate::ext4::make(&mut f, offset, bytes, "")?;
        f.sync_all()?;
    }
    say(&format!("{}: formatted (ext4) for the development services; the firmware mounts it as it is", board.overlay_partition()));
    let fs = crate::disk::Fs { image, offset };
    if !fs.usable() {
        bail!("the development services need debugfs (from e2fsprogs) to be put on the printer, and it was not found");
    }
    let tmp = std::env::temp_dir().join(format!("scribbler-ingenic-{}", std::process::id()));
    let put = |path: &str, data: &[u8]| -> Result<()> {
        std::fs::write(&tmp, data)?;
        let r = fs.write(path, &tmp);
        let _ = std::fs::remove_file(&tmp);
        r?;
        fs.script(&[format!("sif {path} mode 0100755"), format!("sif {path} uid 0"), format!("sif {path} gid 0")])?;
        if !fs.list(path.rsplit_once('/').map(|(d, _)| d).unwrap_or("/")).iter().any(|e| Some(e.name.as_str()) == path.rsplit('/').next()) {
            bail!("could not put {path} on the printer");
        }
        Ok(())
    };
    fs.mkdirs("/upper/etc/init.d")?;
    if !o.without.is_empty() {
        for n in &o.without {
            if n.is_empty() || !n.chars().all(|c| c.is_ascii_alphanumeric() || "_.-".contains(c)) {
                bail!("\"{n}\" is not the name of a start-up script (S99start_app, S55klipper_service ...)");
            }
        }
        // hidden as deleting them on the printer would: an overlay whiteout over each
        let mut script = vec!["cd /upper/etc/init.d".to_string()];
        script.extend(o.without.iter().map(|n| format!("mknod {n} c 0 0")));
        fs.script(&script)?;
        say(&format!("without the start-up scripts: {}", o.without.join(" ")));
    }
    if o.shell {
        let (uart, _) = board.shell().ok_or_else(|| anyhow!("this board has no spare UART for a shell"))?;
        put(&format!("/upper/etc/init.d/{SHELL_SCRIPT}"), SHELL_SERVICE.replace("ttyS5", &format!("ttyS{uart}")).as_bytes())?;
        say(&format!("shell: a start-up script on the printer runs a root shell on its spare UART (ttyS{uart})"));
    }
    if let Some(adbd) = &o.adb {
        let data = std::fs::read(adbd).with_context(|| format!("{}: the adb daemon to put on the printer was not found", adbd.display()))?;
        fs.mkdirs("/upper/usr/bin")?;
        put("/upper/usr/bin/nocry-adbd", &data)?;
        put(&format!("/upper/etc/init.d/{ADB_SCRIPT}"), crate::allwinner::with_tty(ADB_SERVICE, o.adb_uart, o.adb_keep).as_bytes())?;
        say(&format!("adb: a start-up script on the printer runs nocry-adbd on port 5555 of its network (Ethernet: at once; Wi-Fi: once joined){}", crate::allwinner::said_tty(o.adb_uart)));
    }
    Ok(())
}

/// The CFS-C line's start-up script for the adb daemon, in the initramfs's /etc/init.d (rcS runs
/// them in order before seed.sh): rootfs_data mounted read-only on /run/scribbler once its
/// device is there (mdev makes it at S10), then nocry-adbd from it, again when it ends; what it
/// says to /tmp/nocry-adbd.log, as `ADB_SERVICE`.
pub(crate) const INITRAMFS_ADB_SERVICE: &str = "#!/bin/sh
# scribbler: adb over the network for development (chosen when the printer was made). This
# firmware keeps its system in the kernel's initramfs: scribbler put this script there. The daemon
# (nocry-adbd, one's own build: no authentication, its shell /bin/sh) is on rootfs_data, which
# this firmware does not use, mounted read-only on /run/scribbler. The emulator forwards the
# printer's port 5555 to this computer on the printer's own network.
case \"$1\" in
start)
\tstart-stop-daemon -S -b -m -p /tmp/nocry-adbd.pid -a /bin/sh -- -c '
\t\texec </dev/null >/tmp/nocry-adbd.log 2>&1
\t\td=/run/scribbler; p=/dev/mmcblk0p9; n=0; mkdir -p $d
\t\tuntil grep -qs ^PARTNAME=rootfs_data$ /sys/class/block/mmcblk0p9/uevent && [ -b $p ] && mount -t ext4 -o ro $p $d; do
\t\t\tn=$((n + 1)); [ $n -lt 120 ] || { echo \"rootfs_data did not mount\"; exit 1; }; sleep 1
\t\tdone
\t\twhile :; do $d/nocry-adbd --tcp 0.0.0.0:5555; sleep 2; done'
\t;;
esac
exit 0
";

/// Their names there: after S10mdev, which makes the devices.
pub(crate) const INITRAMFS_ADB_SCRIPT: &str = "etc/init.d/S11nocry_adbd";
pub(crate) const INITRAMFS_SHELL_SCRIPT: &str = "etc/init.d/S11scribbler_shell";
/// Where the daemon is on rootfs_data.
pub(crate) const INITRAMFS_ADBD: &str = "/nocry-adbd";

/// The development services of the CFS-C line into a new image (see the top): the scripts into
/// the initramfs of the kernel slots, the daemon onto rootfs_data. The slot the boot loader
/// starts (partition ota: "ota:kernel2" is slot B, anything else A) must take them; the other is
/// rebuilt too when it holds a kernel of this kind. Nothing of the firmware's files in the
/// cache is touched: only the printer's own image.
pub fn initramfs_development(image: &Path, o: &Options, board: &Board, say: &dyn Fn(&str)) -> Result<()> {
    use std::io::{Read, Seek, SeekFrom, Write};
    if !o.without.is_empty() {
        bail!("without=: on this firmware the start-up scripts are in its read-only squashfs; none can be switched off");
    }
    let mut items = Vec::new();
    if o.shell {
        let (uart, _) = board.shell().ok_or_else(|| anyhow!("this board has no spare UART for a shell"))?;
        items.push(crate::kimage::Entry::file(INITRAMFS_SHELL_SCRIPT, 0o755, SHELL_SERVICE.replace("ttyS5", &format!("ttyS{uart}")).as_bytes()));
    }
    let adbd = match &o.adb {
        Some(a) => Some(std::fs::read(a).with_context(|| format!("{}: the adb daemon to put on the printer was not found", a.display()))?),
        None => None,
    };
    if adbd.is_some() {
        items.push(crate::kimage::Entry::file(INITRAMFS_ADB_SCRIPT, 0o755, crate::allwinner::with_tty(INITRAMFS_ADB_SERVICE, o.adb_uart, o.adb_keep).as_bytes()));
    }
    if items.is_empty() {
        return Ok(());
    }
    let mut f = std::fs::OpenOptions::new().read(true).write(true).open(image)?;
    // the slot the boot loader starts, as Creality's SPL and seed.sh read it
    let active = {
        let (at, _) = crate::disk::partition_range(image, "ota").ok_or_else(|| anyhow!("the image has no partition ota"))?;
        let mut b = [0u8; 32];
        f.seek(SeekFrom::Start(at))?;
        f.read_exact(&mut b)?;
        if b.windows(11).any(|w| w == b"ota:kernel2") { "kernel2" } else { "kernel" }
    };
    for slot in ["kernel", "kernel2"] {
        let (at, bytes) = crate::disk::partition_range(image, slot).ok_or_else(|| anyhow!("the image has no partition {slot}"))?;
        let mut d = vec![0u8; bytes as usize];
        f.seek(SeekFrom::Start(at))?;
        f.read_exact(&mut d)?;
        if slot != active && crate::kimage::open(&d).is_err() {
            continue; // an empty slot (a new image has only A) or another kind of kernel
        }
        let (new, r) = crate::kimage::rebuild(&d, &items).with_context(|| format!("the kernel in {slot} cannot take the development services"))?;
        f.seek(SeekFrom::Start(at))?;
        f.write_all(&new)?;
        say(&format!("{slot}: the kernel's initramfs rebuilt with {} start-up script{} ({} of {} bytes used)",
                     r.added, if r.added == 1 { "" } else { "s" }, r.new_xz, r.old_xz));
    }
    f.sync_all()?;
    if o.shell {
        say(&format!("shell: a start-up script in the initramfs runs a root shell on the spare UART (ttyS{})", board.shell().map(|s| s.0).unwrap_or(0)));
    }
    let Some(adbd) = adbd else { return Ok(()) };
    let part = board.overlay_partition();
    let (offset, bytes) = crate::disk::partition_range(image, part).ok_or_else(|| anyhow!("the image has no partition {part}"))?;
    {
        let mut sb = [0u8; 2];
        f.seek(SeekFrom::Start(offset + 1024 + 56))?;
        f.read_exact(&mut sb)?;
        if sb == [0x53, 0xef] {
            bail!("{part} of this image already holds a file system: the services go into a new image only");
        }
        crate::ext4::make(&mut f, offset, bytes, "")?;
        f.sync_all()?;
    }
    drop(f);
    let fs = crate::disk::Fs { image, offset };
    if !fs.usable() {
        bail!("the development services need debugfs (from e2fsprogs) to be put on the printer, and it was not found");
    }
    let tmp = std::env::temp_dir().join(format!("scribbler-ingenic-{}", std::process::id()));
    std::fs::write(&tmp, &adbd)?;
    let r = fs.write(INITRAMFS_ADBD, &tmp);
    let _ = std::fs::remove_file(&tmp);
    r?;
    fs.script(&[format!("sif {INITRAMFS_ADBD} mode 0100755"), format!("sif {INITRAMFS_ADBD} uid 0"), format!("sif {INITRAMFS_ADBD} gid 0")])?;
    if fs.read(INITRAMFS_ADBD) != adbd {
        bail!("could not put the adb daemon on {part}");
    }
    say(&format!("adb: nocry-adbd on {part} (ext4, mounted read-only by the printer), started by a script in the initramfs on port 5555 of the printer's network (Ethernet: at once; Wi-Fi: once joined){}", crate::allwinner::said_tty(o.adb_uart)));
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    fn elf(machine: u16, flags: u32) -> Vec<u8> {
        let mut h = vec![0u8; 64];
        h[..4].copy_from_slice(b"\x7fELF");
        h[4] = 1;
        h[5] = 1;
        h[18..20].copy_from_slice(&machine.to_le_bytes());
        h[36..40].copy_from_slice(&flags.to_le_bytes());
        h
    }

    #[test]
    fn the_daemon_must_suit_the_board() {
        let dir = std::env::temp_dir().join(format!("scribbler-adbd-check-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let f = dir.join("adbd");
        // nocry-adbd as tools/hi/build-adbd.sh --mips makes it: 0x70001405 (nan2008), and the ARM build
        std::fs::write(&f, elf(EM_MIPS, 0x7000_1405)).unwrap();
        assert!(check_adbd(&f, "mips").is_ok());
        assert!(check_adbd(&f, "arm").unwrap_err().to_string().contains("another processor"));
        std::fs::write(&f, elf(EM_MIPS, 0x7000_1005)).unwrap();
        assert!(check_adbd(&f, "mips").unwrap_err().to_string().contains("legacy NaN"));
        std::fs::write(&f, elf(EM_ARM, 0x0500_0400)).unwrap();
        assert!(check_adbd(&f, "arm").is_ok());
        assert!(check_adbd(&f, "mips").is_err());
        std::fs::write(&f, b"#!/bin/sh\n").unwrap();
        assert!(check_adbd(&f, "arm").unwrap_err().to_string().contains("not a 32-bit"));
        assert!(check_adbd(&dir.join("none"), "arm").unwrap_err().to_string().contains("not found"));
        let _ = std::fs::remove_dir_all(dir);
    }

    #[test]
    fn the_scripts_run_under_busybox_rcs() {
        // rcS runs /etc/init.d/S??* with "start", one after the other: ours must come back at once
        let initramfs = [(INITRAMFS_ADB_SCRIPT, INITRAMFS_ADB_SERVICE), (INITRAMFS_SHELL_SCRIPT, SHELL_SERVICE)];
        for (name, text) in [(ADB_SCRIPT, ADB_SERVICE), (SHELL_SCRIPT, SHELL_SERVICE)].into_iter().chain(initramfs) {
            // the CFS-C line's: in the initramfs's /etc/init.d, after S10mdev
            let name = name.strip_prefix("etc/init.d/").unwrap_or(name);
            assert!(name.len() > 3 && name.starts_with('S') && name[1..3].chars().all(|c| c.is_ascii_digit()) && !name.ends_with(".sh"));
            assert!(text.starts_with("#!/bin/sh\n") && text.contains("start)\n"));
            // in the background, but not with "&" (which would leave Ctrl+C ignored in the shells below)
            assert!(text.contains("\tstart-stop-daemon -S -b -m -p /tmp/") && !text.contains(" &\n") && !text.contains("done &"));
        }
        assert!(ADB_SERVICE.contains("/usr/bin/nocry-adbd --tcp 0.0.0.0:5555;"));
        assert!(SHELL_SERVICE.contains("getty -n -l /bin/sh -L 115200 ttyS5 vt100;"));
        assert!(INITRAMFS_ADB_SERVICE.contains("while :; do $d/nocry-adbd --tcp 0.0.0.0:5555; sleep 2; done'\n"));
        assert!(INITRAMFS_ADB_SERVICE.contains("mount -t ext4 -o ro $p $d") && format!("/run/scribbler{INITRAMFS_ADBD}") == "/run/scribbler/nocry-adbd");
        assert!(INITRAMFS_ADB_SCRIPT > "etc/init.d/S10mdev" && INITRAMFS_SHELL_SCRIPT > "etc/init.d/S10mdev");
    }

    /// A whole new image from a firmware, with the services: only where the firmware and
    /// debugfs are (SCRIBBLER_INGENIC_FIRMWARE=a .ingenic package; SCRIBBLER_INGENIC_ADBD=a MIPS nocry-adbd).
    #[test]
    #[ignore]
    fn services_in_a_new_image() {
        let (Ok(fw), Ok(adbd)) = (std::env::var("SCRIBBLER_INGENIC_FIRMWARE"), std::env::var("SCRIBBLER_INGENIC_ADBD")) else { return };
        let out = std::env::temp_dir().join(format!("scribbler-ingenic-test-{}.img", std::process::id()));
        crate::firmware::new_image(&out, Path::new(&fw), None, None, None, &|_| {}).unwrap();
        let board = Board::by_id("nebula").unwrap();
        let o = Options { shell: true, adb: Some(adbd.clone().into()), without: vec!["S99mdns".into()], ..Default::default() };
        development(&out, &o, &board, &|s| eprintln!("{s}")).unwrap();
        let fs = crate::disk::Fs::open(&out, "rootfs_data").unwrap();
        let names: Vec<String> = fs.list("/upper/etc/init.d").into_iter().map(|e| e.name).collect();
        assert!(names.contains(&ADB_SCRIPT.to_string()) && names.contains(&SHELL_SCRIPT.to_string()) && names.contains(&"S99mdns".to_string()));
        assert_eq!(fs.read("/upper/usr/bin/nocry-adbd"), std::fs::read(&adbd).unwrap());
        assert!(String::from_utf8_lossy(&fs.read(&format!("/upper/etc/init.d/{SHELL_SCRIPT}"))).contains("ttyS5 vt100"));
        // not twice
        assert!(development(&out, &o, &board, &|_| {}).is_err());
        let _ = std::fs::remove_file(out);
    }
}
