//! A client for the adb daemon on a printer, speaking adb's protocol itself over TCP: no `adb`
//! program is needed on this computer.
//!
//! The daemon is ours (`create ... adb=ADBD`, on port 5555 in the printer, forwarded to the
//! printer's `adb_port` on 127.0.0.1), of one of two kinds; the greeting tells them apart:
//!
//! - nocry-adbd (from nocry's tools/adbd, built by tools/hi/build-adbd.sh; printers made since
//!   2026-12): protocol version 0x01000001 - no sums in the headers - and up to 1 MiB in a
//!   message, as this client offers; its features `shell_v2` (the shell protocol: output and
//!   errors apart, exit status, window size: `ShellStream`), `stat_v2` / `ls_v2` (64-bit sizes
//!   in "sync:", adbfiles.rs) and others it names in its greeting.
//! - android-tools 4.2.2's adbd (printers made before): version 0x01000000 and 4096 bytes a
//!   message, whatever is offered, every message's bytes summed in its header; no features:
//!   "shell:" is a shell on a pty with no way to tell it a window size or to learn a command's
//!   exit status; "sync:" is the first version of the file protocol.
//!
//! What is used is what both sides offered: the lower version, the smaller payload. Neither
//! daemon asks for a key (an AUTH message, should one come, ends the connection with that said).
//!
//! One connection carries many streams (`Connection::open`): a shell for the window's adb tab,
//! one-shot commands, file transfers. A stream is a `qmp::Stream`, so a terminal
//! (`term::Session`) sits on it as on a serial port's socket. `Link` is the connection a
//! printer's window keeps: made when asked, never by itself.

use crate::machine::Machine;
use crate::qmp::Stream;
use anyhow::{anyhow, bail, Context, Result};
use std::collections::{HashMap, VecDeque};
use std::io::{Read, Write};
use std::net::TcpStream;
use std::sync::atomic::{AtomicBool, AtomicU32, AtomicU64, Ordering};
use std::sync::{Arc, Condvar, Mutex};
use std::time::{Duration, Instant};

pub const A_CNXN: u32 = 0x4e58_4e43;
pub const A_AUTH: u32 = 0x4854_5541;
pub const A_OPEN: u32 = 0x4e45_504f;
pub const A_OKAY: u32 = 0x5941_4b4f;
pub const A_CLSE: u32 = 0x4553_4c43;
pub const A_WRTE: u32 = 0x4554_5257;
/// The protocol's first version: every message's bytes summed in its header (all
/// android-tools 4.2.2 speaks).
pub const VERSION_SUMS: u32 = 0x0100_0000;
/// The version without the sums (adb since 2016, nocry-adbd): what this client offers.
pub const VERSION: u32 = 0x0100_0001;
/// The most this client takes in one message (as current adb clients offer), and what the old
/// daemon takes.
pub const MAX_PAYLOAD: u32 = 1024 * 1024;
pub const MAX_PAYLOAD_OLD: u32 = 4096;
/// What a stream holds unread before it stops telling the daemon to send more: at least this,
/// and two messages.
const UNREAD_LIMIT: usize = 256 * 1024;
/// What this client says of itself: the protocols it can speak beyond the first (a daemon that
/// knows none of them - android-tools 4.2.2 - reads no further than "host").
pub const HELLO: &[u8] = b"host::features=shell_v2,stat_v2,ls_v2\0";

#[derive(Clone, Debug, PartialEq)]
pub struct Message {
    pub command: u32,
    pub arg0: u32,
    pub arg1: u32,
    pub data: Vec<u8>,
}

impl Message {
    pub fn new(command: u32, arg0: u32, arg1: u32, data: &[u8]) -> Message {
        Message { command, arg0, arg1, data: data.to_vec() }
    }

    /// The 24 bytes before the data: command, two arguments, the data's length, the sum of its
    /// bytes, the command with all bits turned - each 32 bits, low byte first.
    pub fn header(&self) -> [u8; 24] {
        self.header_with(true)
    }

    /// As `header`; without the sum (0 in its place) for the version that has none.
    pub fn header_with(&self, sum: bool) -> [u8; 24] {
        let sum = if sum { checksum(&self.data) } else { 0 };
        let mut h = [0u8; 24];
        for (n, v) in [self.command, self.arg0, self.arg1, self.data.len() as u32, sum, !self.command].iter().enumerate() {
            h[n * 4..n * 4 + 4].copy_from_slice(&v.to_le_bytes());
        }
        h
    }

    /// With the sum of its bytes (the first version, and the greeting always).
    pub fn write(&self, to: &mut dyn Write) -> std::io::Result<()> {
        self.write_with(to, true)
    }

    pub fn write_with(&self, to: &mut dyn Write, sum: bool) -> std::io::Result<()> {
        let mut all = Vec::with_capacity(24 + self.data.len());
        all.extend_from_slice(&self.header_with(sum));
        all.extend_from_slice(&self.data);
        to.write_all(&all)?;
        to.flush()
    }

    /// (command, arg0, arg1, data length, data sum) of a header; an error for bytes that are no header.
    pub fn parse_header(h: &[u8; 24]) -> std::io::Result<(u32, u32, u32, u32, u32)> {
        let w = |n: usize| u32::from_le_bytes(h[n * 4..n * 4 + 4].try_into().unwrap());
        if w(0) != !w(5) || w(3) > 1024 * 1024 {
            return Err(std::io::Error::other("not an adb message"));
        }
        Ok((w(0), w(1), w(2), w(3), w(4)))
    }

    /// A message whose sum is checked (the first version).
    pub fn read(from: &mut dyn Read) -> std::io::Result<Message> {
        Message::read_with(from, true)
    }

    /// `check`: whether the sum in the header is to be checked (not in the version without sums).
    pub fn read_with(from: &mut dyn Read, check: bool) -> std::io::Result<Message> {
        let (m, sum) = Message::read_unchecked(from)?;
        if check && checksum(&m.data) != sum {
            return Err(std::io::Error::other("an adb message arrived damaged"));
        }
        Ok(m)
    }

    /// The message and the sum its header claims.
    fn read_unchecked(from: &mut dyn Read) -> std::io::Result<(Message, u32)> {
        let mut h = [0u8; 24];
        from.read_exact(&mut h)?;
        let (command, arg0, arg1, len, sum) = Message::parse_header(&h)?;
        let mut data = vec![0u8; len as usize];
        from.read_exact(&mut data)?;
        Ok((Message { command, arg0, arg1, data }, sum))
    }
}

/// The sum of the data's bytes, as the first version of the protocol has it in each header.
pub fn checksum(data: &[u8]) -> u32 {
    data.iter().fold(0u32, |s, b| s.wrapping_add(*b as u32))
}

/// One stream's state, shared by its halves and the connection's reader.
struct Pipe {
    local: u32,
    state: Mutex<PipeState>,
    changed: Condvar,
}

#[derive(Default)]
struct PipeState {
    /// the daemon's number for the stream, once it said OKAY to the OPEN
    remote: Option<u32>,
    unread: VecDeque<u8>,
    /// a WRTE of the daemon's not yet answered with OKAY (the reader had too much unread)
    owed: bool,
    /// the daemon has said OKAY to our last WRTE (or to the OPEN): the next may go
    may_write: bool,
    closed: bool,
    timeout: Option<Duration>,
}

struct Shared {
    socket: Mutex<TcpStream>,
    pipes: Mutex<HashMap<u32, Arc<Pipe>>>,
    next: AtomicU32,
    /// the most data in one message, as agreed
    max: usize,
    /// the protocol's version, as agreed
    version: u32,
    /// headers carry the sum of their data's bytes (the first version)
    sums: bool,
    unread_limit: usize,
    alive: AtomicBool,
    /// why it ended, for whoever asks
    ended: Mutex<String>,
    banner: String,
    /// the way it goes: VIA_SERIAL, VIA_NETWORK, or "" (a port given by hand)
    via: &'static str,
    /// on the serial line: the port of the same printer's daemon on the network, which large
    /// transfers may take when it answers and is the same daemon (`bulk`)
    bulk_port: Option<u16>,
}

impl Shared {
    fn send(&self, m: Message) -> std::io::Result<()> {
        let mut s = self.socket.lock().unwrap();
        m.write_with(&mut *s, self.sums)
    }

    fn end(&self, why: &str) {
        if self.alive.swap(false, Ordering::SeqCst) {
            *self.ended.lock().unwrap() = why.to_string();
        }
        let _ = self.socket.lock().unwrap().shutdown(std::net::Shutdown::Both);
        for p in self.pipes.lock().unwrap().drain().map(|(_, p)| p) {
            p.state.lock().unwrap().closed = true;
            p.changed.notify_all();
        }
    }
}

/// A connection to a printer's adb daemon. It ends when the last clone of it and the last
/// stream opened on it are dropped (or at `close`): its reader holds only the shared part.
#[derive(Clone)]
pub struct Connection(Arc<Users>);

/// What the connection's users hold (`Connection` and every `AdbStream` on it); its drop, the
/// last, ends the connection: the socket shut, the reader thread done, the daemon's slot free
/// (nocry-adbd takes 16 hosts at a time).
struct Users(Arc<Shared>);

impl std::ops::Deref for Users {
    type Target = Shared;
    fn deref(&self) -> &Shared {
        &self.0
    }
}

impl Drop for Users {
    fn drop(&mut self) {
        self.0.end("closed here");
    }
}

impl Connection {
    /// To the daemon behind `port` of this computer.
    pub fn connect(port: u16) -> Result<Connection> {
        Connection::connect_as(port, "", None, Duration::from_secs(6))
    }

    /// As `connect`, by a way that has a name, waiting `wait` for the greeting.
    fn connect_as(port: u16, via: &'static str, bulk_port: Option<u16>, wait: Duration) -> Result<Connection> {
        let s = TcpStream::connect_timeout(&([127, 0, 0, 1], port).into(), Duration::from_secs(3)).context("nothing listens on the printer's adb port")?;
        Connection::over_as(s, via, bulk_port, wait)
    }

    /// The greeting, on a socket that is connected. The newer version and large messages are
    /// offered; the daemon's answer says what it takes (the old one: the first version, 4096).
    pub fn over(s: TcpStream) -> Result<Connection> {
        Connection::over_as(s, "", None, Duration::from_secs(6))
    }

    fn over_as(mut s: TcpStream, via: &'static str, bulk_port: Option<u16>, wait: Duration) -> Result<Connection> {
        let _ = s.set_nodelay(true);
        s.set_read_timeout(Some(wait))?;
        s.set_write_timeout(Some(Duration::from_secs(20)))?;
        // (the greeting itself carries its sum: neither side knows the other's version yet)
        Message::new(A_CNXN, VERSION, MAX_PAYLOAD, HELLO).write(&mut s)?;
        let (hello, sum) = Message::read_unchecked(&mut s).map_err(|e| match e.kind() {
            std::io::ErrorKind::WouldBlock | std::io::ErrorKind::TimedOut | std::io::ErrorKind::UnexpectedEof | std::io::ErrorKind::ConnectionReset =>
                anyhow!("the printer's adb service does not answer (it starts some tens of seconds after the printer; try again)"),
            _ => anyhow!("the printer's adb service answered with something else: {e}"),
        })?;
        match hello.command {
            A_CNXN => {}
            A_AUTH => bail!("the adb service asks for a key. The daemon scribbler puts on a printer never does; this is another one, and this client has no keys"),
            _ => bail!("the printer's adb service answered with something else"),
        }
        // what both sides take: the lower version, the smaller payload
        let version = hello.arg0.min(VERSION);
        if version < VERSION_SUMS {
            bail!("the printer's adb service speaks a protocol older than any this client knows ({:#x})", hello.arg0);
        }
        let sums = version < VERSION;
        if (sums || sum != 0) && sum != checksum(&hello.data) {
            bail!("the printer's adb service's greeting arrived damaged");
        }
        s.set_read_timeout(None)?;
        let max = hello.arg1.clamp(256, MAX_PAYLOAD) as usize;
        let banner = String::from_utf8_lossy(&hello.data).trim_end_matches('\0').to_string();
        let shared = Arc::new(Shared { socket: Mutex::new(s.try_clone()?), pipes: Default::default(), next: AtomicU32::new(1), max, version, sums,
                                       unread_limit: UNREAD_LIMIT.max(2 * max), alive: AtomicBool::new(true), ended: Default::default(), banner, via, bulk_port });
        let me = shared.clone();
        std::thread::spawn(move || {
            let why = loop {
                let m = match Message::read_with(&mut s, sums) {
                    Ok(m) => m,
                    Err(e) if e.kind() == std::io::ErrorKind::UnexpectedEof => break "the printer closed the connection (switched off?)".to_string(),
                    Err(e) => break format!("the connection broke: {e}"),
                };
                if !me.alive.load(Ordering::SeqCst) {
                    break String::new();
                }
                let pipe = me.pipes.lock().unwrap().get(&m.arg1).cloned();
                match (m.command, pipe) {
                    (A_OKAY, Some(p)) => {
                        let mut st = p.state.lock().unwrap();
                        st.remote = Some(m.arg0);
                        st.may_write = true;
                        p.changed.notify_all();
                    }
                    (A_WRTE, Some(p)) => {
                        let mut st = p.state.lock().unwrap();
                        st.unread.extend(m.data.iter());
                        // the daemon sends its next only after this OKAY: held back while the reader is behind
                        if st.unread.len() < me.unread_limit {
                            drop(st);
                            let _ = me.send(Message::new(A_OKAY, p.local, m.arg0, b""));
                        } else {
                            st.owed = true;
                        }
                        p.changed.notify_all();
                    }
                    (A_CLSE, Some(p)) => {
                        me.pipes.lock().unwrap().remove(&p.local);
                        p.state.lock().unwrap().closed = true;
                        p.changed.notify_all();
                    }
                    // data for a stream that is gone here: tell the daemon so
                    (A_WRTE, None) => {
                        let _ = me.send(Message::new(A_CLSE, m.arg1, m.arg0, b""));
                    }
                    _ => {}
                }
            };
            me.end(&why);
        });
        Ok(Connection(Arc::new(Users(shared))))
    }

    /// Of a printer made with the adb service, by the way its setting "adb_path" says:
    /// - "auto" (when it is not set): the serial line where the printer has adb on a spare UART
    ///   (`adblink`: there with or without a network), else - and when the line does not answer -
    ///   the network. On the line, large transfers take the network while that answers and is
    ///   the same daemon (`bulk`).
    /// - "serial", "network": that way only.
    pub fn to(m: &Machine) -> Result<Connection> {
        let path = path_setting(m);
        let (serial, network) = (uart_port(m), port(m));
        let Some(line) = serial.filter(|_| path != "network") else {
            if path == "serial" {
                bail!("this printer has no adb on a serial line (adb_path=serial; printers made since 2026-12 with adb=ADBD have it, on boards with a spare UART)");
            }
            return Connection::over_network(m);
        };
        let bulk = network.filter(|_| path == "auto" && network_possible(m));
        match Connection::connect_as(line, VIA_SERIAL, bulk, Duration::from_secs(6)) {
            Ok(c) => Ok(c),
            Err(e) => {
                if let (true, Ok(c)) = (bulk.is_some(), Connection::over_network(m)) {
                    return Ok(c);
                }
                let phase = crate::adblink::state(&m.run_dir()).and_then(|s| s["phase"].as_str().map(str::to_string));
                match phase {
                    Some(p) if p != "connected" => bail!("the printer's adb line (its spare UART): {p}"),
                    _ => Err(e.context("the printer's adb line (its spare UART)")),
                }
            }
        }
    }

    /// The way this connection goes: VIA_SERIAL (the printer's spare UART), VIA_NETWORK, or ""
    /// for one made to a port given by hand.
    pub fn via(&self) -> &'static str {
        self.0.via
    }

    /// The instance the daemon names in its greeting (nocry-adbd since 0.2.0: the same on all its ways in).
    pub fn instance(&self) -> Option<String> {
        crate::adblink::instance(&self.0.banner).map(str::to_string)
    }

    /// For a large transfer from a connection on the serial line: one over the network to the
    /// same daemon (its greeting names the same instance), when the printer's network adb port
    /// answers within two seconds. None: the transfer goes where this connection goes.
    pub fn bulk(&self) -> Option<Connection> {
        let port = self.0.bulk_port?;
        let mine = self.instance()?;
        let c = Connection::connect_as(port, VIA_NETWORK, None, Duration::from_secs(2)).ok()?;
        (c.instance().as_deref() == Some(mine.as_str())).then_some(c)
    }

    /// Of a printer: its forwarded port, if it was made with the adb service.
    fn over_network(m: &Machine) -> Result<Connection> {
        let via = |p: u16| Connection::connect_as(p, VIA_NETWORK, None, Duration::from_secs(6));
        let p = port(m).ok_or_else(|| anyhow!("this printer has no adb service (it is put on a printer when it is made: create NAME MODEL adb=ADBD, on boards that can have it)"))?;
        // where adb goes over the printer's own network (the Ingenic boards), that network has to be there
        if m.board().is_ok_and(|b| b.adb_on_network()) {
            let network = m.meta["settings"]["network"].as_str().unwrap_or("none");
            if network == "none" {
                bail!("this printer's adb goes over its network, and it has none (set ID network=wifi, or ethernet where the model has it; then switch it off and on)");
            }
            if network == "wifi" {
                return via(p).map_err(|e| anyhow!("{e:#} - its adb goes over its Wi-Fi: has the printer joined the network \"scribbler-open\" or \"scribbler\" (password scribbler) on its screen?"));
            }
        }
        via(p)
    }

    pub fn alive(&self) -> bool {
        self.0.alive.load(Ordering::SeqCst)
    }

    /// Why it is not alive any more.
    pub fn ended(&self) -> String {
        self.0.ended.lock().unwrap().clone()
    }

    /// What the daemon said of itself ("device::").
    pub fn banner(&self) -> &str {
        &self.0.banner
    }

    /// The protocol's version and the most data in one message, as agreed with the daemon:
    /// (0x01000001, 1 MiB) with nocry-adbd, (0x01000000, 4096) with android-tools 4.2.2.
    pub fn agreed(&self) -> (u32, usize) {
        (self.0.version, self.0.max)
    }

    /// The features the daemon said it has ("device::ro.product.name=...;features=shell_v2,stat_v2"):
    /// none from android-tools 4.2.2.
    pub fn features(&self) -> Vec<String> {
        features(&self.0.banner)
    }

    pub fn has(&self, feature: &str) -> bool {
        self.features().iter().any(|f| f == feature)
    }

    pub fn close(&self) {
        self.0.end("disconnected");
    }

    /// Opens a service of the daemon's: "shell:" (a shell on a terminal of its own),
    /// "shell:COMMAND" (its output, then the end), "shell,v2,...:" (the same in the shell
    /// protocol: `ShellStream`), "sync:" (files).
    pub fn open(&self, service: &str) -> Result<AdbStream> {
        if !self.alive() {
            bail!("not connected");
        }
        let local = self.0.next.fetch_add(1, Ordering::SeqCst);
        let pipe = Arc::new(Pipe { local, state: Default::default(), changed: Condvar::new() });
        self.0.pipes.lock().unwrap().insert(local, pipe.clone());
        let mut name = service.as_bytes().to_vec();
        name.push(0);
        if name.len() > self.0.max {
            bail!("too long for the adb service to take: {} bytes of command", name.len());
        }
        self.0.send(Message::new(A_OPEN, local, 0, &name))?;
        let until = Instant::now() + Duration::from_secs(10);
        let mut st = pipe.state.lock().unwrap();
        while st.remote.is_none() && !st.closed {
            let left = until.saturating_duration_since(Instant::now());
            if left.is_zero() {
                drop(st);
                self.0.pipes.lock().unwrap().remove(&local);
                bail!("the adb service did not answer");
            }
            st = pipe.changed.wait_timeout(st, left).unwrap().0;
        }
        if st.remote.is_none() {
            bail!("the adb service refused \"{}\"", service.split(':').next().unwrap_or(service));
        }
        drop(st);
        Ok(AdbStream { shared: self.0 .0.clone(), pipe, _users: self.0.clone() })
    }

    /// Whether the daemon has the shell protocol (nocry-adbd; not android-tools 4.2.2).
    pub fn shell_v2(&self) -> bool {
        self.has("shell_v2")
    }

    /// An interactive shell on a terminal of its own. In the shell protocol where the daemon
    /// has it (`ShellStream`: the window's size can be told, the exit status is learnt), else
    /// the plain "shell:".
    pub fn shell(&self) -> Result<Box<dyn Stream>> {
        if self.shell_v2() {
            return Ok(Box::new(ShellStream::new(self.open("shell,v2,pty,TERM=xterm:")?)));
        }
        Ok(Box::new(self.open("shell:")?))
    }

    /// Runs a command on the printer (no terminal where the daemon can do without), handing
    /// what it writes to `on` as it comes: (true for its errors, the bytes). Its exit status,
    /// where the daemon tells it (the shell protocol); else None, and output and errors come
    /// together as output (the old daemon gives them through a terminal: CR LF for LF).
    pub fn exec(&self, command: &str, on: &mut dyn FnMut(bool, &[u8])) -> Result<Option<i32>> {
        if !self.shell_v2() {
            let mut s = self.open(&format!("shell:{command}"))?;
            let mut buf = vec![0u8; 64 * 1024];
            loop {
                match s.read(&mut buf)? {
                    0 => return Ok(None),
                    n => on(false, &buf[..n]),
                }
            }
        }
        let mut s = ShellStream::new(self.open(&format!("shell,v2,raw:{command}"))?);
        let mut buf = vec![0u8; 64 * 1024];
        loop {
            match s.read_packet(&mut buf)? {
                (_, 0) => return Ok(s.exit_status()),
                (SHELL_STDERR, n) => on(true, &buf[..n]),
                (_, n) => on(false, &buf[..n]),
            }
        }
    }

    /// Runs a command on the printer: all it wrote (output and errors together, as they came)
    /// and its exit status where the daemon tells it (see `exec`).
    pub fn run_status(&self, command: &str) -> Result<(Vec<u8>, Option<i32>)> {
        let mut out = Vec::new();
        let status = self.exec(command, &mut |_, b| out.extend_from_slice(b))?;
        Ok((out, status))
    }

    /// Runs a command on the printer and returns all it wrote (output and errors together).
    pub fn run(&self, command: &str) -> Result<Vec<u8>> {
        Ok(self.run_status(command)?.0)
    }
}

/// The features in a daemon's greeting.
pub fn features(banner: &str) -> Vec<String> {
    let props = banner.splitn(3, ':').nth(2).unwrap_or("");
    props.split(';').find_map(|p| p.strip_prefix("features=")).map(|f| f.split(',').filter(|f| !f.is_empty()).map(str::to_string).collect()).unwrap_or_default()
}

/// One stream of a connection. Reading gives 0 bytes once the daemon closed it; dropping the
/// last clone closes it.
pub struct AdbStream {
    shared: Arc<Shared>,
    pipe: Arc<Pipe>,
    /// (keeps the connection while the stream is used, its Connection dropped or not)
    _users: Arc<Users>,
}

impl AdbStream {
    /// The most data the connection puts in one message (as agreed with the daemon).
    pub fn max_payload(&self) -> usize {
        self.shared.max
    }

    /// Another handle on the same stream (the stream is closed when the last goes).
    pub fn another(&self) -> AdbStream {
        AdbStream { shared: self.shared.clone(), pipe: self.pipe.clone(), _users: self._users.clone() }
    }

    /// Bytes that arrived and were not read yet (reading that many will not wait).
    pub fn pending(&self) -> usize {
        self.pipe.state.lock().unwrap().unread.len()
    }

    /// Whether the stream is closed (by the daemon, from here, or with the connection).
    pub fn closed(&self) -> bool {
        self.pipe.state.lock().unwrap().closed
    }

    /// Why its connection ended, if it did.
    pub fn connection_ended(&self) -> Option<String> {
        (!self.shared.alive.load(Ordering::SeqCst)).then(|| self.shared.ended.lock().unwrap().clone())
    }

    fn close(&self) {
        let mut st = self.pipe.state.lock().unwrap();
        if !st.closed {
            st.closed = true;
            if let Some(remote) = st.remote {
                let _ = self.shared.send(Message::new(A_CLSE, self.pipe.local, remote, b""));
            }
        }
        drop(st);
        self.shared.pipes.lock().unwrap().remove(&self.pipe.local);
        self.pipe.changed.notify_all();
    }
}

impl Read for AdbStream {
    fn read(&mut self, buf: &mut [u8]) -> std::io::Result<usize> {
        let mut st = self.pipe.state.lock().unwrap();
        let until = st.timeout.map(|t| Instant::now() + t);
        while st.unread.is_empty() {
            if st.closed {
                return Ok(0);
            }
            match until {
                Some(u) => {
                    let left = u.saturating_duration_since(Instant::now());
                    if left.is_zero() {
                        return Err(std::io::ErrorKind::TimedOut.into());
                    }
                    st = self.pipe.changed.wait_timeout(st, left).unwrap().0;
                }
                None => st = self.pipe.changed.wait(st).unwrap(),
            }
        }
        let n = buf.len().min(st.unread.len());
        for (b, v) in buf.iter_mut().zip(st.unread.drain(..n)) {
            *b = v;
        }
        if st.owed && st.unread.len() < self.shared.unread_limit {
            st.owed = false;
            if let Some(remote) = st.remote {
                drop(st);
                let _ = self.shared.send(Message::new(A_OKAY, self.pipe.local, remote, b""));
            }
        }
        Ok(n)
    }
}

impl AdbStream {
    /// One message at a time: the next goes when the daemon has said OKAY to this one. At most
    /// the agreed payload is taken; the number taken is returned.
    fn send_some(&self, buf: &[u8]) -> std::io::Result<usize> {
        if buf.is_empty() {
            return Ok(0);
        }
        let gone = || std::io::Error::new(std::io::ErrorKind::BrokenPipe, "the adb stream is closed");
        let n = buf.len().min(self.shared.max);
        let mut st = self.pipe.state.lock().unwrap();
        let until = Instant::now() + st.timeout.unwrap_or(Duration::from_secs(60));
        while !st.may_write && !st.closed {
            let left = until.saturating_duration_since(Instant::now());
            if left.is_zero() {
                return Err(std::io::ErrorKind::TimedOut.into());
            }
            st = self.pipe.changed.wait_timeout(st, left).unwrap().0;
        }
        if st.closed {
            return Err(gone());
        }
        let remote = st.remote.ok_or_else(gone)?;
        st.may_write = false;
        drop(st);
        self.shared.send(Message::new(A_WRTE, self.pipe.local, remote, &buf[..n]))?;
        Ok(n)
    }

    fn send_all(&self, mut buf: &[u8]) -> std::io::Result<()> {
        while !buf.is_empty() {
            let n = self.send_some(buf)?;
            buf = &buf[n..];
        }
        Ok(())
    }
}

impl Write for AdbStream {
    fn write(&mut self, buf: &[u8]) -> std::io::Result<usize> {
        self.send_some(buf)
    }

    fn flush(&mut self) -> std::io::Result<()> {
        Ok(())
    }
}

impl Stream for AdbStream {
    fn try_clone_box(&self) -> std::io::Result<Box<dyn Stream>> {
        Ok(Box::new(self.another()))
    }
    fn set_timeout(&self, t: Option<Duration>) -> std::io::Result<()> {
        self.pipe.state.lock().unwrap().timeout = t;
        Ok(())
    }
    fn shutdown(&self) {
        self.close();
    }
}

impl Drop for AdbStream {
    fn drop(&mut self) {
        // (the pipe is held by this half, perhaps by clones of it, and by the connection's table until it is closed)
        if Arc::strong_count(&self.pipe) <= 2 {
            self.close();
        }
    }
}

// ---- the shell protocol ("shell,v2,...": packets of one byte of kind, four of length, the data)

pub const SHELL_STDIN: u8 = 0;
pub const SHELL_STDOUT: u8 = 1;
pub const SHELL_STDERR: u8 = 2;
pub const SHELL_EXIT: u8 = 3;
pub const SHELL_CLOSE_STDIN: u8 = 4;
pub const SHELL_WINDOW: u8 = 5;

/// A packet of the shell protocol.
pub fn shell_packet(kind: u8, data: &[u8]) -> Vec<u8> {
    let mut p = Vec::with_capacity(5 + data.len());
    p.push(kind);
    p.extend_from_slice(&(data.len() as u32).to_le_bytes());
    p.extend_from_slice(data);
    p
}

#[derive(Default)]
struct ShellIn {
    head: [u8; 5],
    /// bytes of the header had
    got: usize,
    /// bytes of the packet's data still to come
    left: usize,
    /// the exit status came, or the stream ended
    over: bool,
}

/// A stream of the shell protocol, read and written as the plain shell's: reading gives what
/// the command writes (output and errors), writing goes to its input; its end is the exit
/// status (`exit_status`), and the size of its terminal can be told (`window`).
pub struct ShellStream {
    s: AdbStream,
    input: Arc<Mutex<ShellIn>>,
    /// -1 until the exit status came
    status: Arc<std::sync::atomic::AtomicI64>,
    /// one packet out at a time (input and window sizes come from different threads)
    out: Arc<Mutex<()>>,
}

impl ShellStream {
    pub fn new(s: AdbStream) -> ShellStream {
        ShellStream { s, input: Default::default(), status: Arc::new(std::sync::atomic::AtomicI64::new(-1)), out: Default::default() }
    }

    /// The next piece of output or errors: (its kind, bytes put into `buf`); (SHELL_EXIT, 0) at
    /// the end (the exit status came, or the stream ended without one).
    pub fn read_packet(&mut self, buf: &mut [u8]) -> std::io::Result<(u8, usize)> {
        let mut st = self.input.lock().unwrap();
        loop {
            if st.over {
                return Ok((SHELL_EXIT, 0));
            }
            if st.got < 5 {
                let got = st.got;
                let n = self.s.read(&mut st.head[got..])?;
                if n == 0 {
                    st.over = true;
                    continue;
                }
                st.got += n;
                if st.got == 5 {
                    st.left = u32::from_le_bytes(st.head[1..5].try_into().unwrap()) as usize;
                    if st.left == 0 {
                        st.got = 0;
                    }
                }
                continue;
            }
            let kind = st.head[0];
            match kind {
                SHELL_STDOUT | SHELL_STDERR if !buf.is_empty() => {
                    let want = buf.len().min(st.left);
                    let n = self.s.read(&mut buf[..want])?;
                    if n == 0 {
                        st.over = true;
                        continue;
                    }
                    st.left -= n;
                    if st.left == 0 {
                        st.got = 0;
                    }
                    return Ok((kind, n));
                }
                _ => {
                    // the exit status (its first byte), or something this client does not use: passed over
                    let mut b = [0u8; 256];
                    let want = b.len().min(st.left);
                    let n = self.s.read(&mut b[..want])?;
                    if n == 0 {
                        st.over = true;
                        continue;
                    }
                    if kind == SHELL_EXIT && self.status.load(Ordering::SeqCst) < 0 {
                        self.status.store(b[0] as i64, Ordering::SeqCst);
                    }
                    st.left -= n;
                    if st.left == 0 {
                        st.got = 0;
                        if kind == SHELL_EXIT {
                            st.over = true;
                        }
                    }
                }
            }
        }
    }

    fn send(&self, kind: u8, data: &[u8]) -> std::io::Result<()> {
        let _one = self.out.lock().unwrap();
        self.s.send_all(&shell_packet(kind, data))
    }

    /// No more input: the command reads its end (without a terminal; with one it is Ctrl-D).
    pub fn close_input(&self) -> std::io::Result<()> {
        self.send(SHELL_CLOSE_STDIN, b"")
    }
}

impl Read for ShellStream {
    fn read(&mut self, buf: &mut [u8]) -> std::io::Result<usize> {
        if buf.is_empty() {
            return Ok(0);
        }
        Ok(self.read_packet(buf)?.1)
    }
}

impl Write for ShellStream {
    fn write(&mut self, buf: &[u8]) -> std::io::Result<usize> {
        if buf.is_empty() {
            return Ok(0);
        }
        // a packet in one message
        let n = buf.len().min(self.s.max_payload() - 5);
        self.send(SHELL_STDIN, &buf[..n])?;
        Ok(n)
    }

    fn flush(&mut self) -> std::io::Result<()> {
        Ok(())
    }
}

impl Stream for ShellStream {
    fn try_clone_box(&self) -> std::io::Result<Box<dyn Stream>> {
        Ok(Box::new(ShellStream { s: self.s.another(), input: self.input.clone(), status: self.status.clone(), out: self.out.clone() }))
    }
    fn set_timeout(&self, t: Option<Duration>) -> std::io::Result<()> {
        self.s.set_timeout(t)
    }
    fn shutdown(&self) {
        self.s.close();
    }
    /// "ROWSxCOLS,0x0" and a NUL, as adb writes it.
    fn window(&self, rows: u16, cols: u16) {
        let _ = self.send(SHELL_WINDOW, format!("{rows}x{cols},0x0\0").as_bytes());
    }
    fn exit_status(&self) -> Option<i32> {
        let s = self.status.load(Ordering::SeqCst);
        (s >= 0).then_some(s as i32)
    }
}

/// The port of this computer a printer's adb daemon is behind, if the printer has the service.
pub fn port(m: &Machine) -> Option<u16> {
    let s = &m.meta["settings"]["adb"];
    let on = *s == serde_json::Value::Bool(true) || matches!(s.as_str(), Some("on" | "true" | "yes" | "1")) || s.as_i64() == Some(1);
    if !on || !m.board().is_ok_and(|b| b.adb().is_some()) {
        return None;
    }
    m.meta["adb_port"].as_u64().map(|p| p as u16)
}

/// The port of this computer on which the printer's run serves its adb line (`adblink`), if the
/// printer was made with adb on a spare UART.
pub fn uart_port(m: &Machine) -> Option<u16> {
    m.meta["settings"]["adb_uart"].as_u64()?;
    m.board().ok()?.adb_uart()?;
    m.meta["adb_uart_port"].as_u64().map(|p| p as u16)
}

/// Whether the printer was made with the adb service, by whichever way.
pub fn has(m: &Machine) -> bool {
    port(m).is_some() || uart_port(m).is_some()
}

pub const VIA_SERIAL: &str = "serial";
pub const VIA_NETWORK: &str = "network";

/// The printer's setting "adb_path": "auto", "serial" or "network".
pub fn path_setting(m: &Machine) -> &str {
    match m.meta["settings"]["adb_path"].as_str() {
        Some("serial") => "serial",
        Some("network") => "network",
        _ => "auto",
    }
}

/// Whether the printer's adb could answer on the network at all: not where it goes over the
/// printer's own network and the printer has none.
fn network_possible(m: &Machine) -> bool {
    port(m).is_some() && !(m.board().is_ok_and(|b| b.adb_on_network()) && m.meta["settings"]["network"].as_str().unwrap_or("none") == "none")
}

/// The ways to the printer's adb service, for `status`: the setting, and for each way the
/// printer has its port; the serial line's state as its run wrote it down (nothing is tried).
pub fn paths(m: &Machine) -> serde_json::Value {
    if !has(m) {
        return serde_json::Value::Null;
    }
    let serial = uart_port(m).map(|p| {
        let st = crate::adblink::state(&m.run_dir()).filter(|_| m.running()).unwrap_or(serde_json::Value::Null);
        serde_json::json!({"port": p, "up": st["serial"] == "up", "state": st["phase"].as_str().unwrap_or("off"), "instance": st["instance"]})
    });
    let network = port(m).map(|p| serde_json::json!({"port": p}));
    serde_json::json!({"adb_path": path_setting(m), "serial": serial, "network": network})
}

/// `paths` with the network way tried (two seconds at most): whether it answers, whether it is
/// the same daemon as on the serial line, and where a large transfer would go now.
pub fn probe(m: &Machine) -> serde_json::Value {
    let mut v = paths(m);
    if v.is_null() || !m.running() {
        return v;
    }
    if let Some(p) = port(m) {
        let c = network_possible(m).then(|| Connection::connect_as(p, VIA_NETWORK, None, Duration::from_secs(2)).ok()).flatten();
        v["network"]["up"] = serde_json::json!(c.is_some());
        v["network"]["instance"] = serde_json::json!(c.as_ref().and_then(|c| c.instance()));
        if let Some(c) = c {
            c.close();
        }
    }
    let (serial, network) = (v["serial"]["up"] == true, v["network"]["up"] == true);
    let same = serial && network && v["serial"]["instance"].is_string() && v["serial"]["instance"] == v["network"]["instance"];
    let path = path_setting(m);
    let small = match (path, serial, network) {
        ("network", _, true) | ("auto", false, true) => "network",
        ("serial" | "auto", true, _) => "serial",
        _ => "none",
    };
    v["small_requests"] = serde_json::json!(small);
    v["large_transfers"] = serde_json::json!(if small == "serial" && path == "auto" && same { "network" } else { small });
    v
}

/// Asks the printer's run about its adb line, or to take the line anew (`adblink`'s own two
/// services): `ask` is "status" or "reconnect"; the answer as text.
pub fn line(m: &Machine, ask: &str) -> Result<String> {
    let port = uart_port(m).ok_or_else(|| anyhow!("this printer has no adb on a serial line"))?;
    let c = Connection::connect(port).context("the printer's adb line")?;
    let mut s = c.open(&format!("scribbler:{ask}"))?;
    let mut text = String::new();
    s.read_to_string(&mut text)?;
    Ok(text)
}

// ---- the connection a printer's window keeps

pub const LINK_OFF: i32 = 0;
pub const LINK_CONNECTING: i32 = 1;
pub const LINK_CONNECTED: i32 = 2;

/// Connected when asked to be, and only then: nothing is opened by itself, and after the
/// connection ended (the printer stopped, "Disconnect") it stays so until asked again.
pub struct Link {
    id: String,
    conn: Mutex<Option<Connection>>,
    /// (LINK_..., why not connected: empty before the first try)
    state: Mutex<(i32, String)>,
    generation: AtomicU64,
}

impl Link {
    pub fn new(id: &str) -> Arc<Link> {
        Arc::new(Link { id: id.to_string(), conn: Mutex::new(None), state: Mutex::new((LINK_OFF, String::new())), generation: AtomicU64::new(1) })
    }

    fn set(&self, state: i32, why: &str) {
        *self.state.lock().unwrap() = (state, why.to_string());
        self.generation.fetch_add(1, Ordering::SeqCst);
    }

    /// Connects (a few seconds at most); the outcome is in `state` too.
    pub fn connect(&self) -> Result<()> {
        if self.connection().is_some() {
            return Ok(());
        }
        self.set(LINK_CONNECTING, "");
        let r = Machine::open(&self.id).and_then(|m| {
            if !m.running() {
                bail!("the printer is off");
            }
            Connection::to(&m)
        });
        match r {
            Ok(c) => {
                *self.conn.lock().unwrap() = Some(c);
                self.set(LINK_CONNECTED, "");
                Ok(())
            }
            Err(e) => {
                self.set(LINK_OFF, &format!("{e:#}"));
                Err(e)
            }
        }
    }

    pub fn disconnect(&self) {
        if let Some(c) = self.conn.lock().unwrap().take() {
            c.close();
        }
        self.set(LINK_OFF, "disconnected");
    }

    /// The connection while it lives. One that ended by itself is noticed here.
    pub fn connection(&self) -> Option<Connection> {
        let mut c = self.conn.lock().unwrap();
        match c.as_ref() {
            Some(conn) if conn.alive() => Some(conn.clone()),
            Some(conn) => {
                let why = conn.ended();
                *c = None;
                drop(c);
                self.set(LINK_OFF, &why);
                None
            }
            None => None,
        }
    }

    pub fn state(&self) -> (i32, String) {
        self.connection();
        self.state.lock().unwrap().clone()
    }

    pub fn generation(&self) -> u64 {
        self.generation.load(Ordering::SeqCst)
    }
}

#[cfg(test)]
pub(crate) mod tests {
    use super::*;
    use std::net::TcpListener;

    /// Connections dropped end at once (not when this program ends): nocry-adbd takes 16 hosts
    /// at a time, and a launcher or a wait that connects again and again would run out. A
    /// stream keeps its connection after the Connection is dropped.
    #[test]
    fn dropped_connections_end() {
        let l = TcpListener::bind(("127.0.0.1", 0)).unwrap();
        let port = l.local_addr().unwrap().port();
        let live = Arc::new(AtomicU32::new(0));
        let live2 = live.clone();
        std::thread::spawn(move || {
            while let Ok((mut s, _)) = l.accept() {
                let live = live2.clone();
                live.fetch_add(1, Ordering::SeqCst);
                std::thread::spawn(move || {
                    if Message::read(&mut s).is_ok() && Message::new(A_CNXN, VERSION, MAX_PAYLOAD, b"device::\0").write(&mut s).is_ok() {
                        while let Ok((m, _)) = Message::read_unchecked(&mut s) {
                            if m.command == A_OPEN {
                                // "shell:" streams stay open; their data is echoed
                                let _ = Message::new(A_OKAY, 7, m.arg0, b"").write_with(&mut s, false);
                            } else if m.command == A_WRTE {
                                let _ = Message::new(A_OKAY, 7, m.arg0, b"").write_with(&mut s, false);
                                let _ = Message::new(A_WRTE, 7, m.arg0, &m.data).write_with(&mut s, false);
                            }
                        }
                    }
                    live.fetch_sub(1, Ordering::SeqCst);
                });
            }
        });
        let settle = |want: u32| {
            let until = Instant::now() + Duration::from_secs(5);
            while live.load(Ordering::SeqCst) != want && Instant::now() < until {
                std::thread::sleep(Duration::from_millis(10));
            }
            live.load(Ordering::SeqCst)
        };
        for _ in 0..40 {
            let c = Connection::connect(port).unwrap();
            let c2 = c.clone();
            drop(c);
            assert!(c2.alive());
        }
        assert_eq!(settle(0), 0, "connections left open after their drop");
        // a stream outlives its Connection, and ends the connection when it goes
        let mut s = Connection::connect(port).unwrap().open("shell:").unwrap();
        assert_eq!(settle(1), 1);
        s.write_all(b"hi").unwrap();
        let mut b = [0u8; 2];
        s.read_exact(&mut b).unwrap();
        assert_eq!(&b, b"hi");
        drop(s);
        assert_eq!(settle(0), 0);
    }

    #[test]
    fn a_message_and_its_header() {
        let m = Message::new(A_CNXN, VERSION_SUMS, MAX_PAYLOAD_OLD, b"host::\0");
        // as android-tools writes it: "CNXN", version, 4096, 7 bytes, their sum, "CNXN" with all bits turned
        assert_eq!(m.header(), [0x43, 0x4e, 0x58, 0x4e, 0, 0, 0, 1, 0, 0x10, 0, 0, 7, 0, 0, 0, 0x32, 0x02, 0, 0, 0xbc, 0xb1, 0xa7, 0xb1]);
        // what this client offers: the version without sums, 1 MiB; without the sum, 0 in its place
        assert_eq!(Message::new(A_CNXN, VERSION, MAX_PAYLOAD, b"host::\0").header_with(false)[4..20], [1, 0, 0, 1, 0, 0, 0x10, 0, 7, 0, 0, 0, 0, 0, 0, 0]);
        let mut wire = Vec::new();
        Message::new(A_WRTE, 1, 2, b"abc").write_with(&mut wire, false).unwrap();
        assert!(Message::read(&mut &wire[..]).is_err());
        assert_eq!(Message::read_with(&mut &wire[..], false).unwrap().data, b"abc");
        assert_eq!(features("device::ro.product.name=hi;ro.product.model=x;features=shell_v2,stat_v2,ls_v2"), ["shell_v2", "stat_v2", "ls_v2"]);
        assert!(features("device::").is_empty() && features("device").is_empty());
        let mut wire = Vec::new();
        m.write(&mut wire).unwrap();
        assert_eq!(wire.len(), 31);
        assert_eq!(Message::read(&mut &wire[..]).unwrap(), m);
        // a damaged byte, a wrong magic, an absurd length
        let mut bad = wire.clone();
        bad[30] ^= 1;
        assert!(Message::read(&mut &bad[..]).is_err());
        let mut bad = wire.clone();
        bad[20] ^= 1;
        assert!(Message::read(&mut &bad[..]).is_err());
        let mut h = Message::new(A_WRTE, 1, 2, b"").header();
        h[12..16].copy_from_slice(&(64u32 << 20).to_le_bytes());
        assert!(Message::parse_header(&h).is_err());
        assert_eq!(Message::parse_header(&Message::new(A_OKAY, 5, 9, b"").header()).unwrap(), (A_OKAY, 5, 9, 0, 0));
    }

    /// A daemon for the tests, as the old one behaves (version 0x01000000, sums checked both
    /// ways): a greeting; "shell:echo X" answers X and closes; "shell:" echoes what it is sent
    /// in capitals until "exit"; "big:N" sends N bytes in messages of its maximum, each after
    /// the OKAY to the one before; "sink:" counts what it is sent and says the count at ".";
    /// anything else is refused. Returns its port and what it saw: (the most data in one
    /// message of ours, messages of ours sent before the OKAY to the one before).
    pub(crate) fn fake_daemon(max: u32, auth: bool) -> (u16, Arc<Mutex<(usize, usize)>>) {
        fake_daemon_with(VERSION_SUMS, max, auth, "device::", None)
    }

    /// The new daemon's way: version 0x01000001 (no sums: ours must be 0), the shell protocol
    /// ("shell,v2,raw:echo X" - X; "shell,v2,raw:fail N TEXT" - TEXT as errors, status N;
    /// "shell,v2,pty,...:" - its input in capitals, "WINDOW RxC" for a window size, status N
    /// at "exit N").
    pub(crate) fn fake_new_daemon(max: u32) -> (u16, Arc<Mutex<(usize, usize)>>) {
        fake_daemon_with(VERSION, max, false, "device::features=shell_v2,stat_v2,ls_v2", None)
    }

    /// What a service of a test's own does with bytes sent to it (first called with none, when
    /// it is opened): bytes to answer, and whether to close the stream after them.
    pub(crate) type Handler = Box<dyn FnMut(&[u8]) -> (Vec<u8>, bool) + Send>;
    /// Asked with each service's name before the daemon's own are tried.
    pub(crate) type Services = Arc<dyn Fn(&str) -> Option<Handler> + Send + Sync>;

    struct Extra {
        handler: Handler,
        peer: u32,
        queue: VecDeque<u8>,
        awaiting: bool,
        close: bool,
    }

    /// Sends the next piece of a service's answer if the one before has its OKAY; true when the stream is done with.
    fn pump(e: &mut Extra, id: u32, max: u32, s: &mut TcpStream, sums: bool) -> bool {
        if e.awaiting {
            return false;
        }
        if e.queue.is_empty() {
            if e.close {
                let _ = Message::new(A_CLSE, id, e.peer, b"").write_with(s, sums);
            }
            return e.close;
        }
        let n = e.queue.len().min(max as usize);
        let piece: Vec<u8> = e.queue.drain(..n).collect();
        e.awaiting = true;
        let _ = Message::new(A_WRTE, id, e.peer, &piece).write_with(s, sums);
        false
    }

    /// The fake shell protocol's answer to packets of ours (whole ones, as this client sends
    /// them): (bytes, the end).
    fn fake_shell_v2(data: &[u8]) -> (Vec<u8>, bool) {
        let (mut out, mut at) = (Vec::new(), 0);
        while at + 5 <= data.len() {
            let len = u32::from_le_bytes(data[at + 1..at + 5].try_into().unwrap()) as usize;
            let body = &data[at + 5..at + 5 + len];
            match data[at] {
                SHELL_WINDOW => out.extend(shell_packet(SHELL_STDOUT, format!("WINDOW {}", String::from_utf8_lossy(body).trim_end_matches('\0').split(',').next().unwrap()).as_bytes())),
                SHELL_STDIN => match std::str::from_utf8(body).ok().and_then(|b| b.strip_prefix("exit ")).and_then(|b| b.trim().parse::<u8>().ok()) {
                    Some(n) => {
                        out.extend(shell_packet(SHELL_EXIT, &[n]));
                        return (out, true);
                    }
                    None => out.extend(shell_packet(SHELL_STDOUT, &body.to_ascii_uppercase())),
                },
                other => panic!("the fake shell was sent a packet of kind {other}"),
            }
            at += 5 + len;
        }
        (out, false)
    }

    /// A one-shot command of the fake shell protocol: its packets.
    fn fake_shell_v2_command(command: &str) -> Vec<u8> {
        let mut out = Vec::new();
        if let Some(text) = command.strip_prefix("echo ") {
            out.extend(shell_packet(SHELL_STDOUT, format!("{text}\n").as_bytes()));
            out.extend(shell_packet(SHELL_EXIT, &[0]));
        } else if let Some(rest) = command.strip_prefix("fail ") {
            let (n, text) = rest.split_once(' ').unwrap();
            out.extend(shell_packet(SHELL_STDOUT, b"some output\n"));
            out.extend(shell_packet(SHELL_STDERR, format!("{text}\n").as_bytes()));
            out.extend(shell_packet(SHELL_EXIT, &[n.parse().unwrap()]));
        } else {
            out.extend(shell_packet(SHELL_STDERR, b"sh: not found\n"));
            out.extend(shell_packet(SHELL_EXIT, &[127]));
        }
        out
    }

    /// As `fake_daemon`, with the protocol's version (VERSION_SUMS: sums checked both ways;
    /// VERSION: none, ours must be 0), the daemon's greeting and services of the test's own
    /// (the file protocol's tests) given.
    pub(crate) fn fake_daemon_with(version: u32, max: u32, auth: bool, banner: &'static str, services: Option<Services>) -> (u16, Arc<Mutex<(usize, usize)>>) {
        let sums = version < VERSION;
        let l = TcpListener::bind(("127.0.0.1", 0)).unwrap();
        let port = l.local_addr().unwrap().port();
        let seen = Arc::new(Mutex::new((0usize, 0usize)));
        let seen2 = seen.clone();
        std::thread::spawn(move || {
            while let Ok((mut s, _)) = l.accept() {
                let seen = seen2.clone();
                let services = services.clone();
                std::thread::spawn(move || {
                    let mut extra: HashMap<u32, Extra> = HashMap::new();
                    // the client offers the newer version and large messages; the greeting carries its sum
                    let Ok(hello) = Message::read(&mut s) else { return };
                    assert_eq!((hello.command, hello.arg0, hello.arg1, hello.data.as_slice()), (A_CNXN, VERSION, MAX_PAYLOAD, HELLO));
                    if auth {
                        let _ = Message::new(A_AUTH, 1, 0, &[7u8; 20]).write(&mut s);
                        return;
                    }
                    Message::new(A_CNXN, version, max, format!("{banner}\0").as_bytes()).write(&mut s).unwrap();
                    // by our stream number: (the service, bytes still to send, bytes taken in, our OKAY awaited)
                    let mut open: HashMap<u32, (String, usize, usize)> = HashMap::new();
                    let mut next = 100u32;
                    // the old daemon checks each message's sum (one that is wrong ends the connection); the new one wants none
                    while let Ok((m, sum)) = Message::read_unchecked(&mut s) {
                        if sum != if sums { checksum(&m.data) } else { 0 } {
                            eprintln!("fake daemon: a message with the sum {sum:#x}, in version {version:#x}");
                            return;
                        }
                        {
                            let mut seen = seen.lock().unwrap();
                            seen.0 = seen.0.max(m.data.len());
                        }
                        match m.command {
                            A_OPEN => {
                                let service = String::from_utf8_lossy(&m.data).trim_end_matches('\0').to_string();
                                next += 1;
                                let id = next;
                                let v2: Option<Handler> = match service.strip_prefix("shell,v2,") {
                                    _ if sums => None,
                                    Some(rest) if rest.starts_with("raw:") => {
                                        let mut out = fake_shell_v2_command(&rest[4..]);
                                        Some(Box::new(move |_| (std::mem::take(&mut out), true)))
                                    }
                                    Some(rest) if rest.starts_with("pty,TERM=xterm:") => Some(Box::new(|data: &[u8]| fake_shell_v2(data))),
                                    _ => None,
                                };
                                if let Some(handler) = services.as_ref().and_then(|f| f(&service)).or(v2) {
                                    Message::new(A_OKAY, id, m.arg0, b"").write_with(&mut s, sums).unwrap();
                                    let mut e = Extra { handler, peer: m.arg0, queue: VecDeque::new(), awaiting: false, close: false };
                                    let (out, close) = (e.handler)(b"");
                                    e.queue.extend(out);
                                    e.close = close;
                                    if !pump(&mut e, id, max, &mut s, sums) {
                                        extra.insert(id, e);
                                    }
                                } else if let Some(text) = service.strip_prefix("shell:echo ") {
                                    Message::new(A_OKAY, id, m.arg0, b"").write_with(&mut s, sums).unwrap();
                                    Message::new(A_WRTE, id, m.arg0, format!("{text}\r\n").as_bytes()).write_with(&mut s, sums).unwrap();
                                    Message::new(A_CLSE, id, m.arg0, b"").write_with(&mut s, sums).unwrap();
                                } else if service == "shell:" || service == "sink:" {
                                    Message::new(A_OKAY, id, m.arg0, b"").write_with(&mut s, sums).unwrap();
                                    open.insert(id, (service, 0, 0));
                                } else if let Some(n) = service.strip_prefix("big:") {
                                    let n: usize = n.parse().unwrap();
                                    Message::new(A_OKAY, id, m.arg0, b"").write_with(&mut s, sums).unwrap();
                                    let first = n.min(max as usize);
                                    Message::new(A_WRTE, id, m.arg0, &vec![b'x'; first]).write_with(&mut s, sums).unwrap();
                                    open.insert(id, (service, n - first, 0));
                                } else {
                                    Message::new(A_CLSE, 0, m.arg0, b"").write_with(&mut s, sums).unwrap();
                                }
                            }
                            A_WRTE if extra.contains_key(&m.arg1) => {
                                let _ = Message::new(A_OKAY, m.arg1, m.arg0, b"").write_with(&mut s, sums);
                                let e = extra.get_mut(&m.arg1).unwrap();
                                if !e.close {
                                    let (out, close) = (e.handler)(&m.data);
                                    e.queue.extend(out);
                                    e.close = close;
                                }
                                if pump(e, m.arg1, max, &mut s, sums) {
                                    extra.remove(&m.arg1);
                                }
                            }
                            A_OKAY if extra.contains_key(&m.arg1) => {
                                let e = extra.get_mut(&m.arg1).unwrap();
                                e.awaiting = false;
                                if pump(e, m.arg1, max, &mut s, sums) {
                                    extra.remove(&m.arg1);
                                }
                            }
                            A_WRTE => {
                                let Some(o) = open.get_mut(&m.arg1) else { continue };
                                Message::new(A_OKAY, m.arg1, m.arg0, b"").write_with(&mut s, sums).unwrap();
                                if o.0 == "sink:" {
                                    o.2 += m.data.len();
                                    if m.data.ends_with(b".") {
                                        Message::new(A_WRTE, m.arg1, m.arg0, o.2.to_string().as_bytes()).write_with(&mut s, sums).unwrap();
                                    }
                                } else if m.data == b"exit\r" {
                                    Message::new(A_CLSE, m.arg1, m.arg0, b"").write_with(&mut s, sums).unwrap();
                                    open.remove(&m.arg1);
                                } else {
                                    Message::new(A_WRTE, m.arg1, m.arg0, &m.data.to_ascii_uppercase()).write_with(&mut s, sums).unwrap();
                                }
                            }
                            A_OKAY => {
                                // our OKAY to its WRTE: the next piece of a big answer, or its end
                                let Some(o) = open.get_mut(&m.arg1) else { continue };
                                if o.0.starts_with("big:") {
                                    if o.1 == 0 {
                                        Message::new(A_CLSE, m.arg1, m.arg0, b"").write_with(&mut s, sums).unwrap();
                                        open.remove(&m.arg1);
                                    } else {
                                        let n = o.1.min(max as usize);
                                        o.1 -= n;
                                        Message::new(A_WRTE, m.arg1, m.arg0, &vec![b'x'; n]).write_with(&mut s, sums).unwrap();
                                    }
                                }
                            }
                            A_CLSE => {
                                open.remove(&m.arg1);
                                extra.remove(&m.arg1);
                            }
                            _ => {}
                        }
                    }
                });
            }
        });
        (port, seen)
    }

    #[test]
    fn a_connection_and_its_streams() {
        // the old daemon's way (here with messages of 1024 bytes at most) ...
        let (port, seen) = fake_daemon(1024, false);
        streams(port, &seen, 1024);
        // ... and the new one's: no sums, a payload of 1 MiB
        let (port, seen) = fake_new_daemon(MAX_PAYLOAD);
        streams(port, &seen, MAX_PAYLOAD as usize);
    }

    fn streams(port: u16, seen: &Arc<Mutex<(usize, usize)>>, max: usize) {
        let c = Connection::connect(port).unwrap();
        assert!(c.alive());
        assert_eq!(c.agreed(), (if max > 4096 { VERSION } else { VERSION_SUMS }, max));
        // a one-shot command: its output, then the end
        // (the old daemon through a terminal, the new one in the shell protocol without one)
        assert_eq!(c.run("echo hello there").unwrap(), if max > 4096 { &b"hello there\n"[..] } else { &b"hello there\r\n"[..] });
        // a service the daemon does not have
        assert!(c.open("nonsense:").err().unwrap().to_string().contains("refused"));
        // two streams at once on the one connection, each its own
        let mut a = c.open("shell:").unwrap();
        let mut b = c.open("shell:").unwrap();
        a.write_all(b"first").unwrap();
        b.write_all(b"second").unwrap();
        let mut buf = [0u8; 16];
        assert_eq!((b.read(&mut buf).unwrap(), &buf[..6]), (6, &b"SECOND"[..]));
        assert_eq!((a.read(&mut buf).unwrap(), &buf[..5]), (5, &b"FIRST"[..]));
        // nothing to read: the time given, then an error of that kind
        a.set_timeout(Some(Duration::from_millis(50))).unwrap();
        assert_eq!(a.read(&mut buf).unwrap_err().kind(), std::io::ErrorKind::TimedOut);
        a.set_timeout(None).unwrap();
        // the far end closes a stream: reads end, writes fail; the other stream goes on
        a.write_all(b"exit\r").unwrap();
        assert_eq!(a.read(&mut buf).unwrap(), 0);
        assert!(a.write_all(b"more").is_err());
        b.write_all(b"still").unwrap();
        assert_eq!((b.read(&mut buf).unwrap(), &buf[..5]), (5, &b"STILL"[..]));
        // much data out: in messages no larger than the daemon takes, each after the OKAY to the one before
        let mut sink = c.open("sink:").unwrap();
        sink.write_all(&vec![b'y'; 10_000]).unwrap();
        sink.write_all(b".").unwrap();
        let n = sink.read(&mut buf).unwrap();
        assert_eq!(&buf[..n], b"10001");
        assert_eq!(seen.lock().unwrap().0, max.min(10_000));
        // much data in (more than a stream holds unread: the daemon is told to send more as it is read)
        for len in [70_000, 3_000_000] {
            let mut big = c.open(&format!("big:{len}")).unwrap();
            let mut all = Vec::new();
            big.read_to_end(&mut all).unwrap();
            assert!(all.len() == len && all.iter().all(|b| *b == b'x'));
        }
        // a whole message at a time out
        let mut sink = c.open("sink:").unwrap();
        sink.write_all(&vec![b'y'; 2_500_000]).unwrap();
        sink.write_all(b".").unwrap();
        let n = sink.read(&mut buf).unwrap();
        assert_eq!(&buf[..n], b"2500001");
        assert_eq!(seen.lock().unwrap().0, max);
        // closed from here: the connection's streams end
        c.close();
        assert_eq!(b.read(&mut buf).unwrap(), 0);
        assert!(!c.alive() && c.open("shell:").is_err());
    }

    #[test]
    fn the_old_daemon_answers_with_its_own() {
        // offered 1 MiB and the version without sums, android-tools 4.2.2 answers with the first
        // version and 4096: that is what goes (the fake daemon ends the connection at a wrong sum)
        let (port, seen) = fake_daemon(MAX_PAYLOAD_OLD, false);
        let c = Connection::connect(port).unwrap();
        assert_eq!(c.agreed(), (VERSION_SUMS, 4096));
        assert!(!c.shell_v2() && c.features().is_empty());
        let mut sink = c.open("sink:").unwrap();
        sink.write_all(&vec![b'y'; 100_000]).unwrap();
        sink.write_all(b".").unwrap();
        let mut buf = [0u8; 16];
        let n = sink.read(&mut buf).unwrap();
        assert_eq!((&buf[..n], seen.lock().unwrap().0), (&b"100001"[..], 4096));
        // no shell protocol: output and errors come together, no exit status
        assert_eq!(c.run_status("echo old").unwrap(), (b"old\r\n".to_vec(), None));
        assert!(c.alive());
        // a daemon that answers with a larger payload than offered is held to the offer
        let (port, _) = fake_new_daemon(8 << 20);
        assert_eq!(Connection::connect(port).unwrap().agreed(), (VERSION, MAX_PAYLOAD as usize));
    }

    #[test]
    fn the_shell_protocol() {
        let (port, _) = fake_new_daemon(MAX_PAYLOAD);
        let c = Connection::connect(port).unwrap();
        assert!(c.shell_v2() && c.has("stat_v2"));
        // a command: its output and errors apart, its exit status
        assert_eq!(c.run_status("echo hello there").unwrap(), (b"hello there\n".to_vec(), Some(0)));
        let (mut out, mut err) = (Vec::new(), Vec::new());
        let status = c.exec("fail 3 it went wrong", &mut |e, b| if e { err.extend_from_slice(b) } else { out.extend_from_slice(b) }).unwrap();
        assert_eq!((status, out.as_slice(), err.as_slice()), (Some(3), &b"some output\n"[..], &b"it went wrong\n"[..]));
        // a shell on a terminal: input and output as on the plain one, the window's size told, the end's status learnt
        let mut sh = c.shell().unwrap();
        sh.write_all(b"ls\r").unwrap();
        let mut buf = [0u8; 64];
        let n = sh.read(&mut buf).unwrap();
        assert_eq!(&buf[..n], b"LS\r");
        sh.window(40, 132);
        let n = sh.read(&mut buf).unwrap();
        assert_eq!(&buf[..n], b"WINDOW 40x132");
        // (read in small pieces, a packet comes whole all the same)
        let mut other = sh.try_clone_box().unwrap();
        other.write_all(b"abcdef").unwrap();
        let mut got = Vec::new();
        while got.len() < 6 {
            let n = sh.read(&mut buf[..4]).unwrap();
            got.extend_from_slice(&buf[..n]);
        }
        assert_eq!(got, b"ABCDEF");
        assert_eq!(sh.exit_status(), None);
        sh.write_all(b"exit 5").unwrap();
        assert_eq!(sh.read(&mut buf).unwrap(), 0);
        assert_eq!((sh.exit_status(), other.exit_status()), (Some(5), Some(5)));
        // the files' commands learn the status this way too
        assert_eq!(crate::adbfiles::sh(&c, "echo fine").unwrap(), "fine");
        assert_eq!(crate::adbfiles::sh(&c, "fail 1 rm: can't remove 'x'").unwrap_err().to_string(), "rm: can't remove 'x'");
    }

    #[test]
    fn a_daemon_that_wants_a_key_or_is_not_there() {
        let (port, _) = fake_daemon(4096, true);
        assert!(Connection::connect(port).err().unwrap().to_string().contains("asks for a key"));
        // a port nobody listens on
        let free = TcpListener::bind(("127.0.0.1", 0)).unwrap().local_addr().unwrap().port();
        assert!(Connection::connect(free).is_err());
        // something that takes the connection and says nothing sensible
        let l = TcpListener::bind(("127.0.0.1", 0)).unwrap();
        let p = l.local_addr().unwrap().port();
        std::thread::spawn(move || {
            let (mut s, _) = l.accept().unwrap();
            let _ = s.write_all(b"SSH-2.0-something else entirely....");
        });
        assert!(Connection::connect(p).is_err());
    }
}
