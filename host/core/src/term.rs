//! A terminal on a serial port of a running printer's board: its Linux console, and on boards
//! that have one our own development shell on the spare UART.
//!
//! The port is a socket the board's emulator serves (`runner::board_args`: a character device
//! that also writes everything the board says to console.log / shell.log). QEMU serves ONE
//! client on such a socket, so whoever attaches first has the port; `attach` says who that is
//! instead of waiting in the queue.
//!
//! The terminal itself - what the escape sequences do to a grid of cells, the scrollback - is
//! the `vt100` crate's; `Engine` wraps it (cells with resolved colours, answers to the
//! questions a program asks its terminal, keys as a terminal sends them). `Session` keeps one
//! `Engine` on one port from a thread of its own; the window paints its cells and sends keys
//! (host/ffi), `scribbler console` uses the same pieces in the user's own terminal. The window's
//! sessions take their port only when asked (`Session::on_request`): until then they show the
//! port's log as the emulator writes it, and the port stays free for others.

use crate::machine::Machine;
use crate::qmp::Stream;
use std::io::{Read, Seek, SeekFrom, Write};
use std::num::NonZeroU16;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{mpsc, Arc, Mutex};
use std::time::Duration;

/// Lines kept above the screen.
pub const SCROLLBACK: usize = 10_000;
/// How much of the port's log is shown when a terminal attaches: the start-up so far.
const LOG_TAIL: u64 = 512 * 1024;

pub const BOLD: u32 = 1;
pub const DIM: u32 = 2;
pub const ITALIC: u32 = 4;
pub const UNDERLINE: u32 = 8;
pub const INVERSE: u32 = 16;
/// the cell holds a character two cells wide; the cell after it is its second half
pub const WIDE: u32 = 32;
pub const WIDE_REST: u32 = 64;
/// the foreground / background is the terminal's own (`fg` / `bg` then mean nothing)
pub const FG_DEFAULT: u32 = 0x100;
pub const BG_DEFAULT: u32 = 0x200;

/// One cell of the grid, as the window gets it: colours are 0xRRGGBB.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq)]
pub struct Cell {
    pub ch: u32,
    pub fg: u32,
    pub bg: u32,
    pub attrs: u32,
}

/// What goes with the cells.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq)]
pub struct View {
    pub rows: u16,
    pub cols: u16,
    pub cursor_row: u16,
    pub cursor_col: u16,
    /// 0 when a program hid it, or while the view is scrolled back
    pub cursor_visible: u8,
    /// a full-screen program has the screen (no scrollback while it has)
    pub alternate: u8,
    pub application_cursor: u8,
    pub bracketed_paste: u8,
    /// lines above the screen, and how many of them the view is scrolled back by
    pub scrollback: u32,
    pub offset: u32,
}

pub const KEY_ENTER: u32 = 1;
pub const KEY_TAB: u32 = 2;
pub const KEY_BACKSPACE: u32 = 3;
pub const KEY_ESCAPE: u32 = 4;
pub const KEY_UP: u32 = 5;
pub const KEY_DOWN: u32 = 6;
pub const KEY_RIGHT: u32 = 7;
pub const KEY_LEFT: u32 = 8;
pub const KEY_HOME: u32 = 9;
pub const KEY_END: u32 = 10;
pub const KEY_PAGE_UP: u32 = 11;
pub const KEY_PAGE_DOWN: u32 = 12;
pub const KEY_INSERT: u32 = 13;
pub const KEY_DELETE: u32 = 14;
pub const KEY_BACKTAB: u32 = 15;
/// F1 is KEY_F0 + 1 ... F12
pub const KEY_F0: u32 = 100;
pub const SHIFT: u32 = 1;
pub const ALT: u32 = 2;
pub const CTRL: u32 = 4;

/// The 16 colours programs name by number (GNOME's set: readable on a dark ground).
const BASE16: [u32; 16] = [0x171421, 0xc01c28, 0x26a269, 0xa2734c, 0x12488b, 0xa347ba, 0x2aa1b3, 0xd0cfcc,
                           0x5e5c64, 0xf66151, 0x33d17a, 0xe9ad0c, 0x2a7bde, 0xc061cb, 0x33c7de, 0xffffff];

/// A colour of the 256: the 16, a 6x6x6 cube, 24 greys.
pub fn indexed(i: u8) -> u32 {
    match i {
        0..=15 => BASE16[i as usize],
        16..=231 => {
            let level = |n: u8| if n == 0 { 0u32 } else { 55 + 40 * n as u32 };
            let i = i - 16;
            level(i / 36) << 16 | level(i / 6 % 6) << 8 | level(i % 6)
        }
        _ => {
            let g = 8 + 10 * (i as u32 - 232);
            g << 16 | g << 8 | g
        }
    }
}

fn colour(c: vt100::Color) -> Option<u32> {
    match c {
        vt100::Color::Default => None,
        vt100::Color::Idx(i) => Some(indexed(i)),
        vt100::Color::Rgb(r, g, b) => Some((r as u32) << 16 | (g as u32) << 8 | b as u32),
    }
}

/// What a program asked its terminal, answered: where the cursor is (how busybox's vi and its
/// shell learn the size of a terminal on a serial line), "are you there", "what are you".
#[derive(Default)]
struct Answers {
    out: Vec<u8>,
}

impl vt100::Callbacks for Answers {
    fn unhandled_csi(&mut self, screen: &mut vt100::Screen, i1: Option<u8>, _i2: Option<u8>, params: &[&[u16]], c: char) {
        let first = params.first().and_then(|p| p.first()).copied().unwrap_or(0);
        match (i1, c, first) {
            (None, 'n', 6) => {
                let (row, col) = screen.cursor_position();
                self.out.extend(format!("\x1b[{};{}R", row + 1, col + 1).bytes());
            }
            (None, 'n', 5) => self.out.extend(b"\x1b[0n"),
            // a VT102, as the Linux console says of itself
            (None, 'c', 0) => self.out.extend(b"\x1b[?6c"),
            (Some(b'>'), 'c', 0) => self.out.extend(b"\x1b[>0;0;0c"),
            _ => {}
        }
    }
}

fn nz(n: u16) -> NonZeroU16 {
    NonZeroU16::new(n.max(1)).unwrap()
}

fn clamp(rows: u16, cols: u16) -> (u16, u16) {
    (rows.clamp(2, 500), cols.clamp(2, 1000))
}

/// For a port whose far end leaves its line raw and sends a line feed alone for a new line (the
/// shell's service on the Creality boards): a carriage return put before each such line feed,
/// as the far end's terminal driver would have done.
#[derive(Default)]
pub struct Newlines {
    pub on: bool,
    after_cr: bool,
}

impl Newlines {
    pub fn new(on: bool) -> Newlines {
        Newlines { on, after_cr: false }
    }

    pub fn pass<'a>(&mut self, bytes: &'a [u8]) -> std::borrow::Cow<'a, [u8]> {
        if !self.on {
            return bytes.into();
        }
        let mut out = Vec::with_capacity(bytes.len() + 16);
        for b in bytes {
            if *b == b'\n' && !self.after_cr {
                out.push(b'\r');
            }
            self.after_cr = *b == b'\r';
            out.push(*b);
        }
        out.into()
    }
}

/// The terminal: bytes in, a grid of cells out.
///
/// The grid does not rearrange its lines when its width changes, so the terminal keeps the last
/// of what it was fed and, at another size, takes it in anew: long lines then wrap at the new
/// width, in the scrollback too. (Not while a full-screen program has the screen: that one
/// draws for the size it believes in, and is left what it drew.)
pub struct Engine {
    parser: vt100::Parser<Answers>,
    newlines: Newlines,
    history: Vec<u8>,
}

impl Engine {
    pub fn new(rows: u16, cols: u16) -> Engine {
        let (rows, cols) = clamp(rows, cols);
        Engine { parser: vt100::Parser::new_with_callbacks(nz(rows), nz(cols), SCROLLBACK, Answers::default()), newlines: Newlines::default(), history: Vec::new() }
    }

    /// Takes in what the port said; returns what the terminal answers to it (see `Answers`).
    pub fn feed(&mut self, bytes: &[u8]) -> Vec<u8> {
        self.history.extend_from_slice(bytes);
        if self.history.len() > 2 * LOG_TAIL as usize {
            // the older half goes, up to the start of a line
            let cut = self.history.len() - LOG_TAIL as usize;
            let cut = cut + self.history[cut..].iter().position(|b| *b == b'\n').map(|p| p + 1).unwrap_or(0);
            self.history.drain(..cut);
        }
        self.process(bytes)
    }

    fn process(&mut self, bytes: &[u8]) -> Vec<u8> {
        // a view scrolled back stays on the lines it shows while new ones arrive below
        let (offset, before) = (self.parser.screen().scrollback(), self.parser.screen().scrollback_len());
        let bytes = self.newlines.pass(bytes);
        self.parser.process(&bytes);
        if offset > 0 {
            let grown = self.parser.screen().scrollback_len().saturating_sub(before);
            self.parser.screen_mut().set_scrollback(offset + grown);
        }
        std::mem::take(&mut self.parser.callbacks_mut().out)
    }

    /// The same for what was said before anybody listened (a log): nothing is answered.
    pub fn replay(&mut self, bytes: &[u8]) {
        self.feed(bytes);
    }

    /// Empty again, at the same size.
    pub fn reset(&mut self) {
        let (rows, cols) = self.size();
        let on = self.newlines.on;
        *self = Engine::new(rows, cols);
        self.newlines.on = on;
    }

    /// Whether a line feed alone starts a new line (see `Newlines`).
    pub fn bare_lf(&self) -> bool {
        self.newlines.on
    }

    /// Says so, and shows what was fed so far anew that way.
    pub fn set_bare_lf(&mut self, on: bool) {
        if self.newlines.on != on {
            self.newlines.on = on;
            let (rows, cols) = self.size();
            self.redraw(rows, cols);
        }
    }

    /// (rows, columns)
    pub fn size(&self) -> (u16, u16) {
        let (r, c) = self.parser.screen().size();
        (r.get(), c.get())
    }

    pub fn resize(&mut self, rows: u16, cols: u16) {
        let (rows, cols) = clamp(rows, cols);
        if (rows, cols) == self.size() {
            return;
        }
        if self.parser.screen().alternate_screen() {
            self.parser.screen_mut().set_size(nz(rows), nz(cols));
        } else {
            self.redraw(rows, cols);
        }
    }

    /// Everything anew from what was fed, at this size.
    fn redraw(&mut self, rows: u16, cols: u16) {
        let history = std::mem::take(&mut self.history);
        self.parser = vt100::Parser::new_with_callbacks(nz(rows), nz(cols), SCROLLBACK, Answers::default());
        self.newlines = Newlines::new(self.newlines.on);
        self.process(&history);
        self.history = history;
    }

    pub fn view(&self) -> View {
        let s = self.parser.screen();
        let (rows, cols) = self.size();
        let (cursor_row, cursor_col) = s.cursor_position();
        View { rows, cols, cursor_row, cursor_col, cursor_visible: (!s.hide_cursor() && s.scrollback() == 0) as u8, alternate: s.alternate_screen() as u8,
               application_cursor: s.application_cursor() as u8, bracketed_paste: s.bracketed_paste() as u8,
               scrollback: s.scrollback_len() as u32, offset: s.scrollback() as u32 }
    }

    fn cell(s: &vt100::Screen, row: u16, col: u16) -> Cell {
        let Some(c) = s.cell(row, col) else { return Cell { ch: ' ' as u32, fg: 0, bg: 0, attrs: FG_DEFAULT | BG_DEFAULT } };
        let mut attrs = 0;
        for (on, bit) in [(c.bold(), BOLD), (c.dim(), DIM), (c.italic(), ITALIC), (c.underline(), UNDERLINE), (c.inverse(), INVERSE),
                          (c.is_wide(), WIDE), (c.is_wide_continuation(), WIDE_REST)] {
            if on {
                attrs |= bit;
            }
        }
        let fg = colour(c.fgcolor()).unwrap_or_else(|| { attrs |= FG_DEFAULT; 0 });
        let bg = colour(c.bgcolor()).unwrap_or_else(|| { attrs |= BG_DEFAULT; 0 });
        // (marks that combine with the character are left out: one code point a cell)
        let ch = if c.is_wide_continuation() { 0 } else { c.contents().chars().next().unwrap_or(' ') as u32 };
        Cell { ch, fg, bg, attrs }
    }

    /// The cells in view, row after row, into `to` (rows * columns of them); false if it is too small.
    pub fn cells(&self, to: &mut [Cell]) -> bool {
        let (rows, cols) = self.size();
        if to.len() < rows as usize * cols as usize {
            return false;
        }
        let s = self.parser.screen();
        for row in 0..rows {
            for col in 0..cols {
                to[row as usize * cols as usize + col as usize] = Engine::cell(s, row, col);
            }
        }
        true
    }

    /// Scrolls the view back to `offset` lines above the screen (0: the screen itself).
    pub fn scroll_to(&mut self, offset: usize) {
        self.parser.screen_mut().set_scrollback(offset);
    }

    /// The text from (line, column) to (line, column), both included, as one copies it out of a
    /// terminal: lines counted from the top of the scrollback (the screen's first row is line
    /// `view().scrollback`), blanks at a line's end dropped, a line the terminal wrapped joined
    /// to its rest.
    pub fn text(&mut self, from: (usize, u16), to: (usize, u16)) -> String {
        let (from, to) = if from <= to { (from, to) } else { (to, from) };
        let (rows, cols) = self.size();
        let s = self.parser.screen_mut();
        let (kept, len) = (s.scrollback(), s.scrollback_len());
        let last = to.0.min(len + rows as usize - 1);
        let mut out = String::new();
        for line in from.0..=last {
            // bring the line into view: as the top row if it is in the scrollback
            s.set_scrollback(len.saturating_sub(line));
            let row = line.saturating_sub(len) as u16;
            let first = if line == from.0 { from.1.min(cols - 1) } else { 0 };
            let end = if line == to.0 { to.1.min(cols - 1) } else { cols - 1 };
            let mut text = String::new();
            for col in first..=end {
                match s.cell(row, col) {
                    Some(c) if c.is_wide_continuation() => {}
                    Some(c) if c.has_contents() => text.push_str(c.contents()),
                    _ => text.push(' '),
                }
            }
            let wrapped = s.row_wrapped(row) && end == cols - 1;
            out.push_str(if wrapped { &text } else { text.trim_end() });
            if line != last && !wrapped {
                out.push('\n');
            }
        }
        s.set_scrollback(kept);
        out
    }

    /// The bytes a terminal sends for a key (`KEY_...`, or 0 and the character `ch`) with
    /// `mods` (SHIFT | ALT | CTRL) held - xterm's, which is what programs on a serial line expect.
    pub fn key(&self, key: u32, ch: u32, mods: u32) -> Vec<u8> {
        encode_key(key, ch, mods, self.parser.screen().application_cursor())
    }

    /// Text pasted in: line ends as the Enter key sends them, and marked as a paste for a
    /// program that asked for the marks.
    pub fn paste(&self, text: &str) -> Vec<u8> {
        let body = text.replace("\r\n", "\r").replace('\n', "\r");
        if self.parser.screen().bracketed_paste() {
            // (the mark that ends a paste must not be in it)
            format!("\x1b[200~{}\x1b[201~", body.replace("\x1b[201~", "")).into_bytes()
        } else {
            body.into_bytes()
        }
    }
}

/// See `Engine::key`.
pub fn encode_key(key: u32, ch: u32, mods: u32, application_cursor: bool) -> Vec<u8> {
    let (shift, alt, ctrl) = (mods & SHIFT != 0, mods & ALT != 0, mods & CTRL != 0);
    // xterm's number for the keys held: 1 + shift 1 + alt 2 + ctrl 4
    let held = 1 + (mods & (SHIFT | ALT | CTRL));
    let esc = |s: String| s.into_bytes();
    let letter = |l: char| match held {
        1 if application_cursor => esc(format!("\x1bO{l}")),
        1 => esc(format!("\x1b[{l}")),
        _ => esc(format!("\x1b[1;{held}{l}")),
    };
    let tilde = |n: u32| if held == 1 { esc(format!("\x1b[{n}~")) } else { esc(format!("\x1b[{n};{held}~")) };
    let with_alt = |mut b: Vec<u8>| {
        if alt {
            b.insert(0, 0x1b);
        }
        b
    };
    match key {
        KEY_ENTER => with_alt(vec![b'\r']),
        KEY_TAB if shift => b"\x1b[Z".to_vec(),
        KEY_TAB => with_alt(vec![b'\t']),
        KEY_BACKTAB => b"\x1b[Z".to_vec(),
        KEY_BACKSPACE => with_alt(vec![if ctrl { 0x08 } else { 0x7f }]),
        KEY_ESCAPE => with_alt(vec![0x1b]),
        KEY_UP => letter('A'),
        KEY_DOWN => letter('B'),
        KEY_RIGHT => letter('C'),
        KEY_LEFT => letter('D'),
        KEY_HOME => letter('H'),
        KEY_END => letter('F'),
        KEY_INSERT => tilde(2),
        KEY_DELETE => tilde(3),
        KEY_PAGE_UP => tilde(5),
        KEY_PAGE_DOWN => tilde(6),
        k if (KEY_F0 + 1..=KEY_F0 + 4).contains(&k) => {
            let l = [b'P', b'Q', b'R', b'S'][(k - KEY_F0 - 1) as usize] as char;
            if held == 1 { esc(format!("\x1bO{l}")) } else { esc(format!("\x1b[1;{held}{l}")) }
        }
        k if (KEY_F0 + 5..=KEY_F0 + 12).contains(&k) => tilde([15, 17, 18, 19, 20, 21, 23, 24][(k - KEY_F0 - 5) as usize]),
        0 => {
            let Some(c) = char::from_u32(ch) else { return Vec::new() };
            let b = if ctrl {
                match c {
                    '@'..='_' => vec![c as u8 & 0x1f],
                    'a'..='z' => vec![c as u8 & 0x1f],
                    ' ' | '2' => vec![0],
                    '3'..='7' => vec![c as u8 - b'3' + 0x1b],
                    '8' | '?' => vec![0x7f],
                    '/' => vec![0x1f],
                    _ => c.to_string().into_bytes(),
                }
            } else {
                c.to_string().into_bytes()
            };
            with_alt(b)
        }
        _ => Vec::new(),
    }
}

// ---- the port

/// That this program has a port: a lock on a file in the printer's directory, gone with the
/// program however it ends, and beside it a note of who that is (a locked file cannot be read
/// by others on Windows).
pub struct Hold {
    _lock: std::fs::File,
    note: PathBuf,
}

impl Hold {
    /// Err: who has it.
    fn take(dir: &Path, which: &str, who: &str) -> Result<Hold, String> {
        let note = dir.join(format!("{which}.holder"));
        let lock = std::fs::OpenOptions::new().create(true).truncate(false).write(true).open(dir.join(format!("{which}.hold")));
        // (a directory that cannot be written to: no arbiter, the port's own queue decides)
        let Ok(lock) = lock else { return Err("a printer directory that cannot be written to".into()) };
        match lock.try_lock() {
            Ok(()) => {
                let _ = std::fs::write(&note, who);
                Ok(Hold { _lock: lock, note })
            }
            Err(_) => Err(std::fs::read_to_string(&note).ok().filter(|s| !s.trim().is_empty()).unwrap_or_else(|| "another scribbler program".into())),
        }
    }
}

impl Drop for Hold {
    fn drop(&mut self) {
        let _ = std::fs::remove_file(&self.note);
    }
}

pub enum Attach {
    /// the printer is off (or was started by a scribbler from before its ports were sockets)
    Off,
    /// somebody else has the port: who
    Held(String),
    Open(Box<dyn Stream>, Option<Hold>),
}

/// The terminals a printer has: ("console", "Console") always, ("shell", "Shell") where its
/// board has a spare UART and the printer was made with our shell on it (`create ... shell=on`).
pub fn terminals(m: &Machine) -> Vec<(&'static str, &'static str)> {
    let mut out = vec![("console", "Console")];
    let s = &m.meta["settings"]["shell"];
    let on = *s == serde_json::Value::Bool(true) || matches!(s.as_str(), Some("on" | "true" | "yes" | "1")) || s.as_i64() == Some(1);
    if on && m.board().is_ok_and(|b| b.shell().is_some()) {
        out.push(("shell", "Shell"));
    }
    // ... and a shell through the printer's adb service, where it was made with that
    if crate::adb::port(m).is_some() {
        out.push(("adb", "adb"));
    }
    out
}

/// Whether new lines on this port come as a line feed alone (`Newlines`): the shell of a board
/// whose service leaves the line raw.
pub fn bare_lf(m: &Machine, which: &str) -> bool {
    which == "shell" && m.board().is_ok_and(|b| b.shell_bare_lf())
}

fn known(which: &str) -> bool {
    matches!(which, "console" | "shell")
}

/// Where everything the port said since the printer's start is written down (nowhere for adb).
pub fn log_file(m: &Machine, which: &str) -> PathBuf {
    if which == "adb" {
        return PathBuf::new();
    }
    m.run_dir().join(format!("{}.log", if known(which) { which } else { "console" }))
}

/// Takes the port for this program, `who` being what others are told has it.
pub fn attach(m: &Machine, which: &str, who: &str) -> Attach {
    if !known(which) {
        return Attach::Off;
    }
    let ends = m.endpoints();
    let Some(end) = ends.find(which) else { return Attach::Off };
    let hold = match Hold::take(&m.dir, which, who) {
        Ok(h) => h,
        Err(holder) => return Attach::Held(holder),
    };
    // A program that is not of this project on the socket (socat, a script): the emulator knows.
    // A second client would be left waiting without a word until the first one goes.
    if let Some(Ok(devices)) = ends.find("pad-qmp").map(|pad| crate::qmp::ask(&pad, "query-chardev", serde_json::Value::Null)) {
        let free = devices.as_array().into_iter().flatten().find(|d| d["label"] == which).map(|d| d["filename"].as_str().unwrap_or("").starts_with("disconnected:"));
        if free == Some(false) {
            return Attach::Held("another program (not scribbler)".into());
        }
    }
    match end.connect() {
        Ok(s) => Attach::Open(s, Some(hold)),
        Err(_) => Attach::Off,
    }
}

/// What a file holds from `from` to `to` (None if it cannot be read).
fn grown(path: &Path, from: u64, to: u64) -> Option<Vec<u8>> {
    let mut f = std::fs::File::open(path).ok()?;
    f.seek(SeekFrom::Start(from)).ok()?;
    let mut out = Vec::new();
    f.take(to - from).read_to_end(&mut out).ok()?;
    Some(out)
}

/// The end of a file, from the start of a line.
pub fn tail(path: &Path, bytes: u64) -> Vec<u8> {
    let Ok(mut f) = std::fs::File::open(path) else { return Vec::new() };
    let len = f.seek(SeekFrom::End(0)).unwrap_or(0);
    let _ = f.seek(SeekFrom::Start(len.saturating_sub(bytes)));
    let mut out = Vec::new();
    let _ = f.read_to_end(&mut out);
    if len > bytes {
        let cut = out.iter().position(|b| *b == b'\n').map(|p| p + 1).unwrap_or(0);
        out.drain(..cut);
    }
    out
}

/// How many bytes at the start of `fresh` are the end of `log` already: what the port said
/// between the moment it was connected to and the moment its log was read is in both.
pub fn overlap(log: &[u8], fresh: &[u8]) -> usize {
    (1..=fresh.len().min(log.len())).rev().find(|k| log[log.len() - k..] == fresh[..*k]).unwrap_or(0)
}

// ---- a terminal kept on a port

/// What goes to the far end, in order: bytes, or the terminal's size (where the far end can be told it).
enum Out {
    Bytes(Vec<u8>),
    Window(u16, u16),
}

pub const STATE_OFF: i32 = 0;
pub const STATE_CONNECTED: i32 = 1;
pub const STATE_HELD: i32 = 2;
/// (a session that attaches on request: `Session::attach` was called and the port is being asked for)
pub const STATE_ATTACHING: i32 = 3;

struct Inner {
    engine: Mutex<Engine>,
    /// goes up with every change of what there is to show
    generation: AtomicU64,
    state: Mutex<(i32, String)>,
    closed: AtomicBool,
    out: Mutex<Option<mpsc::Sender<Out>>>,
    stream: Mutex<Option<Box<dyn Stream>>>,
    /// adb's shell was left ("exit") while the connection lives: no new one until asked (`Session::again`)
    ended: Arc<AtomicBool>,
    /// something was connected here before (a port without a log then keeps its screen)
    was_connected: AtomicBool,
    /// Attach on request (the window's Console and Shell): the port is asked for only after
    /// `Session::attach`, once; a refusal, a printer that is off, a connection that ends or
    /// `Session::detach` leave it alone again until the next `attach`. Otherwise (adb's shell)
    /// the port is asked for again and again for as long as the session lives.
    on_request: bool,
    /// the port is wanted (always, for a session that is not `on_request`)
    want: AtomicBool,
    /// something changed that the session's thread should not sleep through
    kick: AtomicBool,
}

impl Inner {
    fn set_state(&self, state: i32, who: &str) {
        let mut s = self.state.lock().unwrap();
        if s.0 != state || s.1 != who {
            *s = (state, who.to_string());
            self.generation.fetch_add(1, Ordering::SeqCst);
        }
    }

    fn nap(&self, ms: u64) {
        let mut left = ms;
        while left > 0 && !self.closed.load(Ordering::SeqCst) && !self.kick.load(Ordering::SeqCst) {
            std::thread::sleep(Duration::from_millis(left.min(100)));
            left = left.saturating_sub(100);
        }
    }

    /// While nobody is connected: what the log says, followed as it grows (the emulator writes
    /// it whether a terminal is on the port or not), anew when it is a new one.
    fn show_log(&self, log: &Path, shown: &mut Option<u64>) {
        // (a terminal without a log - adb's - keeps what it showed last)
        if log.as_os_str().is_empty() {
            return;
        }
        let len = std::fs::metadata(log).map(|m| m.len()).unwrap_or(0);
        if *shown == Some(len) {
            return;
        }
        let more = match *shown {
            Some(was) if was < len && len - was <= LOG_TAIL => grown(log, was, len),
            _ => None,
        };
        let mut e = self.engine.lock().unwrap();
        match more {
            Some(bytes) => e.replay(&bytes),
            None => {
                e.reset();
                e.replay(&tail(log, LOG_TAIL));
            }
        }
        drop(e);
        *shown = Some(len);
        self.generation.fetch_add(1, Ordering::SeqCst);
    }

    fn connected(&self, mut s: Box<dyn Stream>, log: &Path) -> std::io::Result<()> {
        let mut w = s.try_clone_box()?;
        *self.stream.lock().unwrap() = Some(s.try_clone_box()?);
        // let go of before it was had (`Session::detach` found no stream to end yet)
        if !self.want.load(Ordering::SeqCst) {
            return Ok(());
        }
        // the start-up so far, then what comes; what arrived in between is in both
        let before = tail(log, LOG_TAIL);
        {
            let mut e = self.engine.lock().unwrap();
            if !log.as_os_str().is_empty() {
                e.reset();
                e.replay(&before);
            } else if self.was_connected.load(Ordering::SeqCst) {
                // no log to show anew (adb): what the last shell showed stays, under a line. Its
                // modes do not: out of the alternate screen, colours off, cursor shown, keys and paste plain.
                // (leaving the alternate screen also puts the cursor where it was on entering: only when in it)
                if e.parser.screen().alternate_screen() {
                    e.feed(b"\x1b[?1049l");
                }
                e.feed(b"\x1b[0m\x1b[?25h\x1b[?1l\x1b[?2004l\r\n\x1b[2m\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80 a new shell \xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\x1b[0m\r\n");
            }
        }
        self.was_connected.store(true, Ordering::SeqCst);
        let mut buf = vec![0u8; 16384];
        s.set_timeout(Some(Duration::from_millis(60)))?;
        let first = s.read(&mut buf);
        s.set_timeout(None)?;
        let (tx, rx) = mpsc::channel::<Out>();
        // writes on a thread of their own: a board that does not take its input (held, or busy)
        // must not hold up whoever types
        std::thread::spawn(move || {
            while let Ok(out) = rx.recv() {
                match out {
                    Out::Bytes(bytes) => {
                        if w.write_all(&bytes).and_then(|_| w.flush()).is_err() {
                            break;
                        }
                    }
                    Out::Window(rows, cols) => w.window(rows, cols),
                }
            }
        });
        // the far end learns the terminal's size, where it can (adb's shell protocol), first thing
        // (with the sender in place under its lock: a resize meanwhile is told after this)
        {
            let mut out = self.out.lock().unwrap();
            *out = Some(tx.clone());
            let (rows, cols) = self.engine.lock().unwrap().size();
            let _ = tx.send(Out::Window(rows, cols));
        }
        self.set_state(STATE_CONNECTED, "");
        self.generation.fetch_add(1, Ordering::SeqCst);
        let take = |bytes: &[u8]| {
            let answers = self.engine.lock().unwrap().feed(bytes);
            if !answers.is_empty() {
                let _ = tx.send(Out::Bytes(answers));
            }
            self.generation.fetch_add(1, Ordering::SeqCst);
        };
        match first {
            Ok(0) => return Ok(()),
            Ok(n) => {
                let skip = overlap(&before, &buf[..n]);
                take(&buf[skip..n]);
            }
            Err(e) if matches!(e.kind(), std::io::ErrorKind::WouldBlock | std::io::ErrorKind::TimedOut) => {}
            Err(e) => return Err(e),
        }
        loop {
            let n = s.read(&mut buf)?;
            if n == 0 || self.closed.load(Ordering::SeqCst) {
                return Ok(());
            }
            take(&buf[..n]);
        }
    }
}

/// A terminal kept on a port: connected whenever the port can be had, showing its log when not.
pub struct Session(Arc<Inner>);

impl Session {
    /// `attach` is asked for the port again and again until it gives it; `log` is the port's log.
    pub fn open(attach: impl Fn() -> Attach + Send + 'static, log: PathBuf) -> Session {
        Session::open_with(attach, log, Arc::new(AtomicBool::new(false)), false)
    }

    /// As `open`, but the port is asked for only when `attach` is called (see `Inner::on_request`);
    /// until then, and between, the session shows the port's log as it grows.
    pub fn on_request(attach: impl Fn() -> Attach + Send + 'static, log: PathBuf) -> Session {
        Session::open_with(attach, log, Arc::new(AtomicBool::new(false)), true)
    }

    fn open_with(attach: impl Fn() -> Attach + Send + 'static, log: PathBuf, ended: Arc<AtomicBool>, on_request: bool) -> Session {
        let inner = Arc::new(Inner { engine: Mutex::new(Engine::new(24, 80)), generation: AtomicU64::new(1), state: Mutex::new((STATE_OFF, String::new())),
                                     closed: AtomicBool::new(false), out: Mutex::new(None), stream: Mutex::new(None), ended, was_connected: AtomicBool::new(false),
                                     on_request, want: AtomicBool::new(!on_request), kick: AtomicBool::new(false) });
        let me = inner.clone();
        std::thread::spawn(move || {
            let mut shown = None;
            while !me.closed.load(Ordering::SeqCst) {
                me.kick.store(false, Ordering::SeqCst);
                if !me.want.load(Ordering::SeqCst) {
                    // left alone: the port's log as it comes, and the state as it was left
                    me.show_log(&log, &mut shown);
                    me.nap(400);
                    continue;
                }
                if me.on_request {
                    me.set_state(STATE_ATTACHING, "");
                }
                match attach() {
                    Attach::Open(s, hold) => {
                        let _ = me.connected(s, &log);
                        *me.out.lock().unwrap() = None;
                        if let Some(s) = me.stream.lock().unwrap().take() {
                            s.shutdown();
                        }
                        drop(hold);
                        shown = None;
                        if me.on_request {
                            // let go: when asked (detach), or the far end went (the printer stopped)
                            let asked = !me.want.swap(false, Ordering::SeqCst);
                            me.set_state(STATE_OFF, if asked { "" } else { "the connection ended (the printer stopped or restarted)" });
                            continue;
                        }
                        me.set_state(STATE_OFF, "");
                        me.nap(300);
                    }
                    Attach::Held(who) => {
                        if me.on_request {
                            me.want.store(false, Ordering::SeqCst);
                        }
                        me.set_state(STATE_HELD, &who);
                        me.show_log(&log, &mut shown);
                        me.nap(1000);
                    }
                    Attach::Off => {
                        if me.on_request {
                            me.want.store(false, Ordering::SeqCst);
                        }
                        me.set_state(STATE_OFF, if me.on_request { "nothing to attach to: the printer is off, or was started before its ports were sockets" } else { "" });
                        me.show_log(&log, &mut shown);
                        me.nap(400);
                    }
                }
            }
        });
        Session(inner)
    }

    /// The terminal `which` ("console", "shell") of the printer `id`: its log, and the port
    /// itself only when asked (`attach`) - QEMU serves one client a port, and a terminal that took
    /// it by itself would keep `scribbler console` and scripts off it.
    pub fn of(id: &str, which: &str, who: &str) -> Session {
        let (id, which, who) = (id.to_string(), which.to_string(), who.to_string());
        let log = Machine::open(&id).map(|m| log_file(&m, &which)).unwrap_or_default();
        let raw = Machine::open(&id).is_ok_and(|m| bare_lf(&m, &which));
        let s = Session::on_request(move || Machine::open(&id).map(|m| attach(&m, &which, &who)).unwrap_or(Attach::Off), log);
        s.set_bare_lf(raw);
        s
    }

    /// Says whether a line feed alone starts a new line on this port (`Engine::set_bare_lf`).
    pub fn set_bare_lf(&self, on: bool) {
        self.change(|e| e.set_bare_lf(on));
    }

    /// A shell through a printer's adb service, on the window's connection to it: one with
    /// each new connection. When the shell is left ("exit") and the connection is still there,
    /// no other is opened until asked (`ended`, `again`).
    pub fn on_adb(link: std::sync::Arc<crate::adb::Link>) -> Session {
        let ended = Arc::new(AtomicBool::new(false));
        let (over, had) = (ended.clone(), AtomicBool::new(false));
        Session::open_with(move || {
            let Some(c) = link.connection() else {
                had.store(false, Ordering::SeqCst);
                over.store(false, Ordering::SeqCst);
                return Attach::Off;
            };
            // asked again after a shell, and the connection is still there: the shell ended by itself
            if had.swap(false, Ordering::SeqCst) {
                over.store(true, Ordering::SeqCst);
            }
            if over.load(Ordering::SeqCst) {
                return Attach::Off;
            }
            // (in the shell protocol where the daemon has it: the window's size is told, the end is an exit status)
            match c.shell() {
                Ok(s) => {
                    had.store(true, Ordering::SeqCst);
                    Attach::Open(s, None)
                }
                Err(_) => Attach::Off,
            }
        }, PathBuf::new(), ended, false)
    }

    /// Asks for the port (a session made `on_request`): once; `state` says how that went.
    pub fn attach(&self) {
        self.0.want.store(true, Ordering::SeqCst);
        self.0.kick.store(true, Ordering::SeqCst);
    }

    /// Lets go of the port, or does not take it if it was being asked for.
    pub fn detach(&self) {
        self.0.want.store(false, Ordering::SeqCst);
        self.0.kick.store(true, Ordering::SeqCst);
        if let Some(s) = self.0.stream.lock().unwrap().as_ref() {
            s.shutdown();
        }
    }

    /// adb's shell ended while its connection lives; `again` opens another.
    pub fn ended(&self) -> bool {
        self.0.ended.load(Ordering::SeqCst)
    }

    pub fn again(&self) {
        self.0.ended.store(false, Ordering::SeqCst);
    }

    pub fn generation(&self) -> u64 {
        self.0.generation.load(Ordering::SeqCst)
    }

    /// (STATE_..., who has the port when it is held by another; in STATE_OFF, for a session
    /// that attaches on request, why the last attach did not get it or ended, if it did not end by `detach`)
    pub fn state(&self) -> (i32, String) {
        self.0.state.lock().unwrap().clone()
    }

    /// Does something with the terminal (its cells, its size, its scrollback).
    pub fn with<T>(&self, f: impl FnOnce(&mut Engine) -> T) -> T {
        f(&mut self.0.engine.lock().unwrap())
    }

    /// As `with`, for something that changes what there is to show.
    pub fn change<T>(&self, f: impl FnOnce(&mut Engine) -> T) -> T {
        let r = self.with(f);
        self.0.generation.fetch_add(1, Ordering::SeqCst);
        r
    }

    /// Bytes to the port; false when it is not connected.
    pub fn write(&self, bytes: &[u8]) -> bool {
        if bytes.is_empty() {
            return true;
        }
        let sent = self.0.out.lock().unwrap().as_ref().is_some_and(|tx| tx.send(Out::Bytes(bytes.to_vec())).is_ok());
        if sent && self.with(|e| e.view().offset) != 0 {
            // typing brings the screen back
            self.change(|e| e.scroll_to(0));
        }
        sent
    }

    /// A new size of the terminal; the far end is told where it can be (adb's shell protocol).
    pub fn resize(&self, rows: u16, cols: u16) {
        let changed = self.change(|e| {
            let was = e.size();
            e.resize(rows, cols);
            Some(e.size()).filter(|now| *now != was)
        });
        if let Some((rows, cols)) = changed {
            if let Some(tx) = self.0.out.lock().unwrap().as_ref() {
                let _ = tx.send(Out::Window(rows, cols));
            }
        }
    }

    pub fn key(&self, key: u32, ch: u32, mods: u32) -> bool {
        let bytes = self.with(|e| e.key(key, ch, mods));
        self.write(&bytes)
    }

    pub fn paste(&self, text: &str) -> bool {
        let bytes = self.with(|e| e.paste(text));
        self.write(&bytes)
    }

    pub fn close(&self) {
        self.0.closed.store(true, Ordering::SeqCst);
        *self.0.out.lock().unwrap() = None;
        if let Some(s) = self.0.stream.lock().unwrap().as_ref() {
            s.shutdown();
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::net::{TcpListener, TcpStream};
    use std::time::Instant;

    fn row(e: &Engine, row: usize) -> String {
        let (rows, cols) = e.size();
        let mut cells = vec![Cell::default(); rows as usize * cols as usize];
        assert!(e.cells(&mut cells));
        cells[row * cols as usize..(row + 1) * cols as usize].iter().filter_map(|c| char::from_u32(c.ch).filter(|_| c.ch != 0)).collect::<String>().trim_end().to_string()
    }

    fn cell(e: &Engine, row: usize, col: usize) -> Cell {
        let (rows, cols) = e.size();
        let mut cells = vec![Cell::default(); rows as usize * cols as usize];
        e.cells(&mut cells);
        cells[row * cols as usize + col]
    }

    #[test]
    fn escape_sequences_reach_the_cells() {
        let mut e = Engine::new(5, 20);
        assert!(e.feed(b"plain \x1b[1;31mred\x1b[0m \x1b[4;7;38;5;46mgreen\x1b[0m\r\n\x1b[38;2;1;2;3;48;2;4;5;6mx\x1b[m\xe4\xb8\xad!").is_empty());
        assert_eq!((row(&e, 0), row(&e, 1)), ("plain red green".to_string(), "x中!".to_string()));
        assert_eq!(cell(&e, 0, 0), Cell { ch: 'p' as u32, fg: 0, bg: 0, attrs: FG_DEFAULT | BG_DEFAULT });
        assert_eq!(cell(&e, 0, 6), Cell { ch: 'r' as u32, fg: 0xc01c28, bg: 0, attrs: BOLD | BG_DEFAULT });
        assert_eq!(cell(&e, 0, 10), Cell { ch: 'g' as u32, fg: 0x00ff00, bg: 0, attrs: UNDERLINE | INVERSE | BG_DEFAULT });
        assert_eq!(cell(&e, 1, 0), Cell { ch: 'x' as u32, fg: 0x010203, bg: 0x040506, attrs: 0 });
        // a character two cells wide, and its second half
        assert_eq!((cell(&e, 1, 1).attrs & WIDE, cell(&e, 1, 2).attrs & WIDE_REST, cell(&e, 1, 2).ch, cell(&e, 1, 3).ch), (WIDE, WIDE_REST, 0, '!' as u32));
        let v = e.view();
        assert_eq!((v.rows, v.cols, v.cursor_row, v.cursor_col, v.cursor_visible, v.alternate), (5, 20, 1, 4, 1, 0));
        // the 256 colours: the cube's corners and the greys
        assert_eq!((indexed(16), indexed(21), indexed(231), indexed(232), indexed(255)), (0, 0x0000ff, 0xffffff, 0x080808, 0xeeeeee));
        // a full-screen program: its own screen, the cursor where it puts it or hidden, and back
        e.feed(b"\x1b[?1049h\x1b[2J\x1b[3;5Hvi\x1b[?25l\x1b[?1h");
        let v = e.view();
        assert_eq!((v.alternate, v.cursor_visible, v.application_cursor, row(&e, 2)), (1, 0, 1, "    vi".to_string()));
        e.feed(b"\x1b[?1049l\x1b[?25h\x1b[?1l");
        assert_eq!((e.view().alternate, row(&e, 0)), (0, "plain red green".to_string()));
    }

    #[test]
    fn a_line_feed_alone() {
        // a raw line: without help the text walks off to the right
        let mut e = Engine::new(5, 20);
        e.feed(b"one\ntwo\r\nthree");
        assert_eq!((row(&e, 0), row(&e, 1), row(&e, 2)), ("one".to_string(), "   two".to_string(), "three".to_string()));
        // said afterwards: what was fed is shown anew
        e.set_bare_lf(true);
        assert_eq!((row(&e, 0), row(&e, 1), row(&e, 2)), ("one".to_string(), "two".to_string(), "three".to_string()));
        e.reset();
        // (a carriage return and its line feed may come in two pieces)
        e.feed(b"one\ntwo\r");
        e.feed(b"\nthree\n");
        assert_eq!((row(&e, 0), row(&e, 1), row(&e, 2), e.view().cursor_col), ("one".to_string(), "two".to_string(), "three".to_string(), 0));
        e.reset();
        assert!(e.bare_lf());
        assert_eq!(&*Newlines::new(false).pass(b"a\nb"), b"a\nb");
        assert_eq!(&*Newlines::new(true).pass(b"a\nb\r\nc\n\n"), b"a\r\nb\r\nc\r\n\r\n");
    }

    #[test]
    fn questions_are_answered() {
        let mut e = Engine::new(24, 80);
        // how busybox learns the size of a terminal on a serial line: go as far as there is, ask where that was
        assert_eq!(e.feed(b"\x1b[999;999H\x1b[6n"), b"\x1b[24;80R");
        e.resize(40, 132);
        assert_eq!(e.feed(b"\x1b[H\x1b[999;999H\x1b[6n\x1b[5n\x1b[c"), b"\x1b[40;132R\x1b[0n\x1b[?6c");
        // what was said before anybody listened is not answered
        e.replay(b"\x1b[6n");
        assert!(e.feed(b"x").is_empty());
    }

    #[test]
    fn scrollback_and_copying() {
        let mut e = Engine::new(4, 10);
        for n in 0..20 {
            e.feed(format!("line {n}\r\n").as_bytes());
        }
        let v = e.view();
        assert_eq!((v.scrollback, v.offset, row(&e, 0), row(&e, 2)), (17, 0, "line 17".to_string(), "line 19".to_string()));
        e.scroll_to(17);
        assert_eq!((e.view().offset, e.view().cursor_visible, row(&e, 0)), (17, 0, "line 0".to_string()));
        e.scroll_to(1000);
        assert_eq!(e.view().offset, 17);
        // new lines arrive below a view scrolled back: it stays on its lines
        e.scroll_to(5);
        assert_eq!(row(&e, 0), "line 12");
        e.feed(b"more\r\nand more\r\n");
        assert_eq!((e.view().offset, e.view().scrollback, row(&e, 0)), (7, 19, "line 12".to_string()));
        // text by lines counted from the top of the scrollback; the view is left where it was
        assert_eq!(e.text((0, 0), (1, 3)), "line 0\nline");
        assert_eq!(e.text((19, 2), (21, 9)), "ne 19\nmore\nand more");
        assert_eq!(e.text((1, 5), (0, 5)), "0\nline 1");
        assert_eq!(e.view().offset, 7);
        // a long line the terminal wrapped is one line again when copied
        let mut e = Engine::new(4, 10);
        e.feed(b"0123456789abcdef\r\nnext");
        assert_eq!(e.text((0, 0), (1, 9)), "0123456789abcdef");
        assert_eq!(e.text((0, 8), (2, 9)), "89abcdef\nnext");
        // another size: the cells follow, and the long line is whole again where there is room for it
        e.resize(6, 30);
        assert_eq!((e.size(), e.view().rows, e.view().cols), ((6, 30), 6, 30));
        assert_eq!((row(&e, 0), row(&e, 1)), ("0123456789abcdef".to_string(), "next".to_string()));
        e.resize(6, 8);
        assert_eq!((row(&e, 0), row(&e, 1), row(&e, 2)), ("01234567".to_string(), "89abcdef".to_string(), "next".to_string()));
        // a full-screen program keeps what it drew
        e.feed(b"\x1b[?1049h\x1b[2J\x1b[1;1Htop of vi");
        e.resize(6, 30);
        assert_eq!((e.size(), row(&e, 0)), ((6, 30), "top of v".to_string()));
        e.feed(b"\x1b[?1049l");
        let mut small = vec![Cell::default(); 10];
        assert!(!e.cells(&mut small));
    }

    #[test]
    fn keys_as_a_terminal_sends_them() {
        let k = |key, ch: char, mods| String::from_utf8_lossy(&encode_key(key, ch as u32, mods, false)).to_string();
        assert_eq!((k(KEY_ENTER, ' ', 0), k(KEY_TAB, ' ', 0), k(KEY_TAB, ' ', SHIFT), k(KEY_BACKSPACE, ' ', 0), k(KEY_ESCAPE, ' ', 0)),
                   ("\r".into(), "\t".into(), "\x1b[Z".into(), "\x7f".into(), "\x1b".into()));
        assert_eq!((k(KEY_UP, ' ', 0), k(KEY_LEFT, ' ', CTRL), k(KEY_END, ' ', SHIFT), k(KEY_HOME, ' ', 0)), ("\x1b[A".into(), "\x1b[1;5D".into(), "\x1b[1;2F".into(), "\x1b[H".into()));
        assert_eq!((k(KEY_DELETE, ' ', 0), k(KEY_PAGE_UP, ' ', 0), k(KEY_PAGE_DOWN, ' ', ALT), k(KEY_INSERT, ' ', 0)), ("\x1b[3~".into(), "\x1b[5~".into(), "\x1b[6;3~".into(), "\x1b[2~".into()));
        assert_eq!((k(KEY_F0 + 1, ' ', 0), k(KEY_F0 + 4, ' ', SHIFT), k(KEY_F0 + 5, ' ', 0), k(KEY_F0 + 12, ' ', CTRL)), ("\x1bOP".into(), "\x1b[1;2S".into(), "\x1b[15~".into(), "\x1b[24;5~".into()));
        assert_eq!((k(0, 'c', CTRL), k(0, 'C', CTRL), k(0, ']', CTRL), k(0, ' ', CTRL), k(0, 'x', ALT), k(0, 'd', CTRL | ALT), k(0, 'é', 0)),
                   ("\x03".into(), "\x03".into(), "\x1d".into(), "\0".into(), "\x1bx".into(), "\x1b\x04".into(), "é".into()));
        // a program that asked for the cursor keys' other form (vi, top) gets it
        let mut e = Engine::new(5, 20);
        assert_eq!(e.key(KEY_UP, 0, 0), b"\x1b[A");
        e.feed(b"\x1b[?1h");
        assert_eq!((e.key(KEY_UP, 0, 0), e.key(KEY_HOME, 0, 0), e.key(KEY_UP, 0, SHIFT)), (b"\x1bOA".to_vec(), b"\x1bOH".to_vec(), b"\x1b[1;2A".to_vec()));
        // pasted text: Enter for a line's end, and the marks where a program asked for them
        assert_eq!(e.paste("a\nb\r\nc"), b"a\rb\rc");
        e.feed(b"\x1b[?2004h");
        assert_eq!(e.paste("a\nb"), b"\x1b[200~a\rb\x1b[201~");
    }

    #[test]
    fn what_is_in_the_log_and_on_the_line() {
        assert_eq!(overlap(b"boot ... login: ", b"in: root"), 4);
        assert_eq!(overlap(b"abc", b"xyz"), 0);
        assert_eq!(overlap(b"", b"xyz"), 0);
        assert_eq!(overlap(b"abc", b"abc"), 3);
        let f = std::env::temp_dir().join(format!("scribbler-term-tail-{}", std::process::id()));
        std::fs::write(&f, b"first line\nsecond line\nthird").unwrap();
        assert_eq!(tail(&f, 1000), b"first line\nsecond line\nthird");
        assert_eq!(tail(&f, 14), b"second line\nthird".to_vec().split_off(12));
        assert_eq!(tail(&f, 20), b"second line\nthird");
        let _ = std::fs::remove_file(f);
    }

    #[test]
    fn one_holder_of_a_port() {
        let dir = std::env::temp_dir().join(format!("scribbler-term-hold-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let first = Hold::take(&dir, "console", "the first window").ok().expect("free");
        assert_eq!(Hold::take(&dir, "console", "a second").err().as_deref(), Some("the first window"));
        // the other port is another matter
        assert!(Hold::take(&dir, "shell", "a second").is_ok());
        drop(first);
        // A lock goes with its open file, and a process another test is starting at this very
        // moment shares that until it has started its program (which closes it): free again in
        // a moment, not necessarily at once.
        until("the port free again", || Hold::take(&dir, "console", "a second").is_ok());
        let _ = std::fs::remove_dir_all(dir);
    }

    fn until(what: &str, mut ready: impl FnMut() -> bool) {
        let end = Instant::now() + Duration::from_secs(10);
        while !ready() {
            assert!(Instant::now() < end, "never: {what}");
            std::thread::sleep(Duration::from_millis(20));
        }
    }

    fn read_some(s: &mut TcpStream, n: usize) -> Vec<u8> {
        let mut b = vec![0u8; n];
        s.read_exact(&mut b).unwrap();
        b
    }

    /// A port that is a socket of this test's, as the emulator's is: the session shows the log
    /// while there is nothing to connect to, then the log and what comes, answers the port's
    /// questions, sends keys, and takes the port up again after it went away.
    #[test]
    fn a_session_on_a_socket() {
        let dir = std::env::temp_dir().join(format!("scribbler-term-session-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let log = dir.join("console.log");
        std::fs::write(&log, b"U-Boot\r\nStarting kernel\r\n").unwrap();
        let listener = TcpListener::bind(("127.0.0.1", 0)).unwrap();
        let port = listener.local_addr().unwrap().port();
        let (up, held) = (Arc::new(AtomicBool::new(false)), Arc::new(AtomicBool::new(false)));
        let (up2, held2) = (up.clone(), held.clone());
        let s = Session::open(move || {
            if held2.load(Ordering::SeqCst) {
                return Attach::Held("scribbler console (another terminal)".into());
            }
            if !up2.load(Ordering::SeqCst) {
                return Attach::Off;
            }
            match TcpStream::connect(("127.0.0.1", port)) {
                Ok(s) => Attach::Open(Box::new(s), None),
                Err(_) => Attach::Off,
            }
        }, log.clone());
        let line = |n: usize| s.with(|e| row(e, n));
        // off: the last log
        until("the log is shown", || line(1) == "Starting kernel");
        assert_eq!((s.state(), line(0)), ((STATE_OFF, String::new()), "U-Boot".to_string()));
        assert!(!s.write(b"x"));
        // held by another: said so, the log still shown
        held.store(true, Ordering::SeqCst);
        until("held", || s.state().0 == STATE_HELD);
        assert_eq!(s.state().1, "scribbler console (another terminal)");
        held.store(false, Ordering::SeqCst);
        // the printer comes up: the log so far, then the line; what is in both is shown once
        std::fs::write(&log, b"U-Boot\r\nStarting kernel\r\nlogin: ").unwrap();
        up.store(true, Ordering::SeqCst);
        let (mut port_end, _) = listener.accept().unwrap();
        port_end.write_all(b"login: ").unwrap();
        until("connected", || s.state().0 == STATE_CONNECTED);
        port_end.write_all(b"\x1b[32mok\x1b[0m\x1b[6n").unwrap();
        until("the line's text is shown", || line(2) == "login: ok");
        assert_eq!((line(0), line(1), s.with(|e| cell(e, 2, 7).fg)), ("U-Boot".to_string(), "Starting kernel".to_string(), 0x26a269));
        // the question is answered on the line, and keys go out on it
        assert_eq!(read_some(&mut port_end, 7), b"\x1b[3;10R");
        let g = s.generation();
        assert!(s.key(0, 'l' as u32, 0) && s.key(KEY_ENTER, 0, 0) && s.key(KEY_UP, 0, 0) && s.paste("a\nb"));
        assert_eq!(read_some(&mut port_end, 8), b"l\r\x1b[Aa\rb");
        port_end.write_all(b"\r\nmore").unwrap();
        until("more is shown", || line(3) == "more");
        assert!(s.generation() > g);
        // a size of the window's; typing brings a view scrolled back to the screen again
        s.change(|e| e.resize(3, 40));
        assert_eq!(s.with(|e| e.size()), (3, 40));
        s.change(|e| e.scroll_to(1));
        assert_eq!(s.with(|e| e.view().offset), 1);
        assert!(s.write(b"q"));
        assert_eq!((s.with(|e| e.view().offset), read_some(&mut port_end, 1)), (0, b"q".to_vec()));
        // the printer is switched off and on again: the new start's log, and the port anew
        drop(port_end);
        until("off", || s.state().0 == STATE_OFF);
        std::fs::write(&log, b"second start\r\n").unwrap();
        let (mut port_end, _) = listener.accept().unwrap();
        until("connected again", || s.state().0 == STATE_CONNECTED);
        port_end.write_all(b"# ").unwrap();
        until("the new start is shown", || line(1) == "#");
        assert_eq!((line(0), s.with(|e| e.size())), ("second start".to_string(), (3, 40)));
        s.close();
        until("the port is let go", || {
            let _ = port_end.set_read_timeout(Some(Duration::from_millis(50)));
            matches!(port_end.read(&mut [0u8; 8]), Ok(0))
        });
        let _ = std::fs::remove_dir_all(dir);
    }

    /// A session that attaches on request: the log as it grows and nobody on the port until
    /// asked; then the port; let go of when asked, when the far end goes, and not asked for
    /// again by itself after any of those or after a refusal.
    #[test]
    fn a_session_attached_on_request() {
        let dir = std::env::temp_dir().join(format!("scribbler-term-request-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let log = dir.join("console.log");
        std::fs::write(&log, b"U-Boot\r\n").unwrap();
        let listener = TcpListener::bind(("127.0.0.1", 0)).unwrap();
        listener.set_nonblocking(true).unwrap();
        let port = listener.local_addr().unwrap().port();
        let (held, asked) = (Arc::new(AtomicBool::new(false)), Arc::new(AtomicU64::new(0)));
        let (held2, asked2) = (held.clone(), asked.clone());
        let s = Session::on_request(move || {
            asked2.fetch_add(1, Ordering::SeqCst);
            if held2.load(Ordering::SeqCst) {
                return Attach::Held("scribbler console (another terminal)".into());
            }
            match TcpStream::connect(("127.0.0.1", port)) {
                Ok(s) => Attach::Open(Box::new(s), None),
                Err(_) => Attach::Off,
            }
        }, log.clone());
        let line = |n: usize| s.with(|e| row(e, n));
        let accept = || {
            let mut got = None;
            until("a client on the port", || { got = listener.accept().ok(); got.is_some() });
            let (c, _) = got.unwrap();
            c.set_nonblocking(false).unwrap();
            c
        };
        // left alone: the log, followed as it grows, and nobody asks for the port
        until("the log is shown", || line(0) == "U-Boot");
        std::fs::OpenOptions::new().append(true).open(&log).unwrap().write_all(b"Starting kernel\r\n").unwrap();
        until("the log's new lines are shown", || line(1) == "Starting kernel");
        std::thread::sleep(Duration::from_millis(600));
        assert_eq!((asked.load(Ordering::SeqCst), s.state().0), (0, STATE_OFF));
        assert!(listener.accept().is_err());
        assert!(!s.write(b"x"));
        // asked: attached; let go of when asked
        s.attach();
        let mut port_end = accept();
        until("connected", || s.state().0 == STATE_CONNECTED);
        assert!(s.write(b"x"));
        assert_eq!(read_some(&mut port_end, 1), b"x");
        s.detach();
        until("let go", || s.state() == (STATE_OFF, String::new()));
        let _ = port_end.set_read_timeout(Some(Duration::from_secs(5)));
        assert!(matches!(port_end.read(&mut [0u8; 8]), Ok(0)));
        // the far end goes: not asked for again by itself, and said why
        s.attach();
        let port_end = accept();
        until("connected again", || s.state().0 == STATE_CONNECTED);
        let n = asked.load(Ordering::SeqCst);
        drop(port_end);
        until("ended", || s.state().0 == STATE_OFF);
        assert!(s.state().1.contains("connection ended"));
        std::thread::sleep(Duration::from_millis(800));
        assert_eq!(asked.load(Ordering::SeqCst), n);
        assert!(listener.accept().is_err());
        // held by another: said who, and not asked for again until the next attach
        held.store(true, Ordering::SeqCst);
        s.attach();
        until("held", || s.state().0 == STATE_HELD);
        assert_eq!(s.state().1, "scribbler console (another terminal)");
        std::thread::sleep(Duration::from_millis(1500));
        assert_eq!(asked.load(Ordering::SeqCst), n + 1);
        s.close();
        let _ = std::fs::remove_dir_all(dir);
    }

    /// A shell in adb's shell protocol (the new daemon) is told the terminal's size when it
    /// starts and whenever it changes; its end is an exit status.
    #[test]
    fn an_adb_shell_is_told_the_size() {
        let (port, _) = crate::adb::tests::fake_new_daemon(crate::adb::MAX_PAYLOAD);
        let c = crate::adb::Connection::connect(port).unwrap();
        let once = AtomicBool::new(false);
        let s = Session::open(move || match c.shell() {
            Ok(sh) if !once.swap(true, Ordering::SeqCst) => Attach::Open(sh, None),
            _ => Attach::Off,
        }, PathBuf::new());
        let shown = |text: &str| s.with(|e| (0..e.size().0 as usize).any(|n| row(e, n).contains(text)));
        until("the size was told at the start", || shown("WINDOW 24x80"));
        s.resize(30, 100);
        until("the new size was told", || shown("WINDOW 30x100"));
        assert!(s.write(b"exit 3"));
        until("the shell ended", || s.state().0 == STATE_OFF);
    }
}
