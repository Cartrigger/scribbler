//! Talking to a running printer's Moonraker, as Mainsail and Fluidd do: its HTTP API on the
//! printer's port 7125 (on this computer: the printer's net_port + 3, `machine::GUEST_PORTS`).
//! The job's state comes from Klipper's print_stats, virtual_sdcard and display_status; files
//! go up through its file manager; G-code and the print's start, pause, resume and cancel
//! through its printer API.

use anyhow::{anyhow, bail, Context, Result};
use serde_json::{json, Value};
use std::path::Path;
use std::time::Duration;

/// One printer's Moonraker, at a port of this computer.
#[derive(Clone, Debug)]
pub struct Moonraker {
    base: String,
}

/// Klipper's error, out of the little JSON text Moonraker wraps it in.
fn refusal(e: ureq::Error) -> anyhow::Error {
    match e {
        ureq::Error::Status(code, r) => {
            let v: Value = r.into_string().ok().and_then(|t| serde_json::from_str(&t).ok()).unwrap_or(Value::Null);
            let m = v["error"]["message"].as_str().map(str::to_string).unwrap_or_else(|| format!("Moonraker refused it ({code})"));
            let m = serde_json::from_str::<Value>(&m.replace('\'', "\"")).ok().and_then(|e| e["message"].as_str().map(str::to_string)).unwrap_or(m);
            anyhow!("{m}")
        }
        e => anyhow!("Moonraker does not answer: {e}"),
    }
}

/// An HTTP client that gives up connecting after `connect` and on the whole after `wait`.
pub(crate) fn client(connect: Duration, wait: Duration) -> ureq::Agent {
    ureq::AgentBuilder::new().timeout_connect(connect).timeout(wait).build()
}

fn read(r: ureq::Response) -> Result<Value> {
    let v: Value = serde_json::from_str(&r.into_string()?).context("Moonraker's answer is not JSON")?;
    Ok(v["result"].clone())
}

impl Moonraker {
    /// `port`: the port of this computer that leads to the printer's 7125.
    pub fn at(port: u16) -> Moonraker {
        Moonraker { base: format!("http://127.0.0.1:{port}") }
    }

    fn get(&self, path: &str, wait: Duration) -> Result<Value> {
        read(client(wait.min(Duration::from_secs(3)), wait).get(&format!("{}{path}", self.base)).call().map_err(refusal)?)
    }

    fn post(&self, path: &str, body: Option<Value>, wait: Duration) -> Result<Value> {
        let r = client(Duration::from_secs(3), wait).post(&format!("{}{path}", self.base));
        read(match body {
            Some(b) => r.set("Content-Type", "application/json").send_string(&b.to_string()),
            None => r.call(),
        }.map_err(refusal)?)
    }

    /// Moonraker's /server/info (klippy_state, components, ...): that it answers at all is
    /// how a printer is known to have it.
    pub fn info(&self, wait: Duration) -> Result<Value> {
        self.get("/server/info", wait)
    }

    /// Klipper's objects, as /printer/objects/query gives them ({"print_stats": {...}, ...}).
    pub fn objects(&self, names: &[&str]) -> Result<Value> {
        Ok(self.get(&format!("/printer/objects/query?{}", names.join("&")), Duration::from_secs(5))?["status"].clone())
    }

    /// What the firmware waits for a hand to do, where its Klipper says so - the Snapmaker U1's
    /// offset calibration (`extruder_offset_calibration`'s calibration_step, the steps of its
    /// probe_inductance_coil.py) and its list of errors (`exception_manager`); see `asks_of`.
    /// None: nothing, or a Klipper without them.
    pub fn asks(&self) -> Option<Value> {
        let o = self.objects(&["extruder_offset_calibration", "exception_manager"]).ok()?;
        asks_of(o["extruder_offset_calibration"]["calibration_step"].as_str().unwrap_or(""), &o["exception_manager"]["exceptions"])
    }

    /// What the job is doing, in the same words as Creality's service (`lan::Printer::summary`):
    /// {"state": idle|printing|paused|finished|stopped|failed|unknown, "file", "progress" (%),
    /// "layer", "layers", "nozzle_target", "bed_target", "seconds", "seconds_left", "error",
    /// "message"}.
    pub fn job(&self) -> Result<Value> {
        let o = self.objects(&["print_stats", "virtual_sdcard", "display_status", "extruder", "heater_bed", "gcode_move"])?;
        let ps = &o["print_stats"];
        let state = match ps["state"].as_str().unwrap_or("") {
            "standby" => "idle",
            "printing" => "printing",
            "paused" => "paused",
            "complete" => "finished",
            "cancelled" => "stopped",
            "error" => "failed",
            _ => "unknown",
        };
        let file = ps["filename"].as_str().unwrap_or("").to_string();
        let shown = o["display_status"]["progress"].as_f64().unwrap_or(0.0);
        let progress = if shown > 0.0 { shown } else { o["virtual_sdcard"]["progress"].as_f64().unwrap_or(0.0) };
        let spent = ps["print_duration"].as_f64().unwrap_or(0.0);
        let mut layer = ps["info"]["current_layer"].as_f64().unwrap_or(0.0);
        let mut layers = ps["info"]["total_layer"].as_f64().unwrap_or(0.0);
        let mut left = 0.0;
        if !file.is_empty() && state != "idle" {
            // the slicer's word on the file: its layers and how long it takes
            let meta = self.get(&format!("/server/files/metadata?filename={}", query(&file)), Duration::from_secs(3)).unwrap_or(Value::Null);
            if layers <= 0.0 {
                layers = meta["layer_count"].as_f64().unwrap_or(0.0);
            }
            if layer <= 0.0 && layers > 0.0 {
                // where the head is, against the file's layer height
                let (z, first, h) = (o["gcode_move"]["gcode_position"][2].as_f64(), meta["first_layer_height"].as_f64(), meta["layer_height"].as_f64());
                if let (Some(z), Some(f), Some(h)) = (z, first, h) {
                    layer = (((z - f) / h).floor() + 1.0).clamp(0.0, layers);
                }
            }
            let estimated = meta["estimated_time"].as_f64().unwrap_or(0.0);
            left = if progress > 0.05 && spent > 0.0 { spent / progress - spent } else { (estimated - spent).max(0.0) };
        }
        Ok(json!({"state": state, "file": file.rsplit('/').next().unwrap_or(&file), "progress": (progress * 1000.0).round() / 10.0,
                  "layer": layer, "layers": layers, "nozzle_target": o["extruder"]["target"].as_f64().unwrap_or(0.0),
                  "bed_target": o["heater_bed"]["target"].as_f64().unwrap_or(0.0), "seconds": spent, "seconds_left": left.round(),
                  "error": if state == "failed" { 1 } else { 0 }, "message": ps["message"]}))
    }

    /// Puts a G-code file on the printer (its gcodes folder) and, with `print`, starts it; the
    /// name it has there.
    pub fn upload(&self, path: &Path, print: bool) -> Result<String> {
        let name: String = path.file_name().unwrap_or_default().to_string_lossy().chars().map(|c| if c.is_ascii_alphanumeric() || "._-".contains(c) { c } else { '_' }).collect();
        let data = std::fs::read(path).with_context(|| format!("reading {}", path.display()))?;
        let bound = format!("scribbler{:016x}", std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map(|d| d.as_nanos() as u64).unwrap_or(1));
        let mut body = Vec::with_capacity(data.len() + 512);
        let mut field = |name: &str, value: &str| body.extend(format!("--{bound}\r\nContent-Disposition: form-data; name=\"{name}\"\r\n\r\n{value}\r\n").bytes());
        field("root", "gcodes");
        if print {
            field("print", "true");
        }
        body.extend(format!("--{bound}\r\nContent-Disposition: form-data; name=\"file\"; filename=\"{name}\"\r\nContent-Type: application/octet-stream\r\n\r\n").bytes());
        body.extend_from_slice(&data);
        body.extend(format!("\r\n--{bound}--\r\n").bytes());
        let r = client(Duration::from_secs(3), Duration::from_secs(600))
            .post(&format!("{}/server/files/upload", self.base))
            .set("Content-Type", &format!("multipart/form-data; boundary={bound}"))
            .send_bytes(&body)
            .map_err(refusal)?;
        let v: Value = serde_json::from_str(&r.into_string()?).unwrap_or(Value::Null);
        Ok(v["item"]["path"].as_str().map(str::to_string).unwrap_or(name))
    }

    /// The G-code files on the printer, as `lan::files_of` gives Creality's: each {"name" (its
    /// path in the gcodes folder), "path", "size", "modified" (Unix time)}.
    pub fn files(&self) -> Result<Value> {
        let list = self.get("/server/files/list?root=gcodes", Duration::from_secs(30))?;
        Ok(list.as_array().into_iter().flatten().filter_map(|f| {
            let path = f["path"].as_str()?;
            Some(json!({"name": path, "path": path, "size": f["size"].as_u64().unwrap_or(0), "modified": f["modified"].as_f64().unwrap_or(0.0) as u64}))
        }).collect())
    }

    /// Starts printing a file that is in the printer's gcodes folder.
    pub fn start(&self, name: &str) -> Result<()> {
        let name = name.trim_start_matches("/usr/data/printer_data/gcodes/").trim_start_matches("/mnt/UDISK/printer_data/gcodes/").trim_start_matches('/');
        self.post(&format!("/printer/print/start?filename={}", query(name)), None, Duration::from_secs(30)).map(drop)
    }

    pub fn pause(&self) -> Result<()> {
        self.post("/printer/print/pause", None, Duration::from_secs(120)).map(drop)
    }

    pub fn resume(&self) -> Result<()> {
        self.post("/printer/print/resume", None, Duration::from_secs(120)).map(drop)
    }

    pub fn cancel(&self) -> Result<()> {
        self.post("/printer/print/cancel", None, Duration::from_secs(120)).map(drop)
    }

    /// A G-code script run by Klipper; returns when Klipper is done with it (G28 takes a
    /// while), an error with Klipper's message when it refused it.
    pub fn gcode(&self, script: &str, wait: Duration) -> Result<()> {
        if script.trim().is_empty() {
            bail!("no command");
        }
        self.post("/printer/gcode/script", Some(json!({"script": script})), wait).map(drop)
    }
}

/// A file name as a URL's query value.
fn query(s: &str) -> String {
    s.bytes().map(|b| if b.is_ascii_alphanumeric() || b"-_.~/".contains(&b) { (b as char).to_string() } else { format!("%{b:02X}") }).collect()
}

/// What the Snapmaker U1's firmware waits for a hand to do: {"step", "plate": "off" | "on",
/// "soon", "heads": [n ...]} - a step of its offset calibration that waits for the build plate,
/// and the tool heads it says are detached.
/// - "plate_detection_error": its check for the plate (EXTRUDER_OFFSET_ACTION_DETECT_PLATE) did
///   not find what it wanted - in the calibration, the plate gone: it wants it off (the screen:
///   "PEI sheet detected as not removed. Remove PEI sheet and retry calibration.");
/// - "save_result_completed": the offsets are measured and saved, the last step before the
///   calibration is left: the screen asks for the plate back;
/// - "..._wait_cooled": a nozzle has been cleaned and has cooled. After the last one the screen
///   asks for the plate to be taken off; after the others it goes straight on to the next
///   nozzle, so this one counts only once it has lasted ("soon": the asker waits a few seconds);
/// - an error 523 / 40 in the firmware's list (its code 0002-0523-000N-0040, the screen:
///   "Toolhead N+1 detached. Manually reinstall the toolhead into its dock"): "heads" has N.
///   The list keeps an error after its cause is gone.
/// The plate and the heads themselves are the simulated machine's (status's docks): whoever
/// shows this leaves out what is already as asked.
pub fn asks_of(step: &str, exceptions: &Value) -> Option<Value> {
    let plate = match step {
        "plate_detection_error" => Some(("off", false)),
        "save_result_completed" => Some(("on", false)),
        s if s.ends_with("_wait_cooled") => Some(("off", true)),
        _ => None,
    };
    let mut heads: Vec<u64> = exceptions.as_array().into_iter().flatten()
        .filter(|e| e["id"] == 523 && e["code"] == 40).filter_map(|e| e["index"].as_u64()).collect();
    heads.sort();
    heads.dedup();
    if plate.is_none() && heads.is_empty() {
        return None;
    }
    let mut v = json!({"step": step, "heads": heads});
    if let Some((plate, soon)) = plate {
        v["plate"] = json!(plate);
        v["soon"] = json!(soon);
    }
    Some(v)
}

#[cfg(test)]
mod tests {
    #[test]
    fn what_the_u1_waits_for_a_hand_to_do() {
        use super::asks_of;
        use serde_json::json;
        let none = json!([]);
        assert_eq!(asks_of("extruder3_wait_cooled", &none).unwrap(), json!({"step": "extruder3_wait_cooled", "plate": "off", "soon": true, "heads": []}));
        assert_eq!(asks_of("plate_detection_error", &none).unwrap()["plate"], "off");
        assert_eq!(asks_of("save_result_completed", &none).unwrap(), json!({"step": "save_result_completed", "plate": "on", "soon": false, "heads": []}));
        for step in ["", "idle", "plate_detecting", "plate_detected", "extruder_wait_cooling", "extruder1_nozzle_clean", "extruder_calibrating"] {
            assert!(asks_of(step, &none).is_none(), "{step}");
        }
        // the firmware's list as seen: a head taken away, then a pickup from a jammed dock
        let list = json!([{"id": 523, "index": 3, "code": 40, "level": 2, "message": "Extruder extruder3 is not allowed to switch, detected that extruder3 is detached. err-sta: ['3-(FFF)']"},
                          {"id": 523, "index": 1, "code": 23, "level": 2, "message": "extruder1 pickup failed"}]);
        assert_eq!(asks_of("idle", &list).unwrap(), json!({"step": "idle", "heads": [3]}));
        assert!(asks_of("idle", &json!([{"id": 523, "index": 1, "code": 23}])).is_none());
    }

    #[test]
    fn query_escapes() {
        assert_eq!(super::query("a b+c/ü.gcode"), "a%20b%2Bc/%C3%BC.gcode");
    }
}
