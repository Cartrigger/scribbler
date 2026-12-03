//! `scribbler usb`: USB sticks plugged into a printer (scribbler_core::usb).

use anyhow::{bail, Result};
use scribbler_core::machine::Machine;
use scribbler_core::usb;
use std::path::Path;

const HOW: &str = "usb ID | usb ID plug FILE|FOLDER [ro] [name=LABEL] [size=SIZE] | usb ID new SIZE [fat32] [name=LABEL] | usb ID unplug SLOT|NAME|PATH";

pub fn run(args: &[String]) -> Result<()> {
    let Some(id) = args.get(1) else { bail!("{HOW}") };
    let mut m = Machine::open(id)?;
    let json = args.iter().any(|a| a == "--json");
    let rest: Vec<&str> = args[2..].iter().map(String::as_str).filter(|a| *a != "--json").collect();
    let say = |l: &str| println!("{l}");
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
            if sticks.is_empty() && l["note"].is_null() {
                println!("no USB stick is plugged in (usb ID plug FILE|FOLDER, usb ID new SIZE)");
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
        Some("plug") => {
            let Some(what) = rest.get(1) else { bail!("usb ID plug FILE|FOLDER [ro] [name=LABEL] [size=SIZE]") };
            let ro = rest.iter().skip(2).any(|a| *a == "ro");
            let size = option("size").map(usb::parse_size).transpose()?;
            let s = usb::plug(&mut m, Path::new(what), ro, option("name"), size, &say)?;
            if json {
                println!("{}", serde_json::to_string_pretty(&s)?);
            }
        }
        Some("new") => {
            let Some(size) = rest.get(1) else { bail!("usb ID new SIZE [fat32] [name=LABEL]   (SIZE as 512M, 4G)") };
            let format = rest.iter().skip(2).find(|a| !a.contains('=')).copied().unwrap_or("fat32");
            let s = usb::new_blank(&mut m, usb::parse_size(size)?, format, option("name"), &say)?;
            if json {
                println!("{}", serde_json::to_string_pretty(&s)?);
            }
        }
        Some("unplug") => {
            let Some(what) = rest.get(1) else { bail!("usb ID unplug SLOT|NAME|PATH") };
            let r = usb::unplug(&mut m, what, &say)?;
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
