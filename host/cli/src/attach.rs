//! `scribbler attach` / `detach`: adapters and units plugged into a printer (scribbler_core::attach).

use anyhow::{bail, Result};
use scribbler_core::attach;
use scribbler_core::machine::Machine;

const HOW: &str = "attach ID | attach ID usb-rs485 [chip=CHIP] [name=NAME] | attach ID usb-can [name=NAME] [bitrate=N] | attach ID can-connector | attach ID klipper-toolhead [to=BUS] | attach ID cfs [to=NAME] [kind=model|firmware] [slots=...] | attach ID bltouch|crtouch|inductive|tap [on=PORT|PIN[,PIN]] [x_offset=] [y_offset=] [z=] [replace|also] | attach ID webcam [name=] [pos=x,y,z] [look=x,y,z] [fov=] [res=WxH] [fps=] [transfer=bulk|iso] [on=frame|head|bed] [render=auto|software] [identity=generic|creality] | detach ID NAME | attach --list";

pub fn run(args: &[String]) -> Result<()> {
    let json = args.iter().any(|a| a == "--json");
    let rest: Vec<&str> = args[1..].iter().map(String::as_str).filter(|a| *a != "--json").collect();
    if rest.first() == Some(&"--list") {
        if json {
            println!("{}", serde_json::to_string_pretty(&attach::catalogue())?);
        } else {
            attach::catalogue_lines().iter().for_each(|l| println!("{l}"));
        }
        return Ok(());
    }
    let Some(id) = rest.first() else { bail!("{HOW}") };
    let mut m = Machine::open(id)?;
    let say = |l: &str| println!("{l}");
    if args[0] == "detach" {
        let Some(name) = rest.get(1) else { bail!("detach ID NAME") };
        let r = attach::detach(&mut m, name, &say)?;
        if json {
            println!("{}", serde_json::to_string_pretty(&r)?);
        }
        return Ok(());
    }
    match rest.get(1) {
        None => {
            let t = attach::tree(&m, true);
            if json {
                println!("{}", serde_json::to_string_pretty(&t)?);
            } else {
                attach::tree_lines(&m, &t, &scribbler_core::usb::list(&m)).iter().for_each(|l| println!("{l}"));
            }
        }
        Some(what) => {
            let r = attach::attach(&mut m, what, &rest[2..], &say)?;
            if json {
                println!("{}", serde_json::to_string_pretty(&r)?);
            }
        }
    }
    Ok(())
}
