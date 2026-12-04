//! The gates of phase 1 in unit tests: every description of src/testdata/hw (cfg.rs's
//! descriptions of today's models from their stock printer.cfg, golden printers' printer.json
//! with what `prepare` adds, a run's with an attached probe) goes through a machine file - written
//! and read back - and comes out byte for byte; the machine files pass `check`; the library is
//! valid and complete; the topology is runner.rs's.

use super::*;
use serde_json::{json, Value};

/// (fixture, model, settings, attachments)
fn fixtures() -> Vec<(&'static str, &'static str, Value, Value)> {
    let none = json!({});
    vec![
        ("desc-ke.json", "ender3-v3-ke", none.clone(), none.clone()),
        ("desc-cr10se.json", "cr10-se", none.clone(), none.clone()),
        ("desc-k1.json", "k1", none.clone(), none.clone()),
        ("desc-k1max.json", "k1-max", none.clone(), none.clone()),
        ("desc-k1c.json", "k1c", none.clone(), none.clone()),
        ("desc-k1se.json", "k1-se", none.clone(), none.clone()),
        ("desc-k1maxcfsc.json", "k1max-cfsc", none.clone(), none.clone()),
        ("desc-hi.json", "hi", none.clone(), none.clone()),
        ("desc-hicfs.json", "hi", none.clone(), none.clone()),
        ("desc-v4.json", "ender3-v4", none.clone(), none.clone()),
        ("desc-k2.json", "k2", none.clone(), none.clone()),
        ("desc-k2pro.json", "k2-pro", none.clone(), none.clone()),
        ("desc-k3.json", "k3", none.clone(), none.clone()),
        ("desc-k3stock.json", "k3", none.clone(), none.clone()),
        ("desc-i7.json", "sparkx-i7", none.clone(), none.clone()),
        ("desc-i8-on-i7.json", "sparkx-i8", none.clone(), none.clone()),
        ("desc-i8own.json", "sparkx-i8-own", none.clone(), none.clone()),
        ("desc-sv08.json", "sovol-sv08", none.clone(), none.clone()),
        ("desc-u1.json", "snapmaker-u1", none.clone(), none.clone()),
        ("full-hi-cfs-stock.json", "hi", json!({"network": "wifi", "cfs": "on"}), none.clone()),
        ("full-k1c-simpleaf-cfs-afc.json", "k1c", json!({"network": "ethernet", "hardware": "stock", "cfs_kit": "on", "cfs": 1}), none.clone()),
        ("full-k1c-stock.json", "k1c", json!({"network": "ethernet"}), none.clone()),
        ("full-k3-stock.json", "k3", json!({"network": "wifi"}), none.clone()),
        ("full-u1-stock.json", "snapmaker-u1", json!({"network": "wifi"}), none.clone()),
        ("full-k1max-cfsc-stock.json", "k1max-cfsc", json!({"network": "both"}), none.clone()),
        ("run-probe-ke.json", "ender3-v3-ke", json!({"network": "wifi"}),
         json!({"adapters": [], "units": [], "probes": [{"name": "bltouch", "type": "bltouch", "on": "crtouch-port", "pins": ["0:PC13", "0:PC14"],
                "x_offset": 0.0, "y_offset": 27.0, "z": 2.0, "spread": 0.003, "drift": 0.0, "seed": 50206, "unplugs": "built-in CR-Touch"}]})),
    ]
}

fn fixture(name: &str) -> (String, Value) {
    let path = std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("src/testdata/hw").join(name);
    let text = std::fs::read_to_string(&path).unwrap_or_else(|e| panic!("{}: {e}", path.display()));
    let v: Value = serde_json::from_str(&text).unwrap();
    (text, v)
}

fn machine_file(d: &Value, model: &str, settings: &Value, attachments: &Value) -> Value {
    let cx = import::Context { model: crate::machine::model(model).unwrap_or_else(|| panic!("no model {model}")), settings: settings.clone(), attachments: attachments.clone() };
    let mut hw = import::from_description(d, &cx).unwrap();
    import::settings(&mut hw, settings, &cx.model);
    import::attachments(&mut hw, attachments);
    hw
}

#[test]
fn every_description_comes_back_byte_for_byte() {
    for (name, model, settings, attachments) in fixtures() {
        let (text, d) = fixture(name);
        // (the fixture as serde_json writes it: describe's output, printer.json)
        assert_eq!(serde_json::to_string_pretty(&d).unwrap().trim_end(), text.trim_end(), "{name}: the fixture is not as serde_json writes it");
        let hw = machine_file(&d, model, &settings, &attachments);
        // written and read back, as a printer's hardware.json is
        let back: Value = serde_json::from_str(&serde_json::to_string_pretty(&hw).unwrap()).unwrap();
        let made = compile::printer_json(&back).unwrap_or_else(|e| panic!("{name}: {e:#}"));
        assert_eq!(serde_json::to_string_pretty(&made).unwrap(), serde_json::to_string_pretty(&d).unwrap(), "{name}");
        // (run-probe-ke.json was written by an older build, its "guesses" amid the keys: kept by "sim_order")
        assert_eq!(hw.get("sim_order").is_some(), name == "run-probe-ke.json", "{name}: the description's keys in an order compile does not make by itself");
    }
}

/// A thermistor nothing wires (cfg.rs "unwired_sensors") goes through the machine file and comes back as it was.
#[test]
fn unwired_sensors_come_back() {
    let (_, mut d) = fixture("desc-ke.json");
    d["unwired_sensors"] = serde_json::json!([{"mcu": 0, "channel": 15, "section": "heater_generic chamber_heater", "pin": "PC5"}]);
    let hw = machine_file(&d, "ender3-v3-ke", &serde_json::json!({}), &serde_json::json!({}));
    let back: Value = serde_json::from_str(&serde_json::to_string_pretty(&hw).unwrap()).unwrap();
    let made = compile::printer_json(&back).unwrap();
    assert_eq!(serde_json::to_string_pretty(&made).unwrap(), serde_json::to_string_pretty(&d).unwrap());
    assert!(hw.get("sim_order").is_none());
}

#[test]
fn machine_files_of_todays_models_check_without_errors() {
    for (name, model, settings, attachments) in fixtures() {
        let (_, d) = fixture(name);
        let hw = machine_file(&d, model, &settings, &attachments);
        let errors: Vec<_> = check::check(&hw).into_iter().filter(|i| i.level == "error").collect();
        assert!(errors.is_empty(), "{name}: {errors:?}");
        // every chip on a board of the library, and a host board
        for b in hw["boards"].as_array().unwrap() {
            assert!(b["part"].is_string(), "{name}: board {} has no part in the library", b["id"]);
        }
        // pins as references, analogue inputs as pins, drivers by name: no description numbers left in the parts
        let text = serde_json::to_string(&hw["parts"]).unwrap();
        assert!(!text.contains("\"adc_channel\"") && !text.contains("\"adc_mcu\""), "{name}: an analogue input left as a number");
        assert!(!regex::Regex::new(r#""\d:P[A-K]\d+""#).unwrap().is_match(&text), "{name}: a pin left in the description's form");
    }
}

#[test]
fn the_config_stage_is_what_cfg_makes() {
    // a full printer.json, compiled up to cfg.rs's stage, is that printer.json without what the
    // mods, the settings and the run add
    let (_, d) = fixture("full-k1c-simpleaf-cfs-afc.json");
    let hw = machine_file(&d, "k1c", &json!({"cfs_kit": "on", "cfs": 1}), &json!({}));
    let config = compile::printer_json_upto(&hw, Stage::Config).unwrap();
    for k in ["kit", "box", "guesses", "cut_switch"] {
        assert!(config.get(k).is_none(), "{k}");
    }
    assert!(config["held_low"].as_object().unwrap().len() < d["held_low"].as_object().unwrap().len(), "the kit's head sensor is the kit's");
    let kit_parts: Vec<&Value> = hw["parts"].as_array().unwrap().iter().filter(|p| p["stage"] == "kit").collect();
    assert_eq!(kit_parts.len(), 3, "{kit_parts:?}");
}

#[test]
fn every_model_has_a_machine_file() {
    let models: Vec<Value> = serde_json::from_str(include_str!("../models.json")).unwrap();
    let described: Vec<&str> = fixtures().iter().map(|f| f.1).collect();
    for m in &models {
        let id = m["id"].as_str().unwrap();
        if described.contains(&id) {
            continue;
        }
        if m["pad"].is_string() {
            // a model with a board whose configuration is not among the fixtures: its boards are in the library
            assert!(library::host_board_for(m["pad"].as_str().unwrap(), m["variant"].as_str()).is_some(), "{id}: no host board");
            assert!(library::board_for(id, "mcu").is_some(), "{id}: no mainboard");
            continue;
        }
        let hw = import::model_only(m);
        assert_eq!(hw["kinematics"]["type"], m["kinematics"], "{id}");
        assert!(check::check(&hw).iter().all(|i| i.level != "error" || i.at == "compile"), "{id}: {:?}", check::check(&hw));
    }
}

#[test]
fn library_files_listed() {
    let root = std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("parts");
    fn walk(d: &std::path::Path, root: &std::path::Path, out: &mut Vec<String>) {
        for e in std::fs::read_dir(d).unwrap().flatten() {
            let p = e.path();
            if p.is_dir() {
                walk(&p, root, out);
            } else if p.extension().is_some_and(|x| x == "json") {
                out.push(p.strip_prefix(root).unwrap().to_string_lossy().replace('\\', "/"));
            }
        }
    }
    let mut on_disk = Vec::new();
    walk(&root, &root, &mut on_disk);
    on_disk.sort();
    let mut listed: Vec<String> = library::library().files.keys().map(|k| format!("{k}.json")).collect();
    listed.sort();
    assert_eq!(on_disk, listed, "host/core/src/hw/library_files.rs must list every file of host/core/parts");
}

#[test]
fn library_is_valid() {
    let errors = library::validate_all();
    assert!(errors.is_empty(), "{errors:#?}");
    // every part a machine file can name is in the library
    for (name, model, settings, attachments) in fixtures() {
        let (_, d) = fixture(name);
        let hw = machine_file(&d, model, &settings, &attachments);
        for p in hw["parts"].as_array().unwrap() {
            if let Some(r) = p["part"].as_str() {
                assert!(library::device(r).is_some(), "{name}: part {r}");
            }
        }
    }
}

#[test]
fn library_validation_finds_mistakes() {
    let bad = json!({"schema": "board", "id": "x/y", "name": "Y", "chips": [{"id": "mcu", "family": "gd32f303"}],
                     "pins": {"PZ1": {}}, "connectors": {"A": {"pins": {"s": "PH3"}}}, "sources": ["here"]});
    let e = library::validate("boards/x/z.json", &bad);
    assert!(e.iter().any(|e| e.contains("\"id\" must be")), "{e:?}");
    assert!(e.iter().any(|e| e.contains("PZ1")), "{e:?}");
    assert!(e.iter().any(|e| e.contains("PH3")), "{e:?}");
    let dev = json!({"schema": "device", "id": "fan/x", "kind": "fan", "name": "X", "machine_kinds": ["fan"], "pins": {"a": {"dir": "sideways"}}, "sources": []});
    let e = library::validate("devices/fan/x.json", &dev);
    assert!(e.iter().any(|e| e.contains("sources")) && e.iter().any(|e| e.contains("dir")), "{e:?}");
}

#[test]
fn analogue_inputs_by_pin() {
    assert_eq!(library::adc_channel("gd32f303", "PC5"), Some(15));
    assert_eq!(library::adc_pin("gd32f303", 8).as_deref(), Some("PB0"));
    // the GD32H737's three converters (cfg.rs H737_ADC)
    assert_eq!(library::adc_channel("gd32h737", "PC2"), Some(64));
    assert_eq!(library::adc_channel("gd32h737", "PA0"), Some(16));
    assert!(library::chip_has_pin("gd32h737", "PJ4"));
    assert!(!library::chip_has_pin("gd32e230", "PD2"));
    assert!(library::chip_has_pin("at32f415", "PF4"));
}

#[test]
fn check_finds_mistakes() {
    let (_, d) = fixture("desc-ke.json");
    let mut hw = machine_file(&d, "ender3-v3-ke", &json!({}), &json!({}));
    let x = hw["parts"].as_array_mut().unwrap().iter_mut().find(|p| p["id"] == "stepper_x").unwrap();
    x["sim"]["step"] = json!("mcu:PZ9");
    x["sim"]["driver"] = json!("nobody");
    let issues = check::check(&hw);
    assert!(issues.iter().any(|i| i.level == "error" && i.what.contains("PZ9")), "{issues:?}");
    assert!(issues.iter().any(|i| i.level == "error" && i.what.contains("nobody")), "{issues:?}");
    // a chip set to simulated whose family has no simulated engine
    let (_, d) = fixture("desc-sv08.json");
    let mut hw = machine_file(&d, "sovol-sv08", &json!({}), &json!({}));
    hw["boards"][1]["chips"][0]["run"] = json!("simulated");
    assert!(check::check(&hw).iter().any(|i| i.level == "error" && i.what.contains("simulated engine")));
}

#[test]
fn labels_of_a_board_resolve() {
    assert_eq!(library::label_pin("generic/klipper-can-toolhead", "mcu", "TH0").as_deref(), Some("PA0"));
    assert_eq!(library::label_pin("generic/klipper-can-toolhead", "mcu", "CAN.rx").as_deref(), Some("PB8"));
    assert_eq!(library::label_pin("generic/klipper-can-toolhead", "mcu", "CAN"), None);
}

#[test]
fn settings_and_attachments_go_into_the_machine_file() {
    let (_, d) = fixture("desc-k1c.json");
    let hw = machine_file(&d, "k1c", &json!({"chips": "simulated", "usb_hub": "on", "cfs": 2, "hardware": "stock", "fast_heat": "on"}),
                          &json!({"probes": [{"name": "bltouch", "type": "bltouch", "pins": ["PC13", "nozzle_mcu:PA8"], "x_offset": -30.0, "y_offset": 0.0}],
                                  "cameras": [{"name": "cam", "type": "webcam", "pos": [0, -50, 200], "look": [110, 110, 0], "on": "frame"}]}));
    let chips: Vec<&Value> = hw["boards"].as_array().unwrap().iter().flat_map(|b| b["chips"].as_array().unwrap()).collect();
    assert!(chips.iter().filter(|c| c["core"] != true).all(|c| c["run"] == "simulated"), "{chips:?}");
    assert_eq!(hw["boards"][0]["options"]["usb_hub"], "on");
    assert_eq!(hw["firmware_config"]["hardware_from"], "stock");
    assert_eq!(hw["units"][0]["part"], "unit/creality-cfs");
    assert_eq!(hw["sim_settings"]["fast_heat"], "on");
    let a = hw["attachments"].as_array().unwrap();
    assert_eq!(a[0]["pins"], json!(["mcu:PC13", "nozzle:PA8"]));
    assert_eq!(a[0]["mount"], "head");
    assert_eq!(a[1]["kind"], "camera");
    assert_eq!(a[1]["mount"], "frame");
    assert_eq!(a[1]["pose"]["look"], json!([110, 110, 0]));
}

#[test]
fn topology_is_runners() {
    use crate::runner;
    let dir = std::env::temp_dir().join(format!("scribbler-hw-topology-{}", std::process::id()));
    std::fs::create_dir_all(&dir).unwrap();
    for (name, model, settings, attachments) in fixtures().into_iter().filter(|f| f.0.starts_with("desc-")) {
        let (_, d) = fixture(name);
        for sim in [false, true] {
            let settings = if sim && name == "desc-k1c.json" { json!({"chips": "simulated"}) } else { settings.clone() };
            let hw = machine_file(&d, model, &settings, &attachments);
            let t = compile::topology(&hw).unwrap();
            let chips = runner::chips(&d).unwrap();
            assert_eq!(t["chips"].as_array().unwrap().len(), chips.len(), "{name}");
            let board = crate::board::Board::of_model(&crate::machine::model(model).unwrap()).unwrap();
            assert_eq!(t["soc"]["emulator"], board.emulator(), "{name}");
            for (c, e) in chips.iter().zip(t["chips"].as_array().unwrap()) {
                assert_eq!(e["n"], json!(c.n), "{name}");
                assert_eq!(e["name"], json!(c.name), "{name}");
                assert_eq!(e["line"]["uart"].as_u64().map(|u| u as u32).unwrap_or(runner::NO_UART), c.uart, "{name}");
                assert_eq!(e["stand_in_as"].as_str(), c.stand_in_as.as_deref(), "{name}");
                let mut ends = crate::qmp::Endpoints::new(&dir);
                let kernel = std::path::Path::new("fw").join(&c.firmware);
                let args = runner::chip_args(&board, &settings, c, &kernel, &mut ends);
                let m = args.iter().position(|a| a == "-M").map(|i| args[i + 1].to_string_lossy().to_string()).unwrap();
                let mut want = format!("{},{}", e["machine"].as_str().unwrap(), e["options"].as_str().unwrap());
                if e["run"] == "simulated" {
                    want.push_str(&format!(",sim={}", kernel.display()));
                }
                assert_eq!(m, want, "{name} chip {}", c.name);
                assert_eq!(args.iter().any(|a| a == "-kernel"), e["kernel"].is_string(), "{name}");
            }
            if let Some(core) = runner::core(&d, chips.len()) {
                assert_eq!(t["core"]["name"], json!(core.name));
                assert_eq!(t["core"]["line"]["uart"], json!(core.uart));
            }
        }
    }
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn the_switch() {
    std::env::remove_var(SWITCH_ENV);
    assert!(!switched_on(&json!({})));
    assert!(switched_on(&json!({"machine_file": "on"})));
    assert!(!switched_on(&json!({"machine_file": "off"})));
}

#[test]
fn a_tree() {
    let (_, d) = fixture("desc-k3.json");
    let hw = machine_file(&d, "k3", &json!({}), &json!({}));
    let t = show::tree(&hw).join("\n");
    assert!(t.contains("chip mcu gd32h737"), "{t}");
    assert!(t.contains("stepper_x [stepper] motor/mclib-stepper joint x"), "{t}");
    assert!(t.contains("tool heads: 0"), "{t}");
}
