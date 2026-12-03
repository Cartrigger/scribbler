//! The adb line against a daemon inside the test that behaves as nocry-adbd does on a serial
//! line (serial.md): it speaks first and again until greeted, answers a CNXN with a CNXN at any
//! time, falls out of a session at what is no message. The "line" is a socket of this computer
//! that the daemon serves, as the emulator serves a UART's.

use super::*;
use crate::adb::Connection;
use std::sync::atomic::AtomicU32;

struct Daemon {
    line: u16,
    /// something was written to the line before the daemon had spoken (since its start, or its restart)
    early: AtomicBool,
    /// it does not speak yet
    quiet: AtomicBool,
    /// its answer to a CNXN comes after an announcement that crossed it
    crossed: AtomicBool,
    /// asked to end and start anew: another instance, the line closed in between
    restart: AtomicBool,
    online: AtomicBool,
    spoken: AtomicBool,
    instance: AtomicU32,
    /// CNXNs of the host's it has had
    greeted: AtomicU32,
    /// noise it sends before its first announcement
    noise: Vec<u8>,
}

impl Daemon {
    fn banner(&self) -> Vec<u8> {
        format!("device::nocry.instance={:032x};ro.product.name=test", self.instance.load(Ordering::SeqCst)).into_bytes()
    }

    fn start(noise: &[u8], quiet: bool) -> Arc<Daemon> {
        let l = TcpListener::bind(("127.0.0.1", 0)).unwrap();
        let d = Arc::new(Daemon { line: l.local_addr().unwrap().port(), early: AtomicBool::new(false), quiet: AtomicBool::new(quiet), crossed: AtomicBool::new(false),
                                  restart: AtomicBool::new(false), online: AtomicBool::new(false), spoken: AtomicBool::new(false),
                                  instance: AtomicU32::new(1), greeted: AtomicU32::new(0), noise: noise.to_vec() });
        let me = d.clone();
        std::thread::spawn(move || {
            while let Ok((s, _)) = l.accept() {
                me.serve(s);
            }
        });
        d
    }

    /// One client of the line's socket (the link), until it lets go. Whether the daemon is in a
    /// session stays as it is between two of them: the daemon knows nothing of the socket.
    fn serve(&self, mut s: TcpStream) {
        s.set_read_timeout(Some(Duration::from_millis(20))).unwrap();
        let send = |s: &mut TcpStream, m: Message| m.write_with(s, m.command == A_CNXN).is_ok();
        let (mut buf, mut chunk) = (Vec::new(), vec![0u8; 65536]);
        let mut announce_at = Instant::now() + Duration::from_millis(150);
        // by the host's stream number: (its service, bytes still to send, bytes taken in)
        let mut open: HashMap<u32, (String, usize, usize)> = HashMap::new();
        let mut max = MAX_PAYLOAD as usize;
        loop {
            if self.restart.swap(false, Ordering::SeqCst) {
                self.instance.fetch_add(1, Ordering::SeqCst);
                self.online.store(false, Ordering::SeqCst);
                self.spoken.store(false, Ordering::SeqCst);
                open.clear();
                buf.clear();
                announce_at = Instant::now() + Duration::from_millis(400);
            }
            if !self.online.load(Ordering::SeqCst) && !self.quiet.load(Ordering::SeqCst) && Instant::now() >= announce_at {
                if !self.spoken.swap(true, Ordering::SeqCst) && s.write_all(&self.noise).is_err() {
                    return;
                }
                if !send(&mut s, Message::new(A_CNXN, VERSION, MAX_PAYLOAD, &self.banner())) {
                    return;
                }
                announce_at = Instant::now() + Duration::from_millis(300);
            }
            match s.read(&mut chunk) {
                Ok(0) => return,
                Ok(n) => {
                    if !self.spoken.load(Ordering::SeqCst) {
                        self.early.store(true, Ordering::SeqCst);
                    }
                    buf.extend_from_slice(&chunk[..n]);
                }
                Err(e) if matches!(e.kind(), std::io::ErrorKind::WouldBlock | std::io::ErrorKind::TimedOut) => continue,
                Err(_) => return,
            }
            loop {
                let online = self.online.load(Ordering::SeqCst);
                let m = match next(&buf, MAX_PAYLOAD, !online) {
                    Next::More => break,
                    Next::Skip => {
                        buf.remove(0);
                        if online {
                            // it could not follow: the session is over, and it says so
                            self.online.store(false, Ordering::SeqCst);
                            open.clear();
                            announce_at = Instant::now();
                        }
                        continue;
                    }
                    Next::Message(m, _) => {
                        buf.drain(..24 + m.data.len());
                        m
                    }
                };
                match m.command {
                    A_CNXN => {
                        self.greeted.fetch_add(1, Ordering::SeqCst);
                        self.online.store(true, Ordering::SeqCst);
                        open.clear();
                        max = (m.arg1 as usize).min(MAX_PAYLOAD as usize);
                        if self.crossed.load(Ordering::SeqCst) {
                            send(&mut s, Message::new(A_CNXN, VERSION, MAX_PAYLOAD, &self.banner()));
                        }
                        send(&mut s, Message::new(A_CNXN, VERSION, max as u32, &self.banner()));
                    }
                    A_OPEN => {
                        let service = String::from_utf8_lossy(&m.data).trim_end_matches('\0').to_string();
                        assert!(!open.contains_key(&m.arg0), "two streams of the line with the number {}", m.arg0);
                        let id = m.arg0 + 1000;
                        if let Some(text) = service.strip_prefix("shell:echo ") {
                            send(&mut s, Message::new(A_OKAY, id, m.arg0, b""));
                            send(&mut s, Message::new(A_WRTE, id, m.arg0, format!("{text}\r\n").as_bytes()));
                            send(&mut s, Message::new(A_CLSE, id, m.arg0, b""));
                        } else if let Some(n) = service.strip_prefix("big:") {
                            let n: usize = n.parse().unwrap();
                            send(&mut s, Message::new(A_OKAY, id, m.arg0, b""));
                            let first = n.min(max);
                            send(&mut s, Message::new(A_WRTE, id, m.arg0, &vec![b'x'; first]));
                            open.insert(m.arg0, (service, n - first, 0));
                        } else if service == "sink:" || service == "shell:" {
                            send(&mut s, Message::new(A_OKAY, id, m.arg0, b""));
                            open.insert(m.arg0, (service, 0, 0));
                        } else {
                            send(&mut s, Message::new(A_CLSE, 0, m.arg0, b""));
                        }
                    }
                    A_WRTE => {
                        let Some(o) = open.get_mut(&m.arg0) else { continue };
                        assert!(m.data.len() <= max, "a message of {} bytes on the line", m.data.len());
                        send(&mut s, Message::new(A_OKAY, m.arg1, m.arg0, b""));
                        if o.0 == "sink:" {
                            o.2 += m.data.len();
                            if m.data.ends_with(b".") {
                                send(&mut s, Message::new(A_WRTE, m.arg1, m.arg0, o.2.to_string().as_bytes()));
                            }
                        } else {
                            send(&mut s, Message::new(A_WRTE, m.arg1, m.arg0, &m.data.to_ascii_uppercase()));
                        }
                    }
                    A_OKAY => {
                        let Some(o) = open.get_mut(&m.arg0) else { continue };
                        if o.0.starts_with("big:") {
                            if o.1 == 0 {
                                send(&mut s, Message::new(A_CLSE, m.arg1, m.arg0, b""));
                                open.remove(&m.arg0);
                            } else {
                                let n = o.1.min(max);
                                o.1 -= n;
                                send(&mut s, Message::new(A_WRTE, m.arg1, m.arg0, &vec![b'x'; n]));
                            }
                        }
                    }
                    A_CLSE => {
                        open.remove(&m.arg0);
                    }
                    _ => {}
                }
            }
        }
    }
}

/// A link on the daemon's line: the port for clients, and its stop.
fn link(d: &Daemon, resets: Option<u16>) -> (u16, Arc<AtomicBool>) {
    let port = TcpListener::bind(("127.0.0.1", 0)).unwrap().local_addr().unwrap().port();
    let stop = Arc::new(AtomicBool::new(false));
    let file = std::env::temp_dir().join(format!("scribbler-adblink-test-{}-{port}.json", std::process::id()));
    serve(Endpoint::Tcp(d.line), port, resets.map(Endpoint::Tcp), file, stop.clone()).unwrap();
    (port, stop)
}

/// A connection through the link once the line is up (the daemon speaks a little after its start).
fn connect(port: u16) -> Connection {
    let until = Instant::now() + Duration::from_secs(15);
    loop {
        match Connection::connect(port) {
            Ok(c) => return c,
            Err(e) if Instant::now() >= until => panic!("no session on the line: {e:#}"),
            Err(_) => std::thread::sleep(Duration::from_millis(50)),
        }
    }
}

#[test]
fn the_daemon_speaks_first() {
    // noise before its announcement (a console's tail, half a message) is passed over
    let mut noise = b"[    1.234] random: crng init done\r\n".to_vec();
    noise.extend_from_slice(&Message::new(A_WRTE, 1, 2, b"the tail of something").header()[3..]);
    let d = Daemon::start(&noise, true);
    let (port, stop) = link(&d, None);
    // a client that comes while the daemon is silent is not served, and nothing reaches the line
    assert!(Connection::connect(port).is_err());
    std::thread::sleep(Duration::from_millis(300));
    assert!(!d.early.load(Ordering::SeqCst) && d.greeted.load(Ordering::SeqCst) == 0);
    d.quiet.store(false, Ordering::SeqCst);
    let c = connect(port);
    assert!(!d.early.load(Ordering::SeqCst), "the line was written to before the daemon had spoken");
    assert_eq!(c.run("echo over the line").unwrap(), b"over the line\r\n");
    assert_eq!(c.instance().as_deref(), Some("00000000000000000000000000000001"));
    // (messages on the line are smaller than adb's megabyte: LINE_PAYLOAD)
    assert_eq!(c.agreed(), (VERSION, LINE_PAYLOAD as usize));
    // the link's own service: its state
    let mut s = c.open("scribbler:status").unwrap();
    let mut text = String::new();
    s.read_to_string(&mut text).unwrap();
    let v: Value = serde_json::from_str(&text).unwrap();
    assert_eq!((v["serial"].as_str(), v["instance"].as_str(), v["clients"].as_u64()), (Some("up"), Some("00000000000000000000000000000001"), Some(1)));
    assert!(c.open("scribbler:nonsense").is_err());
    stop.store(true, Ordering::SeqCst);
}

#[test]
fn many_clients_on_one_line() {
    let d = Daemon::start(b"", false);
    d.crossed.store(true, Ordering::SeqCst); // two CNXN in a row: the last is the answer, the session holds
    let (port, stop) = link(&d, None);
    let (a, b) = (connect(port), connect(port));
    assert_eq!(d.greeted.load(Ordering::SeqCst), 1, "the crossed announcement was taken for the session's end");
    // both clients number their streams from 1: on the line each has its own
    let (mut sa, mut sb) = (a.open("shell:").unwrap(), b.open("shell:").unwrap());
    sa.write_all(b"first").unwrap();
    sb.write_all(b"second").unwrap();
    let mut buf = [0u8; 16];
    assert_eq!((sb.read(&mut buf).unwrap(), &buf[..6]), (6, &b"SECOND"[..]));
    assert_eq!((sa.read(&mut buf).unwrap(), &buf[..5]), (5, &b"FIRST"[..]));
    // much data each way, on both at once
    let work = |c: Connection| std::thread::spawn(move || {
        let mut big = c.open("big:3000000").unwrap();
        let mut all = Vec::new();
        big.read_to_end(&mut all).unwrap();
        assert!(all.len() == 3_000_000 && all.iter().all(|x| *x == b'x'));
        let mut sink = c.open("sink:").unwrap();
        sink.write_all(&vec![b'y'; 2_500_000]).unwrap();
        sink.write_all(b".").unwrap();
        let mut buf = [0u8; 16];
        let n = sink.read(&mut buf).unwrap();
        assert_eq!(&buf[..n], b"2500001");
    });
    let (wa, wb) = (work(a.clone()), work(b.clone()));
    wa.join().unwrap();
    wb.join().unwrap();
    // one client goes: its streams are closed at the daemon, the other's go on
    drop(sa);
    drop(a);
    sb.write_all(b"still").unwrap();
    assert_eq!((sb.read(&mut buf).unwrap(), &buf[..5]), (5, &b"STILL"[..]));
    assert_eq!(d.greeted.load(Ordering::SeqCst), 1);
    stop.store(true, Ordering::SeqCst);
}

/// An adb client of the first protocol version (sums, 4096 bytes a message), as programs older
/// than 2016 are: the daemon's large messages come to it in pieces, each with its sum.
#[test]
fn an_old_client() {
    let d = Daemon::start(b"", false);
    let (port, stop) = link(&d, None);
    drop(connect(port));
    let mut s = TcpStream::connect(("127.0.0.1", port)).unwrap();
    Message::new(A_CNXN, VERSION_SUMS, 4096, b"host::\0").write(&mut s).unwrap();
    let hello = Message::read(&mut s).unwrap();
    assert_eq!((hello.command, hello.arg0, hello.arg1), (A_CNXN, VERSION_SUMS, 4096));
    assert!(hello.data.ends_with(b"\0") && instance(&String::from_utf8_lossy(&hello.data)).is_some());
    Message::new(A_OPEN, 7, 0, b"big:10000\0").write(&mut s).unwrap();
    let okay = Message::read(&mut s).unwrap();
    assert_eq!((okay.command, okay.arg1), (A_OKAY, 7));
    let (mut got, mut pieces) = (0, Vec::new());
    loop {
        let m = Message::read(&mut s).unwrap();
        if m.command == A_CLSE {
            break;
        }
        assert_eq!((m.command, m.arg1), (A_WRTE, 7));
        got += m.data.len();
        pieces.push(m.data.len());
        Message::new(A_OKAY, 7, m.arg0, b"").write(&mut s).unwrap();
    }
    assert_eq!((got, pieces), (10000, vec![4096, 4096, 1808]));
    stop.store(true, Ordering::SeqCst);
}

#[test]
fn the_daemon_starts_anew() {
    let d = Daemon::start(b"", false);
    let (port, stop) = link(&d, None);
    let c = connect(port);
    let mut sh = c.open("shell:").unwrap();
    assert_eq!(c.instance().as_deref(), Some("00000000000000000000000000000001"));
    // restarted: its line closed for a while, then its CNXN in the middle of our session
    d.restart.store(true, Ordering::SeqCst);
    let mut buf = [0u8; 8];
    assert_eq!(sh.read(&mut buf).unwrap(), 0, "the stream of the old session was not ended");
    assert!(!c.alive());
    let c = connect(port);
    assert_eq!(c.instance().as_deref(), Some("00000000000000000000000000000002"));
    assert_eq!(c.run("echo again").unwrap(), b"again\r\n");
    assert!(!d.early.load(Ordering::SeqCst), "the line was written to while the daemon was away");
    stop.store(true, Ordering::SeqCst);
}

#[test]
fn garbage_in_a_session() {
    let d = Daemon::start(b"", false);
    let (port, stop) = link(&d, None);
    let c = connect(port);
    assert_eq!(c.run("echo fine").unwrap(), b"fine\r\n");
    // the daemon falls out of the session (what it got was no message) and announces itself:
    // a CNXN in the middle of ours. The clients are hung up; the next comes into a new session.
    let mut raw = TcpStream::connect(("127.0.0.1", d.line)).err();
    let _ = raw.take();
    d.online.store(false, Ordering::SeqCst);
    let until = Instant::now() + Duration::from_secs(5);
    while c.alive() && Instant::now() < until {
        std::thread::sleep(Duration::from_millis(20));
    }
    assert!(!c.alive(), "the session's end went unnoticed");
    let c = connect(port);
    assert_eq!(c.run("echo fine again").unwrap(), b"fine again\r\n");
    assert_eq!(d.greeted.load(Ordering::SeqCst), 2);
    stop.store(true, Ordering::SeqCst);
}

/// The link lets the line's socket go and takes it again, as a run started anew would: the
/// daemon is in a session with the end that was there and says nothing. Having seen it since
/// the board's last reset, the link greets it after the silence.
#[test]
fn the_host_starts_anew() {
    let d = Daemon::start(b"", false);
    let (port, stop) = link(&d, None);
    let c = connect(port);
    let mut s = c.open("scribbler:reconnect").unwrap();
    let mut text = String::new();
    let _ = s.read_to_string(&mut text);
    let until = Instant::now() + Duration::from_secs(5);
    while c.alive() && Instant::now() < until {
        std::thread::sleep(Duration::from_millis(20));
    }
    assert!(!c.alive());
    let at = Instant::now();
    let c = connect(port);
    assert!(at.elapsed() >= Duration::from_millis(2500), "greeted a silent line too soon");
    assert_eq!(c.run("echo back").unwrap(), b"back\r\n");
    assert_eq!(d.greeted.load(Ordering::SeqCst), 2);
    stop.store(true, Ordering::SeqCst);
}

/// The board is reset (the emulator says so): the daemon is gone, its line closed. Nothing is
/// written - not by the link, not for a client that asks - until the daemon has spoken again.
#[test]
fn nothing_is_written_after_a_reset() {
    let d = Daemon::start(b"", false);
    let monitor = TcpListener::bind(("127.0.0.1", 0)).unwrap();
    let mport = monitor.local_addr().unwrap().port();
    let (say, said) = channel::<()>();
    std::thread::spawn(move || {
        let (mut s, _) = monitor.accept().unwrap();
        let _ = s.write_all(b"{\"QMP\": {}}\n");
        let mut line = String::new();
        let _ = std::io::BufReader::new(s.try_clone().unwrap()).read_line(&mut line);
        let _ = s.write_all(b"{\"return\": {}}\n");
        while said.recv().is_ok() {
            let _ = s.write_all(b"{\"timestamp\": {\"seconds\": 1, \"microseconds\": 2}, \"event\": \"RESET\", \"data\": {\"guest\": true, \"reason\": \"guest-reset\"}}\n");
        }
    });
    let (port, stop) = link(&d, Some(mport));
    let c = connect(port);
    assert_eq!(c.run("echo before").unwrap(), b"before\r\n");
    // the reset: the daemon is silent from now (as one that has not been started yet), and
    // anything written to the line counts as written too early
    d.quiet.store(true, Ordering::SeqCst);
    d.restart.store(true, Ordering::SeqCst);
    say.send(()).unwrap();
    let until = Instant::now() + Duration::from_secs(5);
    while c.alive() && Instant::now() < until {
        std::thread::sleep(Duration::from_millis(20));
    }
    assert!(!c.alive(), "the reset went unnoticed");
    // longer than the silence after which a line known to be open would be greeted
    for _ in 0..4 {
        assert!(Connection::connect(port).is_err());
    }
    assert!(!d.early.load(Ordering::SeqCst), "the line was written to after the board's reset, before the daemon had spoken");
    d.quiet.store(false, Ordering::SeqCst);
    let c = connect(port);
    assert_eq!(c.run("echo after").unwrap(), b"after\r\n");
    assert!(!d.early.load(Ordering::SeqCst));
    stop.store(true, Ordering::SeqCst);
}
