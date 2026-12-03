//! The printers' sounds for the window: one mix of every printer that was added (scribbler-core's
//! `sound`), as samples for the sound card. See include/scribbler.h.

use crate::text;
use scribbler_core::machine::Machine;
use scribbler_core::sound::Mixer;
use std::ffi::{c_char, c_int};
use std::sync::Mutex;

static MIXER: Mutex<Option<Mixer>> = Mutex::new(None);

fn with<T>(f: impl FnOnce(&mut Mixer) -> T) -> Option<T> {
    // (a panic while it was held must not silence the window for good)
    let mut g = MIXER.lock().unwrap_or_else(|e| e.into_inner());
    Some(f(g.get_or_insert_with(Mixer::new)))
}

fn now_ms() -> f64 {
    std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map(|d| d.as_secs_f64() * 1000.0).unwrap_or(0.0)
}

#[no_mangle]
pub unsafe extern "C" fn nvm_sound_add(id: *const c_char, on: c_int, volume: f32) {
    let id = text(id);
    let Ok(m) = Machine::open(&id) else { return };
    with(|x| x.add(&id, &m.run_dir(), on != 0, volume));
}

#[no_mangle]
pub unsafe extern "C" fn nvm_sound_remove(id: *const c_char) {
    let id = text(id);
    with(|x| x.remove(&id));
}

#[no_mangle]
pub unsafe extern "C" fn nvm_sound_set(id: *const c_char, on: c_int, volume: f32) {
    let id = text(id);
    with(|x| x.set(&id, on != 0, volume));
}

#[no_mangle]
pub unsafe extern "C" fn nvm_sound_render(rate: u32, out: *mut f32, frames: u64) -> c_int {
    if out.is_null() || frames == 0 || rate < 4000 {
        return 0;
    }
    let buf = std::slice::from_raw_parts_mut(out, frames as usize);
    let any = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| with(|x| x.render(now_ms(), rate, buf)).unwrap_or(false)));
    match any {
        Ok(a) => a as c_int,
        Err(_) => {
            buf.fill(0.0);
            0
        }
    }
}

#[no_mangle]
pub unsafe extern "C" fn nvm_sound_heard(id: *const c_char, tones: *mut u64) -> c_int {
    let id = text(id);
    let (_, t, sounding) = with(|x| x.heard(&id)).unwrap_or((0, 0, false));
    if !tones.is_null() {
        *tones = t;
    }
    sounding as c_int
}
