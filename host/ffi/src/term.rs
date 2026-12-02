//! The terminals on a printer's serial ports, for the window: see include/scribbler.h.

use super::{guarded, text};
use scribbler_core::machine::Machine;
use scribbler_core::term::{self, Cell, Session, View};
use serde_json::json;
use std::ffi::{c_char, c_int};

/// {"ok":true,"terminals":[{"id":"console","name":"Console"},{"id":"shell","name":"Shell"}]}
#[no_mangle]
pub unsafe extern "C" fn nvm_terminals_json(id: *const c_char) -> *mut c_char {
    let id = text(id);
    guarded(move || {
        let m = Machine::open(&id)?;
        Ok(json!({"terminals": term::terminals(&m).iter().map(|(id, name)| json!({"id": id, "name": name})).collect::<Vec<_>>()}))
    })
}

#[allow(non_camel_case_types)]
pub struct nvm_term(Session);

#[no_mangle]
pub unsafe extern "C" fn nvm_term_open(id: *const c_char, which: *const c_char) -> *mut nvm_term {
    let who = format!("the launcher's window of this printer (process {})", std::process::id());
    let (id, which) = (text(id), text(which));
    // "adb": a shell on the connection the window keeps to the printer's adb service (nvm_adb_...)
    let session = if which == "adb" { Session::on_adb(adb_link(&id)) } else { Session::of(&id, &which, &who) };
    Box::into_raw(Box::new(nvm_term(session)))
}

#[no_mangle]
pub unsafe extern "C" fn nvm_term_close(t: *mut nvm_term) {
    if !t.is_null() {
        let t = Box::from_raw(t);
        t.0.close();
    }
}

#[no_mangle]
pub unsafe extern "C" fn nvm_term_generation(t: *const nvm_term) -> u64 {
    (*t).0.generation()
}

/// "console" / "shell": asks for the port, once (see include/scribbler.h).
#[no_mangle]
pub unsafe extern "C" fn nvm_term_attach(t: *const nvm_term) {
    (*t).0.attach();
}

#[no_mangle]
pub unsafe extern "C" fn nvm_term_detach(t: *const nvm_term) {
    (*t).0.detach();
}

/// 0: not connected, 1: connected, 2: somebody else has the port, 3: being attached.
#[no_mangle]
pub unsafe extern "C" fn nvm_term_state(t: *const nvm_term) -> c_int {
    (*t).0.state().0
}

/// {"ok":true,"state":0|1|2|3,"holder":"who has the port, in state 2","why":"in state 0: why not, if known"}
#[no_mangle]
pub unsafe extern "C" fn nvm_term_state_json(t: *const nvm_term) -> *mut c_char {
    let (state, note) = (*t).0.state();
    let (holder, why) = if state == term::STATE_HELD { (note, String::new()) } else { (String::new(), note) };
    guarded(move || Ok(json!({"state": state, "holder": holder, "why": why})))
}

#[no_mangle]
pub unsafe extern "C" fn nvm_term_resize(t: *const nvm_term, rows: c_int, cols: c_int) {
    (*t).0.resize(rows.clamp(1, 1000) as u16, cols.clamp(1, 2000) as u16);
}

/// Fills `view` and, if `cap` cells are enough for it, `cells`; 0 if they are not (cells may be null).
#[no_mangle]
pub unsafe extern "C" fn nvm_term_snapshot(t: *const nvm_term, view: *mut View, cells: *mut Cell, cap: u64) -> c_int {
    (*t).0.with(|e| {
        let v = e.view();
        if !view.is_null() {
            *view = v;
        }
        if cells.is_null() || cap < v.rows as u64 * v.cols as u64 {
            return 0;
        }
        e.cells(std::slice::from_raw_parts_mut(cells, cap as usize)) as c_int
    })
}

#[no_mangle]
pub unsafe extern "C" fn nvm_term_scroll_to(t: *const nvm_term, offset: u32) {
    (*t).0.change(|e| e.scroll_to(offset as usize));
}

/// The text between two places, lines counted from the top of the scrollback: {"ok":true,"text":"..."}
#[no_mangle]
pub unsafe extern "C" fn nvm_term_text_json(t: *const nvm_term, line0: u32, col0: u32, line1: u32, col1: u32) -> *mut c_char {
    let s = (*t).0.with(|e| e.text((line0 as usize, col0.min(u16::MAX as u32) as u16), (line1 as usize, col1.min(u16::MAX as u32) as u16)));
    guarded(move || Ok(json!({ "text": s })))
}

#[no_mangle]
pub unsafe extern "C" fn nvm_term_write(t: *const nvm_term, bytes: *const u8, len: u64) -> c_int {
    if bytes.is_null() {
        return 0;
    }
    (*t).0.write(std::slice::from_raw_parts(bytes, len as usize)) as c_int
}

#[no_mangle]
pub unsafe extern "C" fn nvm_term_key(t: *const nvm_term, key: u32, ch: u32, mods: u32) -> c_int {
    (*t).0.key(key, ch, mods) as c_int
}

#[no_mangle]
pub unsafe extern "C" fn nvm_term_paste(t: *const nvm_term, utf8: *const c_char) -> c_int {
    (*t).0.paste(&text(utf8)) as c_int
}

/// Whether a line feed alone starts a new line on this port (the shell on a raw line), and saying so.
#[no_mangle]
pub unsafe extern "C" fn nvm_term_bare_lf(t: *const nvm_term) -> c_int {
    (*t).0.with(|e| e.bare_lf()) as c_int
}

#[no_mangle]
pub unsafe extern "C" fn nvm_term_set_bare_lf(t: *const nvm_term, on: c_int) {
    (*t).0.set_bare_lf(on != 0);
}

/// adb's shell was left ("exit") while the connection lives: none is opened until nvm_term_again.
#[no_mangle]
pub unsafe extern "C" fn nvm_term_ended(t: *const nvm_term) -> c_int {
    (*t).0.ended() as c_int
}

#[no_mangle]
pub unsafe extern "C" fn nvm_term_again(t: *const nvm_term) {
    (*t).0.again();
}

// ---- the connection to a printer's adb service: one for each printer in this program

pub(crate) fn adb_link(id: &str) -> std::sync::Arc<scribbler_core::adb::Link> {
    static LINKS: std::sync::Mutex<Option<std::collections::HashMap<String, std::sync::Arc<scribbler_core::adb::Link>>>> = std::sync::Mutex::new(None);
    LINKS.lock().unwrap().get_or_insert_with(Default::default).entry(id.to_string()).or_insert_with(|| scribbler_core::adb::Link::new(id)).clone()
}

/// Connects (blocks for some seconds at most): {"ok":true} or the reason.
#[no_mangle]
pub unsafe extern "C" fn nvm_adb_connect_json(id: *const c_char) -> *mut c_char {
    let id = text(id);
    guarded(move || adb_link(&id).connect().map(|_| json!({})))
}

#[no_mangle]
pub unsafe extern "C" fn nvm_adb_disconnect(id: *const c_char) {
    adb_link(&text(id)).disconnect();
}

/// {"ok":true,"state":0|1|2,"why":"..."}: not connected (why: empty before the first try), connecting, connected.
#[no_mangle]
pub unsafe extern "C" fn nvm_adb_state_json(id: *const c_char) -> *mut c_char {
    let (state, why) = adb_link(&text(id)).state();
    guarded(move || Ok(json!({"state": state, "why": why})))
}
