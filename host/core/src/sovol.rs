//! The Sovol SV08: a printer whose storage is the maker's own disk image as it is published -
//! an MBR disk with the SPL and the boot image (TF-A, U-Boot) before its first partition, a FAT
//! partition (/boot) and the ext4 system (`~/scribbler-work/src/sv08-board.md`). Nothing is built:
//! the image is copied and given the size of the board's 8 GB eMMC module (the system grows
//! its file system into the rest at its first start, as on a new module). The emulator's
//! machine starts from the image alone (qemu/hw/arm/h616.c reads SPL and boot image itself).
//!
//! What is put into the copy, and only there - each a thing of our own, named here:
//! - the screen (`SCREENS`): a printer with the knob LCD only has no HDMI screen, and Sovol's
//!   system then starts KlipperScreen and its X server anew every second for ever (seen in
//!   the emulator; expected of a real printer without the screen too). "knob" takes
//!   KlipperScreen's start link out, as `systemctl disable KlipperScreen` would; "stock",
//!   "touch" and "both" leave it as published (with the touch screen KlipperScreen draws it).
//! - the development shell (`shell=on` when the printer is made): a unit of our own that runs
//!   a root shell on the board's serial port ttyS3, which the device tree switches on and
//!   nothing uses. No login, no password file read or changed.
//!
//! And beside the image: a USB stick with `wifi.cfg` (`wifi_stick`), Sovol's documented way of
//! telling the printer its Wi-Fi network - here the emulator's own.

use crate::disk;
use anyhow::{bail, Context, Result};
use std::fs::File;
use std::io::{Read, Seek, SeekFrom, Write};
use std::path::Path;

/// The image kind of boards.json.
pub const KIND: &str = "sovol-disk";

/// The setting "screen": what is connected.
/// - "knob": the standard printer, the small LCD with a knob (drawn by the main controller
///   chip, not by Linux); KlipperScreen switched off in the printer's copy of the image.
/// - "stock": the same printer with the image untouched (KlipperScreen restarts for ever).
/// - "touch": Sovol's optional 5-inch HDMI touch screen (800 x 480, touch over USB) only, with
///   KlipperScreen on it; "both": the knob LCD and the touch screen together. A framebuffer
///   stands in for the HDMI display engine (qemu/hw/arm/h616.c, touch-screen=on).
pub const SCREENS: [&str; 4] = ["knob", "stock", "touch", "both"];

const WANTS: &str = "/etc/systemd/system/multi-user.target.wants";
const SHELL_UNIT: &str = "scribbler-shell.service";
const SHELL_UART: &str = "ttyS3";

/// The emulator's own Wi-Fi network with a password (qemu/hw/misc/scribbler_wifi_ap.c): Sovol's
/// script for the stick always gives a password, so the open one cannot be used.
pub const WIFI_SSID: &str = "scribbler";
pub const WIFI_PASSWORD: &str = "scribbler";

/// Whether the file is such a disk image: an MBR, and the SPL's mark at 8 KiB.
pub fn is_image(path: &Path) -> bool {
    let mut b = [0u8; 8192 + 16];
    File::open(path).and_then(|mut f| f.read_exact(&mut b)).is_ok() && b[510] == 0x55 && b[511] == 0xaa && &b[8196..8204] == b"eGON.BT0"
}

/// Gives the copy of the published image the size of the eMMC module, if it is smaller.
pub fn fit_module(image: &Path, bytes: u64) -> Result<()> {
    if !is_image(image) {
        bail!("{} is not a Sovol disk image (no partition table with the board's loader behind it)", image.display());
    }
    let f = std::fs::OpenOptions::new().write(true).open(image)?;
    if f.metadata()?.len() < bytes {
        f.set_len(bytes)?;
    }
    Ok(())
}

/// The system's file system in the image: its second partition.
pub fn root(image: &Path) -> Result<disk::Fs<'_>> {
    let offset = disk::mbr_partition(image, 2).context("the image has no second partition (its system)")?;
    Ok(disk::Fs { image, offset })
}

/// Whether a value of the setting "screen" can be had (before anything is touched).
pub fn check_screen(screen: &str) -> Result<()> {
    match screen {
        "knob" | "stock" | "touch" | "both" => Ok(()),
        _ => bail!("screen: one of {}", SCREENS.join(", ")),
    }
}

/// Whether the printer's settings connect the HDMI touch screen ("touch" or "both").
pub fn touch_screen(settings: &serde_json::Value) -> bool {
    matches!(settings["screen"].as_str(), Some("touch" | "both"))
}

/// Whether the printer's settings leave the knob LCD connected (all but "touch").
pub fn knob_screen(settings: &serde_json::Value) -> bool {
    settings["screen"].as_str() != Some("touch")
}

/// Applies the setting "screen" to the printer's copy of the image. The printer must be off.
pub fn set_screen(image: &Path, screen: &str) -> Result<()> {
    check_screen(screen)?;
    let link = format!("{WANTS}/KlipperScreen.service");
    let fs = root(image)?;
    match screen {
        "knob" => fs.script(&[format!("unlink {link}")]),
        // KlipperScreen's start link as published (touch, both: it is what draws the touch screen)
        "stock" | "touch" | "both" => {
            if !fs.list(WANTS).iter().any(|e| e.name == "KlipperScreen.service") {
                fs.script(&[format!("symlink {link} /etc/systemd/system/KlipperScreen.service")])?;
            }
            Ok(())
        }
        _ => unreachable!(),
    }
}

/// The development shell's unit, into the printer's copy of the image (see the top).
pub fn add_shell(image: &Path, scratch: &Path) -> Result<()> {
    let unit = format!(
        "# scribbler: a root shell for development on the board's spare serial port (not Sovol's)\n\
         [Unit]\nDescription=scribbler development shell on {SHELL_UART}\n\n\
         [Service]\nEnvironment=TERM=linux HOME=/root\nWorkingDirectory=/root\nExecStart=/bin/bash\n\
         StandardInput=tty\nStandardOutput=tty\nStandardError=tty\nTTYPath=/dev/{SHELL_UART}\nTTYReset=yes\n\
         Restart=always\nRestartSec=1\n\n[Install]\nWantedBy=multi-user.target\n");
    let tmp = scratch.join("shell-unit.tmp");
    std::fs::write(&tmp, unit)?;
    let fs = root(image)?;
    let r = fs.write(&format!("/etc/systemd/system/{SHELL_UNIT}"), &tmp)
        .and_then(|_| fs.script(&[format!("symlink {WANTS}/{SHELL_UNIT} /etc/systemd/system/{SHELL_UNIT}")]));
    let _ = std::fs::remove_file(tmp);
    r
}

const ADB_UNIT: &str = "scribbler-adbd.service";
/// Where the adb daemon goes in the system.
pub const ADBD: &str = "/usr/local/sbin/nocry-adbd";

/// The adb daemon (nocry-adbd, one's own build for 64-bit ARM: tools/hi/build-adbd.sh --aarch64)
/// and a unit of our own that runs it, into the printer's copy of the image: on the board's
/// spare serial port `uart` (ttyS3, in the shell's place: `adblink`) and on port 5555 of the
/// printer's network. No login, no password file read or changed; its shell is /bin/sh as root.
/// `keep`: the unit's shell holds the serial line open and starts the daemon again under it
/// (`allwinner::with_tty`); else systemd starts the daemon itself, as before.
pub fn add_adb(image: &Path, scratch: &Path, adbd: &Path, uart: Option<u32>, keep: bool) -> Result<()> {
    let unit = adb_unit(uart, keep);
    let tmp = scratch.join("adb-unit.tmp");
    std::fs::write(&tmp, unit)?;
    let fs = root(image)?;
    fs.mkdirs("/usr/local/sbin")?;
    let r = fs.write(ADBD, adbd)
        .and_then(|_| fs.script(&[format!("sif {ADBD} mode 0100755"), format!("sif {ADBD} uid 0"), format!("sif {ADBD} gid 0")]))
        .and_then(|_| fs.write(&format!("/etc/systemd/system/{ADB_UNIT}"), &tmp))
        .and_then(|_| fs.script(&[format!("symlink {WANTS}/{ADB_UNIT} /etc/systemd/system/{ADB_UNIT}")]));
    let _ = std::fs::remove_file(tmp);
    r?;
    if fs.read(ADBD) != std::fs::read(adbd)? || !fs.list(WANTS).iter().any(|e| e.name == ADB_UNIT) {
        bail!("could not put the adb daemon on the printer");
    }
    Ok(())
}

fn adb_unit(uart: Option<u32>, keep: bool) -> String {
    let daemon = format!("{ADBD} --tcp 0.0.0.0:5555{}", crate::ingenic::tty_option(uart));
    let start = match uart.filter(|_| keep) {
        Some(u) => format!("/bin/sh -c '{}while :; do {daemon}; sleep 1; done'", crate::allwinner::hold_line(u)),
        None => daemon,
    };
    format!(
        "# scribbler: adb for development (not Sovol's): nocry-adbd, no authentication\n\
         [Unit]\nDescription=scribbler development adb\n\n\
         [Service]\nEnvironment=HOME=/root\nWorkingDirectory=/root\nExecStart={start}\n\
         Restart=always\nRestartSec=2\n\n[Install]\nWantedBy=multi-user.target\n")
}

fn put16(b: &mut [u8], at: usize, v: u16) {
    b[at..at + 2].copy_from_slice(&v.to_le_bytes());
}

fn put32(b: &mut [u8], at: usize, v: u32) {
    b[at..at + 4].copy_from_slice(&v.to_le_bytes());
}

/// A USB stick as one FAT16 file system (no partition table, as many sticks are) holding the
/// given files in its root directory: names in capitals, 8.3. 32 MiB.
pub fn fat_stick(path: &Path, label: &str, files: &[(&str, &[u8])]) -> Result<()> {
    const SECTORS: u32 = 65536; // of 512 bytes
    const PER_CLUSTER: u32 = 4;
    const RESERVED: u32 = 1;
    const ROOT_ENTRIES: u32 = 512;
    const FAT_SECTORS: u32 = 64; // 16 384 entries of two bytes
    let root_at = RESERVED + 2 * FAT_SECTORS;
    let data_at = root_at + ROOT_ENTRIES * 32 / 512;
    let short = |name: &str| -> Result<[u8; 11]> {
        let (stem, ext) = name.rsplit_once('.').unwrap_or((name, ""));
        if stem.is_empty() || stem.len() > 8 || ext.len() > 3 || !name.is_ascii() {
            bail!("a file name for the stick must be short (8.3): {name}");
        }
        let mut n = [b' '; 11];
        n[..stem.len()].copy_from_slice(stem.to_ascii_uppercase().as_bytes());
        n[8..8 + ext.len()].copy_from_slice(ext.to_ascii_uppercase().as_bytes());
        Ok(n)
    };
    let mut boot = [0u8; 512];
    boot[..3].copy_from_slice(&[0xeb, 0x3c, 0x90]);
    boot[3..11].copy_from_slice(b"SCRIBBLR");
    put16(&mut boot, 11, 512);
    boot[13] = PER_CLUSTER as u8;
    put16(&mut boot, 14, RESERVED as u16);
    boot[16] = 2; // FATs
    put16(&mut boot, 17, ROOT_ENTRIES as u16);
    put16(&mut boot, 19, 0); // sectors, if they fitted 16 bits
    boot[21] = 0xf8;
    put16(&mut boot, 22, FAT_SECTORS as u16);
    put16(&mut boot, 24, 63);
    put16(&mut boot, 26, 255);
    put32(&mut boot, 32, SECTORS);
    boot[36] = 0x80;
    boot[38] = 0x29;
    put32(&mut boot, 39, 0x4e6f4372);
    let mut l = [b' '; 11];
    let lb = label.to_ascii_uppercase();
    l[..lb.len().min(11)].copy_from_slice(&lb.as_bytes()[..lb.len().min(11)]);
    boot[43..54].copy_from_slice(&l);
    boot[54..62].copy_from_slice(b"FAT16   ");
    boot[510] = 0x55;
    boot[511] = 0xaa;
    let mut fat = vec![0u8; (FAT_SECTORS * 512) as usize];
    put16(&mut fat, 0, 0xfff8);
    put16(&mut fat, 2, 0xffff);
    let mut dir = vec![0u8; (ROOT_ENTRIES * 32) as usize];
    dir[..11].copy_from_slice(&l);
    dir[11] = 0x08; // the volume's label
    let mut data: Vec<u8> = Vec::new();
    let mut cluster = 2u32;
    let cluster_bytes = (PER_CLUSTER * 512) as usize;
    for (i, (name, bytes)) in files.iter().enumerate() {
        let e = (i + 1) * 32;
        dir[e..e + 11].copy_from_slice(&short(name)?);
        dir[e + 11] = 0x20;
        put16(&mut dir, e + 24, 0x21); // 1980-01-01
        put32(&mut dir, e + 28, bytes.len() as u32);
        if bytes.is_empty() {
            continue;
        }
        put16(&mut dir, e + 26, cluster as u16);
        let n = bytes.len().div_ceil(cluster_bytes) as u32;
        for c in cluster..cluster + n {
            put16(&mut fat, c as usize * 2, if c + 1 == cluster + n { 0xffff } else { (c + 1) as u16 });
        }
        data.extend_from_slice(bytes);
        data.resize(data.len().div_ceil(cluster_bytes) * cluster_bytes, 0);
        cluster += n;
    }
    let mut f = File::create(path)?;
    disk::make_sparse(&f);
    f.set_len(SECTORS as u64 * 512)?;
    f.write_all(&boot)?;
    f.write_all(&fat)?;
    f.write_all(&fat)?;
    f.write_all(&dir)?;
    f.seek(SeekFrom::Start(data_at as u64 * 512))?;
    f.write_all(&data)?;
    Ok(())
}

/// The stick that tells the printer its Wi-Fi network: Sovol's `wifi.cfg`, two lines.
pub fn wifi_stick(path: &Path) -> Result<()> {
    let text = format!("ssid={WIFI_SSID}\r\npassword={WIFI_PASSWORD}\r\n");
    fat_stick(path, "SV08USB", &[("wifi.cfg", text.as_bytes())])
}

#[cfg(test)]
mod tests {
    #[test]
    fn the_adb_unit() {
        let plain = super::adb_unit(Some(3), false);
        assert!(plain.contains("\nExecStart=/usr/local/sbin/nocry-adbd --tcp 0.0.0.0:5555 --tty /dev/ttyS3\nRestart=always\n"), "{plain}");
        assert!(super::adb_unit(None, true).contains("\nExecStart=/usr/local/sbin/nocry-adbd --tcp 0.0.0.0:5555\n"));
        // the unit's shell holds the line; the daemon is started again under it
        let kept = super::adb_unit(Some(3), true);
        assert!(kept.contains("\nExecStart=/bin/sh -c 'while ! [ -c /dev/ttyS3 ]; do sleep 1; done; exec 3<>/dev/ttyS3; \
                               while :; do /usr/local/sbin/nocry-adbd --tcp 0.0.0.0:5555 --tty /dev/ttyS3; sleep 1; done'\n"), "{kept}");
    }

    use super::*;

    #[test]
    fn a_stick_with_one_file() {
        let dir = std::env::temp_dir().join(format!("scribbler-stick-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let path = dir.join("stick.img");
        wifi_stick(&path).unwrap();
        let b = std::fs::read(&path).unwrap();
        assert_eq!(b.len(), 32 << 20);
        assert_eq!(&b[54..59], b"FAT16");
        assert_eq!((b[510], b[511]), (0x55, 0xaa));
        // both tables alike, the file's one cluster ended
        let fat = 512;
        assert_eq!(&b[fat..fat + 6], &[0xf8, 0xff, 0xff, 0xff, 0xff, 0xff]);
        assert_eq!(&b[fat..fat + 64 * 512], &b[fat + 64 * 512..fat + 128 * 512]);
        // the root directory: the label, then WIFI.CFG at cluster 2 with its length
        let root = 512 * 129;
        assert_eq!(&b[root + 32..root + 43], b"WIFI    CFG");
        assert_eq!(u16::from_le_bytes([b[root + 58], b[root + 59]]), 2);
        let len = u32::from_le_bytes(b[root + 60..root + 64].try_into().unwrap()) as usize;
        let data = 512 * (129 + 32);
        assert_eq!(&b[data..data + len], format!("ssid={WIFI_SSID}\r\npassword={WIFI_PASSWORD}\r\n").as_bytes());
        // where a program that reads FAT is at hand, it must agree
        if let Ok(out) = std::process::Command::new("mdir").arg("-i").arg(&path).arg("::").output() {
            if out.status.success() {
                assert!(String::from_utf8_lossy(&out.stdout).to_lowercase().contains("wifi"), "{}", String::from_utf8_lossy(&out.stdout));
            }
        }
        let _ = std::fs::remove_dir_all(dir);
    }

    #[test]
    fn names_must_be_short() {
        let dir = std::env::temp_dir().join(format!("scribbler-stick2-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        assert!(fat_stick(&dir.join("s.img"), "X", &[("a-long-file-name.txt", b"x")]).is_err());
        let _ = std::fs::remove_dir_all(dir);
    }
}

/// The controller chips' firmware, which is not in the image: Sovol publishes one file for
/// both chips beside it (the model's "chip_firmware": its name's pattern). Looked for where
/// the image is - in its directory, the one above, and the directories beside its own - and
/// copied into the printer's `fw` directory, where it is found from then on.
pub fn chip_firmware(model: &serde_json::Value, fw: &Path) -> Result<()> {
    let Some(pattern) = model["chip_firmware"].as_str() else { return Ok(()) };
    if !crate::cfg::matching(fw, pattern).is_empty() {
        return Ok(());
    }
    let whence = model["chip_firmware_where"].as_str().unwrap_or("");
    let files: Vec<String> = model["firmware"]["files"].as_array().into_iter().flatten().filter_map(|f| f.as_str().map(str::to_string)).collect();
    let mut dirs: Vec<std::path::PathBuf> = crate::paths::firmware_dirs();
    if let Some(image) = crate::firmware::find(&files) {
        let own = image.parent().map(Path::to_path_buf).unwrap_or_default();
        if let Some(above) = own.parent() {
            dirs.insert(0, above.to_path_buf());
            let mut beside: Vec<std::path::PathBuf> = std::fs::read_dir(above).into_iter().flatten().flatten().map(|e| e.path()).filter(|p| p.is_dir() && *p != own).collect();
            beside.sort();
            dirs.extend(beside);
        }
        dirs.insert(0, own);
    }
    let Some(found) = dirs.iter().find_map(|d| crate::cfg::matching(d, pattern).pop()) else {
        bail!("the {}'s controller chips need their firmware, a file {pattern}, and it is not in the image: put it beside the image ({}). {whence}",
              model["name"].as_str().unwrap_or("printer"), dirs.first().map(|d| d.display().to_string()).unwrap_or_default());
    };
    std::fs::create_dir_all(fw)?;
    std::fs::copy(&found, fw.join(found.file_name().unwrap_or_default())).with_context(|| format!("copying {}", found.display()))?;
    Ok(())
}
