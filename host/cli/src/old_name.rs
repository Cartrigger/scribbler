//! `nocry-vm`: the project's old name, kept for a release or two so that scripts and habits go
//! on working. It says on stderr that the program is called scribbler now, and runs `scribbler`
//! with the same arguments: the one beside this program, else the one on the PATH. Its exit
//! status is scribbler's. To be removed with the other compatibility shims (HANDOFF, "The rename").

use std::path::PathBuf;
use std::process::Command;

fn scribbler() -> PathBuf {
    let file = format!("scribbler{}", std::env::consts::EXE_SUFFIX);
    std::env::current_exe()
        .ok()
        .and_then(|me| me.parent().map(|d| d.join(&file)))
        .filter(|p| p.is_file())
        .unwrap_or_else(|| PathBuf::from(file))
}

fn main() {
    eprintln!("nocry-vm is called scribbler now: this old name runs it for a release or two more.");
    let mut cmd = Command::new(scribbler());
    cmd.args(std::env::args_os().skip(1));
    #[cfg(unix)]
    {
        use std::os::unix::process::CommandExt;
        // the same process from here on: its standard input, its process id, its signals
        let e = cmd.exec();
        eprintln!("nocry-vm: could not run scribbler: {e}");
        std::process::exit(127);
    }
    #[cfg(not(unix))]
    match cmd.status() {
        Ok(s) => std::process::exit(s.code().unwrap_or(1)),
        Err(e) => {
            eprintln!("nocry-vm: could not run scribbler: {e}");
            std::process::exit(127);
        }
    }
}
