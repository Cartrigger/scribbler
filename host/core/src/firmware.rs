//! Firmware: finding a model's, taking the Klipper files out of it, writing it to a new eMMC
//! image as the factory does (nocry's own code for that), and what a chip's firmware says about
//! itself.

use anyhow::{anyhow, bail, Context, Result};
use nocry_core::{catalog, restore};
use serde_json::Value;
use std::io::{Cursor, Read};
use std::path::{Path, PathBuf};

/// The dictionary a Klipper firmware carries (zlib-compressed JSON): its commands and its configuration.
pub fn dictionary(path: &Path) -> Option<Value> {
    let b = std::fs::read(path).ok()?;
    for i in 0..b.len().saturating_sub(2) {
        if b[i] == 0x78 && matches!(b[i + 1], 0x01 | 0x9c | 0xda) {
            let mut out = Vec::new();
            let mut z = flate2::read::ZlibDecoder::new(&b[i..]);
            // what follows the dictionary in the file is not its business
            let _ = z.read_to_end(&mut out);
            if let Ok(v) = serde_json::from_slice::<Value>(&out) {
                if v.get("config").is_some() {
                    return Some(v);
                }
            }
        }
    }
    None
}

/// The newest file matching one of the patterns, in the first directory that has one.
pub fn find(patterns: &[String]) -> Option<PathBuf> {
    for d in crate::paths::firmware_dirs() {
        for p in patterns {
            if let Some(f) = crate::cfg::matching(&d, p).pop() {
                return Some(f);
            }
        }
    }
    None
}

fn strings(v: &Value) -> Vec<String> {
    v.as_array().into_iter().flatten().filter_map(|s| s.as_str().map(str::to_string)).collect()
}

/// (system firmware, boot loader package or None) for a model of models.json; fetched from
/// Creality's servers through nocry's catalogue when not at hand.
pub fn for_model(model: &Value, say: &dyn Fn(&str)) -> Result<(PathBuf, Option<PathBuf>)> {
    let fw = &model["firmware"];
    let name = model["name"].as_str().unwrap_or("printer");
    let mut path = find(&strings(&fw["files"]));
    if path.is_none() {
        if let Some(key) = fw["fetch"].as_str() {
            say(&format!("fetching the {name}'s firmware from Creality"));
            let dir = catalog::default_data_dir();
            let c = catalog::load(Some(&dir));
            let (_, f) = catalog::find(&c, key, "latest")?;
            path = Some(catalog::download(&f.url, &f.file, f.size, &dir.join("firmware"))?);
        }
    }
    let Some(path) = path else {
        bail!("no firmware for the {name}: put one of {} into {}", strings(&fw["files"]).join(", "), crate::paths::firmware_dirs()[0].display());
    };
    let mut boot = None;
    if path.extension().map(|e| e != "ingenic").unwrap_or(true) {
        // an update file has no boot loader in it
        boot = find(&strings(&fw["boot"]));
        if boot.is_none() {
            bail!("the {name}'s firmware is an update file without a boot loader; a .ingenic package of the same board family is needed for that ({})", strings(&fw["boot"]).join(", "));
        }
    }
    Ok((path, boot))
}

/// The firmware's Klipper files (the printers' configurations and the chips' firmware), taken
/// out of its system image once: the directory that has usr/share/klipper/{config,fw}.
pub fn unpacked(firmware: &Path, say: &dyn Fn(&str)) -> Result<PathBuf> {
    let name = firmware.file_name().unwrap_or_default();
    let root = crate::paths::cache().join(name).join("root");
    if root.join("usr/share/klipper/config").is_dir() && root.join("usr/share/klipper/fw").is_dir() {
        return Ok(root);
    }
    say("reading the firmware's Klipper files");
    let pkg = restore::Package::load(firmware)?;
    let tmp = root.with_extension("part");
    let _ = std::fs::remove_dir_all(&tmp);
    extract(&pkg.rootfs[..], &["usr/share/klipper/config", "usr/share/klipper/fw"], &tmp)
        .with_context(|| format!("reading the system image of {}", name.to_string_lossy()))?;
    let _ = std::fs::remove_dir_all(&root);
    std::fs::rename(&tmp, &root)?;
    Ok(root)
}

/// The regular files under some directories of a squashfs image, written out under `to`.
fn extract(image: &[u8], dirs: &[&str], to: &Path) -> Result<()> {
    use backhand::{FilesystemReader, InnerNode};
    let fs = FilesystemReader::from_reader(Cursor::new(image)).map_err(|e| anyhow!("not a system image this program can read: {e}"))?;
    let mut n = 0;
    for node in fs.files() {
        let rel = node.fullpath.strip_prefix("/").unwrap_or(&node.fullpath);
        if !dirs.iter().any(|d| rel.starts_with(d)) {
            continue;
        }
        if let InnerNode::File(file) = &node.inner {
            let out = to.join(rel);
            std::fs::create_dir_all(out.parent().unwrap())?;
            let mut data = Vec::new();
            fs.file(file).reader().read_to_end(&mut data)?;
            std::fs::write(out, data)?;
            n += 1;
        }
    }
    if n == 0 {
        bail!("no Klipper files in it");
    }
    Ok(())
}

pub const IMAGE_BYTES: u64 = 7_819_231_232; // the 8 GB eMMC of these boards

/// A new eMMC image with the firmware on it, as it leaves the factory: boot area, both system
/// slots, an identity record with a generated serial number, empty data partitions.
pub fn new_image(image: &Path, os: &Path, boot: Option<&Path>, model: Option<&str>, board: Option<&str>, say: &dyn Fn(&str)) -> Result<()> {
    let f = std::fs::File::create(image)?;
    crate::disk::make_sparse(&f);
    f.set_len(IMAGE_BYTES)?;
    drop(f);
    let pkg = restore::Package::load(os)?;
    say(&format!("firmware {} {}", pkg.ota_board.as_deref().unwrap_or("?"), pkg.ota_version.as_deref().unwrap_or("?")));
    let boot_bytes = boot.map(restore::load_boot).transpose()?;
    let t = restore::Target::open(image, true, false)?;
    let opts = restore::Options {
        model: model.map(str::to_string),
        board: board.map(str::to_string),
        sn: None,
        mac: None,
        sn_prefix: None,
        new_identity: false,
        keep_userdata: false,
        wipe: restore::Wipe::Quick,
        factory_guids: false,
        force_model: false,
        repair: false,
        force_boot: false,
        keep_overlay: false,
        wipe_overlay: false,
        rewrite: false,
    };
    let plan = restore::plan(&t, &pkg, boot_bytes, &opts)?;
    for n in &plan.notes {
        say(n);
    }
    say(&format!("writing {} MiB to a new eMMC image, as the factory does", plan.bytes() >> 20));
    plan.execute(&t)?;
    Ok(())
}

/// Fetches a file over HTTPS into the cache, once.
pub fn fetched(name: &str, url: &str) -> Result<PathBuf> {
    let to = crate::paths::cache().join("klipper").join(name);
    if to.exists() {
        return Ok(to);
    }
    std::fs::create_dir_all(to.parent().unwrap())?;
    let mut data = Vec::new();
    ureq::get(url).call().with_context(|| format!("fetching {url}"))?.into_reader().take(4 << 20).read_to_end(&mut data)?;
    let part = to.with_extension("part");
    std::fs::write(&part, data)?;
    std::fs::rename(part, &to)?;
    Ok(to)
}

/// Sends what nocry's code reports while it works (lines, and progress about twice a second) to `say`.
pub fn on_progress(say: impl Fn(&str) + Send + Sync + 'static) {
    use nocry_core::events::{set_sink, Event};
    let last = std::sync::Mutex::new(std::time::Instant::now());
    set_sink(move |e| match e {
        Event::Log(l) => say(&l),
        Event::Progress { what, done, total, .. } => {
            let mut t = last.lock().unwrap();
            if t.elapsed().as_millis() >= 500 {
                *t = std::time::Instant::now();
                say(&format!("{what}: {} of {} MiB", done >> 20, total >> 20));
            }
        }
        Event::ProgressEnd => {}
    });
}
