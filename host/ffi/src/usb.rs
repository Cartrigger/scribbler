//! USB sticks plugged into a printer, for the window's USB page: see include/scribbler.h.

use super::{guarded, text, LineCb};
use anyhow::bail;
use scribbler_core::machine::Machine;
use scribbler_core::usb;
use serde_json::{json, Value};
use std::ffi::{c_char, c_void, CString};
use std::path::Path;
use std::sync::Mutex;

#[no_mangle]
pub unsafe extern "C" fn nvm_usb_json(id: *const c_char) -> *mut c_char {
    let id = text(id);
    guarded(move || Ok(usb::list(&Machine::open(&id)?)))
}

#[no_mangle]
pub unsafe extern "C" fn nvm_usb_do_json(id: *const c_char, what: *const c_char, a: *const c_char, options_json: *const c_char) -> *mut c_char {
    nvm_usb_do_steps_json(id, what, a, options_json, None, std::ptr::null_mut())
}

/// A JSON value as one line to the caller's function, on the thread the work runs on.
fn tell(cb: LineCb, user: usize, v: Value) {
    if let (Some(cb), Ok(c)) = (cb, CString::new(v.to_string().replace('\0', ""))) {
        unsafe { cb(c.as_ptr(), user as *mut c_void) };
    }
}

/// `nvm_usb_do_json` that tells what it is at as it goes: cb gets one JSON object a call, a step
/// (`usb::Steps`: {"slot", "step", ...}) or a line as it is said ({"say": "..."}; the lines are
/// also in the answer).
#[no_mangle]
pub unsafe extern "C" fn nvm_usb_do_steps_json(id: *const c_char, what: *const c_char, a: *const c_char, options_json: *const c_char, cb: LineCb, user: *mut c_void) -> *mut c_char {
    let (id, what, a, options) = (text(id), text(what), text(a), text(options_json));
    let user = user as usize;
    guarded(move || {
        let mut m = Machine::open(&id)?;
        let o: Value = serde_json::from_str(&options).unwrap_or(Value::Null);
        let lines: Mutex<Vec<String>> = Mutex::new(Vec::new());
        let say = |l: &str| {
            lines.lock().unwrap().push(l.to_string());
            tell(cb, user, json!({"say": l}));
        };
        let step = |v: Value| tell(cb, user, v);
        let name = o["name"].as_str().map(str::trim).filter(|n| !n.is_empty());
        if what == "plug" && a.starts_with("pc:") {
            let r = scribbler_core::usbhost::plug(&mut m, &a, o["keep"] == true, o["force"] == true, &say)?;
            return Ok(json!({"result": r, "lines": lines.into_inner().unwrap_or_default()}));
        }
        if what == "unplug" && a.starts_with("pc") {
            let r = scribbler_core::usbhost::unplug(&mut m, &a, &say)?;
            return Ok(json!({"result": r, "lines": lines.into_inner().unwrap_or_default()}));
        }
        let result = match what.as_str() {
            "plug" => usb::plug(&mut m, Path::new(&a), o["ro"] == true, name, o["size"].as_str().filter(|s| !s.trim().is_empty()).map(usb::parse_size).transpose()?, &say, &step)?,
            "new" => usb::new_blank(&mut m, usb::parse_size(&a)?, "fat32", name, &say, &step)?,
            "unplug" => usb::unplug(&mut m, &a, &say, &step)?,
            other => bail!("usb: \"{other}\"?"),
        };
        let lines = lines.into_inner().unwrap_or_default();
        Ok(json!({"result": result, "lines": lines}))
    })
}

/// This computer's USB devices and which of them this printer has (`usbhost::list`). Asked when
/// the page is shown or the user looks again, not on a timer: on Windows and macOS an emulator
/// is started for the answer.
#[no_mangle]
pub unsafe extern "C" fn nvm_usb_pc_json(id: *const c_char) -> *mut c_char {
    let id = text(id);
    guarded(move || Ok(scribbler_core::usbhost::list(&Machine::open(&id)?)))
}

/// What the running printer's Linux made of the sticks (`usb::mounts`), asked through adb: for
/// the page's State column, now and then.
#[no_mangle]
pub unsafe extern "C" fn nvm_usb_mounts_json(id: *const c_char) -> *mut c_char {
    let id = text(id);
    guarded(move || Ok(usb::mounts(&Machine::open(&id)?)))
}

/// Waits until the printer's Linux has mounted the stick in that slot, `seconds` at most
/// (`usb::wait_mounted`); its steps go to cb as `nvm_usb_do_steps_json`'s do, the last is the answer
/// ("end").
#[no_mangle]
pub unsafe extern "C" fn nvm_usb_wait_json(id: *const c_char, slot: *const c_char, seconds: f64, cb: LineCb, user: *mut c_void) -> *mut c_char {
    let (id, slot) = (text(id), text(slot));
    let user = user as usize;
    guarded(move || Ok(json!({"end": usb::wait_mounted(&Machine::open(&id)?, &slot, seconds, &|v| tell(cb, user, v))})))
}

/// "Allow access…" (Linux; host/core usbaccess.rs). mode "once" | "always" with what =
/// "pc:BUS.PORT": act 0 - what would be done, without doing it (`usbaccess::preview`); act 1 -
/// done, through the desktop's password dialog (`usbaccess::allow`: blocks until the dialog is
/// answered). mode "forget" with what = "VENDOR:PRODUCT", act 1. mode "list": the devices allowed
/// always (`usbaccess::allowed`).
#[no_mangle]
pub unsafe extern "C" fn nvm_usb_access_json(what: *const c_char, mode: *const c_char, act: i32) -> *mut c_char {
    let (what, mode) = (text(what), text(mode));
    guarded(move || {
        use scribbler_core::usbaccess;
        let lines: Mutex<Vec<String>> = Mutex::new(Vec::new());
        let say = |l: &str| lines.lock().unwrap().push(l.to_string());
        let mut r = match (mode.as_str(), act) {
            ("list", _) => usbaccess::allowed(),
            ("forget", 1) => usbaccess::forget(&what, false, &say)?,
            (m, 0) => usbaccess::preview(&what, usbaccess::Mode::parse(m)?)?,
            (m, _) => usbaccess::allow(&what, usbaccess::Mode::parse(m)?, false, &say)?,
        };
        r["lines"] = json!(lines.into_inner().unwrap_or_default());
        Ok(r)
    })
}
