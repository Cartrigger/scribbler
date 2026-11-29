//! What the simulated printer did, for a picture of it: where the head is and the plastic it laid.
//!
//! Read from the run directory's motion.log, which `runner` writes from what the mainboard's
//! emulator reports: where the axes are as counted from the firmware's step pulses, so this is
//! what the motors were told, not what the G-code asked for.
//!
//! Plastic is laid where the nozzle moves while the extruder is ahead of the furthest it has
//! been: filament pulled back and pushed forward again lays nothing. Each straight stretch is
//! one strand; its height is the layer's, its width follows from how much filament went into
//! it. A new layer is one printed after the nozzle was lifted (Z moving with X and Y still, or
//! steeply during a move that lays nothing): its height alone does not tell, because the bed
//! mesh moves Z along with X and Y within a layer.

use std::fs::File;
use std::io::{Read, Seek, SeekFrom};
use std::path::PathBuf;

/// x0, y0, x1, y1, z, lift, filament mm
pub type Strand = [f32; 7];

pub struct Model {
    path: PathBuf,
    offset: u64,
    rest: Vec<u8>,
    /// finished strands
    pub strands: Vec<Strand>,
    /// the strand being laid
    pub run: Option<Strand>,
    /// goes up when the picture starts anew
    pub epoch: u32,
    /// ms, x, y, z, e, hotend, bed
    pub pos: Option<[f64; 7]>,
    e_max: Option<f64>,
    /// filament laid, mm
    pub used: f64,
    lift: f64,
}

impl Model {
    pub fn new(path: PathBuf) -> Model {
        Model { path, offset: 0, rest: Vec::new(), strands: Vec::new(), run: None, epoch: 0, pos: None, e_max: None, used: 0.0, lift: 0.0 }
    }

    /// Forgets the plastic laid so far.
    pub fn clear(&mut self) {
        self.strands.clear();
        self.run = None;
        self.epoch += 1;
        self.used = 0.0;
        self.e_max = self.pos.map(|p| p[4]);
    }

    /// Takes in what was written since the last call. True if anything was.
    pub fn poll(&mut self) -> bool {
        let Ok(mut f) = File::open(&self.path) else { return false };
        let len = f.metadata().map(|m| m.len()).unwrap_or(0);
        if len < self.offset {
            // the printer was started again
            self.offset = 0;
            self.rest.clear();
            self.pos = None;
            self.clear();
        }
        if len == self.offset || f.seek(SeekFrom::Start(self.offset)).is_err() {
            return false;
        }
        let mut data = std::mem::take(&mut self.rest);
        let Ok(n) = f.take(64 << 20).read_to_end(&mut data) else { return false };
        self.offset += n as u64;
        let end = data.iter().rposition(|&b| b == b'\n').map(|i| i + 1).unwrap_or(0);
        self.rest = data[end..].to_vec();
        for line in data[..end].split(|&b| b == b'\n') {
            let mut p = [0f64; 7];
            let mut n = 0;
            for w in std::str::from_utf8(line).unwrap_or("").split_whitespace() {
                match (n < 7, w.parse::<f64>()) {
                    (true, Ok(v)) => p[n] = v,
                    _ => {
                        n = 99;
                        break;
                    }
                }
                n += 1;
            }
            if n == 7 {
                self.sample(p);
            }
        }
        true
    }

    fn end_run(&mut self) {
        if let Some(r) = self.run.take() {
            self.strands.push(r);
        }
    }

    fn sample(&mut self, p: [f64; 7]) {
        let last = self.pos.replace(p);
        let (Some(last), Some(e_max)) = (last, self.e_max) else {
            self.e_max = Some(p[4]);
            return;
        };
        if p[0] < last[0] {
            // the emulator started again
            self.clear();
            self.e_max = Some(p[4]);
            return;
        }
        let (dx, dy) = (p[1] - last[1], p[2] - last[2]);
        let moved = dx.abs() + dy.abs() > 1e-3;
        let de = p[4] - e_max;
        // a lift: Z going with X and Y still, or far steeper than a bed mesh would move it
        // on a move that lays nothing (slicers also change layer while travelling)
        let dz = p[3] - last[3];
        if !moved || (de <= 1e-4 && dz.abs() > 0.02 * dx.hypot(dy)) {
            self.lift += dz;
        }
        if de > 1e-4 {
            self.e_max = Some(p[4]);
        }
        if de > 1e-4 && moved {
            self.used += de;
            if let Some(r) = self.run {
                // still the same straight stretch? the new point must lie on its line, ahead
                let (ux, uy) = ((r[2] - r[0]) as f64, (r[3] - r[1]) as f64);
                let n = ux.hypot(uy);
                let off = (ux * (p[2] - r[1] as f64) - uy * (p[1] - r[0] as f64)).abs() / n;
                let ahead = ux * dx + uy * dy > 0.0;
                let joined = (last[1] - r[2] as f64).abs() + (last[2] - r[3] as f64).abs() < 1e-3;
                if !(joined && ahead && off < 0.03 && (p[3] - r[4] as f64).abs() < 0.01 && (self.lift - r[5] as f64).abs() < 0.01) {
                    self.end_run();
                }
            }
            match &mut self.run {
                Some(r) => {
                    r[2] = p[1] as f32;
                    r[3] = p[2] as f32;
                    r[6] += de as f32;
                }
                None => self.run = Some([last[1] as f32, last[2] as f32, p[1] as f32, p[2] as f32, p[3] as f32, ((self.lift * 1000.0).round() / 1000.0) as f32, de as f32]),
            }
        } else if moved || de < -1e-4 {
            self.end_run(); // a move without plastic, or a retraction
        }
    }
}
