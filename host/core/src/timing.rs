//! Time on this computer: fine timers on Windows for as long as a printer runs, and
//! `scribbler timing`, which measures what the emulators' timing rests on.
//!
//! Windows keeps time for waits by a clock tick: 15.6 ms unless a program asks for a finer one
//! (1 ms), and a wait ends at a tick. Windows 11 may also ignore that request for a program
//! without a visible window, and run such a program at "efficiency" speed. The emulators ask and
//! decline for themselves (the patch's os-win32.c); `fine_timers` does it for this program - the
//! printer's run process, which carries every byte between Klipper and the chips, and the window.
//! macOS puts waits off by who started the program (timing_macos.rs): `fine_timers` asks it not
//! to, and `scribbler timing` measures each way of asking. Nothing here does anything on Linux.

use anyhow::{bail, Context, Result};
use std::io::{Read, Write};
use std::time::{Duration, Instant};

#[cfg(windows)]
mod win {
    use std::ffi::c_void;
    pub type Handle = *mut c_void;
    #[link(name = "winmm")]
    extern "system" {
        pub fn timeBeginPeriod(ms: u32) -> u32;
        pub fn timeEndPeriod(ms: u32) -> u32;
    }
    #[link(name = "kernel32")]
    extern "system" {
        pub fn GetCurrentProcess() -> Handle;
        pub fn SetProcessInformation(process: Handle, class: i32, info: *mut c_void, size: u32) -> i32;
        pub fn Sleep(ms: u32);
        pub fn CreateWaitableTimerExW(attributes: *const c_void, name: *const u16, flags: u32, access: u32) -> Handle;
        pub fn SetWaitableTimer(timer: Handle, due: *const i64, period: i32, routine: *const c_void, arg: *const c_void, resume: i32) -> i32;
        pub fn WaitForSingleObject(handle: Handle, ms: u32) -> u32;
        pub fn CloseHandle(handle: Handle) -> i32;
    }
    #[link(name = "ntdll")]
    extern "system" {
        /// (the coarsest, the finest, the one in force; in 100 ns)
        pub fn NtQueryTimerResolution(coarsest: *mut u32, finest: *mut u32, current: *mut u32) -> i32;
    }

    /// ProcessPowerThrottling: the execution-speed and timer-resolution bits under this program's
    /// control and off. Windows 10 knows the first only and refuses the pair.
    pub fn decline_throttling() -> bool {
        #[repr(C)]
        struct Throttling {
            version: u32,
            control: u32,
            state: u32,
        }
        let mut t = Throttling { version: 1, control: 0x1 | 0x4, state: 0 };
        let size = std::mem::size_of::<Throttling>() as u32;
        unsafe {
            if SetProcessInformation(GetCurrentProcess(), 4, &mut t as *mut _ as *mut c_void, size) != 0 {
                return true;
            }
            t.control = 0x1;
            SetProcessInformation(GetCurrentProcess(), 4, &mut t as *mut _ as *mut c_void, size) != 0
        }
    }

    /// The clock tick in force, in milliseconds.
    pub fn tick_ms() -> Option<(f64, f64, f64)> {
        let (mut coarsest, mut finest, mut current) = (0u32, 0u32, 0u32);
        (unsafe { NtQueryTimerResolution(&mut coarsest, &mut finest, &mut current) } == 0)
            .then_some((coarsest as f64 / 1e4, finest as f64 / 1e4, current as f64 / 1e4))
    }

    /// A high-resolution waitable timer (Windows 10 1803 and later): a wait that ends when asked,
    /// whatever the tick.
    pub struct Timer(Handle);
    impl Timer {
        pub fn new() -> Option<Timer> {
            let h = unsafe { CreateWaitableTimerExW(std::ptr::null(), std::ptr::null(), 0x2, 0x1f0003) };
            (!h.is_null()).then_some(Timer(h))
        }
        pub fn sleep(&self, d: std::time::Duration) {
            let due = -((d.as_nanos() / 100).max(1) as i64);
            unsafe {
                if SetWaitableTimer(self.0, &due, 0, std::ptr::null(), std::ptr::null(), 0) != 0 {
                    WaitForSingleObject(self.0, u32::MAX);
                }
            }
        }
    }
    impl Drop for Timer {
        fn drop(&mut self) {
            unsafe { CloseHandle(self.0) };
        }
    }
}

/// Held for as long as timers must be fine (a printer runs): see `fine_timers`.
pub struct FineTimers {
    #[allow(dead_code)]
    asked: bool,
    #[cfg(target_os = "macos")]
    _mac: crate::timing_macos::Fine,
}

/// On Windows: asks for the 1 ms clock tick and declines Windows 11's throttling of programs
/// without a visible window, until the answer is dropped. On macOS: this process's timers not
/// put off and no nap (timing_macos.rs `fine`). On Linux: nothing.
pub fn fine_timers() -> FineTimers {
    #[cfg(windows)]
    {
        win::decline_throttling();
        FineTimers { asked: unsafe { win::timeBeginPeriod(1) } == 0 }
    }
    #[cfg(target_os = "macos")]
    {
        FineTimers { asked: false, _mac: crate::timing_macos::fine() }
    }
    #[cfg(not(any(windows, target_os = "macos")))]
    FineTimers { asked: false }
}

impl Drop for FineTimers {
    fn drop(&mut self) {
        #[cfg(windows)]
        if self.asked {
            unsafe { win::timeEndPeriod(1) };
        }
    }
}

// ---- `scribbler timing` ----

const ASKED_US: [u64; 5] = [250, 1000, 2000, 5000, 8000];

/// (mean, longest) of `n` sleeps of `asked`, in milliseconds.
fn sleeps(n: usize, sleep: &dyn Fn()) -> (f64, f64) {
    let mut worst = 0f64;
    let start = Instant::now();
    for _ in 0..n {
        let t = Instant::now();
        sleep();
        worst = worst.max(t.elapsed().as_secs_f64() * 1e3);
    }
    (start.elapsed().as_secs_f64() * 1e3 / n as f64, worst)
}

fn sleep_row(out: &mut String, name: &str, sleep: &dyn Fn(Duration)) {
    out.push_str(&format!("  {name:<34}"));
    for us in ASKED_US {
        let d = Duration::from_micros(us);
        let n = (150_000 / us.max(1000)).clamp(15, 100) as usize;
        let (mean, worst) = sleeps(n, &|| sleep(d));
        out.push_str(&format!(" {:>13}", format!("{mean:.2}/{worst:.2}")));
    }
    out.push('\n');
}

/// A thread that marks the time every millisecond, as each emulator's does for the others to see
/// that it runs (the stall watch: silent for 8 ms counts as stalled). Two seconds of it.
fn beat_row(out: &mut String, name: &str, sleep: &dyn Fn(Duration)) {
    let (mut worst, mut over, mut n) = (0f64, 0, 0);
    let start = Instant::now();
    let mut last = start;
    while start.elapsed() < Duration::from_secs(2) {
        sleep(Duration::from_millis(1));
        let now = Instant::now();
        let gap = (now - last).as_secs_f64() * 1e3;
        worst = worst.max(gap);
        over += (gap > 8.0) as u32;
        n += 1;
        last = now;
    }
    out.push_str(&format!("  {name:<34} {:>8.2} {worst:>8.2} {over:>8}\n", start.elapsed().as_secs_f64() * 1e3 / n as f64));
}

/// Messages there and back over a connection on this computer: (a second's worth, the mean and the
/// longest in milliseconds). `split`: each message written in two pieces, as an emulated serial
/// port writes a message byte by byte.
fn trips<S: Read + Write + Send + 'static>(mut near: S, mut far: S, split: bool) -> (f64, f64, f64) {
    let echo = std::thread::spawn(move || {
        let mut m = [0u8; 16];
        while far.read_exact(&mut m).is_ok() {
            if split {
                let _ = far.write_all(&m[..1]).and_then(|_| far.write_all(&m[1..]));
            } else if far.write_all(&m).is_err() {
                break;
            }
        }
    });
    let (mut n, mut worst) = (0u32, 0f64);
    let start = Instant::now();
    let mut m = [0x55u8; 16];
    while n < 3000 && start.elapsed() < Duration::from_millis(1500) {
        let t = Instant::now();
        let sent = if split { near.write_all(&m[..1]).and_then(|_| near.write_all(&m[1..])) } else { near.write_all(&m) };
        if sent.is_err() || near.read_exact(&mut m).is_err() {
            break;
        }
        worst = worst.max(t.elapsed().as_secs_f64() * 1e3);
        n += 1;
    }
    let took = start.elapsed().as_secs_f64();
    drop(near);
    let _ = echo.join();
    (n as f64 / took.max(1e-9), took * 1e3 / n.max(1) as f64, worst)
}

fn tcp_pair(nodelay: bool) -> Result<(std::net::TcpStream, std::net::TcpStream)> {
    let l = std::net::TcpListener::bind(("127.0.0.1", 0))?;
    let near = std::net::TcpStream::connect(l.local_addr()?)?;
    let far = l.accept()?.0;
    near.set_nodelay(nodelay)?;
    far.set_nodelay(nodelay)?;
    Ok((near, far))
}

fn trips_row(out: &mut String, name: &str, t: (f64, f64, f64)) {
    out.push_str(&format!("  {name:<46} {:>10.0} {:>9.3} {:>9.3}\n", t.0, t.1, t.2));
}

/// The part without emulators: what this computer's waits and local connections are like.
fn probe(out: &mut String) -> Result<()> {
    let head = |out: &mut String| {
        out.push_str(&format!("  {:<34}", "asked for (ms)"));
        for us in ASKED_US {
            out.push_str(&format!(" {:>13}", us as f64 / 1e3));
        }
        out.push('\n');
    };
    out.push_str("Sleeps: how long a sleep of the time asked for takes, mean/longest in ms\n");
    head(out);
    #[cfg(windows)]
    let (mut beats, timer) = (String::new(), win::Timer::new());
    #[cfg(windows)]
    {
        // Sleep() takes whole milliseconds, as the emulators' main loop did: 0.25 ms is asked as 1
        let plain = |d: Duration| unsafe { win::Sleep(d.as_micros().div_ceil(1000) as u32) };
        let tick = |what: &str| match win::tick_ms() {
            Some((coarsest, finest, now)) => format!("clock tick {what}: {now:.3} ms (this computer's coarsest {coarsest:.3}, finest {finest:.3})\n"),
            None => format!("clock tick {what}: not told\n"),
        };
        let before = tick("as this program found it");
        sleep_row(out, "Sleep(), tick as found", &plain);
        beat_row(&mut beats, "Sleep(1), tick as found", &plain);
        let fine = fine_timers();
        sleep_row(out, "Sleep(), 1 ms tick asked for", &plain);
        beat_row(&mut beats, "Sleep(1), 1 ms tick asked for", &plain);
        match &timer {
            Some(t) => {
                sleep_row(out, "high-resolution timer", &|d| t.sleep(d));
                beat_row(&mut beats, "high-resolution timer, 1 ms", &|d| t.sleep(d));
            }
            None => out.push_str("  high-resolution timer                 none on this Windows (before 10 1803)\n"),
        }
        sleep_row(out, "this program's own sleep", &|d| std::thread::sleep(d));
        out.push_str(&before);
        out.push_str(&tick("with the 1 ms tick asked for"));
        out.push_str(&format!("Windows 11's throttling of programs without a window declined: {}\n", if win::decline_throttling() { "yes" } else { "no (refused, or not this Windows)" }));
        drop(fine);
    }
    #[cfg(not(windows))]
    let mut beats = String::new();
    #[cfg(not(any(windows, target_os = "macos")))]
    {
        sleep_row(out, "sleep", &|d| std::thread::sleep(d));
        beat_row(&mut beats, "sleep of 1 ms", &|d| std::thread::sleep(d));
    }
    // each way of waiting that macOS has, as found and as asked for (the same names in both tables)
    #[cfg(target_os = "macos")]
    crate::timing_macos::ways(out, &mut beats, sleep_row, beat_row);
    out.push_str("\nA thread marking the time every millisecond for 2 s (the emulators' sign of life; silent 8 ms = \"stalled\")\n");
    out.push_str(&format!("  {:<34} {:>8} {:>8} {:>8}\n", "", "mean ms", "longest", "over 8"));
    out.push_str(&beats);

    out.push_str("\nMessages of 16 bytes there and back on this computer (what a serial line between emulators costs)\n");
    out.push_str(&format!("  {:<46} {:>10} {:>9} {:>9}\n", "", "a second", "mean ms", "longest"));
    #[cfg(unix)]
    {
        let (a, b) = std::os::unix::net::UnixStream::pair()?;
        trips_row(out, "Unix socket (Linux and macOS use these)", trips(a, b, false));
        let (a, b) = std::os::unix::net::UnixStream::pair()?;
        trips_row(out, "Unix socket, written in two pieces", trips(a, b, true));
    }
    let (a, b) = tcp_pair(true)?;
    trips_row(out, "TCP 127.0.0.1, no delay (Windows uses these)", trips(a, b, false));
    let (a, b) = tcp_pair(true)?;
    trips_row(out, "TCP, no delay, written in two pieces", trips(a, b, true));
    let (a, b) = tcp_pair(false)?;
    trips_row(out, "TCP, delay allowed (as before), two pieces", trips(a, b, true));
    Ok(())
}

// ---- with emulators ----

/// The benchmark's guest: tools/bench/guest.c as built by tools/bench/build.sh (a program of
/// this project's own for the emulated controller chip; no maker's firmware).
const GUEST: &[u8] = include_bytes!("../../../tools/bench/bench-guest.bin");
const GUEST_HZ: f64 = 120e6;
const GUEST_TICKS: f64 = 2000.0;

struct Line(Box<dyn crate::qmp::Stream>);

impl Line {
    /// One byte to the chip; its cycle counter and its count of timer interrupts back.
    fn ask(&mut self) -> Result<(u32, u32)> {
        let mut m = [0u8; 9];
        self.0.write_all(b"c")?;
        self.0.read_exact(&mut m).context("the chip's emulator does not answer")?;
        if m[0] != b'c' {
            bail!("the chip's emulator answered something else");
        }
        Ok((u32::from_le_bytes(m[1..5].try_into().unwrap()), u32::from_le_bytes(m[5..9].try_into().unwrap())))
    }
}

struct Kill(Vec<std::process::Child>);

impl Drop for Kill {
    fn drop(&mut self) {
        for c in &mut self.0 {
            let _ = c.kill();
            let _ = c.wait();
        }
    }
}

fn field<'a>(state: &'a str, key: &str) -> Option<&'a str> {
    state.split(' ').find_map(|w| w.strip_prefix(key))
}

/// Two chips' emulators as a printer's are started - one description, a shared world and clock,
/// counted time - with the guest above; `secs` seconds of them at rest, then two seconds of
/// messages. A row of the table.
fn emulators(out: &mut String, name: &str, guest: &[u8], secs: u64, env: &[(&str, &str)]) -> Result<()> {
    static RUNS: std::sync::atomic::AtomicU32 = std::sync::atomic::AtomicU32::new(0);
    let run = std::env::temp_dir().join(format!("scribbler-timing-{}-{}", std::process::id(), RUNS.fetch_add(1, std::sync::atomic::Ordering::SeqCst)));
    std::fs::create_dir_all(&run)?;
    let result = (|| -> Result<()> {
        std::fs::write(run.join("printer.json"), r#"{"name": "timing", "mcus": [{"name": "a"}, {"name": "b"}]}"#)?;
        std::fs::write(run.join("guest.bin"), guest)?;
        let mut ends = crate::qmp::Endpoints::new(&run);
        let mut kill = Kill(Vec::new());
        for (i, chip) in ["a", "b"].iter().enumerate() {
            let mut c = crate::runner::emulator("qemu-system-arm", &run)?;
            c.args(["-display", "none", "-icount", "shift=3,sleep=on,align=on", "-M"])
                .arg(format!("printer-boards,desc=printer.json,chip={i},world=world"))
                .args(["-kernel", "guest.bin", "-monitor", "none", "-serial"])
                .arg(ends.get(chip).qemu_server())
                .arg("-qmp")
                .arg(ends.get(&format!("{chip}-qmp")).qemu_server())
                .env("SCRIBBLER_CLOCK_FILE", run.join("clock"))
                .env_remove("SCRIBBLER_MAC_TIMING")
                .env_remove("SCRIBBLER_STALL_WATCH")
                .envs(env.iter().copied())
                .stdout(std::process::Stdio::null())
                .stderr(std::fs::File::create(run.join(format!("{chip}.err")))?);
            kill.0.push(c.spawn().context("starting qemu-system-arm")?);
        }
        let connect = |e: &crate::qmp::Endpoint, kill: &mut Kill| -> Result<Line> {
            let start = Instant::now();
            loop {
                if let Ok(s) = e.connect() {
                    s.set_timeout(Some(Duration::from_secs(5)))?;
                    return Ok(Line(s));
                }
                if let Some(c) = kill.0.iter_mut().find_map(|c| c.try_wait().ok().flatten()) {
                    let said: String = ["a", "b"].iter().filter_map(|n| std::fs::read_to_string(run.join(format!("{n}.err"))).ok()).collect();
                    bail!("an emulator ended at once ({c}): {}", said.trim());
                }
                if start.elapsed() > Duration::from_secs(20) {
                    bail!("the emulators' serial lines did not come up");
                }
                std::thread::sleep(Duration::from_millis(100));
            }
        };
        let mut lines = [connect(&ends.get("a"), &mut kill)?, connect(&ends.get("b"), &mut kill)?];
        let qmp = ends.get("a-qmp");
        std::thread::sleep(Duration::from_millis(1500)); // the chips' watch of each other begins a second after the start
        // at rest: each chip's clock against this computer's, and what the emulators say of themselves
        // (the cycle counter wraps every 35.8 s: summed from one reading to the next)
        let mut first = Vec::new();
        let mut last = Vec::new();
        for l in &mut lines {
            let (cyc, ticks) = l.ask()?;
            first.push((Instant::now(), ticks));
            last.push((cyc, 0u64, Instant::now()));
        }
        let (mut behind_sum, mut behind_max, mut factor_sum, mut factor_max, mut slowed, mut n) = (0f64, 0f64, 0f64, 0f64, 0u32, 0u32);
        // who asks for the factor: the lag control ("slowed="), the chips' watch of deadlines and of each other ("deadlines=")
        let (mut lag_sum, mut watch_sum) = (0f64, 0f64);
        let start = Instant::now();
        while start.elapsed() < Duration::from_secs(secs) {
            std::thread::sleep(Duration::from_millis(100));
            for (l, at) in lines.iter_mut().zip(&mut last) {
                let (cyc, _) = l.ask()?;
                *at = (cyc, at.1 + cyc.wrapping_sub(at.0) as u64, Instant::now());
            }
            let state = crate::qmp::ask(&qmp, "qom-get", serde_json::json!({ "path": "/machine", "property": "state" }))?;
            let state = state.as_str().unwrap_or_default();
            let behind = field(state, "behind=").map(|b| b.trim_end_matches("ms").split('/').filter_map(|x| x.parse::<f64>().ok()).fold(0f64, f64::max));
            let factor = field(state, "factor=").and_then(|f| f.parse::<f64>().ok());
            let (Some(behind), Some(factor)) = (behind, factor) else { bail!("the emulator's state has no \"behind\" and \"factor\": {state}") };
            behind_sum += behind;
            behind_max = behind_max.max(behind);
            factor_sum += factor;
            factor_max = factor_max.max(factor);
            slowed += (factor > 1.005) as u32;
            lag_sum += field(state, "slowed=").and_then(|f| f.parse::<f64>().ok()).unwrap_or(1.0);
            watch_sum += field(state, "deadlines=").map(|d| d.split('/').filter_map(|x| x.parse::<f64>().ok()).fold(1f64, f64::max)).unwrap_or(1.0);
            n += 1;
        }
        let (mut rate, mut tick_rate) = (Vec::new(), Vec::new());
        for ((l, (t0, ticks0)), at) in lines.iter_mut().zip(&first).zip(&last) {
            let (cyc, ticks) = l.ask()?;
            let chip_s = (at.1 + cyc.wrapping_sub(at.0) as u64) as f64 / GUEST_HZ;
            rate.push(chip_s / t0.elapsed().as_secs_f64());
            tick_rate.push(ticks.wrapping_sub(*ticks0) as f64 / chip_s / GUEST_TICKS);
        }
        // messages: one byte there, nine back, as fast as they go, for two seconds
        let (mut trips, mut worst) = (0u32, 0f64);
        let start = Instant::now();
        while start.elapsed() < Duration::from_secs(2) {
            let t = Instant::now();
            lines[0].ask()?;
            worst = worst.max(t.elapsed().as_secs_f64() * 1e3);
            trips += 1;
        }
        let per_s = trips as f64 / start.elapsed().as_secs_f64();
        out.push_str(&format!("  {name:<30} {:>7.4} {:>7.4} {:>7.4} {:>6.2} {:>6.2} {:>6.2} {:>6.2} {:>5.0}% {:>8.0} {:>7.3} {:>7.3}",
                              rate[0], rate[1], tick_rate[0].min(tick_rate[1]), behind_sum / n.max(1) as f64, behind_max,
                              factor_sum / n.max(1) as f64, factor_max, slowed as f64 * 100.0 / n.max(1) as f64, per_s, 1e3 / per_s, worst));
        if cfg!(target_os = "macos") {
            // (the emulators say each stall they saw end, and once if their new wait does not work)
            let said: String = ["a", "b"].iter().filter_map(|n| std::fs::read_to_string(run.join(format!("{n}.err"))).ok()).collect();
            out.push_str(&format!(" {:>6.2} {:>6.2} {:>6}{}", lag_sum / n.max(1) as f64, watch_sum / n.max(1) as f64, said.matches("stall at ").count(),
                                  if said.contains("did not end the main loop's wait") { "  (the new wait did not work: whole ms)" } else { "" }));
        }
        out.push('\n');
        Ok(())
    })();
    let _ = std::fs::remove_dir_all(&run);
    result
}

/// `scribbler timing [--emulators] [--seconds N] [--guest FILE]`: the tables, written as they are measured.
pub fn report(with_emulators: bool, secs: u64, guest: Option<&std::path::Path>, to: &mut dyn Write) -> Result<()> {
    let mut out = format!("scribbler {} timing on {} {}, {} processors\n\n", env!("CARGO_PKG_VERSION"), std::env::consts::OS, std::env::consts::ARCH,
                          std::thread::available_parallelism().map(|n| n.get()).unwrap_or(0));
    #[cfg(target_os = "macos")]
    out.push_str(&format!("{}\n", crate::timing_macos::describe()));
    probe(&mut out)?;
    let mut say = |out: &mut String| -> Result<()> {
        to.write_all(out.as_bytes())?;
        to.flush()?;
        out.clear();
        Ok(())
    };
    say(&mut out)?;
    if with_emulators {
        let guest = match guest {
            Some(p) => std::fs::read(p).with_context(|| format!("reading {}", p.display()))?,
            None => GUEST.to_vec(),
        };
        out.push_str(&format!("\nTwo chips' emulators at rest for {secs} s (a guest of our own that sleeps between timer interrupts 0.5 ms apart), then 2 s of messages\n"));
        out.push_str("  chip s / real s: the chips' clocks against this computer's (1 = real time); timers: interrupts counted / due;\n");
        out.push_str("  behind: how far the emulators say they are behind (over 1.5 ms slows the printer); factor: the slow-down in force\n");
        out.push_str(&format!("  {:<30} {:>7} {:>7} {:>7} {:>6} {:>6} {:>6} {:>6} {:>6} {:>8} {:>7} {:>7}\n", "", "chip a", "chip b", "timers", "behind", "max", "factor", "max", "slowed", "msgs/s", "mean ms", "longest"));
        if cfg!(target_os = "macos") {
            out.pop();
            out.push_str(&format!(" {:>6} {:>6} {:>6}\n", "by lag", "watch", "stalls"));
            out.push_str("  (by lag / watch: the factor asked for by the chips being behind / by their watch of each other; the letters: SCRIBBLER_MAC_TIMING, see README)\n");
        }
        say(&mut out)?;
        if cfg!(windows) {
            // the wait as it was before the fix, for comparison: whole milliseconds, to the clock's tick
            emulators(&mut out, "waits in whole ms (as before)", &guest, secs, &[("SCRIBBLER_HIRES_WAIT", "0")])?;
            say(&mut out)?;
            emulators(&mut out, "high-resolution waits", &guest, secs, &[])?;
        } else if cfg!(target_os = "macos") {
            // each part of what the emulators do about macOS's put-off waits by itself, then all; then the same
            // with the chips' watch of each other's sign of life on (it is off without Klipper: =2 has it on)
            let ways: [(&str, &str); 8] = [("as before (0)", "0"), ("threads user-initiated (i)", "i"), ("threads user-interactive (q)", "q"),
                ("task's tiers best (t)", "t"), ("activity (a)", "a"), ("waits that end when asked (w)", "w"), ("all (itawr)", "itawr"),
                ("as started (wr)", "")];
            for (name, parts) in ways {
                let env: &[(&str, &str)] = if parts.is_empty() { &[] } else { &[("SCRIBBLER_MAC_TIMING", parts)] };
                if let Err(e) = emulators(&mut out, name, &guest, secs, env) {
                    out.push_str(&format!("  {name:<30} failed: {e:#}\n"));
                }
                say(&mut out)?;
            }
            for (name, parts) in [("stall watch on: as before (0)", "0"), ("stall watch on: w", "w"), ("stall watch on: all (itawr)", "itawr"), ("stall watch on: as started", "")] {
                let both = [("SCRIBBLER_MAC_TIMING", parts), ("SCRIBBLER_STALL_WATCH", "2")];
                if let Err(e) = emulators(&mut out, name, &guest, secs, if parts.is_empty() { &both[1..] } else { &both[..] }) {
                    out.push_str(&format!("  {name:<30} failed: {e:#}\n"));
                }
                say(&mut out)?;
            }
        } else {
            emulators(&mut out, "as a printer's are started", &guest, secs, &[])?;
        }
        say(&mut out)?;
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn the_probe_fills_its_tables() {
        let mut out = String::new();
        probe(&mut out).unwrap();
        assert!(out.contains("Sleeps:") && out.contains("TCP 127.0.0.1, no delay"), "{out}");
        assert!(out.lines().filter(|l| l.contains('/')).count() >= 1, "{out}");
    }

    #[test]
    fn the_guest_is_an_application_for_the_chip() {
        // the stack's top in the chip's memory, the entry in its flash behind the boot loader's place (Thumb)
        assert_eq!(u32::from_le_bytes(GUEST[0..4].try_into().unwrap()), 0x2001_0000);
        let entry = u32::from_le_bytes(GUEST[4..8].try_into().unwrap());
        assert!((0x0800_3000..0x0800_3000 + GUEST.len() as u32).contains(&entry) && entry & 1 == 1);
    }

    #[test]
    fn a_state_line_is_read() {
        let s = "x=1.0 behind=0.2/1.7ms slowed=1.06 factor=1.06 board=0%busy/1.00";
        assert_eq!(field(s, "behind="), Some("0.2/1.7ms"));
        assert_eq!(field(s, "factor="), Some("1.06"));
    }
}
