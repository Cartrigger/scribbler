//! Which services a running printer really has, found by asking: its web page (Mainsail first,
//! Fluidd next, else Creality's own) and what jobs are asked of (Moonraker first, else
//! Creality's LAN service on its 9999). A stock Creality printer has Creality's; one that
//! SimpleAF was put on has Moonraker and Fluidd (on 80 and 4408) and Mainsail (on 4409, or on
//! 80 when made the default); the SV08 has Mainsail and Moonraker.

use serde_json::{json, Value};
use std::io::{Read, Write};
use std::net::TcpStream;
use std::time::Duration;

/// How long one question may take: the guest's servers answer within milliseconds once up.
pub const WAIT: Duration = Duration::from_millis(1500);

/// A web interface by its page: "mainsail", "fluidd", "creality", "other" (some page).
pub fn web_kind(html: &str) -> &'static str {
    let low = html.to_lowercase();
    let title = low.split("<title>").nth(1).and_then(|t| t.split("</title>").next()).unwrap_or("").trim().to_string();
    for (name, kind) in [("mainsail", "mainsail"), ("fluidd", "fluidd"), ("creality", "creality")] {
        if title.contains(name) {
            return kind;
        }
    }
    // a page without a telling title: the app's own names in it
    if low.contains("mainsail") && !low.contains("fluidd") {
        "mainsail"
    } else if low.contains("fluidd") && !low.contains("mainsail") {
        "fluidd"
    } else if low.contains("creality") {
        "creality"
    } else {
        "other"
    }
}

/// The page at `port` of this computer, when something serves one there.
fn page(port: u16) -> Option<String> {
    let r = crate::moonraker::client(WAIT, WAIT).get(&format!("http://127.0.0.1:{port}/")).call().ok()?;
    let mut text = String::new();
    r.into_reader().take(256 << 10).read_to_string(&mut text).ok()?;
    (!text.trim().is_empty()).then_some(text)
}

/// Whether Creality's LAN service answers on `port` of this computer: its WebSocket opens.
pub fn creality_answers(port: u16) -> bool {
    let Ok(mut s) = TcpStream::connect_timeout(&([127, 0, 0, 1], port).into(), WAIT) else { return false };
    let _ = s.set_read_timeout(Some(WAIT));
    let _ = s.set_write_timeout(Some(WAIT));
    let ask = format!("GET / HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: bm9jcnktdm0tcHJvYmUhIQ==\r\nSec-WebSocket-Version: 13\r\n\r\n");
    if s.write_all(ask.as_bytes()).is_err() {
        return false;
    }
    let mut got = Vec::new();
    let mut b = [0u8; 512];
    while !got.windows(4).any(|w| w == b"\r\n\r\n") && got.len() < 8192 {
        match s.read(&mut b) {
            Ok(0) | Err(_) => break,
            Ok(n) => got.extend_from_slice(&b[..n]),
        }
    }
    String::from_utf8_lossy(&got).lines().next().is_some_and(|l| l.contains(" 101 "))
}

/// Where a running printer's servers are on this computer: `web` the ports that may carry a web
/// interface, each with its port on the printer; `moonraker` and `creality` those of its 7125
/// and 9999.
pub struct Ports {
    pub web: Vec<(u16, u16)>,
    pub moonraker: u16,
    pub creality: u16,
}

/// Asks every port at once; at most about `WAIT` (twice for a page that answers slowly).
/// {"job": "moonraker"|"creality"|null, "web": "mainsail"|"fluidd"|"creality"|"other"|null,
/// "web_port": N|null (of this computer), "pages": [{"kind", "port", "guest_port"}],
/// "moonraker_port": N|null, "creality_port": N|null, "klippy": Moonraker's klippy_state}.
pub fn detect(p: &Ports) -> Value {
    let pages: Vec<_> = p.web.iter().map(|&(host, guest)| (host, guest, std::thread::spawn(move || page(host)))).collect();
    let mr = p.moonraker;
    let moon = std::thread::spawn(move || crate::moonraker::Moonraker::at(mr).info(WAIT).ok());
    let cr = p.creality;
    let creality = std::thread::spawn(move || creality_answers(cr));
    let mut found: Vec<Value> = Vec::new();
    for (host, guest, t) in pages {
        if let Some(html) = t.join().ok().flatten() {
            found.push(json!({"kind": web_kind(&html), "port": host, "guest_port": guest}));
        }
    }
    let moon = moon.join().ok().flatten();
    let creality = creality.join().unwrap_or(false);
    let web = ["mainsail", "fluidd", "creality", "other"].iter().find_map(|k| found.iter().find(|f| f["kind"] == *k)).cloned();
    json!({
        "job": if moon.is_some() { json!("moonraker") } else if creality { json!("creality") } else { Value::Null },
        "web": web.as_ref().map(|w| w["kind"].clone()).unwrap_or(Value::Null),
        "web_port": web.as_ref().map(|w| w["port"].clone()).unwrap_or(Value::Null),
        "pages": found,
        "moonraker_port": if moon.is_some() { json!(p.moonraker) } else { Value::Null },
        "creality_port": if creality { json!(p.creality) } else { Value::Null },
        "klippy": moon.as_ref().map(|i| i["klippy_state"].clone()).unwrap_or(Value::Null),
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn pages_recognised() {
        assert_eq!(web_kind("<html><head><title>Mainsail</title></head></html>"), "mainsail");
        assert_eq!(web_kind("<!DOCTYPE html><html><head><title>Fluidd</title><script src=\"/assets/x.js\"></script>"), "fluidd");
        assert_eq!(web_kind("<html><title></title><div id=\"app\">fluidd</div>"), "fluidd");
        assert_eq!(web_kind("<html><title>Creality Print</title>"), "creality");
        assert_eq!(web_kind("<html><title>nginx</title>"), "other");
    }

    #[test]
    fn nothing_there() {
        // ports nothing listens on (the first of a printer's, before any printer had it)
        let free = |_: ()| {
            let l = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
            l.local_addr().unwrap().port()
        };
        let (a, b, c) = (free(()), free(()), free(()));
        let v = detect(&Ports { web: vec![(a, 80)], moonraker: b, creality: c });
        assert_eq!(v["job"], Value::Null);
        assert_eq!(v["web"], Value::Null);
        assert_eq!(v["pages"], json!([]));
    }
}
