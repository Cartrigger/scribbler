//! adb over a spare UART of the printer's board: the link that is always there, with or without
//! a network. This is the host's end of nocry-adbd's `--tty` (nocry: tools/adbd/docs/serial.md).
//!
//! A UART is one line, and the emulator serves its socket to one client. So one program holds
//! it: the printer's run (`runner`), for as long as the printer runs. Everything else - `scribbler
//! adb`, push / pull / ls, the window's Files and adb tabs, recipes, `wait`, and the stock `adb`
//! program (`adb connect 127.0.0.1:PORT`) - comes in through a port of this computer that the
//! run serves (the printer's `adb_uart_port`), speaking plain adb over TCP as to any device. The
//! run is the device to each of them and one host to the daemon: every client's streams are
//! given numbers of the one session on the line and passed through, adb's own flow control
//! (an OKAY for each WRTE) with them, so nothing is buffered here beyond one message a stream.
//!
//! What the line asks of a host (serial.md), and how it is kept:
//! - Nothing is written before the daemon has spoken (input on a UART that nobody has open has
//!   crashed these boards' kernels): the line is listened on until the daemon's CNXN comes, and
//!   only then answered. After the board was reset (the emulator says so on a monitor of the
//!   run's own) that holds anew.
//! - What is not a message before a session is passed over, a byte at a time.
//! - The daemon answers a CNXN with a CNXN, and an announcement of its may have crossed ours:
//!   one more CNXN that says the same, right after the answer and before anything else, is that.
//! - Any other CNXN from the daemon means the session is over (it was restarted - the instance
//!   in its greeting is then another - or it could not follow): the clients are hung up, and our
//!   CNXN starts the next session. So does a header that is none.
//! - The run's own end coming back to a line the daemon is in a session on (the socket was lost
//!   and taken again): the daemon says nothing by itself then; having seen it since the board's
//!   last reset, the line is known to be open, and after three silent seconds our CNXN goes.
//!
//! Two services are answered here and not by the daemon: "scribbler:status" (the link's state,
//! JSON) and "scribbler:reconnect" (the line's socket is let go and taken again, as a host that
//! was started anew would).

use crate::adb::{checksum, Message, A_CLSE, A_CNXN, A_OKAY, A_OPEN, A_WRTE, HELLO, MAX_PAYLOAD, VERSION, VERSION_SUMS};
use crate::qmp::{Endpoint, Stream};
use serde_json::{json, Value};
use std::collections::{HashMap, VecDeque};
use std::io::{BufRead, Read, Write};
use std::net::{TcpListener, TcpStream};
use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::mpsc::{channel, Sender};
use std::sync::{Arc, Condvar, Mutex};
use std::time::{Duration, Instant};

/// The file in the run directory that says how the link is (`status`).
pub const STATE_FILE: &str = "adb-link.json";
/// The name of the UART's socket, and its label in the emulator: not "shell", so that the
/// emulator loses nothing on it.
pub const END: &str = "adb";
/// The monitor of the board's emulator that tells this link of a reset.
pub const RESET_QMP: &str = "pad-adb";

/// The greeting of a daemon that could be the answer to ours: no longer than this.
const GREETING_MAX: u32 = 4096;
/// The most data in one message on the line, offered to the daemon in our greeting (an
/// environment variable can say another, for measuring). Not adb's megabyte: the emulator hands
/// a UART's input to the board's kernel as fast as its driver takes it, faster than the daemon
/// is given time to read, and what the kernel's buffer for a serial line (64 KiB on Linux 4.4)
/// cannot hold is dropped without a word - the daemon then waits for the rest of a message that
/// never comes (seen on the K1C: a push ended after its first megabyte, "a message stopped half
/// way"). adb sends a stream's next message only after the OKAY to the one before, so this is
/// also the most that is on its way for a stream at a time.
const LINE_PAYLOAD: u32 = 16 * 1024;

fn line_payload() -> u32 {
    std::env::var("SCRIBBLER_ADB_LINE_PAYLOAD").ok().and_then(|v| v.parse().ok()).map(|v: u32| v.clamp(4096, MAX_PAYLOAD)).unwrap_or(LINE_PAYLOAD)
}

const ANSWER_WAIT: Duration = Duration::from_secs(5);
const SILENT_WAIT: Duration = Duration::from_secs(3);
const CROSSED_WITHIN: Duration = Duration::from_secs(1);

/// The instance a daemon names in its greeting ("nocry.instance=" and 32 hex digits), if it does.
pub fn instance(banner: &str) -> Option<&str> {
    let at = banner.find("nocry.instance=")? + "nocry.instance=".len();
    let rest = &banner[at..];
    let end = rest.find(|c: char| !c.is_ascii_hexdigit()).unwrap_or(rest.len());
    (end == 32).then(|| &rest[..end])
}

struct Client {
    out: Sender<Message>,
    sock: TcpStream,
    max: usize,
    /// the session it came into
    session: u64,
}

/// One stream of a client's, by its number on the line.
struct Route {
    client: u64,
    local: u32,
    remote: Option<u32>,
    /// its client went before the daemon answered the OPEN: closed when the answer comes
    orphan: bool,
    /// the rest of a message of the daemon's that was larger than the client takes in one
    rest: VecDeque<Vec<u8>>,
}

#[derive(Clone)]
struct Session {
    n: u64,
    version: u32,
    max: usize,
    banner: Vec<u8>,
}

#[derive(Default)]
struct State {
    session: Option<Session>,
    /// what the line is doing, for `status`
    phase: &'static str,
    routes: HashMap<u32, Route>,
    by_client: HashMap<(u64, u32), u32>,
    clients: HashMap<u64, Client>,
    next_stream: u32,
    next_client: u64,
    /// to the line's writer: (the session it belongs to, the bytes)
    line: Option<Sender<(u64, Vec<u8>)>>,
    sessions: u64,
    since: u64,
}

struct Shared {
    st: Mutex<State>,
    changed: Condvar,
    /// the session whose messages the line's writer lets through
    current: AtomicU64,
    stop: Arc<AtomicBool>,
    /// the board was reset: the daemon is gone until it speaks again
    reset: AtomicBool,
    /// asked ("scribbler:reconnect"): let the socket go and take it again
    reconnect: AtomicBool,
    state_file: PathBuf,
    port: u16,
}

fn now() -> u64 {
    std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map(|d| d.as_secs()).unwrap_or(0)
}

impl Shared {
    fn status(&self, st: &State) -> Value {
        let banner = st.session.as_ref().map(|s| String::from_utf8_lossy(&s.banner).trim_end_matches(['\0', ';']).to_string()).unwrap_or_default();
        json!({"serial": if st.session.is_some() { "up" } else { "down" }, "phase": st.phase, "port": self.port,
               "instance": instance(&banner), "banner": banner, "clients": st.clients.len(), "streams": st.routes.len(),
               "sessions": st.sessions, "since": st.since})
    }

    /// A line into the link's log beside its state file (adb-link.log): why sessions ended.
    fn log(&self, line: &str) {
        if let Ok(mut f) = std::fs::OpenOptions::new().create(true).append(true).open(self.state_file.with_extension("log")) {
            let _ = writeln!(f, "{} {line}", now());
        }
    }

    fn note(&self, st: &mut State, phase: &'static str) {
        if st.phase != phase {
            self.log(phase);
        }
        st.phase = phase;
        st.since = now();
        let tmp = self.state_file.with_extension("tmp");
        if std::fs::write(&tmp, self.status(st).to_string()).is_ok() {
            let _ = std::fs::rename(&tmp, &self.state_file);
        }
        self.changed.notify_all();
    }

    /// To the daemon, as a message of that session (dropped by the writer when the session is over).
    fn to_line(&self, st: &State, session: u64, sums: bool, m: Message) {
        if let Some(line) = &st.line {
            let mut bytes = Vec::with_capacity(24 + m.data.len());
            bytes.extend_from_slice(&m.header_with(sums));
            bytes.extend_from_slice(&m.data);
            let _ = line.send((session, bytes));
        }
    }

    /// The session is over: its clients are hung up, its streams forgotten.
    fn end_session(&self, st: &mut State, phase: &'static str) {
        st.session = None;
        st.routes.clear();
        st.by_client.clear();
        for (_, c) in st.clients.drain() {
            let _ = c.sock.shutdown(std::net::Shutdown::Both);
        }
        self.note(st, phase);
    }
}

/// What the start of `buf` is.
enum Next {
    More,
    /// not a message: pass over one byte
    Skip,
    Message(Message, u32),
}

/// `limit`: the most data a message may carry here; `only_cnxn`: before a session, nothing else counts.
fn next(buf: &[u8], limit: u32, only_cnxn: bool) -> Next {
    if buf.len() < 24 {
        return Next::More;
    }
    let w = |n: usize| u32::from_le_bytes(buf[n * 4..n * 4 + 4].try_into().unwrap());
    let known = matches!(w(0), A_CNXN | A_OKAY | A_WRTE | A_CLSE | A_OPEN);
    if w(0) != !w(5) || !known || w(3) > limit || (only_cnxn && (w(0) != A_CNXN || w(1) >> 8 != VERSION_SUMS >> 8)) {
        return Next::Skip;
    }
    let len = w(3) as usize;
    if buf.len() < 24 + len {
        return Next::More;
    }
    Next::Message(Message { command: w(0), arg0: w(1), arg1: w(2), data: buf[24..24 + len].to_vec() }, w(4))
}

/// Serves the printer's adb line for as long as `stop` is not set: `line` is the UART's socket
/// (the emulator's), `port` the port of this computer for the clients, `resets` the monitor
/// that tells of the board's resets (None: nothing tells), `state_file` where the link's
/// state is written. Returns at once; the work is in threads of its own.
pub fn serve(line: Endpoint, port: u16, resets: Option<Endpoint>, state_file: PathBuf, stop: Arc<AtomicBool>) -> std::io::Result<()> {
    let listener = TcpListener::bind(("127.0.0.1", port))?;
    let port = listener.local_addr().map(|a| a.port()).unwrap_or(port);
    let sh = Arc::new(Shared { st: Default::default(), changed: Condvar::new(), current: AtomicU64::new(0), stop, reset: AtomicBool::new(false),
                               reconnect: AtomicBool::new(false), state_file, port });
    sh.note(&mut sh.st.lock().unwrap(), "the printer's adb service has not spoken yet");
    if let Some(end) = resets {
        let sh = sh.clone();
        std::thread::spawn(move || watch_resets(end, sh));
    }
    {
        let sh = sh.clone();
        std::thread::spawn(move || {
            for s in listener.incoming() {
                if sh.stop.load(Ordering::SeqCst) {
                    break;
                }
                if let Ok(s) = s {
                    let sh = sh.clone();
                    std::thread::spawn(move || client(s, sh));
                }
            }
        });
    }
    std::thread::spawn(move || {
        // the daemon has spoken since the board's last reset: the line is open at its end
        let mut seen = false;
        while !sh.stop.load(Ordering::SeqCst) {
            match line.connect() {
                Ok(s) => hold_line(s, &sh, &mut seen),
                Err(_) => std::thread::sleep(Duration::from_millis(300)),
            }
            if !sh.stop.load(Ordering::SeqCst) {
                std::thread::sleep(Duration::from_millis(200));
            }
        }
        let _ = std::fs::remove_file(&sh.state_file);
    });
    Ok(())
}

/// The board's resets, from a monitor of the emulator's: after one the daemon is gone, and
/// nothing may be written to the line until it has spoken again.
fn watch_resets(end: Endpoint, sh: Arc<Shared>) {
    while !sh.stop.load(Ordering::SeqCst) {
        std::thread::sleep(Duration::from_millis(500));
        let Ok(mut s) = end.connect() else { continue };
        let Ok(r) = s.try_clone_box() else { continue };
        if s.write_all(b"{\"execute\":\"qmp_capabilities\"}\n").is_err() {
            continue;
        }
        for l in std::io::BufReader::new(r).lines() {
            let Ok(l) = l else { break };
            if serde_json::from_str::<Value>(&l).is_ok_and(|v| matches!(v["event"].as_str(), Some("RESET" | "SHUTDOWN"))) {
                sh.reset.store(true, Ordering::SeqCst);
            }
        }
    }
}

/// The line while its socket holds: listens, greets when the daemon has, passes the daemon's
/// messages to the clients they are for.
fn hold_line(mut s: Box<dyn Stream>, sh: &Arc<Shared>, seen: &mut bool) {
    let _ = s.set_timeout(Some(Duration::from_millis(250)));
    let Ok(mut w) = s.try_clone_box() else { return };
    let (tx, rx) = channel::<(u64, Vec<u8>)>();
    {
        let sh = sh.clone();
        std::thread::spawn(move || {
            // (the socket's time limit is the reader's, a quarter of a second: a write that it cuts short goes on)
            'line: while let Ok((session, bytes)) = rx.recv() {
                let mut left = &bytes[..];
                // (what belongs to a session that is over is not sent into the next)
                while !left.is_empty() && session == sh.current.load(Ordering::SeqCst) {
                    match w.write(left) {
                        Ok(0) => break 'line,
                        Ok(n) => left = &left[n..],
                        Err(e) if matches!(e.kind(), std::io::ErrorKind::WouldBlock | std::io::ErrorKind::TimedOut | std::io::ErrorKind::Interrupted) => {
                            if sh.stop.load(Ordering::SeqCst) {
                                break 'line;
                            }
                        }
                        Err(_) => break 'line,
                    }
                }
                if !left.is_empty() && left.len() < bytes.len() {
                    // a message cut off in its middle by the session's end: the line is out of step, and is taken anew
                    break;
                }
            }
            w.shutdown();
        });
    }
    sh.st.lock().unwrap().line = Some(tx);
    #[derive(PartialEq)]
    enum Phase {
        /// nothing may be written: the daemon has not spoken
        Listening,
        /// our CNXN went; its answer by then
        Greeted(Instant),
        /// since; one more CNXN that says the same may still be the crossed announcement
        Up(Instant, bool),
    }
    let mut phase = Phase::Listening;
    let (mut buf, mut chunk) = (Vec::<u8>::new(), vec![0u8; 256 * 1024]);
    let taken = Instant::now();
    let mut probed = false;
    let greet = |sh: &Arc<Shared>| -> Phase {
        let mut st = sh.st.lock().unwrap();
        sh.end_session(&mut st, "greeting the printer's adb service");
        st.sessions += 1;
        let n = st.sessions;
        sh.current.store(n, Ordering::SeqCst);
        // (the greeting carries its sum: neither side knows the other's version yet)
        sh.to_line(&st, n, true, Message::new(A_CNXN, VERSION, line_payload(), HELLO));
        Phase::Greeted(Instant::now() + ANSWER_WAIT)
    };
    let listen = |sh: &Arc<Shared>, why: &'static str| -> Phase {
        let mut st = sh.st.lock().unwrap();
        // (nothing of the old session may still go out)
        st.sessions += 1;
        sh.current.store(st.sessions, Ordering::SeqCst);
        sh.end_session(&mut st, why);
        Phase::Listening
    };
    loop {
        if sh.stop.load(Ordering::SeqCst) {
            break;
        }
        if sh.reconnect.swap(false, Ordering::SeqCst) {
            listen(sh, "taking the line again");
            break;
        }
        if sh.reset.swap(false, Ordering::SeqCst) {
            *seen = false;
            buf.clear();
            phase = listen(sh, "the board was reset; the printer's adb service has not spoken yet");
        }
        match phase {
            Phase::Greeted(until) if Instant::now() >= until => {
                *seen = false;
                phase = listen(sh, "the printer's adb service did not answer; waiting for it to speak");
            }
            // back on a line whose daemon is in a session with the end that was here before: it is silent
            Phase::Listening if *seen && !probed && taken.elapsed() >= SILENT_WAIT => {
                probed = true;
                phase = greet(sh);
            }
            _ => {}
        }
        match s.read(&mut chunk) {
            Ok(0) => break,
            Ok(n) => buf.extend_from_slice(&chunk[..n]),
            Err(e) if matches!(e.kind(), std::io::ErrorKind::WouldBlock | std::io::ErrorKind::TimedOut | std::io::ErrorKind::Interrupted) => continue,
            Err(_) => break,
        }
        loop {
            let up = matches!(phase, Phase::Up(..));
            let (limit, sums) = match sh.st.lock().unwrap().session.as_ref() {
                Some(se) if up => (se.max as u32, se.version < VERSION),
                _ => (GREETING_MAX, false),
            };
            let (m, sum) = match next(&buf, limit, !up) {
                Next::More => break,
                Next::Skip if up => {
                    // the session's bytes are out of step: it is over, and ours starts the next
                    let hex: String = buf.iter().take(48).map(|b| format!("{b:02x}")).collect();
                    sh.log(&format!("in a session, what came is no message ({} bytes at hand, the first: {hex}): starting over", buf.len()));
                    buf.clear();
                    phase = greet(sh);
                    break;
                }
                Next::Skip => {
                    buf.remove(0);
                    // (much noise: not a byte at a time through all of it)
                    if buf.len() > 64 * 1024 {
                        let keep = buf.len() - 23;
                        buf.drain(..keep);
                    }
                    continue;
                }
                Next::Message(m, sum) => {
                    buf.drain(..24 + m.data.len());
                    (m, sum)
                }
            };
            if up && sums && m.command != A_CNXN && sum != checksum(&m.data) {
                buf.clear();
                phase = greet(sh);
                break;
            }
            if m.command == A_CNXN {
                *seen = true;
                phase = match phase {
                    Phase::Listening => greet(sh),
                    Phase::Greeted(_) => {
                        let mut st = sh.st.lock().unwrap();
                        let version = m.arg0.min(VERSION);
                        let n = st.sessions;
                        st.session = Some(Session { n, version, max: m.arg1.clamp(256, line_payload()) as usize, banner: m.data.clone() });
                        sh.note(&mut st, "connected");
                        Phase::Up(Instant::now(), true)
                    }
                    Phase::Up(since, true) if since.elapsed() < CROSSED_WITHIN && sh.st.lock().unwrap().session.as_ref().is_some_and(|se| se.banner == m.data) => Phase::Up(since, false),
                    Phase::Up(..) => {
                        sh.log("the daemon's CNXN in a session: it started over (restarted, or it could not follow)");
                        greet(sh)
                    }
                };
                continue;
            }
            if let Phase::Up(since, _) = phase {
                phase = Phase::Up(since, false);
                from_daemon(sh, m);
            }
        }
    }
    let mut st = sh.st.lock().unwrap();
    st.line = None;
    st.sessions += 1;
    sh.current.store(st.sessions, Ordering::SeqCst);
    sh.end_session(&mut st, "the line's socket is not there (the printer is starting or stopping)");
    s.shutdown();
}

/// A message of the daemon's in a session: to the client whose stream it is for.
fn from_daemon(sh: &Arc<Shared>, m: Message) {
    let mut st = sh.st.lock().unwrap();
    let Some(se) = st.session.clone() else { return };
    let sums = se.version < VERSION;
    let Some(r) = st.routes.get_mut(&m.arg1) else {
        // data for a stream that is gone here: the daemon is told
        if m.command == A_WRTE {
            sh.to_line(&st, se.n, sums, Message::new(A_CLSE, m.arg1, m.arg0, b""));
        }
        return;
    };
    let (client, local) = (r.client, r.local);
    match m.command {
        A_OKAY => {
            r.remote = Some(m.arg0);
            if r.orphan {
                st.routes.remove(&m.arg1);
                sh.to_line(&st, se.n, sums, Message::new(A_CLSE, m.arg1, m.arg0, b""));
                return;
            }
        }
        A_WRTE => {
            r.remote = Some(m.arg0);
            let max = st.clients.get(&client).map(|c| c.max).unwrap_or(usize::MAX);
            if m.data.len() > max {
                // more than this client takes in one message: in pieces, the daemon's OKAY held back until the last
                let r = st.routes.get_mut(&m.arg1).unwrap();
                r.rest = m.data.chunks(max).skip(1).map(<[u8]>::to_vec).collect();
                if let Some(c) = st.clients.get(&client) {
                    let _ = c.out.send(Message::new(A_WRTE, m.arg0, local, &m.data[..max]));
                }
                return;
            }
        }
        A_CLSE => {
            st.routes.remove(&m.arg1);
            st.by_client.remove(&(client, local));
        }
        _ => return,
    }
    if let Some(c) = st.clients.get(&client) {
        let _ = c.out.send(Message { command: m.command, arg0: m.arg0, arg1: local, data: m.data });
    }
}

/// One client on the port: a host to us, as we are one to the daemon.
fn client(mut s: TcpStream, sh: Arc<Shared>) {
    let _ = s.set_nodelay(true);
    let _ = s.set_read_timeout(Some(Duration::from_secs(10)));
    let Ok((hello, _)) = read(&mut s) else { return };
    if hello.command != A_CNXN || hello.arg0 < VERSION_SUMS {
        return;
    }
    // the session: waited for a little (a client that comes while the daemon is being greeted)
    let until = Instant::now() + Duration::from_secs(4);
    let mut st = sh.st.lock().unwrap();
    while st.session.is_none() {
        let left = until.saturating_duration_since(Instant::now());
        if left.is_zero() || sh.stop.load(Ordering::SeqCst) {
            return;
        }
        st = sh.changed.wait_timeout(st, left).unwrap().0;
    }
    let se = st.session.clone().unwrap();
    let version = hello.arg0.min(se.version);
    let sums = version < VERSION;
    let max = (hello.arg1 as usize).clamp(256, se.max);
    let line_sums = se.version < VERSION;
    st.next_client += 1;
    let me = st.next_client;
    let (tx, rx) = channel::<Message>();
    let Ok(sock) = s.try_clone() else { return };
    let Ok(mut out) = s.try_clone() else { return };
    st.clients.insert(me, Client { out: tx.clone(), sock, max, session: se.n });
    sh.note(&mut st, "connected");
    drop(st);
    let _ = out.set_write_timeout(Some(Duration::from_secs(60)));
    std::thread::spawn(move || {
        while let Ok(m) = rx.recv() {
            if m.write_with(&mut out, sums || m.command == A_CNXN).is_err() {
                let _ = out.shutdown(std::net::Shutdown::Both);
                break;
            }
        }
    });
    // the daemon's greeting, as this client's version wants it (the first version: a C string)
    let mut banner = se.banner.clone();
    if sums && !banner.ends_with(b"\0") {
        banner.push(0);
    }
    let _ = tx.send(Message::new(A_CNXN, version, max as u32, &banner));
    let _ = s.set_read_timeout(None);
    while let Ok((m, sum)) = read(&mut s) {
        if (sums && sum != checksum(&m.data)) || m.data.len() > max.max(4096) {
            break;
        }
        let mut st = sh.st.lock().unwrap();
        if st.session.as_ref().map(|x| x.n) != Some(se.n) || !st.clients.contains_key(&me) {
            break;
        }
        match m.command {
            A_OPEN => {
                let name = String::from_utf8_lossy(&m.data).trim_end_matches('\0').to_string();
                if let Some(ask) = name.strip_prefix("scribbler:") {
                    // answered here, not by the daemon
                    let text = match ask {
                        "status" => sh.status(&st).to_string(),
                        "reconnect" => {
                            sh.reconnect.store(true, Ordering::SeqCst);
                            "the line is taken again".to_string()
                        }
                        _ => {
                            let _ = tx.send(Message::new(A_CLSE, 0, m.arg0, b""));
                            continue;
                        }
                    };
                    let _ = tx.send(Message::new(A_OKAY, u32::MAX, m.arg0, b""));
                    let _ = tx.send(Message::new(A_WRTE, u32::MAX, m.arg0, text.as_bytes()));
                    let _ = tx.send(Message::new(A_CLSE, u32::MAX, m.arg0, b""));
                    continue;
                }
                if m.arg0 == 0 || st.by_client.contains_key(&(me, m.arg0)) {
                    break;
                }
                st.next_stream = st.next_stream.wrapping_add(1).max(1);
                while st.routes.contains_key(&st.next_stream) {
                    st.next_stream = st.next_stream.wrapping_add(1).max(1);
                }
                let n = st.next_stream;
                st.routes.insert(n, Route { client: me, local: m.arg0, remote: None, orphan: false, rest: VecDeque::new() });
                st.by_client.insert((me, m.arg0), n);
                sh.to_line(&st, se.n, line_sums, Message::new(A_OPEN, n, 0, &m.data));
            }
            A_WRTE | A_OKAY | A_CLSE => {
                let Some(&n) = st.by_client.get(&(me, m.arg0)) else { continue };
                if m.command == A_OKAY {
                    // its OKAY to a piece of a message that came in several: the next piece, and the daemon waits
                    let r = st.routes.get_mut(&n).unwrap();
                    if let (Some(piece), Some(remote)) = (r.rest.pop_front(), r.remote) {
                        let _ = tx.send(Message::new(A_WRTE, remote, m.arg0, &piece));
                        continue;
                    }
                }
                if m.command == A_CLSE {
                    st.routes.remove(&n);
                    st.by_client.remove(&(me, m.arg0));
                }
                sh.to_line(&st, se.n, line_sums, Message { command: m.command, arg0: n, arg1: m.arg1, data: m.data });
            }
            // (a client that starts over, or says something else: hung up)
            _ => break,
        }
    }
    let _ = s.shutdown(std::net::Shutdown::Both);
    // its streams are closed at the daemon; one whose OPEN has no answer yet, when that comes
    let mut st = sh.st.lock().unwrap();
    if st.clients.get(&me).is_some_and(|c| c.session == se.n) {
        st.clients.remove(&me);
        let mine: Vec<u32> = st.routes.iter().filter(|(_, r)| r.client == me).map(|(n, _)| *n).collect();
        for n in mine {
            let r = st.routes.get_mut(&n).unwrap();
            let local = r.local;
            match r.remote {
                Some(remote) => {
                    st.routes.remove(&n);
                    sh.to_line(&st, se.n, line_sums, Message::new(A_CLSE, n, remote, b""));
                }
                None => r.orphan = true,
            }
            st.by_client.remove(&(me, local));
        }
        sh.note(&mut st, "connected");
    }
}

/// A message and the sum its header claims.
fn read(s: &mut TcpStream) -> std::io::Result<(Message, u32)> {
    let mut h = [0u8; 24];
    s.read_exact(&mut h)?;
    let (command, arg0, arg1, len, sum) = Message::parse_header(&h)?;
    let mut data = vec![0u8; len as usize];
    s.read_exact(&mut data)?;
    Ok((Message { command, arg0, arg1, data }, sum))
}

/// How a printer's adb line is, as its run wrote it down (None: the printer has no such line, or is off).
pub fn state(run: &std::path::Path) -> Option<Value> {
    serde_json::from_slice(&std::fs::read(run.join(STATE_FILE)).ok()?).ok()
}

#[cfg(test)]
mod tests;
