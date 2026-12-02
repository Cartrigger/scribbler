//! Talking to a running printer the way Creality Print does on the local network: a WebSocket
//! on its port 9999 for status and commands, and its web server for uploads. The protocol is
//! written down in docs/creality-lan-protocol.md; tools/creality-lan.py is the same by hand.

use anyhow::{bail, Context, Result};
use serde_json::{json, Map, Value};
use std::io::{Read, Write};
use std::net::TcpStream;
use std::path::Path;
use std::time::{Duration, Instant};

/// where uploads land on the printer
const GCODES: &str = "/usr/data/printer_data/gcodes/";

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

/// A conversation with one printer.
pub struct Printer {
    ws: WebSocket,
    http: u16,
    /// what the printer said about itself: it says everything once when one connects, then what changes
    pub state: Map<String, Value>,
    known: bool,
}

impl Printer {
    /// `ws`, `http`: the ports of this computer that lead to the printer's 9999 and 80.
    pub fn connect(ws: u16, http: u16) -> Result<Printer> {
        let mut p = Printer { ws: WebSocket::open(ws)?, http, state: Map::new(), known: false };
        p.listen(Duration::from_millis(1500))?;
        p.known = true;
        Ok(p)
    }

    /// Takes in what the printer sends for a while; returns the messages that are not status.
    fn listen(&mut self, wait: Duration) -> Result<Vec<Value>> {
        let until = Instant::now() + wait;
        let mut other = Vec::new();
        while let Some(m) = self.ws.recv(until)? {
            if m == "ok" {
                continue;
            }
            match serde_json::from_str::<Value>(&m) {
                // an answer to a question carries keys that are not part of the status
                Ok(Value::Object(o)) if !self.known || o.keys().all(|k| self.state.contains_key(k)) => self.state.extend(o),
                Ok(v) => other.push(v),
                Err(_) => other.push(json!(m)),
            }
        }
        Ok(other)
    }

    fn call(&mut self, method: &str, params: Value, wait_ms: u64) -> Result<Vec<Value>> {
        self.ws.frame(1, json!({"method": method, "params": params}).to_string().as_bytes())?;
        self.listen(Duration::from_millis(wait_ms))
    }

    pub fn set(&mut self, params: Value) -> Result<Vec<Value>> {
        self.call("set", params, 1500)
    }

    /// What the job is doing, in the words Creality Print uses.
    pub fn summary(&self) -> Value {
        let st = &self.state;
        let num = |k: &str| st.get(k).and_then(|v| v.as_f64().or_else(|| v.as_str().and_then(|s| s.parse().ok()))).unwrap_or(0.0);
        let state = match st.get("state").and_then(Value::as_i64) {
            Some(0) => "idle",
            Some(1) => "printing",
            Some(2) => "finished",
            Some(3) => "failed",
            Some(4) => "stopped",
            Some(5) => "paused",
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

    /// Starts printing a file that is on the printer.
    pub fn print(&mut self, name: &str) -> Result<()> {
        let path = if name.starts_with('/') { name.to_string() } else { format!("{GCODES}{name}") };
        self.call("set", json!({"opGcodeFile": format!("printprt:{path}"), "enableSelfTest": 0}), 3000)?;
        Ok(())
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
