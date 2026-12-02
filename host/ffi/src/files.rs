//! Files on a printer through its adb service, for the window: see include/scribbler.h. All on
//! the connection the window keeps (nvm_adb_connect_json): nothing here connects by itself.

use super::term::adb_link;
use super::{guarded, text};
use anyhow::{anyhow, bail};
use scribbler_core::adb::Connection;
use scribbler_core::adbfiles::{self, Answer, Conflict, Control};
use scribbler_core::machine::Machine;
use serde_json::{json, Value};
use std::ffi::{c_char, c_int};
use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Condvar, Mutex};

fn connection(id: &str) -> anyhow::Result<Connection> {
    adb_link(id).connection().ok_or_else(|| anyhow!("not connected to the printer's adb service"))
}

fn entry(e: &adbfiles::Entry, target: Option<&String>) -> Value {
    json!({"name": e.name, "name_ok": e.name_ok, "kind": e.kind(), "mode": e.mode, "mode_text": adbfiles::mode_text(e.mode),
           "size": e.size as f64, "mtime": e.mtime as f64, "target": target.cloned().unwrap_or_default()})
}

#[no_mangle]
pub unsafe extern "C" fn nvm_files_list_json(id: *const c_char, path: *const c_char) -> *mut c_char {
    let (id, path) = (text(id), text(path));
    guarded(move || {
        let l = adbfiles::list(&connection(&id)?, &path)?;
        Ok(json!({"path": l.path, "entries": l.entries.iter().map(|e| entry(e, l.targets.get(&e.name))).collect::<Vec<_>>()}))
    })
}

#[no_mangle]
pub unsafe extern "C" fn nvm_files_places_json(id: *const c_char) -> *mut c_char {
    let id = text(id);
    guarded(move || {
        let mut places = adbfiles::places(&Machine::open(&id)?);
        // connected: those that are there
        if let Some(c) = adb_link(&id).connection() {
            if let Ok(mut s) = adbfiles::Sync::open(&c) {
                places.retain(|(_, path)| s.stat(path).ok().flatten().is_some());
                s.quit();
            }
        }
        Ok(json!({"places": places.iter().map(|(name, path)| json!({"name": name, "path": path})).collect::<Vec<_>>()}))
    })
}

#[no_mangle]
pub unsafe extern "C" fn nvm_files_do_json(id: *const c_char, what: *const c_char, a: *const c_char, b: *const c_char) -> *mut c_char {
    let (id, what, a, b) = (text(id), text(what), text(a), text(b));
    guarded(move || {
        let c = connection(&id)?;
        match what.as_str() {
            "mkdir" => adbfiles::mkdir(&c, &a).map(|_| json!({})),
            "rename" => adbfiles::rename(&c, &a, &b).map(|_| json!({})),
            "delete" => adbfiles::remove(&c, &a).map(|_| json!({})),
            "count" => adbfiles::count(&c, &a, 20000).map(|(n, more)| json!({"entries": n, "more": more})),
            "space" => adbfiles::space(&c, &a).map(|(all, free)| json!({"total": all as f64, "free": free as f64})),
            "stat" => Ok(match adbfiles::stat(&c, &a)? {
                Some(e) => {
                    let mut v = entry(&e, None);
                    v["there"] = json!(true);
                    v
                }
                None => json!({"there": false}),
            }),
            _ => bail!("internal error: no such thing to do with files as \"{what}\""),
        }
    })
}

#[derive(Default)]
struct Asking {
    question: Option<Conflict>,
    answer: Option<Answer>,
    /// the answer given "for all"
    always: Option<Answer>,
}

struct Shared {
    ctl: Control,
    asking: Mutex<Asking>,
    answered: Condvar,
    over: AtomicBool,
    /// why it could not begin
    error: Mutex<String>,
}

#[allow(non_camel_case_types)]
pub struct nvm_copy(Arc<Shared>);

#[no_mangle]
pub unsafe extern "C" fn nvm_copy_start(id: *const c_char, upload: c_int, sources_json: *const c_char, dest: *const c_char) -> *mut nvm_copy {
    let (id, sources, dest) = (text(id), text(sources_json), text(dest));
    let shared = Arc::new(Shared { ctl: Control::new(), asking: Default::default(), answered: Condvar::new(), over: AtomicBool::new(false), error: Default::default() });
    let me = shared.clone();
    std::thread::spawn(move || {
        let work = std::panic::AssertUnwindSafe(|| -> anyhow::Result<()> {
            let sources: Vec<String> = serde_json::from_str(&sources)?;
            let c = connection(&id)?;
            let decide = |q: &Conflict| -> Answer {
                let mut a = me.asking.lock().unwrap();
                if let Some(always) = a.always {
                    return always;
                }
                a.question = Some(q.clone());
                a.answer = None;
                loop {
                    if let Some(answer) = a.answer.take() {
                        a.question = None;
                        return answer;
                    }
                    if me.ctl.cancelled() {
                        a.question = None;
                        return Answer::Cancel;
                    }
                    a = me.answered.wait_timeout(a, std::time::Duration::from_millis(200)).unwrap().0;
                }
            };
            if upload != 0 {
                adbfiles::push(&c, &sources.iter().map(PathBuf::from).collect::<Vec<_>>(), &dest, &decide, &me.ctl)
            } else {
                adbfiles::pull(&c, &sources, std::path::Path::new(&dest), &decide, &me.ctl)
            }
        });
        let r = std::panic::catch_unwind(work).unwrap_or_else(|_| Err(anyhow!("internal error (a bug in scribbler)")));
        if let Err(e) = r {
            *me.error.lock().unwrap() = format!("{e:#}");
        }
        me.over.store(true, Ordering::SeqCst);
    });
    Box::into_raw(Box::new(nvm_copy(shared)))
}

#[no_mangle]
pub unsafe extern "C" fn nvm_copy_state_json(c: *const nvm_copy) -> *mut c_char {
    let s = (*c).0.clone();
    guarded(move || {
        let p = s.ctl.progress();
        let over = s.over.load(Ordering::SeqCst);
        let ((bytes, bytes_total), (files, files_total)) = (p.bytes(), p.files());
        let asking = s.asking.lock().unwrap().question.as_ref().map(|q| json!({"from": q.from, "to": q.to}));
        let items: Vec<Value> = p.items.iter().map(|i| json!({"name": i.name, "state": i.state, "bytes": i.bytes as f64, "bytes_total": i.bytes_total as f64,
            "files": i.files, "files_total": i.files_total, "skipped": i.skipped, "errors": i.errors, "notes": i.notes})).collect();
        Ok(json!({"over": over, "phase": p.phase, "items": items, "current": p.current, "bytes": bytes as f64, "bytes_total": bytes_total as f64, "files": files,
                  "files_total": files_total, "cancelled": p.cancelled, "fatal": p.fatal, "left": p.left, "asking": asking, "error": *s.error.lock().unwrap()}))
    })
}

/// 0: replace the file, 1: leave it, 2: stop the copy; for_all: the same for every later one.
#[no_mangle]
pub unsafe extern "C" fn nvm_copy_answer(c: *const nvm_copy, answer: c_int, for_all: c_int) {
    let s = &(*c).0;
    let answer = match answer {
        0 => Answer::Overwrite,
        1 => Answer::Skip,
        _ => Answer::Cancel,
    };
    let mut a = s.asking.lock().unwrap();
    a.answer = Some(answer);
    if for_all != 0 && answer != Answer::Cancel {
        a.always = Some(answer);
    }
    drop(a);
    s.answered.notify_all();
}

#[no_mangle]
pub unsafe extern "C" fn nvm_copy_cancel(c: *const nvm_copy) {
    let s = &(*c).0;
    s.ctl.cancel();
    s.answered.notify_all();
}

/// Stops it if it still runs, and gives it a moment (two seconds at most) to end: the stream is
/// closed properly and a half-written file taken away even when the program is about to go.
#[no_mangle]
pub unsafe extern "C" fn nvm_copy_free(c: *mut nvm_copy) {
    if !c.is_null() {
        let c = Box::from_raw(c);
        c.0.ctl.cancel();
        c.0.answered.notify_all();
        let until = std::time::Instant::now() + std::time::Duration::from_secs(2);
        while !c.0.over.load(Ordering::SeqCst) && std::time::Instant::now() < until {
            std::thread::sleep(std::time::Duration::from_millis(10));
        }
    }
}
