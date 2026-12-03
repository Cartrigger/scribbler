//! `ls`, `push`, `pull`, `rm`, `mv`, `mkdir`: files on a running printer through its adb service.

use anyhow::{bail, Result};
use scribbler_core::adb::Connection;
use scribbler_core::adbfiles::{self, Answer, Control};
use scribbler_core::machine::Machine;
use std::io::{IsTerminal, Write};
use std::path::PathBuf;
use std::sync::Arc;

fn size(n: u64) -> String {
    match n {
        0..=9999 => format!("{n} B"),
        10_000..=10_239_999 => format!("{:.1} KiB", n as f64 / 1024.0),
        _ => format!("{:.1} MiB", n as f64 / 1048576.0),
    }
}

/// A time of the printer's as "2025-06-19 14:03" (in UTC: the printer's clock, no zone of ours).
fn date(t: i64) -> String {
    let days = t.div_euclid(86400);
    let secs = t.rem_euclid(86400);
    // days since 1970 to a date of the calendar (Howard Hinnant's civil_from_days)
    let z = days + 719468;
    let era = z.div_euclid(146097);
    let doe = z.rem_euclid(146097);
    let yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let (d, m) = (doy - (153 * mp + 2) / 5 + 1, if mp < 10 { mp + 3 } else { mp - 9 });
    let y = yoe + era * 400 + if m <= 2 { 1 } else { 0 };
    format!("{y:04}-{m:02}-{d:02} {:02}:{:02}", secs / 3600, secs % 3600 / 60)
}

pub fn ls(m: &Machine, path: &str) -> Result<()> {
    let c = Connection::to(m)?;
    let mut l = adbfiles::list(&c, path)?;
    l.entries.sort_by(|a, b| a.name.cmp(&b.name));
    for e in &l.entries {
        let target = l.targets.get(&e.name).map(|t| format!(" -> {t}")).unwrap_or_default();
        println!("{} {:>11} {}  {}{}", adbfiles::mode_text(e.mode), e.size, date(e.mtime), e.name, target);
    }
    if let Ok((all, free)) = adbfiles::space(&c, &l.path) {
        eprintln!("{} name(s); {} free of {}", l.entries.len(), size(free), size(all));
    }
    Ok(())
}

/// Copies and says how it goes; an error if something was not copied.
fn copy(names: &[String], skip_existing: bool, work: impl FnOnce(&dyn Fn(&adbfiles::Conflict) -> Answer, &Control) -> Result<()>) -> Result<()> {
    let ctl = Arc::new(Control::new());
    let watcher = {
        let ctl = ctl.clone();
        let live = std::io::stderr().is_terminal();
        std::thread::spawn(move || loop {
            let p = ctl.progress();
            if live && p.phase != "" {
                let ((b, bt), (f, ft)) = (p.bytes(), p.files());
                eprint!("\r\x1b[K{} of {}, file {} of {}  {}", size(b), size(bt), (f + 1).min(ft), ft, p.current.chars().rev().take(50).collect::<Vec<_>>().into_iter().rev().collect::<String>());
                let _ = std::io::stderr().flush();
            }
            if p.phase == "done" {
                if live {
                    eprint!("\r\x1b[K");
                }
                break;
            }
            std::thread::sleep(std::time::Duration::from_millis(150));
        })
    };
    let decide = move |c: &adbfiles::Conflict| {
        if skip_existing {
            Answer::Skip
        } else {
            let _ = c;
            Answer::Overwrite
        }
    };
    let r = work(&decide, &ctl);
    if r.is_err() {
        ctl.cancel();
    }
    // (a copy that could not begin never says "done")
    if r.is_ok() {
        let _ = watcher.join();
    }
    r?;
    let p = ctl.progress();
    for (i, name) in p.items.iter().zip(names) {
        for n in &i.notes {
            eprintln!("note: {n}");
        }
        for e in &i.errors {
            eprintln!("not copied: {e}");
        }
        println!("{name}: {} - {} file(s), {}{}", i.state, i.files, size(i.bytes), if i.skipped > 0 { format!(", {} there already and left", i.skipped) } else { String::new() });
    }
    match (p.path, p.fell_back) {
        ("serial", true) => eprintln!("the files went over the printer's serial line, after the network way broke"),
        ("serial", false) => eprintln!("the files went over the printer's serial line"),
        ("network", _) => eprintln!("the files went over the network (the same adb service as on the serial line)"),
        _ => {}
    }
    if !p.fatal.is_empty() {
        bail!("{}", p.fatal);
    }
    if p.failed() {
        bail!("not everything was copied");
    }
    Ok(())
}

/// The arguments without "-n", and whether it was among them.
fn flags(args: &[String]) -> (Vec<String>, bool) {
    (args.iter().filter(|a| *a != "-n").cloned().collect(), args.iter().any(|a| a == "-n"))
}

pub fn push(m: &Machine, args: &[String]) -> Result<()> {
    let (args, skip) = flags(args);
    let Some((dest, sources)) = args.split_last().filter(|(_, s)| !s.is_empty()) else { bail!("push ID [-n] LOCAL... REMOTE-FOLDER") };
    let c = Connection::to(m)?;
    let paths: Vec<PathBuf> = sources.iter().map(PathBuf::from).collect();
    copy(sources, skip, |decide, ctl| adbfiles::push(&c, &paths, dest, decide, ctl))
}

pub fn pull(m: &Machine, args: &[String]) -> Result<()> {
    let (args, skip) = flags(args);
    let Some((dest, sources)) = args.split_last().filter(|(_, s)| !s.is_empty()) else { bail!("pull ID [-n] REMOTE... LOCAL-FOLDER") };
    let c = Connection::to(m)?;
    copy(sources, skip, |decide, ctl| adbfiles::pull(&c, sources, std::path::Path::new(dest), decide, ctl))
}

pub fn rm(m: &Machine, paths: &[String]) -> Result<()> {
    if paths.is_empty() {
        bail!("rm ID PATH...");
    }
    let c = Connection::to(m)?;
    for p in paths {
        if adbfiles::stat(&c, p)?.is_none() {
            bail!("{p}: not there");
        }
        adbfiles::remove(&c, p)?;
    }
    Ok(())
}

pub fn mv(m: &Machine, args: &[String]) -> Result<()> {
    let [from, to] = args else { bail!("mv ID FROM TO") };
    let c = Connection::to(m)?;
    // into a folder that is there, as mv does
    let into = adbfiles::stat(&c, to)?.is_some_and(|e| e.is_dir());
    let to = if into { adbfiles::join(&adbfiles::clean(to)?, adbfiles::base(&adbfiles::clean(from)?)) } else { to.clone() };
    adbfiles::rename(&c, from, &to)
}

pub fn mkdir(m: &Machine, paths: &[String]) -> Result<()> {
    if paths.is_empty() {
        bail!("mkdir ID PATH...");
    }
    let c = Connection::to(m)?;
    for p in paths {
        adbfiles::mkdir(&c, p)?;
    }
    Ok(())
}
