//! Adapters and units attached to a printer, for the window's USB page: see include/scribbler.h.

use super::{guarded, text};
use scribbler_core::attach;
use scribbler_core::machine::Machine;
use serde_json::json;
use std::ffi::c_char;
use std::sync::Mutex;

#[no_mangle]
pub unsafe extern "C" fn nvm_attach_json(id: *const c_char, ask_printer: i32) -> *mut c_char {
    let id = text(id);
    guarded(move || {
        let m = Machine::open(&id)?;
        let mut t = attach::tree(&m, ask_printer != 0);
        t["catalogue"] = attach::catalogue();
        Ok(t)
    })
}

#[no_mangle]
pub unsafe extern "C" fn nvm_attach_do_json(id: *const c_char, what: *const c_char, words: *const c_char) -> *mut c_char {
    let (id, what, words) = (text(id), text(what), text(words));
    guarded(move || {
        let mut m = Machine::open(&id)?;
        let lines: Mutex<Vec<String>> = Mutex::new(Vec::new());
        let say = |l: &str| lines.lock().unwrap().push(l.to_string());
        let w: Vec<&str> = words.split_whitespace().collect();
        let result = if what == "detach" { attach::detach(&mut m, w.first().copied().unwrap_or(""), &say)? } else { attach::attach(&mut m, &what, &w, &say)? };
        let lines = lines.into_inner().unwrap_or_default();
        Ok(json!({"result": result, "lines": lines}))
    })
}
