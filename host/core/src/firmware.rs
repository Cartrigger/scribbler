//! Firmware: finding a model's, taking the Klipper files out of it, writing it to a new eMMC
//! image as the factory does (nocry's own code for that), and what a chip's firmware says about
//! itself.

use anyhow::{anyhow, bail, Context, Result};
use nocry_core::boards::FamilyId;
use nocry_core::{catalog, restore};
use serde_json::Value;
use std::io::{Cursor, Read};
use std::path::{Path, PathBuf};

/// The dictionary a Klipper firmware carries (zlib-compressed JSON): its commands and its configuration.
/// The file is the chip's flash, or an Intel HEX file of it (FlashForge's packages: eBoard.hex ...).
pub fn dictionary(path: &Path) -> Option<Value> {
    let raw = std::fs::read(path).ok()?;
    let b = if path.extension().is_some_and(|e| e.eq_ignore_ascii_case("hex")) { hex_data(&raw) } else { raw };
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

/// The data records of an Intel HEX file, one after the other (where they go does not matter for finding the dictionary)
fn hex_data(text: &[u8]) -> Vec<u8> {
    let mut out = Vec::new();
    for line in String::from_utf8_lossy(text).lines() {
        let line = line.trim();
        let Some(rec) = line.strip_prefix(':').and_then(|h| (0..h.len() / 2).map(|i| u8::from_str_radix(&h[2 * i..2 * i + 2], 16).ok()).collect::<Option<Vec<u8>>>()) else {
            continue;
        };
        if rec.len() >= 5 && rec[3] == 0 && rec.len() == rec[0] as usize + 5 {
            out.extend_from_slice(&rec[4..4 + rec[0] as usize]);
        }
    }
    out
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

/// The system firmware for a model of models.json; fetched from Creality's servers when not at
/// hand: through nocry's catalogue ("fetch": a key of it), as the newest Creality lists for the
/// printer ({"series", "internal", "prefix"}), or one file by its address ({"file", "url",
/// "size"}: the version a model was tried with; its address carries its md5).
pub fn for_model(model: &Value, say: &dyn Fn(&str)) -> Result<PathBuf> {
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
        } else if let (Some(url), Some(file), Some(sha256)) = (fw["fetch"]["url"].as_str(), fw["fetch"]["file"].as_str(), fw["fetch"]["sha256"].as_str()) {
            // one file by its address and its SHA-256 (Snapmaker's, which publishes a description with the hash beside each update)
            say(&format!("fetching the {name}'s firmware from {}", model["maker"].as_str().unwrap_or("its maker")));
            path = Some(fetch_checked(url, file, fw["fetch"]["size"].as_u64().unwrap_or(0), sha256, fw["fetch"]["description"].as_str(), &catalog::default_data_dir().join("firmware"), say)?);
        } else if let (Some(url), Some(file)) = (fw["fetch"]["url"].as_str(), fw["fetch"]["file"].as_str()) {
            say(&format!("fetching the {name}'s firmware from Creality"));
            if catalog::url_md5(url).is_none() {
                bail!("the address of {file} carries no checksum to verify the download with; nothing was downloaded");
            }
            path = Some(catalog::download(url, file, fw["fetch"]["size"].as_u64().unwrap_or(0), &catalog::default_data_dir().join("firmware"))?);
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
    Ok(path)
}

/// The boot loaders a printer of this model can be made with, the usual one first.
/// "factory": Creality's, as it is in a factory package (.ingenic) of the board's family;
/// "nocryboot": the open loader of the nocry project, from its releases on GitHub.
/// None for boards whose update brings its boot package along.
pub fn boot_loaders(model: &Value) -> Vec<&'static str> {
    if image_kind(model) == "creality-ingenic" && family(model).is_some() {
        vec!["factory", "nocryboot"]
    } else {
        Vec::new()
    }
}

/// The family of Ingenic boards a model's board belongs to, as nocry knows them: each has one
/// printer whose factory package stands for all (the Ender-3 V3 KE; the K1).
fn family(model: &Value) -> Option<FamilyId> {
    match model["pad"].as_str()? {
        "nebula" => Some(FamilyId::Nebula),
        "k1" => Some(FamilyId::K1),
        _ => None,
    }
}

/// The start of a new eMMC for a model: partition table and boot loader. None: the firmware
/// `os` is a factory package and its own are used as they are.
///
/// The partition table is always a factory package's: the firmware's own where it is one, a
/// package of the family that is at hand ("boot" of models.json), or else the family's
/// exemplar, fetched once from Creality's releases on GitHub and checked (nocry's
/// `catalog::boot_area`). The loader is that package's too ("factory"), or nocryboot, put where
/// the chip's boot ROM looks for a loader.
pub fn boot_area(model: &Value, loader: &str, os: &Path, say: &dyn Fn(&str)) -> Result<Option<Vec<u8>>> {
    let name = model["name"].as_str().unwrap_or("printer");
    if !boot_loaders(model).contains(&loader) {
        match boot_loaders(model).is_empty() {
            true => bail!("the {name}'s boot loader comes with its firmware; there is none to choose"),
            false => bail!("unknown boot loader \"{loader}\" ({})", boot_loaders(model).join(" or ")),
        }
    }
    let fam = family(model).ok_or_else(|| anyhow!("the {name}'s board family is not known"))?;
    let own = os.extension().is_some_and(|e| e == "ingenic");
    if own && loader == "factory" {
        return Ok(None);
    }
    let mut area = if own {
        restore::load_boot(os)?
    } else if let Some(p) = find(&strings(&model["firmware"]["boot"])) {
        say(&format!("partition table and boot loader: from {}", p.file_name().unwrap_or_default().to_string_lossy()));
        restore::load_boot(&p)?
    } else {
        let src = &nocry_core::boards::family(fam).boot;
        say(&format!("an update file has no partition table or boot loader: taking them from Creality's factory package {}", src.file));
        // (kept apart from the firmware folders: there the exemplar's package would be taken
        // for the firmware of its own printer, an older one than Creality's newest update)
        catalog::boot_area(&crate::paths::cache().join("factory"), fam)?
    };
    if loader == "nocryboot" {
        use nocry_core::loader::{check_layout, SPL_OFFSET, SPL_SIZE};
        // (nocryboot has the partitions' places built in: refuse a table it would not fit)
        check_layout(&nocry_core::gpt::Gpt::parse(&area)?, fam)?;
        let spl = nocryboot(fam, say)?;
        let at = SPL_OFFSET as usize;
        if area.len() < at + SPL_SIZE {
            area.resize(at + SPL_SIZE, 0);
        }
        // as `nocry loader --install` leaves a board: the loader replaced, what follows it
        // (the factory's second stage, which nocryboot does not use) as it was
        area[at..at + SPL_SIZE].copy_from_slice(&spl);
    }
    Ok(Some(area))
}

/// nocryboot for a family: the newest in the nocry project's newest release, kept in the cache;
/// without a connection, the newest that was fetched before.
fn nocryboot(fam: FamilyId, say: &dyn Fn(&str)) -> Result<Vec<u8>> {
    use nocry_core::selfupdate::{self, version_key};
    let which = match fam {
        FamilyId::Nebula => "nebula",
        FamilyId::K1 => "k1",
    };
    let dir = crate::paths::cache().join("nocryboot");
    let version_of = |p: &Path| p.file_stem().and_then(|s| s.to_str()).and_then(|s| s.rsplit('-').next()).map(str::to_string).unwrap_or_default();
    let file = match selfupdate::latest() {
        Ok(offer) => {
            let (_, version, asset) = offer
                .loaders
                .iter()
                .filter(|(f, _, _)| f == which)
                .max_by_key(|(_, v, _)| version_key(v))
                .ok_or_else(|| anyhow!("the nocry project's release {} has no nocryboot for this board family", offer.version))?;
            let to = dir.join(&asset.name);
            if !std::fs::read(&to).is_ok_and(|b| nocry_core::loader::sha256(&b) == asset.sha256) {
                say(&format!("fetching nocryboot {version} from the nocry project's release {}", offer.version));
                selfupdate::fetch(&asset.url, &asset.sha256, asset.size, &to)?;
            }
            to
        }
        Err(e) => {
            let mut kept = crate::cfg::matching(&dir, &format!("nocryboot-{which}-*.bin"));
            kept.sort_by_key(|p| version_key(&version_of(p)));
            kept.pop().ok_or(e).context("nocryboot is not at hand and could not be fetched")?
        }
    };
    let spl = std::fs::read(&file)?;
    if spl.len() != nocry_core::loader::SPL_SIZE {
        bail!("{} is not a loader ({} bytes)", file.display(), spl.len());
    }
    say(&format!("boot loader: nocryboot {} ({which})", version_of(&file)));
    Ok(spl)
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

/// The SHA-256 of a file, as hexadecimal text.
pub fn file_sha256(path: &Path) -> Result<String> {
    use sha2::{Digest, Sha256};
    let mut f = std::fs::File::open(path)?;
    let mut h = Sha256::new();
    let mut buf = vec![0u8; 1 << 20];
    loop {
        let n = f.read(&mut buf)?;
        if n == 0 {
            break;
        }
        h.update(&buf[..n]);
    }
    Ok(h.finalize().iter().map(|b| format!("{b:02x}")).collect())
}

/// What a maker's description of an update (JSON beside it: "size", "sha256") must say for the
/// file to be the one meant: the SHA-256 this program was made with.
pub fn description_agrees(description: &Value, sha256: &str) -> Result<()> {
    match description["sha256"].as_str() {
        Some(theirs) if theirs.eq_ignore_ascii_case(sha256) => Ok(()),
        Some(theirs) => bail!("the maker's server now states another check sum for this file ({theirs}) than this program knows it by ({sha256}); nothing was downloaded"),
        None => bail!("the maker's description of the file states no check sum; nothing was downloaded"),
    }
}

/// Fetches one file by its https address into `dir`, kept only if it has the SHA-256 given
/// (`sha256`: what this program knows the file by). `description`: the address of the maker's
/// own description of the file, asked first - it must state the same hash. A copy already in
/// `dir` with that hash is used as it is. Nothing of this computer or its user is sent.
pub fn fetch_checked(url: &str, file: &str, size: u64, sha256: &str, description: Option<&str>, dir: &Path, say: &dyn Fn(&str)) -> Result<PathBuf> {
    use sha2::{Digest, Sha256};
    use std::io::Write;
    if !url.starts_with("https://") || description.is_some_and(|d| !d.starts_with("https://")) {
        bail!("refusing to download from a non-https address");
    }
    if file.is_empty() || file.contains(['/', '\\']) || file.starts_with('.') {
        bail!("not a file name to download to: {file}");
    }
    let dest = dir.join(file);
    if dest.is_file() && file_sha256(&dest)?.eq_ignore_ascii_case(sha256) {
        say(&format!("already downloaded: {}", dest.display()));
        return Ok(dest);
    }
    let agent = "scribbler (printer emulator)";
    if let Some(d) = description {
        let resp = ureq::get(d).set("User-Agent", agent).timeout(std::time::Duration::from_secs(30)).call()
            .with_context(|| format!("could not reach the maker's server for {file} (no internet connection?)"))?;
        let v: Value = serde_json::from_reader(resp.into_reader().take(1 << 20)).context("unexpected answer from the maker's server")?;
        description_agrees(&v, sha256)?;
    }
    std::fs::create_dir_all(dir)?;
    let resp = ureq::get(url).set("User-Agent", agent).timeout(std::time::Duration::from_secs(3600)).call()
        .with_context(|| format!("could not download {file} (no internet connection?)"))?;
    let total = resp.header("Content-Length").and_then(|l| l.parse().ok()).unwrap_or(size);
    let part = dest.with_extension("part");
    let got = (|| -> Result<String> {
        let mut out = std::fs::File::create(&part)?;
        let mut rd = resp.into_reader();
        let mut h = Sha256::new();
        let mut buf = vec![0u8; 256 * 1024];
        let (mut done, mut last) = (0u64, std::time::Instant::now());
        loop {
            nocry_core::events::check_cancelled()?;
            let n = rd.read(&mut buf).context("the download was interrupted")?;
            if n == 0 {
                break;
            }
            out.write_all(&buf[..n])?;
            h.update(&buf[..n]);
            done += n as u64;
            if last.elapsed() >= std::time::Duration::from_secs(5) {
                last = std::time::Instant::now();
                say(&format!("downloading {file}: {} of {} MiB", done >> 20, total >> 20));
            }
        }
        out.flush()?;
        Ok(h.finalize().iter().map(|b| format!("{b:02x}")).collect())
    })();
    match got {
        Ok(sum) if sum.eq_ignore_ascii_case(sha256) => {
            std::fs::rename(&part, &dest)?;
            Ok(dest)
        }
        Ok(sum) => {
            let _ = std::fs::remove_file(&part);
            bail!("the downloaded {file} is not the file this program knows (SHA-256 {sum}, not {sha256}); it was thrown away")
        }
        Err(e) => {
            let _ = std::fs::remove_file(&part);
            Err(e)
        }
    }
}

pub const IMAGE_BYTES: u64 = 7_819_231_232; // the 8 GB eMMC of these boards

/// A new eMMC image with the firmware on it, as it leaves the factory: boot area, both system
/// slots, an identity record with a generated serial number, empty data partitions.
pub fn new_image(image: &Path, os: &Path, boot: Option<Vec<u8>>, model: Option<&str>, board: Option<&str>, say: &dyn Fn(&str)) -> Result<()> {
    let f = std::fs::File::create(image)?;
    crate::disk::make_sparse(&f);
    f.set_len(IMAGE_BYTES)?;
    drop(f);
    let pkg = restore::Package::load(os)?;
    say(&format!("firmware {} {}", pkg.ota_board.as_deref().unwrap_or("?"), pkg.ota_version.as_deref().unwrap_or("?")));
    let boot_bytes = boot.map(|b| restore::check_boot(&b).map(|_| b)).transpose()?;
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
    fn a_fetch_by_its_hash() {
        // the U1's update: an address, the maker's description beside it, the SHA-256 it is known by
        let f = &crate::machine::model("snapmaker-u1").unwrap()["firmware"]["fetch"];
        let sha = f["sha256"].as_str().unwrap();
        assert!(sha.len() == 64 && f["url"].as_str().unwrap().starts_with("https://") && f["description"].as_str().unwrap().ends_with("_firmware_desc.json"));
        assert!(description_agrees(&json!({"size": 217567786, "sha256": sha.to_uppercase()}), sha).is_ok());
        assert!(description_agrees(&json!({"sha256": "00"}), sha).is_err() && description_agrees(&json!({"md5": "1a"}), sha).is_err());
        // a copy at hand with that hash is used without asking anybody; nothing is fetched over plain http
        let dir = std::env::temp_dir().join(format!("scribbler-fetch-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        std::fs::write(dir.join("u.bin"), b"abc").unwrap();
        let abc = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
        assert_eq!(file_sha256(&dir.join("u.bin")).unwrap(), abc);
        assert_eq!(fetch_checked("https://invalid.invalid/u.bin", "u.bin", 3, abc, None, &dir, &|_| {}).unwrap(), dir.join("u.bin"));
        assert!(fetch_checked("http://invalid.invalid/u.bin", "u.bin", 3, abc, None, &dir, &|_| {}).is_err());
        assert!(fetch_checked("https://invalid.invalid/u.bin", "../u.bin", 3, abc, None, &dir, &|_| {}).is_err());
        let _ = std::fs::remove_dir_all(dir);
    }

    /// The real download (217 MB from Snapmaker's server): SCRIBBLER_FETCH_DIR=<an empty folder> cargo test --release -- --ignored the_u1s_update_fetched
    #[test]
    #[ignore]
    fn the_u1s_update_fetched() {
        let Some(dir) = std::env::var_os("SCRIBBLER_FETCH_DIR").map(PathBuf::from) else { return };
        let m = crate::machine::model("snapmaker-u1").unwrap();
        let f = &m["firmware"]["fetch"];
        let (url, file, sha) = (f["url"].as_str().unwrap(), f["file"].as_str().unwrap(), f["sha256"].as_str().unwrap());
        let got = fetch_checked(url, file, f["size"].as_u64().unwrap(), sha, f["description"].as_str(), &dir, &|l| println!("{l}")).unwrap();
        assert_eq!(got.metadata().unwrap().len(), f["size"].as_u64().unwrap());
        assert!(crate::snapmaker::is_update(&got));
        // a wrong hash: the maker's description disagrees, nothing is downloaded
        let wrong = "0".repeat(64);
        assert!(fetch_checked(url, "other.bin", 0, &wrong, f["description"].as_str(), &dir, &|_| {}).is_err() && !dir.join("other.bin").exists() && !dir.join("other.part").exists());
    }

    #[test]
    fn boot_loaders_by_board() {
        let m = |id: &str| crate::machine::model(id).unwrap();
        // the Ingenic boards have a choice, Creality's own first
        assert_eq!(boot_loaders(&m("k1")), ["factory", "nocryboot"]);
        assert_eq!(boot_loaders(&m("k1c-cfsc")), ["factory", "nocryboot"]);
        assert_eq!(boot_loaders(&m("ender3-v3-ke")), ["factory", "nocryboot"]);
        // the others' updates bring their boot package along
        assert!(boot_loaders(&m("hi")).is_empty());
        assert!(boot_loaders(&m("sovol-sv08")).is_empty());
        assert!(boot_area(&m("hi"), "nocryboot", Path::new("x.img"), &|_| {}).is_err());
        assert!(boot_area(&m("k1"), "grub", Path::new("x.img"), &|_| {}).is_err());
    }

    #[test]
    fn firmware_lines_and_addresses() {
        let all = crate::machine::models_listed();
        let of = |id: &str| all.as_array().unwrap().iter().find(|m| m["id"] == id).unwrap().clone();
        let ids = |m: &Value| m["lines"].as_array().into_iter().flatten().map(|l| l["id"].as_str().unwrap().to_string()).collect::<Vec<_>>();
        // a printer's lines are listed by each of them, its own first
        assert_eq!(ids(&of("k1c")), ["k1c", "k1c-cfsc"]);
        assert_eq!(ids(&of("k1c-cfsc")), ["k1c", "k1c-cfsc"]);
        assert_eq!(ids(&of("k1-max")), ["k1-max", "k1max-cfsc"]);
        assert!(of("k1")["lines"].is_null());
        for m in all.as_array().unwrap() {
            if let Some(base) = m["line_of"].as_str() {
                assert!(of(base)["line_of"].is_null() && of(base)["line"].is_string() && m["line"].is_string(), "{}", m["id"]);
            }
            // one file by its address: over https, with the md5 the download is checked against, and found again once fetched
            if let Some(url) = m["firmware"]["fetch"]["url"].as_str() {
                let file = m["firmware"]["fetch"]["file"].as_str().unwrap();
                if m["firmware"]["fetch"]["sha256"].is_string() {
                    // (or with a SHA-256 of its own: `fetch_checked`, kept under its own name)
                    assert!(url.starts_with("https://") && url.ends_with(file) && strings(&m["firmware"]["files"]).iter().any(|p| crate::cfg::wildcard(p, file)), "{}", m["id"]);
                    continue;
                }
                assert!(url.starts_with("https://") && url.ends_with(file) && catalog::url_md5(url).is_some(), "{}", m["id"]);
                let kept = format!("{}_{file}", catalog::url_md5(url).unwrap());
                assert!(strings(&m["firmware"]["files"]).iter().any(|p| crate::cfg::wildcard(p, &kept)), "{}", m["id"]);
            }
        }
    }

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
