//! `recipe` and `golden`: recipes, the scripted setup steps that make golden printers from the
//! user's own firmware (`scribbler_core::recipe`).

use anyhow::{bail, Result};
use scribbler_core::recipe::{self, Make, Options};
use std::path::PathBuf;

/// Words, --options (with a value where named in `with_value`) and name=value parameters.
fn split(args: &[String], with_value: &[&str]) -> Result<(Vec<String>, Vec<(String, String)>, serde_json::Map<String, serde_json::Value>)> {
    let (mut words, mut opts, mut params) = (Vec::new(), Vec::new(), serde_json::Map::new());
    let mut it = args.iter();
    while let Some(a) = it.next() {
        if let Some(name) = a.strip_prefix("--") {
            let (name, inline) = match name.split_once('=') {
                Some((n, v)) => (n.to_string(), Some(v.to_string())),
                None => (name.to_string(), None),
            };
            if with_value.contains(&name.as_str()) {
                let Some(v) = inline.or_else(|| it.next().cloned()) else { bail!("--{name} needs a value") };
                opts.push((name, v));
            } else {
                opts.push((name, String::new()));
            }
        } else if let Some((k, v)) = a.split_once('=') {
            params.insert(k.to_string(), serde_json::json!(v));
        } else {
            words.push(a.clone());
        }
    }
    Ok((words, opts, params))
}

fn opt<'a>(opts: &'a [(String, String)], name: &str) -> Option<&'a str> {
    opts.iter().rev().find(|(n, _)| n == name).map(|(_, v)| v.as_str())
}

fn check(opts: &[(String, String)], known: &[&str]) -> Result<()> {
    for (n, _) in opts {
        if !known.contains(&n.as_str()) {
            bail!("unknown option --{n}");
        }
    }
    Ok(())
}

fn say(l: &str) {
    eprintln!("{l}");
}

/// `recipe list [--json] | show ID | run PRINTER ID [param=value ...] [--hidden] [--verbose]`
pub fn recipe(args: &[String]) -> Result<()> {
    let (words, opts, params) = split(&args[1..], &[])?;
    match words.first().map(String::as_str).unwrap_or("list") {
        "list" => {
            check(&opts, &["json"])?;
            let all = recipe::all();
            if opt(&opts, "json").is_some() {
                println!("{}", serde_json::to_string_pretty(&all.iter().map(|r| r.summary()).collect::<Vec<_>>())?);
                return Ok(());
            }
            for r in &all {
                let s = r.summary();
                let made: Vec<String> = s["snapshots"].as_array().into_iter().flatten()
                    .map(|x| format!("{}{}", x["snapshot"].as_str().unwrap_or(""), if x["made"] == true { " (made)" } else { "" })).collect();
                println!("{:<24} {:<10} {:<3} steps  from {:<24} -> {}", r.id, r.models().join(","), s["steps"], r.from_text(), made.join(", "));
                println!("{:<24} {}", "", r.title());
            }
        }
        "show" => {
            let Some(id) = words.get(1) else { bail!("recipe show ID") };
            let r = recipe::find(id)?;
            eprintln!("# {} ({})", r.id, r.source);
            println!("{}", serde_json::to_string_pretty(&r.v)?);
        }
        "run" => {
            check(&opts, &["hidden", "verbose"])?;
            let (Some(printer), Some(id)) = (words.get(1), words.get(2)) else { bail!("recipe run PRINTER RECIPE [name=value ...] [--hidden] [--verbose]") };
            let r = recipe::find(id)?;
            let o = Options { params, show: opt(&opts, "hidden").is_none(), verbose: opt(&opts, "verbose").is_some() };
            let done = recipe::run_on(printer, &r, &o, &say)?;
            println!("{} done on {printer} in {}", r.id, scribbler_core::snapshot::say_duration(done.took.as_secs_f64()));
        }
        w => bail!("recipe list | show ID | run PRINTER ID ... (not \"{w}\")"),
    }
    Ok(())
}

/// `golden make RECIPE [--model M] [--as NAME] [--replace] [--keep] [--with-base] [--adbd FILE]
/// [--hidden] [--verbose] [param=value ...]`; `golden list`
pub fn golden(args: &[String]) -> Result<()> {
    let (words, opts, params) = split(&args[1..], &["model", "as", "adbd"])?;
    match words.first().map(String::as_str).unwrap_or("list") {
        "list" => {
            for r in recipe::all() {
                for m in r.models() {
                    let name = r.snapshot_name(&m);
                    let state = match scribbler_core::snapshot::Snapshot::open(&name) {
                        Ok(s) => format!("made {}, took {}", s.meta["date"].as_str().unwrap_or(""), s.meta["took"].as_str().unwrap_or("?")),
                        Err(_) => "not made yet".into(),
                    };
                    println!("{:<28} {:<8} recipe {:<24} {state}", name, m, r.id);
                }
            }
        }
        "make" => {
            check(&opts, &["model", "as", "replace", "keep", "with-base", "adbd", "hidden", "verbose"])?;
            let Some(id) = words.get(1) else { bail!("golden make RECIPE [--model M] [--as NAME] [--replace] [--keep] [--with-base] [--adbd FILE] [name=value ...]") };
            let o = Make {
                recipe: id.clone(),
                model: opt(&opts, "model").map(str::to_string),
                name: opt(&opts, "as").map(str::to_string),
                replace: opt(&opts, "replace").is_some(),
                keep: opt(&opts, "keep").is_some(),
                with_base: opt(&opts, "with-base").is_some(),
                adbd: opt(&opts, "adbd").map(PathBuf::from),
                run: Options { params, show: opt(&opts, "hidden").is_none(), verbose: opt(&opts, "verbose").is_some() },
            };
            let meta = recipe::make(&o, &say)?;
            println!("{}", serde_json::to_string_pretty(&meta)?);
        }
        w => bail!("golden list | make RECIPE ... (not \"{w}\")"),
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn words_options_parameters() {
        let a: Vec<String> = ["make", "k1-simpleaf", "--model", "k1c", "saf_ref=main", "--keep", "--as=x"].iter().map(|s| s.to_string()).collect();
        let (w, o, p) = split(&a, &["model", "as"]).unwrap();
        assert_eq!(w, ["make", "k1-simpleaf"]);
        assert_eq!(opt(&o, "model"), Some("k1c"));
        assert_eq!(opt(&o, "as"), Some("x"));
        assert_eq!(opt(&o, "keep"), Some(""));
        assert_eq!(p["saf_ref"], "main");
    }
}
