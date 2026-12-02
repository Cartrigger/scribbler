//! nocry-vm from the command line. `run` is what a started printer is: it keeps the printer's
//! emulators together until the board is switched off (the window starts printers this way).

use anyhow::{bail, Result};
use nocry_vm_core::machine::{self, Machine};
use std::path::Path;

mod console;
mod files;

const USAGE: &str = "usage: nocry-vm <command>
  list                               the printers
  models [--all]                     the printers that can be made and have been seen to work; --all: also the
                                     untested ones, and those the emulator cannot run yet, with the reason
  create NAME MODEL [IMAGE] [shell=on] [adb=ADBD] [without=LINK,LINK...]
                                     make a printer (from MODEL's firmware, or a copy of the eMMC image IMAGE).
                                     For development, on boards that have it (the Hi, K2, i7, K3; the Ingenic printers):
                                     a shell on the spare UART (the socket \"shell\" of the running printer), the adb
                                     daemon ADBD put on it (adb connect 127.0.0.1:PORT, see status; ADBD: nocry-adbd,
                                     built by tools/hi/build-adbd.sh - with --mips for the Ingenic printers - from the
                                     nocry repository's tools/adbd, with zig; no password or key), start-up links switched
                                     off. A printer that starts from NAND (the K3) gets them in its UBIFS overlay;
                                     adb_via=stick: on the firmware's USB-stick door. On the Ingenic printers adb goes
                                     over the printer's own network: Ethernet at once, Wi-Fi once joined on its screen
  start ID | stop ID                 switch a printer on (it goes on running by itself) or off
  status ID                          what it is and what the simulated machine is doing
  control ID WORDS                   do something to the machine by hand: filament0=out, fan0=blocked,
                                     hotend_sensor=open, bed_heater=dead, bed_tilt_x=0.3, bed_bow=-0.2,
                                     bed_weight=6000 (grams put on the middle of a bed with load cells; 0 takes it off) ...
                                     and to its filament boxes: cfs1a=out (box 1, slot A: the spool taken out), =in,
                                     =empty (it runs out), =jam, =ok; cfs1=off (the box's cable pulled), =on
                                     and to a feed unit (CFS nano): nano_a=out (inlet A: the filament pulled out), =in, =empty,
                                     =jam, =clog (blocked beyond the unit), =ok; nano=off (its cable pulled), =on; a K3's spool tags: tag_a=off (not
                                     read), =on, tag_a=pla/FF0000/80 (another spool), tags=off (the readers' cable pulled), =on
  mods ID                            the parts that can be fitted, and the free pins
  mod ID MOD [key=value ...]         fit a part;  unmod ID MOD  takes it off
  set ID key=value ...               settings: name, network (none|wifi|ethernet), rotate, lag_slow (time slows by itself up to
                                     this many times, 20; 1: never), slow, busy_slow, probe_slow (floors for a slow computer: throughout,
                                     while an accelerometer measures, while probing on another chip; none unless set),
                                     wifi (the Wi-Fi chip, on boards with a choice: aic8800dc|rtl8189fs|none)
                                     hardware (stock: the machine is described from the stock configuration the printer
                                     was made with and its mods, for another firmware that writes its own printer.cfg
                                     such as SimpleAF; config: from the printer's own printer.cfg, the default)
                                     cfs (filament boxes, on printers that know them: on|off|1..4), cfs_slots (what is
                                     in them: 1A=pla/FF0000/80,1B=unknown,1C=none ...)
                                     cfs_kit (on|off: the K1 Series CFS Upgrade Kit on a K1, K1C, K1 Max or K1 SE - its tool
                                     head with the cutter lever, chute and wiper, its CH340 USB cable with the boxes behind it:
                                     then cfs, cfs_slots and cfs_emulation as for the Hi; for SimpleAF with AFC)
                                     feed_unit (the K3's filament feed unit, CFS nano: on|off), feed_unit_spools (the
                                     inlets with filament: ABCD, or fewer, or none), feed_unit_tags (the spools' tags:
                                     A=pla/FF0000/80,B=none ...; none; off: no board that reads them),
                                     feed_unit_emulation (model: the unit answers as its program would; firmware: the
                                     unit's own program from the printer's firmware, in an emulated chip - the K3's on
                                     RS-485, the SPARKX i7's on CAN),
                                     feed_unit_hardware (300|200: which board and program, with firmware, on a K3),
                                     cfs_emulation (model|firmware: the filament boxes as a model or running their own
                                     program from the printer's firmware, an emulator a box - the CFS of the Hi and the
                                     K2 family from fw/cfs, the SPARKX i7's CFS lite from fw/cfslite), cfs_mini (on|off: a CFS
                                     mini on the SPARKX i7's CAN bus, running its own program - there is no model of
                                     it; it is the box after the others: control ID cfs2a=out ...),
                                     feed_unit_program (package|blank: blank lets the printer write the program),
                                     screen (the SV08's screens, while it is off: knob - the knob LCD, the standard
                                     printer; stock - the same, the image untouched; touch - Sovol's 5-inch HDMI touch
                                     screen alone, with KlipperScreen (a framebuffer stands in for the HDMI display
                                     engine; touch over USB); both - the knob LCD and the touch screen)
  log ID [WHICH [LINES]]             klippy, console, launch, pad, a chip's name, wire-<chip>; unit-console (the feed
                                     unit's own program's log) and unit, where it runs its own program
  console ID [shell]                 a terminal on the running printer's serial console - or, with \"shell\", on our root shell
                                     on the board's spare UART (a printer made with shell=on) - here, in this terminal.
                                     Ctrl-] leaves. One terminal at a time on a port: the launcher's Console / Shell tab
                                     or this, whichever came first
  adb ID [COMMAND]                   on a printer made with adb=ADBD: a shell through its adb service in this terminal
                                     (Ctrl-] leaves; it is told this terminal's size), or COMMAND run there: its output,
                                     its errors, its exit status as this program's (not with the old daemon of printers
                                     made before 2026-12, which does not tell it). No adb program is needed; one's own
                                     `adb connect 127.0.0.1:PORT` works beside it
  ls ID [PATH]                       files on the running printer, through its adb service (a printer made with adb=ADBD):
  push ID [-n] LOCAL... FOLDER       a folder's names; files and folders of this computer into a folder of the printer;
  pull ID [-n] REMOTE... FOLDER      files and folders of the printer into a folder of this computer. Folders go with all in
  rm ID PATH... | mkdir ID PATH...   them; a file that is there is replaced (-n: left as it is); a link to a file goes as that
  mv ID FROM TO                      file, links to folders are not followed. rm removes folders with all in them, without asking
  files ID | upload ID FILE          G-code files on the printer (upload: while it is off)
  gcode ID COMMAND                   a G-code command to the running printer's Klipper (over its network), and its answer
  messages ID                        what Klipper said and was told lately, as a console shows it (through Moonraker)
  lan ID status | send FILE | print NAME | pause | resume | stop | gcode CMD | nozzle N | bed N
                                     ask the running printer over its network: through Moonraker where it has it
                                     (as Mainsail would), else Creality's service (as Creality Print would); which
                                     answers is in status's services, with its web page (Mainsail, Fluidd, Creality's)
  describe PRINTER.CFG [FW-DIR] [CHIP=DONOR ...]
                                     the simulator's description of a Klipper configuration; bed_mcu=nozzle_mcu:
                                     a chip without firmware of its own runs another's (as the Hi's does)
  delete ID
  run ID                             be the printer: start its emulators and stay until it is switched off
Printers are kept in $NOCRY_VM_WORK (see `nocry-vm where`).";

fn pairs(args: &[String]) -> serde_json::Value {
    let mut v = serde_json::json!({});
    for a in args {
        if let Some((k, val)) = a.split_once('=') {
            v[k] = match val.parse::<f64>() {
                Ok(n) if val.parse::<i64>().is_ok() => serde_json::json!(n as i64),
                Ok(n) => serde_json::json!(n),
                Err(_) if val == "null" => serde_json::Value::Null,
                Err(_) => serde_json::json!(val),
            };
        }
    }
    v
}

fn show(v: &serde_json::Value) {
    println!("{}", serde_json::to_string_pretty(v).unwrap_or_default());
}

fn main() {
    nocry_vm_core::paths::i_am_the_cli();
    let args: Vec<String> = std::env::args().skip(1).collect();
    if let Err(e) = go(&args) {
        eprintln!("nocry-vm: {e:#}");
        std::process::exit(1);
    }
}

fn go(args: &[String]) -> Result<()> {
    let cmd = args.first().map(String::as_str).unwrap_or("");
    let id = || -> Result<Machine> {
        match args.get(1) {
            Some(id) => Machine::open(id),
            None => bail!("which printer? (nocry-vm list)"),
        }
    };
    match cmd {
        "list" => {
            for m in machine::list() {
                println!("{:<24} {:<16} {}  {}", m.id, m.model()["name"].as_str().unwrap_or("?"), if m.running() { "running" } else { "off    " }, m.name());
            }
        }
        "models" => {
            let all = args.iter().any(|a| a == "--all");
            for m in machine::models_listed().as_array().into_iter().flatten() {
                if !all && m["state"] != "works" {
                    continue;
                }
                if m["can_make"] != true {
                    println!("{:<16} {:<16} {:<9} {}", m["id"].as_str().unwrap_or(""), m["name"].as_str().unwrap_or(""), m["state"].as_str().unwrap_or(""), m["why"].as_str().unwrap_or(""));
                    continue;
                }
                println!("{:<16} {:<16} {:<9} firmware {}", m["id"].as_str().unwrap_or(""), m["name"].as_str().unwrap_or(""), m["state"].as_str().unwrap_or(""),
                    if m["firmware_at_hand"] == true { "at hand" } else if m["can_fetch"] == true { "can be fetched" } else { "missing" });
            }
        }
        "where" => println!("{}", nocry_vm_core::paths::work().display()),
        "create" => {
            let (Some(name), Some(model)) = (args.get(1), args.get(2)) else { bail!("create NAME MODEL [IMAGE] [shell=on] [adb=ADBD] [without=LINK,LINK...]") };
            let (options, image): (Vec<String>, Vec<String>) = args[3..].iter().cloned().partition(|a| a.contains('=') && !Path::new(a).exists());
            let mut chosen = serde_json::json!({});
            for o in &options {
                let (k, v) = o.split_once('=').unwrap();
                chosen[k] = serde_json::json!(v);
            }
            let id = machine::create_with(name, model, image.first().map(Path::new), &chosen, &|l| println!("{l}"))?;
            println!("made: {id}");
        }
        "start" => {
            if let Some(note) = id()?.start()? {
                println!("{note}");
            }
        }
        "stop" => id()?.stop()?,
        "pause" => id()?.pause(true)?,
        "resume" => id()?.pause(false)?,
        "status" => show(&id()?.status()),
        "hardware" => show(&id()?.hardware()),
        "control" => id()?.control(&args[2..].join(" "))?,
        "mods" => show(&id()?.mods()),
        "mod" => {
            let Some(m) = args.get(2) else { bail!("mod ID MOD [key=value ...]") };
            id()?.set_mod(m, true, pairs(&args[3..]))?;
        }
        "unmod" => {
            let Some(m) = args.get(2) else { bail!("unmod ID MOD") };
            id()?.set_mod(m, false, serde_json::Value::Null)?;
        }
        "set" => id()?.set_settings(&pairs(&args[2..]))?,
        "log" => println!("{}", id()?.log(args.get(2).map(String::as_str).unwrap_or("klippy"), args.get(3).and_then(|n| n.parse().ok()).unwrap_or(60))),
        "files" => show(&id()?.files()),
        "upload" => {
            let Some(f) = args.get(2) else { bail!("upload ID FILE") };
            println!("stored as {}", id()?.upload(Path::new(f))?);
        }
        "gcode" => {
            if args.len() < 3 { bail!("gcode ID COMMAND") }
            show(&id()?.gcode(&args[2..].join(" "))?);
        }
        "messages" => {
            // Klipper's console: what it said and was told (Moonraker's store), oldest first
            let v = id()?.gcode_messages(0.0)?;
            for m in v["messages"].as_array().into_iter().flatten() {
                let mark = if m["type"] == "command" { "> " } else if m["error"] == true { "!! " } else { "" };
                println!("{mark}{}", m["message"].as_str().unwrap_or(""));
            }
        }
        "lan" => {
            let Some(action) = args.get(2) else { bail!("lan ID status|send FILE|upload FILE|print NAME|pause|resume|stop|gcode CMD|nozzle N|bed N") };
            show(&id()?.lan(action, &args[3.min(args.len())..].join(" "))?);
        }
        "describe" => {
            let Some(cfg) = args.get(1) else { bail!("describe PRINTER.CFG [FW-DIR]") };
            let mut hints = nocry_vm_core::cfg::Hints::default();
            let mut fw = None;
            for a in &args[2..] {
                match a.split_once('=') {
                    Some((chip, donor)) if !Path::new(a).exists() => drop(hints.stand_in.insert(chip.to_string(), donor.to_string())),
                    _ => fw = Some(Path::new(a)),
                }
            }
            let (d, guesses) = nocry_vm_core::cfg::describe_with(Path::new(cfg), fw, &hints)?;
            for g in guesses {
                eprintln!("guess: {g}");
            }
            show(&d);
        }
        "console" => console::run(&id()?, args.get(2).map(String::as_str).unwrap_or("console"))?,
        "adb" if args.len() > 2 => {
            use std::io::Write;
            // output and errors as they come, each to its own; the command's exit status is this
            // program's where the daemon tells it (nocry-adbd; android-tools' adbd does not: 0)
            let status = nocry_vm_core::adb::Connection::to(&id()?)?.exec(&args[2..].join(" "), &mut |err, b| {
                let _ = if err { std::io::stderr().write_all(b) } else { std::io::stdout().write_all(b).and_then(|_| std::io::stdout().flush()) };
            })?;
            if let Some(s) = status.filter(|s| *s != 0) {
                std::process::exit(s);
            }
        }
        "adb" => console::run(&id()?, "adb")?,
        "ls" => files::ls(&id()?, args.get(2).map(String::as_str).unwrap_or("/"))?,
        "push" => files::push(&id()?, &args[2.min(args.len())..])?,
        "pull" => files::pull(&id()?, &args[2.min(args.len())..])?,
        "rm" => files::rm(&id()?, &args[2.min(args.len())..])?,
        "mv" => files::mv(&id()?, &args[2.min(args.len())..])?,
        "mkdir" => files::mkdir(&id()?, &args[2.min(args.len())..])?,
        "delete" => id()?.delete()?,
        "run" => nocry_vm_core::runner::run(&id()?)?,
        _ => {
            println!("{USAGE}");
            if !matches!(cmd, "" | "help" | "--help" | "-h") {
                std::process::exit(2);
            }
        }
    }
    Ok(())
}
