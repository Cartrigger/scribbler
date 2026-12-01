//! The printer's screen, live: a small client for the display server of the board's emulator
//! (the RFB protocol, as VNC speaks it), and touches sent back as a pointer.

use crate::qmp::{Endpoint, Stream};
use anyhow::{bail, Result};
use std::io::Write;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{Arc, Mutex};
use std::time::Duration;

#[derive(Default)]
struct Frame {
    width: usize,
    height: usize,
    /// 4 bytes a pixel: blue, green, red, nothing (what Qt calls RGB32 on a little-endian machine)
    pixels: Vec<u8>,
}

pub struct Screen {
    frame: Arc<Mutex<Frame>>,
    /// goes up with every change of the picture
    generation: Arc<AtomicU64>,
    connected: Arc<AtomicBool>,
    closed: Arc<AtomicBool>,
    out: Arc<Mutex<Option<Box<dyn Stream>>>>,
}

fn read_exact(s: &mut dyn Stream, n: usize) -> std::io::Result<Vec<u8>> {
    let mut b = vec![0u8; n];
    s.read_exact(&mut b)?;
    Ok(b)
}

fn u16be(b: &[u8]) -> usize {
    u16::from_be_bytes([b[0], b[1]]) as usize
}

fn request(s: &mut dyn Write, incremental: bool, w: usize, h: usize) -> std::io::Result<()> {
    let mut m = vec![3u8, incremental as u8, 0, 0, 0, 0];
    m.extend((w as u16).to_be_bytes());
    m.extend((h as u16).to_be_bytes());
    s.write_all(&m)
}

fn session(mut s: Box<dyn Stream>, sc: &Screen) -> Result<()> {
    s.set_timeout(Some(Duration::from_secs(5)))?;
    let version = read_exact(&mut *s, 12)?;
    if &version[..4] != b"RFB " {
        bail!("not a display server");
    }
    s.write_all(b"RFB 003.008\n")?;
    let n = read_exact(&mut *s, 1)?[0] as usize;
    if n == 0 {
        bail!("the display server refused");
    }
    let kinds = read_exact(&mut *s, n)?;
    if !kinds.contains(&1) {
        bail!("the display server wants a password");
    }
    s.write_all(&[1])?;
    if read_exact(&mut *s, 4)? != [0, 0, 0, 0] {
        bail!("the display server refused");
    }
    s.write_all(&[1])?; // shared: other viewers may stay
    let init = read_exact(&mut *s, 24)?;
    let (mut w, mut h) = (u16be(&init[0..]), u16be(&init[2..]));
    let name = u32::from_be_bytes(init[20..24].try_into().unwrap()) as usize;
    read_exact(&mut *s, name.min(4096))?;
    // 32 bits a pixel, little-endian, red << 16 | green << 8 | blue
    s.write_all(&[0, 0, 0, 0, 32, 24, 0, 1, 0, 255, 0, 255, 0, 255, 16, 8, 0, 0, 0, 0])?;
    // encodings: raw, and "the screen changed its size"
    s.write_all(&[2, 0, 0, 2, 0, 0, 0, 0, 0xff, 0xff, 0xff, 0x21])?;
    {
        let mut f = sc.frame.lock().unwrap();
        *f = Frame { width: w, height: h, pixels: vec![0; w * h * 4] };
    }
    request(&mut *s, false, w, h)?;
    *sc.out.lock().unwrap() = Some(s.try_clone_box()?);
    sc.connected.store(true, Ordering::SeqCst);
    s.set_timeout(None)?;
    loop {
        let kind = read_exact(&mut *s, 1)?[0];
        if sc.closed.load(Ordering::SeqCst) {
            return Ok(());
        }
        match kind {
            0 => {
                let head = read_exact(&mut *s, 3)?;
                let mut resized = false;
                for _ in 0..u16be(&head[1..]) {
                    let r = read_exact(&mut *s, 12)?;
                    let (x, y, rw, rh) = (u16be(&r[0..]), u16be(&r[2..]), u16be(&r[4..]), u16be(&r[6..]));
                    let encoding = i32::from_be_bytes(r[8..12].try_into().unwrap());
                    if encoding == -223 {
                        (w, h) = (rw, rh);
                        *sc.frame.lock().unwrap() = Frame { width: w, height: h, pixels: vec![0; w * h * 4] };
                        resized = true;
                        continue;
                    }
                    if encoding != 0 {
                        bail!("the display server sent a picture this program cannot read");
                    }
                    let data = read_exact(&mut *s, rw * rh * 4)?;
                    let mut f = sc.frame.lock().unwrap();
                    if x + rw <= f.width && y + rh <= f.height {
                        let fw = f.width;
                        for row in 0..rh {
                            let at = ((y + row) * fw + x) * 4;
                            f.pixels[at..at + rw * 4].copy_from_slice(&data[row * rw * 4..(row + 1) * rw * 4]);
                        }
                    }
                }
                sc.generation.fetch_add(1, Ordering::SeqCst);
                let mut out = sc.out.lock().unwrap();
                if let Some(o) = out.as_mut() {
                    request(o, !resized, w, h)?;
                }
            }
            1 => {
                let head = read_exact(&mut *s, 5)?;
                read_exact(&mut *s, u16be(&head[3..]) * 6)?;
            }
            2 => {}
            3 => {
                let head = read_exact(&mut *s, 7)?;
                let n = u32::from_be_bytes(head[3..7].try_into().unwrap()) as usize;
                read_exact(&mut *s, n.min(1 << 20))?;
            }
            other => bail!("the display server said something unknown ({other})"),
        }
    }
}

impl Screen {
    /// Watches the screen behind `at` from now on, on a thread of its own; while the printer
    /// is not running it keeps trying.
    pub fn open(find: impl Fn() -> Option<Endpoint> + Send + 'static) -> Screen {
        let sc = Screen { frame: Default::default(), generation: Default::default(), connected: Default::default(), closed: Default::default(), out: Default::default() };
        let me = Screen { frame: sc.frame.clone(), generation: sc.generation.clone(), connected: sc.connected.clone(), closed: sc.closed.clone(), out: sc.out.clone() };
        std::thread::spawn(move || {
            while !me.closed.load(Ordering::SeqCst) {
                if let Some(Ok(s)) = find().map(|e| e.connect()) {
                    let _ = session(s, &me);
                    me.connected.store(false, Ordering::SeqCst);
                    *me.out.lock().unwrap() = None;
                    me.generation.fetch_add(1, Ordering::SeqCst);
                }
                std::thread::sleep(Duration::from_millis(400));
            }
        });
        sc
    }

    pub fn connected(&self) -> bool {
        self.connected.load(Ordering::SeqCst)
    }

    pub fn generation(&self) -> u64 {
        self.generation.load(Ordering::SeqCst)
    }

    /// (width, height)
    pub fn size(&self) -> (usize, usize) {
        let f = self.frame.lock().unwrap();
        (f.width, f.height)
    }

    /// Copies the picture into `to` (width * height * 4 bytes); false if it does not fit.
    pub fn copy(&self, to: &mut [u8]) -> bool {
        let f = self.frame.lock().unwrap();
        if to.len() < f.pixels.len() {
            return false;
        }
        to[..f.pixels.len()].copy_from_slice(&f.pixels);
        true
    }

    /// A finger on the screen at x, y (in the picture's pixels), down or not.
    pub fn pointer(&self, x: i32, y: i32, down: bool) {
        let (w, h) = self.size();
        let x = x.clamp(0, w.saturating_sub(1) as i32) as u16;
        let y = y.clamp(0, h.saturating_sub(1) as i32) as u16;
        let mut m = vec![5u8, down as u8];
        m.extend(x.to_be_bytes());
        m.extend(y.to_be_bytes());
        if let Some(o) = self.out.lock().unwrap().as_mut() {
            let _ = o.write_all(&m);
        }
    }

    /// The mouse wheel turned at x, y: `steps` notches, up if above zero (a screen with a knob takes
    /// them as its turns). In this protocol a notch is a press and release of button 4 or 5.
    pub fn wheel(&self, x: i32, y: i32, steps: i32) {
        let (w, h) = self.size();
        let x = (x.clamp(0, w.saturating_sub(1) as i32) as u16).to_be_bytes();
        let y = (y.clamp(0, h.saturating_sub(1) as i32) as u16).to_be_bytes();
        let mut m = Vec::new();
        for _ in 0..steps.unsigned_abs().min(16) {
            for mask in [if steps > 0 { 8u8 } else { 16 }, 0] {
                m.extend([5u8, mask]);
                m.extend(x);
                m.extend(y);
            }
        }
        if let Some(o) = self.out.lock().unwrap().as_mut() {
            let _ = o.write_all(&m);
        }
    }

    pub fn close(&self) {
        self.closed.store(true, Ordering::SeqCst);
        if let Some(o) = self.out.lock().unwrap().as_ref() {
            o.shutdown();
        }
    }
}
