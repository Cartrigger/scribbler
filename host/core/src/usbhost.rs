//! This computer's own USB devices handed to a printer (`scribbler usb ID pc`, `plug pc:...`):
//! QEMU's usb-host, which takes the device over through libusb for as long as it is plugged
//! into the printer. Never by itself; given back when it is unplugged or the printer stops;
//! remembered for the next start only with "keep".
//!
//! What can be said of a device before anything is opened differs by system, and nothing here
//! opens, claims or resets a device - only the emulator does, when the user plugs one in:
//! - Linux: /sys says everything (class of each interface, the driver bound, the disks and
//!   network adapters behind it, what is mounted), and the device node's permission says
//!   whether this user can take it; without it the udev rule for that device is printed, and
//!   `usbaccess` can give it through the desktop's password dialog when the user asks.
//! - Windows: the emulator's own list of devices (`info usbhost`), and from the registry the
//!   driver Windows has on each: libusb can take a device only where that is WinUSB (put there
//!   with Zadig), which is said; a keyboard, a disk or a hub on Windows' own drivers cannot be
//!   taken by mistake.
//! - macOS: the emulator's list. macOS does not let go of storage, keyboards, mice and some
//!   cameras without root; plugging one in then fails in the emulator, and its words are shown.
//!
//! Refused unless forced ("--force"), where it can be told: keyboards and mice, hubs, a disk
//! with anything mounted (the mount points are named; the system's own disk named as that),
//! and network adapters that are up.
//!
//! Time: a real device answers in real time; a printer that runs slowed (the status bar's
//! "x slower") does not, so a device with tight timing (a camera's stream, a serial adapter at
//! speed) may be seen by the printer as too fast. Nothing here changes the slow-down.

use crate::machine::Machine;
use crate::qmp::ask;
use anyhow::{anyhow, bail, Result};
use serde_json::{json, Value};

const SLOTS: usize = 4;

#[derive(Clone, Debug, Default, PartialEq)]
pub struct Device {
    pub vendor: u16,
    pub product: u16,
    pub name: String,
    pub bus: u32,
    /// the port on that bus, through hubs: "8", "1.2"
    pub port: String,
    pub addr: u32,
    /// Mb/s, as the system says it
    pub speed: String,
    /// what it is, in words: "storage", "keyboard", "hub", "network adapter enp3s0" ...
    pub kinds: Vec<String>,
    /// None: this user can take it (as far as can be told without opening it)
    pub cannot: Option<String>,
    /// what to do about `cannot`, where something can be done (the udev rule, Zadig)
    pub remedy: Option<String>,
    /// why taking it would hurt this computer's session; plugged in only with --force
    pub refuse: Option<String>,
    /// Linux: the kernel's name of its place in /sys ("1-4.2")
    pub place: String,
}

impl Device {
    pub fn json(&self) -> Value {
        json!({"id": format!("{:04x}:{:04x}", self.vendor, self.product), "name": self.name, "bus": self.bus, "port": self.port,
               "at": format!("{}.{}", self.bus, self.port), "addr": self.addr, "speed": self.speed, "kinds": self.kinds,
               "cannot": self.cannot, "remedy": self.remedy, "refuse": self.refuse,
               // Linux: its node, and whether "Allow access" can give it (no permission, nothing refused)
               "node": if self.place.is_empty() { Value::Null } else { json!(format!("/dev/bus/usb/{:03}/{:03}", self.bus, self.addr)) },
               "allow": cfg!(target_os = "linux") && self.cannot.is_some() && self.refuse.is_none() && !self.place.is_empty()})
    }
}

/// Whether this user may open a device node for reading and writing (asked of the file system:
/// nothing is opened).
pub fn can_open(node: &std::path::Path) -> bool {
    #[cfg(unix)]
    {
        use std::os::unix::ffi::OsStrExt;
        std::ffi::CString::new(node.as_os_str().as_bytes()).map(|c| unsafe { libc::access(c.as_ptr(), libc::R_OK | libc::W_OK) } == 0).unwrap_or(false)
    }
    #[cfg(not(unix))]
    {
        let _ = node;
        false
    }
}

/// The udev rule that lets the people at this computer's seat use one device.
pub fn udev_rule(vendor: u16, product: u16) -> String {
    format!("SUBSYSTEM==\"usb\", ATTR{{idVendor}}==\"{vendor:04x}\", ATTR{{idProduct}}==\"{product:04x}\", MODE=\"0660\", TAG+=\"uaccess\"")
}

#[cfg_attr(not(target_os = "linux"), allow(dead_code))]
fn remedy_linux(vendor: u16, product: u16) -> String {
    format!("\"Allow access…\" in the printer window's USB page (or `scribbler usb ID allow pc:{vendor:04x}:{product:04x} [always]`) asks for the administrator's password and gives it to you; \
             or by hand, as root: put this line into /etc/udev/rules.d/70-scribbler-usb.rules, run `udevadm control --reload`, and plug the device in again:\n  {}", udev_rule(vendor, product))
}

/// What a device is and whether taking it would hurt, from what /sys says of it: `interfaces`
/// as (class, subclass, protocol, driver), the disks behind it with their mount points, its
/// network adapters with whether each is up.
pub fn judge(class: u8, interfaces: &[(u8, u8, u8, String)], disks: &[(String, Vec<String>)], nets: &[(String, bool)]) -> (Vec<String>, Option<String>) {
    let mut kinds = Vec::new();
    let mut refuse = None;
    if class == 9 || interfaces.iter().any(|i| i.0 == 9) {
        kinds.push("hub".to_string());
        refuse = Some("a hub: everything plugged into it would go with it".to_string());
    }
    for (c, _, p, _) in interfaces {
        let k = match (*c, *p) {
            (3, 1) => "keyboard",
            (3, 2) => "mouse",
            (3, _) => "input device",
            (8, _) => "storage",
            (0x0e, _) => "camera",
            (1, _) => "sound",
            (7, _) => "printer",
            (2, _) | (0x0a, _) => "serial or modem",
            (0xe0, _) => "wireless",
            (0x0b, _) => "card reader",
            _ => continue,
        };
        if !kinds.iter().any(|x| x == k) {
            kinds.push(k.to_string());
        }
    }
    if kinds.iter().any(|k| k == "keyboard" || k == "mouse") {
        refuse = Some("a keyboard or mouse of this computer: it would stop working here while the printer has it".to_string());
    }
    for (disk, mounts) in disks {
        if mounts.iter().any(|m| m == "/") {
            refuse = Some(format!("the disk this system runs from ({disk})"));
        } else if !mounts.is_empty() && refuse.is_none() {
            refuse = Some(format!("its disk {disk} is mounted at {}: unmount it first", mounts.join(", ")));
        }
    }
    for (name, up) in nets {
        kinds.push(format!("network adapter {name}"));
        if *up && refuse.is_none() {
            refuse = Some(format!("its network adapter {name} is in use (up): this computer would lose that connection"));
        }
    }
    (kinds, refuse)
}

#[cfg(target_os = "linux")]
pub fn devices() -> Result<Vec<Device>> {
    use std::path::Path;
    let read = |p: &Path| std::fs::read_to_string(p).map(|s| s.trim().to_string()).unwrap_or_default();
    let hex = |p: &Path| u32::from_str_radix(&read(p), 16).unwrap_or(0);
    let mounts = std::fs::read_to_string("/proc/mounts").unwrap_or_default();
    let mut out = Vec::new();
    for e in std::fs::read_dir("/sys/bus/usb/devices")?.flatten() {
        let name = e.file_name().to_string_lossy().to_string();
        // interfaces have a ':' in their names; "usbN" are the controllers' own root hubs
        if name.contains(':') || name.starts_with("usb") {
            continue;
        }
        let d = e.path();
        let (vendor, product) = (hex(&d.join("idVendor")) as u16, hex(&d.join("idProduct")) as u16);
        let (bus, addr): (u32, u32) = (read(&d.join("busnum")).parse().unwrap_or(0), read(&d.join("devnum")).parse().unwrap_or(0));
        let mut interfaces = Vec::new();
        let (mut disks, mut nets) = (Vec::new(), Vec::new());
        for i in std::fs::read_dir(&d).into_iter().flatten().flatten() {
            let iname = i.file_name().to_string_lossy().to_string();
            if !iname.starts_with(&format!("{name}:")) {
                continue;
            }
            let ip = i.path();
            let driver = std::fs::read_link(ip.join("driver")).ok().and_then(|l| l.file_name().map(|n| n.to_string_lossy().to_string())).unwrap_or_default();
            interfaces.push((hex(&ip.join("bInterfaceClass")) as u8, hex(&ip.join("bInterfaceSubClass")) as u8, hex(&ip.join("bInterfaceProtocol")) as u8, driver));
            for n in std::fs::read_dir(ip.join("net")).into_iter().flatten().flatten() {
                let n = n.file_name().to_string_lossy().to_string();
                let up = read(Path::new(&format!("/sys/class/net/{n}/operstate"))) == "up";
                nets.push((n, up));
            }
            // its disks: host*/target*/*/block/<disk>
            let mut stack = vec![(ip.clone(), 0)];
            while let Some((p, depth)) = stack.pop() {
                for c in std::fs::read_dir(&p).into_iter().flatten().flatten() {
                    let cn = c.file_name().to_string_lossy().to_string();
                    if cn == "block" {
                        for b in std::fs::read_dir(c.path()).into_iter().flatten().flatten() {
                            let disk = b.file_name().to_string_lossy().to_string();
                            let at: Vec<String> = mounts.lines().filter_map(|l| {
                                let mut w = l.split(' ');
                                let (dev, mp) = (w.next()?, w.next()?);
                                dev.strip_prefix("/dev/").filter(|x| x.starts_with(&disk)).map(|_| mp.replace("\\040", " "))
                            }).collect();
                            disks.push((disk, at));
                        }
                    } else if depth < 3 && (cn.starts_with("host") || cn.starts_with("target") || cn.chars().next().is_some_and(|ch| ch.is_ascii_digit())) && c.path().is_dir() && !c.file_type().map(|t| t.is_symlink()).unwrap_or(true) {
                        stack.push((c.path(), depth + 1));
                    }
                }
            }
        }
        let (kinds, refuse) = judge(hex(&d.join("bDeviceClass")) as u8, &interfaces, &disks, &nets);
        let node = format!("/dev/bus/usb/{bus:03}/{addr:03}");
        // (asked of the file system: nothing is opened)
        let ok = can_open(Path::new(&node));
        let (cannot, remedy) = if ok { (None, None) } else {
            (Some(format!("no permission on {node} (it belongs to root)")), Some(remedy_linux(vendor, product)))
        };
        let label = [read(&d.join("manufacturer")), read(&d.join("product"))].into_iter().filter(|s| !s.is_empty()).collect::<Vec<_>>().join(" ");
        out.push(Device { vendor, product, name: label, bus, port: read(&d.join("devpath")), addr, speed: read(&d.join("speed")), kinds, cannot, remedy, refuse, place: name });
    }
    out.sort_by(|a, b| (a.bus, &a.port).cmp(&(b.bus, &b.port)));
    Ok(out)
}

/// The emulator's own list (`info usbhost`): "  Bus 2, Addr 4, Port 8, Speed 5000 Mb/s" and
/// under it "    Class 00: USB device 154b:1006, USB 3.2.1 FD".
pub fn parse_info(text: &str) -> Vec<Device> {
    let mut out: Vec<Device> = Vec::new();
    let field = |l: &str, key: &str| -> Option<String> { l.split(", ").find_map(|p| p.trim().strip_prefix(key).map(|v| v.trim().to_string())) };
    for l in text.lines() {
        let t = l.trim();
        if t.starts_with("Bus ") {
            out.push(Device { bus: field(t, "Bus ").and_then(|v| v.parse().ok()).unwrap_or(0), addr: field(t, "Addr ").and_then(|v| v.parse().ok()).unwrap_or(0),
                              port: field(t, "Port ").unwrap_or_default(), speed: field(t, "Speed ").map(|s| s.trim_end_matches(" Mb/s").to_string()).unwrap_or_default(), ..Device::default() });
        } else if let (Some(d), Some(rest)) = (out.last_mut(), t.strip_prefix("Class ")) {
            let class = u8::from_str_radix(rest.get(..2).unwrap_or("0"), 16).unwrap_or(0);
            if let Some(ids) = rest.split("USB device ").nth(1) {
                let (id, name) = ids.split_once(", ").unwrap_or((ids, ""));
                if let Some((v, p)) = id.trim().split_once(':') {
                    d.vendor = u16::from_str_radix(v, 16).unwrap_or(0);
                    d.product = u16::from_str_radix(p, 16).unwrap_or(0);
                }
                d.name = name.trim().to_string();
            }
            if class == 9 {
                d.kinds.push("hub".into());
                d.refuse = Some("a hub: everything plugged into it would go with it".into());
            }
        }
    }
    out
}

/// What an emulator says of this computer's USB devices, asked of one started for the question.
#[cfg_attr(target_os = "linux", allow(dead_code))]
fn info_from_emulator() -> Result<String> {
    use std::io::Write;
    use std::process::{Command, Stdio};
    let exe = crate::paths::emulator("qemu-system-arm")?;
    let mut c = Command::new(exe).args(["-M", "none", "-display", "none", "-serial", "none", "-monitor", "stdio", "-S"])
        .stdin(Stdio::piped()).stdout(Stdio::piped()).stderr(Stdio::null()).spawn()?;
    if let Some(mut i) = c.stdin.take() {
        let _ = i.write_all(b"info usbhost\nquit\n");
    }
    let out = c.wait_with_output()?;
    let text = String::from_utf8_lossy(&out.stdout).to_string();
    if text.contains("unknown command") || text.contains("not supported") {
        bail!("the emulators here were built without libusb: this computer's USB devices cannot be given to a printer (packages up to 0.1.5; a source build: run build.sh --clean with libusb installed)");
    }
    Ok(text)
}

#[cfg(windows)]
fn windows_driver(vendor: u16, product: u16) -> Option<String> {
    let key = format!("HKLM\\SYSTEM\\CurrentControlSet\\Enum\\USB\\VID_{vendor:04X}&PID_{product:04X}");
    let out = std::process::Command::new("reg").args(["query", &key, "/s", "/v", "Service"]).output().ok()?;
    String::from_utf8_lossy(&out.stdout).lines().find_map(|l| l.trim().strip_prefix("Service").and_then(|r| r.split_whitespace().last().map(str::to_string)))
}

#[cfg(not(target_os = "linux"))]
pub fn devices() -> Result<Vec<Device>> {
    let mut all = parse_info(&info_from_emulator()?);
    for d in &mut all {
        #[cfg(windows)]
        {
            let service = windows_driver(d.vendor, d.product).unwrap_or_default();
            let s = service.to_lowercase();
            match s.as_str() {
                "winusb" | "libusbk" | "libusb0" => {}
                _ => {
                    let what = match s.as_str() {
                        "hidusb" => { d.kinds.push("input device".into()); "Windows' own keyboard/mouse driver (HidUsb)".to_string() }
                        "usbstor" | "uaspstor" => { d.kinds.push("storage".into()); format!("Windows' own disk driver ({service})") }
                        "usbhub" | "usbhub3" => { d.kinds.push("hub".into()); format!("Windows' hub driver ({service})") }
                        "" => "no driver that libusb can use".to_string(),
                        _ => format!("the driver {service}"),
                    };
                    d.cannot = Some(format!("Windows has {what} on it; the emulator can take a device only through the WinUSB driver"));
                    d.remedy = Some("put WinUSB on this one device with Zadig (https://zadig.akeo.ie): Windows' own driver then no longer has it - a keyboard, mouse or disk stops working in Windows - until you give it back in the Device Manager (Uninstall device, with its driver, then plug it in again)".to_string());
                    if matches!(s.as_str(), "hidusb" | "usbstor" | "uaspstor" | "usbhub" | "usbhub3") && d.refuse.is_none() {
                        d.refuse = Some(format!("in use by Windows ({service})"));
                    }
                }
            }
        }
        #[cfg(target_os = "macos")]
        {
            d.remedy = Some("macOS does not let go of storage, keyboards, mice and some cameras without root: plugging one of those in fails, and nothing here asks for root".to_string());
        }
    }
    Ok(all)
}

fn plugged(m: &Machine) -> Vec<Value> {
    m.meta["usb"]["pc"].as_array().cloned().unwrap_or_default()
}

fn save(m: &mut Machine, list: Vec<Value>) -> Result<()> {
    let mut fresh = Machine::open(&m.id)?;
    if !fresh.meta["usb"].is_object() {
        fresh.meta["usb"] = json!({});
    }
    fresh.meta["usb"]["pc"] = json!(list);
    fresh.save()?;
    m.meta = fresh.meta;
    Ok(())
}

fn in_emulator(m: &Machine) -> Option<Vec<String>> {
    let pad = m.endpoints().find("pad-qmp").filter(|_| m.running())?;
    Some(ask(&pad, "qom-list", json!({"path": "/machine/peripheral"})).ok()?.as_array()?.iter().filter_map(|x| x["name"].as_str().map(str::to_string)).collect())
}

/// Those that count now: in the running printer, or kept for the next start.
pub fn current(m: &Machine) -> Vec<Value> {
    let ids = in_emulator(m);
    plugged(m).into_iter().filter_map(|mut p| {
        let there = ids.as_ref().map(|i| i.contains(&p["slot"].as_str().unwrap_or("").to_string()));
        if there != Some(true) && p["keep"] != true {
            return None;
        }
        p["plugged"] = json!(there);
        Some(p)
    }).collect()
}

/// This computer's devices, each with whether it is in this printer, and what is plugged in.
pub fn list(m: &Machine) -> Value {
    let now = current(m);
    let (devices, error) = match devices() {
        Ok(d) => (d, Value::Null),
        Err(e) => (Vec::new(), json!(format!("{e:#}"))),
    };
    let devices: Vec<Value> = devices.iter().map(|d| {
        let mut v = d.json();
        if let Some(p) = now.iter().find(|p| p["bus"] == d.bus && p["port"] == d.port.as_str()) {
            v["slot"] = p["slot"].clone();
            v["keep"] = p["keep"].clone();
            v["plugged"] = p["plugged"].clone();
        }
        v
    }).collect();
    json!({"devices": devices, "plugged": now, "error": error, "allowed": crate::usbaccess::allowed()["devices"],
           "note": "A real device answers in real time; a printer that runs slowed does not, so devices with tight timing may misbehave while the status bar says \"x slower\"."})
}

pub(crate) fn find(all: &[Device], what: &str) -> Result<Device> {
    let what = what.strip_prefix("pc:").unwrap_or(what);
    let found: Vec<&Device> = if let Some((v, p)) = what.split_once(':') {
        let (v, p) = crate::usbaccess::vendor_product(&format!("{v}:{p}")).map_err(|_| anyhow!("VENDOR:PRODUCT in hexadecimal, like 154b:1006"))?;
        all.iter().filter(|d| d.vendor == v && d.product == p).collect()
    } else if let Some((b, p)) = what.split_once('.') {
        all.iter().filter(|d| d.bus.to_string() == b && d.port == p).collect()
    } else {
        bail!("which device? pc:VENDOR:PRODUCT (154b:1006) or pc:BUS.PORT (2.8), as `usb ID pc` lists them");
    };
    match found.len() {
        0 => bail!("this computer has no USB device {what} (usb ID pc lists them)"),
        1 => Ok(found[0].clone()),
        _ => bail!("{} devices are {what}: name one by its place, {}", found.len(), found.iter().map(|d| format!("pc:{}.{}", d.bus, d.port)).collect::<Vec<_>>().join(" or ")),
    }
}

fn device_arguments(m: &Machine, p: &Value) -> Result<Value> {
    let board = m.board()?;
    let Some(bus) = board.usb_stick() else { bail!("this printer's board ({}) has no USB socket in the emulator", board.name()) };
    Ok(json!({"driver": "usb-host", "hostbus": p["bus"], "hostport": p["port"], "id": p["slot"], "bus": bus}))
}

/// Gives a device of this computer to the printer: now, if it runs; `keep`: at every start too.
pub fn plug(m: &mut Machine, what: &str, keep: bool, force: bool, say: &dyn Fn(&str)) -> Result<Value> {
    let d = find(&devices()?, what)?;
    let shown = format!("{:04x}:{:04x} {} (bus {} port {})", d.vendor, d.product, d.name, d.bus, d.port);
    if let Some(why) = &d.refuse {
        if !force {
            bail!("{shown} is not plugged in: {why}. (--force plugs it in all the same)");
        }
        say(&format!("forced: {why}"));
    }
    if let Some(why) = &d.cannot {
        bail!("{shown} cannot be taken: {why}.{}", d.remedy.as_ref().map(|r| format!("\nTo allow it: {r}")).unwrap_or_default());
    }
    let now = current(m);
    if now.iter().any(|p| p["bus"] == d.bus && p["port"] == d.port.as_str()) {
        bail!("{shown} is plugged into this printer already");
    }
    for other in crate::machine::list() {
        if other.id != m.id && current(&other).iter().any(|p| p["bus"] == d.bus && p["port"] == d.port.as_str()) {
            bail!("{shown} is plugged into the printer \"{}\"", other.name());
        }
    }
    let slot = (1..=SLOTS).map(|n| format!("pc{n}")).find(|s| !now.iter().any(|p| p["slot"] == s.as_str())).ok_or_else(|| anyhow!("{SLOTS} devices are plugged in already"))?;
    let p = json!({"slot": slot, "id": format!("{:04x}:{:04x}", d.vendor, d.product), "name": d.name, "bus": d.bus, "port": d.port, "keep": keep});
    if m.running() {
        let pad = m.endpoints().find("pad-qmp").ok_or_else(|| anyhow!("the printer's emulator does not answer"))?;
        if let Err(e) = ask(&pad, "device_add", device_arguments(m, &p)?) {
            let text = format!("{e:#}");
            if text.contains("not a valid device model") {
                bail!("this printer's emulator was built without libusb: this computer's USB devices cannot be given to it");
            }
            bail!("the emulator could not take {shown}: {text}{}", d.remedy.as_ref().map(|r| format!("\n{r}")).unwrap_or_default());
        }
        say(&format!("{shown} is in the printer as {slot}; this computer does not have it until it is unplugged or the printer stops{}", if keep { " (kept: plugged in again at every start)" } else { "" }));
    } else if keep {
        say(&format!("{shown} is remembered as {slot}: given to the printer at every start"));
    } else {
        bail!("the printer is off: a device of this computer is plugged in while it runs, or with \"keep\" for every start");
    }
    let mut all = now;
    for x in &mut all {
        x.as_object_mut().map(|o| o.remove("plugged"));
    }
    all.push(p.clone());
    save(m, all)?;
    Ok(p)
}

/// Gives a device back to this computer.
pub fn unplug(m: &mut Machine, what: &str, say: &dyn Fn(&str)) -> Result<Value> {
    let now = current(m);
    let key = what.strip_prefix("pc:").unwrap_or(what);
    let found: Vec<&Value> = now.iter().filter(|p| p["slot"] == key || p["id"] == key || format!("{}.{}", p["bus"], p["port"].as_str().unwrap_or("")) == key).collect();
    let p = match found.len() {
        0 => bail!("no device of this computer \"{what}\" is plugged into this printer"),
        1 => found[0].clone(),
        _ => bail!("more than one is \"{what}\": name it by its slot (pc1 ...)"),
    };
    let slot = p["slot"].as_str().unwrap_or("").to_string();
    if let Some(pad) = m.endpoints().find("pad-qmp").filter(|_| p["plugged"] == true) {
        ask(&pad, "device_del", json!({"id": slot}))?;
        let until = std::time::Instant::now() + std::time::Duration::from_secs(15);
        while in_emulator(m).is_some_and(|i| i.contains(&slot)) {
            if std::time::Instant::now() > until {
                bail!("the emulator did not let the device go in 15 s");
            }
            std::thread::sleep(std::time::Duration::from_millis(100));
        }
    }
    say(&format!("{} {} is this computer's again", p["id"].as_str().unwrap_or(""), p["name"].as_str().unwrap_or("")));
    let rest: Vec<Value> = now.into_iter().filter(|x| x["slot"] != slot.as_str()).map(|mut x| { x.as_object_mut().map(|o| o.remove("plugged")); x }).collect();
    save(m, rest)?;
    Ok(p)
}

/// The kept devices as arguments for a start. One that is not there now is left out, said.
pub fn start(m: &Machine, say: &dyn Fn(&str)) -> Vec<String> {
    let kept: Vec<Value> = plugged(m).into_iter().filter(|p| p["keep"] == true).collect();
    if kept.is_empty() {
        return Vec::new();
    }
    let here = devices().unwrap_or_default();
    let Some(bus) = m.board().ok().and_then(|b| b.usb_stick().map(str::to_string)) else { return Vec::new() };
    let mut args = Vec::new();
    for p in kept {
        let (slot, port) = (p["slot"].as_str().unwrap_or(""), p["port"].as_str().unwrap_or(""));
        match here.iter().find(|d| p["bus"] == d.bus && d.port == port) {
            Some(d) if d.cannot.is_none() && format!("{:04x}:{:04x}", d.vendor, d.product) == p["id"].as_str().unwrap_or("") => {
                args.push("-device".to_string());
                args.push(format!("usb-host,hostbus={},hostport={port},id={slot},bus={bus}", d.bus));
            }
            _ => say(&format!("the kept USB device {} {} is not at bus {} port {port} now (or cannot be taken): not plugged in at this start", p["id"].as_str().unwrap_or(""), p["name"].as_str().unwrap_or(""), p["bus"])),
        }
    }
    args
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn refusals() {
        let i = |c: u8, p: u8| (c, 0u8, p, String::new());
        // a keyboard, a mouse behind one receiver
        let (kinds, refuse) = judge(0, &[i(3, 1), i(3, 2)], &[], &[]);
        assert_eq!(kinds, ["keyboard", "mouse"]);
        assert!(refuse.unwrap().contains("keyboard or mouse"));
        // a gamepad is an input device, not refused
        assert_eq!(judge(0, &[i(3, 0)], &[], &[]), (vec!["input device".to_string()], None));
        assert!(judge(9, &[i(9, 0)], &[], &[]).1.unwrap().contains("hub"));
        // sticks: free, mounted, the system's
        assert_eq!(judge(0, &[i(8, 0x50)], &[("sda".into(), vec![])], &[]), (vec!["storage".to_string()], None));
        assert_eq!(judge(0, &[i(8, 0x50)], &[("sdb".into(), vec!["/run/media/me/STICK".into(), "/mnt/x".into()])], &[]).1.unwrap(),
                   "its disk sdb is mounted at /run/media/me/STICK, /mnt/x: unmount it first");
        assert_eq!(judge(0, &[i(8, 0x50)], &[("sdc".into(), vec!["/boot".into(), "/".into()])], &[]).1.unwrap(), "the disk this system runs from (sdc)");
        // network adapters: up or not
        assert!(judge(0, &[i(0xff, 0)], &[], &[("enp0s20u1".into(), true)]).1.unwrap().contains("enp0s20u1 is in use"));
        assert_eq!(judge(0, &[i(0xff, 0)], &[], &[("wlan1".into(), false)]), (vec!["network adapter wlan1".to_string()], None));
        assert_eq!(udev_rule(0x154b, 0x1006), "SUBSYSTEM==\"usb\", ATTR{idVendor}==\"154b\", ATTR{idProduct}==\"1006\", MODE=\"0660\", TAG+=\"uaccess\"");
    }

    #[test]
    fn the_emulators_list() {
        let d = parse_info("  Bus 2, Addr 4, Port 8, Speed 5000 Mb/s\n    Class 00: USB device 154b:1006, USB 3.2.1 FD\n  Bus 1, Addr 2, Port 1.2, Speed 480 Mb/s\n    Class 09: USB device 05e3:0610, USB2.0 Hub\n");
        assert_eq!(d.len(), 2);
        assert_eq!((d[0].vendor, d[0].product, d[0].bus, d[0].port.as_str(), d[0].addr, d[0].speed.as_str(), d[0].name.as_str()), (0x154b, 0x1006, 2, "8", 4, "5000", "USB 3.2.1 FD"));
        assert!(d[1].refuse.is_some() && d[1].port == "1.2");
        let all = vec![d[0].clone(), d[1].clone()];
        assert_eq!(find(&all, "pc:154b:1006").unwrap().addr, 4);
        assert_eq!(find(&all, "pc:1.1.2").unwrap().product, 0x0610);
        assert!(find(&all, "pc:1234:5678").is_err() && find(&all, "stick").is_err());
    }
}
