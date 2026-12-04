//! "Allow access…" (Linux): a device of this computer that belongs to root is given to this
//! user, so that it can be plugged into a printer - through the desktop's own password dialog
//! (polkit's pkexec: KDE's, GNOME's ...), never a shell.
//!
//! - **This time**: an ACL for this user on the one device node, until the device is unplugged
//!   (the node goes away with it): `setfacl -m u:UID:rw /dev/bus/usb/BBB/DDD`.
//! - **Always for this device**: a udev rule for its vendor:product with TAG+="uaccess" (the
//!   person at the seat may use it), appended to /etc/udev/rules.d/70-scribbler-usb.rules under a
//!   marker line of ours (`tee -a`, nothing else in the file is touched), then `udevadm control
//!   --reload` and `udevadm trigger` for that one device, so that no unplugging is needed.
//!   **Forget** rewrites the file without our two lines for that device (other lines as they
//!   were); a device already plugged in keeps its permission until it is unplugged.
//!
//! Each command is its own `pkexec PROGRAM ARGS...`: no .policy file needs to be installed (an
//! AppImage cannot install one), so polkit's general action "org.freedesktop.policykit.exec"
//! asks, once per command ("Authentication is required to run a program as another user", the
//! command line in its details). "Always" is three commands, so up to three questions.
//!
//! Safety - nothing that a user or a device controls reaches a command run as root:
//! - argument vectors only, no shell; the programs by their full path in the system's own
//!   folders (never from PATH);
//! - the device node is built here from numbers (bus 1-999, address 1-127) and checked
//!   immediately before to be a character device of the USB major (189) under /dev/bus/usb,
//!   no link; the device at that place in /sys must still have that bus, address, vendor and
//!   product;
//! - vendor and product are numbers (where they come as text: exactly four hex digits); the
//!   rule's text is made from those numbers only - never the device's name or manufacturer,
//!   which the device itself says; the place ("1-4.2") only digits, one '-' and dots;
//! - the user id is the process's own (getuid), not the environment's;
//! - keyboards and mice, hubs, the system's disk (and what else `usbhost::judge` refuses) are
//!   refused before anything is asked.
//! Where there is no pkexec, or no password dialog (a bare window manager, a container), the
//! commands to run by hand are said. A password dialog closed is: nothing changed.

use crate::usbhost::{self, Device};
use anyhow::{anyhow, bail, Result};
use serde_json::{json, Value};
use std::path::{Path, PathBuf};

/// Where "Always" writes its rules.
pub const RULES: &str = "/etc/udev/rules.d/70-scribbler-usb.rules";
/// For tests only: a program run in place of pkexec (a stub that records what it was given).
pub const ELEVATE_FOR_TESTS: &str = "SCRIBBLER_ELEVATE_FOR_TESTS";
/// Where the programs run as root are looked for (never PATH).
const SYSTEM_DIRS: [&str; 4] = ["/usr/bin", "/bin", "/usr/sbin", "/sbin"];
/// Linux's major number of USB device nodes (/dev/bus/usb/BBB/DDD).
pub const USB_MAJOR: u64 = 189;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Mode {
    /// until it is unplugged
    Once,
    /// a udev rule for its vendor:product
    Always,
}

impl Mode {
    pub fn parse(word: &str) -> Result<Mode> {
        match word {
            "once" | "" => Ok(Mode::Once),
            "always" => Ok(Mode::Always),
            other => bail!("\"once\" or \"always\", not \"{other}\""),
        }
    }
}

/// A device to be allowed, every part checked.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Target {
    pub vendor: u16,
    pub product: u16,
    pub bus: u32,
    pub addr: u32,
    /// the kernel's name of its place: "1-4.2"
    pub place: String,
}

impl Target {
    pub fn new(vendor: u16, product: u16, bus: u32, addr: u32, place: &str) -> Result<Target> {
        if !(1..=999).contains(&bus) || !(1..=127).contains(&addr) {
            bail!("bus {bus}, address {addr}: not a USB device's numbers");
        }
        if !place_ok(place) || place.split('-').next() != Some(bus.to_string().as_str()) {
            bail!("\"{}\" is not the place of a device on bus {bus}", place.escape_debug());
        }
        Ok(Target { vendor, product, bus, addr, place: place.to_string() })
    }

    pub fn of(d: &Device) -> Result<Target> {
        Target::new(d.vendor, d.product, d.bus, d.addr, &d.place)
    }

    /// Its device node, built from the numbers.
    pub fn node(&self) -> PathBuf {
        PathBuf::from(format!("/dev/bus/usb/{:03}/{:03}", self.bus, self.addr))
    }

    pub fn id(&self) -> String {
        format!("{:04x}:{:04x}", self.vendor, self.product)
    }
}

/// Exactly four hexadecimal digits.
pub fn hex4(text: &str) -> Result<u16> {
    if text.len() == 4 && text.bytes().all(|b| b.is_ascii_hexdigit()) {
        Ok(u16::from_str_radix(text, 16)?)
    } else {
        bail!("\"{}\": a vendor or product number is four hexadecimal digits (154b)", text.escape_debug())
    }
}

/// "154b:1006" - and nothing else.
pub fn vendor_product(text: &str) -> Result<(u16, u16)> {
    let (v, p) = text.split_once(':').ok_or_else(|| anyhow!("VENDOR:PRODUCT, like 154b:1006"))?;
    Ok((hex4(v)?, hex4(p)?))
}

/// The kernel's name of a device's place: the bus, '-', the ports through hubs ("1-4.4.1").
pub fn place_ok(text: &str) -> bool {
    let number = |s: &str| !s.is_empty() && s.len() <= 3 && s.bytes().all(|b| b.is_ascii_digit());
    match text.split_once('-') {
        Some((bus, ports)) => text.len() <= 32 && number(bus) && ports.split('.').all(number),
        None => false,
    }
}

/// The line above each rule of ours: what "Forget" looks for.
pub fn marker(vendor: u16, product: u16) -> String {
    format!("# added by scribbler (Allow access, always) for {vendor:04x}:{product:04x}")
}

pub fn rule(vendor: u16, product: u16) -> String {
    usbhost::udev_rule(vendor, product)
}

/// The devices a rules file allows through us: our marker line followed by its rule, both
/// exactly as written here.
pub fn ours(text: &str) -> Vec<(u16, u16)> {
    let lines: Vec<&str> = text.lines().collect();
    let mut out = Vec::new();
    for w in lines.windows(2) {
        let Some(id) = w[0].strip_prefix("# added by scribbler (Allow access, always) for ") else { continue };
        if let Ok((v, p)) = vendor_product(id) {
            if w[0] == marker(v, p) && w[1] == rule(v, p) && !out.contains(&(v, p)) {
                out.push((v, p));
            }
        }
    }
    out
}

/// The file without our two lines for that device; every other line as it was.
pub fn without(text: &str, vendor: u16, product: u16) -> String {
    let (m, r) = (marker(vendor, product), rule(vendor, product));
    let lines: Vec<&str> = text.lines().collect();
    let mut out: Vec<&str> = Vec::new();
    let mut i = 0;
    while i < lines.len() {
        if lines[i] == m && lines.get(i + 1) == Some(&r.as_str()) {
            i += 2;
            continue;
        }
        out.push(lines[i]);
        i += 1;
    }
    if out.is_empty() { String::new() } else { out.join("\n") + "\n" }
}

/// What `tee -a` is given: our marker and the rule, each on a line of its own.
pub fn addition(now: &str, vendor: u16, product: u16) -> String {
    let lead = if !now.is_empty() && !now.ends_with('\n') { "\n" } else { "" };
    format!("{lead}{}\n{}\n", marker(vendor, product), rule(vendor, product))
}

/// One command run as root: its argument vector (the program by its full path) and what it is
/// given on its standard input.
#[derive(Clone, Debug, PartialEq)]
pub struct Step {
    pub argv: Vec<String>,
    pub stdin: Option<String>,
}

fn quoted(a: &str) -> String {
    if !a.is_empty() && a.bytes().all(|b| b.is_ascii_alphanumeric() || b"/:.,_=+-@%".contains(&b)) {
        a.to_string()
    } else {
        format!("'{}'", a.replace('\'', "'\\''"))
    }
}

impl Step {
    /// For a person to read or type (with sudo); never run as it is.
    pub fn shown(&self) -> String {
        let cmd = self.argv.iter().map(|a| quoted(a)).collect::<Vec<_>>().join(" ");
        match &self.stdin {
            Some(input) if !input.trim().is_empty() => format!("printf '%s\\n' {} | sudo {cmd}", input.lines().filter(|l| !l.is_empty()).map(quoted).collect::<Vec<_>>().join(" ")),
            Some(_) => format!("printf '' | sudo {cmd}"),
            None => format!("sudo {cmd}"),
        }
    }
}

/// A program of the system's own, by its full path.
pub fn system_program(name: &str) -> Option<String> {
    SYSTEM_DIRS.iter().map(|d| Path::new(d).join(name)).find(|p| p.is_file()).map(|p| p.display().to_string())
}

type Finder<'a> = &'a dyn Fn(&str) -> Option<String>;

fn need(find: Finder, name: &str) -> Result<String> {
    find(name).ok_or_else(|| anyhow!("{name} is not on this computer (looked in {})", SYSTEM_DIRS.join(", ")))
}

/// "This time": an ACL for this user on the device node.
pub fn plan_once(t: &Target, uid: u32, find: Finder) -> Result<Vec<Step>> {
    Ok(vec![Step { argv: vec![need(find, "setfacl")?, "-m".into(), format!("u:{uid}:rw"), t.node().display().to_string()], stdin: None }])
}

/// "Always": the rule (unless ours is there already), the rules read again, the device's rules run again.
pub fn plan_always(t: &Target, rules_now: &str, find: Finder) -> Result<Vec<Step>> {
    let udevadm = need(find, "udevadm")?;
    let mut steps = Vec::new();
    if !ours(rules_now).contains(&(t.vendor, t.product)) {
        steps.push(Step { argv: vec![need(find, "tee")?, "-a".into(), RULES.into()], stdin: Some(addition(rules_now, t.vendor, t.product)) });
    }
    steps.push(Step { argv: vec![udevadm.clone(), "control".into(), "--reload".into()], stdin: None });
    steps.push(Step { argv: vec![udevadm, "trigger".into(), "--action=change".into(), "--subsystem-match=usb".into(), format!("--sysname-match={}", t.place)], stdin: None });
    Ok(steps)
}

/// "Forget": the file written anew without our lines for that device.
pub fn plan_forget(vendor: u16, product: u16, rules_now: &str, find: Finder) -> Result<Vec<Step>> {
    if !ours(rules_now).contains(&(vendor, product)) {
        bail!("{vendor:04x}:{product:04x} was not allowed always by scribbler (no rule of ours for it in {RULES})");
    }
    Ok(vec![Step { argv: vec![need(find, "tee")?, RULES.into()], stdin: Some(without(rules_now, vendor, product)) }])
}

/// Linux's major number of a device number.
#[cfg(unix)]
fn major(dev: u64) -> u64 {
    ((dev >> 8) & 0xfff) | ((dev >> 32) & !0xfff)
}

/// The device node, immediately before a command is run on it: under /dev/bus/usb, no link,
/// a character device of the USB major.
#[cfg(unix)]
pub fn check_node(node: &Path) -> Result<()> {
    use std::os::unix::fs::{FileTypeExt, MetadataExt};
    let text = node.to_str().unwrap_or("");
    let rest = text.strip_prefix("/dev/bus/usb/").ok_or_else(|| anyhow!("{}: not under /dev/bus/usb", node.display()))?;
    let parts: Vec<&str> = rest.split('/').collect();
    if parts.len() != 2 || !parts.iter().all(|p| p.len() == 3 && p.bytes().all(|b| b.is_ascii_digit())) {
        bail!("{}: not a USB device node's name", node.display());
    }
    let md = std::fs::symlink_metadata(node).map_err(|e| anyhow!("{}: {e} (unplugged?)", node.display()))?;
    if md.file_type().is_symlink() || !md.file_type().is_char_device() {
        bail!("{}: not a character device", node.display());
    }
    if major(md.rdev()) != USB_MAJOR {
        bail!("{}: not a USB device (major {})", node.display(), major(md.rdev()));
    }
    if node.canonicalize().ok().as_deref() != Some(node) {
        bail!("{}: goes through a link", node.display());
    }
    Ok(())
}

#[cfg(not(unix))]
pub fn check_node(node: &Path) -> Result<()> {
    bail!("{}: there are no USB device nodes on this system", node.display())
}

/// The device at that place is still the one meant: same bus, address, vendor and product.
pub fn check_same(t: &Target, sys: &Path) -> Result<()> {
    let d = sys.join(&t.place);
    let read = |k: &str| std::fs::read_to_string(d.join(k)).map(|s| s.trim().to_string()).unwrap_or_default();
    let now = (read("busnum").parse::<u32>().ok(), read("devnum").parse::<u32>().ok(), hex4(&read("idVendor")).ok(), hex4(&read("idProduct")).ok());
    if now != (Some(t.bus), Some(t.addr), Some(t.vendor), Some(t.product)) {
        bail!("the device at {} is no longer {} at bus {} address {} (unplugged or replaced): nothing was done", t.place, t.id(), t.bus, t.addr);
    }
    Ok(())
}

/// How the commands went.
#[derive(Clone, Debug, PartialEq)]
pub enum Outcome {
    /// all ran
    Done,
    /// the password dialog was closed at the command `at` (those before it ran)
    Cancelled { at: usize },
    /// polkit gave no permission: no password dialog could be shown, or this user may not
    /// become root (pkexec cannot tell which): what it said
    Refused { at: usize, said: String },
    /// the command itself failed
    Failed { at: usize, said: String },
}

/// Runs the commands through `elevate` (pkexec), one after the other, until one does not end well.
/// `internal_agent`: false from the window (pkexec must not ask on a terminal nobody looks at).
pub fn run(steps: &[Step], elevate: &str, internal_agent: bool) -> Outcome {
    use std::io::Write;
    use std::process::{Command, Stdio};
    for (at, s) in steps.iter().enumerate() {
        let mut c = Command::new(elevate);
        if !internal_agent {
            c.arg("--disable-internal-agent");
        }
        c.args(&s.argv).stdin(if s.stdin.is_some() { Stdio::piped() } else { Stdio::null() }).stdout(Stdio::null()).stderr(Stdio::piped());
        let mut child = match c.spawn() {
            Ok(c) => c,
            Err(e) => return Outcome::Failed { at, said: format!("{elevate}: {e}") },
        };
        if let (Some(input), Some(mut pipe)) = (&s.stdin, child.stdin.take()) {
            let _ = pipe.write_all(input.as_bytes());
        }
        let out = match child.wait_with_output() {
            Ok(o) => o,
            Err(e) => return Outcome::Failed { at, said: format!("{elevate}: {e}") },
        };
        let said = String::from_utf8_lossy(&out.stderr).trim().to_string();
        match out.status.code() {
            Some(0) => {}
            // pkexec: 126 - the dialog was dismissed; 127 - not authorized (or no agent)
            Some(126) => return Outcome::Cancelled { at },
            Some(127) => return Outcome::Refused { at, said },
            code => return Outcome::Failed { at, said: if said.is_empty() { format!("ended with {code:?}") } else { said } },
        }
    }
    Outcome::Done
}

/// The program that asks for the password: pkexec (or the tests' stub).
fn elevator() -> Option<String> {
    if let Ok(p) = std::env::var(ELEVATE_FOR_TESTS) {
        if !p.is_empty() {
            return Some(p);
        }
    }
    system_program("pkexec")
}

/// What is needed on this system for the devices that cannot be taken, where nothing here can do it.
pub fn platform_note() -> &'static str {
    if cfg!(windows) {
        "Windows gives a device to the emulator only with the WinUSB driver on it: put it on that one device with Zadig (https://zadig.akeo.ie). Nothing here changes drivers or asks for an administrator."
    } else if cfg!(target_os = "macos") {
        "macOS does not let go of storage, keyboards, mice and some cameras unless the emulator runs as root, and nothing here asks for that; other devices (serial adapters, most devices of their maker's own class) need nothing."
    } else {
        "Allow access is for Linux."
    }
}

fn shown_device(d: &Device) -> String {
    format!("{:04x}:{:04x} (bus {} port {})", d.vendor, d.product, d.bus, d.port)
}

fn uid() -> u32 {
    #[cfg(unix)]
    {
        unsafe { libc::getuid() }
    }
    #[cfg(not(unix))]
    {
        0
    }
}

fn rules_now() -> String {
    std::fs::read_to_string(RULES).unwrap_or_default()
}

/// The device and what would be run for it: for the window's dialog, and for doing it.
fn prepare(what: &str, mode: Mode) -> Result<(Device, Target, Vec<Step>)> {
    if !cfg!(target_os = "linux") {
        bail!("{}", platform_note());
    }
    let d = usbhost::find(&usbhost::devices()?, what)?;
    if let Some(why) = &d.refuse {
        bail!("{} is not offered: {why}. Nothing was asked.", shown_device(&d));
    }
    let t = Target::of(&d)?;
    let steps = match mode {
        Mode::Once => plan_once(&t, uid(), &system_program)?,
        Mode::Always => plan_always(&t, &rules_now(), &system_program)?,
    };
    Ok((d, t, steps))
}

fn summary(mode: Mode, t: &Target, uid: u32) -> String {
    match mode {
        Mode::Once => format!("you (user {uid}) may use {} until it is unplugged", t.node().display()),
        Mode::Always => format!("the people at this computer may use {} whenever it is plugged in (a rule in {RULES})", t.id()),
    }
}

/// What polkit's password dialog says for `pkexec PROGRAM` without a .policy of its own (the
/// action org.freedesktop.policykit.exec); its details show the command line.
pub const DIALOG: &str = "Authentication is required to run a program as another user";

/// What "Allow access" would do for a device, without doing it: {"device", "node", "can"
/// (false: this user has access already), "commands" (as a person would type them, with
/// sudo), "run" (as run, through pkexec), "input" (what tee is given), "asks" (how many times
/// the password may be asked), "dialog" (what the password dialog says), "elevate" (pkexec's
/// path; null: none), "what"}.
pub fn preview(what: &str, mode: Mode) -> Result<Value> {
    let (d, t, steps) = prepare(what, mode)?;
    Ok(json!({"device": shown_device(&d), "node": t.node().display().to_string(), "can": d.cannot.is_some(),
              "commands": steps.iter().map(Step::shown).collect::<Vec<_>>(), "asks": steps.len(),
              // as they are run: each through pkexec; what the first is given to write, if anything
              "run": steps.iter().map(|s| format!("pkexec {}", s.argv.join(" "))).collect::<Vec<_>>(),
              "input": steps.iter().find_map(|s| s.stdin.clone()),
              "dialog": DIALOG, "elevate": elevator(), "what": summary(mode, &t, uid())}))
}

fn outcome_json(o: &Outcome, steps: &[Step], by_hand: &[String], elevate: &str) -> Value {
    let ran: Vec<String> = steps.iter().map(Step::shown).collect();
    // (what is left to do by hand: from the command that was not done on)
    let left = |at: usize| by_hand.get(at..).unwrap_or(&[]).to_vec();
    match o {
        Outcome::Done => json!({"outcome": "done", "ran": ran}),
        Outcome::Cancelled { at } => json!({"outcome": "cancelled", "ran": ran[..*at],
            "said": if *at == 0 { "The password dialog was closed: nothing was changed.".to_string() }
                    else { format!("The password dialog was closed at the command {} of {}: the ones before it were run, the rest not.", at + 1, steps.len()) }}),
        Outcome::Refused { at, said } => json!({"outcome": "refused", "ran": ran[..*at], "by_hand": left(*at),
            "said": format!("Nothing {}was changed: {elevate} got no permission - no password dialog could be shown (no polkit agent runs in this session: a bare window manager, a container), or this user may not become root.{} As root, by hand:",
                            if *at == 0 { "" } else { "more " },
                            if said.is_empty() { String::new() } else { format!(" It said: \"{}\".", said.lines().map(str::trim).filter(|l| !l.is_empty()).collect::<Vec<_>>().join(" ")) })}),
        Outcome::Failed { at, said } => json!({"outcome": "failed", "ran": ran[..*at], "by_hand": left(*at),
            "said": format!("{} failed: {said}", steps[*at].argv.join(" "))}),
    }
}

/// Waits a moment until this user can open the node (udev applies a rule in its own time).
fn wait_access(node: &Path) -> bool {
    let until = std::time::Instant::now() + std::time::Duration::from_secs(3);
    loop {
        if usbhost::can_open(node) {
            return true;
        }
        if std::time::Instant::now() > until {
            return false;
        }
        std::thread::sleep(std::time::Duration::from_millis(150));
    }
}

/// "Allow access": the device (pc:VENDOR:PRODUCT or pc:BUS.PORT) given to this user, once or
/// always, through the password dialog. Refusals before anything is asked are errors; how the
/// asking went is in the answer: {"outcome": "done"|"cancelled"|"refused"|"failed", "said",
/// "access" (whether this user can use it now), "ran", "by_hand"}.
pub fn allow(what: &str, mode: Mode, internal_agent: bool, say: &dyn Fn(&str)) -> Result<Value> {
    let (d, t, steps) = prepare(what, mode)?;
    let node = t.node();
    if d.cannot.is_none() {
        say(&format!("{}: you can use it already ({} is open to you): nothing to do", shown_device(&d), node.display()));
        return Ok(json!({"outcome": "done", "access": true, "ran": [], "already": true}));
    }
    let by_hand: Vec<String> = steps.iter().map(Step::shown).collect();
    let Some(elevate) = elevator() else {
        bail!("there is no pkexec on this computer (polkit), so the password cannot be asked here. As root, by hand:\n  {}", by_hand.join("\n  "));
    };
    // immediately before: the node is what it is meant to be, and still that device
    check_node(&node)?;
    check_same(&t, Path::new("/sys/bus/usb/devices"))?;
    say(&format!("asking for the administrator's password ({} command{} as root)...", steps.len(), if steps.len() == 1 { "" } else { "s" }));
    let o = run(&steps, &elevate, internal_agent);
    let mut r = outcome_json(&o, &steps, &by_hand, &elevate);
    let access = if o == Outcome::Done { wait_access(&node) } else { usbhost::can_open(&node) };
    r["access"] = json!(access);
    let line = match (&o, access) {
        (Outcome::Done, true) => format!("{}: {}", t.id(), summary(mode, &t, uid())),
        (Outcome::Done, false) => format!("{}: the commands ran, but {} is not open to you yet{}", t.id(), node.display(),
                                          if mode == Mode::Always { " - unplug the device and plug it in again" } else { "" }),
        _ => r["said"].as_str().unwrap_or("").to_string(),
    };
    say(&line);
    r["said"] = json!(line);
    Ok(r)
}

/// The devices "Always" has allowed: {"file", "devices": ["154b:1006", ...]}.
pub fn allowed() -> Value {
    let list: Vec<String> = if cfg!(target_os = "linux") { ours(&rules_now()).iter().map(|(v, p)| format!("{v:04x}:{p:04x}")).collect() } else { Vec::new() };
    json!({"file": RULES, "devices": list})
}

/// "Forget": our rule for VENDOR:PRODUCT taken out of the file.
pub fn forget(vp: &str, internal_agent: bool, say: &dyn Fn(&str)) -> Result<Value> {
    if !cfg!(target_os = "linux") {
        bail!("{}", platform_note());
    }
    let (v, p) = vendor_product(vp.strip_prefix("pc:").unwrap_or(vp))?;
    let now = rules_now();
    let steps = plan_forget(v, p, &now, &system_program)?;
    let by_hand = vec![format!("remove these two lines from {RULES}:\n    {}\n    {}", marker(v, p), rule(v, p))];
    let Some(elevate) = elevator() else {
        bail!("there is no pkexec on this computer (polkit), so the password cannot be asked here. As root, by hand: {}", by_hand[0]);
    };
    say("asking for the administrator's password (1 command as root)...");
    let o = run(&steps, &elevate, internal_agent);
    let mut r = outcome_json(&o, &steps, &by_hand, &elevate);
    if o == Outcome::Done {
        let line = format!("{v:04x}:{p:04x} is no longer allowed always; a device of it that is plugged in now keeps its permission until it is unplugged");
        say(&line);
        r["said"] = json!(line);
    } else {
        say(r["said"].as_str().unwrap_or(""));
    }
    Ok(r)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn found(name: &str) -> Option<String> {
        Some(format!("/usr/bin/{name}"))
    }

    #[test]
    fn numbers_and_places() {
        assert_eq!(hex4("154b").unwrap(), 0x154b);
        assert_eq!(hex4("ABCD").unwrap(), 0xabcd);
        for bad in ["154", "154b0", "15 4b", "x54b", "+54b", "-54b", "154b\n", "1;sh", "$(id)", "", "１５４ｂ"] {
            assert!(hex4(bad).is_err(), "{bad:?}");
        }
        assert_eq!(vendor_product("154b:1006").unwrap(), (0x154b, 0x1006));
        for bad in ["154b:1006:1", "154b;1006", "154b:1006 ", "154b:10`6", "0x154b:1006"] {
            assert!(vendor_product(bad).is_err(), "{bad:?}");
        }
        for good in ["1-4", "1-4.4.1", "12-1.2.3.4"] {
            assert!(place_ok(good), "{good}");
        }
        for bad in ["usb1", "1-", "-4", "1-4.", "1-4..1", "1-4;id", "1-4 2", "1-$(id)", "1-4\n", "../1-4", "1-4/..", "1-*", "1-[4]", "1-4:1.0"] {
            assert!(!place_ok(bad), "{bad:?}");
        }
        assert!(Target::new(0x154b, 0x1006, 2, 7, "2-1.4").is_ok());
        assert!(Target::new(0x154b, 0x1006, 0, 7, "0-1").is_err());
        assert!(Target::new(0x154b, 0x1006, 2, 128, "2-1").is_err());
        assert!(Target::new(0x154b, 0x1006, 2, 0, "2-1").is_err());
        // the place must be on its own bus
        assert!(Target::new(0x154b, 0x1006, 2, 7, "3-1").is_err());
        assert_eq!(Target::new(0x154b, 0x1006, 2, 7, "2-1").unwrap().node(), PathBuf::from("/dev/bus/usb/002/007"));
    }

    #[test]
    fn the_rules_file() {
        assert_eq!(marker(0x154b, 0x1006), "# added by scribbler (Allow access, always) for 154b:1006");
        assert_eq!(rule(0x154b, 0x1006), "SUBSYSTEM==\"usb\", ATTR{idVendor}==\"154b\", ATTR{idProduct}==\"1006\", MODE=\"0660\", TAG+=\"uaccess\"");
        let mine = addition("", 0x154b, 0x1006);
        assert_eq!(mine, format!("{}\n{}\n", marker(0x154b, 0x1006), rule(0x154b, 0x1006)));
        // a file without its last newline: ours goes on a line of its own
        let others = "# my own\nSUBSYSTEM==\"usb\", ATTR{idVendor}==\"1234\", MODE=\"0666\"";
        let both = format!("{others}{}", addition(others, 0x154b, 0x1006));
        assert!(both.starts_with(&format!("{others}\n# added by scribbler")));
        assert_eq!(ours(&both), vec![(0x154b, 0x1006)]);
        let three = format!("{both}{}", addition(&both, 0x0b05, 0x18f3));
        assert_eq!(ours(&three), vec![(0x154b, 0x1006), (0x0b05, 0x18f3)]);
        // forgetting takes our two lines and nothing else
        let left = without(&three, 0x154b, 0x1006);
        assert_eq!(ours(&left), vec![(0x0b05, 0x18f3)]);
        assert!(left.starts_with(&format!("{others}\n")));
        assert_eq!(without(&without(&three, 0x154b, 0x1006), 0x0b05, 0x18f3), format!("{others}\n"));
        // a rule someone wrote by hand (the same rule without our marker) is not ours, and stays
        let by_hand = format!("{}\n", rule(0x154b, 0x1006));
        assert!(ours(&by_hand).is_empty());
        assert_eq!(without(&by_hand, 0x154b, 0x1006), by_hand);
        // a marker whose rule was changed is not ours either
        let changed = format!("{}\n{}\n", marker(0x154b, 0x1006), rule(0x154b, 0x1006).replace("0660", "0666"));
        assert!(ours(&changed).is_empty());
        assert!(plan_forget(0x154b, 0x1006, &changed, &found).is_err());
    }

    #[test]
    fn the_commands() {
        let t = Target::new(0x154b, 0x1006, 2, 7, "2-1.4").unwrap();
        let once = plan_once(&t, 1000, &found).unwrap();
        assert_eq!(once, vec![Step { argv: vec!["/usr/bin/setfacl".into(), "-m".into(), "u:1000:rw".into(), "/dev/bus/usb/002/007".into()], stdin: None }]);
        assert_eq!(once[0].shown(), "sudo /usr/bin/setfacl -m u:1000:rw /dev/bus/usb/002/007");
        let always = plan_always(&t, "", &found).unwrap();
        assert_eq!(always.len(), 3);
        assert_eq!(always[0].argv, ["/usr/bin/tee", "-a", RULES]);
        assert_eq!(always[0].stdin.as_deref(), Some(addition("", 0x154b, 0x1006).as_str()));
        assert_eq!(always[1].argv, ["/usr/bin/udevadm", "control", "--reload"]);
        assert_eq!(always[2].argv, ["/usr/bin/udevadm", "trigger", "--action=change", "--subsystem-match=usb", "--sysname-match=2-1.4"]);
        assert!(always[0].shown().starts_with("printf '%s\\n' '# added by scribbler (Allow access, always) for 154b:1006' 'SUBSYSTEM==\"usb\""));
        assert!(always[0].shown().ends_with("| sudo /usr/bin/tee -a /etc/udev/rules.d/70-scribbler-usb.rules"));
        // allowed already: the rule is not written twice
        assert_eq!(plan_always(&t, &addition("", 0x154b, 0x1006), &found).unwrap().len(), 2);
        // a program that is not there: said, nothing run
        assert!(plan_once(&t, 1000, &|_| None).is_err());
        let f = plan_forget(0x154b, 0x1006, &format!("# x\n{}", addition("# x\n", 0x154b, 0x1006)), &found).unwrap();
        assert_eq!(f[0].argv, ["/usr/bin/tee", RULES]);
        assert_eq!(f[0].stdin.as_deref(), Some("# x\n"));
    }

    // A device that names itself with a shell's characters: its name reaches no command.
    #[test]
    fn a_device_that_names_itself_badly() {
        let evil = Device { vendor: 0x154b, product: 0x1006, name: "$(touch /tmp/x); `id` | rm -rf / \"'\n".into(), bus: 2, port: "1.4".into(), addr: 7,
                            place: "2-1.4".into(), ..Device::default() };
        let t = Target::of(&evil).unwrap();
        for steps in [plan_once(&t, 1000, &found).unwrap(), plan_always(&t, "", &found).unwrap()] {
            for s in steps {
                for a in s.argv.iter().chain(s.stdin.iter()) {
                    assert!(!a.contains('$') && !a.contains('`') && !a.contains('\'') && !a.contains(';') && !a.contains('|'), "{a:?}");
                }
            }
        }
        // ... nor its place, where the kernel's name would be odd
        assert!(Target::of(&Device { place: "2-1.4;id".into(), ..evil.clone() }).is_err());
        assert!(Target::of(&Device { place: "2-1.4\n--action=remove".into(), ..evil.clone() }).is_err());
        // a device asked for by words that are not numbers
        let all = vec![evil.clone()];
        for bad in ["pc:154b;id:1006", "pc:154b:$(id)", "pc:2.1.4;id", "pc:`id`"] {
            assert!(usbhost::find(&all, bad).is_err(), "{bad}");
        }
    }

    #[cfg(unix)]
    #[test]
    fn device_nodes() {
        // outside /dev/bus/usb, a name that is not numbers, a file that is no device
        for bad in ["/tmp/002/007", "/dev/bus/usb/../../tmp/x", "/dev/bus/usb/002/007/..", "/dev/bus/usb/2/7", "/dev/bus/usb/002/00a", "/dev/null"] {
            assert!(check_node(Path::new(bad)).is_err(), "{bad}");
        }
        // a character device that is not USB's (/dev/null: major 1) - built as if it were a USB node's name is not possible, so the check of its kind:
        assert_eq!(major(libc_makedev(1, 3)), 1);
        assert_eq!(major(libc_makedev(189, 135)), USB_MAJOR);
        // a link where the node should be: refused (a temporary tree that looks like /dev/bus/usb would not be under it - the prefix is fixed)
        let d = std::env::temp_dir().join(format!("scribbler-access-{}", std::process::id()));
        std::fs::create_dir_all(&d).unwrap();
        let f = d.join("007");
        std::fs::write(&f, "x").unwrap();
        assert!(check_node(&f).is_err());
        let _ = std::fs::remove_dir_all(&d);
        // a real one, where there is one (the first bus's root hub: only looked at)
        let hub = Path::new("/dev/bus/usb/001/001");
        if hub.exists() {
            assert!(check_node(hub).is_ok());
        }
    }

    #[cfg(unix)]
    fn libc_makedev(major: u64, minor: u64) -> u64 {
        ((major & 0xfffff000) << 32) | ((major & 0xfff) << 8) | ((minor & 0xffffff00) << 12) | (minor & 0xff)
    }

    #[test]
    fn the_device_is_still_the_one() {
        let sys = std::env::temp_dir().join(format!("scribbler-sys-{}", std::process::id()));
        let d = sys.join("2-1.4");
        std::fs::create_dir_all(&d).unwrap();
        for (k, v) in [("busnum", "2\n"), ("devnum", "7\n"), ("idVendor", "154b\n"), ("idProduct", "1006\n")] {
            std::fs::write(d.join(k), v).unwrap();
        }
        let t = Target::new(0x154b, 0x1006, 2, 7, "2-1.4").unwrap();
        assert!(check_same(&t, &sys).is_ok());
        // another device came to that place meanwhile
        std::fs::write(d.join("devnum"), "9\n").unwrap();
        assert!(check_same(&t, &sys).is_err());
        std::fs::write(d.join("devnum"), "7\n").unwrap();
        std::fs::write(d.join("idProduct"), "1007\n").unwrap();
        assert!(check_same(&t, &sys).is_err());
        let _ = std::fs::remove_dir_all(&sys);
    }

    // The way through pkexec, with a stub in its place: what it is given, and how its ends are read.
    #[cfg(unix)]
    #[test]
    fn through_a_stub() {
        use std::os::unix::fs::PermissionsExt;
        let d = std::env::temp_dir().join(format!("scribbler-stub-{}", std::process::id()));
        std::fs::create_dir_all(&d).unwrap();
        let log = d.join("log");
        let stub = d.join("pkexec");
        // (records its arguments one a line and its input, then ends as told by the file "code")
        std::fs::write(&stub, format!("#!/bin/sh\nfor a in \"$@\"; do printf '%s\\n' \"$a\" >> '{0}'; done\necho -- >> '{0}'\ncat >> '{0}.in'\nc=$(cat '{1}' 2>/dev/null || echo 0)\n[ \"$c\" = 127 ] && echo 'Error executing command as another user: Not authorized' >&2\n[ \"$c\" = 1 ] && echo 'setfacl: no such file' >&2\nexit $c\n",
                                      log.display(), d.join("code").display())).unwrap();
        std::fs::set_permissions(&stub, std::fs::Permissions::from_mode(0o755)).unwrap();
        let t = Target::new(0x154b, 0x1006, 2, 7, "2-1.4").unwrap();
        let steps = plan_always(&t, "", &found).unwrap();
        let elevate = stub.display().to_string();
        assert_eq!(run(&steps, &elevate, false), Outcome::Done);
        let said = std::fs::read_to_string(&log).unwrap();
        assert_eq!(said, "--disable-internal-agent\n/usr/bin/tee\n-a\n/etc/udev/rules.d/70-scribbler-usb.rules\n--\n\
                          --disable-internal-agent\n/usr/bin/udevadm\ncontrol\n--reload\n--\n\
                          --disable-internal-agent\n/usr/bin/udevadm\ntrigger\n--action=change\n--subsystem-match=usb\n--sysname-match=2-1.4\n--\n");
        assert_eq!(std::fs::read_to_string(d.join("log.in")).unwrap(), addition("", 0x154b, 0x1006));
        // the dialog closed: 126, nothing more is run
        std::fs::remove_file(&log).unwrap();
        std::fs::write(d.join("code"), "126").unwrap();
        assert_eq!(run(&steps, &elevate, true), Outcome::Cancelled { at: 0 });
        assert_eq!(std::fs::read_to_string(&log).unwrap().matches("--\n").count(), 1);
        let j = outcome_json(&Outcome::Cancelled { at: 0 }, &steps, &[], &elevate);
        assert_eq!(j["said"], "The password dialog was closed: nothing was changed.");
        // no agent / not authorized: 127, with what pkexec said and the commands by hand
        std::fs::write(d.join("code"), "127").unwrap();
        let o = run(&steps, &elevate, false);
        assert_eq!(o, Outcome::Refused { at: 0, said: "Error executing command as another user: Not authorized".into() });
        let j = outcome_json(&o, &steps, &steps.iter().map(Step::shown).collect::<Vec<_>>(), &elevate);
        assert!(j["said"].as_str().unwrap().contains("no polkit agent"));
        assert_eq!(j["by_hand"][2], "sudo /usr/bin/udevadm trigger --action=change --subsystem-match=usb --sysname-match=2-1.4");
        // the command failed
        std::fs::write(d.join("code"), "1").unwrap();
        assert_eq!(run(&plan_once(&t, 1000, &found).unwrap(), &elevate, false), Outcome::Failed { at: 0, said: "setfacl: no such file".into() });
        // no such program
        assert!(matches!(run(&steps, "/nonexistent/pkexec", false), Outcome::Failed { at: 0, .. }));
        let _ = std::fs::remove_dir_all(&d);
    }
}
