//! `scribbler can ID BUS send|dump|bitrate`: a CAN bus of the printer's attachments (scribbler_core::attach).

use anyhow::{bail, Result};
use scribbler_core::attach;
use scribbler_core::machine::Machine;
use std::io::{BufRead, BufReader, Seek, SeekFrom};
use std::time::{Duration, Instant};

const HOW: &str = "can ID BUS send ID#DATA | can ID BUS dump [--all] [--seconds N] | can ID BUS bitrate N | can ID BUS status";

pub fn run(args: &[String]) -> Result<()> {
    let (Some(id), Some(bus), Some(what)) = (args.get(1), args.get(2), args.get(3)) else { bail!("{HOW}") };
    let mut m = Machine::open(id)?;
    match what.as_str() {
        "send" => {
            let Some(frame) = args.get(4) else { bail!("can ID BUS send ID#DATA (123#DEADBEEF)") };
            attach::can_send(&m, bus, frame)?;
        }
        "status" => println!("{}", serde_json::to_string_pretty(&attach::can_status(&m, bus)?)?),
        "bitrate" => {
            let Some(rate) = args.get(4) else { bail!("can ID BUS bitrate N") };
            attach::can_bitrate(&mut m, bus, rate, &|l| println!("{l}"))?;
        }
        "dump" => dump(&m, bus, &args[4..])?,
        _ => bail!("{HOW}"),
    }
    Ok(())
}

/// The tap, followed: candump's lines.
fn dump(m: &Machine, bus: &str, rest: &[String]) -> Result<()> {
    let all = rest.iter().any(|a| a == "--all");
    let seconds = rest.iter().position(|a| a == "--seconds").and_then(|i| rest.get(i + 1)).and_then(|s| s.parse::<f64>().ok());
    let tap = attach::can_tap(m, bus)?;
    let start = Instant::now();
    let mut file = loop {
        if let Ok(f) = std::fs::File::open(&tap) {
            break f;
        }
        if !m.running() {
            bail!("{bus}: no tap ({}): the printer is not running", tap.display());
        }
        if seconds.is_some_and(|s| start.elapsed().as_secs_f64() > s) {
            return Ok(());
        }
        std::thread::sleep(Duration::from_millis(200));
    };
    if !all {
        file.seek(SeekFrom::End(0))?;
    }
    let mut reader = BufReader::new(file);
    let mut line = String::new();
    loop {
        line.clear();
        if reader.read_line(&mut line)? > 0 {
            if line.ends_with('\n') {
                if let Some(l) = attach::candump_line(bus, line.trim_end()) {
                    println!("{l}");
                }
            } else {
                // (half a line: the rest comes)
                let back = line.len() as i64;
                reader.seek(SeekFrom::Current(-back))?;
                std::thread::sleep(Duration::from_millis(50));
            }
            continue;
        }
        if seconds.is_some_and(|s| start.elapsed().as_secs_f64() > s) {
            return Ok(());
        }
        std::thread::sleep(Duration::from_millis(100));
    }
}
