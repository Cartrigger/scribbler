//! USB sticks plugged into a printer, for the window's USB page: see include/scribbler.h.

use super::{guarded, text};
use anyhow::bail;
use scribbler_core::machine::Machine;
use scribbler_core::usb;
use serde_json::{json, Value};
use std::ffi::c_char;
use std::path::Path;
use std::sync::Mutex;

#[no_mangle]
pub unsafe extern "C" fn nvm_usb_json(id: *const c_char) -> *mut c_char {
    let id = text(id);
    guarded(move || Ok(usb::list(&Machine::open(&id)?)))
}

#[no_mangle]
pub unsafe extern "C" fn nvm_usb_do_json(id: *const c_char, what: *const c_char, a: *const c_char, options_json: *const c_char) -> *mut c_char {
    let (id, what, a, options) = (text(id), text(what), text(a), text(options_json));
    guarded(move || {
        let mut m = Machine::open(&id)?;
        let o: Value = serde_json::from_str(&options).unwrap_or(Value::Null);
        let lines: Mutex<Vec<String>> = Mutex::new(Vec::new());
        let say = |l: &str| lines.lock().unwrap().push(l.to_string());
        let name = o["name"].as_str().map(str::trim).filter(|n| !n.is_empty());
        let result = match what.as_str() {
            "plug" => usb::plug(&mut m, Path::new(&a), o["ro"] == true, name, o["size"].as_str().filter(|s| !s.trim().is_empty()).map(usb::parse_size).transpose()?, &say)?,
            "new" => usb::new_blank(&mut m, usb::parse_size(&a)?, "fat32", name, &say)?,
            "unplug" => usb::unplug(&mut m, &a, &say)?,
            other => bail!("usb: \"{other}\"?"),
        };
        let lines = lines.into_inner().unwrap_or_default();
        Ok(json!({"result": result, "lines": lines}))
    })
}
