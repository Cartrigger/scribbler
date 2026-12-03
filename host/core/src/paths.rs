//! Where things are: the work directory with the printers, the emulators, firmware files.

use std::path::{Path, PathBuf};

fn home() -> PathBuf {
    std::env::var_os("HOME").or_else(|| std::env::var_os("USERPROFILE")).map(PathBuf::from).unwrap_or_else(|| PathBuf::from("."))
}

/// The folder of a build from source: ~/scribbler-work.
fn dev_root() -> PathBuf {
    home().join("scribbler-work")
}

/// The platform's place for an application's data.
fn app_data() -> PathBuf {
    let base = if cfg!(windows) {
        std::env::var_os("LOCALAPPDATA").map(PathBuf::from).unwrap_or_else(home)
    } else if cfg!(target_os = "macos") {
        home().join("Library").join("Application Support")
    } else {
        std::env::var_os("XDG_DATA_HOME").map(PathBuf::from).unwrap_or_else(|| home().join(".local").join("share"))
    };
    base.join("scribbler")
}

/// $SCRIBBLER_WORK; else ~/scribbler-work/vm where that exists (a build from source); else the
/// platform's place for an application's data.
pub fn work() -> PathBuf {
    if let Some(w) = std::env::var_os("SCRIBBLER_WORK") {
        return PathBuf::from(w);
    }
    let dev = dev_root().join("vm");
    if dev.is_dir() {
        return dev;
    }
    app_data()
}

pub fn machines() -> PathBuf {
    work().join("machines")
}

pub fn cache() -> PathBuf {
    work().join("cache")
}

/// Whole eMMC images a printer can be made from (a backup of a real one, say).
pub fn images() -> PathBuf {
    work().join("images")
}

/// Where firmware files are looked for, in this order; the first is where to put one by hand.
pub fn firmware_dirs() -> Vec<PathBuf> {
    vec![
        work().join("firmware"),
        dev_root().join("firmware"),
        nocry_core::catalog::default_data_dir().join("firmware"),
    ]
}

fn exe_dir() -> Option<PathBuf> {
    std::env::current_exe().ok()?.parent().map(Path::to_path_buf)
}

/// One of the emulators ("qemu-system-mipsel", "qemu-system-arm", "-aarch64", "-riscv64"): $SCRIBBLER_QEMU, beside this
/// program (a package), or the build in the work directory.
pub fn emulator(name: &str) -> anyhow::Result<PathBuf> {
    let file = format!("{name}{}", std::env::consts::EXE_SUFFIX);
    let mut places = Vec::new();
    if let Some(d) = std::env::var_os("SCRIBBLER_QEMU") {
        places.push(PathBuf::from(d));
    }
    if let Some(d) = exe_dir() {
        places.push(d.join("qemu"));
        places.push(d.join("../Resources/qemu"));
        places.push(d.join("../lib/scribbler/qemu"));
        places.push(d.clone());
    }
    places.push(work().join("build"));
    places.push(dev_root().join("vm").join("build"));
    for p in &places {
        if p.join(&file).is_file() {
            return Ok(p.join(&file));
        }
    }
    anyhow::bail!("the emulator {file} was not found (looked in {})", places.iter().map(|p| p.display().to_string()).collect::<Vec<_>>().join(", "))
}

/// A helper program shipped beside this one, or on the PATH (debugfs).
pub fn tool(name: &str) -> PathBuf {
    let file = format!("{name}{}", std::env::consts::EXE_SUFFIX);
    if let Some(d) = exe_dir() {
        for p in [d.join("tools").join(&file), d.join("../Resources/tools").join(&file), d.join(&file)] {
            if p.is_file() {
                return p;
            }
        }
    }
    for p in ["/usr/sbin", "/sbin", "/opt/homebrew/opt/e2fsprogs/sbin", "/usr/local/opt/e2fsprogs/sbin"] {
        if Path::new(p).join(&file).is_file() {
            return Path::new(p).join(&file);
        }
    }
    PathBuf::from(file)
}

static AM_CLI: std::sync::atomic::AtomicBool = std::sync::atomic::AtomicBool::new(false);

/// Said by the command line tool about itself, so that `cli` is this very program.
pub fn i_am_the_cli() {
    AM_CLI.store(true, std::sync::atomic::Ordering::SeqCst);
}

/// This project's command line tool ("scribbler"), which also keeps a running printer together:
/// this program if it is that, else beside it (in a macOS bundle the window has that name, and
/// the tool is "scribbler-cli").
pub fn cli() -> PathBuf {
    let file = format!("scribbler{}", std::env::consts::EXE_SUFFIX);
    if let Ok(me) = std::env::current_exe() {
        if AM_CLI.load(std::sync::atomic::Ordering::SeqCst) {
            return me;
        }
        if let Some(d) = me.parent() {
            for p in [d.join("scribbler-cli"), d.join(&file)] {
                if p.is_file() && p != me {
                    return p;
                }
            }
        }
    }
    // a build from source: the window in gui/build, this in host/target/release - found from
    // where the window is, so that a window built elsewhere and copied in still finds it
    if let Some(d) = std::env::current_exe().ok().as_deref().and_then(Path::parent) {
        for kind in ["release", "debug"] {
            let c = d.join("../../host/target").join(kind).join(&file);
            if c.is_file() {
                return c;
            }
        }
    }
    if let Some(p) = option_env!("CARGO_MANIFEST_DIR") {
        for kind in ["release", "debug"] {
            let c = Path::new(p).join("../target").join(kind).join(&file);
            if c.is_file() {
                return c;
            }
        }
    }
    PathBuf::from(file)
}
