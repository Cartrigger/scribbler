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

/// The newest file matching one of the patterns, in the first directory that has one. A
/// pattern may name a directory below ("hi/*.img").
pub fn find(patterns: &[String]) -> Option<PathBuf> {
    for d in crate::paths::firmware_dirs() {
        for p in patterns {
            let (dir, file) = match p.rsplit_once('/') {
                Some((sub, file)) => (d.join(sub), file),
                None => (d.clone(), p.as_str()),
            };
            if let Some(f) = crate::cfg::matching(&dir, file).pop() {
                return Some(f);
            }
        }
    }
    None
}

/// How a model's firmware becomes an image: its board's way ("creality-ingenic", "creality-allwinner").
pub fn image_kind(model: &Value) -> String {
    crate::board::Board::of_model(model).or_else(|| crate::board::Board::by_id("nebula")).map(|b| b.image_kind().to_string()).unwrap_or_else(|| "creality-ingenic".into())
}

/// Creality's public firmware list, asked as its download page asks (the same request, with
/// the same headers, as nocry's catalogue makes; nothing of this computer or its user is in it).
fn creality_search(series: &str) -> Result<Vec<Value>> {
    let mut out: Vec<Value> = Vec::new();
    for page in 1..=20 {
        let rid = format!("{:032x}", std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH)?.as_nanos());
        let body = serde_json::json!({"type": 2, "seriesId": series, "page": page, "pageSize": 100});
        let resp = ureq::post("https://admin.crealitycloud.com/api/cxy/search/firmwareSearch")
            .timeout(std::time::Duration::from_secs(30))
            .set("Content-Type", "application/json")
            .set("User-Agent", "Mozilla/5.0 nocry")
            .set("__CXY_OS_VER_", "not set")
            .set("__CXY_PLATFORM_", "2")
            .set("__CXY_BRAND_", "creality")
            .set("__CXY_APP_CH_", "not set")
            .set("__CXY_DUID_", "not set")
            .set("__CXY_APP_ID_", "cxy-gen2")
            .set("__CXY_APP_VER_", "7.3.28")
            .set("__CXY_OS_LANG_", "0")
            .set("__CXY_TIMEZONE_", "0")
            .set("__CXY_REQUESTID_", &rid)
            .send_string(&body.to_string())
            .context("could not reach Creality's server (no internet connection?)")?;
        let v: Value = serde_json::from_reader(resp.into_reader()).context("unexpected answer from Creality's server")?;
        if v["code"].as_i64() != Some(0) {
            bail!("Creality's server refused the request: {}", v["msg"].as_str().unwrap_or(""));
        }
        let list = v["result"]["list"].as_array().cloned().unwrap_or_default();
        let n = list.len();
        out.extend(list);
        if n == 0 || out.len() as u64 >= v["result"]["count"].as_u64().unwrap_or(0) {
            break;
        }
    }
    Ok(out)
}

/// Of the records of a series, the newest update file for a printer (by its internal name,
/// "F018") whose name begins as said: (address, file name, bytes).
pub fn newest_listed(records: &[Value], internal: &str, prefix: &str) -> Option<(String, String, u64)> {
    records
        .iter()
        .filter(|r| r["subType"].as_array().is_some_and(|a| a.iter().any(|x| x["internalName"] == internal)))
        .filter_map(|r| {
            let (file, url) = (r["name"].as_str()?, r["downloadUrl"].as_str()?);
            // "....img", or with a mark after it ("....img_GJ", as the Ender-3 V4's is named)
            (file.rsplit('.').next().is_some_and(|e| e == "img" || e.starts_with("img_")) && file.contains("_ota_") && file.starts_with(prefix) && url.starts_with("https://"))
                .then(|| (r["createTime"].as_i64().unwrap_or(0), (url.to_string(), file.to_string(), r["firmwareSize"].as_u64().unwrap_or(0))))
        })
        .max_by_key(|(t, _)| *t)
        .map(|(_, f)| f)
}

/// The newest firmware of a printer that nocry's catalogue does not list, from Creality:
/// `fetch` is {"series", "internal", "prefix"} of models.json. The download is checked against
/// the md5 that is part of its address.
fn fetch_listed(fetch: &Value) -> Result<PathBuf> {
    let (series, internal) = (fetch["series"].as_str().unwrap_or(""), fetch["internal"].as_str().unwrap_or(""));
    let records = creality_search(series)?;
    let Some((url, file, size)) = newest_listed(&records, internal, fetch["prefix"].as_str().unwrap_or("")) else {
        bail!("Creality's server lists no firmware for {internal}");
    };
    if catalog::url_md5(&url).is_none() {
        bail!("the address of {file} carries no checksum to verify the download with; nothing was downloaded");
    }
    catalog::download(&url, &file, size, &catalog::default_data_dir().join("firmware"))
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
        } else if fw["fetch"].is_object() {
            say(&format!("fetching the {name}'s firmware from Creality"));
            path = Some(fetch_listed(&fw["fetch"])?);
        }
    }
    let Some(path) = path else {
        // a maker that publishes no address a program could fetch from: where a person finds the file
        let whence = fw["where"].as_str().map(|w| format!(" {w}")).unwrap_or_default();
        bail!("no firmware for the {name}: put one of {} into {}.{whence}", strings(&fw["files"]).join(", "), crate::paths::firmware_dirs()[0].display());
    };
    if image_kind(model).starts_with("creality-allwinner") || image_kind(model) == crate::sovol::KIND {
        // an update of this kind brings its boot package along
        return Ok((path, None));
    }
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
    // the K1 family's CFS-C line keeps Klipper and the chips' firmware in apps/ of its squashfs
    if root.join("apps/usr/share/klipper/config").is_dir() && root.join("apps/lib/firmware").is_dir() {
        return Ok(root);
    }
    say("reading the firmware's Klipper files");
    // a swupdate archive (Creality's Allwinner printers) has the system image as its "rootfs";
    // anything else is nocry's business
    let head = {
        let mut h = [0u8; 6];
        std::fs::File::open(firmware).and_then(|mut f| f.read_exact(&mut h)).map(|_| h).unwrap_or_default()
    };
    let (member, pkg);
    let rootfs: &[u8] = if &head == b"070701" || &head == b"070702" {
        member = crate::allwinner::member(firmware, "rootfs")?;
        &member
    } else {
        pkg = restore::Package::load(firmware)?;
        &pkg.rootfs[..]
    };
    let tmp = root.with_extension("part");
    let _ = std::fs::remove_dir_all(&tmp);
    extract(rootfs, &["usr/share/klipper/config", "usr/share/klipper/fw", "apps/usr/share/klipper/config", "apps/lib/firmware"], &tmp)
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

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    #[test]
    fn newest_of_a_series() {
        let records = vec![
            json!({"name": "CR4NU200360C20_ota_img_V1.1.0.60.img", "downloadUrl": "https://file.example/0123456789abcdef0123456789abcdef/a.img", "firmwareSize": 10,
                   "createTime": 100, "subType": [{"internalName": "F018"}]}),
            json!({"name": "CR4NU200360C20_ota_img_V1.1.0.79.img", "downloadUrl": "https://file.example/fedcba9876543210fedcba9876543210/b.img", "firmwareSize": 20,
                   "createTime": 300, "subType": [{"internalName": "F009"}, {"internalName": "F018"}]}),
            json!({"name": "CR4NU200360C20_ota_img_V9.img", "downloadUrl": "https://file.example/x/c.img", "createTime": 900, "subType": [{"internalName": "F027"}]}),
            json!({"name": "F018_release_notes.pdf", "downloadUrl": "https://file.example/x/d.pdf", "createTime": 800, "subType": [{"internalName": "F018"}]}),
            json!({"name": "CR4NU200360C20_ota_img_V2.img", "downloadUrl": "http://file.example/x/e.img", "createTime": 700, "subType": [{"internalName": "F018"}]}),
        ];
        let (url, file, size) = newest_listed(&records, "F018", "CR4NU200360C20_").unwrap();
        assert_eq!(file, "CR4NU200360C20_ota_img_V1.1.0.79.img");
        assert_eq!(size, 20);
        assert_eq!(catalog::url_md5(&url).as_deref(), Some("fedcba9876543210fedcba9876543210"));
        assert!(newest_listed(&records, "F099", "").is_none());
    }
}
