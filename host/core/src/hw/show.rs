//! A machine file as a tree (`scribbler hw ID`): printer > boards > chips > parts on each chip's
//! pins, then what is on no chip's pins, the links, the tool heads.

use super::split_ref;
use serde_json::Value;

fn short(v: &Value) -> String {
    match v {
        Value::String(s) => s.clone(),
        Value::Null => "-".into(),
        _ => v.to_string(),
    }
}

/// The pins a part is wired to: "field=chip:PIN" (top level of its "sim", and one level down).
fn wiring(p: &Value) -> Vec<(String, String)> {
    let mut out = Vec::new();
    for (k, v) in p["sim"].as_object().into_iter().flatten() {
        match v {
            Value::String(s) if split_ref(s).is_some() => out.push((k.clone(), s.clone())),
            Value::Array(a) => {
                for (i, x) in a.iter().enumerate() {
                    if let Some(s) = x.as_str().filter(|s| split_ref(s).is_some()) {
                        out.push((format!("{k}[{i}]"), s.to_string()));
                    }
                    for (kk, xx) in x.as_object().into_iter().flatten() {
                        if let Some(s) = xx.as_str().filter(|s| split_ref(s).is_some()) {
                            out.push((format!("{k}[{i}].{kk}"), s.to_string()));
                        }
                    }
                }
            }
            Value::Object(o) => {
                for (kk, xx) in o {
                    if let Some(s) = xx.as_str().filter(|s| split_ref(s).is_some()) {
                        out.push((format!("{k}.{kk}"), s.to_string()));
                    }
                }
            }
            _ => {}
        }
    }
    out
}

fn label(p: &Value) -> String {
    let mut s = format!("{} [{}", p["id"].as_str().unwrap_or("?"), p["kind"].as_str().unwrap_or("?"));
    if let Some(u) = p["use"].as_str() {
        s.push_str(&format!(" {u}"));
    }
    s.push(']');
    if let Some(part) = p["part"].as_str() {
        s.push_str(&format!(" {part}"));
    }
    if let Some(j) = p["joint"].as_str() {
        s.push_str(&format!(" joint {j}"));
    }
    if let Some(m) = p["mount"].as_str() {
        s.push_str(&format!(" on the {m}"));
    }
    if let Some(d) = p["sim"]["driver"].as_str() {
        s.push_str(&format!(" driven by {d}"));
    }
    if let Some(st) = p["stage"].as_str() {
        s.push_str(&format!(" ({st})"));
    }
    s
}

/// The tree, as lines.
pub fn tree(hw: &Value) -> Vec<String> {
    let mut out = Vec::new();
    let title = hw["model"].as_str().map(|m| format!("{m}: ")).unwrap_or_default();
    out.push(format!("{title}{}", hw["title"].as_str().unwrap_or("")));
    let k = &hw["kinematics"];
    out.push(format!("  kinematics {} {}", short(&k["type"]),
                     ["travel", "height", "sensorless", "z_stall_at", "frame_give", "gantry_points"].iter()
                         .filter(|f| k.get(**f).is_some()).map(|f| format!("{f}={}", k[*f])).collect::<Vec<_>>().join(" ")));
    out.push(format!("  bed {}", hw["bed"].as_object().into_iter().flatten().map(|(k, v)| format!("{k}={v}")).collect::<Vec<_>>().join(" ")));
    let parts: Vec<&Value> = hw["parts"].as_array().into_iter().flatten().filter(|p| p["empty"] != true).collect();
    let mut placed: Vec<&str> = Vec::new();
    let boards = hw["boards"].as_array().cloned().unwrap_or_default();
    for (bi, b) in boards.iter().enumerate() {
        let last_board = bi + 1 == boards.len();
        let (bb, ind) = if last_board { ("  `-", "     ") } else { ("  |-", "  |  ") };
        out.push(format!("{bb} board {} {}{}", short(&b["id"]), short(&b["part"]), if b["host"] == true { " (host: the SoC)" } else { "" }));
        if let Some(o) = b["options"].as_object() {
            out.push(format!("{ind}options {}", o.iter().map(|(k, v)| format!("{k}={}", short(v))).collect::<Vec<_>>().join(" ")));
        }
        for c in b["chips"].as_array().into_iter().flatten() {
            let cid = c["id"].as_str().unwrap_or("");
            let link = hw["links"].as_array().into_iter().flatten().find(|l| l["to"] == cid && l["via"] != "rs485");
            out.push(format!("{ind}chip {cid} {} run={} firmware={}{}{}", short(&c["family"]), short(&c["run"]), short(&c["firmware"]),
                             link.map(|l| format!(" line={} ({})", short(&l["via"]), short(&l["serial"]))).unwrap_or_default(),
                             if c["core"] == true { " (the SoC's own core)" } else { "" }));
            if let Some(s) = c.get("stand_in") {
                out.push(format!("{ind}  runs the firmware of {} as {}", short(&s["of"]), short(&s["as"])));
            }
            for l in hw["links"].as_array().into_iter().flatten().filter(|l| l["from"] == cid && l["via"] == "rs485") {
                out.push(format!("{ind}  behind it on RS-485: {} ({})", short(&l["to"]), l["data"].as_str().unwrap_or("its own text")));
            }
            for p in &parts {
                let w: Vec<(String, String)> = wiring(p).into_iter().filter(|(_, r)| split_ref(r).is_some_and(|(c, _)| c == cid)).collect();
                if w.is_empty() {
                    continue;
                }
                placed.push(p["id"].as_str().unwrap_or(""));
                out.push(format!("{ind}  {}", label(p)));
                out.push(format!("{ind}      {}", w.iter().map(|(f, r)| format!("{f}={}", r.split_once(':').map(|x| x.1).unwrap_or(r))).collect::<Vec<_>>().join(" ")));
            }
        }
    }
    let rest: Vec<&&Value> = parts.iter().filter(|p| !placed.contains(&p["id"].as_str().unwrap_or(""))).collect();
    if !rest.is_empty() {
        out.push("  on no chip's pins (figures of the machine):".into());
        for p in rest {
            out.push(format!("    {}", label(p)));
        }
    }
    let heads = hw["toolheads"].as_array().cloned().unwrap_or_default();
    if !heads.is_empty() {
        out.push(format!("  tool heads: {}", heads.iter().map(|h| format!("{} ({}, offset {})", h["id"], short(&h["heater"]), h["offset"])).collect::<Vec<_>>().join("; ")));
    }
    for u in hw["units"].as_array().into_iter().flatten() {
        out.push(format!("  unit {} ({}={})", short(&u["part"]), short(&u["setting"]), short(&u["value"])));
    }
    for a in hw["attachments"].as_array().into_iter().flatten() {
        out.push(format!("  attached {} {} {}", short(&a["kind"]), short(&a["record"]["type"]), short(&a["record"]["name"])));
    }
    out.push(format!("  firmware config: {}", hw["firmware_config"]));
    out
}
