//! `tweaks ID [--json]` and `tweak ID NAME=VALUE ... | --prepare NAME | --restart` (core: tweaks).

use anyhow::{bail, Result};
use scribbler_core::machine::Machine;
use scribbler_core::tweaks;
use serde_json::Value;

pub fn list(args: &[String]) -> Result<()> {
    let Some(id) = args.get(1) else { bail!("tweaks ID [--json]") };
    let m = Machine::open(id)?;
    let v = tweaks::list(&m);
    if args.iter().any(|a| a == "--json") {
        println!("{}", serde_json::to_string_pretty(&v)?);
        return Ok(());
    }
    let klippy = v["klippy"].as_str().map(|k| format!(", Klipper {k}")).unwrap_or_default();
    println!("{} ({}{}; firmware: {}, found by {})", m.name(), if v["running"] == true { "running" } else { "off" }, klippy,
             v["firmware"].as_str().unwrap_or("?"), if v["firmware_how"] == "klipper" { "asking Klipper" } else { "its configuration files" });
    println!("dials: print {}, hardware {}", v["dials"]["print"].as_str().unwrap_or("?"), v["dials"]["hardware"].as_str().unwrap_or("?"));
    for t in v["tweaks"].as_array().into_iter().flatten() {
        let adv = if t["advanced"] == true { " (advanced)" } else { "" };
        println!("  {:<14} {:<9} {:<10} {}{adv}", t["id"].as_str().unwrap_or(""), t["layer"].as_str().unwrap_or(""), t["saved_text"].as_str().unwrap_or(""),
                 t["state"].as_str().unwrap_or(""));
        if t["enabled"] == false {
            println!("  {:<14} not now: {}", "", t["why_not"].as_str().unwrap_or(""));
        }
        if let Some(a) = t["action"].as_object() {
            println!("  {:<14} {}: {}", "", a["label"].as_str().unwrap_or(""),
                     if a["enabled"] == true { "possible (scribbler tweak ID --prepare ...)".to_string() } else { a["why_not"].as_str().unwrap_or("").to_string() });
        }
    }
    let r = &v["restart"];
    if r["needed"] == true {
        println!("needs restart ({}): {}", r["service"].as_str().unwrap_or("Klipper"),
                 r["items"].as_array().into_iter().flatten().filter_map(|i| i["what"].as_str()).collect::<Vec<_>>().join("; "));
        println!("  {}", if r["allowed"] == true { "scribbler tweak ID --restart".to_string() } else { r["why"].as_str().unwrap_or("").to_string() });
    }
    if r["last"].is_object() {
        println!("last restart: {} ({} s, {})", if r["last"]["ready"] == true { "Klipper came back ready" } else { "Klipper did NOT come back ready" },
                 r["last"]["seconds"], r["last"]["state"].as_str().unwrap_or(""));
    }
    Ok(())
}

pub fn set(args: &[String], pairs: impl Fn(&[String]) -> Value) -> Result<()> {
    let Some(id) = args.get(1) else { bail!("tweak ID NAME=VALUE ... | --prepare NAME | --restart") };
    let mut m = Machine::open(id)?;
    match args.get(2).map(String::as_str) {
        Some("--restart") => {
            println!("restarting Klipper and waiting for it ...");
            let r = tweaks::restart(&m)?;
            println!("{}", serde_json::to_string_pretty(&r)?);
            if r["ready"] != true {
                std::process::exit(2);
            }
        }
        Some("--prepare") => {
            let Some(t) = args.get(3) else { bail!("tweak ID --prepare NAME") };
            println!("{}", serde_json::to_string_pretty(&tweaks::prepare(&m, t)?)?);
        }
        Some(_) => {
            for (k, v) in pairs(&args[2..]).as_object().into_iter().flatten() {
                let r = tweaks::set(&mut m, k, v)?;
                for n in r["notes"].as_array().into_iter().flatten() {
                    println!("{k}: {}", n.as_str().unwrap_or(""));
                }
            }
        }
        None => bail!("tweak ID NAME=VALUE ... | --prepare NAME | --restart"),
    }
    Ok(())
}
