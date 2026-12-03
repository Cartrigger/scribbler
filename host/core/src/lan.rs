//! Talking to a running printer the way Creality Print does on the local network: a WebSocket
//! on its port 9999 for status and commands, and its web server for uploads. The protocol is
//! written down in docs/creality-lan-protocol.md; tools/creality-lan.py is the same by hand.

use anyhow::{bail, Context, Result};
use serde_json::{json, Map, Value};
use std::io::{Read, Write};
use std::net::TcpStream;
use std::path::Path;
use std::time::{Duration, Instant};

fn noise() -> [u8; 16] {
    // a WebSocket's key and masks only have to differ, not to be secret
    let mut x = std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map(|d| d.as_nanos() as u64).unwrap_or(1) | 1;
    let mut out = [0u8; 16];
    for b in out.iter_mut() {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        *b = (x >> 24) as u8;
    }
    out
}

fn base64(data: &[u8]) -> String {
    const T: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    let mut out = String::new();
    for c in data.chunks(3) {
        let n = (c[0] as u32) << 16 | (*c.get(1).unwrap_or(&0) as u32) << 8 | *c.get(2).unwrap_or(&0) as u32;
        out.push(T[(n >> 18) as usize & 63] as char);
        out.push(T[(n >> 12) as usize & 63] as char);
        out.push(if c.len() > 1 { T[(n >> 6) as usize & 63] as char } else { '=' });
        out.push(if c.len() > 2 { T[n as usize & 63] as char } else { '=' });
    }
    out
}

fn connect(port: u16) -> Result<TcpStream> {
    let s = TcpStream::connect_timeout(&([127, 0, 0, 1], port).into(), Duration::from_secs(5)).context("the printer does not answer on its network")?;
    s.set_write_timeout(Some(Duration::from_secs(30)))?;
    Ok(s)
}

/// As much of RFC 6455 as the printer needs: text frames, ping, close.
struct WebSocket {
    s: TcpStream,
    buf: Vec<u8>,
}

impl WebSocket {
    fn open(port: u16) -> Result<WebSocket> {
        let mut s = connect(port)?;
        s.write_all(format!("GET / HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: {}\r\nSec-WebSocket-Version: 13\r\n\r\n", base64(&noise())).as_bytes())?;
        let mut ws = WebSocket { s, buf: Vec::new() };
        ws.s.set_read_timeout(Some(Duration::from_secs(8)))?;
        let end = loop {
            if let Some(i) = ws.buf.windows(4).position(|w| w == b"\r\n\r\n") {
                break i + 4;
            }
            if !ws.fill()? {
                bail!("the printer closed the connection");
            }
        };
        let head = String::from_utf8_lossy(&ws.buf[..end]).to_string();
        ws.buf.drain(..end);
        if !head.lines().next().unwrap_or("").contains(" 101 ") {
            bail!("the printer's network service is not up yet ({})", head.lines().next().unwrap_or(""));
        }
        Ok(ws)
    }

    /// false: nothing came in time
    fn fill(&mut self) -> Result<bool> {
        let mut b = [0u8; 65536];
        match self.s.read(&mut b) {
            Ok(0) => bail!("the printer closed the connection"),
            Ok(n) => {
                self.buf.extend_from_slice(&b[..n]);
                Ok(true)
            }
            Err(e) if matches!(e.kind(), std::io::ErrorKind::WouldBlock | std::io::ErrorKind::TimedOut) => Ok(false),
            Err(e) => Err(e.into()),
        }
    }

    fn frame(&mut self, op: u8, data: &[u8]) -> Result<()> {
        let mask = &noise()[..4];
        let n = data.len();
        let mut out = vec![0x80 | op];
        if n < 126 {
            out.push(0x80 | n as u8);
        } else if n < 65536 {
            out.push(0x80 | 126);
            out.extend((n as u16).to_be_bytes());
        } else {
            out.push(0x80 | 127);
            out.extend((n as u64).to_be_bytes());
        }
        out.extend_from_slice(mask);
        out.extend(data.iter().enumerate().map(|(i, b)| b ^ mask[i & 3]));
        self.s.write_all(&out)?;
        Ok(())
    }

    /// One text message, or None when nothing came until then.
    fn recv(&mut self, until: Instant) -> Result<Option<String>> {
        let mut parts = Vec::new();
        loop {
            // a whole frame in the buffer?
            let frame = (|| {
                let (b0, b1) = (*self.buf.first()?, *self.buf.get(1)?);
                let (n, at) = match b1 & 127 {
                    126 => (u16::from_be_bytes(self.buf.get(2..4)?.try_into().ok()?) as usize, 4),
                    127 => (u64::from_be_bytes(self.buf.get(2..10)?.try_into().ok()?) as usize, 10),
                    n => (n as usize, 2),
                };
                (self.buf.len() >= at + n).then_some((b0, at, n))
            })();
            if let Some((b0, at, n)) = frame {
                let data: Vec<u8> = self.buf[at..at + n].to_vec();
                self.buf.drain(..at + n);
                match b0 & 15 {
                    9 => self.frame(10, &data)?,
                    8 => bail!("the printer closed the connection"),
                    0..=2 => {
                        parts.extend(data);
                        if b0 & 0x80 != 0 {
                            return Ok(Some(String::from_utf8_lossy(&parts).to_string()));
                        }
                    }
                    _ => {}
                }
                continue;
            }
            let left = until.saturating_duration_since(Instant::now());
            if left.is_zero() {
                return Ok(None);
            }
            self.s.set_read_timeout(Some(left.max(Duration::from_millis(20))))?;
            self.fill()?;
        }
    }
}

/// What the printer said about itself: it says everything once when one connects, then what
/// changes. The printers with Creality OS (the Hi, the K2 family, the K3) say how many are
/// connected first (`{"connectionCount": 1}`) and everything in a second message; the K1 family
/// and the KE everything at once.
#[derive(Default)]
pub struct Status {
    pub state: Map<String, Value>,
    /// what came since `Printer::call` last sent something: how a `set` is acknowledged
    since: Map<String, Value>,
}

impl Status {
    /// One message of the printer's taken in; an answer to a question is given back. Answers
    /// carry a key of their own, `ret...` (retGcodeFileInfo) or the history's; all else is status,
    /// also keys the first message did not have (the filament boxes' appear when they change).
    fn take(&mut self, text: &str) -> Option<Value> {
        if text == "ok" {
            return None; // older firmware may answer a set with it; it says nothing
        }
        match serde_json::from_str::<Value>(text) {
            Ok(Value::Object(o)) if !o.keys().any(|k| k.starts_with("ret") || k == "historyList") => {
                self.since.extend(o.clone());
                self.state.extend(o);
                None
            }
            Ok(v) => Some(v),
            Err(_) => Some(json!(text)),
        }
    }

    /// Whether the printer has said everything: `state` is in every whole status, never in the
    /// count of connections that comes before it.
    fn whole(&self) -> bool {
        self.state.contains_key("state")
    }
}

/// The same value, as the printer may say it: a number, or a number as text ("40.000000").
fn same(a: &Value, b: &Value) -> bool {
    let num = |v: &Value| v.as_f64().or_else(|| v.as_str().and_then(|s| s.trim().parse().ok()));
    match (num(a), num(b)) {
        (Some(x), Some(y)) => (x - y).abs() < 0.005,
        _ => a == b,
    }
}

/// What the printer will say once it has done a `set` of `params`: it does not answer a `set`,
/// it reports the status keys that changed by it (`set {"lightSw": 0}` -> `{"lightSw": 0}`).
/// A command's key is not one of the status: its effect is (a temperature's target, the job's
/// `state`). Nothing for what `state` holds already - the printer says only what changes - and
/// for commands without a status of their own (`gcodeCmd`).
fn expected(params: &Value, state: &Map<String, Value>) -> Vec<(String, Value)> {
    let mut out: Vec<(String, Value)> = Vec::new();
    for (k, v) in params.as_object().into_iter().flatten() {
        let want = match k.as_str() {
            "nozzleTempControl" => Some(("targetNozzleTemp".to_string(), v.clone())),
            "bedTempControl" => Some((format!("targetBedTemp{}", v["num"].as_i64().unwrap_or(0)), v["val"].clone())),
            "pause" => Some(("state".to_string(), json!(if same(v, &json!(0)) { 1 } else { 5 }))),
            "stop" => Some(("state".to_string(), json!(4))),
            "opGcodeFile" if v.as_str().is_some_and(|f| f.starts_with("printprt:")) => Some(("state".to_string(), json!(1))),
            k if state.contains_key(k) && !v.is_object() && !v.is_array() => Some((k.to_string(), v.clone())),
            _ => None,
        };
        if let Some((key, value)) = want {
            if !state.get(&key).is_some_and(|now| same(now, &value)) && !out.iter().any(|(k, _)| *k == key) {
                out.push((key, value));
            }
        }
    }
    out
}

/// How a `set` went: {"acknowledged": true (the printer reported all of "expected"), false (it
/// did not in time), null (nothing to wait for: `gcodeCmd`, or a value it has already),
/// "expected": {KEY: VALUE} the status awaited, "reported": {KEY: VALUE} what it said of those
/// keys, "answers": [...] messages that are not status}.
fn ack(expected: &[(String, Value)], since: &Map<String, Value>, answers: Vec<Value>) -> Value {
    let reported: Map<String, Value> = expected.iter().filter_map(|(k, _)| Some((k.clone(), since.get(k)?.clone()))).collect();
    let done = expected.iter().all(|(k, v)| since.get(k).is_some_and(|got| same(got, v)));
    json!({"acknowledged": if expected.is_empty() { Value::Null } else { json!(done) },
           "expected": expected.iter().cloned().collect::<Map<String, Value>>(), "reported": reported, "answers": answers})
}

/// The G-code folder of the K1 family, the Ender-3 V3 KE and the Nebula pad ...
const GCODES_K1: &str = "/usr/data/printer_data/gcodes/";
/// ... of the printers with Creality OS (the Hi, the K2 family) ...
const GCODES_OS: &str = "/mnt/UDISK/printer_data/gcodes/";
/// ... and of the K3 (model F039), which keeps its files on a card
const GCODES_K3: &str = "/mnt/SDCARD/cxsw/printer_data/gcodes/";

/// The files of an answer to `get {"reqGcodeFile": 1}`, each {"name", "path", "size" (bytes),
/// "modified" (Unix time), and where the printer knows them "filament_mm", "seconds" (the
/// slicer's estimate), "layer_height" (mm), "thumbnail" (a path on the printer)}. None: not
/// such an answer. Two shapes:
/// the K1 family, the KE: `{"retGcodeFileInfo": {"totalNum": N, "fileInfo": "DIR:NAME:BYTES:
/// LAYER:TIME:FILAMENT:THUMBNAIL;..."}}` - one text, a file ending in `;`;
/// Creality OS: `{"retGcodeFileInfo2": [{"name", "path", "file_size", "create_time",
/// "timeCost", "materialUsed" (mm; a K3: of each tool, "3749.92,0.00,0.00,0.00"), "thumbnail",
/// ...}, ...]}`.
pub fn files_of(reply: &Value) -> Option<Vec<Value>> {
    if let Some(list) = reply.get("retGcodeFileInfo2").and_then(Value::as_array) {
        let num = |v: &Value| v.as_f64().or_else(|| v.as_str()?.split(',').map(|n| n.trim().parse::<f64>().ok()).sum());
        return Some(list.iter().filter_map(|f| {
            let name = f["name"].as_str()?;
            let mut o = json!({"name": name, "path": f["path"].as_str().map(str::to_string).unwrap_or_else(|| format!("{GCODES_OS}{name}")),
                               "size": f["file_size"].as_u64().unwrap_or(0), "modified": f["create_time"].as_u64().unwrap_or(0)});
            for (to, from) in [("filament_mm", "materialUsed"), ("seconds", "timeCost")] {
                if let Some(n) = num(&f[from]).filter(|n| *n > 0.0) {
                    o[to] = json!((n * 100.0).round() / 100.0);
                }
            }
            if let Some(t) = f["thumbnail"].as_str().filter(|t| !t.is_empty()) {
                o["thumbnail"] = json!(t);
            }
            Some(o)
        }).collect());
    }
    let info = reply.get("retGcodeFileInfo")?;
    let text = info.get("fileInfo").and_then(Value::as_str).or_else(|| info.as_str())?;
    Some(text.split(';').filter_map(|entry| {
        let f: Vec<&str> = entry.split(':').collect();
        // the four numbers after the name: a name (and then its thumbnail) may hold ':' itself
        let at = (2..f.len().saturating_sub(3)).find(|&i| f[i..i + 4].iter().all(|n| n.parse::<f64>().is_ok()))?;
        let (dir, name) = (f[0], f[1..at].join(":"));
        let mut o = json!({"name": name, "path": format!("{}/{name}", dir.trim_end_matches('/')),
                           "size": f[at].parse::<u64>().unwrap_or(0), "modified": f[at + 2].parse::<u64>().unwrap_or(0)});
        for (to, i) in [("layer_height", at + 1), ("filament_mm", at + 3)] {
            if let Some(n) = f[i].parse::<f64>().ok().filter(|n| *n > 0.0) {
                o[to] = json!(n);
            }
        }
        let thumb = f[at + 4..].join(":");
        if !thumb.is_empty() {
            o["thumbnail"] = json!(thumb);
        }
        Some(o)
    }).collect())
}

/// Where the file `name` is on the printer, for `opGcodeFile`: as the printer lists it; for one
/// it does not list (yet: just uploaded), in the G-code folder its list shows, else in the one
/// of its firmware - the K3 by its model; the other printers with Creality OS count the
/// connections in their status.
fn gcode_path(name: &str, files: &[Value], state: &Map<String, Value>) -> String {
    if name.starts_with('/') {
        return name.to_string();
    }
    if let Some(p) = files.iter().find(|f| f["name"] == name).and_then(|f| f["path"].as_str()) {
        return p.to_string();
    }
    const FOLDER: &str = "/printer_data/gcodes/";
    let listed = files.iter().find_map(|f| f["path"].as_str().and_then(|p| Some(&p[..p.find(FOLDER)? + FOLDER.len()])));
    let firmware = if state.get("model").is_some_and(|m| m == "F039") {
        GCODES_K3
    } else if state.contains_key("connectionCount") {
        GCODES_OS
    } else {
        GCODES_K1
    };
    format!("{}{name}", listed.unwrap_or(firmware))
}

/// A conversation with one printer.
pub struct Printer {
    ws: WebSocket,
    http: u16,
    pub status: Status,
}

impl Printer {
    /// `ws`, `http`: the ports of this computer that lead to the printer's 9999 and 80.
    pub fn connect(ws: u16, http: u16) -> Result<Printer> {
        let mut p = Printer { ws: WebSocket::open(ws)?, http, status: Status::default() };
        // until it has said everything (the second message on Creality OS), not for a fixed time
        let until = Instant::now() + Duration::from_secs(8);
        while !p.status.whole() {
            match p.ws.recv(until)? {
                Some(m) => drop(p.status.take(&m)),
                None => bail!("the printer's network service does not say its status"),
            }
        }
        Ok(p)
    }

    /// Sends a `set` or `get`, then takes in what the printer sends until `done` says so (it is
    /// given the status and the answers so far) or `wait` is over; the messages that are not status.
    fn call(&mut self, method: &str, params: Value, wait: Duration, done: impl Fn(&Status, &[Value]) -> bool) -> Result<Vec<Value>> {
        self.status.since.clear();
        self.ws.frame(1, json!({"method": method, "params": params}).to_string().as_bytes())?;
        let until = Instant::now() + wait;
        let mut answers = Vec::new();
        while !done(&self.status, &answers) {
            match self.ws.recv(until)? {
                Some(m) => answers.extend(self.status.take(&m)),
                None => break,
            }
        }
        Ok(answers)
    }

    /// Does or changes something, and waits for the printer to report it done (`ack`): `wait`
    /// at most; 1.5 s for what has nothing to wait for. A job's `state` goes through 0 on its
    /// way (a K1C pausing: 0 at once, 5 when the head is parked - 44 s later while it was
    /// heating; going on: 0, then 1 after 17 s; stopping: 0, then 4 after 18 s): "reported"
    /// has the 0 when `wait` was too short for the rest.
    pub fn set_within(&mut self, params: Value, wait: Duration) -> Result<Value> {
        let expected = expected(&params, &self.status.state);
        let wait = if expected.is_empty() { Duration::from_millis(1500) } else { wait };
        let mut answers = self.call("set", params, wait, |st, _| !expected.is_empty() && expected.iter().all(|(k, v)| st.since.get(k).is_some_and(|got| same(got, v))))?;
        // the list of files, sent to every client after an upload, answers no set
        answers.retain(|a| files_of(a).is_none());
        Ok(ack(&expected, &self.status.since, answers))
    }

    pub fn set(&mut self, params: Value) -> Result<Value> {
        self.set_within(params, Duration::from_secs(8))
    }

    /// The G-code files on the printer (`files_of`).
    pub fn files(&mut self) -> Result<Vec<Value>> {
        let answers = self.call("get", json!({"reqGcodeFile": 1}), Duration::from_secs(8), |_, a| a.iter().any(|v| files_of(v).is_some()))?;
        answers.iter().find_map(files_of).context("the printer did not list its files")
    }

    /// What the job is doing, in the words Creality Print uses; the printers with Creality OS
    /// also say what they are about to do (a Hi: 9 for 5 s before it prints, 6 before it has
    /// paused, 8 before it prints again, 7 before it has stopped), where the K1 family says 0.
    pub fn summary(&self) -> Value {
        let st = &self.status.state;
        let num = |k: &str| st.get(k).and_then(|v| v.as_f64().or_else(|| v.as_str().and_then(|s| s.parse().ok()))).unwrap_or(0.0);
        let state = match st.get("state").and_then(Value::as_i64) {
            Some(0) => "idle",
            Some(1) => "printing",
            Some(2) => "finished",
            Some(3) => "failed",
            Some(4) => "stopped",
            Some(5) => "paused",
            Some(6) => "pausing",
            Some(7) => "stopping",
            Some(8) => "resuming",
            Some(9) => "starting",
            _ => "unknown",
        };
        let file = st.get("printFileName").and_then(Value::as_str).unwrap_or("");
        json!({"state": state, "file": file.rsplit('/').next().unwrap_or(file), "progress": num("printProgress"),
               "layer": num("layer"), "layers": num("TotalLayer"), "nozzle_target": num("targetNozzleTemp"), "bed_target": num("targetBedTemp0"),
               "seconds": num("printJobTime"), "seconds_left": num("printLeftTime"),
               "error": st.get("err").and_then(|e| e.get("errcode")).and_then(Value::as_i64).unwrap_or(0)})
    }

    /// Puts a file on the printer through its web server; the name it has there.
    pub fn upload(&mut self, path: &Path) -> Result<String> {
        let name: String = path.file_name().unwrap_or_default().to_string_lossy().chars().map(|c| if c.is_ascii_alphanumeric() || "._-".contains(c) { c } else { '_' }).collect();
        let data = std::fs::read(path).with_context(|| format!("reading {}", path.display()))?;
        let bound = noise().iter().map(|b| format!("{b:02x}")).collect::<String>();
        let writes = upload_writes(&name, &data, &bound);
        let mut s = connect(self.http)?;
        s.set_nodelay(true)?;
        // each write read by the server on its own (see upload_writes): the request's head, the
        // file, then - once the server has had time to read all of it, at 2 MB/s for what the
        // buffers on the way may still hold - its end
        s.write_all(&writes[0])?;
        std::thread::sleep(Duration::from_millis(300));
        s.write_all(&writes[1])?;
        std::thread::sleep(Duration::from_millis(300 + writes[1].len().min(4 << 20) as u64 / 2097));
        s.write_all(&writes[2])?;
        s.set_read_timeout(Some(Duration::from_secs(120)))?;
        // the printer keeps the connection open: read what it announced
        let mut reply = Vec::new();
        let mut b = [0u8; 4096];
        loop {
            if let Some(i) = reply.windows(4).position(|w| w == b"\r\n\r\n") {
                let head = String::from_utf8_lossy(&reply[..i]).to_lowercase();
                let n: Option<usize> = head.lines().find_map(|l| l.strip_prefix("content-length:")).and_then(|v| v.trim().parse().ok());
                if n.map(|n| reply.len() >= i + 4 + n).unwrap_or(false) {
                    break;
                }
            }
            match s.read(&mut b) {
                Ok(0) | Err(_) => break,
                Ok(n) => reply.extend_from_slice(&b[..n]),
            }
        }
        let status = String::from_utf8_lossy(&reply).lines().next().unwrap_or("no answer").to_string();
        if !status.contains(" 200") {
            bail!("the printer refused the file: {status}");
        }
        Ok(name)
    }

    /// Starts printing a file that is on the printer (its name, or its whole path there); how
    /// the printer took it (`ack`: it reports `state` 1 once the job runs).
    pub fn print(&mut self, name: &str) -> Result<Value> {
        let mut files = Vec::new();
        if !name.starts_with('/') {
            // a file just uploaded is listed a moment later (the printer then sends the list by itself)
            for _ in 0..4 {
                files = self.files().unwrap_or_default();
                if files.iter().any(|f| f["name"] == name) {
                    break;
                }
                std::thread::sleep(Duration::from_millis(500));
            }
        }
        let path = gcode_path(name, &files, &self.status.state);
        let mut a = self.set_within(json!({"opGcodeFile": format!("printprt:{path}"), "enableSelfTest": 0}), Duration::from_secs(20))?;
        a["path"] = json!(path);
        Ok(a)
    }
}

/// The data held back for the last write of an upload: that write stays one TCP segment.
const UPLOAD_LAST: usize = 1024;

/// An upload as the three writes `Printer::upload` makes: an ordinary multipart/form-data POST,
/// cut where Creality's web server needs it.
///
/// That server (web-server, Server/HttpdHandler.cpp, on the K1 family, the KE and the Nebula pad,
/// much the same on the Hi; the K2's finds the closing boundary at the end of any read, so the
/// cut does no harm there) does not parse the body: it looks at each read of the socket on its own, with
/// strstr - past the read's end into what earlier reads left in its buffer, which is not
/// terminated. A read with the boundary, "Content-Disposition" and "Content-Type" opens the file
/// and stores all after the first blank line, to the read's end; a read with the boundary and
/// neither header name is the last one, stored without its last length(boundary) + 8 bytes (the
/// closing boundary); any other read is stored whole. So the closing boundary must come in a
/// later read than the part's head (else it is stored: a whole small file in one read kept it),
/// and the last read must be longer than where "Content-Disposition" starts in the read of the
/// part's head (else that read is taken for a new head: the file is emptied and removed) and
/// than the part heads earlier uploads left in the buffer, which all connections share. Hence:
/// the request's head alone, filled to 1400 bytes (one TCP segment) to overwrite what other
/// clients left; the part's head first in its read with "Content-Type" before
/// "Content-Disposition"; the last write holding the file's last 1 KiB with the closing
/// boundary. Files shorter than 37 bytes keep the closing boundary.
fn upload_writes(name: &str, data: &[u8], bound: &str) -> [Vec<u8>; 3] {
    let head = format!("--{bound}\r\nContent-Type: application/octet-stream\r\nContent-Disposition: form-data; name=\"file\"; filename=\"{name}\"\r\n\r\n");
    let tail = format!("\r\n--{bound}--\r\n");
    let mut request = format!("POST /upload/{name} HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: multipart/form-data; boundary={bound}\r\nContent-Length: {}\r\nConnection: close\r\n", head.len() + data.len() + tail.len());
    request += &format!("X-Fill: {}\r\n\r\n", "-".repeat(1400usize.saturating_sub(request.len() + 12)));
    let (file, last) = data.split_at(data.len() - data.len().min(UPLOAD_LAST));
    [request.into_bytes(), [head.as_bytes(), file].concat(), [last, tail.as_bytes()].concat()]
}

#[cfg(test)]
mod tests {
    use super::*;

    fn find(hay: &[u8], needle: &[u8]) -> Option<usize> {
        hay.windows(needle.len()).position(|w| w == needle)
    }

    // Messages as emulated printers sent them (2026-12-03): a K1C (firmware 1.3.3.5) and a Hi
    // (1.1.0.79, Creality OS) made from the snapshots k1c-stock and hi-cfs-stock.

    /// all a K1C says on connecting: one message
    const K1C_STATUS: &str = concat!(
        r##"{ "TotalLayer": 0, "accelToDecelLimits": 20000, "accelerationLimits": 20000, "aiDetection": 0, "aiFirstFloor": 0, "aiPausePrint": 0, "aiSw": 0, "##,
        r##""autoLevelResult": "", "autohome": "X:0 Y:0 Z:0", "auxiliaryFanPct": 0, "bedTemp0": "23.980000", "bedTemp1": "0.000000", "bedTemp2": "0.000000", "##,
        r##""bedTempAutoPid": 0, "boxTemp": 23, "caseFanPct": 0, "connect": 1, "cornerVelocityLimits": 5, "curFeedratePct": 100, "curFlowratePct": 100, "##,
        r##""curPosition": "X:0.00 Y:0.00 Z:0.00", "dProgress": 0, "deviceState": 0, "enableSelfTest": 0, "err": { "errcode": 0, "key": 0 }, "fan": 0, "##,
        r##""fanAuxiliary": 0, "fanCase": 0, "hostname": "K1C-0000", "layer": 0, "lightSw": 1, "materialDetect": 0, "materialStatus": 0, "maxBedTemp": 115, "##,
        r##""maxNozzleTemp": 320, "model": "K1C", "modelFanPct": 0, "##,
        r##""modelVersion": "printer hw ver:;printer sw ver:;DWIN hw ver:CR4CU220812S11;DWIN sw ver:1.3.3.5;", "nozzleMoveSnapshot": 0, "nozzleTemp": "23.980000", "##,
        r##""nozzleTempAutoPid": 0, "powerLoss": 0, "pressureAdvance": "0.040000", "printFileName": "", "printId": "", "printJobTime": 0, "printLeftTime": 0, "##,
        r##""printProgress": 0, "printStartTime": 0, "realTimeFlow": "0.000000", "realTimeSpeed": "0.000000", "repoPlrStatus": 0, "smoothTime": "0.040000", "##,
        r##""state": 0, "targetBedTemp0": 0, "targetBedTemp1": 0, "targetBedTemp2": 0, "targetNozzleTemp": 0, "tfCard": 1, "upgradeStatus": 0, "##,
        r##""usedMaterialLength": 0, "velocityLimits": 600, "video": 0, "video1": 0, "videoElapse": 0, "videoElapseFrame": 0, "videoElapseInterval": 0, "##,
        r##""withSelfTest": 0 }"##,
    );

    /// what a Hi says on connecting: two messages
    const HI_COUNT: &str = r#"{ "connectionCount": 1 }"#;
    const HI_STATUS: &str = concat!(
        r##"{ "TotalLayer": 0, "accelToDecelLimits": 12000, "accelerationLimits": 12000, "aiDetection": 0, "aiFirstFloor": 0, "aiPausePrint": 0, "aiSw": 0, "##,
        r##""autoLevelResult": "", "autohome": "X:0 Y:0 Z:0", "auxiliaryFanPct": 0, "bedTemp0": "23.980000", "bedTemp1": "0.000000", "bedTemp2": "0.000000", "##,
        r##""bedTempAutoPid": 0, "boxTemp": 0, "caseFanPct": 0, "cfsConnect": 0, "connect": 1, "connectionCount": 1, "cornerVelocityLimits": 8, "##,
        r##""curFeedratePct": 100, "curFlowratePct": 100, "curPosition": "X:0.00 Y:0.00 Z:0.00", "dProgress": 0, "deviceState": 0, "enableSelfTest": 0, "##,
        r##""err": { "errcode": 0, "key": 0, "value": "" }, "fan": 0, "fanAuxiliary": 0, "fanCase": 0, "features": [ "printSettings.filamentRemaining" ], "##,
        r##""feedState": 0, "hostname": "Creality Hi-0000", "layer": 0, "lightSw": 1, "materialDetect": 1, "materialDetector1": 1, "materialDetector2": 1, "##,
        r##""materialStatus": 0, "maxBedTemp": 100, "maxBoxTemp": 0, "maxNozzleTemp": 300, "model": "F018", "modelFanPct": 0, "##,
        r##""modelVersion": "printer hw ver:;printer sw ver:;DWIN hw ver:CR4NU200360C20;DWIN sw ver:1.1.0.79;", "nozzleMoveSnapshot": 0, "nozzleTemp": "23.980000", "##,
        r##""nozzleTempAutoPid": 0, "powerLoss": 0, "pressureAdvance": "0.040000", "printFileName": "", "printFileType": 1, "printId": "", "printJobTime": 0, "##,
        r##""printLeftTime": 0, "printProgress": 0, "printStartTime": 0, "realTimeFlow": "0.000000", "realTimeSpeed": "0.000000", "repoPlrStatus": 0, "##,
        r##""smoothTime": "0.040000", "state": 0, "targetBedTemp0": 0, "targetBedTemp1": 0, "targetBedTemp2": 0, "targetBoxTemp": 0, "targetNozzleTemp": 0, "##,
        r##""tfCard": 1, "upgradeStatus": 0, "usedMaterialLength": 0, "velocityLimits": 300, "video": 0, "video1": 0, "videoElapse": 0, "videoElapseFrame": 0, "##,
        r##""videoElapseInterval": 0, "webrtcSupport": 1, "withSelfTest": 0 }"##,
    );

    const K1C_FILES: &str = concat!(
        r##"{ "retGcodeFileInfo": { "totalNum": 4, "##,
        r##""fileInfo": "\/usr\/data\/printer_data\/gcodes:Logo filament barrel base_Hyper PLA_54m.gcode:5609034:0.000000:1583064016:0:\/tmp\/creality\/local_gcode\/humbnail\/Logo filament barrel base_Hyper PLA_54m.png;\/usr\/data\/printer_data\/gcodes:600S-TEST_Hyper PLA_7m.gcode:2573564:0.100000:1583064014:2859:\/tmp\/creality\/local_gcode\/humbnail\/600S-TEST_Hyper PLA_7m.png;\/usr\/data\/printer_data\/gcodes:Delta filament barrel base_Hyper PLA_49m.gcode:6915587:0.000000:1583064015:0:\/tmp\/creality\/local_gcode\/humbnail\/Delta filament barrel base_Hyper PLA_49m.png;\/usr\/data\/printer_data\/gcodes:3DBenchy.gcode:3135094:0.000000:1583064014:3723:\/tmp\/creality\/local_gcode\/humbnail\/3DBenchy.png;" } }"##,
    );

    /// the first two of a Hi's five
    const HI_FILES: &str = concat!(
        r##"{"retGcodeFileInfo2": [{"custom_types": 1, "type": 8, "name": "wheel logo_PLA_32m.gcode", "##,
        r##""path": "/mnt/UDISK/printer_data/gcodes/wheel logo_PLA_32m.gcode", "file_size": 2126697, "create_time": 1750325216, "timeCost": 1952, "##,
        r##""consumables": 3541, "floorHeight": 20, "modelX": 0, "modelY": 0, "modelZ": 0, "material": "PLA", "nozzleTemp": 22000, "bedTemp": 6000, "##,
        r##""software": "Creality", "thumbnail": "/mnt/UDISK/creality/local_gcode/humbnail/wheel logo_PLA_32m.png", "startPixel": 0, "endPixel": 0, "##,
        r##""modelHeight": 0, "layerHeight": 0, "preview": "/mnt/UDISK/creality/local_gcode/original/wheel logo_PLA_32m.png", "materialColors": "#ffffff", "##,
        r##""materialIds": "01001", "filamentWeight": "5.28", "materialUsed": "1770.78", "nozzle_diameter_from_file": 0.0, "bed_temp_from_file": 0.0, "##,
        r##""extruder_temp_from_file": 0.0, "printable_height_from_file": 0.0, "printer_model": "", "printer_software_from_file": "", "fileCheckResult": 0, "##,
        r##""validation_completed": true, "match": "T1A=T1D "}, {"custom_types": 1, "type": 8, "name": "block_PLA_17m.gcode", "##,
        r##""path": "/mnt/UDISK/printer_data/gcodes/block_PLA_17m.gcode", "file_size": 610666, "create_time": 1750325216, "timeCost": 1078, "consumables": 3326, "##,
        r##""floorHeight": 20, "modelX": 0, "modelY": 0, "modelZ": 0, "material": "PLA", "nozzleTemp": 22000, "bedTemp": 6000, "software": "Creality", "##,
        r##""thumbnail": "/mnt/UDISK/creality/local_gcode/humbnail/block_PLA_17m.png", "startPixel": 0, "endPixel": 0, "modelHeight": 0, "layerHeight": 0, "##,
        r##""preview": "/mnt/UDISK/creality/local_gcode/original/block_PLA_17m.png", "materialColors": "#ffffff", "materialIds": "01001", "filamentWeight": "4.96", "##,
        r##""materialUsed": "1663.23", "nozzle_diameter_from_file": 0.0, "bed_temp_from_file": 0.0, "extruder_temp_from_file": 0.0, "##,
        r##""printable_height_from_file": 0.0, "printer_model": "", "printer_software_from_file": "", "fileCheckResult": 0, "validation_completed": true, "##,
        r##""match": "T1A=T1D "}]}"##,
    );

    /// a K3 (4.0.3.3.17, from the snapshot k3-stock) says all first, a moment after its start
    /// (Klipper not up yet), then the count
    const K3_STATUS: &str = concat!(
        r##"{ "TotalLayer": 0, "accelToDecelLimits": 0, "accelerationLimits": 0, "aiDetection": 0, "aiFirstFloor": 0, "aiPausePrint": 0, "aiSw": 0, "##,
        r##""autoLevelResult": "", "autohome": "X:0 Y:0 Z:0", "auxiliaryFanPct": 0, "bedTemp0": "0.000000", "bedTemp1": "0.000000", "bedTemp2": "0.000000", "##,
        r##""bedTempAutoPid": 0, "boxTemp": 0, "caseFanPct": 0, "cfsConnect": 0, "connect": 0, "connectionCount": 0, "cornerVelocityLimits": 0, "##,
        r##""curFeedratePct": 0, "curFlowratePct": 0, "curPosition": "X:0.00 Y:0.00 Z:0.00", "dProgress": 0, "deviceName": "", "deviceState": 0, "##,
        r##""enableSelfTest": 0, "err": { "errcode": 0, "key": 0, "value": "" }, "fan": 0, "fanAuxiliary": 0, "fanCase": 0, "##,
        r##""features": [ "printSettings.videoElapse", "videoInfo.videoEncryption", "printSettings.filamentRemaining" ], "feedState": 0, "hostname": "Creality", "##,
        r##""layer": 0, "lightSw": 1, "materialDetect": 0, "materialDetector1": 0, "materialStatus": 0, "maxBedTemp": 0, "maxBoxTemp": 0, "maxNozzleTemp": 0, "##,
        r##""model": "F039", "modelFanPct": 0, "modelVersion": "printer hw ver:;printer sw ver:;DWIN hw ver:CR0CUF039C13;DWIN sw ver:4.0.3.3.17;", "##,
        r##""nozzleMoveSnapshot": 0, "nozzleTemp": "0.000000", "nozzleTempAutoPid": 0, "powerLoss": 0, "pressureAdvance": "0.000000", "printFileName": "", "##,
        r##""printFileType": 1, "printId": "", "printJobTime": 0, "printLeftTime": 0, "printProgress": 0, "printStartTime": 0, "realTimeFlow": "0.000000", "##,
        r##""realTimeSpeed": "0.000000", "repoPlrStatus": 0, "selfTestStep": 0, "smoothTime": "0.000000", "speedMode": 0, "state": 0, "targetBedTemp0": 0, "##,
        r##""targetBedTemp1": 0, "targetBedTemp2": 0, "targetBoxTemp": 0, "targetNozzleTemp": 0, "tfCard": 0, "topBootState": 0, "upgradeStatus": 0, "##,
        r##""usedMaterialLength": 0, "velocityLimits": 0, "video": 0, "video1": 0, "videoElapse": 0, "videoElapseFrame": 0, "videoElapseInterval": 0, "##,
        r##""webrtcSupport": 1 }"##,
    );
    const K3_COUNT: &str = r#"{ "connectionCount": 1 }"#;

    /// the first of a K3's three
    const K3_FILES: &str = concat!(
        r##"{"retGcodeFileInfo2": [{"custom_types": 1, "type": 8, "name": "Benchy_PLA.gcode", "path": "/mnt/SDCARD/cxsw/printer_data/gcodes/Benchy_PLA.gcode", "##,
        r##""file_size": 2882752, "create_time": 1796233793, "timeCost": 1884, "consumables": 3749, "floorHeight": 25, "modelX": 6000, "modelY": 3100, "##,
        r##""modelZ": 4800, "material": "PLA;PLA;PLA;PLA", "filamentProfile": "1016-Hyper PLA", "nozzleTemp": 22000, "bedTemp": 5500, "software": "Creality", "##,
        r##""thumbnail": "/mnt/SDCARD/cxsw/creality/local_gcode/humbnail/Benchy_PLA.png", "startPixel": 0, "endPixel": 0, "modelHeight": 0, "layerHeight": 0, "##,
        r##""preview": "/mnt/SDCARD/cxsw/creality/local_gcode/original/Benchy_PLA.png", "materialColors": "#C12E1F;;;", "materialIds": "01001;01001;01001;01001", "##,
        r##""filamentWeight": "11.18, 0.00, 0.00, 0.00", "nozzleDiameter": "0.4,0.4,0.4,0.4", "filamentMap": "1,2,3,4", "materialUsed": "3749.92,0.00,0.00,0.00", "##,
        r##""bed_temp_from_file": 55.0, "extruder_temp_from_file": 0.0, "printable_height_from_file": 260.0, "printer_model": "Creality K3", "##,
        r##""printer_software_from_file": "Creality_Print", "fileCheckResult": 0, "validation_completed": true, "colorDiameter": "0.4;0.4;0.4;0.4", "##,
        r##""match": "T1A=T1A "}]}"##,
    );

    fn status(messages: &[&str]) -> Status {
        let mut st = Status::default();
        for m in messages {
            assert_eq!(st.take(m), None);
        }
        st.since.clear();
        st
    }

    #[test]
    fn status_comes_in_one_message_or_two() {
        let k1c = status(&[K1C_STATUS]);
        assert!(k1c.whole());
        assert_eq!(k1c.state["model"], "K1C");
        assert!(!k1c.state.contains_key("connectionCount"));
        // Creality OS: the count of connections first, which is not the status
        let mut hi = Status::default();
        assert_eq!(hi.take(HI_COUNT), None);
        assert!(!hi.whole());
        assert_eq!(hi.take(HI_STATUS), None);
        assert!(hi.whole());
        assert_eq!((&hi.state["model"], &hi.state["state"], &hi.state["connectionCount"]), (&json!("F018"), &json!(0), &json!(1)));
        // a K3 the other way round: all (with a count of 0), then the count
        let mut k3 = Status::default();
        assert_eq!(k3.take(K3_STATUS), None);
        assert!(k3.whole());
        assert_eq!(k3.take(K3_COUNT), None);
        assert_eq!((&k3.state["model"], &k3.state["connectionCount"]), (&json!("F039"), &json!(1)));
    }

    #[test]
    fn a_set_is_acknowledged_by_the_status_it_changes() {
        // K1C: set {"lightSw": 0} -> { "lightSw": 0 }, 0.1 s later; nothing like "ok"
        let mut st = status(&[K1C_STATUS]);
        let want = expected(&json!({"lightSw": 0}), &st.state);
        assert_eq!(want, vec![("lightSw".to_string(), json!(0))]);
        assert_eq!(ack(&want, &st.since, vec![])["acknowledged"], false);
        assert_eq!(st.take(r#"{ "lightSw": 0 }"#), None);
        let a = ack(&want, &st.since, vec![]);
        assert_eq!((&a["acknowledged"], &a["reported"]), (&json!(true), &json!({"lightSw": 0})));
        assert_eq!(st.state["lightSw"], 0);
        // the value it has already: the printer says nothing, there is nothing to wait for
        let again = expected(&json!({"lightSw": 0}), &st.state);
        assert!(again.is_empty());
        assert_eq!(ack(&again, &st.since, vec![])["acknowledged"], Value::Null);
        // a command's key is not a status key: the nozzle's target answers nozzleTempControl
        st.since.clear();
        let want = expected(&json!({"nozzleTempControl": 40}), &st.state);
        assert_eq!(want, vec![("targetNozzleTemp".to_string(), json!(40))]);
        st.take(r#"{ "targetNozzleTemp": 40 }"#);
        st.take(r#"{ "nozzleTemp": "24.290000" }"#);
        assert_eq!(ack(&want, &st.since, vec![])["acknowledged"], true);
        // a G-code line changes nothing the printer reports by itself
        assert!(expected(&json!({"gcodeCmd": "M115"}), &st.state).is_empty());

        // Hi: the bed's target came 1.3 s after the set, with a temperature; a change of the
        // connections' count in between (another client) acknowledges nothing
        let mut st = status(&[HI_COUNT, HI_STATUS]);
        let want = expected(&json!({"bedTempControl": {"num": 0, "val": 30}}), &st.state);
        assert_eq!(want, vec![("targetBedTemp0".to_string(), json!(30))]);
        st.take(r#"{ "connectionCount": 2 }"#);
        assert_eq!(ack(&want, &st.since, vec![])["acknowledged"], false);
        st.take(r#"{ "nozzleTemp": "58.700000", "targetBedTemp0": 30 }"#);
        assert_eq!(ack(&want, &st.since, vec![])["acknowledged"], true);
        // both off at once: the Hi reports the two targets in two messages
        st.since.clear();
        st.take(r#"{ "targetNozzleTemp": 40 }"#);
        let want = expected(&json!({"nozzleTempControl": 0, "bedTempControl": {"num": 0, "val": 0}}), &st.state);
        assert_eq!(want.len(), 2);
        st.since.clear();
        st.take(r#"{ "nozzleTemp": "57.910000", "bedTemp0": "27.270000", "targetBedTemp0": 0 }"#);
        assert_eq!(ack(&want, &st.since, vec![])["acknowledged"], false);
        st.take(r#"{ "targetNozzleTemp": 0 }"#);
        assert_eq!(ack(&want, &st.since, vec![])["acknowledged"], true);
    }

    #[test]
    fn a_job_is_paused_when_the_printer_says_so() {
        // a K1C printing: set {"pause": 1} -> state 0 at once, 5 when it has parked the head
        let mut st = status(&[K1C_STATUS, r#"{ "deviceState": 1, "state": 1 }"#]);
        let want = expected(&json!({"pause": 1}), &st.state);
        assert_eq!(want, vec![("state".to_string(), json!(5))]);
        st.take(r#"{ "state": 0 }"#);
        let a = ack(&want, &st.since, vec![]);
        assert_eq!((&a["acknowledged"], &a["reported"]), (&json!(false), &json!({"state": 0})));
        st.take(r#"{ "nozzleTemp": "149.040000", "bedTemp0": "46.450000", "state": 5, "targetNozzleTemp": 140 }"#);
        assert_eq!(ack(&want, &st.since, vec![])["acknowledged"], true);
        // going on: 0 while the nozzle heats again, 1 when it prints
        st.since.clear();
        let want = expected(&json!({"pause": 0}), &st.state);
        assert_eq!(want, vec![("state".to_string(), json!(1))]);
        st.take(r#"{ "nozzleTemp": "141.720000", "bedTemp0": "45.700000", "state": 0 }"#);
        st.take(r#"{ "nozzleTemp": "141.170000", "bedTemp0": "45.600000", "targetNozzleTemp": 150 }"#);
        assert_eq!(ack(&want, &st.since, vec![])["acknowledged"], false);
        st.take(r#"{ "nozzleTemp": "148.540000", "bedTemp0": "44.270000", "realTimeSpeed": "10.000000", "curPosition": "X:219.00 Y:113.50 Z:8.01", "state": 1 }"#);
        assert_eq!(ack(&want, &st.since, vec![])["acknowledged"], true);
        // stopping: 0, the targets off, then 4
        st.since.clear();
        let want = expected(&json!({"stop": 1}), &st.state);
        st.take(r#"{ "state": 0 }"#);
        st.take(r#"{ "nozzleTemp": "149.510000", "bedTemp0": "42.880000", "curPosition": "X:113.70 Y:80.00 Z:5.67", "targetNozzleTemp": 0, "targetBedTemp0": 0 }"#);
        assert_eq!(ack(&want, &st.since, vec![])["acknowledged"], false);
        st.take(r#"{ "autohome": "X:0 Y:0 Z:0", "state": 4, "layer": 0 }"#);
        assert_eq!(ack(&want, &st.since, vec![])["acknowledged"], true);
        // a Hi says what it is about to do on the way: 6, then 5; 8, then 1; 7, then 4
        let mut hi = status(&[HI_COUNT, HI_STATUS, r#"{ "state": 9 }"#, r#"{ "deviceState": 1, "materialStatus": 1 }"#, r#"{ "state": 1 }"#]);
        for (set, on_the_way, done, state) in [
            (json!({"pause": 1}), r#"{ "state": 6 }"#, r#"{ "nozzleTemp": "119.400000", "bedTemp0": "59.190000", "state": 5, "targetNozzleTemp": 140 }"#, 5),
            (json!({"pause": 0}), r#"{ "state": 8 }"#, r#"{ "nozzleTemp": "121.440000", "state": 1 }"#, 1),
            (json!({"stop": 1}), r#"{ "state": 7 }"#, r#"{ "state": 4 }"#, 4),
        ] {
            hi.since.clear();
            let want = expected(&set, &hi.state);
            assert_eq!(want, vec![("state".to_string(), json!(state))]);
            hi.take(on_the_way);
            assert_eq!(ack(&want, &hi.since, vec![])["acknowledged"], false);
            hi.take(done);
            assert_eq!(ack(&want, &hi.since, vec![])["acknowledged"], true);
        }
        // starting a file: the state is the acknowledgement, enableSelfTest was 0 already
        st.since.clear();
        let want = expected(&json!({"opGcodeFile": "printprt:/usr/data/printer_data/gcodes/a.gcode", "enableSelfTest": 0}), &st.state);
        assert_eq!(want, vec![("state".to_string(), json!(1))]);
        st.take(r#"{ "printStartTime": 1796291765, "printFileName": "\/usr\/data\/printer_data\/gcodes\/a.gcode" }"#);
        st.take(r#"{ "deviceState": 1, "state": 1 }"#);
        assert_eq!(ack(&want, &st.since, vec![])["acknowledged"], true);
    }

    #[test]
    fn files_listed_in_both_shapes() {
        // the K1 family: one text
        let k1c = files_of(&serde_json::from_str(K1C_FILES).unwrap()).unwrap();
        assert_eq!(k1c.len(), 4);
        assert_eq!(k1c[1], json!({"name": "600S-TEST_Hyper PLA_7m.gcode", "path": "/usr/data/printer_data/gcodes/600S-TEST_Hyper PLA_7m.gcode",
            "size": 2573564, "modified": 1583064014, "layer_height": 0.1, "filament_mm": 2859.0,
            "thumbnail": "/tmp/creality/local_gcode/humbnail/600S-TEST_Hyper PLA_7m.png"}));
        assert_eq!(k1c[3]["name"], "3DBenchy.gcode");
        // Creality OS: a list
        let hi = files_of(&serde_json::from_str(HI_FILES).unwrap()).unwrap();
        assert_eq!(hi.len(), 2);
        assert_eq!(hi[1], json!({"name": "block_PLA_17m.gcode", "path": "/mnt/UDISK/printer_data/gcodes/block_PLA_17m.gcode",
            "size": 610666, "modified": 1750325216, "filament_mm": 1663.23, "seconds": 1078.0,
            "thumbnail": "/mnt/UDISK/creality/local_gcode/humbnail/block_PLA_17m.png"}));
        // a K3: its own folder; the filament of each of its four tools
        let k3 = files_of(&serde_json::from_str(K3_FILES).unwrap()).unwrap();
        assert_eq!(k3[0], json!({"name": "Benchy_PLA.gcode", "path": "/mnt/SDCARD/cxsw/printer_data/gcodes/Benchy_PLA.gcode",
            "size": 2882752, "modified": 1796233793, "filament_mm": 3749.92, "seconds": 1884.0,
            "thumbnail": "/mnt/SDCARD/cxsw/creality/local_gcode/humbnail/Benchy_PLA.png"}));
        // a name with ':' in it; no files; not a list of files
        let odd = files_of(&json!({"retGcodeFileInfo": {"totalNum": 1, "fileInfo": "/usr/data/printer_data/gcodes:a:b.gcode:8324:0.200000:1795904559:3783:/tmp/x/a:b.png;"}})).unwrap();
        assert_eq!((&odd[0]["name"], &odd[0]["size"], &odd[0]["thumbnail"]), (&json!("a:b.gcode"), &json!(8324), &json!("/tmp/x/a:b.png")));
        assert_eq!(files_of(&json!({"retGcodeFileInfo": {"totalNum": 0, "fileInfo": ""}})), Some(vec![]));
        assert_eq!(files_of(&json!({"retGcodeFileInfo2": []})), Some(vec![]));
        assert_eq!(files_of(&json!({"totalJob": 0, "historyList": []})), None);
        // the list is an answer, not status - the printer also sends it unasked after an upload
        let mut st = status(&[K1C_STATUS]);
        assert!(st.take(K1C_FILES).is_some_and(|a| files_of(&a).is_some()));
        assert!(!st.state.contains_key("retGcodeFileInfo") && st.since.is_empty());
        // status keys the first message did not have are status all the same (a K1C starting a job)
        assert_eq!(st.take(r#"{ "current_object": "", "excluded_objects": "", "objects": "" }"#), None);
        assert!(st.state.contains_key("objects"));
    }

    #[test]
    fn a_file_is_printed_from_the_printers_own_folder() {
        let k1c = status(&[K1C_STATUS]);
        let hi = status(&[HI_COUNT, HI_STATUS]);
        let k1c_files = files_of(&serde_json::from_str(K1C_FILES).unwrap()).unwrap();
        let hi_files = files_of(&serde_json::from_str(HI_FILES).unwrap()).unwrap();
        // as listed
        assert_eq!(gcode_path("3DBenchy.gcode", &k1c_files, &k1c.state), "/usr/data/printer_data/gcodes/3DBenchy.gcode");
        assert_eq!(gcode_path("block_PLA_17m.gcode", &hi_files, &hi.state), "/mnt/UDISK/printer_data/gcodes/block_PLA_17m.gcode");
        // just uploaded, not listed yet: the folder of the others
        assert_eq!(gcode_path("new.gcode", &k1c_files, &k1c.state), "/usr/data/printer_data/gcodes/new.gcode");
        assert_eq!(gcode_path("new.gcode", &hi_files, &hi.state), "/mnt/UDISK/printer_data/gcodes/new.gcode");
        assert_eq!(gcode_path("new.gcode", &hi_files, &k1c.state), "/mnt/UDISK/printer_data/gcodes/new.gcode");
        // a K3 keeps them elsewhere
        let k3 = status(&[K3_STATUS, K3_COUNT]);
        let k3_files = files_of(&serde_json::from_str(K3_FILES).unwrap()).unwrap();
        assert_eq!(gcode_path("Benchy_PLA.gcode", &k3_files, &k3.state), "/mnt/SDCARD/cxsw/printer_data/gcodes/Benchy_PLA.gcode");
        assert_eq!(gcode_path("new.gcode", &k3_files, &k3.state), "/mnt/SDCARD/cxsw/printer_data/gcodes/new.gcode");
        assert_eq!(gcode_path("new.gcode", &[], &k3.state), "/mnt/SDCARD/cxsw/printer_data/gcodes/new.gcode");
        // nothing listed: by the firmware
        assert_eq!(gcode_path("new.gcode", &[], &k1c.state), "/usr/data/printer_data/gcodes/new.gcode");
        assert_eq!(gcode_path("new.gcode", &[], &hi.state), "/mnt/UDISK/printer_data/gcodes/new.gcode");
        // a whole path is taken as it is
        assert_eq!(gcode_path("/tmp/x.gcode", &hi_files, &hi.state), "/tmp/x.gcode");
    }

    #[test]
    fn upload_is_multipart_cut_for_creality() {
        let bound = "0123456789abcdef0123456789abcdef";
        for size in [0usize, 36, 37, 249, 1024, 1025, 3_000_000] {
            let data: Vec<u8> = (0..size).map(|i| b"G1 X1\n"[i % 6]).collect();
            let w = upload_writes("t.gcode", &data, bound);
            // the request's head alone, with the length of all that follows
            let all = w.concat();
            let end = find(&all, b"\r\n\r\n").unwrap() + 4;
            assert_eq!(end, w[0].len());
            assert_eq!(w[0].len(), 1400);
            let req = std::str::from_utf8(&w[0]).unwrap();
            assert!(req.starts_with("POST /upload/t.gcode HTTP/1.1\r\n"));
            assert!(req.contains(&format!("\r\nContent-Type: multipart/form-data; boundary={bound}\r\n")));
            assert!(req.contains(&format!("\r\nContent-Length: {}\r\n", all.len() - end)));
            // the body: one part, the file as it is, the closing boundary
            let part = format!("--{bound}\r\nContent-Type: application/octet-stream\r\nContent-Disposition: form-data; name=\"file\"; filename=\"t.gcode\"\r\n\r\n");
            let body = [part.as_bytes(), &data, format!("\r\n--{bound}--\r\n").as_bytes()].concat();
            assert_eq!(&all[end..], &body[..]);
            // the server's reads: the part's head starts the second; the last holds the file's
            // last bytes and the closing boundary, in one TCP segment, longer than where
            // "Content-Disposition" starts in the second unless the file is shorter than 37 bytes
            assert!(w[1].starts_with(part.as_bytes()));
            assert_eq!(w[2].len(), size.min(UPLOAD_LAST) + bound.len() + 8);
            assert!(w[2].len() <= 1400);
            assert_eq!(w[2].len() > find(&w[1], b"Content-Disposition").unwrap(), size >= 37);
        }
    }
}
