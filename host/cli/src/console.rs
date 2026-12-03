//! `scribbler console ID [shell]`: a serial port of a running printer's board in the user's own
//! terminal - its Linux console, or our shell on the board's spare UART where the printer has it.
//!
//! The user's terminal is put into raw mode and is the terminal: what the port says is written
//! to it as it comes. Keys are read as events (crossterm: the same on Linux, macOS and Windows)
//! and sent as a terminal sends them; for that, and to answer what a program on the port asks
//! its terminal, the library's terminal (`term::Engine`) follows along at the same size.

use anyhow::{bail, Context, Result};
use crossterm::event::{self, Event, KeyCode, KeyEventKind, KeyModifiers};
use scribbler_core::machine::Machine;
use scribbler_core::term::{self, Attach, Engine};
use std::io::{Read, Write};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex};
use std::time::Duration;

/// The key that leaves: Ctrl-] (as telnet has it).
const LEAVE: &str = "Ctrl-]";

/// Puts the user's terminal back as it was, however this ends.
struct Raw;

impl Drop for Raw {
    fn drop(&mut self) {
        let mut out = std::io::stdout();
        // out of a full-screen program's screen, colours off, the cursor shown
        let _ = out.write_all(b"\x1b[?1049l\x1b[0m\x1b[?25h\x1b[?1l\x1b>");
        let _ = crossterm::execute!(out, event::DisableBracketedPaste);
        let _ = crossterm::terminal::disable_raw_mode();
        let _ = out.write_all(b"\r\n");
        let _ = out.flush();
    }
}

fn key(code: KeyCode) -> Option<(u32, u32)> {
    Some(match code {
        KeyCode::Enter => (term::KEY_ENTER, 0),
        KeyCode::Tab => (term::KEY_TAB, 0),
        KeyCode::BackTab => (term::KEY_BACKTAB, 0),
        KeyCode::Backspace => (term::KEY_BACKSPACE, 0),
        KeyCode::Esc => (term::KEY_ESCAPE, 0),
        KeyCode::Up => (term::KEY_UP, 0),
        KeyCode::Down => (term::KEY_DOWN, 0),
        KeyCode::Right => (term::KEY_RIGHT, 0),
        KeyCode::Left => (term::KEY_LEFT, 0),
        KeyCode::Home => (term::KEY_HOME, 0),
        KeyCode::End => (term::KEY_END, 0),
        KeyCode::PageUp => (term::KEY_PAGE_UP, 0),
        KeyCode::PageDown => (term::KEY_PAGE_DOWN, 0),
        KeyCode::Insert => (term::KEY_INSERT, 0),
        KeyCode::Delete => (term::KEY_DELETE, 0),
        KeyCode::F(n) if (1..=12).contains(&n) => (term::KEY_F0 + n as u32, 0),
        KeyCode::Char(c) => (0, c as u32),
        _ => return None,
    })
}

pub fn run(m: &Machine, which: &str) -> Result<()> {
    let have = term::terminals(m);
    // a board with one spare UART whose printer was made with adb on it: the shell is adb's
    let which = if which == "shell" && !have.iter().any(|(id, _)| *id == "shell") && scribbler_core::adb::uart_port(m).is_some() {
        eprintln!("this printer's spare UART carries adb, not a shell of its own: this is a shell through adb (the same as `scribbler adb ID`)");
        "adb"
    } else {
        which
    };
    let Some((which, title)) = have.iter().find(|(id, _)| *id == which) else {
        bail!("this printer has no \"{which}\" (it has: {}; the shell is for a printer made with shell=on, on a board with a spare UART)",
              have.iter().map(|(id, _)| *id).collect::<Vec<_>>().join(", "));
    };
    let name = m.name();
    // "adb": not a port of the board's but a shell through the printer's adb service
    let through_adb = *which == "adb";
    let attached = if through_adb {
        // (in the shell protocol where the daemon has it: this terminal's size is told, the end is an exit status)
        let s = scribbler_core::adb::Connection::to(m).and_then(|c| c.shell())?;
        Attach::Open(s, None)
    } else {
        term::attach(m, which, &format!("scribbler console in a terminal (process {})", std::process::id()))
    };
    let port = match attached {
        Attach::Open(s, hold) => (s, hold),
        Attach::Held(who) => bail!("the {which} of \"{name}\" is in use by {who}: the emulator serves one terminal at a time on a port"),
        Attach::Off => bail!("\"{name}\" is not running - or it was started by a scribbler from before its serial ports could be attached to: switch it off and on"),
    };
    let (cols, rows) = crossterm::terminal::size().context("this is not a terminal")?;
    port.0.window(rows, cols);
    println!("{title} of \"{name}\". {LEAVE} leaves; the printer goes on.");
    crossterm::terminal::enable_raw_mode().context("this is not a terminal")?;
    let raw = Raw;
    let mut out = std::io::stdout();
    let _ = crossterm::execute!(out, event::EnableBracketedPaste);
    // an empty screen, so that the library's terminal and this one show the same; then the port's last words
    // (a shell on a raw line sends a line feed alone for a new line: `term::Newlines`)
    let raw_line = term::bare_lf(m, which);
    let mut newlines = term::Newlines::new(raw_line);
    let engine = Arc::new(Mutex::new(Engine::new(rows, cols)));
    engine.lock().unwrap().set_bare_lf(raw_line);
    let before = term::tail(&term::log_file(m, which), 16 * 1024);
    out.write_all(b"\x1b[2J\x1b[H")?;
    out.write_all(&newlines.pass(&before))?;
    out.flush()?;
    engine.lock().unwrap().replay(&before);

    let gone = Arc::new(AtomicBool::new(false));
    let to_port = Arc::new(Mutex::new(port.0.try_clone_box()?));
    {
        let (engine, gone, to_port) = (engine.clone(), gone.clone(), to_port.clone());
        let mut from = port.0.try_clone_box()?;
        std::thread::spawn(move || {
            let mut buf = [0u8; 8192];
            let mut out = std::io::stdout();
            loop {
                let n = match from.read(&mut buf) {
                    Ok(0) | Err(_) => break,
                    Ok(n) => n,
                };
                if out.write_all(&newlines.pass(&buf[..n])).and_then(|_| out.flush()).is_err() {
                    break;
                }
                let answers = engine.lock().unwrap().feed(&buf[..n]);
                if !answers.is_empty() && to_port.lock().unwrap().write_all(&answers).is_err() {
                    break;
                }
            }
            gone.store(true, Ordering::SeqCst);
        });
    }
    let send = |bytes: Vec<u8>| -> bool { bytes.is_empty() || to_port.lock().unwrap().write_all(&bytes).is_ok() };
    let mut left = false;
    while !gone.load(Ordering::SeqCst) {
        if !event::poll(Duration::from_millis(100)).unwrap_or(false) {
            continue;
        }
        // (what cannot be read as an event - an answer of this terminal's to the port's question - is passed over)
        let Ok(ev) = event::read() else { continue };
        let ok = match ev {
            Event::Key(k) if k.kind != KeyEventKind::Release => {
                let ctrl = k.modifiers.contains(KeyModifiers::CONTROL);
                // Ctrl-] is the byte 0x1d, which a terminal also sends for Ctrl-5
                if ctrl && matches!(k.code, KeyCode::Char(']' | '5')) {
                    left = true;
                    break;
                }
                let mut mods = 0;
                if ctrl {
                    mods |= term::CTRL;
                }
                if k.modifiers.contains(KeyModifiers::ALT) {
                    mods |= term::ALT;
                }
                // (a shifted character comes as that character)
                if k.modifiers.contains(KeyModifiers::SHIFT) && !matches!(k.code, KeyCode::Char(_)) {
                    mods |= term::SHIFT;
                }
                match key(k.code) {
                    Some((key, ch)) => send(engine.lock().unwrap().key(key, ch, mods)),
                    None => true,
                }
            }
            Event::Paste(text) => send(engine.lock().unwrap().paste(&text)),
            Event::Resize(cols, rows) => {
                engine.lock().unwrap().resize(rows, cols);
                to_port.lock().unwrap().window(rows, cols);
                true
            }
            _ => true,
        };
        if !ok {
            break;
        }
    }
    let status = port.0.exit_status().map(|s| format!(" (exit status {s})")).unwrap_or_default();
    port.0.shutdown();
    drop(raw);
    drop(port);
    println!("{}", if left { format!("Left the {which} of \"{name}\"; the printer goes on.") } else if through_adb { format!("The shell on \"{name}\" ended{status}.") }
                   else { format!("The {which} of \"{name}\" closed: the printer was switched off.") });
    Ok(())
}
