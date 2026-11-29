//! Keeps a started printer together: one emulator for the SoC's board and one for each
//! microcontroller, all on the same simulated machine, joined by their serial lines.
//!
//! This is what `nocry-vm run <printer>` does, in a process of its own, so that a printer goes
//! on running when the window that started it is closed. In the run directory it leaves:
//! printer.json (the description in use), console.log (the board's serial console), for each
//! chip <name>.err and tap-<name>.log (what passed between Klipper and the chip), motion.log
//! (where the axes were, as counted from the step pulses), and the emulators' sockets
//! (`qmp::Endpoints`).

use crate::machine::Machine;
use crate::qmp::{Endpoint, Endpoints, Qmp, Stream};
use anyhow::{anyhow, bail, Context, Result};
use serde_json::Value;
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

pub struct Chip {
    pub n: usize,
    pub name: String,
    pub firmware: String,
    /// which of the SoC's UARTs it is on
    pub uart: u32,
}

pub fn chips(desc: &Value) -> Result<Vec<Chip>> {
    let mut out = Vec::new();
    for (n, m) in desc["mcus"].as_array().into_iter().flatten().enumerate() {
        let name = m["name"].as_str().unwrap_or("mcu").to_string();
        let Some(firmware) = m["firmware"].as_str() else { bail!("chip \"{name}\": no firmware") };
        let serial = m["serial"].as_str().unwrap_or("");
        let Some(uart) = serial.strip_prefix("/dev/ttyS").and_then(|u| u.parse().ok()) else {
            bail!("chip \"{name}\": not on one of the SoC's UARTs ({serial})");
        };
        out.push(Chip { n, name, firmware: firmware.to_string(), uart });
    }
    if out.is_empty() {
        bail!("the printer's description names no microcontroller");
    }
    Ok(out)
}

fn emulator(name: &str, run: &Path) -> Result<Command> {
    let mut c = Command::new(crate::paths::emulator(name)?);
    c.current_dir(run).stdin(Stdio::null());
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
    std::thread::spawn(move || {
        let out = std::sync::Arc::new(std::sync::Mutex::new(File::create(&log).ok()));
        while let Ok(pad) = l.accept() {
            let mcu = loop {
                match chip.connect() {
                    Ok(s) => break s,
                    Err(_) => std::thread::sleep(Duration::from_millis(200)),
                }
            };
            let pump = move |mut from: Box<dyn Stream>, mut to: Box<dyn Stream>, mark: char, out: std::sync::Arc<std::sync::Mutex<Option<File>>>| {
                let mut buf = [0u8; 4096];
                loop {
                    let n = match from.read(&mut buf) {
                        Ok(0) | Err(_) => break,
                        Ok(n) => n,
                    };
                    if to.write_all(&buf[..n]).is_err() {
                        break;
                    }
                    if let Some(f) = out.lock().unwrap().as_mut() {
                        let _ = writeln!(f, "{:.6} {mark} {}", t0.elapsed().as_secs_f64(), crate::proto::hex(&buf[..n]));
                    }
                }
                from.shutdown();
                to.shutdown();
            };
            let (Ok(pad2), Ok(mcu2)) = (pad.try_clone_box(), mcu.try_clone_box()) else { continue };
            let o = out.clone();
            let back = std::thread::spawn(move || pump(mcu2, pad2, '<', o));
            pump(pad, mcu, '>', out.clone());
            let _ = back.join();
        }
    });
    Ok(())
}

/// Writes down where the first chip's emulator says the axes are: lines of
/// "ms x y z e hotend bed". While nothing moves, one line a second is enough.
fn record_motion(from: Endpoint, log: std::path::PathBuf) {
    std::thread::spawn(move || {
        let Ok(mut out) = File::create(&log) else { return };
        loop {
            let Ok(s) = from.connect() else {
                std::thread::sleep(Duration::from_millis(500));
                continue;
            };
            let mut last = String::new();
            let mut last_ms = 0.0;
            for line in BufReader::new(s).lines() {
                let Ok(line) = line else { break };
                let Some((ms, rest)) = line.split_once(' ') else { continue };
                let ms: f64 = ms.parse().unwrap_or(0.0);
                // the temperatures at the end change all the time; the place does not
                let place = rest.rsplitn(3, ' ').nth(2).unwrap_or(rest);
                if place == last && ms - last_ms < 1000.0 && ms >= last_ms {
                    continue;
                }
                last = place.to_string();
                last_ms = ms;
                let _ = writeln!(out, "{line}");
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

/// Starts the printer's emulators and waits until the board's ends (it is switched off).
pub fn run(m: &Machine) -> Result<()> {
    catch_signals();
    let run = m.run_dir();
    std::fs::create_dir_all(&run)?;
    let desc: Value = serde_json::from_slice(&std::fs::read(m.dir.join("printer.json")).context("the printer has no description")?)?;
    std::fs::write(run.join("printer.json"), serde_json::to_vec_pretty(&desc)?)?;
    let chips = chips(&desc)?;
    let fw = m.dir.join("fw");
    let mut ends = Endpoints::new(&run);
    let mut children: Vec<Child> = Vec::new();
    let result = start(m, &desc, &chips, &fw, &run, &mut ends, &mut children);
    for c in children.iter_mut() {
        let _ = c.kill();
        let _ = c.wait();
    }
    if cfg!(unix) {
        for f in crate::cfg::matching(&run, "*.sock") {
            let _ = std::fs::remove_file(f);
        }
    } else {
        let _ = std::fs::remove_file(run.join("endpoints.json"));
    }
    result
}

fn start(m: &Machine, desc: &Value, chips: &[Chip], fw: &Path, run: &Path, ends: &mut Endpoints, children: &mut Vec<Child>) -> Result<()> {
    let setting = |key: &str, default: &str| -> String {
        match &m.meta["settings"][key] {
            Value::Number(n) => n.to_string(),
            Value::String(s) if !s.is_empty() => s.clone(),
            _ => default.to_string(),
        }
    };
    let slow = [("NOCRY_SLOW", setting("slow", "1")), ("NOCRY_BUSY_SLOW", setting("busy_slow", "2")),
                ("NOCRY_PROBE_SLOW", setting("probe_slow", "3")), ("NOCRY_LAG_SLOW", setting("lag_slow", "20"))];
    for f in ["world", "clock", "motion.log"] {
        let _ = std::fs::remove_file(run.join(f));
    }

    // One emulator for each chip, all on the same simulated printer (the file "world"). A chip's
    // clock is its count of instructions, held to real time. The first chip's emulator also
    // reports the motion.
    for c in chips {
        let mut cmd = emulator("qemu-system-arm", run)?;
        cmd.args(["-display", "none", "-icount", "shift=3,sleep=on,align=on"])
            .arg("-M").arg(format!("printer-boards,desc=printer.json,chip={},world=world", c.n))
            .arg("-kernel").arg(fw.join(&c.firmware))
            .arg("-serial").arg(ends.get(&c.name).qemu_server());
        if c.n == 0 {
            cmd.arg("-serial").arg(ends.get("motion").qemu_server());
        }
        cmd.arg("-monitor").arg(ends.get(&format!("{}-mon", c.name)).qemu_server())
            .arg("-qmp").arg(ends.get(&format!("{}-qmp", c.name)).qemu_server())
            .envs(slow.iter().map(|(k, v)| (*k, v.as_str())))
            .env("NOCRY_CLOCK_FILE", run.join("clock"))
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
    record_motion(ends.get("motion"), run.join("motion.log"));

    // The SoC's serial ports as its emulator takes them: the console first, then the other UARTs in order.
    let pad = m.pad();
    let console = if pad == "k1" { 2 } else { 4 };
    let mut board = pad.to_string();
    match m.meta["settings"]["rotate"].as_i64() {
        Some(r) => board += &format!(",rotate={r}"),
        None if pad == "nebula" => board += ",rotate=90",
        None => {}
    }
    let network = setting("network", "none");
    if network == "ethernet" {
        board += ",ethernet=on";
    }
    let mut cmd = emulator("qemu-system-mipsel", run)?;
    cmd.arg("-M").arg(&board)
        .arg("-accel").arg(format!("tcg,tb-size={}", setting("tb_size", "1024")))
        .arg("-name").arg(format!("nocry-vm: {}", m.name().replace(',', " ")))
        .arg("-drive").arg(format!("file={},format=raw,if=sd,cache=writeback", m.image().display().to_string().replace(',', ",,")))
        .args(["-display", "none"])
        .arg("-vnc").arg(match ends.get("vnc") {
            Endpoint::Unix(_) => "unix:vnc.sock".to_string(),
            Endpoint::Tcp(p) => format!("127.0.0.1:{}", p.saturating_sub(5900)),
        })
        .args(["-serial", "file:console.log"]);
    for u in 0..10 {
        if u == console {
            continue;
        }
        cmd.arg("-serial").arg(match chips.iter().find(|c| c.uart == u) {
            Some(c) => ends.get(&format!("pad-{}", c.name)).qemu_client(),
            None => "null".to_string(),
        });
    }
    cmd.arg("-monitor").arg(ends.get("pad-mon").qemu_server()).arg("-qmp").arg(ends.get("pad-qmp").qemu_server());
    if network == "none" {
        cmd.args(["-nic", "none"]);
    } else if let Some(p) = m.meta["net_port"].as_u64() {
        // the emulator's own little network; the printer's servers on ports of this computer
        let fwd: Vec<String> = crate::machine::GUEST_PORTS.iter().enumerate().map(|(i, g)| format!("hostfwd=tcp:127.0.0.1:{}-:{g}", p + i as u64)).collect();
        cmd.arg("-nic").arg(format!("user,{}", fwd.join(",")));
    }
    cmd.envs(slow.iter().map(|(k, v)| (*k, v.as_str())))
        .env("NOCRY_CLOCK_FILE", run.join("clock"))
        .stdout(Stdio::null())
        .stderr(File::create(run.join("pad.err"))?);
    ends.save()?;
    let _ = desc;
    children.push(cmd.spawn().context("starting the board's emulator")?);
    let at = children.len() - 1;
    println!("started: {} with {} chip(s)", board, chips.len());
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
        std::thread::sleep(Duration::from_millis(200));
    }
}
