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
//! The CFS-C firmware line of the K1C is different (its system lives in the kernel's initramfs
//! and starts nothing from a writable partition): its model says so ("no_development"); its
//! console has a root shell of Creality's anyway.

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
const EF_MIPS_NAN2008: u32 = 0x400;

/// Whether `file` is a program for `arch` ("arm", "mips"): its ELF header, and for MIPS the
/// NaN-2008 flag (the X2000E kernels refuse a legacy-NaN program).
pub fn check_adbd(file: &Path, arch: &str) -> Result<()> {
    let mut head = [0u8; 52];
    let n = {
        use std::io::Read;
        let mut f = std::fs::File::open(file).with_context(|| format!("{}: the adb daemon to put on the printer was not found", file.display()))?;
        f.read(&mut head)?
    };
    let build = if arch == "mips" { "tools/hi/build-adbd.sh --mips" } else { "tools/hi/build-adbd.sh" };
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
        put(&format!("/upper/etc/init.d/{ADB_SCRIPT}"), ADB_SERVICE.as_bytes())?;
        say("adb: a start-up script on the printer runs nocry-adbd on port 5555 of its network (Ethernet: at once; Wi-Fi: once joined)");
    }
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
        for (name, text) in [(ADB_SCRIPT, ADB_SERVICE), (SHELL_SCRIPT, SHELL_SERVICE)] {
            assert!(name.len() > 3 && name.starts_with('S') && name[1..3].chars().all(|c| c.is_ascii_digit()) && !name.ends_with(".sh"));
            assert!(text.starts_with("#!/bin/sh\n") && text.contains("start)\n"));
            // in the background, but not with "&" (which would leave Ctrl+C ignored in the shells below)
            assert!(text.contains("\tstart-stop-daemon -S -b -m -p /tmp/") && !text.contains(" &\n") && !text.contains("done &"));
        }
        assert!(ADB_SERVICE.contains("/usr/bin/nocry-adbd --tcp 0.0.0.0:5555;"));
        assert!(SHELL_SERVICE.contains("getty -n -l /bin/sh -L 115200 ttyS5 vt100;"));
    }

    /// A whole new image from a firmware, with the services: only where the firmware and
    /// debugfs are (SCRIBBLER_INGENIC_FIRMWARE=a .ingenic package; SCRIBBLER_INGENIC_ADBD=a MIPS nocry-adbd).
    #[test]
    #[ignore]
    fn services_in_a_new_image() {
        let (Ok(fw), Ok(adbd)) = (crate::paths::env("SCRIBBLER_INGENIC_FIRMWARE", "NOCRY_INGENIC_FIRMWARE").ok_or(()), crate::paths::env("SCRIBBLER_INGENIC_ADBD", "NOCRY_INGENIC_ADBD").ok_or(())) else { return };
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
