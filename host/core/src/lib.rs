//! scribbler: emulated Creality printers. A printer is a directory: its eMMC image, the Klipper
//! configuration and microcontroller firmware taken from its firmware, and what was fitted to
//! it since (mods). Started, it is one emulator for the SoC's board and one for each
//! microcontroller, kept together by `runner`; everything else talks to those through the
//! sockets in the printer's run directory.

pub mod adb;
pub mod adbfiles;
pub mod adblink;
pub mod allwinner;
pub mod board;
pub mod cfg;
pub mod cfs;
pub mod developer;
pub mod nano;
pub mod units;
pub mod usb;
pub mod usbhost;
pub mod usbaccess;
pub mod attach;
pub mod probes;
pub mod webcam;
pub mod disk;
/// Making an empty ext4 file system (the `ext4fs` crate's).
pub use ext4fs::mkfs as ext4;
pub mod fat;
pub mod fdt;
pub mod firmware;
pub mod hardware_mods;
pub mod hw;
pub mod ingenic;
/// Replaying an ext4 journal (the `ext4fs` crate's).
pub use ext4fs::jbd2;
pub mod kimage;
pub mod lan;
pub mod machine;
pub mod mods;
pub mod moonraker;
pub mod nand;
pub mod motion;
pub mod paths;
pub mod proto;
pub mod qmp;
pub mod recipe;
pub mod rfb;
pub mod runner;
pub mod snapmaker;
pub mod snapshot;
pub mod sound;
pub mod services;
pub mod simchips;
pub mod sovol;
pub mod term;
pub mod timing;
#[cfg(target_os = "macos")]
mod timing_macos;
pub mod tools;
pub mod tweaks;
pub mod ubifs;
