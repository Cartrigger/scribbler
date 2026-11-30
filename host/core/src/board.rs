//! The board families: for each board a printer's Linux runs on (a model of models.json names
//! one as its "pad"), what the launcher must know to start its emulator and to make and read
//! its storage. Nothing else in the launcher knows one SoC from another.
//!
//! boards.json, by the name of the board:
//! - "name", "soc": for people.
//! - "family": "ingenic-x2000" or "allwinner-t113".
//! - "emulator": the program; "machine": its -M.
//! - "uarts": how many of the SoC's UARTs get a -serial each, ttyS0 upwards; "console": which
//!   of them is the Linux console. The emulator takes the console first and then the others in
//!   their order, except where the console is ttyS0 anyway. A UART beyond "uarts" is left to
//!   the machine itself (the Hi's ttyS5: its RS-485 line, with the boards on it modelled in
//!   the emulator).
//! - "rotate": how far the screen is turned when the printer's settings do not say (null:
//!   the machine's own default); "tb_size": MiB of translation cache (null: the emulator's).
//! - "image": how a firmware becomes an eMMC image, "creality-ingenic" (nocry's way) or
//!   "creality-allwinner" (`allwinner`); "bios": the file in the printer's directory given as
//!   -bios (the update's boot package), where the machine wants one.
//! - "data": "partition" with printer_data on it, "overlay" with what was changed over the
//!   system; "journal_guard": nothing is written into a file system that was not unmounted.
//! - "networks": for each kind the board can have, the -nic it is ("nic") and a machine
//!   option it needs ("option").
//! - "chips": "bootloader" - the microcontrollers start in Creality's boot loader, which the
//!   printer talks to before Klipper does; "reconnect_ms" - the board takes up a chip's serial
//!   line again by itself (a chip's emulator can then be started anew under a running board).
//! - "options": machine options naming a file in the printer's directory.
//! - "shell", "adb": what the development services need of the emulator (settings of a
//!   printer, off unless chosen when it is made).

use serde_json::Value;

#[derive(Clone, Debug)]
pub struct Board {
    pub id: String,
    v: Value,
}

fn all() -> Value {
    serde_json::from_str(include_str!("boards.json")).expect("boards.json")
}

impl Board {
    pub fn by_id(id: &str) -> Option<Board> {
        let v = all().get(id)?.clone();
        Some(Board { id: id.to_string(), v })
    }

    fn text(&self, key: &str) -> &str {
        self.v[key].as_str().unwrap_or("")
    }

    pub fn name(&self) -> &str {
        self.text("name")
    }

    pub fn soc(&self) -> &str {
        self.text("soc")
    }

    pub fn family(&self) -> &str {
        self.text("family")
    }

    pub fn emulator(&self) -> &str {
        self.text("emulator")
    }

    pub fn machine(&self) -> &str {
        self.text("machine")
    }

    /// How a firmware becomes an image: "creality-ingenic" or "creality-allwinner".
    pub fn image_kind(&self) -> &str {
        self.text("image")
    }

    pub fn uarts(&self) -> u32 {
        self.v["uarts"].as_u64().unwrap_or(0) as u32
    }

    pub fn console(&self) -> u32 {
        self.v["console"].as_u64().unwrap_or(0) as u32
    }

    pub fn rotate(&self) -> Option<i64> {
        self.v["rotate"].as_i64()
    }

    pub fn tb_size(&self) -> Option<u64> {
        self.v["tb_size"].as_u64()
    }

    pub fn bios(&self) -> Option<&str> {
        self.v["bios"].as_str()
    }

    pub fn data_partition(&self) -> &str {
        self.v["data"]["partition"].as_str().unwrap_or("userdata")
    }

    pub fn overlay_partition(&self) -> &str {
        self.v["data"]["overlay"].as_str().unwrap_or("rootfs_data")
    }

    pub fn journal_guard(&self) -> bool {
        self.v["data"]["journal_guard"] == true
    }

    /// The kinds of network this board can have, besides none.
    pub fn networks(&self) -> Vec<String> {
        self.v["networks"].as_object().map(|o| o.keys().cloned().collect()).unwrap_or_default()
    }

    /// (the -nic of a kind of network, the machine option it needs)
    pub fn network(&self, kind: &str) -> Option<(&str, Option<&str>)> {
        let n = self.v["networks"].get(kind)?;
        Some((n["nic"].as_str().unwrap_or("user"), n["option"].as_str()))
    }

    pub fn chips_bootloader(&self) -> bool {
        self.v["chips"]["bootloader"] == true
    }

    pub fn chips_reconnect_ms(&self) -> Option<u64> {
        self.v["chips"]["reconnect_ms"].as_u64()
    }

    /// Machine options that name a file in the printer's directory: (option, file).
    pub fn file_options(&self) -> Vec<(String, String)> {
        self.v["options"].as_object().into_iter().flatten().filter_map(|(k, v)| Some((k.clone(), v.as_str()?.to_string()))).collect()
    }

    /// The development shell: (the UART it is on, the machine option that switches the UART on).
    pub fn shell(&self) -> Option<(u32, &str)> {
        let s = self.v.get("shell")?;
        Some((s["uart"].as_u64()? as u32, s["option"].as_str().unwrap_or("")))
    }

    /// The development adb: (the network adapter plugged in for it, the port it listens on in the printer).
    pub fn adb(&self) -> Option<(&str, u16)> {
        let a = self.v.get("adb")?;
        Some((a["device"].as_str()?, a["guest_port"].as_u64()? as u16))
    }

    /// What the window and `status` show of it.
    pub fn summary(&self) -> Value {
        serde_json::json!({"id": self.id, "name": self.name(), "soc": self.soc(), "family": self.family(),
                           "shell": self.shell().is_some(), "adb": self.adb().is_some()})
    }
}
