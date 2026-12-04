//! macOS only: how this Mac times a program's waits, and what makes it keep to the time asked.
//!
//! macOS puts off the end of a wait ("timer coalescing") by a share of the time asked for. The
//! share goes by a tier that comes with the process - from whoever started it - and with the
//! thread: a launchd job's programs wait 8 times the time asked longer (1 ms asked: up to 9), an
//! application's in front a quarter of it; an application behind others or put down for a nap
//! falls to the slow tiers too. A printer's emulators sleep between timers a millisecond and less
//! apart, and take late wake-ups for a busy computer: they slow the printer's time, up to 20
//! times. `scribbler timing` shows here what this process was given and measures each way out;
//! `fine` is what the printer's run process takes of them (the emulators take theirs themselves:
//! qemu/hw/misc/scribbler_darwin.h).

use std::ffi::{c_char, c_int, c_void, CStr, CString};
use std::time::{Duration, Instant};

#[repr(C)]
struct Timebase {
    numer: u32,
    denom: u32,
}

#[repr(C)]
#[derive(Default)]
struct Kevent64 {
    ident: u64,
    filter: i16,
    flags: u16,
    fflags: u32,
    data: i64,
    udata: u64,
    ext: [u64; 2],
}

#[repr(C)]
struct ShortInfo {
    pid: u32,
    ppid: u32,
    pgid: u32,
    status: u32,
    comm: [c_char; 16],
    rest: [u32; 8],
}

#[repr(C)]
struct DispatchType {
    _opaque: [u8; 0],
}

extern "C" {
    static mach_task_self_: u32;
    static _dispatch_source_type_timer: DispatchType;
    fn mach_thread_self() -> u32;
    fn mach_absolute_time() -> u64;
    fn mach_wait_until(deadline: u64) -> c_int;
    fn mach_timebase_info(info: *mut Timebase) -> c_int;
    fn thread_policy_set(thread: u32, flavor: u32, info: *const i32, count: u32) -> c_int;
    fn thread_policy_get(thread: u32, flavor: u32, info: *mut i32, count: *mut u32, get_default: *mut c_int) -> c_int;
    fn task_policy_set(task: u32, flavor: u32, info: *const i32, count: u32) -> c_int;
    fn task_policy_get(task: u32, flavor: u32, info: *mut i32, count: *mut u32, get_default: *mut c_int) -> c_int;
    fn pthread_set_qos_class_self_np(class: u32, relative: c_int) -> c_int;
    fn qos_class_self() -> u32;
    fn qos_class_main() -> u32;
    fn kqueue() -> c_int;
    fn kevent64(kq: c_int, changes: *const Kevent64, nchanges: c_int, events: *mut Kevent64, nevents: c_int, flags: u32, timeout: *const libc::timespec) -> c_int;
    fn proc_pidinfo(pid: c_int, flavor: c_int, arg: u64, buffer: *mut c_void, size: c_int) -> c_int;
    fn sysctlbyname(name: *const c_char, old: *mut c_void, old_len: *mut usize, new: *const c_void, new_len: usize) -> c_int;
    fn dispatch_queue_create(label: *const c_char, attr: *const c_void) -> *mut c_void;
    fn dispatch_source_create(kind: *const DispatchType, handle: usize, mask: usize, queue: *mut c_void) -> *mut c_void;
    fn dispatch_source_set_timer(source: *mut c_void, start: u64, interval: u64, leeway: u64);
    fn dispatch_source_set_event_handler_f(source: *mut c_void, handler: extern "C" fn(*mut c_void));
    fn dispatch_set_context(object: *mut c_void, context: *mut c_void);
    fn dispatch_resume(object: *mut c_void);
    fn dispatch_time(when: u64, delta: i64) -> u64;
    fn dispatch_semaphore_create(value: isize) -> *mut c_void;
    fn dispatch_semaphore_signal(sem: *mut c_void) -> isize;
    fn dispatch_semaphore_wait(sem: *mut c_void, timeout: u64) -> isize;
}

const QOS_USER_INTERACTIVE: u32 = 0x21;
const QOS_USER_INITIATED: u32 = 0x19;
const THREAD_EXTENDED_POLICY: u32 = 1;
const THREAD_TIME_CONSTRAINT_POLICY: u32 = 2;
const THREAD_LATENCY_QOS_POLICY: u32 = 7;
const THREAD_THROUGHPUT_QOS_POLICY: u32 = 8;
const TASK_CATEGORY_POLICY: u32 = 1;
const TASK_BASE_QOS_POLICY: u32 = 8;
const TASK_OVERRIDE_QOS_POLICY: u32 = 9;
const LATENCY_QOS_TIER_0: i32 = (0xFF << 16) | 1;
const THROUGHPUT_QOS_TIER_0: i32 = (0xFE << 16) | 1;
const EVFILT_TIMER: i16 = -7;
const EV_ADD: u16 = 0x1;
const EV_DELETE: u16 = 0x2;
const EV_ONESHOT: u16 = 0x10;
const NOTE_NSECONDS: u32 = 0x4;
const NOTE_LEEWAY: u32 = 0x10;
const NOTE_CRITICAL: u32 = 0x20;
const PRIO_DARWIN_THREAD: c_int = 3;
const PRIO_DARWIN_PROCESS: c_int = 4;
const PROC_PIDT_SHORTBSDINFO: c_int = 13;
const DISPATCH_TIMER_STRICT: usize = 1;

fn qos_name(class: u32) -> String {
    match class {
        0x21 => "user interactive".into(),
        0x19 => "user initiated".into(),
        0x15 => "default".into(),
        0x11 => "utility".into(),
        0x09 => "background".into(),
        0 => "none given".into(),
        other => format!("{other:#x}"),
    }
}

/// A timer or throughput tier as the kernel's headers number them (0: none given; 0xFF0001 is tier 0).
fn tier(v: i32) -> String {
    match v {
        0 => "none given".into(),
        v if (v >> 16) == 0xFF || (v >> 16) == 0xFE => format!("tier {}", (v & 0xFFFF) - 1),
        v => format!("{v:#x}"),
    }
}

fn role_name(role: i32) -> String {
    match role {
        -1 => "being reniced".into(),
        0 => "unspecified (not an application)".into(),
        1 => "foreground application".into(),
        2 => "background application".into(),
        3 => "control application".into(),
        4 => "graphics server".into(),
        5 => "throttled application".into(),
        6 => "non-UI application".into(),
        7 => "default application".into(),
        8 => "background (darwinbg) application".into(),
        other => format!("{other}"),
    }
}

fn task_get(flavor: u32, n: usize) -> Result<Vec<i32>, c_int> {
    let mut info = [0i32; 4];
    let (mut count, mut default) = (n as u32, 0);
    let r = unsafe { task_policy_get(mach_task_self_, flavor, info.as_mut_ptr(), &mut count, &mut default) };
    if r == 0 { Ok(info[..n].to_vec()) } else { Err(r) }
}

fn thread_get(flavor: u32) -> Result<i32, c_int> {
    let mut info = [0i32; 4];
    let (mut count, mut default) = (1u32, 0);
    let r = unsafe { thread_policy_get(mach_thread_self(), flavor, info.as_mut_ptr(), &mut count, &mut default) };
    if r == 0 { Ok(info[0]) } else { Err(r) }
}

fn sysctl_num(name: &str) -> Option<i64> {
    let name = CString::new(name).ok()?;
    let mut v = [0u8; 8];
    let mut len = v.len();
    if unsafe { sysctlbyname(name.as_ptr(), v.as_mut_ptr() as *mut c_void, &mut len, std::ptr::null(), 0) } != 0 {
        return None;
    }
    match len {
        4 => Some(i32::from_ne_bytes(v[..4].try_into().unwrap()) as i64),
        8 => Some(i64::from_ne_bytes(v)),
        _ => None,
    }
}

fn sysctl_text(name: &str) -> Option<String> {
    let name = CString::new(name).ok()?;
    let mut v = [0u8; 128];
    let mut len = v.len() - 1;
    if unsafe { sysctlbyname(name.as_ptr(), v.as_mut_ptr() as *mut c_void, &mut len, std::ptr::null(), 0) } != 0 {
        return None;
    }
    Some(String::from_utf8_lossy(&v[..len]).trim_end_matches('\0').to_string())
}

/// The programs this one was started through, nearest first: "name (pid)".
fn ancestors() -> String {
    let mut pid = unsafe { libc::getppid() };
    let mut out = Vec::new();
    while pid > 0 && out.len() < 8 {
        let mut info: ShortInfo = unsafe { std::mem::zeroed() };
        let size = std::mem::size_of::<ShortInfo>() as c_int;
        if unsafe { proc_pidinfo(pid, PROC_PIDT_SHORTBSDINFO, 0, &mut info as *mut _ as *mut c_void, size) } != size {
            out.push(format!("? ({pid})"));
            break;
        }
        out.push(format!("{} ({pid})", unsafe { CStr::from_ptr(info.comm.as_ptr()) }.to_string_lossy()));
        pid = info.ppid as c_int;
    }
    out.join(" < ")
}

fn show<T: std::fmt::Display>(r: Result<T, c_int>) -> String {
    match r {
        Ok(v) => v.to_string(),
        Err(e) => format!("not told (error {e})"),
    }
}

/// What this process and thread were given, and what this Mac does with each tier.
pub fn describe() -> String {
    let mut out = String::from("macOS: what this program was given by whoever started it\n");
    let mut line = |k: &str, v: String| out.push_str(&format!("  {k:<44} {v}\n"));
    line("macOS", format!("{}, model {}{}", sysctl_text("kern.osproductversion").unwrap_or_default(), sysctl_text("hw.model").unwrap_or_default(),
        match sysctl_num("kern.hv_vmm_present") { Some(1) => ", a virtual machine", Some(_) => ", not a virtual machine", None => "" }));
    line("processors", format!("{} fast, {} slow (efficiency)", sysctl_num("hw.perflevel0.logicalcpu").unwrap_or(0),
        if sysctl_num("hw.nperflevels").unwrap_or(1) > 1 { sysctl_num("hw.perflevel1.logicalcpu").unwrap_or(0) } else { 0 }));
    line("started through", ancestors());
    line("application's role (task)", show(task_get(TASK_CATEGORY_POLICY, 1).map(|v| role_name(v[0]))));
    line("timer / throughput tier asked for the task", show(task_get(TASK_BASE_QOS_POLICY, 2).map(|v| format!("{} / {}", tier(v[0]), tier(v[1])))));
    line("... overriding", show(task_get(TASK_OVERRIDE_QOS_POLICY, 2).map(|v| format!("{} / {}", tier(v[0]), tier(v[1])))));
    line("class of service: this thread / the first", format!("{} / {}", qos_name(unsafe { qos_class_self() }), qos_name(unsafe { qos_class_main() })));
    let fresh = std::thread::scope(|s| s.spawn(|| unsafe { (qos_class_self(), thread_get(THREAD_LATENCY_QOS_POLICY), thread_get(THREAD_EXTENDED_POLICY)) }).join().unwrap());
    line("... a new thread", qos_name(fresh.0));
    line("... a new thread's timer tier / time sharing", format!("{} / {}", show(fresh.1.map(tier)), show(fresh.2.map(|t| if t != 0 { "yes" } else { "no (fixed priority)" }))));
    let asked = std::thread::scope(|s| {
        s.spawn(|| unsafe {
            let r = pthread_set_qos_class_self_np(QOS_USER_INTERACTIVE, 0);
            (r, qos_class_self(), thread_get(THREAD_LATENCY_QOS_POLICY), thread_get(THREAD_THROUGHPUT_QOS_POLICY))
        })
        .join()
        .unwrap()
    });
    line("... a thread that asks for user interactive", format!("{} (answer {}), timer {} / throughput {}", qos_name(asked.1), asked.0, show(asked.2.map(tier)), show(asked.3.map(tier))));
    line("nice / background (process, thread)", unsafe {
        format!("{} / {}, {}", libc::getpriority(libc::PRIO_PROCESS, 0), libc::getpriority(PRIO_DARWIN_PROCESS as _, 0), libc::getpriority(PRIO_DARWIN_THREAD as _, 0))
    });
    // how far this Mac puts a wait off, by tier: the time asked times 2^-scale (a negative scale: times 2^n), at most max
    let scales: Vec<String> = ["tier0", "tier1", "tier2", "tier3", "tier4", "tier5", "bg", "ts", "fp", "kt", "rt"]
        .iter()
        .filter_map(|t| {
            let scale = sysctl_num(&format!("kern.timer_coalesce_{t}_scale"))?;
            let max = sysctl_num(&format!("kern.timer_coalesce_{t}_ns_max")).map(|n| format!(" max {} ms", n as f64 / 1e6)).unwrap_or_default();
            Some(format!("{t}: {scale}{max}"))
        })
        .collect();
    line("coalescing on / scale by tier", format!("{} / {}", sysctl_num("kern.timer_coalescing_enabled").map(|v| v.to_string()).unwrap_or("?".into()),
        if scales.is_empty() { "not told".into() } else { scales.join("; ") }));
    out
}

fn timebase() -> (u64, u64) {
    let mut tb = Timebase { numer: 1, denom: 1 };
    unsafe { mach_timebase_info(&mut tb) };
    (tb.numer.max(1) as u64, tb.denom.max(1) as u64)
}

fn to_ticks(d: Duration) -> u64 {
    let (numer, denom) = timebase();
    d.as_nanos() as u64 * denom / numer
}

fn set_qos(class: u32) {
    unsafe { pthread_set_qos_class_self_np(class, 0) };
}

/// This thread under the policy audio threads have: every `period` it needs the processor
/// briefly, and soon. The answer is the kernel's (0: taken).
fn real_time(period: Duration) -> c_int {
    let p = [to_ticks(period) as i32, to_ticks(Duration::from_micros(100)) as i32, to_ticks((period / 2).max(Duration::from_micros(200))) as i32, 1];
    unsafe { thread_policy_set(mach_thread_self(), THREAD_TIME_CONSTRAINT_POLICY, p.as_ptr(), 4) }
}

fn fixed_priority() -> c_int {
    unsafe { thread_policy_set(mach_thread_self(), THREAD_EXTENDED_POLICY, [0i32].as_ptr(), 1) }
}

fn wait_until(d: Duration) {
    unsafe { mach_wait_until(mach_absolute_time() + to_ticks(d)) };
}

/// A kqueue with one timer that macOS is told not to put off (NOTE_CRITICAL, no leeway): what the
/// emulators sleep on and what their main loop waits on, among its descriptors.
struct StrictTimer(c_int);

impl StrictTimer {
    fn new() -> Option<StrictTimer> {
        let kq = unsafe { kqueue() };
        (kq >= 0).then_some(StrictTimer(kq))
    }
    fn arm(&self, d: Duration) -> bool {
        let ev = Kevent64 { ident: 1, filter: EVFILT_TIMER, flags: EV_ADD | EV_ONESHOT, fflags: NOTE_NSECONDS | NOTE_CRITICAL | NOTE_LEEWAY, data: d.as_nanos().max(1) as i64, ..Default::default() };
        unsafe { kevent64(self.0, &ev, 1, std::ptr::null_mut(), 0, 0, std::ptr::null()) == 0 }
    }
    fn disarm(&self) {
        let ev = Kevent64 { ident: 1, filter: EVFILT_TIMER, flags: EV_DELETE, ..Default::default() };
        unsafe { kevent64(self.0, &ev, 1, std::ptr::null_mut(), 0, 0, std::ptr::null()) };
    }
    fn sleep(&self, d: Duration) {
        if !self.arm(d) {
            return std::thread::sleep(d);
        }
        let mut got = Kevent64::default();
        let most = libc::timespec { tv_sec: 1, tv_nsec: 0 };
        if unsafe { kevent64(self.0, std::ptr::null(), 0, &mut got, 1, 0, &most) } != 1 {
            self.disarm();
        }
    }
    /// As the emulators' main loop waits: poll() on descriptors, this timer one of them. `false`: the timer did not end the wait.
    fn poll(&self, d: Duration) -> bool {
        if !self.arm(d) {
            std::thread::sleep(d);
            return false;
        }
        let mut fds = [libc::pollfd { fd: self.0, events: libc::POLLIN, revents: 0 }];
        let n = unsafe { libc::poll(fds.as_mut_ptr(), 1, d.as_millis() as c_int + 100) };
        self.disarm();
        n == 1
    }
}

impl Drop for StrictTimer {
    fn drop(&mut self) {
        unsafe { libc::close(self.0) };
    }
}

/// A dispatch timer with DISPATCH_TIMER_STRICT and no leeway, fired once a sleep.
struct DispatchTimer {
    source: *mut c_void,
    done: *mut c_void,
}

extern "C" fn dispatch_fired(done: *mut c_void) {
    unsafe { dispatch_semaphore_signal(done) };
}

impl DispatchTimer {
    fn new() -> Option<DispatchTimer> {
        unsafe {
            let queue = dispatch_queue_create(c"scribbler.timing".as_ptr(), std::ptr::null());
            let done = dispatch_semaphore_create(0);
            if queue.is_null() || done.is_null() {
                return None;
            }
            let source = dispatch_source_create(&_dispatch_source_type_timer, 0, DISPATCH_TIMER_STRICT, queue);
            if source.is_null() {
                return None;
            }
            dispatch_set_context(source, done);
            dispatch_source_set_event_handler_f(source, dispatch_fired);
            dispatch_source_set_timer(source, u64::MAX, u64::MAX, 0);
            dispatch_resume(source);
            Some(DispatchTimer { source, done })
        }
    }
    fn sleep(&self, d: Duration) {
        unsafe {
            dispatch_source_set_timer(self.source, dispatch_time(0, d.as_nanos() as i64), u64::MAX, 0);
            dispatch_semaphore_wait(self.done, dispatch_time(0, d.as_nanos() as i64 + 1_000_000_000));
        }
    }
}

type Send3 = unsafe extern "C" fn(*mut c_void, *mut c_void) -> *mut c_void;

/// Objective-C's runtime, reached by name: nothing of it is linked into this program.
struct ObjC {
    class: unsafe extern "C" fn(*const c_char) -> *mut c_void,
    selector: unsafe extern "C" fn(*const c_char) -> *mut c_void,
    send: *mut c_void,
}

impl ObjC {
    fn new() -> Option<ObjC> {
        unsafe {
            if libc::dlopen(c"/System/Library/Frameworks/Foundation.framework/Foundation".as_ptr(), libc::RTLD_LAZY).is_null() {
                return None;
            }
            let find = |name: &CStr| {
                let p = libc::dlsym(libc::RTLD_DEFAULT, name.as_ptr());
                (!p.is_null()).then_some(p)
            };
            Some(ObjC { class: std::mem::transmute::<*mut c_void, unsafe extern "C" fn(*const c_char) -> *mut c_void>(find(c"objc_getClass")?),
                        selector: std::mem::transmute::<*mut c_void, unsafe extern "C" fn(*const c_char) -> *mut c_void>(find(c"sel_registerName")?),
                        send: find(c"objc_msgSend")? })
        }
    }
}

/// An activity told to macOS - started by the user, "latency critical": no nap for this process
/// and its timers not put off - until dropped. The computer may still go to sleep.
pub struct Activity {
    objc: ObjC,
    info: *mut c_void,
    token: *mut c_void,
}

// (the token is only ever handed back to NSProcessInfo, which may be called from any thread)
unsafe impl Send for Activity {}

impl Activity {
    pub fn begin(why: &str) -> Option<Activity> {
        let objc = ObjC::new()?;
        let why = CString::new(why).ok()?;
        unsafe {
            let (process_info, string) = ((objc.class)(c"NSProcessInfo".as_ptr()), (objc.class)(c"NSString".as_ptr()));
            if process_info.is_null() || string.is_null() {
                return None;
            }
            let send: Send3 = std::mem::transmute(objc.send);
            let info = send(process_info, (objc.selector)(c"processInfo".as_ptr()));
            let text: unsafe extern "C" fn(*mut c_void, *mut c_void, *const c_char) -> *mut c_void = std::mem::transmute(objc.send);
            let why = text(string, (objc.selector)(c"stringWithUTF8String:".as_ptr()), why.as_ptr());
            if info.is_null() || why.is_null() {
                return None;
            }
            // NSActivityUserInitiatedAllowingIdleSystemSleep | NSActivityLatencyCritical
            let begin: unsafe extern "C" fn(*mut c_void, *mut c_void, u64, *mut c_void) -> *mut c_void = std::mem::transmute(objc.send);
            let token = begin(info, (objc.selector)(c"beginActivityWithOptions:reason:".as_ptr()), 0x00EF_FFFF | 0xFF_0000_0000, why);
            if token.is_null() {
                return None;
            }
            send(token, (objc.selector)(c"retain".as_ptr()));
            Some(Activity { objc, info, token })
        }
    }
}

impl Drop for Activity {
    fn drop(&mut self) {
        unsafe {
            let end: unsafe extern "C" fn(*mut c_void, *mut c_void, *mut c_void) = std::mem::transmute(self.objc.send);
            end(self.info, (self.objc.selector)(c"endActivity:".as_ptr()), self.token);
            let send: Send3 = std::mem::transmute(self.objc.send);
            send(self.token, (self.objc.selector)(c"release".as_ptr()));
        }
    }
}

/// The task's own timer and throughput tiers at their best; the answers are the kernel's (0: taken).
fn task_tiers_best() -> (c_int, c_int) {
    let q = [LATENCY_QOS_TIER_0, THROUGHPUT_QOS_TIER_0];
    unsafe { (task_policy_set(mach_task_self_, TASK_BASE_QOS_POLICY, q.as_ptr(), 2), task_policy_set(mach_task_self_, TASK_OVERRIDE_QOS_POLICY, q.as_ptr(), 2)) }
}

fn task_tiers_set(flavor: u32, v: &[i32]) {
    unsafe { task_policy_set(mach_task_self_, flavor, v.as_ptr(), 2) };
}

/// What the printer's run process holds while the printer runs: see `fine`.
pub struct Fine {
    _activity: Option<Activity>,
}

/// For the printer's run process, which carries every byte between Klipper and the chips. It
/// waits for bytes, not for times, and what it could ask for - the task's tiers (t), its class
/// of service (i, q), an activity (a) - changed nothing where measured (GitHub's runner,
/// 2026-12-03: the emulators' rows with each alone), so by default it asks for nothing; the
/// letters in SCRIBBLER_MAC_TIMING still switch each on, as for the emulators.
pub fn fine() -> Fine {
    let parts = std::env::var("SCRIBBLER_MAC_TIMING").unwrap_or_default();
    if parts.contains('t') {
        task_tiers_best();
    }
    if parts.contains('q') {
        set_qos(QOS_USER_INTERACTIVE);
    } else if parts.contains('i') {
        set_qos(QOS_USER_INITIATED);
    }
    Fine { _activity: parts.contains('a').then(|| Activity::begin("an emulated printer runs")).flatten() }
}

type Row = fn(&mut String, &str, &dyn Fn(Duration));

/// One way of waiting, in a thread of its own (what it asks for must not stay with the next):
/// the sleeps' row and the row of the thread that marks time every millisecond.
fn way(out: &mut String, beats: &mut String, name: &str, rows: (Row, Row), prepare: &(dyn Fn() -> Option<Box<dyn Fn(Duration)>> + Sync)) {
    let (mut a, mut b) = (String::new(), String::new());
    std::thread::scope(|s| {
        s.spawn(|| match prepare() {
            Some(sleep) => {
                (rows.0)(&mut a, name, &*sleep);
                (rows.1)(&mut b, name, &*sleep);
            }
            None => a.push_str(&format!("  {name:<34} not to be had on this macOS\n")),
        })
        .join()
        .unwrap()
    });
    out.push_str(&a);
    beats.push_str(&b);
}

/// The tables' macOS rows: each way of waiting as `sleep_row` and `beat_row` measure it.
pub fn ways(out: &mut String, beats: &mut String, sleep_row: Row, beat_row: Row) {
    let rows = (sleep_row, beat_row);
    let plain = |d: Duration| std::thread::sleep(d);
    way(out, beats, "sleep, as found", rows, &|| Some(Box::new(plain)));
    way(out, beats, "sleep, user-initiated thread", rows, &|| {
        set_qos(QOS_USER_INITIATED);
        Some(Box::new(plain))
    });
    way(out, beats, "sleep, user-interactive thread", rows, &|| {
        set_qos(QOS_USER_INTERACTIVE);
        Some(Box::new(plain))
    });
    way(out, beats, "sleep, fixed-priority thread", rows, &|| (fixed_priority() == 0).then(|| Box::new(plain) as Box<dyn Fn(Duration)>));
    way(out, beats, "real-time thread, mach_wait_until", rows, &|| (real_time(Duration::from_millis(1)) == 0).then(|| Box::new(wait_until) as Box<dyn Fn(Duration)>));
    way(out, beats, "real-time thread, sleep", rows, &|| (real_time(Duration::from_millis(1)) == 0).then(|| Box::new(plain) as Box<dyn Fn(Duration)>));
    way(out, beats, "dispatch timer, strict", rows, &|| {
        let t = DispatchTimer::new()?;
        Some(Box::new(move |d| t.sleep(d)))
    });
    way(out, beats, "kqueue timer, critical (new sleep)", rows, &|| {
        let t = StrictTimer::new()?;
        Some(Box::new(move |d| t.sleep(d)))
    });
    way(out, beats, "... in a real-time thread", rows, &|| {
        let t = StrictTimer::new()?;
        (real_time(Duration::from_millis(1)) == 0).then(|| Box::new(move |d| t.sleep(d)) as Box<dyn Fn(Duration)>)
    });
    way(out, beats, "poll(), whole ms (old main loop)", rows, &|| {
        Some(Box::new(|d: Duration| unsafe {
            libc::poll(std::ptr::null_mut(), 0, d.as_micros().div_ceil(1000) as c_int);
        }))
    });
    let failed = std::sync::atomic::AtomicU32::new(0);
    way(out, beats, "poll() + timer (new main loop)", rows, &|| {
        let t = StrictTimer::new()?;
        let failed = &failed as *const std::sync::atomic::AtomicU32 as usize;
        Some(Box::new(move |d| {
            if !t.poll(d) {
                // (the count outlives this thread: `way` joins it before returning)
                unsafe { &*(failed as *const std::sync::atomic::AtomicU32) }.fetch_add(1, std::sync::atomic::Ordering::Relaxed);
            }
        }))
    });
    way(out, beats, "... user-initiated thread", rows, &|| {
        let t = StrictTimer::new()?;
        set_qos(QOS_USER_INITIATED);
        Some(Box::new(move |d| {
            t.poll(d);
        }))
    });
    way(out, beats, "sleep 1 ms short, then spin", rows, &|| {
        Some(Box::new(|d: Duration| {
            let end = Instant::now() + d;
            if d > Duration::from_millis(1) {
                std::thread::sleep(d - Duration::from_millis(1));
            }
            while Instant::now() < end {
                std::hint::spin_loop();
            }
        }))
    });
    // for the whole process, so last: asked for, measured in a new thread, taken back
    let (base, over) = (task_get(TASK_BASE_QOS_POLICY, 2), task_get(TASK_OVERRIDE_QOS_POLICY, 2));
    let answer = task_tiers_best();
    way(out, beats, "sleep, task's tiers at their best", rows, &|| Some(Box::new(plain)));
    let after = task_get(TASK_BASE_QOS_POLICY, 2);
    if let (Ok(base), Ok(over)) = (&base, &over) {
        task_tiers_set(TASK_BASE_QOS_POLICY, base);
        task_tiers_set(TASK_OVERRIDE_QOS_POLICY, over);
    }
    let activity = Activity::begin("scribbler timing measures this Mac's waits");
    let had = activity.is_some();
    way(out, beats, "sleep, latency-critical activity", rows, &|| had.then(|| Box::new(plain) as Box<dyn Fn(Duration)>));
    drop(activity);
    beats.push_str(&format!("  (task's tiers: asked with answers {}/{}, then read as {}; the timer among poll()'s descriptors did not end the wait {} times)\n",
        answer.0, answer.1, show(after.map(|v| format!("{} / {}", tier(v[0]), tier(v[1])))), failed.load(std::sync::atomic::Ordering::Relaxed)));
    // is it the waits or the processor? a loop that never waits, a second of it: the longest time between two looks at the clock
    let spin = |prepare: &(dyn Fn() + Sync)| {
        std::thread::scope(|s| {
            s.spawn(|| {
                prepare();
                let (start, mut last, mut worst, mut over) = (Instant::now(), Instant::now(), 0f64, 0u32);
                while start.elapsed() < Duration::from_secs(1) {
                    let now = Instant::now();
                    let gap = (now - last).as_secs_f64() * 1e3;
                    worst = worst.max(gap);
                    over += (gap > 1.0) as u32;
                    last = now;
                }
                (worst, over)
            })
            .join()
            .unwrap()
        })
    };
    let (as_found, interactive) = (spin(&|| {}), spin(&|| set_qos(QOS_USER_INTERACTIVE)));
    beats.push_str(&format!("  a loop that never waits, 1 s: longest time away from the processor {:.2} ms, {} times over 1 ms (as found); {:.2} ms, {} (user-interactive thread)\n",
        as_found.0, as_found.1, interactive.0, interactive.1));
}
