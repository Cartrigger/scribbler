//! Which services a running printer really has, found by asking: its web page (Mainsail first,
//! Fluidd next, else Creality's own - or Fluidd first, by preference: `web_order`) and what jobs are asked of (Moonraker first, else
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

/// The web interfaces in the order they are taken for "the printer's web page" when it has
/// more than one, by default: Mainsail, Fluidd, Creality's own, some other page.
pub const WEB_ORDER: [&str; 4] = ["mainsail", "fluidd", "creality", "other"];

/// The interfaces one may put first (a launcher-wide preference).
pub const WEB_FIRST: [&str; 2] = ["mainsail", "fluidd"];

/// The preference given by this program (the launcher passes down its saved one).
static FIRST: std::sync::Mutex<Option<&'static str>> = std::sync::Mutex::new(None);

/// Puts `first` ("mainsail" | "fluidd") first in `web_order` for this program; "" goes back
/// to $SCRIBBLER_WEB_UI or the default.
pub fn set_web_first(first: &str) -> anyhow::Result<()> {
    let f = match first.trim().to_lowercase().as_str() {
        "" => None,
        k => Some(*WEB_FIRST.iter().find(|w| **w == k).ok_or_else(|| anyhow::anyhow!("no web interface \"{first}\" to prefer (mainsail, fluidd)"))?),
    };
    *FIRST.lock().unwrap_or_else(|e| e.into_inner()) = f;
    Ok(())
}

/// `WEB_ORDER` with `first` moved to the front (left as it is for one it does not know).
pub fn order_with_first(first: &str) -> Vec<&'static str> {
    let mut o = WEB_ORDER.to_vec();
    if let Some(i) = o.iter().position(|k| k.eq_ignore_ascii_case(first.trim())) {
        let k = o.remove(i);
        o.insert(0, k);
    }
    o
}

/// The order preferred now: the one this program was given (`set_web_first`), else
/// $SCRIBBLER_WEB_UI ("mainsail" | "fluidd": which first), else Mainsail first.
pub fn web_order() -> Vec<&'static str> {
    let given = *FIRST.lock().unwrap_or_else(|e| e.into_inner());
    match given {
        Some(f) => order_with_first(f),
        None => order_with_first(&std::env::var("SCRIBBLER_WEB_UI").unwrap_or_default()),
    }
}

/// The page taken for "the printer's web page" among `pages` ({"kind", "port", ...}): the first
/// kind in `order` that is there; a kind `order` leaves out comes after those in it.
pub fn pick_web<'a>(pages: &'a [Value], order: &[&str]) -> Option<&'a Value> {
    order.iter().find_map(|k| pages.iter().find(|p| p["kind"] == *k)).or_else(|| pages.first())
}

/// Sets `v`'s "web" and "web_port" (a `detect` result) from its "pages" by `web_order`: a
/// result kept from before follows a preference changed since.
pub fn choose(v: &mut Value) {
    let pages = v["pages"].as_array().cloned().unwrap_or_default();
    let web = pick_web(&pages, &web_order());
    v["web"] = web.map(|w| w["kind"].clone()).unwrap_or(Value::Null);
    v["web_port"] = web.map(|w| w["port"].clone()).unwrap_or(Value::Null);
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

/// The service jobs are asked of, by which answer: Moonraker where the printer has it - also on
/// the printers with Creality OS (the Hi, the K2 family, the K3), which have both - else
/// Creality's (`Machine::lan_via` asks the other one when told to).
pub fn job_service(moonraker: bool, creality: bool) -> Option<&'static str> {
    if moonraker {
        Some("moonraker")
    } else {
        creality.then_some("creality")
    }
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
    let mut v = json!({
        "job": job_service(moon.is_some(), creality).map(Value::from).unwrap_or(Value::Null),
        "web": Value::Null,
        "web_port": Value::Null,
        "pages": found,
        "moonraker_port": if moon.is_some() { json!(p.moonraker) } else { Value::Null },
        "creality_port": if creality { json!(p.creality) } else { Value::Null },
        "klippy": moon.as_ref().map(|i| i["klippy_state"].clone()).unwrap_or(Value::Null),
    });
    choose(&mut v);
    v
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
    fn web_page_by_preference() {
        // a SimpleAF printer: Fluidd on 80 and 4408, Mainsail on 4409
        let pages = vec![
            json!({"kind": "fluidd", "port": 9000, "guest_port": 80}),
            json!({"kind": "mainsail", "port": 9004, "guest_port": 4409}),
            json!({"kind": "fluidd", "port": 9002, "guest_port": 4408}),
        ];
        assert_eq!(pick_web(&pages, &order_with_first("mainsail")).unwrap()["port"], 9004);
        assert_eq!(pick_web(&pages, &order_with_first("fluidd")).unwrap()["port"], 9000);
        assert_eq!(pick_web(&pages, &order_with_first("Fluidd")).unwrap()["kind"], "fluidd");
        assert_eq!(order_with_first("nonsense"), WEB_ORDER.to_vec());
        assert_eq!(order_with_first("fluidd"), vec!["fluidd", "mainsail", "creality", "other"]);
        // Fluidd first but only Mainsail and Creality's there: Mainsail
        let some = vec![json!({"kind": "creality", "port": 1}), json!({"kind": "mainsail", "port": 2})];
        assert_eq!(pick_web(&some, &order_with_first("fluidd")).unwrap()["kind"], "mainsail");
        assert!(pick_web(&[], &WEB_ORDER).is_none());
        // the program's own setting, and a result kept from before following it
        assert!(set_web_first("netscape").is_err());
        let mut v = json!({"pages": pages});
        set_web_first("fluidd").unwrap();
        choose(&mut v);
        assert_eq!((v["web"].clone(), v["web_port"].clone()), (json!("fluidd"), json!(9000)));
        set_web_first("mainsail").unwrap();
        choose(&mut v);
        assert_eq!((v["web"].clone(), v["web_port"].clone()), (json!("mainsail"), json!(9004)));
        set_web_first("").unwrap();
    }

    #[test]
    fn moonraker_before_crealitys_service() {
        assert_eq!(job_service(true, true), Some("moonraker")); // a stock Hi, K2, K3
        assert_eq!(job_service(true, false), Some("moonraker")); // SimpleAF, the SV08
        assert_eq!(job_service(false, true), Some("creality")); // a stock K1
        assert_eq!(job_service(false, false), None);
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
