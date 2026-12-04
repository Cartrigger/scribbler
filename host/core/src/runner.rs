//! Keeps a started printer together: one emulator for the SoC's board and one for each
//! microcontroller, all on the same simulated machine, joined by their serial lines.
//!
//! This is what `scribbler run <printer>` does, in a process of its own, so that a printer goes
//! on running when the window that started it is closed. In the run directory it leaves:
//! printer.json (the description in use), console.log (the board's serial console), for each
//! chip <name>.err and tap-<name>.log (what passed between Klipper and the chip), motion.log
//! (where the axes were, as counted from the step pulses), and the emulators' sockets
//! (`qmp::Endpoints`).

use crate::board::Board;
use crate::machine::Machine;
use crate::qmp::{Endpoint, Endpoints, Qmp, Stream};
use anyhow::{anyhow, bail, Context, Result};
use serde_json::Value;
use std::ffi::OsString;
use std::fs::File;
use std::io::{BufRead, BufReader, Read, Write};
use std::path::Path;
use std::process::{Child, Command, Stdio};
use std::sync::atomic::{AtomicBool, Ordering};
use std::time::{Duration, Instant};

static STOP: AtomicBool = AtomicBool::new(false);

#[cfg(unix)]
fn catch_signals() {
    extern "C" fn on_signal(_: libc::c_int) {
        STOP.store(true, Ordering::SeqCst);
    }
    unsafe {
        libc::signal(libc::SIGTERM, on_signal as usize);
        libc::signal(libc::SIGINT, on_signal as usize);
        libc::signal(libc::SIGHUP, on_signal as usize);
    }
}

#[cfg(not(unix))]
fn catch_signals() {}

#[derive(Clone)]
pub struct Chip {
    pub n: usize,
    pub name: String,
    pub firmware: String,
    /// which of the SoC's UARTs it is on (`NO_UART`: on none)
    pub uart: u32,
    /// its line to the board is its own USB port (the SV08's chips, /dev/ttyACM<n> to Klipper)
    pub usb: bool,
    /// it runs another chip's firmware, having none of its own: under this file name
    pub stand_in_as: Option<String>,
}

pub const NO_UART: u32 = u32::MAX;

/// Klipper's name for a chip on USB: the kernel's own (ttyACM<n>) or udev's by the chip's number.
fn usb_serial(serial: &str) -> bool {
    serial.strip_prefix("/dev/ttyACM").is_some_and(|n| n.parse::<u32>().is_ok()) || serial.starts_with("/dev/serial/by-id/usb-")
        // ... or by the port it is plugged into (the Snapmaker U1's tool heads)
        || (serial.starts_with("/dev/serial/by-path/") && serial.contains("-usb-"))
}

pub fn chips(desc: &Value) -> Result<Vec<Chip>> {
    let mut out = Vec::new();
    for (n, m) in desc["mcus"].as_array().into_iter().flatten().enumerate() {
        let name = m["name"].as_str().unwrap_or("mcu").to_string();
        let Some(firmware) = m["firmware"].as_str() else { bail!("chip \"{name}\": no firmware") };
        let serial = m["serial"].as_str().unwrap_or("");
        let usb = usb_serial(serial);
        let Some(uart) = serial.strip_prefix("/dev/ttyS").and_then(|u| u.parse().ok()).or(usb.then_some(NO_UART)) else {
            bail!("chip \"{name}\": neither on one of the SoC's UARTs nor on USB ({serial})");
        };
        let stand_in_as = m["stand_in"]["as"].as_str().filter(|n| !n.is_empty() && !n.contains(['/', '\\'])).map(str::to_string);
        out.push(Chip { n, name, firmware: firmware.to_string(), uart, usb, stand_in_as });
    }
    // (a printer whose controllers are not emulated yet runs its board alone: `Machine::prepare`)
    if out.is_empty() && desc["controllers"] != "absent" {
        bail!("the printer's description names no microcontroller");
    }
    Ok(out)
}

/// The SoC's own RISC-V core where the description has one ("core": Klipper's "mcu" on the
/// SPARKX i8's own board, `cfg::own_core`), as a chip on one of the SoC's UARTs; `n` is the
/// number after the other chips' (the chips' simulator does not know it yet).
pub fn core(desc: &Value, n: usize) -> Option<Chip> {
    let c = desc.get("core")?;
    let uart = c["serial"].as_str()?.strip_prefix("/dev/ttyS")?.parse().ok()?;
    Some(Chip { n, name: c["name"].as_str()?.to_string(), firmware: c["firmware"].as_str()?.to_string(), uart, usb: false, stand_in_as: None })
}

/// The machine option and character device by which the board's emulator holds and releases
/// the RISC-V core: its id there, and the endpoint's name (`core_args` serves it).
const CORE_CONTROL: &str = "rvctl";

fn core_control_end(c: &Chip) -> String {
    format!("{}-ctl", c.name)
}

/// The command line of the RISC-V core's emulator (qemu-system-riscv64 -M t113-c906): held at
/// the start (-S) until the board releases it on the control line; its UART2 on the chip's
/// socket as a GD32 chip's serial line is; its time counted as the chips' is.
pub fn core_args(c: &Chip, kernel: &Path, ends: &mut Endpoints) -> Vec<OsString> {
    let mut a: Vec<OsString> = Vec::new();
    let mut add = |s: &str| a.push(s.into());
    for s in ["-display", "none", "-icount", "shift=3,sleep=on,align=on", "-M", "t113-c906,control=ctl", "-S", "-kernel"] {
        add(s);
    }
    a.push(kernel.into());
    let mut add = |s: &str| a.push(s.into());
    add("-chardev");
    add(&ends.get(&core_control_end(c)).qemu_chardev_server("ctl"));
    add("-serial");
    add(&ends.get(&c.name).qemu_server());
    add("-monitor");
    add(&ends.get(&format!("{}-mon", c.name)).qemu_server());
    add("-qmp");
    add(&ends.get(&format!("{}-qmp", c.name)).qemu_server());
    a
}

/// The lifeline: an emulator's standard input is a pipe whose other end this program holds
/// (in the `Child`, for as long as that lives - nothing is ever written to it), and
/// SCRIBBLER_LIFELINE=1 tells the emulator to end when that pipe closes. However `scribbler run`
/// goes - an exit, a crash, a kill - its emulators go with it.
fn lifeline(c: &mut Command) {
    c.stdin(Stdio::piped()).env("SCRIBBLER_LIFELINE", "1");
}

pub(crate) fn emulator(name: &str, run: &Path) -> Result<Command> {
    let mut c = Command::new(crate::paths::emulator(name)?);
    c.current_dir(run);
    // what the printer's buzzers do goes into sound-<pid>.log there (`sound`)
    c.env("SCRIBBLER_SOUND", "1");
    lifeline(&mut c);
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        c.creation_flags(0x0800_0000); // no console window
    }
    Ok(c)
}

/// Sits on the serial line between Klipper and a chip and writes down what passes: each line
/// seconds, '>' (to the chip) or '<', the bytes in hex.
fn tap(listen: Endpoint, chip: Endpoint, log: std::path::PathBuf) -> Result<()> {
    let l = listen.listen()?;
    let t0 = Instant::now();
    let unix = std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map(|d| d.as_secs_f64()).unwrap_or(0.0);
    let _ = std::fs::write(format!("{}.t0", log.display()), format!("{unix:.6}\n")); // when the log's clock started
    // The log is written by a thread of its own, from a queue: a write to a file can take a
    // tenth of a second now and then (the file system's own business), and a line that waited
    // for it here held back the bytes behind it - seen on the SV08, whose two chips must pass
    // each other's word within 25 ms while homing: one chip's line stood for 100 ms.
    let (lines, written) = std::sync::mpsc::channel::<String>();
    std::thread::spawn(move || {
        let Ok(f) = File::create(&log) else { return };
        let mut f = std::io::BufWriter::new(f);
        while let Ok(line) = written.recv() {
            let _ = f.write_all(line.as_bytes());
            while let Ok(line) = written.try_recv() {
                let _ = f.write_all(line.as_bytes());
            }
            let _ = f.flush();
        }
    });
    std::thread::spawn(move || {
        while let Ok(pad) = l.accept() {
            let mcu = loop {
                match chip.connect() {
                    Ok(s) => break s,
                    Err(_) => std::thread::sleep(Duration::from_millis(200)),
                }
            };
            let pump = move |mut from: Box<dyn Stream>, mut to: Box<dyn Stream>, mark: char, out: std::sync::mpsc::Sender<String>| {
                let mut buf = [0u8; 4096];
                loop {
                    let n = match from.read(&mut buf) {
                        Ok(0) | Err(_) => break,
                        Ok(n) => n,
                    };
                    if to.write_all(&buf[..n]).is_err() {
                        break;
                    }
                    let _ = out.send(format!("{:.6} {mark} {}\n", t0.elapsed().as_secs_f64(), crate::proto::hex(&buf[..n])));
                }
                from.shutdown();
                to.shutdown();
            };
            let (Ok(pad2), Ok(mcu2)) = (pad.try_clone_box(), mcu.try_clone_box()) else { continue };
            let o = lines.clone();
            let back = std::thread::spawn(move || pump(mcu2, pad2, '<', o));
            pump(pad, mcu, '>', lines.clone());
            let _ = back.join();
        }
    });
    Ok(())
}

/// Writes down where the first chip's emulator says the axes are: lines of
/// "ms x y z e hotend bed". While nothing moves, one line a second is enough.
/// A printer whose tool heads each have a dock also says "head ms carried dock" (motion.rs):
/// written when it changes, with a "tool" line for the carried head's filament and its colour.
fn record_motion(from: Endpoint, log: std::path::PathBuf, id: String) {
    std::thread::spawn(move || {
        let Ok(mut out) = File::create(&log) else { return };
        // the filament that reaches the nozzle, as "tool" lines between the axes' (motion.rs)
        let link = log.with_file_name(crate::cfs::LINK);
        let mut feed = FeedWatch::default();
        let mut heads = HeadWatch::default();
        loop {
            let Ok(s) = from.connect() else {
                std::thread::sleep(Duration::from_millis(500));
                continue;
            };
            let mut last = String::new();
            let mut last_ms = 0.0;
            for line in BufReader::new(s).lines() {
                let Ok(line) = line else { break };
                if line.starts_with("head ") {
                    for l in heads.line(&line, &id) {
                        let _ = writeln!(out, "{l}");
                    }
                    last.clear();           // (the axes' next line is written: where the head changed hands)
                    continue;
                }
                let Some((ms, rest)) = line.split_once(' ') else { continue };
                let ms: f64 = ms.parse().unwrap_or(0.0);
                // the temperatures at the end change all the time; the place does not
                let place = rest.rsplitn(3, ' ').nth(2).unwrap_or(rest);
                if place == last && ms - last_ms < 1000.0 && ms >= last_ms {
                    continue;
                }
                last = place.to_string();
                last_ms = ms;
                if let Some(tool) = feed.look(&link, &id, ms) {
                    let _ = writeln!(out, "{tool}");
                }
                let _ = writeln!(out, "{line}");
            }
        }
    });
}

/// Which filament reaches the nozzle: from the boxes' shared file (at_toolhead: a box's or feed
/// unit's slot; in_head: a nozzle changer's hot end), looked at every 100 ms, and its colour from
/// the printer's status, asked when the filament changed and every 10 s while it is the same.
#[derive(Default)]
struct FeedWatch {
    looked: Option<Instant>,
    asked: Option<Instant>,
    link: (i32, i32),
    said: Option<(u32, Option<u32>)>,
}

impl FeedWatch {
    /// A "tool" line to write before the axes' line at `ms`, when the filament or its colour changed.
    fn look(&mut self, link: &Path, id: &str, ms: f64) -> Option<String> {
        if self.looked.is_some_and(|t| t.elapsed() < Duration::from_millis(100)) {
            return None;
        }
        self.looked = Some(Instant::now());
        // CfsLink (qemu/hw/arm/creality_cfs.h): at_toolhead at byte 4, in_head at byte 36
        let b = std::fs::read(link).ok().filter(|b| b.len() >= 40)?;
        let int = |at: usize| i32::from_le_bytes([b[at], b[at + 1], b[at + 2], b[at + 3]]);
        let now = (int(4), int(36));
        if now == self.link && self.asked.is_some_and(|t| t.elapsed() < Duration::from_secs(10)) {
            return None;
        }
        self.link = now;
        self.asked = Some(Instant::now());
        let status = Machine::open(id).map(|m| m.status()).unwrap_or(Value::Null);
        let fed = crate::motion::feed_of(&status, now.0, now.1);
        if self.said == Some(fed) {
            return None;
        }
        self.said = Some(fed);
        Some(format!("tool {ms:.0} {} {}", fed.0, fed.1.map(|c| format!("{c:06X}")).unwrap_or_else(|| "-".into())))
    }
}

/// Tool heads that each have a dock (the Snapmaker U1): the simulator's "head" lines, said on
/// every change and again every second. Written when they change; with them the carried head's
/// filament as a "tool" line (feed 65 + head), its colour as the printer itself has it
/// (motion::head_colours, asked of its Moonraker every 10 s beside this) - again when that changes.
#[derive(Default)]
struct HeadWatch {
    said: Option<(i32, i32)>,
    tool: Option<(u32, Option<u32>)>,
    colours: Option<std::sync::Arc<std::sync::Mutex<Vec<Option<u32>>>>>,
}

impl HeadWatch {
    /// The lines to write for the simulator's `line`.
    fn line(&mut self, line: &str, id: &str) -> Vec<String> {
        let w: Vec<&str> = line.split_whitespace().collect();
        let (Some(ms), Some(carried), Some(dock)) = (w.get(1), w.get(2).and_then(|n| n.parse::<i32>().ok()), w.get(3).and_then(|n| n.parse::<i32>().ok())) else {
            return Vec::new();
        };
        let colours = self.colours.get_or_insert_with(|| {
            let colours = std::sync::Arc::new(std::sync::Mutex::new(Vec::new()));
            let (theirs, id) = (colours.clone(), id.to_string());
            std::thread::spawn(move || while !STOP.load(Ordering::SeqCst) {
                let port = Machine::open(&id).ok().and_then(|m| {
                    m.meta["net_port"].as_u64().filter(|_| m.meta["settings"]["network"].as_str().unwrap_or("none") != "none")
                });
                // the fourth of the forwarded ports is Moonraker's (GUEST_PORTS)
                if let Some(o) = port.and_then(|p| crate::moonraker::Moonraker::at(p as u16 + 3).objects(&["print_task_config"]).ok()) {
                    *theirs.lock().unwrap() = crate::motion::head_colours(&o);
                }
                std::thread::sleep(Duration::from_secs(10));
            });
            colours
        });
        let mut out = Vec::new();
        if self.said != Some((carried, dock)) {
            self.said = Some((carried, dock));
            out.push(format!("head {ms} {carried} {dock}"));
        }
        if (0..16).contains(&carried) {
            let fed = (65 + carried as u32, colours.lock().unwrap().get(carried as usize).copied().flatten());
            if self.tool != Some(fed) {
                self.tool = Some(fed);
                out.push(format!("tool {ms} {} {}", fed.0, fed.1.map(|c| format!("{c:06X}")).unwrap_or_else(|| "-".into())));
            }
        }
        out
    }
}

const STICK: &str = "netstick";

/// Puts the network's USB stick in once the printer has started: when its console shows the
/// login prompt, and a little later. Sovol's system reads `wifi.cfg` once, at the moment a
/// stick is mounted; a stick that is in from power-on is mounted before the Wi-Fi is ready,
/// and its network is then not joined (seen). A person puts the stick in a running printer.
fn plug_stick(console: std::path::PathBuf, pad: Endpoint) {
    std::thread::spawn(move || {
        let until = Instant::now() + Duration::from_secs(900);
        while Instant::now() < until && !STOP.load(Ordering::SeqCst) {
            std::thread::sleep(Duration::from_secs(2));
            let up = std::fs::read(&console).map(|b| b.windows(6).any(|w| w == b"login:")).unwrap_or(false);
            if up {
                std::thread::sleep(Duration::from_secs(15));
                let _ = crate::qmp::ask(&pad, "device_add", serde_json::json!({"driver": "usb-storage", "drive": STICK, "id": "netstickdev"}));
                return;
            }
        }
    });
}

fn wait_for(what: &str, secs: u64, child: &mut Child, mut ready: impl FnMut() -> bool) -> Result<()> {
    let until = Instant::now() + Duration::from_secs(secs);
    while !ready() {
        if let Some(st) = child.try_wait()? {
            bail!("{what}: its emulator ended at once ({st})");
        }
        if Instant::now() > until || STOP.load(Ordering::SeqCst) {
            bail!("{what}: its emulator did not come up");
        }
        std::thread::sleep(Duration::from_millis(100));
    }
    Ok(())
}

/// A printer started by a program that stays (the launcher: `Machine::start_tied`) reads its
/// standard input, a pipe from that program. The letter "k" means: keep running whatever
/// becomes of me. The pipe's end without that letter means the program crashed or was
/// killed: the printer is switched off, so that no emulators are left behind unasked.
fn tied() {
    if std::env::var_os("SCRIBBLER_TIED").is_none() {
        return;
    }
    std::thread::spawn(|| {
        let mut kept = false;
        let mut b = [0u8; 1];
        loop {
            match std::io::stdin().read(&mut b) {
                Ok(1) => kept = kept || b[0] == b'k',
                Err(e) if e.kind() == std::io::ErrorKind::Interrupted => {}
                _ => break,
            }
        }
        if !kept {
            eprintln!("the program that started this printer is gone without saying to keep it running (a crash, a kill): switching the printer off");
            STOP.store(true, Ordering::SeqCst);
        }
    });
}

/// Starts the printer's emulators and waits until the board's ends (it is switched off).
pub fn run(m: &Machine) -> Result<()> {
    catch_signals();
    tied();
    // Windows: a 1 ms clock tick and no throttling for this program, which passes every byte
    // between Klipper and the chips, for as long as the printer runs (nothing elsewhere)
    let _fine = crate::timing::fine_timers();
    if m.running() {
        // a second set of emulators on one image ruins it, and the first set's shared files
        // (the clock they slow down by together) must never be made anew under them
        bail!("this printer is running already");
    }
    let run = m.run_dir();
    // a run before this one may still be tidying up (`stop` waits for it, a start by other means may not)
    wait_gone(&m.dir, Duration::from_secs(10));
    std::fs::create_dir_all(&run)?;
    let mine = std::process::id().to_string();
    std::fs::write(owner_file(&m.dir), &mine)?;
    // The description is made here once more: the launcher that prepared this start may be a
    // window opened before this program was built, with older rules and an older list of models.
    if let Err(e) = m.prepare() {
        eprintln!("the printer's description could not be made anew ({e:#}): going on with the one there is");
    }
    let mut desc: Value = serde_json::from_slice(&std::fs::read(m.dir.join("printer.json")).context("the printer has no description")?)?;
    // The fitted parts on the RS-485 line are this start's (the settings as they are now): the
    // description may be from a launcher that is still open and older than this program.
    if desc["mcus"].as_array().is_some_and(|c| !c.is_empty()) {
        match m.box_member() {
            Some(b) => desc["box"] = b,
            None => { desc.as_object_mut().map(|o| o.remove("box")); }
        }
    }
    crate::probes::fit(m, &mut desc);          // bed probes the user attached (`attach ID bltouch` ...)
    std::fs::write(run.join("printer.json"), serde_json::to_vec_pretty(&desc)?)?;
    let chips = chips(&desc)?;
    let fw = m.dir.join("fw");
    let mut ends = Endpoints::new(&run);
    let mut children: Vec<Child> = Vec::new();
    // the saved live tweaks (SimpleAF's heat soak off), applied each time Klipper becomes ready
    crate::tweaks::keep_applied(m.id.clone());
    let result = start(m, &desc, &chips, &fw, &run, &mut ends, &mut children);
    for c in children.iter_mut() {
        let _ = c.kill();
        let _ = c.wait();
    }
    // what the printer wrote onto USB sticks that are folders of this computer goes back into them
    crate::usb::stopped(m, &|l| eprintln!("{l}"));
    tidy(&m.dir, &run, &mine);
    result
}

/// The file that names the `scribbler run` a printer's run directory belongs to (its process
/// number), from that run's start until it has tidied up. It lies beside the run directory,
/// which a start makes anew.
pub fn owner_file(dir: &Path) -> std::path::PathBuf {
    dir.join("run.owner")
}

#[cfg(unix)]
fn process_lives(pid: u32) -> bool {
    // (no signal is sent; EPERM would mean somebody else's process: there)
    pid > 0 && pid <= i32::MAX as u32 && (unsafe { libc::kill(pid as libc::pid_t, 0) } == 0 || std::io::Error::last_os_error().raw_os_error() == Some(libc::EPERM))
}

#[cfg(not(unix))]
fn process_lives(_pid: u32) -> bool {
    true // not asked here: `wait_gone` then waits for the file to go, or for its limit
}

/// Waits until the run that owned this printer's run directory has gone (it removes its
/// sockets at its end - they must not be a newer run's). False: it is still there after `limit`.
/// A file left by a run that was killed is cleared away.
pub fn wait_gone(dir: &Path, limit: Duration) -> bool {
    let file = owner_file(dir);
    let until = Instant::now() + limit;
    loop {
        let Ok(text) = std::fs::read_to_string(&file) else { return true };
        if !text.trim().parse::<u32>().is_ok_and(process_lives) {
            let _ = std::fs::remove_file(&file);
            return true;
        }
        if Instant::now() >= until {
            return false;
        }
        std::thread::sleep(Duration::from_millis(50));
    }
}

/// A run's end: its sockets are removed - unless the run directory is another run's by now.
fn tidy(dir: &Path, run: &Path, mine: &str) {
    let file = owner_file(dir);
    if std::fs::read_to_string(&file).is_ok_and(|t| t.trim() != mine) {
        return;
    }
    if cfg!(unix) {
        for f in crate::cfg::matching(run, "*.sock") {
            let _ = std::fs::remove_file(f);
        }
    } else {
        let _ = std::fs::remove_file(run.join("endpoints.json"));
    }
    let _ = std::fs::remove_file(&file);
    let _ = std::fs::remove_file(run.join(crate::adblink::STATE_FILE));
}

/// Where the programs written into the chips through their boot loader are kept, in the
/// printer's directory: CHIP_FLASH/<chip>.bin (as SimpleAF's S13mcu_update writes its Kalico
/// builds). A chip whose file is there runs it from then on, not its firmware package's.
pub const CHIP_FLASH: &str = "chip-flash";

/// A chip's boot loader that takes a new program: its own half of the version it says
/// ("mcu0_120_G32", from the package's file the chip runs) and the file the program is kept in.
pub struct ChipFlash {
    pub hw: String,
    pub file: std::path::PathBuf,
}

/// The chip's `ChipFlash` on a board whose loaders take programs; none for a chip that runs
/// another's firmware (its version is made up so that no update matches it: `cfg::stand_in_name`).
pub fn chip_flash(board: &Board, dir: &Path, c: &Chip) -> Option<ChipFlash> {
    if !board.chips_writable() || c.stand_in_as.is_some() {
        return None;
    }
    let hw = c.firmware.split_once('-')?.0;
    if hw.len() != 12 || !hw.is_ascii() || hw.contains(['/', '\\', ',']) {
        return None;
    }
    let flash = dir.join(CHIP_FLASH);
    std::fs::create_dir_all(&flash).ok()?;
    // (QEMU's option parser takes "," as a separator: a directory with one in its name cannot be given)
    let file = flash.join(format!("{}.bin", c.name));
    (!file.to_string_lossy().contains(',')).then(|| ChipFlash { hw: hw.to_string(), file })
}

/// The command line of a chip's emulator, after the program's name. One emulator for each
/// chip, all on the same simulated printer (the file "world"); a chip's clock is its count of
/// instructions, held to real time; the first chip's emulator also reports the motion.
pub fn chip_args(board: &Board, settings: &Value, c: &Chip, kernel: &Path, ends: &mut Endpoints) -> Vec<OsString> {
    chip_args_with(board, settings, c, kernel, ends, None)
}

/// As `chip_args`, with a boot loader that takes a new program (`ChipFlash`).
pub fn chip_args_with(board: &Board, settings: &Value, c: &Chip, kernel: &Path, ends: &mut Endpoints, flash: Option<&ChipFlash>) -> Vec<OsString> {
    let mut a: Vec<OsString> = Vec::new();
    let mut add = |s: &str| a.push(s.into());
    for s in ["-display", "none", "-icount", "shift=3,sleep=on,align=on", "-M"] {
        add(s);
    }
    // on a board whose printer speaks to Creality's boot loader first, the chip starts in it
    // ... and where it is asked for, its serial line carries bytes at the baud rate
    let writable = flash.map(|f| format!(",boot-hw={},boot-flash={}", f.hw, f.file.display())).unwrap_or_default();
    // a simulated chip (`simchips`): the firmware file is read for its dictionary and not run - no -kernel
    // (QEMU's option parser takes "," as a separator: one in the path is doubled)
    let sim = crate::simchips::simulated(settings, &c.name).then(|| format!(",sim={}", kernel.display().to_string().replace(',', ",,"))).unwrap_or_default();
    add(&format!("printer-boards,desc=printer.json,chip={},world=world{}{}{writable}{sim}", c.n, if board.chips_bootloader() { ",bootloader=on" } else { "" },
                 if board.chips_line_rate() { ",line-rate=on" } else { "" }));
    if sim.is_empty() {
        add("-kernel");
        a.push(kernel.into());
    }
    let mut add = |s: &str| a.push(s.into());
    add("-serial");
    add(&ends.get(&c.name).qemu_server());
    if c.n == 0 {
        add("-serial");
        add(&ends.get("motion").qemu_server());
    }
    if board.usb_also().iter().any(|(chip, _, _)| *chip == c.name) {
        // a chip on a UART whose USB port is plugged into the board too: that cable is its third "serial"
        if c.n != 0 {
            add("-serial");
            add("null");
        }
        add("-serial");
        add(&ends.get(&usb_also_end(c)).qemu_server());
    }
    add("-monitor");
    add(&ends.get(&format!("{}-mon", c.name)).qemu_server());
    add("-qmp");
    add(&ends.get(&format!("{}-qmp", c.name)).qemu_server());
    if let (true, (Some(end), _)) = (board.screen_chip() == Some(c.name.as_str()), screen_ends(board, settings)) {
        // the printer's screen is one this chip draws (the SV08's knob LCD): its emulator shows it
        add("-vnc");
        add(&vnc_arg(ends, end));
    }
    a
}

/// The endpoint of the USB cable of a chip that is on a UART as well (`Board::usb_also`).
fn usb_also_end(c: &Chip) -> String {
    format!("{}-usb", c.name)
}

/// The endpoint of the SV08's HDMI touch screen when the knob LCD is the printer's screen beside it (screen=both).
pub const TOUCH_VNC: &str = "touch-vnc";

/// Where the screens are shown: (that of the chip that draws one, if it is connected; the
/// board's). The printer's screen is the endpoint "vnc". On the SV08 the main chip draws the
/// knob LCD and the board's display goes to "pad-vnc", where nothing is - unless the HDMI
/// touch screen is connected: alone (screen=touch) it is the printer's screen, beside the LCD
/// (screen=both) it is `TOUCH_VNC`.
pub fn screen_ends(board: &Board, settings: &Value) -> (Option<&'static str>, &'static str) {
    let touch = board.image_kind() == crate::sovol::KIND && crate::sovol::touch_screen(settings);
    match (board.screen_chip().is_some(), touch) {
        (false, _) => (None, "vnc"),
        (true, false) => (Some("vnc"), "pad-vnc"),
        (true, true) if crate::sovol::knob_screen(settings) => (Some("vnc"), TOUCH_VNC),
        (true, true) => (None, "vnc"),
    }
}

/// Where an emulator shows its display: "-vnc"'s value for the endpoint of that name.
fn vnc_arg(ends: &mut Endpoints, name: &str) -> String {
    match ends.get(name) {
        Endpoint::Unix(_) => format!("unix:{name}.sock"),
        Endpoint::Tcp(p) => format!("127.0.0.1:{}", p.saturating_sub(5900)),
    }
}

/// What the board's emulator is started with, besides the board itself.
pub struct BoardStart<'a> {
    pub name: &'a str,
    /// the printer's directory and its eMMC image
    pub dir: &'a Path,
    pub image: &'a Path,
    pub settings: &'a Value,
    pub net_port: Option<u64>,
    /// the printer's ports added since GUEST_PORTS (`Machine::net_more`): (on the printer, here)
    pub net_more: &'a [(u16, u64)],
    pub adb_port: Option<u64>,
    pub chips: &'a [Chip],
    /// UARTs the board would wire to something of its own, on a printer that has nothing
    /// there (the Hi's RS-485 line on a printer without its motor drives): given "null"
    pub unwired: &'a [u32],
}

fn setting(settings: &Value, key: &str, default: &str) -> String {
    match &settings[key] {
        Value::Number(n) => n.to_string(),
        Value::String(s) if !s.is_empty() => s.clone(),
        _ => default.to_string(),
    }
}

fn on(settings: &Value, key: &str) -> bool {
    matches!(&settings[key], Value::Bool(true)) || matches!(settings[key].as_str(), Some("on" | "true" | "yes" | "1")) || settings[key].as_i64() == Some(1)
}

/// The monitor the printer's run keeps for itself, to move the port forwards of a printer with two
/// networks (`follow_network`); not "-qmp" at its end, which would make it a chip's (`Endpoints::all_qmp`).
const NET_QMP: &str = "pad-net";

/// The printer's ports on this computer and on the printer: (here, there). Its servers (GUEST_PORTS
/// from net_port up, net_more) and, where the board's adb goes over its network, the adb daemon.
fn net_forwards(board: &Board, s: &BoardStart) -> Vec<(u64, u16)> {
    let Some(p) = s.net_port else { return Vec::new() };
    let mut fwd: Vec<(u64, u16)> = crate::machine::GUEST_PORTS.iter().enumerate().map(|(i, g)| (p + i as u64, *g)).collect();
    fwd.extend(s.net_more.iter().map(|(g, h)| (*h, *g)));
    if let (Some((_, guest)), Some(port), true) = (board.adb().filter(|_| board.adb_on_network()), s.adb_port, on(s.settings, "adb")) {
        // development: the adb daemon put on the printer, reached over this same network
        // (the Ingenic boards: no adapter of its own; none without a network)
        fwd.push((port, guest));
    }
    fwd
}

/// A printer with two networks at once (network=both on the K1 Max: Ethernet and Wi-Fi, each the
/// emulator's own little network, 10.0.2.0/24 and 10.0.3.0/24): its port forwards are on one of
/// them at a time, and move to the other when the one they are on goes out of use and the other
/// has been in use for a few seconds (its address by then) - Ethernet dead from a fault while
/// Wi-Fi is joined, say. "In use" is the board's (machine property "net-links": Ethernet with its
/// link and the MAC's receiver on, Wi-Fi joined). Where they are is written to `net-via` in the
/// run directory, each move to `net-follow.log`.
fn follow_network(end: Endpoint, run: std::path::PathBuf, links: (String, String), fwd: Vec<(u64, u16)>) {
    std::thread::spawn(move || {
        let log = |line: String| {
            let at = std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map(|d| d.as_secs()).unwrap_or(0);
            if let Ok(mut f) = std::fs::OpenOptions::new().create(true).append(true).open(run.join("net-follow.log")) {
                let _ = writeln!(f, "{at} {line}");
            }
        };
        let mut on = links.0.clone();
        let _ = std::fs::write(run.join("net-via"), &on);
        let mut since: [Option<Instant>; 2] = [None, None];
        let mut q: Option<Qmp> = None;
        while !STOP.load(Ordering::SeqCst) {
            std::thread::sleep(Duration::from_secs(1));
            if q.is_none() {
                q = Qmp::connect(&end, Duration::from_secs(3)).ok();
            }
            let Some(qmp) = q.as_mut() else { continue };
            let links_now = match qmp.cmd("qom-get", serde_json::json!({"path": "/machine", "property": "net-links"})) {
                Ok(v) => v.as_str().and_then(|t| serde_json::from_str::<Value>(t).ok()).unwrap_or(Value::Null),
                Err(_) => {
                    q = None;
                    continue;
                }
            };
            let names = [&links.0, &links.1];
            for (i, name) in names.iter().enumerate() {
                let up = links_now[name.as_str()] == true;
                since[i] = if up { since[i].or(Some(Instant::now())) } else { None };
            }
            let here = if on == links.0 { 0 } else { 1 };
            let there = 1 - here;
            if since[here].is_some() || !since[there].is_some_and(|t| t.elapsed() >= Duration::from_secs(3)) {
                continue;
            }
            // the one they are on is out of use, the other in use: over to it
            let to = names[there].to_string();
            let mut said = Vec::new();
            for (h, _) in &fwd {
                said.push(qmp.cmd("human-monitor-command", serde_json::json!({"command-line": format!("hostfwd_remove {on} tcp:127.0.0.1:{h}")})));
            }
            for (h, g) in &fwd {
                said.push(qmp.cmd("human-monitor-command", serde_json::json!({"command-line": format!("hostfwd_add {to} tcp:127.0.0.1:{h}-:{g}")})));
            }
            let errors: Vec<String> = said.into_iter().filter_map(|r| match r {
                Ok(v) => v.as_str().map(str::trim).filter(|t| !t.is_empty() && !t.ends_with("removed")).map(str::to_string),
                Err(e) => Some(e.to_string()),
            }).collect();
            log(format!("{on} out of use, {to} in use: the forwards moved to {to}{}", if errors.is_empty() { String::new() } else { format!(" ({})", errors.join("; ")) }));
            on = to;
            let _ = std::fs::write(run.join("net-via"), &on);
        }
    });
}

/// The UART of the board's that the printer's adb daemon serves: where the printer was made
/// with adb on it (its setting "adb_uart", written by `create`) and the board has one.
pub fn adb_uart(board: &Board, settings: &Value) -> Option<u32> {
    board.adb_uart()?;
    settings["adb_uart"].as_u64().filter(|_| on(settings, "adb")).map(|u| u as u32)
}

/// The command line of the board's emulator, after the program's name; and its -M, for a message.
pub fn board_args(board: &Board, s: &BoardStart, ends: &mut Endpoints) -> (String, Vec<OsString>) {
    let comma = |p: &Path| p.display().to_string().replace(',', ",,");
    let network = setting(s.settings, "network", "none");
    let shell = board.shell().filter(|_| on(s.settings, "shell"));
    let mut machine = board.machine().to_string();
    // the Wi-Fi chip of the printer's settings takes the place of the board's own
    let wifi = board.wifi_chip(s.settings);
    for o in board.machine_options().split(',').filter(|o| !o.is_empty()) {
        if !matches!(wifi, Some((option, _)) if o.split('=').next() == Some(option)) {
            machine += &format!(",{o}");
        }
    }
    if let Some((option, chip)) = wifi {
        machine += &format!(",{option}={chip}");
    }
    match s.settings["rotate"].as_i64().or(board.rotate()) {
        Some(r) => machine += &format!(",rotate={r}"),
        None => {}
    }
    if let Some((_, Some(option))) = board.network_with(&network, s.settings) {
        machine += &format!(",{option}");
    }
    if matches!(network.as_str(), "ethernet" | "both") && board.machine() == "k1" {
        // the K1 family's Ethernet PHY (x2000_eth.c): its trace, and the K1 Max's CFS-C fault as a what-if -
        // PB28 (check_fw.py's MCU power pin) feeding the PHY, which then stays deaf on MDIO until PC05 is pulsed
        if on(s.settings, "eth_trace") {
            machine += &format!(",eth-trace={}", comma(&s.dir.join("eth-trace.log")));
        }
        if s.settings["eth_fault"].as_str() == Some("pb28_phy_wedge") {
            machine += ",eth-phy-power=PB28,eth-phy-wedge=on";
        }
    }
    if let Some((_, option)) = shell.filter(|(_, o)| !o.is_empty()) {
        machine += &format!(",{option}");
    }
    // the UART the printer's adb daemon serves (`adblink`), where it was made so
    let adb_uart = adb_uart(board, s.settings);
    if let Some(option) = adb_uart.and(board.adb_uart()).map(|(_, o)| o).filter(|o| !o.is_empty() && !machine.split(',').any(|m| m == *o)) {
        machine += &format!(",{option}");
    }
    if board.image_kind() == crate::sovol::KIND && crate::sovol::touch_screen(s.settings) {
        // the SV08's optional HDMI touch screen (a framebuffer in place of the display engine; its touch on USB)
        machine += ",touch-screen=on";
    }
    for (option, file) in board.file_options() {
        machine += &format!(",{option}={}", comma(&s.dir.join(file)));
    }
    for (option, file, _) in board.data_options(s.settings) {
        machine += &format!(",{option}={}", comma(&s.dir.join(file)));
    }
    let mut a: Vec<OsString> = Vec::new();
    let mut add = |s: &str| a.push(s.into());
    add("-M");
    add(&machine);
    if let Some(bios) = board.bios() {
        // boot0's work is the emulator's; what it loads is the update's boot package
        add("-bios");
        add(&s.dir.join(bios).display().to_string());
    }
    if let Some((kernel, dtb, append)) = board.kernel() {
        // the board's boot chain is not run: the emulator starts the kernel itself (the Snapmaker U1)
        for (flag, value) in [("-kernel", s.dir.join(kernel).display().to_string()), ("-dtb", s.dir.join(dtb).display().to_string()), ("-append", append.to_string())] {
            add(flag);
            add(&value);
        }
    }
    if let Some(mib) = board.memory() {
        add("-m");
        add(&mib.to_string());
    }
    let tb = setting(s.settings, "tb_size", &board.tb_size().map(|t| t.to_string()).unwrap_or_default());
    if !tb.is_empty() {
        add("-accel");
        add(&format!("tcg,tb-size={tb}"));
    }
    add("-name");
    add(&format!("scribbler: {}", s.name.replace(',', " ")));
    add("-drive");
    if board.nand() {
        // the image is a flash chip's contents; beside it the board's SD card
        add(&format!("file={},format=raw,if=mtd,cache=writeback", comma(s.image)));
        if let Some(card) = board.card() {
            add("-drive");
            add(&format!("file={},format=raw,if=sd,cache=writeback", comma(&s.dir.join(card))));
        }
    } else {
        add(&format!("file={},format=raw,if=sd,cache=writeback", comma(s.image)));
    }
    add("-display");
    add("none");
    add("-vnc");
    // (the printer's screen is the endpoint "vnc": the board's own, unless one of the chips draws it - `screen_ends`)
    add(&vnc_arg(ends, screen_ends(board, s.settings).1));
    // The SoC's serial ports as its emulator takes them: the console first, then the other UARTs in order.
    // The console is a socket a terminal can be attached to (`term`), and all it says goes to console.log.
    add("-chardev");
    add(&ends.get("console").qemu_logged_server("console", "console.log"));
    add("-serial");
    add("chardev:console");
    let uarts = board.uarts().max(s.unwired.iter().map(|u| u + 1).max().unwrap_or(0));
    for u in 0..uarts {
        if u == board.console() {
            continue;
        }
        match s.chips.iter().find(|c| c.uart == u) {
            Some(c) => {
                let end = ends.get(&format!("pad-{}", c.name));
                match board.chips_reconnect_ms() {
                    // the line is taken up again by itself when the chip's emulator was started anew
                    Some(ms) => {
                        add("-chardev");
                        add(&end.qemu_chardev(&format!("uart{u}"), ms));
                        add("-serial");
                        add(&format!("chardev:uart{u}"));
                    }
                    None => {
                        add("-serial");
                        add(&end.qemu_client());
                    }
                }
            }
            None if adb_uart == Some(u) => {
                // not logged, and not labelled "shell": the emulator loses nothing on it
                add("-chardev");
                add(&ends.get(crate::adblink::END).qemu_chardev_server(crate::adblink::END));
                add("-serial");
                add(&format!("chardev:{}", crate::adblink::END));
            }
            None if shell.map(|(uart, _)| uart) == Some(u) => {
                add("-chardev");
                add(&ends.get("shell").qemu_logged_server("shell", "shell.log"));
                add("-serial");
                add("chardev:shell");
            }
            None => {
                add("-serial");
                add("null");
            }
        }
    }
    // Chips on USB: each chip's own USB port is a device in a port of the board's host controller,
    // its cable a socket to the chip's emulator (qemu/hw/arm/usb_chip_link.h). In the board's order
    // of ports: which chip the system finds first decides which is ttyACM0.
    if let Some((bus, order)) = board.usb_chips() {
        let mut usb: Vec<&Chip> = s.chips.iter().filter(|c| c.usb).collect();
        usb.sort_by_key(|c| order.iter().position(|n| *n == c.name).unwrap_or(order.len()));
        for (port, c) in usb.iter().enumerate() {
            add("-chardev");
            add(&ends.get(&format!("pad-{}", c.name)).qemu_chardev(&format!("usb-{}", c.name), board.chips_reconnect_ms().unwrap_or(500)));
            add("-device");
            let port = board.usb_port(&c.name).map(str::to_string).unwrap_or_else(|| (port + 1).to_string());
            add(&format!("scribbler-usb-chip,chardev=usb-{},bus={bus},port={port}", c.name));
        }
    }
    for (chip, bus, port) in board.usb_also() {
        let Some(c) = s.chips.iter().find(|c| c.name == chip) else { continue };
        add("-chardev");
        add(&ends.get(&usb_also_end(c)).qemu_chardev(&format!("usb-{}", c.name), board.chips_reconnect_ms().unwrap_or(500)));
        add("-device");
        add(&format!("scribbler-usb-chip,chardev=usb-{},bus={bus},port={port}", c.name));
    }
    add("-monitor");
    add(&ends.get("pad-mon").qemu_server());
    add("-qmp");
    add(&ends.get("pad-qmp").qemu_server());
    if adb_uart.is_some() {
        // a monitor of the adb line's own: it tells of the board's resets
        add("-qmp");
        add(&ends.get(crate::adblink::RESET_QMP).qemu_server());
    }
    if network == "none" {
        add("-nic");
        add("none");
    } else if s.net_port.is_some() {
        // the emulator's own little network; the printer's servers on ports of this computer
        let fwd: Vec<String> = net_forwards(board, s).iter().map(|(h, g)| format!("hostfwd=tcp:127.0.0.1:{h}-:{g}")).collect();
        let nic = board.network_with(&network, s.settings).map(|(nic, _)| nic).unwrap_or("user");
        add("-nic");
        match board.network_pair(&network) {
            Some((first, second, second_nic)) => {
                // two networks at once (the K1 Max's Ethernet and Wi-Fi), each its own: the forwards
                // start on the first and follow the one in use (`follow_network`, on the "pad-net" monitor)
                add(&format!("{nic},id={first},{}", fwd.join(",")));
                add("-nic");
                add(&format!("{second_nic},id={second}"));
                add("-qmp");
                add(&ends.get(NET_QMP).qemu_server());
            }
            None => add(&format!("{nic},{}", fwd.join(","))),
        }
        if let Some(stick) = board.network_stick(&network).filter(|f| s.dir.join(f).is_file()) {
            // a USB stick that tells the printer this network (the SV08's wifi.cfg): its
            // contents here, the stick itself put in once the printer is up (`plug_stick`)
            add("-drive");
            add(&format!("file={},format=raw,if=none,id={STICK},cache=writeback", comma(&s.dir.join(stick))));
        }
    }
    if let (Some((device, guest)), Some(port), true) = (board.adb().filter(|_| !board.adb_on_network()), s.adb_port, on(s.settings, "adb")) {
        // development: a network adapter of its own for the adb daemon put on the printer
        add("-netdev");
        add(&format!("user,id=adb,hostfwd=tcp:127.0.0.1:{port}-:{guest}"));
        add("-device");
        add(&format!("{device},netdev=adb,id=adbnet"));
        if let Some(stick) = board.adb_stick().filter(|_| s.settings["adb_via"] != "overlay") {
            // ... which on this board comes on a USB stick that the firmware runs a script from
            add("-drive");
            add(&format!("file={},format=raw,if=none,id=devstick,cache=writeback", comma(&s.dir.join(stick))));
            add("-device");
            add("usb-storage,drive=devstick,id=devstickdev");
        }
    }
    (machine, a)
}

fn start(m: &Machine, desc: &Value, chips: &[Chip], fw: &Path, run: &Path, ends: &mut Endpoints, children: &mut Vec<Child>) -> Result<()> {
    let setting = |key: &str, default: &str| setting(&m.meta["settings"], key, default);
    let board = m.board()?;
    // Time slows by itself, as far as it takes (up to lag_slow): the emulators see a chip falling
    // behind, the board's processors busy, a deadline of Klipper's coming near (printer_boards.c,
    // system/cpu-timers.c). No model has fixed factors any more; a printer's own "slow" (throughout),
    // "busy_slow" (while an accelerometer measures) and "probe_slow" (while probing on another
    // chip) stay as floors for a computer too slow even for that.
    let slow = [("SCRIBBLER_SLOW", setting("slow", "1")), ("SCRIBBLER_BUSY_SLOW", setting("busy_slow", "1")),
                ("SCRIBBLER_PROBE_SLOW", setting("probe_slow", "1")), ("SCRIBBLER_LAG_SLOW", setting("lag_slow", "20"))];
    // Nothing of this printer runs (see `run`): only then may the files its emulators share be
    // made anew. An emulator keeps the clock file it opened; a new one under it and the two
    // would no longer slow down together.
    for f in ["world", "clock", "motion.log", crate::cfs::LINK, crate::adblink::STATE_FILE] {
        let _ = std::fs::remove_file(run.join(f));
    }
    // ... and the last run's sounds
    for e in std::fs::read_dir(run).into_iter().flatten().flatten() {
        let name = e.file_name().to_string_lossy().to_string();
        if name.starts_with("sound-") && name.ends_with(".log") {
            let _ = std::fs::remove_file(e.path());
        }
    }

    for c in chips {
        let kernel = match &c.stand_in_as {
            // the boot loader says the file's name: the stand-in under a name of the chip's own
            Some(name) => {
                std::fs::copy(fw.join(&c.firmware), run.join(name)).with_context(|| format!("the stand-in firmware of chip \"{}\"", c.name))?;
                run.join(name)
            }
            None => fw.join(&c.firmware),
        };
        let flash = chip_flash(&board, &m.dir, c);
        let kernel = flash.as_ref().filter(|f| f.file.is_file()).map(|f| f.file.clone()).unwrap_or(kernel);
        let mut cmd = emulator("qemu-system-arm", run)?;
        cmd.args(chip_args_with(&board, &m.meta["settings"], c, &kernel, ends, flash.as_ref()))
            .args(crate::attach::chip_args(m, &c.name, ends))
            .envs(slow.iter().map(|(k, v)| (*k, v.as_str())))
            .env("SCRIBBLER_CLOCK_FILE", run.join("clock"))
            .stdout(Stdio::null())
            .stderr(File::create(run.join(format!("{}.err", c.name)))?);
        ends.save()?;
        children.push(cmd.spawn().with_context(|| format!("starting the emulator of chip \"{}\"", c.name))?);
        let child = children.last_mut().unwrap();
        if c.n == 0 {
            wait_for("the mainboard's chip", 30, child, || std::fs::metadata(run.join("world")).map(|md| md.len() > 0).unwrap_or(false))?;
        }
        let qmp = ends.get(&format!("{}-qmp", c.name));
        wait_for(&format!("chip \"{}\"", c.name), 30, child, || Qmp::connect(&qmp, Duration::from_secs(1)).is_ok())?;
        tap(ends.get(&format!("pad-{}", c.name)), ends.get(&c.name), run.join(format!("tap-{}.log", c.name)))?;
    }
    if !chips.is_empty() {
        record_motion(ends.get("motion"), run.join("motion.log"), m.id.clone());
    }
    // the SoC's own RISC-V core, where the printer's controller is that (the SPARKX i8's own board)
    let core = core(desc, chips.len());
    if let Some(c) = &core {
        let mut cmd = emulator("qemu-system-riscv64", run)?;
        cmd.args(core_args(c, &fw.join(&c.firmware), ends))
            .envs(slow.iter().map(|(k, v)| (*k, v.as_str())))
            .env("SCRIBBLER_CLOCK_FILE", run.join("clock"))
            .stdout(Stdio::null())
            .stderr(File::create(run.join(format!("{}.err", c.name)))?);
        ends.save()?;
        children.push(cmd.spawn().with_context(|| format!("starting the emulator of the RISC-V core (chip \"{}\")", c.name))?);
        let qmp = ends.get(&format!("{}-qmp", c.name));
        wait_for(&format!("chip \"{}\"", c.name), 30, children.last_mut().unwrap(), || Qmp::connect(&qmp, Duration::from_secs(1)).is_ok())?;
        tap(ends.get(&format!("pad-{}", c.name)), ends.get(&c.name), run.join(format!("tap-{}.log", c.name)))?;
    }
    let all: Vec<Chip> = chips.iter().cloned().chain(core.clone()).collect();
    let chips = &all[..];

    let name = m.name();
    let image = m.image();
    let unwired: Vec<u32> = m.model()["unwired_uarts"].as_array().into_iter().flatten().filter_map(|u| u.as_u64().map(|u| u as u32)).collect();
    let net_more = m.net_more();
    let (machine, args) = board_args(&board, &BoardStart { name: &name, dir: &m.dir, image: &image, settings: &m.meta["settings"],
                                                           net_port: m.meta["net_port"].as_u64(), net_more: &net_more, adb_port: m.meta["adb_port"].as_u64(), chips, unwired: &unwired }, ends);
    if let Some(bios) = board.bios() {
        if !m.dir.join(bios).is_file() {
            bail!("the printer's directory has no \"{bios}\" (its firmware's boot package)");
        }
    }
    for (_, file, text) in board.data_options(&m.meta["settings"]) {
        std::fs::write(m.dir.join(&file), text).with_context(|| format!("writing {file}"))?;
    }
    // filament boxes, on a printer fitted with them: their description, and the machine's options for them
    let (mut machine, mut args) = (machine, args);
    if let Some(c) = &core {
        // the line on which the board holds and releases the RISC-V core
        machine += &format!(",rv-control={CORE_CONTROL}");
        args[1] = machine.clone().into();
        let at = args.iter().position(|a| a == "-monitor").unwrap_or(args.len());
        args.insert(at, ends.get(&core_control_end(c)).qemu_chardev(CORE_CONTROL, 500).into());
        args.insert(at, "-chardev".into());
    }
    // devices of fitted hardware mods (the K1 CFS kit's CH340 cable on the board's USB: hardware_mods.rs)
    let fitted = crate::hardware_mods::machine_options(&m.model(), &m.meta["settings"]);
    if !fitted.is_empty() {
        machine += &fitted;
        args[1] = machine.clone().into();
    }
    // a user's USB sticks (`usb`): the board's USB controller where it is only there when asked for,
    // and the sticks that are remembered as plugged in (folders made into their images now)
    let (usb_option, usb_sticks) = crate::usb::start(m, &board, &|l| eprintln!("{l}"));
    if let Some(o) = usb_option.filter(|o| !machine.split(',').any(|m| m == o)) {
        machine += &format!(",{o}");
        args[1] = machine.clone().into();
    }
    // ... and the hub in front of its port: the emulator's default is the board's high-speed one; the
    // setting usb_hub=usb1 puts a full-speed hub there instead (said only then: an older emulator knows no such option)
    if let Some(kind) = board.usb_hub().and(m.meta["settings"]["usb_hub"].as_str()).filter(|k| Some(*k) != board.usb_hub()) {
        machine += &format!(",usb-hub={kind}");
        args[1] = machine.clone().into();
    }
    args.extend(usb_sticks.into_iter().map(OsString::from));
    // ... and this computer's own USB devices that the user said to keep plugged in (`usbhost`)
    args.extend(crate::usbhost::start(m, &|l| eprintln!("{l}")).into_iter().map(OsString::from));
    if let Some(text) = crate::cfs::description(&m.model(), &m.meta["settings"]) {
        std::fs::write(m.dir.join(crate::cfs::FILE), text).context("writing the filament boxes' description")?;
        machine += &crate::cfs::machine_options(&m.model(), &m.meta["settings"], &m.dir, run);
        args[1] = machine.clone().into();
    }
    // ... or a feed unit (CFS nano), on a printer that has one: described in the same file
    if let Some(text) = crate::nano::description(&m.model(), &m.meta["settings"]) {
        std::fs::write(m.dir.join(crate::cfs::FILE), text).context("writing the feed unit's description")?;
        machine += &crate::nano::machine_options(&m.model(), &m.meta["settings"], &m.dir, run);
        args[1] = machine.clone().into();
    }
    // A development test, not a feature: a hand-written description of what hangs on the
    // filament line, in the printer's directory, takes the place of the one made above (any
    // boxes and units on any printer, e.g. a filament box on a K3). See `units_test`.
    if let Some(text) = units_test(&m.dir) {
        eprintln!("{UNITS_TEST} is there: the filament units are as it says, not as the printer's settings say");
        std::fs::write(m.dir.join(crate::cfs::FILE), text).context("writing the test's description of the filament units")?;
        if !machine.contains(",cfs=") {
            let comma = |p: &Path| p.display().to_string().replace(',', ",,");
            machine += &format!(",cfs={},cfs-link={},cfs-store={}", comma(&m.dir.join(crate::cfs::FILE)), comma(&run.join(crate::cfs::LINK)),
                                comma(&m.dir.join(crate::cfs::STORE)));
            args[1] = machine.clone().into();
        }
    }
    // ... whose own program runs in an emulated chip (`nano`: feed_unit_emulation=firmware): an
    // emulator for it, started before the board's, which has the line to it on a socket
    if crate::nano::firmware(&m.model(), &m.meta["settings"]) && units_test(&m.dir).is_none() {
        let settings = &m.meta["settings"];
        let program = m.unit_program(crate::nano::hardware_of(&m.model(), settings))?;
        let version: String = program.file_name().unwrap_or_default().to_string_lossy().chars().take(25).collect();
        std::fs::write(m.dir.join(crate::nano::UNIT_FILE), crate::nano::unit_description(&m.model(), settings, &version)).context("writing the feed unit's description")?;
        std::fs::write(run.join("nano-boot.bin"), crate::nano::loader(&m.model()))?;
        let mut cmd = emulator("qemu-system-arm", run)?;
        cmd.args(crate::nano::unit_args(&m.model(), &m.dir, run, (!crate::nano::blank(settings)).then_some(program.as_path()), ends))
            .envs(slow.iter().map(|(k, v)| (*k, v.as_str())))
            .env("SCRIBBLER_CLOCK_FILE", run.join("clock"))
            .stdout(Stdio::null())
            .stderr(File::create(run.join("unit.err"))?);
        ends.save()?;
        children.push(cmd.spawn().context("starting the emulator of the feed unit")?);
        let qmp = ends.get("unit-qmp");
        wait_for("the feed unit", 30, children.last_mut().unwrap(), || Qmp::connect(&qmp, Duration::from_secs(1)).is_ok())?;
        let at = args.iter().position(|a| a == "-monitor").unwrap_or(args.len());
        args.insert(at, ends.get("unit").qemu_chardev("unit", 500).into());
        args.insert(at, "-chardev".into());
    }
    // ... and the other units that run their own program (`units`: the i7's CFS lite and CFS mini), each an emulator
    // of its own on the same bus; the model's description loses the boxes that are emulated so
    let own_units = if units_test(&m.dir).is_none() { crate::units::wanted(&m.model(), &m.meta["settings"]) } else { Vec::new() };
    if !own_units.is_empty() {
        let settings = &m.meta["settings"];
        let comma = |p: &Path| p.display().to_string().replace(',', ",,");
        let boxes = std::fs::read_to_string(m.dir.join(crate::cfs::FILE)).unwrap_or_default();
        if machine.contains(",cfs=") {
            std::fs::write(m.dir.join(crate::cfs::FILE), crate::units::without_firmware_boxes(&boxes, &m.model(), settings))?;
        } else {
            // nothing else on the bus: an empty description, so that the board has the bus's hook
            std::fs::write(m.dir.join(crate::cfs::FILE), "# Filament units: only those that run their own program (see the units' files).
")?;
            machine += &format!(",cfs={},cfs-link={},cfs-store={}", comma(&m.dir.join(crate::cfs::FILE)), comma(&run.join(crate::cfs::LINK)),
                                comma(&m.dir.join(crate::cfs::STORE)));
        }
        for u in &own_units {
            let program = m.units_program(u)?;
            let version: String = program.file_name().unwrap_or_default().to_string_lossy().chars().take(25).collect();
            std::fs::write(m.dir.join(crate::units::desc_file(u)), crate::units::description(u, &m.model(), settings, &version, &boxes))
                .with_context(|| format!("writing the {}'s description", u.board))?;
            std::fs::write(run.join(crate::units::loader_file(u)), u.loader)?;
            let mut cmd = emulator("qemu-system-arm", run)?;
            cmd.args(crate::units::args(u, &m.dir, run, Some(program.as_path()), ends))
                .envs(slow.iter().map(|(k, v)| (*k, v.as_str())))
                .env("SCRIBBLER_CLOCK_FILE", run.join("clock"))
                .stdout(Stdio::null())
                .stderr(File::create(run.join(format!("{}.err", u.id)))?);
            ends.save()?;
            children.push(cmd.spawn().with_context(|| format!("starting the emulator of the {}", u.board))?);
            let qmp = ends.get(&format!("{}-qmp", u.id));
            wait_for(u.board, 30, children.last_mut().unwrap(), || Qmp::connect(&qmp, Duration::from_secs(1)).is_ok())?;
            let at = args.iter().position(|a| a == "-monitor").unwrap_or(args.len());
            args.insert(at, ends.get(u.id).qemu_chardev(u.id, 500).into());
            args.insert(at, "-chardev".into());
            machine = if let Some(i) = machine.find(",rs485-unit=") {
                let end = machine[i + 1..].find(',').map(|e| i + 1 + e).unwrap_or(machine.len());
                format!("{}:{}{}", &machine[..end], u.id, &machine[end..])
            } else {
                format!("{machine},rs485-unit={}", u.id)
            };
        }
        args[1] = machine.clone().into();
    }
    // what the user attached (`attach`): firmware units' emulators first, then the lines to them and the
    // adapters' devices for the board
    for (u, program) in crate::attach::start_units(m, run)? {
        let mut cmd = emulator("qemu-system-arm", run)?;
        cmd.args(crate::units::args(&u, &m.dir, run, Some(program.as_path()), ends))
            .envs(slow.iter().map(|(k, v)| (*k, v.as_str())))
            .env("SCRIBBLER_CLOCK_FILE", run.join("clock"))
            .stdout(Stdio::null())
            .stderr(File::create(run.join(format!("{}.err", u.id)))?);
        ends.save()?;
        children.push(cmd.spawn().context("starting the emulator of an attached unit")?);
        let qmp = ends.get(&format!("{}-qmp", u.id));
        wait_for("an attached unit", 30, children.last_mut().unwrap(), || Qmp::connect(&qmp, Duration::from_secs(1)).is_ok())?;
    }
    // ... the attached boards on CAN (a Klipper toolhead): chips' emulators of their own, on their own description and world,
    // their time slowed with the printer's (the shared clock: Klipper on the board reckons in the board's slowed time)
    for (name, chip) in crate::attach::start_chips(m, run, ends)? {
        let mut cmd = emulator("qemu-system-arm", run)?;
        cmd.args(chip).env("SCRIBBLER_CLOCK_FILE", run.join("clock")).stdout(Stdio::null()).stderr(File::create(run.join(format!("{name}.err")))?);
        ends.save()?;
        children.push(cmd.spawn().context("starting the emulator of an attached board")?);
        let qmp = ends.get(&format!("{name}-qmp"));
        wait_for("an attached board", 30, children.last_mut().unwrap(), || Qmp::connect(&qmp, Duration::from_secs(1)).is_ok())?;
    }
    args.extend(crate::attach::start_args(m, &m.board()?, run, ends, &|l| eprintln!("{l}")));
    crate::webcam::serve(m, ends);      // the cameras' socket (webcam.rs): pictures only while one is read
    args.extend(crate::webcam::start_args(m, ends, &|l| eprintln!("{l}")));
    let board = machine;
    let mut cmd = emulator(m.board()?.emulator(), run)?;
    cmd.args(args);
    cmd.envs(slow.iter().map(|(k, v)| (*k, v.as_str())))
        .env("SCRIBBLER_CLOCK_FILE", run.join("clock"))
        .stdout(Stdio::null())
        .stderr(File::create(run.join("pad.err"))?);
    ends.save()?;
    let _ = desc;
    children.push(cmd.spawn().context("starting the board's emulator")?);
    let at = children.len() - 1;
    println!("started: {} with {} chip(s)", board, chips.len());
    {
        let b = m.board()?;
        if let (Some(_), Some(port)) = (adb_uart(&b, &m.meta["settings"]), m.meta["adb_uart_port"].as_u64()) {
            // the adb line: held here while the printer runs, served to every adb client on that port
            if let Err(e) = crate::adblink::serve(ends.get(crate::adblink::END), port as u16, Some(ends.get(crate::adblink::RESET_QMP)),
                                                  run.join(crate::adblink::STATE_FILE), Default::default()) {
                eprintln!("the adb line is not served (port {port}: {e}); adb over the network goes on");
            }
        }
        let network = setting("network", "none");
        if network != "none" && m.meta["net_port"].is_u64() && b.network_stick(&network).is_some_and(|f| m.dir.join(f).is_file()) {
            plug_stick(run.join("console.log"), ends.get("pad-qmp"));
        }
        if let (Some((first, second, _)), true) = (b.network_pair(&network), m.meta["net_port"].is_u64()) {
            let start = BoardStart { name: &name, dir: &m.dir, image: &image, settings: &m.meta["settings"], net_port: m.meta["net_port"].as_u64(),
                                     net_more: &net_more, adb_port: m.meta["adb_port"].as_u64(), chips, unwired: &unwired };
            follow_network(ends.get(NET_QMP), run.to_path_buf(), (first.to_string(), second.to_string()), net_forwards(&b, &start));
        }
    }
    loop {
        if let Some(st) = children[at].try_wait()? {
            let err = std::fs::read_to_string(run.join("pad.err")).unwrap_or_default();
            if !st.success() && !STOP.load(Ordering::SeqCst) {
                return Err(anyhow!("the board's emulator ended ({st}): {}", err.lines().last().unwrap_or("")));
            }
            return Ok(());
        }
        if STOP.load(Ordering::SeqCst) {
            return Ok(());
        }
        // a printer with a dead controller is not a running printer: it is stopped, with the reason
        for (c, child) in chips.iter().zip(children.iter_mut()) {
            if let Some(st) = child.try_wait()? {
                let err = std::fs::read_to_string(run.join(format!("{}.err", c.name))).unwrap_or_default();
                let why = format!("the emulator of chip \"{}\" ended ({st}) while the printer ran: the printer is stopped. {}", c.name, err.lines().last().unwrap_or(""));
                return Err(anyhow!(why)); // into the run's log, by the caller
            }
        }
        std::thread::sleep(Duration::from_millis(200));
    }
}

#[cfg(all(test, unix))]
mod tests {
    use super::*;
    use serde_json::json;

    fn line(args: &[OsString]) -> String {
        args.iter().map(|a| a.to_string_lossy().to_string()).collect::<Vec<_>>().join(" ")
    }

    #[test]
    fn every_emulator_has_a_lifeline() {
        // (that the standard input is a pipe cannot be read back from a Command: seen by running)
        let mut c = Command::new("qemu-system-arm");
        lifeline(&mut c);
        assert!(c.get_envs().any(|(k, v)| k == "SCRIBBLER_LIFELINE" && v == Some(std::ffi::OsStr::new("1"))));
    }

    fn chip(n: usize, name: &str, uart: u32) -> Chip {
        Chip { n, name: name.into(), firmware: format!("{name}.bin"), uart, usb: false, stand_in_as: None }
    }

    /// The command lines as they were before the boards became data (written out from that
    /// code): a KE on its Nebula Pad with Wi-Fi, and a K1 with nothing plugged in.
    #[test]
    fn ingenic_command_lines_unchanged() {
        let run = Path::new("/run/x");
        let mut ends = Endpoints::new(run);
        let nebula = Board::by_id("nebula").unwrap();
        let chips = [chip(0, "mcu", 1)];
        assert_eq!(line(&chip_args(&nebula, &Value::Null, &chips[0], Path::new("/m/fw/mcu.bin"), &mut ends)),
                   "-display none -icount shift=3,sleep=on,align=on -M printer-boards,desc=printer.json,chip=0,world=world -kernel /m/fw/mcu.bin \
                    -serial unix:mcu.sock,server=on,wait=off -serial unix:motion.sock,server=on,wait=off \
                    -monitor unix:mcu-mon.sock,server=on,wait=off -qmp unix:mcu-qmp.sock,server=on,wait=off");
        let settings = json!({"network": "wifi"});
        let (machine, args) = board_args(&nebula, &BoardStart { name: "My KE, the first", dir: Path::new("/m"), image: Path::new("/m/disk,1.img"), settings: &settings,
                                                                net_port: Some(8401), net_more: &[], adb_port: None, chips: &chips, unwired: &[] }, &mut ends);
        assert_eq!(machine, "nebula,rotate=90");
        assert_eq!(line(&args),
                   "-M nebula,rotate=90 -accel tcg,tb-size=1024 -name scribbler: My KE  the first -drive file=/m/disk,,1.img,format=raw,if=sd,cache=writeback \
                    -display none -vnc unix:vnc.sock -chardev socket,id=console,path=console.sock,server=on,wait=off,logfile=console.log -serial chardev:console -serial null -serial unix:pad-mcu.sock -serial null -serial null \
                    -serial null -serial null -serial null -serial null -serial null \
                    -monitor unix:pad-mon.sock,server=on,wait=off -qmp unix:pad-qmp.sock,server=on,wait=off \
                    -nic user,hostfwd=tcp:127.0.0.1:8401-:80,hostfwd=tcp:127.0.0.1:8402-:9999,hostfwd=tcp:127.0.0.1:8403-:4408,hostfwd=tcp:127.0.0.1:8404-:7125");

        let k1 = Board::by_id("k1").unwrap();
        // its console is ttyS2; a chip on the last UART too, to see the order
        let chips = [chip(0, "mcu", 1), chip(1, "nozzle", 3), chip(2, "bed", 4), chip(3, "spare", 9)];
        assert_eq!(line(&chip_args(&k1, &Value::Null, &chips[1], Path::new("/m/fw/nozzle.bin"), &mut ends)),
                   "-display none -icount shift=3,sleep=on,align=on -M printer-boards,desc=printer.json,chip=1,world=world,bootloader=on -kernel /m/fw/nozzle.bin \
                    -serial unix:nozzle.sock,server=on,wait=off -monitor unix:nozzle-mon.sock,server=on,wait=off -qmp unix:nozzle-qmp.sock,server=on,wait=off");
        // the K1's chips start in Creality's loader, which takes a new program (SimpleAF's Kalico)
        let flash = ChipFlash { hw: "noz0_120_G30".into(), file: Path::new("/m/chip-flash/nozzle.bin").into() };
        assert!(line(&chip_args_with(&k1, &Value::Null, &chips[1], Path::new("/m/chip-flash/nozzle.bin"), &mut ends, Some(&flash)))
                .contains("chip=1,world=world,bootloader=on,boot-hw=noz0_120_G30,boot-flash=/m/chip-flash/nozzle.bin -kernel /m/chip-flash/nozzle.bin "));
        let settings = json!({"network": "none", "tb_size": 512});
        let (machine, args) = board_args(&k1, &BoardStart { name: "K1", dir: Path::new("/m"), image: Path::new("/m/disk.img"), settings: &settings,
                                                            net_port: None, net_more: &[], adb_port: None, chips: &chips, unwired: &[] }, &mut ends);
        assert_eq!(machine, "k1");
        assert_eq!(line(&args),
                   "-M k1 -accel tcg,tb-size=512 -name scribbler: K1 -drive file=/m/disk.img,format=raw,if=sd,cache=writeback \
                    -display none -vnc unix:vnc.sock -chardev socket,id=console,path=console.sock,server=on,wait=off,logfile=console.log -serial chardev:console -serial null -serial unix:pad-mcu.sock -serial unix:pad-nozzle.sock \
                    -serial unix:pad-bed.sock -serial null -serial null -serial null -serial null -serial unix:pad-spare.sock \
                    -monitor unix:pad-mon.sock,server=on,wait=off -qmp unix:pad-qmp.sock,server=on,wait=off -nic none");
        // Ethernet and a turned screen, as the settings have them
        let settings = json!({"network": "ethernet", "rotate": 180});
        let (machine, args) = board_args(&k1, &BoardStart { name: "K1", dir: Path::new("/m"), image: Path::new("/m/disk.img"), settings: &settings,
                                                            net_port: Some(8405), net_more: &[], adb_port: None, chips: &chips[..1], unwired: &[] }, &mut ends);
        assert_eq!(machine, "k1,rotate=180,ethernet=on");
        // the Ethernet PHY's trace and the K1 Max's CFS-C fault
        let fault = json!({"network": "ethernet", "eth_trace": "on", "eth_fault": "pb28_phy_wedge"});
        let (machine, _) = board_args(&k1, &BoardStart { name: "K1", dir: Path::new("/m"), image: Path::new("/m/disk.img"), settings: &fault,
                                                         net_port: Some(8405), net_more: &[], adb_port: None, chips: &chips[..1], unwired: &[] }, &mut ends);
        assert_eq!(machine, "k1,ethernet=on,eth-trace=/m/eth-trace.log,eth-phy-power=PB28,eth-phy-wedge=on");
        assert!(line(&args).ends_with("-nic user,hostfwd=tcp:127.0.0.1:8405-:80,hostfwd=tcp:127.0.0.1:8406-:9999,hostfwd=tcp:127.0.0.1:8407-:4408,hostfwd=tcp:127.0.0.1:8408-:7125"));
        // a port added since (Mainsail's 4409), at a port of this computer of its own: the others as they were
        let (_, args) = board_args(&k1, &BoardStart { name: "K1", dir: Path::new("/m"), image: Path::new("/m/disk.img"), settings: &settings,
                                                      net_port: Some(8405), net_more: &[(4409, 8701)], adb_port: None, chips: &chips[..1], unwired: &[] }, &mut ends);
        assert!(line(&args).ends_with("-nic user,hostfwd=tcp:127.0.0.1:8405-:80,hostfwd=tcp:127.0.0.1:8406-:9999,hostfwd=tcp:127.0.0.1:8407-:4408,hostfwd=tcp:127.0.0.1:8408-:7125,hostfwd=tcp:127.0.0.1:8701-:4409"));
    }

    #[test]
    fn k2_command_line() {
        // the same board entry and machine as the Hi's, the K2's panel and RS-485 boards as options
        let mut ends = Endpoints::new(Path::new("/run/x"));
        let model = json!({"pad": "t113", "variant": "k2"});
        let k2 = Board::of_model(&model).unwrap();
        let chips = vec![chip(0, "mcu", 2), chip(1, "nozzle", 3)];
        let settings = json!({"network": "none", "shell": true});
        let (machine, args) = board_args(&k2, &BoardStart { name: "K2", dir: Path::new("/m"), image: Path::new("/m/disk.img"), settings: &settings,
                                                            net_port: None, net_more: &[], adb_port: None, chips: &chips, unwired: &[] }, &mut ends);
        assert_eq!(machine, "creality-t113,screen=480x800,panel=dsi,panel-id=540501,rs485-uart=5,rotate=270,debug-uart=on,rs485-store=/m/drives.txt,rs485-boards=/m/rs485-k2.txt");
        let l = line(&args);
        assert!(l.contains("-serial chardev:uart3 -serial null -monitor"), "{l}");
        assert!(k2.data_options(&settings).iter().all(|(_, _, text)| text.contains("boot fd") && !text.contains("belt ")));
        // a K2 fitted with the belt-tension modules (the K2 Plus has them; a K2 very probably not)
        let fitted = json!({"network": "none", "belt_modules": "on"});
        let (machine, _) = board_args(&k2, &BoardStart { name: "K2", dir: Path::new("/m"), image: Path::new("/m/disk.img"), settings: &fitted,
                                                         net_port: None, net_more: &[], adb_port: None, chips: &chips, unwired: &[] }, &mut ends);
        assert!(machine.ends_with(",rs485-boards=/m/rs485-k2-belts.txt"), "{machine}");
        assert!(k2.data_options(&fitted).iter().all(|(_, _, text)| text.contains("belt 21 ")));
        // a K2 with the other Wi-Fi chip its firmware has a driver for; a chip the board does not know changes nothing
        let realtek = json!({"network": "wifi", "wifi": "rtl8189fs"});
        let (machine, args) = board_args(&k2, &BoardStart { name: "K2", dir: Path::new("/m"), image: Path::new("/m/disk.img"), settings: &realtek,
                                                            net_port: Some(8401), net_more: &[], adb_port: None, chips: &chips, unwired: &[] }, &mut ends);
        assert!(machine.starts_with("creality-t113,screen=480x800,panel=dsi,panel-id=540501,rs485-uart=5,wifi=rtl8189fs,rotate=270,"), "{machine}");
        assert!(line(&args).contains("-nic user,model=t113-wifi,net=10.0.3.0/24,dhcpstart=10.0.3.15,hostfwd="), "{}", line(&args));
        let (machine, _) = board_args(&k2, &BoardStart { name: "K2", dir: Path::new("/m"), image: Path::new("/m/disk.img"), settings: &json!({"network": "wifi", "wifi": "bcm"}),
                                                         net_port: Some(8401), net_more: &[], adb_port: None, chips: &chips, unwired: &[] }, &mut ends);
        assert!(!machine.contains("wifi="), "{machine}");
        // the Hi by its model, and by the name its board entry had
        let hi = Board::of_model(&json!({"pad": "t113", "variant": "hi"})).unwrap();
        assert_eq!((hi.machine(), hi.machine_options()), ("creality-hi", ""));
        assert_eq!(Board::by_id("creality-hi").unwrap().machine(), "creality-hi");
        assert!(Board::of("t113", Some("nobody")).is_none());
    }

    #[test]
    fn k3_command_line() {
        // the same machine again: started from a flash chip, with an SD card, its own Wi-Fi chip (RTL8189FS), the touch chip elsewhere
        let mut ends = Endpoints::new(Path::new("/run/x"));
        let k3 = Board::of_model(&json!({"pad": "t113", "variant": "k3"})).unwrap();
        let settings = json!({"network": "none"});
        let (machine, args) = board_args(&k3, &BoardStart { name: "K3", dir: Path::new("/m"), image: Path::new("/m/disk.img"), settings: &settings,
                                                            net_port: None, net_more: &[], adb_port: None, chips: &[], unwired: &[] }, &mut ends);
        assert_eq!(machine, "creality-t113,screen=480x800,panel=dsi,panel-id=540501,rs485-uart=5,storage=nand,wifi=rtl8189fs,touch-twi=2,touch-pin=PD15,buzzer-pwm=2,rotate=270,rs485-store=/m/drives.txt");
        assert_eq!(line(&args),
                   "-M creality-t113,screen=480x800,panel=dsi,panel-id=540501,rs485-uart=5,storage=nand,wifi=rtl8189fs,touch-twi=2,touch-pin=PD15,buzzer-pwm=2,rotate=270,rs485-store=/m/drives.txt \
                    -bios /m/uboot -name scribbler: K3 -drive file=/m/disk.img,format=raw,if=mtd,cache=writeback -drive file=/m/sdcard.img,format=raw,if=sd,cache=writeback \
                    -display none -vnc unix:vnc.sock -chardev socket,id=console,path=console.sock,server=on,wait=off,logfile=console.log -serial chardev:console -serial null -serial null -serial null -serial null \
                    -monitor unix:pad-mon.sock,server=on,wait=off -qmp unix:pad-qmp.sock,server=on,wait=off -nic none");
        assert!(k3.nand() && k3.networks() == ["wifi"] && k3.shell().is_none());
        // development: adb on a network adapter, the daemon on a USB stick the firmware runs a script from
        let settings = json!({"network": "none", "adb": true});
        let (_, args) = board_args(&k3, &BoardStart { name: "K3", dir: Path::new("/m"), image: Path::new("/m/disk.img"), settings: &settings,
                                                      net_port: None, net_more: &[], adb_port: Some(5555), chips: &[], unwired: &[] }, &mut ends);
        assert!(line(&args).ends_with("-nic none -netdev user,id=adb,hostfwd=tcp:127.0.0.1:5555-:5555 -device usb-net,netdev=adb,id=adbnet \
                                       -drive file=/m/dev-stick.img,format=raw,if=none,id=devstick,cache=writeback -device usb-storage,drive=devstick,id=devstickdev"), "{}", line(&args));
        // on its Wi-Fi network (the launcher's default for a K3)
        let settings = json!({"network": "wifi"});
        let (machine, args) = board_args(&k3, &BoardStart { name: "K3", dir: Path::new("/m"), image: Path::new("/m/disk.img"), settings: &settings,
                                                            net_port: Some(8401), net_more: &[], adb_port: None, chips: &[], unwired: &[] }, &mut ends);
        assert_eq!(machine, "creality-t113,screen=480x800,panel=dsi,panel-id=540501,rs485-uart=5,storage=nand,wifi=rtl8189fs,touch-twi=2,touch-pin=PD15,buzzer-pwm=2,rotate=270,rs485-store=/m/drives.txt");
        // and without the chip, where a printer's settings say so
        let (machine, _) = board_args(&k3, &BoardStart { name: "K3", dir: Path::new("/m"), image: Path::new("/m/disk.img"), settings: &json!({"network": "none", "wifi": "none"}),
                                                         net_port: None, net_more: &[], adb_port: None, chips: &[], unwired: &[] }, &mut ends);
        assert!(machine.contains(",wifi=none,"), "{machine}");
        assert!(line(&args).contains("-nic user,model=t113-wifi,net=10.0.3.0/24,dhcpstart=10.0.3.15,hostfwd=tcp:127.0.0.1:8401-:80,"), "{}", line(&args));
        // without its controllers (not emulated yet) the board runs alone
        assert!(chips(&json!({"mcus": [], "controllers": "absent"})).unwrap().is_empty());
    }

    #[test]
    fn i7_command_line() {
        // the same machine once more: 256 MiB, the touch chip and the memory chip on each other's buses, the chip's
        // identity, its LED strip and CAN controllers; chips on UARTs 1, 3 and 4, the development shell on UART 2
        let mut ends = Endpoints::new(Path::new("/run/x"));
        let i7 = Board::of_model(&json!({"pad": "t113", "variant": "i7"})).unwrap();
        let chips = vec![chip(0, "mcu", 1), chip(1, "nozzle", 3), chip(2, "bed", 4)];
        let settings = json!({"network": "none", "shell": true});
        let (machine, args) = board_args(&i7, &BoardStart { name: "i7", dir: Path::new("/m"), image: Path::new("/m/disk.img"), settings: &settings,
                                                            net_port: None, net_more: &[], adb_port: None, chips: &chips, unwired: &[] }, &mut ends);
        assert_eq!(machine, "creality-t113,screen=480x640,panel=dsi,panel-id=540284,touch-twi=1,touch-pin=PD19,eeprom-twi=3,chip-id=6800,ledc=on,can=1,g2d=on,buzzer-pwm=5,rotate=90");
        assert_eq!(line(&args),
                   "-M creality-t113,screen=480x640,panel=dsi,panel-id=540284,touch-twi=1,touch-pin=PD19,eeprom-twi=3,chip-id=6800,ledc=on,can=1,g2d=on,buzzer-pwm=5,rotate=90 \
                    -bios /m/uboot -m 256 -name scribbler: i7 -drive file=/m/disk.img,format=raw,if=sd,cache=writeback \
                    -display none -vnc unix:vnc.sock -chardev socket,id=console,path=console.sock,server=on,wait=off,logfile=console.log -serial chardev:console \
                    -chardev socket,id=uart1,path=pad-mcu.sock,reconnect-ms=500 -serial chardev:uart1 \
                    -chardev socket,id=shell,path=shell.sock,server=on,wait=off,logfile=shell.log -serial chardev:shell \
                    -chardev socket,id=uart3,path=pad-nozzle.sock,reconnect-ms=500 -serial chardev:uart3 \
                    -chardev socket,id=uart4,path=pad-bed.sock,reconnect-ms=500 -serial chardev:uart4 \
                    -monitor unix:pad-mon.sock,server=on,wait=off -qmp unix:pad-qmp.sock,server=on,wait=off -nic none");
        // the other boards get no -m: the machine's own 512 MiB
        assert!(Board::of_model(&json!({"pad": "t113", "variant": "k2"})).unwrap().memory().is_none());
    }

    #[test]
    fn i8_own_board_command_lines() {
        // the SPARKX i8's own board: NAND, the SD card on the second controller, the console on UART3, the bed chip on
        // UART0, the tool head's on UART1, the RISC-V core (the description's "core") on UART5 - its own emulator
        let mut ends = Endpoints::new(Path::new("/run/x"));
        let i8 = Board::of_model(&json!({"pad": "t113", "variant": "i8"})).unwrap();
        let desc = json!({"mcus": [{"name": "nozzle", "serial": "/dev/ttyS1", "firmware": "noz.bin"}, {"name": "bed", "serial": "/dev/ttyS0", "firmware": "bed.bin"}],
                          "core": {"name": "mcu", "family": "sun8iw20p1", "serial": "/dev/ttyS5", "firmware": "amp_rv0.bin"}});
        let mut chips = super::chips(&desc).unwrap();
        let c = core(&desc, chips.len()).unwrap();
        assert_eq!((c.n, c.name.as_str(), c.uart, c.firmware.as_str()), (2, "mcu", 5, "amp_rv0.bin"));
        assert_eq!(line(&core_args(&c, Path::new("/m/fw/amp_rv0.bin"), &mut ends)),
                   "-display none -icount shift=3,sleep=on,align=on -M t113-c906,control=ctl -S -kernel /m/fw/amp_rv0.bin \
                    -chardev socket,id=ctl,path=mcu-ctl.sock,server=on,wait=off -serial unix:mcu.sock,server=on,wait=off \
                    -monitor unix:mcu-mon.sock,server=on,wait=off -qmp unix:mcu-qmp.sock,server=on,wait=off");
        chips.push(c);
        let settings = json!({"network": "none"});
        let (machine, args) = board_args(&i8, &BoardStart { name: "i8", dir: Path::new("/m"), image: Path::new("/m/disk.img"), settings: &settings,
                                                            net_port: None, net_more: &[], adb_port: None, chips: &chips, unwired: &[] }, &mut ends);
        assert_eq!(machine, "creality-t113,screen=480x640,panel=dsi,panel-id=540284,touch-twi=2,touch-pin=PD19,eeprom-twi=3,chip-id=6000,ledc=on,can=0,\
                             g2d=on,storage=nand,wifi=none,sd=1,console-uart=3,buzzer-pwm=0,rotate=90");
        assert!(line(&args).ends_with("-bios /m/uboot -name scribbler: i8 -drive file=/m/disk.img,format=raw,if=mtd,cache=writeback \
                    -drive file=/m/sdcard.img,format=raw,if=sd,cache=writeback \
                    -display none -vnc unix:vnc.sock -chardev socket,id=console,path=console.sock,server=on,wait=off,logfile=console.log -serial chardev:console \
                    -chardev socket,id=uart0,path=pad-bed.sock,reconnect-ms=500 -serial chardev:uart0 \
                    -chardev socket,id=uart1,path=pad-nozzle.sock,reconnect-ms=500 -serial chardev:uart1 -serial null -serial null \
                    -chardev socket,id=uart5,path=pad-mcu.sock,reconnect-ms=500 -serial chardev:uart5 \
                    -monitor unix:pad-mon.sock,server=on,wait=off -qmp unix:pad-qmp.sock,server=on,wait=off -nic none"), "{}", line(&args));
        // without a "core" there is none
        assert!(core(&json!({"mcus": []}), 0).is_none());
    }

    #[test]
    fn hi_command_lines() {
        let mut ends = Endpoints::new(Path::new("/run/x"));
        let hi = Board::by_id("creality-hi").unwrap();
        let mut chips = vec![chip(0, "mcu", 2), chip(1, "nozzle", 3), chip(2, "bed", 4)];
        chips[2].stand_in_as = Some("bed0_110_G30-bed0_000_000-standin.bin".into());
        assert_eq!(line(&chip_args(&hi, &Value::Null, &chips[2], Path::new("/run/x/bed0_110_G30-bed0_000_000-standin.bin"), &mut ends)),
                   "-display none -icount shift=3,sleep=on,align=on -M printer-boards,desc=printer.json,chip=2,world=world,bootloader=on,line-rate=on \
                    -kernel /run/x/bed0_110_G30-bed0_000_000-standin.bin -serial unix:bed.sock,server=on,wait=off \
                    -monitor unix:bed-mon.sock,server=on,wait=off -qmp unix:bed-qmp.sock,server=on,wait=off");
        let settings = json!({"network": "wifi"});
        let (_, args) = board_args(&hi, &BoardStart { name: "Hi", dir: Path::new("/m"), image: Path::new("/m/disk.img"), settings: &settings,
                                                      net_port: Some(8401), net_more: &[], adb_port: Some(5555), chips: &chips, unwired: &[] }, &mut ends);
        // no -serial for ttyS5: the RS-485 line's far end is in the emulator
        assert_eq!(line(&args),
                   "-M creality-hi,rs485-store=/m/drives.txt -bios /m/uboot -name scribbler: Hi -drive file=/m/disk.img,format=raw,if=sd,cache=writeback \
                    -display none -vnc unix:vnc.sock -chardev socket,id=console,path=console.sock,server=on,wait=off,logfile=console.log -serial chardev:console -serial null \
                    -chardev socket,id=uart2,path=pad-mcu.sock,reconnect-ms=500 -serial chardev:uart2 \
                    -chardev socket,id=uart3,path=pad-nozzle.sock,reconnect-ms=500 -serial chardev:uart3 \
                    -chardev socket,id=uart4,path=pad-bed.sock,reconnect-ms=500 -serial chardev:uart4 \
                    -monitor unix:pad-mon.sock,server=on,wait=off -qmp unix:pad-qmp.sock,server=on,wait=off \
                    -nic user,model=t113-wifi,net=10.0.3.0/24,dhcpstart=10.0.3.15,hostfwd=tcp:127.0.0.1:8401-:80,hostfwd=tcp:127.0.0.1:8402-:9999,hostfwd=tcp:127.0.0.1:8403-:4408,hostfwd=tcp:127.0.0.1:8404-:7125");
        // a printer on this board without the motor drives: nothing on its RS-485 line
        // (the Ender-3 V4: also its panel, mounted the other way round - its pictures are the Hi's turned by 180 degrees)
        let v4 = Board::of_model(&json!({"pad": "t113", "variant": "v4"})).unwrap();
        let (machine, args) = board_args(&v4, &BoardStart { name: "V4", dir: Path::new("/m"), image: Path::new("/m/disk.img"), settings: &json!({}),
                                                            net_port: None, net_more: &[], adb_port: None, chips: &chips, unwired: &[5] }, &mut ends);
        assert!(line(&args).contains("reconnect-ms=500 -serial chardev:uart4 -serial null -monitor"), "{}", line(&args));
        assert_eq!(machine, "creality-hi,rotate=90,rs485-store=/m/drives.txt");
        // the development services: the second UART and a shell on it, a network adapter for adb
        let settings = json!({"network": "none", "shell": true, "adb": true, "rotate": 90});
        let (machine, args) = board_args(&hi, &BoardStart { name: "Hi", dir: Path::new("/m"), image: Path::new("/m/disk.img"), settings: &settings,
                                                            net_port: None, net_more: &[], adb_port: Some(5556), chips: &chips, unwired: &[] }, &mut ends);
        assert_eq!(machine, "creality-hi,rotate=90,debug-uart=on,rs485-store=/m/drives.txt");
        let l = line(&args);
        assert!(l.contains("-chardev socket,id=console,path=console.sock,server=on,wait=off,logfile=console.log -serial chardev:console -chardev socket,id=shell,path=shell.sock,server=on,wait=off,logfile=shell.log -serial chardev:shell -chardev socket,id=uart2"), "{l}");
        assert!(l.ends_with("-nic none -netdev user,id=adb,hostfwd=tcp:127.0.0.1:5556-:5555 -device usb-net,netdev=adb,id=adbnet"), "{l}");
    }

    #[test]
    fn snapmaker_u1_command_line() {
        // a board started with its kernel (no boot chain yet), Wi-Fi on the machine's one network; first without its chips
        let mut ends = Endpoints::new(Path::new("/run/x"));
        let u1 = Board::of_model(&crate::machine::model("snapmaker-u1").unwrap()).unwrap();
        assert_eq!((u1.emulator(), u1.image_kind(), u1.data_partition(), u1.console()), ("qemu-system-aarch64", crate::snapmaker::KIND, "oem", 0));
        assert_eq!(u1.kernel().map(|(k, d, _)| (k, d)), Some((crate::snapmaker::KERNEL, crate::snapmaker::DTB)));
        assert!(chips(&json!({"mcus": [], "controllers": "absent"})).unwrap().is_empty());
        let settings = json!({"network": "wifi"});
        let (machine, args) = board_args(&u1, &BoardStart { name: "U1", dir: Path::new("/m"), image: Path::new("/m/disk.img"), settings: &settings,
                                                            net_port: Some(8401), net_more: &[], adb_port: None, chips: &[], unwired: &[] }, &mut ends);
        assert_eq!(machine, "snapmaker-u1,hwver=1");
        let l = line(&args);
        assert!(l.starts_with("-M snapmaker-u1,hwver=1 -kernel /m/kernel.img -dtb /m/board.dtb -append earlycon=uart8250,mmio32,0xff210000 root=PARTUUID=614e0000-0000 rootfstype=squashfs ro rootwait "), "{l}");
        assert!(l.contains(" vertype=rel androidboot.fwver=ddr-v1.07-6e9ae14bbb,bl31-v1.21,bl32-v1.07,uboot-scribbler -accel tcg,tb-size=1024 -name scribbler: U1 -drive file=/m/disk.img,format=raw,if=sd,cache=writeback "), "{l}");
        // the console (UART0, the firmware's own root shell), UART1 to UART6 with nothing on them
        assert!(l.contains("-serial chardev:console -serial null -serial null -serial null -serial null -serial null -serial null -monitor"), "{l}");
        // with its chips: the main one on UART6 and, by its USB port, in the full-speed host's port; the four
        // tool heads behind the xHCI's hub, each in the port Klipper's configuration finds it by
        let by_path = |port: u32| format!("/dev/serial/by-path/platform-xhci-hcd.0.auto-usb-0:1.{port}:1.0");
        let five = chips(&json!({"mcus": [{"name": "mcu", "firmware": "at32f403a.bin", "serial": "/dev/ttyS6"},
            {"name": "e0", "firmware": "at32f415.bin", "serial": by_path(3)}, {"name": "e1", "firmware": "at32f415.bin", "serial": by_path(4)},
            {"name": "e2", "firmware": "at32f415.bin", "serial": by_path(2)}, {"name": "e3", "firmware": "at32f415.bin", "serial": by_path(1)}]})).unwrap();
        assert_eq!(five.iter().map(|c| (c.uart, c.usb)).collect::<Vec<_>>(), [(6, false), (NO_UART, true), (NO_UART, true), (NO_UART, true), (NO_UART, true)]);
        let (_, args) = board_args(&u1, &BoardStart { name: "U1", dir: Path::new("/m"), image: Path::new("/m/disk.img"), settings: &settings,
                                                      net_port: Some(8401), net_more: &[], adb_port: None, chips: &five, unwired: &[] }, &mut ends);
        let l = line(&args);
        assert!(l.contains("-serial null -chardev socket,id=uart6,path=pad-mcu.sock,reconnect-ms=500 -serial chardev:uart6 \
                            -chardev socket,id=usb-e3,path=pad-e3.sock,reconnect-ms=500 -device scribbler-usb-chip,chardev=usb-e3,bus=usb-bus.0,port=1.1 \
                            -chardev socket,id=usb-e2,path=pad-e2.sock,reconnect-ms=500 -device scribbler-usb-chip,chardev=usb-e2,bus=usb-bus.0,port=1.2 \
                            -chardev socket,id=usb-e0,path=pad-e0.sock,reconnect-ms=500 -device scribbler-usb-chip,chardev=usb-e0,bus=usb-bus.0,port=1.3 \
                            -chardev socket,id=usb-e1,path=pad-e1.sock,reconnect-ms=500 -device scribbler-usb-chip,chardev=usb-e1,bus=usb-bus.0,port=1.4 \
                            -chardev socket,id=usb-mcu,path=mcu-usb.sock,reconnect-ms=500 -device scribbler-usb-chip,chardev=usb-mcu,bus=usb-bus.2,port=1 -monitor"), "{l}");
        // the main chip's emulator: its line, the motion, and its USB cable as the third serial; a head's: its cable alone
        let main = line(&chip_args(&u1, &settings, &five[0], Path::new("/m/fw/at32f403a.bin"), &mut ends));
        assert!(main.contains("-serial unix:mcu.sock,server=on,wait=off -serial unix:motion.sock,server=on,wait=off -serial unix:mcu-usb.sock,server=on,wait=off -monitor"), "{main}");
        let head = line(&chip_args(&u1, &settings, &five[1], Path::new("/m/fw/at32f415.bin"), &mut ends));
        assert!(head.contains("chip=1,world=world -kernel /m/fw/at32f415.bin -serial unix:e0.sock,server=on,wait=off -monitor"), "{head}");
        assert!(l.ends_with("-nic user,hostfwd=tcp:127.0.0.1:8401-:80,hostfwd=tcp:127.0.0.1:8402-:9999,hostfwd=tcp:127.0.0.1:8403-:4408,hostfwd=tcp:127.0.0.1:8404-:7125"), "{l}");
        let none = json!({"network": "none"});
        let (_, args) = board_args(&u1, &BoardStart { name: "U1", dir: Path::new("/m"), image: Path::new("/m/disk.img"), settings: &none,
                                                      net_port: None, net_more: &[], adb_port: None, chips: &[], unwired: &[] }, &mut ends);
        assert!(line(&args).ends_with("-nic none"), "{}", line(&args));
    }

    #[test]
    fn sv08_command_line() {
        // a 64-bit board in another emulator: the maker's disk image alone (the machine reads its
        // loaders from it), no chips yet, Wi-Fi with the stick that tells the printer its network
        let dir = std::env::temp_dir().join(format!("scribbler-sv08-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let mut ends = Endpoints::new(Path::new("/run/x"));
        let sv08 = Board::of_model(&crate::machine::model("sovol-sv08").unwrap()).unwrap();
        assert_eq!((sv08.emulator(), sv08.image_kind(), sv08.data_home()), ("qemu-system-aarch64", crate::sovol::KIND, Some(("/home/sovol", 2))));
        let image = dir.join("disk.img");
        let settings = json!({"network": "wifi", "screen": "knob"});
        let start = |settings: &'static str, ends: &mut Endpoints| {
            let settings: Value = serde_json::from_str(settings).unwrap();
            board_args(&sv08, &BoardStart { name: "SV08", dir: &dir, image: &image, settings: &settings, net_port: Some(8401), net_more: &[], adb_port: None, chips: &[], unwired: &[] }, ends)
        };
        let _ = settings;
        // before the stick is there (an older printer directory): no stick
        let (machine, args) = start(r#"{"network": "wifi", "screen": "knob"}"#, &mut ends);
        assert_eq!(machine, "sovol-sv08");
        let d = dir.display();
        assert_eq!(line(&args), format!("-M sovol-sv08 -accel tcg,tb-size=1024 -name scribbler: SV08 -drive file={d}/disk.img,format=raw,if=sd,cache=writeback \
                   -display none -vnc unix:pad-vnc.sock -chardev socket,id=console,path=console.sock,server=on,wait=off,logfile=console.log -serial chardev:console -serial null -serial null -serial null \
                   -monitor unix:pad-mon.sock,server=on,wait=off -qmp unix:pad-qmp.sock,server=on,wait=off \
                   -nic user,model=sv08-wifi,hostfwd=tcp:127.0.0.1:8401-:80,hostfwd=tcp:127.0.0.1:8402-:9999,hostfwd=tcp:127.0.0.1:8403-:4408,hostfwd=tcp:127.0.0.1:8404-:7125"));
        assert!(!line(&args).contains("-icount") && !line(&args).contains("-bios") && !line(&args).contains("-kernel"));
        crate::sovol::wifi_stick(&dir.join("wifi-stick.img")).unwrap();
        let (_, args) = start(r#"{"network": "wifi"}"#, &mut ends);
        // (the stick's contents only: the stick is put in when the printer is up, `plug_stick`)
        assert!(line(&args).ends_with(&format!("-:7125 -drive file={d}/wifi-stick.img,format=raw,if=none,id=netstick,cache=writeback")), "{}", line(&args));
        // without a network: no adapter and no stick; with the development shell: the spare serial port
        let (_, args) = start(r#"{"network": "none", "shell": true}"#, &mut ends);
        assert!(line(&args).ends_with("-chardev socket,id=console,path=console.sock,server=on,wait=off,logfile=console.log -serial chardev:console -serial null -serial null -chardev socket,id=shell,path=shell.sock,server=on,wait=off,logfile=shell.log -serial chardev:shell \
                   -monitor unix:pad-mon.sock,server=on,wait=off -qmp unix:pad-qmp.sock,server=on,wait=off -nic none"), "{}", line(&args));
        // its two controller chips are on USB: each chip's port a device on the first host's full-speed
        // controller, the tool head's in the first port (the system must find it first: ttyACM0)
        let d = json!({"mcus": [{"name": "mcu", "serial": "/dev/ttyACM1", "firmware": "Sv08_klipper_7.22.bin"},
                                {"name": "extra_mcu", "serial": "/dev/serial/by-id/usb-Klipper_stm32f103xe_6E6F6372792D766D00000001-if00", "firmware": "Sv08_klipper_7.22.bin"}]});
        let c = chips(&d).unwrap();
        assert!(c.iter().all(|c| c.usb && c.uart == NO_UART));
        let settings = json!({"network": "none"});
        let (_, args) = board_args(&sv08, &BoardStart { name: "SV08", dir: &dir, image: &image, settings: &settings, net_port: None, net_more: &[], adb_port: None, chips: &c, unwired: &[] }, &mut ends);
        assert!(line(&args).contains("-chardev socket,id=console,path=console.sock,server=on,wait=off,logfile=console.log -serial chardev:console -serial null -serial null -serial null \
                   -chardev socket,id=usb-extra_mcu,path=pad-extra_mcu.sock,reconnect-ms=500 -device scribbler-usb-chip,chardev=usb-extra_mcu,bus=usb-bus.5,port=1 \
                   -chardev socket,id=usb-mcu,path=pad-mcu.sock,reconnect-ms=500 -device scribbler-usb-chip,chardev=usb-mcu,bus=usb-bus.5,port=2 -monitor"), "{}", line(&args));
        // the main chip draws the printer's screen: its emulator shows it where the launcher looks for the screen
        assert!(line(&chip_args(&sv08, &settings, &c[0], Path::new("/m/fw/x.bin"), &mut ends)).ends_with("-qmp unix:mcu-qmp.sock,server=on,wait=off -vnc unix:vnc.sock"));
        // the HDMI touch screen: the board's display, alone the printer's screen (the LCD is not
        // connected and the chip shows it nowhere), beside the LCD on an endpoint of its own
        for (screen, board_vnc, chip_vnc) in [("touch", "vnc", None), ("both", "touch-vnc", Some("vnc")), ("stock", "pad-vnc", Some("vnc"))] {
            let settings = json!({"network": "none", "screen": screen});
            let (machine, args) = board_args(&sv08, &BoardStart { name: "SV08", dir: &dir, image: &image, settings: &settings, net_port: None, net_more: &[], adb_port: None, chips: &c, unwired: &[] }, &mut ends);
            assert_eq!(machine, if screen == "stock" { "sovol-sv08" } else { "sovol-sv08,touch-screen=on" }, "{screen}");
            assert!(line(&args).contains(&format!("-display none -vnc unix:{board_vnc}.sock -chardev")), "{screen}: {}", line(&args));
            let chip = line(&chip_args(&sv08, &settings, &c[0], Path::new("/m/fw/x.bin"), &mut ends));
            assert_eq!(chip.split_once(" -vnc ").map(|(_, v)| v.to_string()), chip_vnc.map(|v| format!("unix:{v}.sock")), "{screen}: {chip}");
        }
        assert_eq!(line(&chip_args(&sv08, &settings, &c[1], Path::new("/m/fw/Sv08_klipper_7.22.bin"), &mut ends)),
                   "-display none -icount shift=3,sleep=on,align=on -M printer-boards,desc=printer.json,chip=1,world=world -kernel /m/fw/Sv08_klipper_7.22.bin \
                    -serial unix:extra_mcu.sock,server=on,wait=off -monitor unix:extra_mcu-mon.sock,server=on,wait=off -qmp unix:extra_mcu-qmp.sock,server=on,wait=off");
        assert!(chips(&json!({"mcus": [{"name": "mcu", "serial": "/dev/ttyUSB0", "firmware": "x.bin"}]})).is_err());
        let _ = std::fs::remove_dir_all(dir);
    }

    #[test]
    fn a_run_that_ends_leaves_a_newer_runs_sockets() {
        let dir = std::env::temp_dir().join(format!("scribbler-owner-test-{}", std::process::id()));
        let run = dir.join("run");
        std::fs::create_dir_all(&run).unwrap();
        let sock = run.join("pad-qmp.sock");
        // the old run ends while it still owns the directory: its sockets go, and its mark
        std::fs::write(owner_file(&dir), "111").unwrap();
        std::fs::write(&sock, "").unwrap();
        std::fs::write(run.join("endpoints.json"), "{}").unwrap();
        tidy(&dir, &run, "111");
        assert!(!owner_file(&dir).exists());
        assert!(if cfg!(unix) { !sock.exists() } else { !run.join("endpoints.json").exists() });
        // a newer run has taken the directory: the old one's end touches nothing
        std::fs::write(owner_file(&dir), "222").unwrap();
        std::fs::write(&sock, "").unwrap();
        std::fs::write(run.join("endpoints.json"), "{}").unwrap();
        tidy(&dir, &run, "111");
        assert!(sock.exists() && run.join("endpoints.json").exists() && owner_file(&dir).exists());
        // waiting for a run: one that lives (this process) is waited for, to the limit; a mark that names
        // no process (here: no number) is cleared away at once
        std::fs::write(owner_file(&dir), std::process::id().to_string()).unwrap();
        let t = Instant::now();
        assert!(!wait_gone(&dir, Duration::from_millis(200)));
        assert!(t.elapsed() >= Duration::from_millis(200));
        std::fs::write(owner_file(&dir), "gone").unwrap();
        assert!(wait_gone(&dir, Duration::from_secs(5)) && !owner_file(&dir).exists());
        assert!(wait_gone(&dir, Duration::from_secs(5)));
        let _ = std::fs::remove_dir_all(dir);
    }

    #[test]
    fn chips_of_a_description() {
        let d = json!({"mcus": [{"name": "mcu", "serial": "/dev/ttyS2", "firmware": "mcu0.bin"},
                                {"name": "bed", "serial": "/dev/ttyS4", "firmware": "noz0.bin", "stand_in": {"of": "nozzle", "as": "bed0-standin.bin"}}]});
        let c = chips(&d).unwrap();
        assert_eq!((c[1].uart, c[1].firmware.as_str(), c[1].stand_in_as.as_deref()), (4, "noz0.bin", Some("bed0-standin.bin")));
        assert!(chips(&json!({"mcus": []})).is_err());
    }

    /// The Ingenic boards' development services: the shell on a spare UART the device tree has
    /// on (the Nebula Pad's ttyS5, the K1's ttyS3), adb forwarded on the printer's own -nic.
    #[test]
    fn ingenic_development_command_lines() {
        let run = Path::new("/run/x");
        let mut ends = Endpoints::new(run);
        let nebula = Board::by_id("nebula").unwrap();
        assert!(nebula.adb_on_network() && nebula.adb() == Some(("", 5555)) && nebula.adb_arch() == Some("mips"));
        let chips = [chip(0, "mcu", 1)];
        let settings = json!({"network": "wifi", "shell": true, "adb": true});
        let (machine, args) = board_args(&nebula, &BoardStart { name: "KE", dir: Path::new("/m"), image: Path::new("/m/disk.img"), settings: &settings,
                                                                net_port: Some(8401), net_more: &[], adb_port: Some(5557), chips: &chips, unwired: &[] }, &mut ends);
        assert_eq!(machine, "nebula,rotate=90");
        assert_eq!(line(&args),
                   "-M nebula,rotate=90 -accel tcg,tb-size=1024 -name scribbler: KE -drive file=/m/disk.img,format=raw,if=sd,cache=writeback \
                    -display none -vnc unix:vnc.sock -chardev socket,id=console,path=console.sock,server=on,wait=off,logfile=console.log -serial chardev:console -serial null -serial unix:pad-mcu.sock -serial null -serial null \
                    -chardev socket,id=shell,path=shell.sock,server=on,wait=off,logfile=shell.log -serial chardev:shell -serial null -serial null -serial null -serial null \
                    -monitor unix:pad-mon.sock,server=on,wait=off -qmp unix:pad-qmp.sock,server=on,wait=off \
                    -nic user,hostfwd=tcp:127.0.0.1:8401-:80,hostfwd=tcp:127.0.0.1:8402-:9999,hostfwd=tcp:127.0.0.1:8403-:4408,hostfwd=tcp:127.0.0.1:8404-:7125,hostfwd=tcp:127.0.0.1:5557-:5555");
        // without a network there is nothing to forward it on: no adapter is added for it
        let settings = json!({"network": "none", "adb": true});
        let (_, args) = board_args(&nebula, &BoardStart { name: "KE", dir: Path::new("/m"), image: Path::new("/m/disk.img"), settings: &settings,
                                                          net_port: None, net_more: &[], adb_port: Some(5557), chips: &chips, unwired: &[] }, &mut ends);
        assert!(line(&args).ends_with("-qmp unix:pad-qmp.sock,server=on,wait=off -nic none"), "{}", line(&args));
        // a printer made without them: as before
        let settings = json!({"network": "wifi"});
        let (_, args) = board_args(&nebula, &BoardStart { name: "KE", dir: Path::new("/m"), image: Path::new("/m/disk.img"), settings: &settings,
                                                          net_port: Some(8401), net_more: &[], adb_port: None, chips: &chips, unwired: &[] }, &mut ends);
        assert!(!line(&args).contains("5555") && !line(&args).contains("shell"));

        let k1 = Board::by_id("k1").unwrap();
        let chips = [chip(0, "mcu", 1), chip(1, "nozzle_mcu", 7), chip(2, "leveling_mcu", 9)];
        let settings = json!({"network": "ethernet", "shell": "on", "adb": true});
        let (machine, args) = board_args(&k1, &BoardStart { name: "K1", dir: Path::new("/m"), image: Path::new("/m/disk.img"), settings: &settings,
                                                            net_port: Some(8405), net_more: &[], adb_port: Some(5555), chips: &chips, unwired: &[] }, &mut ends);
        assert_eq!(machine, "k1,ethernet=on");
        let l = line(&args);
        assert!(l.contains("-serial chardev:console -serial null -serial unix:pad-mcu.sock \
                            -chardev socket,id=shell,path=shell.sock,server=on,wait=off,logfile=shell.log -serial chardev:shell -serial null -serial null -serial null \
                            -serial unix:pad-nozzle_mcu.sock -serial null -serial unix:pad-leveling_mcu.sock -monitor"), "{l}");
        assert!(l.ends_with("hostfwd=tcp:127.0.0.1:8408-:7125,hostfwd=tcp:127.0.0.1:5555-:5555") && !l.contains("usb-net") && !l.contains("-netdev"), "{l}");
        // Ethernet and Wi-Fi at once (the K1 Max): each its own network, the forwards (adb's too) on
        // Ethernet's to begin with, the fault and trace as on Ethernet, a monitor for moving them
        assert!(k1.network_pair("both") == Some(("ethernet", "wifi", "user,model=x2000-wifi,net=10.0.3.0/24")) && k1.network_pair("ethernet").is_none());
        let settings = json!({"network": "both", "adb": true, "eth_fault": "pb28_phy_wedge"});
        let (machine, args) = board_args(&k1, &BoardStart { name: "K1", dir: Path::new("/m"), image: Path::new("/m/disk.img"), settings: &settings,
                                                            net_port: Some(8405), net_more: &[(4409, 8701)], adb_port: Some(5555), chips: &chips, unwired: &[] }, &mut ends);
        assert_eq!(machine, "k1,ethernet=on,eth-phy-power=PB28,eth-phy-wedge=on");
        assert!(line(&args).ends_with("-nic user,model=npcm-gmac,id=ethernet,hostfwd=tcp:127.0.0.1:8405-:80,hostfwd=tcp:127.0.0.1:8406-:9999,hostfwd=tcp:127.0.0.1:8407-:4408,\
                                       hostfwd=tcp:127.0.0.1:8408-:7125,hostfwd=tcp:127.0.0.1:8701-:4409,hostfwd=tcp:127.0.0.1:5555-:5555 \
                                       -nic user,model=x2000-wifi,net=10.0.3.0/24,id=wifi -qmp unix:pad-net.sock,server=on,wait=off"), "{}", line(&args));
    }
}

/// A file a developer may put into a printer's directory to try filament units the printer's
/// model is not sold with (does a K3 know a filament box on its line?). While it is there its
/// text is the emulator's description of the units (the lines of creality_cfs.c,
/// creality_nano.c and t113_rs485.c: box, slot, unit, inlet, boot, tag ...) at every start, in
/// place of the one made from the settings, and the simulated machine is coupled to them
/// (`Machine::box_member`). No setting, no command and no window knows of it: take the file
/// away (and cfs-state.txt, which then holds the test's units) to have the printer as before.
pub const UNITS_TEST: &str = "units-test.txt";

/// The test file's text, if the printer's directory has one.
pub fn units_test(dir: &Path) -> Option<String> {
    std::fs::read_to_string(dir.join(UNITS_TEST)).ok()
}
