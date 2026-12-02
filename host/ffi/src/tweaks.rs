//! The tweaks engine for the window (core: tweaks): the printer's Tweaks tab and the create
//! dialog's preset dials. See include/scribbler.h.

use crate::{guarded, text};
use scribbler_core::machine::{self, Machine};
use scribbler_core::tweaks;
use serde_json::{json, Value};
use std::ffi::c_char;

#[no_mangle]
pub unsafe extern "C" fn nvm_tweaks_json(id: *const c_char) -> *mut c_char {
    let id = text(id);
    guarded(move || Ok(tweaks::list(&Machine::open(&id)?)))
}

#[no_mangle]
pub unsafe extern "C" fn nvm_tweak_set_json(id: *const c_char, tweak: *const c_char, value_json: *const c_char) -> *mut c_char {
    let (id, tweak, value) = (text(id), text(tweak), text(value_json));
    guarded(move || {
        let v: Value = serde_json::from_str(&value).unwrap_or(Value::String(value.clone()));
        tweaks::set(&mut Machine::open(&id)?, &tweak, &v)
    })
}

#[no_mangle]
pub unsafe extern "C" fn nvm_tweak_prepare_json(id: *const c_char, tweak: *const c_char) -> *mut c_char {
    let (id, tweak) = (text(id), text(tweak));
    guarded(move || tweaks::prepare(&Machine::open(&id)?, &tweak))
}

#[no_mangle]
pub unsafe extern "C" fn nvm_tweaks_restart_json(id: *const c_char) -> *mut c_char {
    let id = text(id);
    guarded(move || tweaks::restart(&Machine::open(&id)?))
}

#[no_mangle]
pub unsafe extern "C" fn nvm_tweaks_model_json(model: *const c_char, settings_json: *const c_char) -> *mut c_char {
    let (model, settings) = (text(model), text(settings_json));
    guarded(move || {
        let m = machine::model(&model).ok_or_else(|| anyhow::anyhow!("unknown model"))?;
        let s: Value = serde_json::from_str(&settings).unwrap_or(json!({}));
        Ok(tweaks::model_view(&m, &s))
    })
}

#[no_mangle]
pub unsafe extern "C" fn nvm_tweaks_choose_json(id: *const c_char, choice_json: *const c_char) -> *mut c_char {
    let (id, choice) = (text(id), text(choice_json));
    guarded(move || {
        let c: Value = serde_json::from_str(&choice)?;
        tweaks::apply_choice(&mut Machine::open(&id)?, &c)
    })
}
