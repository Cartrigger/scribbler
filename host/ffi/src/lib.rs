//! C interface to scribbler-core for the Qt front end: see include/scribbler.h.

use scribbler_core::machine::{self, Machine};
use scribbler_core::{motion, paths, rfb};
use serde_json::{json, Value};
use std::ffi::{c_char, c_int, c_void, CStr, CString};
use std::path::Path;

mod files;
mod sound;
mod term;
mod tweaks;
mod usb;
mod attach;

fn out(v: Value) -> *mut c_char {
    CString::new(v.to_string().replace('\0', "")).unwrap_or_default().into_raw()
}

fn answer(r: anyhow::Result<Value>) -> *mut c_char {
    out(match r {
        Ok(mut v) => {
            if !v.is_object() {
                v = json!({ "value": v });
            }
            v["ok"] = json!(true);
            v
        }
        Err(e) => json!({"ok": false, "error": format!("{e:#}")}),
    })
}

/// Runs the work; a panic in it becomes an error instead of taking the window down.
fn guarded(f: impl FnOnce() -> anyhow::Result<Value> + std::panic::UnwindSafe) -> *mut c_char {
    answer(std::panic::catch_unwind(f).unwrap_or_else(|_| Err(anyhow::anyhow!("internal error (a bug in scribbler)"))))
}

unsafe fn text(p: *const c_char) -> String {
    if p.is_null() {
        String::new()
    } else {
        CStr::from_ptr(p).to_string_lossy().to_string()
    }
}

#[no_mangle]
pub unsafe extern "C" fn nvm_string_free(s: *mut c_char) {
    if !s.is_null() {
        drop(CString::from_raw(s));
    }
}

#[no_mangle]
pub extern "C" fn nvm_about_json() -> *mut c_char {
    guarded(|| Ok(json!({"work": paths::work().display().to_string(), "version": env!("CARGO_PKG_VERSION")})))
}

#[no_mangle]
pub unsafe extern "C" fn nvm_set_web_ui_json(first: *const c_char) -> *mut c_char {
    let first = text(first);
    guarded(move || {
        scribbler_core::services::set_web_first(&first)?;
        Ok(json!({ "order": scribbler_core::services::web_order() }))
    })
}

#[no_mangle]
pub extern "C" fn nvm_models_json() -> *mut c_char {
    guarded(|| {
        let images: Vec<String> = machine::images().iter().map(|p| p.display().to_string()).collect();
        Ok(json!({"models": machine::models_listed(), "images": images, "firmware_dir": paths::firmware_dirs()[0].display().to_string()}))
    })
}

#[no_mangle]
pub extern "C" fn nvm_machines_json() -> *mut c_char {
    guarded(|| Ok(json!({"machines": machine::list().iter().map(Machine::summary).collect::<Vec<_>>()})))
}

#[no_mangle]
pub unsafe extern "C" fn nvm_status_json(id: *const c_char) -> *mut c_char {
    let id = text(id);
    guarded(move || Ok(Machine::open(&id)?.status()))
}

pub type LineCb = Option<unsafe extern "C" fn(*const c_char, *mut c_void)>;

#[no_mangle]
pub unsafe extern "C" fn nvm_create_json(name: *const c_char, model: *const c_char, source: *const c_char, cb: LineCb, user: *mut c_void) -> *mut c_char {
    let (name, model, source) = (text(name), text(model), text(source));
    let user = user as usize;
    guarded(move || {
        let say = move |line: &str| {
            if let (Some(cb), Ok(c)) = (cb, CString::new(line.replace('\0', ""))) {
                unsafe { cb(c.as_ptr(), user as *mut c_void) };
            }
        };
        // nocry's own progress (writing the image) goes the same way
        let say2 = say.clone();
        nocry_core_events(move |l| say2(l));
        let id = machine::create(&name, &model, (!source.is_empty()).then(|| Path::new(&source)), &say)?;
        Ok(json!({ "id": id }))
    })
}

/// The same with what is chosen when a printer is made (`machine::create_with`): a JSON object,
/// {"boot": "nocryboot"}; empty or "{}" for none.
#[no_mangle]
pub unsafe extern "C" fn nvm_create_with_json(name: *const c_char, model: *const c_char, source: *const c_char, options: *const c_char, cb: LineCb, user: *mut c_void) -> *mut c_char {
    let (name, model, source, options) = (text(name), text(model), text(source), text(options));
    let user = user as usize;
    guarded(move || {
        let say = move |line: &str| {
            if let (Some(cb), Ok(c)) = (cb, CString::new(line.replace('\0', ""))) {
                unsafe { cb(c.as_ptr(), user as *mut c_void) };
            }
        };
        let say2 = say.clone();
        nocry_core_events(move |l| say2(l));
        let options: serde_json::Value = if options.trim().is_empty() { serde_json::Value::Null } else { serde_json::from_str(&options)? };
        let id = machine::create_with(&name, &model, (!source.is_empty()).then(|| Path::new(&source)), &options, &say)?;
        Ok(json!({ "id": id }))
    })
}

/// What a firmware update file given for a model is (`machine::update_file_info`), for a dialog
/// before it makes a printer from the file or installs it: "warning" is the line to show when
/// the file is not the maker's own build (absent for the maker's) - the same line
/// `nvm_create_with_json` and `nvm_install_update_json` pass to their callback.
#[no_mangle]
pub unsafe extern "C" fn nvm_update_file_json(model: *const c_char, file: *const c_char) -> *mut c_char {
    let (model, file) = (text(model), text(file));
    guarded(move || machine::update_file_info(&model, Path::new(&file)))
}

/// Installs a firmware update file on a switched-off printer, keeping the printer's own data
/// (`machine::install_update`; the command line's install-update). Lines go to cb.
#[no_mangle]
pub unsafe extern "C" fn nvm_install_update_json(id: *const c_char, file: *const c_char, cb: LineCb, user: *mut c_void) -> *mut c_char {
    let (id, file) = (text(id), text(file));
    let user = user as usize;
    guarded(move || {
        let say = move |line: &str| {
            if let (Some(cb), Ok(c)) = (cb, CString::new(line.replace('\0', ""))) {
                unsafe { cb(c.as_ptr(), user as *mut c_void) };
            }
        };
        let mut m = Machine::open(&id)?;
        machine::install_update(&mut m, Path::new(&file), &say)?;
        Ok(json!({ "firmware": m.meta["firmware"], "firmware_version": m.meta["firmware_version"], "firmware_says": m.meta["firmware_says"] }))
    })
}

fn nocry_core_events(say: impl Fn(&str) + Send + Sync + 'static) {
    scribbler_core::firmware::on_progress(say);
}

#[no_mangle]
pub unsafe extern "C" fn nvm_start_json(id: *const c_char) -> *mut c_char {
    let id = text(id);
    guarded(move || {
        // tied to this program: a crash or kill of it switches the printer off (nvm_keep_running unties)
        let (note, tie) = Machine::open(&id)?.start_tied()?;
        if let Some(tie) = tie {
            TIES.lock().unwrap().insert(id.clone(), tie);
        }
        Ok(match note {
            Some(n) => json!({ "note": n }),
            None => json!({}),
        })
    })
}

static TIES: std::sync::Mutex<std::collections::BTreeMap<String, machine::Tie>> = std::sync::Mutex::new(std::collections::BTreeMap::new());

/// Lets every printer this program started run on without it. To be called before the program
/// ends in an orderly way, whatever the reason: only a crash or a kill should switch printers off.
#[no_mangle]
pub extern "C" fn nvm_keep_running() {
    for (_, tie) in std::mem::take(&mut *TIES.lock().unwrap()) {
        tie.keep();
    }
}

#[no_mangle]
pub unsafe extern "C" fn nvm_stop_json(id: *const c_char) -> *mut c_char {
    let id = text(id);
    guarded(move || Machine::open(&id)?.stop().map(|_| json!({})))
}

#[no_mangle]
pub unsafe extern "C" fn nvm_pause_json(id: *const c_char, on: c_int) -> *mut c_char {
    let id = text(id);
    guarded(move || Machine::open(&id)?.pause(on != 0).map(|_| json!({})))
}

#[no_mangle]
pub unsafe extern "C" fn nvm_delete_json(id: *const c_char) -> *mut c_char {
    let id = text(id);
    guarded(move || Machine::open(&id)?.delete().map(|_| json!({})))
}

#[no_mangle]
pub unsafe extern "C" fn nvm_control_json(id: *const c_char, words: *const c_char) -> *mut c_char {
    let (id, words) = (text(id), text(words));
    guarded(move || Machine::open(&id)?.control(&words).map(|_| json!({})))
}

#[no_mangle]
pub unsafe extern "C" fn nvm_hardware_json(id: *const c_char) -> *mut c_char {
    let id = text(id);
    guarded(move || Ok(Machine::open(&id)?.hardware()))
}

#[no_mangle]
pub unsafe extern "C" fn nvm_mods_json(id: *const c_char) -> *mut c_char {
    let id = text(id);
    guarded(move || Ok(Machine::open(&id)?.mods()))
}

#[no_mangle]
pub unsafe extern "C" fn nvm_set_mod_json(id: *const c_char, m: *const c_char, install: c_int, values: *const c_char) -> *mut c_char {
    let (id, m, values) = (text(id), text(m), text(values));
    guarded(move || {
        let values = serde_json::from_str(&values).unwrap_or(json!({}));
        let mut mach = Machine::open(&id)?;
        mach.set_mod(&m, install != 0, values)?;
        Ok(json!({ "running": mach.running() }))
    })
}

#[no_mangle]
pub unsafe extern "C" fn nvm_set_settings_json(id: *const c_char, settings: *const c_char) -> *mut c_char {
    let (id, settings) = (text(id), text(settings));
    guarded(move || {
        let v: Value = serde_json::from_str(&settings)?;
        Machine::open(&id)?.set_settings(&v).map(|_| json!({}))
    })
}

#[no_mangle]
pub unsafe extern "C" fn nvm_logs_json(id: *const c_char) -> *mut c_char {
    let id = text(id);
    guarded(move || Ok(json!({ "logs": Machine::open(&id)?.logs() })))
}

#[no_mangle]
pub unsafe extern "C" fn nvm_log_json(id: *const c_char, which: *const c_char, lines: c_int) -> *mut c_char {
    let (id, which) = (text(id), text(which));
    guarded(move || Ok(json!({ "text": Machine::open(&id)?.log(&which, lines.max(1) as usize) })))
}

#[no_mangle]
pub unsafe extern "C" fn nvm_files_json(id: *const c_char) -> *mut c_char {
    let id = text(id);
    guarded(move || Ok(json!({ "files": Machine::open(&id)?.files() })))
}

#[no_mangle]
pub unsafe extern "C" fn nvm_upload_json(id: *const c_char, path: *const c_char) -> *mut c_char {
    let (id, path) = (text(id), text(path));
    guarded(move || Ok(json!({ "name": Machine::open(&id)?.upload(Path::new(&path))? })))
}

#[no_mangle]
pub unsafe extern "C" fn nvm_lan_json(id: *const c_char, action: *const c_char, arg: *const c_char) -> *mut c_char {
    let (id, action, arg) = (text(id), text(action), text(arg));
    guarded(move || Machine::open(&id)?.lan(&action, &arg))
}

#[no_mangle]
pub unsafe extern "C" fn nvm_gcode_json(id: *const c_char, script: *const c_char) -> *mut c_char {
    let (id, script) = (text(id), text(script));
    guarded(move || Machine::open(&id)?.gcode(&script))
}

#[no_mangle]
pub unsafe extern "C" fn nvm_gcode_messages_json(id: *const c_char, since: f64) -> *mut c_char {
    let id = text(id);
    guarded(move || Machine::open(&id)?.gcode_messages(since))
}

#[no_mangle]
pub unsafe extern "C" fn nvm_klipper_messages_json(id: *const c_char, since: f64) -> *mut c_char {
    let id = text(id);
    guarded(move || scribbler_core::tools::klipper_messages(&Machine::open(&id)?, since))
}

// ---- the screen

#[allow(non_camel_case_types)]
pub struct nvm_screen(rfb::Screen);

#[no_mangle]
pub unsafe extern "C" fn nvm_screen_open(id: *const c_char) -> *mut nvm_screen {
    let id = text(id);
    Box::into_raw(Box::new(nvm_screen(rfb::Screen::open(move || Machine::open(&id).ok()?.endpoints().find("vnc")))))
}

/// Another of the printer's screens than its own ("vnc"): the endpoint of that name (status
/// "touch_screen" names the SV08's HDMI touch screen beside its knob LCD).
#[no_mangle]
pub unsafe extern "C" fn nvm_screen_open_at(id: *const c_char, endpoint: *const c_char) -> *mut nvm_screen {
    let (id, endpoint) = (text(id), text(endpoint));
    Box::into_raw(Box::new(nvm_screen(rfb::Screen::open(move || Machine::open(&id).ok()?.endpoints().find(&endpoint)))))
}

#[no_mangle]
pub unsafe extern "C" fn nvm_screen_close(s: *mut nvm_screen) {
    if !s.is_null() {
        let s = Box::from_raw(s);
        s.0.close();
    }
}

#[no_mangle]
pub unsafe extern "C" fn nvm_screen_generation(s: *const nvm_screen) -> u64 {
    (*s).0.generation()
}

#[no_mangle]
pub unsafe extern "C" fn nvm_screen_connected(s: *const nvm_screen) -> c_int {
    (*s).0.connected() as c_int
}

#[no_mangle]
pub unsafe extern "C" fn nvm_screen_size(s: *const nvm_screen, width: *mut c_int, height: *mut c_int) {
    let (w, h) = (*s).0.size();
    *width = w as c_int;
    *height = h as c_int;
}

#[no_mangle]
pub unsafe extern "C" fn nvm_screen_copy(s: *const nvm_screen, to: *mut u8, cap: u64) -> c_int {
    (*s).0.copy(std::slice::from_raw_parts_mut(to, cap as usize)) as c_int
}

#[no_mangle]
pub unsafe extern "C" fn nvm_screen_pointer(s: *const nvm_screen, x: c_int, y: c_int, down: c_int) {
    (*s).0.pointer(x, y, down != 0);
}

#[no_mangle]
pub unsafe extern "C" fn nvm_screen_wheel(s: *const nvm_screen, x: c_int, y: c_int, steps: c_int) {
    (*s).0.wheel(x, y, steps);
}

// ---- the motion

#[allow(non_camel_case_types)]
pub struct nvm_motion(motion::Model);

#[no_mangle]
pub unsafe extern "C" fn nvm_motion_open(id: *const c_char) -> *mut nvm_motion {
    let path = Machine::open(&text(id)).map(|m| m.run_dir().join("motion.log")).unwrap_or_default();
    Box::into_raw(Box::new(nvm_motion(motion::Model::new(path))))
}

#[no_mangle]
pub unsafe extern "C" fn nvm_motion_close(m: *mut nvm_motion) {
    if !m.is_null() {
        drop(Box::from_raw(m));
    }
}

#[no_mangle]
pub unsafe extern "C" fn nvm_motion_poll(m: *mut nvm_motion, epoch: *mut u32, strands: *mut u64, pos: *mut f64, used: *mut f64, tail: *mut f32) -> c_int {
    let m = &mut (*m).0;
    m.poll();
    if !epoch.is_null() {
        *epoch = m.epoch;
    }
    if !strands.is_null() {
        *strands = m.strands.len() as u64;
    }
    if !pos.is_null() {
        let p = m.pos.unwrap_or([-1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0]);
        std::ptr::copy_nonoverlapping(p.as_ptr(), pos, 7);
    }
    if !used.is_null() {
        *used = m.used;
    }
    match (m.run, tail.is_null()) {
        (Some(r), false) => {
            std::ptr::copy_nonoverlapping(r.as_ptr(), tail, 7);
            1
        }
        (Some(_), true) => 1,
        _ => 0,
    }
}

#[no_mangle]
pub unsafe extern "C" fn nvm_motion_strands(m: *const nvm_motion, from: u64, count: u64, to: *mut f32) -> u64 {
    let s = &(*m).0.strands;
    let from = (from as usize).min(s.len());
    let n = (count as usize).min(s.len() - from);
    std::ptr::copy_nonoverlapping(s[from..].as_ptr() as *const f32, to, n * 7);
    n as u64
}

#[no_mangle]
pub unsafe extern "C" fn nvm_motion_clear(m: *mut nvm_motion) {
    (*m).0.clear();
}

#[no_mangle]
pub unsafe extern "C" fn nvm_motion_feeds(m: *const nvm_motion, from: u64, count: u64, to: *mut u32) -> u64 {
    let f = &(*m).0.feeds;
    let from = (from as usize).min(f.len());
    let n = (count as usize).min(f.len() - from);
    std::ptr::copy_nonoverlapping(f[from..].as_ptr(), to, n);
    n as u64
}

#[no_mangle]
pub unsafe extern "C" fn nvm_motion_feed_now(m: *const nvm_motion) -> u32 {
    (*m).0.feed
}

#[no_mangle]
pub unsafe extern "C" fn nvm_motion_head(m: *const nvm_motion, carried: *mut c_int, dock: *mut c_int) -> c_int {
    match (*m).0.head {
        Some((c, d)) => {
            if !carried.is_null() {
                *carried = c;
            }
            if !dock.is_null() {
                *dock = d;
            }
            1
        }
        None => 0,
    }
}

#[no_mangle]
pub unsafe extern "C" fn nvm_motion_purge_count(m: *const nvm_motion) -> u64 {
    (*m).0.purges.len() as u64
}

#[no_mangle]
pub unsafe extern "C" fn nvm_motion_purges(m: *const nvm_motion, from: u64, count: u64, to: *mut f32, feeds: *mut u32) -> u64 {
    let (p, f) = (&(*m).0.purges, &(*m).0.purge_feeds);
    let from = (from as usize).min(p.len());
    let n = (count as usize).min(p.len() - from);
    std::ptr::copy_nonoverlapping(p[from..].as_ptr() as *const f32, to, n * 4);
    if !feeds.is_null() {
        std::ptr::copy_nonoverlapping(f[from..].as_ptr(), feeds, n);
    }
    n as u64
}

#[no_mangle]
pub unsafe extern "C" fn nvm_motion_purge_now(m: *const nvm_motion, to: *mut f32) -> c_int {
    match (*m).0.purge_now() {
        Some(p) => {
            if !to.is_null() {
                std::ptr::copy_nonoverlapping(p.as_ptr(), to, 4);
            }
            1
        }
        None => 0,
    }
}
