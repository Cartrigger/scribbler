//! Talking to the emulators: where their sockets are, and QEMU's machine protocol on them.
//!
//! On Unix an emulator's sockets are files in the printer's run directory. Windows has no such
//! thing that both QEMU and this program can use, so there they are ports on 127.0.0.1, written
//! down in the run directory's endpoints.json.

use anyhow::{anyhow, bail, Context, Result};
use serde_json::{json, Value};
use std::io::{BufRead, BufReader, Read, Write};
use std::net::{TcpListener, TcpStream};
use std::path::{Path, PathBuf};
use std::time::Duration;

#[derive(Clone, Debug, PartialEq)]
pub enum Endpoint {
    Unix(PathBuf),
    Tcp(u16),
}

pub trait Stream: Read + Write + Send {
    fn try_clone_box(&self) -> std::io::Result<Box<dyn Stream>>;
    fn set_timeout(&self, t: Option<Duration>) -> std::io::Result<()>;
    fn shutdown(&self);
    /// Tells the far end the size of the terminal its output is shown on, where it can be told
    /// (adb's shell protocol); nothing elsewhere (a serial line).
    fn window(&self, _rows: u16, _cols: u16) {}
    /// How the program at the far end ended, where that is told (adb's shell protocol), once it did.
    fn exit_status(&self) -> Option<i32> {
        None
    }
}

impl Stream for TcpStream {
    fn try_clone_box(&self) -> std::io::Result<Box<dyn Stream>> {
        Ok(Box::new(self.try_clone()?))
    }
    fn set_timeout(&self, t: Option<Duration>) -> std::io::Result<()> {
        self.set_read_timeout(t)?;
        self.set_write_timeout(t)
    }
    fn shutdown(&self) {
        let _ = TcpStream::shutdown(self, std::net::Shutdown::Both);
    }
}

#[cfg(unix)]
impl Stream for std::os::unix::net::UnixStream {
    fn try_clone_box(&self) -> std::io::Result<Box<dyn Stream>> {
        Ok(Box::new(self.try_clone()?))
    }
    fn set_timeout(&self, t: Option<Duration>) -> std::io::Result<()> {
        self.set_read_timeout(t)?;
        self.set_write_timeout(t)
    }
    fn shutdown(&self) {
        let _ = std::os::unix::net::UnixStream::shutdown(self, std::net::Shutdown::Both);
    }
}

pub enum Listener {
    #[cfg(unix)]
    Unix(std::os::unix::net::UnixListener),
    Tcp(TcpListener),
}

impl Listener {
    pub fn accept(&self) -> std::io::Result<Box<dyn Stream>> {
        match self {
            #[cfg(unix)]
            Listener::Unix(l) => Ok(Box::new(l.accept()?.0)),
            Listener::Tcp(l) => {
                let s = l.accept()?.0;
                let _ = s.set_nodelay(true);
                Ok(Box::new(s))
            }
        }
    }
}

impl Endpoint {
    pub fn connect(&self) -> std::io::Result<Box<dyn Stream>> {
        match self {
            #[cfg(unix)]
            Endpoint::Unix(p) => Ok(Box::new(std::os::unix::net::UnixStream::connect(p)?)),
            #[cfg(not(unix))]
            Endpoint::Unix(_) => Err(std::io::Error::other("no Unix sockets here")),
            Endpoint::Tcp(port) => {
                let s = TcpStream::connect_timeout(&([127, 0, 0, 1], *port).into(), Duration::from_secs(2))?;
                let _ = s.set_nodelay(true);
                Ok(Box::new(s))
            }
        }
    }

    pub fn listen(&self) -> std::io::Result<Listener> {
        match self {
            #[cfg(unix)]
            Endpoint::Unix(p) => {
                let _ = std::fs::remove_file(p);
                Ok(Listener::Unix(std::os::unix::net::UnixListener::bind(p)?))
            }
            #[cfg(not(unix))]
            Endpoint::Unix(_) => Err(std::io::Error::other("no Unix sockets here")),
            Endpoint::Tcp(port) => Ok(Listener::Tcp(TcpListener::bind(("127.0.0.1", *port))?)),
        }
    }

    /// As QEMU wants it for a character device or monitor it serves ("unix:x.sock,server=on,wait=off").
    /// Unix sockets are named relative to the run directory, where the emulators are started:
    /// socket paths must stay short.
    pub fn qemu_server(&self) -> String {
        format!("{},server=on,wait=off", self.qemu_client())
    }

    pub fn qemu_client(&self) -> String {
        match self {
            Endpoint::Unix(p) => format!("unix:{}", p.file_name().unwrap_or_default().to_string_lossy()),
            // (nodelay: a serial port's bytes go out as they are written. Without it Windows holds
            // every write after the first back until the other end has acknowledged that one - up
            // to tens of milliseconds, on Klipper's line to a chip, where a deadline is 25.)
            Endpoint::Tcp(port) => format!("tcp:127.0.0.1:{port},nodelay=on"),
        }
    }

    /// As a character device of QEMU's that connects to it, and again by itself after
    /// `reconnect_ms` when the other end went away ("-chardev ...", then "-serial chardev:ID").
    pub fn qemu_chardev(&self, id: &str, reconnect_ms: u64) -> String {
        match self {
            Endpoint::Unix(p) => format!("socket,id={id},path={},reconnect-ms={reconnect_ms}", p.file_name().unwrap_or_default().to_string_lossy()),
            Endpoint::Tcp(port) => format!("socket,id={id},host=127.0.0.1,port={port},nodelay=on,reconnect-ms={reconnect_ms}"),
        }
    }

    /// As a character device of QEMU's that serves it to one client at a time ("-chardev ...").
    pub fn qemu_chardev_server(&self, id: &str) -> String {
        match self {
            Endpoint::Unix(p) => format!("socket,id={id},path={},server=on,wait=off", p.file_name().unwrap_or_default().to_string_lossy()),
            Endpoint::Tcp(port) => format!("socket,id={id},host=127.0.0.1,port={port},nodelay=on,server=on,wait=off"),
        }
    }

    /// As a character device of QEMU's that serves it to one client at a time and writes down
    /// in `log` (a file in the run directory) everything sent to it, with a client or without:
    /// a serial port one can attach a terminal to ("-chardev ...", then "-serial chardev:ID").
    pub fn qemu_logged_server(&self, id: &str, log: &str) -> String {
        match self {
            Endpoint::Unix(p) => format!("socket,id={id},path={},server=on,wait=off,logfile={log}", p.file_name().unwrap_or_default().to_string_lossy()),
            Endpoint::Tcp(port) => format!("socket,id={id},host=127.0.0.1,port={port},nodelay=on,server=on,wait=off,logfile={log}"),
        }
    }

    pub fn exists(&self) -> bool {
        match self {
            Endpoint::Unix(p) => p.exists(),
            Endpoint::Tcp(_) => true,
        }
    }
}

/// The sockets of one started printer.
pub struct Endpoints {
    run: PathBuf,
    ports: serde_json::Map<String, Value>,
}

impl Endpoints {
    /// For a start: on Windows, free ports are chosen as names are asked for and `save` writes them down.
    pub fn new(run: &Path) -> Endpoints {
        Endpoints { run: run.to_path_buf(), ports: Default::default() }
    }

    /// Of a printer that was started.
    pub fn load(run: &Path) -> Endpoints {
        let ports = std::fs::read(run.join("endpoints.json")).ok().and_then(|b| serde_json::from_slice::<Value>(&b).ok());
        Endpoints { run: run.to_path_buf(), ports: ports.and_then(|v| v.as_object().cloned()).unwrap_or_default() }
    }

    pub fn get(&mut self, name: &str) -> Endpoint {
        if cfg!(unix) {
            return Endpoint::Unix(self.run.join(format!("{name}.sock")));
        }
        if let Some(p) = self.ports.get(name).and_then(Value::as_u64) {
            return Endpoint::Tcp(p as u16);
        }
        let port = free_port(if name == "vnc" { 5900 } else { 0 });
        self.ports.insert(name.to_string(), json!(port));
        Endpoint::Tcp(port)
    }

    /// Only what exists: None for a socket that was never made.
    pub fn find(&self, name: &str) -> Option<Endpoint> {
        if cfg!(unix) {
            let p = self.run.join(format!("{name}.sock"));
            return p.exists().then_some(Endpoint::Unix(p));
        }
        self.ports.get(name).and_then(Value::as_u64).map(|p| Endpoint::Tcp(p as u16))
    }

    /// Every monitor-protocol socket: the board's and the chips'.
    pub fn all_qmp(&self) -> Vec<Endpoint> {
        if cfg!(unix) {
            let mut v: Vec<_> = crate::cfg::matching(&self.run, "*-qmp.sock").into_iter().map(Endpoint::Unix).collect();
            v.sort_by_key(|e| matches!(e, Endpoint::Unix(p) if p.ends_with("pad-qmp.sock")));
            return v;
        }
        self.ports.iter().filter(|(k, _)| k.ends_with("-qmp")).filter_map(|(_, v)| v.as_u64()).map(|p| Endpoint::Tcp(p as u16)).collect()
    }

    pub fn save(&self) -> Result<()> {
        std::fs::write(self.run.join("endpoints.json"), serde_json::to_vec_pretty(&Value::Object(self.ports.clone()))?)?;
        Ok(())
    }
}

/// A port nobody listens on; from `first` upwards, or any when 0.
fn free_port(first: u16) -> u16 {
    if first == 0 {
        return TcpListener::bind(("127.0.0.1", 0)).and_then(|l| l.local_addr()).map(|a| a.port()).unwrap_or(0);
    }
    (first..first + 200).find(|p| TcpListener::bind(("127.0.0.1", *p)).is_ok()).unwrap_or(first)
}

/// A conversation with one emulator.
pub struct Qmp {
    r: BufReader<Box<dyn Stream>>,
    w: Box<dyn Stream>,
}

impl Qmp {
    pub fn connect(e: &Endpoint, timeout: Duration) -> Result<Qmp> {
        let s = e.connect().context("the emulator does not answer")?;
        s.set_timeout(Some(timeout))?;
        let w = s.try_clone_box()?;
        let mut q = Qmp { r: BufReader::new(s), w };
        let mut hello = String::new();
        q.r.read_line(&mut hello)?;
        q.cmd("qmp_capabilities", Value::Null)?;
        Ok(q)
    }

    /// The command's "return"; an error of the emulator's as Err.
    pub fn cmd(&mut self, execute: &str, arguments: Value) -> Result<Value> {
        let mut msg = json!({ "execute": execute });
        if !arguments.is_null() {
            msg["arguments"] = arguments;
        }
        self.w.write_all(format!("{msg}\n").as_bytes())?;
        self.w.flush()?;
        loop {
            let mut line = String::new();
            if self.r.read_line(&mut line)? == 0 {
                bail!("the emulator hung up");
            }
            let Ok(r) = serde_json::from_str::<Value>(&line) else { continue };
            if let Some(v) = r.get("return") {
                return Ok(v.clone());
            }
            if let Some(e) = r.get("error") {
                return Err(anyhow!("{}", e["desc"].as_str().unwrap_or("the emulator refused")));
            }
        }
    }
}

/// One question to an emulator.
pub fn ask(e: &Endpoint, execute: &str, arguments: Value) -> Result<Value> {
    Qmp::connect(e, Duration::from_secs(3))?.cmd(execute, arguments)
}
