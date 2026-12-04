//! `scribbler usb`: USB sticks plugged into a printer (scribbler_core::usb).

use anyhow::{bail, Result};
use scribbler_core::machine::Machine;
use scribbler_core::usb;
use std::path::Path;

const HOW: &str = "usb ID | usb ID plug FILE|FOLDER [ro] [name=LABEL] [size=SIZE] [wait] | usb ID new SIZE [fat32] [name=LABEL] | usb ID unplug SLOT|NAME|PATH | usb ID pc | usb ID plug pc:VENDOR:PRODUCT|pc:BUS.PORT [keep] [--force] | usb ID unplug pc:... | usb ID allow pc:VENDOR:PRODUCT|pc:BUS.PORT [always] | usb ID allowed | usb ID forget VENDOR:PRODUCT";

pub fn run(args: &[String]) -> Result<()> {
    let Some(id) = args.get(1) else { bail!("{HOW}") };
    let mut m = Machine::open(id)?;
    let json = args.iter().any(|a| a == "--json");
    let rest: Vec<&str> = args[2..].iter().map(String::as_str).filter(|a| *a != "--json").collect();
    let say = |l: &str| println!("{l}");
    // what it is at, a line a step on the standard error (the stick's making at every tenth)
    let tenth = std::cell::Cell::new(u64::MAX);
    let step = |v: serde_json::Value| {
        if matches!(v["step"].as_str(), Some("making" | "comparing")) {
            let now = match v["total"].as_u64() { Some(t) if t > 0 => v["done"].as_u64().unwrap_or(0) * 10 / t, _ => 0 };
            if tenth.replace(now) == now {
                return;
            }
        } else if v["step"] == "reading" {
            return;
        } else {
            tenth.set(u64::MAX);
        }
        if let Some(l) = usb::step_line(&v) {
            eprintln!("{l}");
        }
    };
    let option = |key: &str| rest.iter().skip(2).find_map(|a| a.strip_prefix(key).and_then(|v| v.strip_prefix('=')));
    match rest.first().copied() {
        None | Some("list") => {
            let l = usb::list(&m);
            if json {
                println!("{}", serde_json::to_string_pretty(&l)?);
                return Ok(());
            }
            if let Some(n) = l["note"].as_str() {
                println!("{n}");
            }
            let sticks = l["sticks"].as_array().cloned().unwrap_or_default();
            if sticks.is_empty() && l["note"].is_null() && l["pc"].as_array().is_none_or(|p| p.is_empty()) {
                println!("no USB stick is plugged in (usb ID plug FILE|FOLDER, usb ID new SIZE)");
            }
            for p in scribbler_core::usbhost::list(&m)["plugged"].as_array().into_iter().flatten() {
                println!("{:<5} this computer's {} {} (bus {} port {}){}{}", p["slot"].as_str().unwrap_or(""), p["id"].as_str().unwrap_or(""), p["name"].as_str().unwrap_or(""), p["bus"], p["port"].as_str().unwrap_or(""),
                         if p["plugged"] == true { "  - in the printer" } else { "  - at the next start" }, if p["keep"] == true { ", kept" } else { "" });
            }
            for s in sticks {
                let state = match s["plugged"].as_bool() {
                    Some(true) => "in the printer",
                    Some(false) => "NOT in the running printer (see its start's log; it is plugged in at the next start if it can be)",
                    None => "in the socket at the next start",
                };
                println!("{:<5} {:<7} {:<12} {}{}  - {state}", s["slot"].as_str().unwrap_or(""), s["kind"].as_str().unwrap_or(""), s["name"].as_str().unwrap_or(""),
                         s["path"].as_str().unwrap_or(""), if s["ro"] == true { "  (read-only)" } else { "" });
                if s["last"].is_object() {
                    println!("      when the printer was last switched off:");
                    for line in usb::report_lines(&s["last"]) {
                        println!("      {line}");
                    }
                }
            }
        }
        Some("pc") => {
            let l = scribbler_core::usbhost::list(&m);
            if json {
                println!("{}", serde_json::to_string_pretty(&l)?);
                return Ok(());
            }
            if let Some(e) = l["error"].as_str() {
                bail!("{e}");
            }
            println!("This computer's USB devices (plug one into the printer: usb {id} plug pc:VENDOR:PRODUCT or pc:BUS.PORT [keep]):");
            for d in l["devices"].as_array().into_iter().flatten() {
                let text = |k: &str| d[k].as_str().unwrap_or("").to_string();
                let state = if d["plugged"] == true { format!("IN THIS PRINTER as {}", text("slot")) } else if d["slot"].is_string() { format!("kept as {} for the next start", text("slot")) }
                            else if d["refuse"].is_string() { format!("refused: {}", text("refuse")) } else if d["cannot"].is_string() { format!("cannot be taken: {}", text("cannot")) } else { "can be plugged in".to_string() };
                let kinds: Vec<&str> = d["kinds"].as_array().into_iter().flatten().filter_map(|k| k.as_str()).collect();
                println!("  {}  bus {} port {:<6} {:>5} Mb/s  {}{}\n      {state}", text("id"), d["bus"], text("port"), text("speed"), text("name"),
                         if kinds.is_empty() { String::new() } else { format!("  ({})", kinds.join(", ")) });
                if d["cannot"].is_string() && d["refuse"].is_null() {
                    if let Some(r) = d["remedy"].as_str() {
                        println!("      to allow it: {r}");
                    }
                }
            }
            println!("{}", l["note"].as_str().unwrap_or(""));
        }
        // "Allow access" (Linux): the password asked by the desktop's dialog, or on this terminal
        Some("allow") => {
            let Some(what) = rest.get(1) else { bail!("usb ID allow pc:VENDOR:PRODUCT|pc:BUS.PORT [always]") };
            let mode = scribbler_core::usbaccess::Mode::parse(rest.get(2).copied().unwrap_or("once"))?;
            let r = scribbler_core::usbaccess::allow(what, mode, true, &say)?;
            if json {
                println!("{}", serde_json::to_string_pretty(&r)?);
            }
            for l in r["by_hand"].as_array().into_iter().flatten() {
                println!("  {}", l.as_str().unwrap_or(""));
            }
            if r["outcome"] != "done" {
                std::process::exit(1);
            }
        }
        Some("allowed") => {
            let a = scribbler_core::usbaccess::allowed();
            if json {
                println!("{}", serde_json::to_string_pretty(&a)?);
                return Ok(());
            }
            let list = a["devices"].as_array().cloned().unwrap_or_default();
            if list.is_empty() {
                println!("no device is allowed always by scribbler ({})", a["file"].as_str().unwrap_or(""));
            }
            for d in list {
                println!("{}  (usb {id} forget {} takes it away)", d.as_str().unwrap_or(""), d.as_str().unwrap_or(""));
            }
        }
        Some("forget") => {
            let Some(what) = rest.get(1) else { bail!("usb ID forget VENDOR:PRODUCT") };
            let r = scribbler_core::usbaccess::forget(what, true, &say)?;
            for l in r["by_hand"].as_array().into_iter().flatten() {
                println!("  {}", l.as_str().unwrap_or(""));
            }
            if r["outcome"] != "done" {
                std::process::exit(1);
            }
        }
        Some("plug") if rest.get(1).is_some_and(|w| w.starts_with("pc:")) => {
            let p = scribbler_core::usbhost::plug(&mut m, rest[1], rest.iter().skip(2).any(|a| *a == "keep"), rest.iter().any(|a| *a == "--force"), &say)?;
            if json {
                println!("{}", serde_json::to_string_pretty(&p)?);
            }
        }
        Some("unplug") if rest.get(1).is_some_and(|w| w.starts_with("pc")) => {
            scribbler_core::usbhost::unplug(&mut m, rest[1], &say)?;
        }
        Some("plug") => {
            let Some(what) = rest.get(1) else { bail!("usb ID plug FILE|FOLDER [ro] [name=LABEL] [size=SIZE] [wait]") };
            let ro = rest.iter().skip(2).any(|a| *a == "ro");
            let size = option("size").map(usb::parse_size).transpose()?;
            let s = usb::plug(&mut m, Path::new(what), ro, option("name"), size, &say, &step)?;
            // "wait": until the printer's Linux has mounted it (20 s at most)
            if rest.iter().skip(2).any(|a| *a == "wait") && m.running() {
                let end = usb::wait_mounted(&m, s["slot"].as_str().unwrap_or(""), 20.0, &step);
                if end["step"] == "not-mounted" {
                    std::process::exit(1);
                }
            }
            if json {
                println!("{}", serde_json::to_string_pretty(&s)?);
            }
        }
        Some("new") => {
            let Some(size) = rest.get(1) else { bail!("usb ID new SIZE [fat32] [name=LABEL]   (SIZE as 512M, 4G)") };
            let format = rest.iter().skip(2).find(|a| !a.contains('=')).copied().unwrap_or("fat32");
            let s = usb::new_blank(&mut m, usb::parse_size(size)?, format, option("name"), &say, &step)?;
            if json {
                println!("{}", serde_json::to_string_pretty(&s)?);
            }
        }
        Some("unplug") => {
            let Some(what) = rest.get(1) else { bail!("usb ID unplug SLOT|NAME|PATH") };
            let r = usb::unplug(&mut m, what, &say, &step)?;
            if json {
                println!("{}", serde_json::to_string_pretty(&r)?);
            }
            // a stick that could not be trusted is this command's failure too
            if r["copied_back"]["consistent"] == false {
                std::process::exit(2);
            }
        }
        Some(other) => bail!("usb: \"{other}\"? {HOW}"),
    }
    Ok(())
}
