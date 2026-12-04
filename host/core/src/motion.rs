//! What the simulated printer did, for a picture of it: where the head is, the plastic it laid,
//! the filament it pushed out standing still (purges), and which filament it was.
//!
//! Read from the run directory's motion.log, which `runner` writes from what the mainboard's
//! emulator reports: where the axes are as counted from the firmware's step pulses, so this is
//! what the motors were told, not what the G-code asked for. Three kinds of line:
//! - `<ms> <x> <y> <z> <e> <hotend> <bed>`: the axes, every 4 ms of the machine's time while
//!   something moves;
//! - `tool <ms> <feed> <rrggbb|->`: the filament that reaches the nozzle from now on (`runner`,
//!   from the boxes' and the nozzle changer's shared file and the printer's status): feed 0 none
//!   (the nozzle keeps the last one's), 1 + 4 * box + slot from a filament box or a feed unit's
//!   inlet, 65 + n the nozzle changer's hot end n or the tool head n of a printer whose heads
//!   each have a dock; its colour where a tag, the settings or the printer say it;
//! - `head <ms> <carried> <dock>`: tool heads that each have a dock (the Snapmaker U1) - the head
//!   the carriage carries from now on and the dock the carriage stands in, each -1 for none. From
//!   the simulator, at the moment the latch takes a head or lets it go; the axes' E is the
//!   carried head's filament.
//!
//! Plastic is laid where the nozzle moves while the extruder turns and is not pulled back far
//! below the furthest it has been: a travel (the extruder standing) lays nothing, nor does
//! filament pushed forward again after it was pulled back. The extruder may run backwards for a
//! moment within a printed line - pressure advance takes filament back as the head slows into a
//! corner - and, being driven by another chip whose emulator runs up to a few ms ahead of or
//! behind the axes', its position is seen a little early or late against X and Y; so how wide a
//! strand is comes from the filament per mm of path over the last few millimetres, not from one
//! sample's share, and a sample where the extruder stood for a moment between two that lay plastic
//! lays plastic too. Each straight stretch is one strand; its height is the layer's. A new layer is
//! one printed after the nozzle was lifted (Z moving with X and Y still, or steeply during a move
//! that lays nothing): its height alone does not tell, because the bed mesh moves Z along with X
//! and Y within a layer. Filament pushed beyond the furthest with the nozzle standing still is a
//! purge (as into a filament box's chute): one heap where it stood.

use std::fs::File;
use std::io::{Read, Seek, SeekFrom};
use std::path::PathBuf;

/// x0, y0, x1, y1, z, lift, filament mm
pub type Strand = [f32; 7];
/// filament pushed out with the nozzle standing still: x, y, z, filament mm
pub type Purge = [f32; 4];

/// A filament as a strand carries it: bit 31 its colour is known, bits 24..31 the feed (see the
/// head of this file; 0 not known), bits 0..24 the colour, 0xRRGGBB.
pub fn feed_word(feed: u32, rgb: Option<u32>) -> u32 {
    ((feed & 0x7f) << 24) | rgb.map(|c| (1 << 31) | (c & 0xff_ffff)).unwrap_or(0)
}

/// Purges smaller than this (mm of filament) are not shown: an extruder seen a moment ahead of
/// the axes at the start of a line, an unretract a little longer than its retract.
const PURGE_MIN: f32 = 1.5;
/// How far below the furthest the extruder may be while still laying plastic (pressure advance
/// in a corner at speed takes back up to about this much); a retraction goes further.
const PA_SLACK: f64 = 0.6;
/// Over how many mm of path the filament per mm is averaged.
const FLOW_MM: f64 = 6.0;

pub struct Model {
    path: PathBuf,
    offset: u64,
    rest: Vec<u8>,
    /// finished strands
    pub strands: Vec<Strand>,
    /// the filament of each finished strand (`feed_word`)
    pub feeds: Vec<u32>,
    /// the strand being laid
    pub run: Option<Strand>,
    /// purges that ended, and the filament of each
    pub purges: Vec<Purge>,
    pub purge_feeds: Vec<u32>,
    purge: Option<Purge>,
    /// the filament in the nozzle now (`feed_word`): the last one that reached it
    pub feed: u32,
    /// goes up when the picture starts anew
    pub epoch: u32,
    /// ms, x, y, z, e, hotend, bed
    pub pos: Option<[f64; 7]>,
    e_max: Option<f64>,
    /// filament laid, mm
    pub used: f64,
    lift: f64,
    /// the filament per mm of path, over about FLOW_MM: filament and path
    flow: (f64, f64),
    /// the last sample moved the nozzle and laid plastic; one that moved without the extruder
    /// turning, kept until the next shows whether it lies inside a line (x0, y0, x1, y1)
    laid: bool,
    held: Option<[f64; 4]>,
    /// the last sample had the nozzle standing (a retraction, an unretract, a purge)
    stood: bool,
    /// tool heads with docks: the head on the carriage and the dock the carriage stands in (-1:
    /// none), once the record said (`head` lines)
    pub head: Option<(i32, i32)>,
}

impl Model {
    pub fn new(path: PathBuf) -> Model {
        Model {
            path, offset: 0, rest: Vec::new(), strands: Vec::new(), feeds: Vec::new(), run: None, purges: Vec::new(), purge_feeds: Vec::new(),
            purge: None, feed: 0, epoch: 0, pos: None, e_max: None, used: 0.0, lift: 0.0, flow: (0.0, 0.0), laid: false, held: None,
            stood: false, head: None,
        }
    }

    /// Forgets the plastic laid so far.
    pub fn clear(&mut self) {
        self.strands.clear();
        self.feeds.clear();
        self.purges.clear();
        self.purge_feeds.clear();
        self.purge = None;
        self.run = None;
        self.held = None;
        self.laid = false;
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
            self.feed = 0;
            self.head = None;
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
            self.line(std::str::from_utf8(line).unwrap_or(""));
        }
        true
    }

    /// One line of motion.log.
    pub fn line(&mut self, line: &str) {
        let mut words = line.split_whitespace();
        if line.starts_with("tool ") {
            let w: Vec<&str> = words.skip(2).collect();
            let feed = w.first().and_then(|f| f.parse::<u32>().ok()).unwrap_or(0);
            let rgb = w.get(1).and_then(|c| u32::from_str_radix(c, 16).ok().filter(|_| c.len() == 6));
            if feed != 0 {
                self.end_purge();
                self.end_run();     // a strand is of one filament
                self.feed = feed_word(feed, rgb);
            }
            return;
        }
        if line.starts_with("head ") {
            let w: Vec<i32> = words.skip(2).map_while(|n| n.parse().ok()).collect();
            if let [carried, dock] = w[..] {
                if self.head.is_some_and(|h| h.0 != carried) {
                    self.end_purge();       // what was coming out was the other head's
                    self.end_run();
                    self.laid = false;
                    self.held = None;
                }
                self.head = Some((carried, dock));
            }
            return;
        }
        let mut p = [0f64; 7];
        for v in p.iter_mut() {
            match words.next().map(str::parse::<f64>) {
                Some(Ok(x)) => *v = x,
                _ => return,
            }
        }
        if words.next().is_none() {
            self.sample(p);
        }
    }

    fn end_run(&mut self) {
        if let Some(r) = self.run.take() {
            self.strands.push(r);
            self.feeds.push(self.feed);
        }
    }

    /// The purge going on now, the nozzle still standing over it, once it is big enough to show:
    /// x, y, z, filament mm so far (its filament is `feed`).
    pub fn purge_now(&self) -> Option<Purge> {
        self.purge.filter(|p| p[3] >= PURGE_MIN)
    }

    fn end_purge(&mut self) {
        if let Some(p) = self.purge.take().filter(|p| p[3] >= PURGE_MIN) {
            self.purges.push(p);
            self.purge_feeds.push(self.feed);
        }
    }

    /// Plastic laid along a-b with `de` mm of filament (it went into the flow already).
    fn lay(&mut self, a: [f64; 2], b: [f64; 2], z: f64) {
        let len = (b[0] - a[0]).hypot(b[1] - a[1]);
        let per_mm = if self.flow.1 > 0.5 { self.flow.0 / self.flow.1 } else { 0.035 };
        let de = (per_mm * len) as f32;
        let lift = ((self.lift * 1000.0).round() / 1000.0) as f32;
        if let Some(r) = self.run {
            // still the same straight stretch? the new point must lie on its line, ahead
            let (ux, uy) = ((r[2] - r[0]) as f64, (r[3] - r[1]) as f64);
            let n = ux.hypot(uy);
            let off = (ux * (b[1] - r[1] as f64) - uy * (b[0] - r[0] as f64)).abs() / n.max(1e-9);
            let ahead = ux * (b[0] - a[0]) + uy * (b[1] - a[1]) > 0.0;
            let joined = (a[0] - r[2] as f64).abs() + (a[1] - r[3] as f64).abs() < 1e-3;
            if !(joined && ahead && off < 0.03 && (z - r[4] as f64).abs() < 0.01 && (lift - r[5]).abs() < 0.01) {
                self.end_run();
            }
        }
        match &mut self.run {
            Some(r) => {
                r[2] = b[0] as f32;
                r[3] = b[1] as f32;
                r[6] += de;
            }
            None => self.run = Some([a[0] as f32, a[1] as f32, b[0] as f32, b[1] as f32, z as f32, lift, de]),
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
        let de = p[4] - last[4];
        let beyond = p[4] - e_max;          // filament pushed out beyond the furthest it had been
        // a lift: Z going with X and Y still, or far steeper than a bed mesh would move it
        // on a move that lays nothing (slicers also change layer while travelling)
        let dz = p[3] - last[3];
        let turning = de.abs() > 1e-5;
        if !moved || (!turning && dz.abs() > 0.02 * dx.hypot(dy)) {
            self.lift += dz;
        }
        if beyond > 0.0 {
            self.e_max = Some(p[4]);
            self.used += beyond;
        }
        if !moved {
            // the nozzle standing: filament pushed out beyond the furthest is a purge; filament
            // pulled back ends the strand (a retraction)
            if beyond > 1e-4 {
                let at = [last[1] as f32, last[2] as f32, last[3] as f32];
                match &mut self.purge {
                    Some(q) => q[3] += beyond as f32,
                    None => self.purge = Some([at[0], at[1], at[2], beyond as f32]),
                }
            }
            if de < -1e-4 || dz.abs() > 1e-3 {
                self.end_run();
                self.laid = false;
                self.held = None;
            }
            self.stood = true;
            return;
        }
        self.end_purge();
        let stood = std::mem::replace(&mut self.stood, false);
        // moving: laying plastic while the extruder turns and is not pulled back far
        let top = self.e_max.unwrap_or(p[4]);
        let laying = turning && top - p[4] < PA_SLACK && (de > 0.0 || self.laid || self.held.is_some());
        let (a, b) = ([last[1], last[2]], [p[1], p[2]]);
        let len = dx.hypot(dy);
        if laying {
            // the filament per mm, over the last FLOW_MM or so
            let keep = (1.0 - len / FLOW_MM).max(0.0);
            self.flow = (self.flow.0 * keep + de, self.flow.1 * keep + len);
            if let Some(h) = self.held.take() {
                self.lay([h[0], h[1]], [h[2], h[3]], p[3]);     // the extruder stood a moment within the line
            }
            self.lay(a, b, p[3]);
            self.laid = true;
        } else if !turning && top - p[4] < 1e-3 && (self.laid || stood) && self.held.is_none() {
            // the extruder standing at its furthest, right after a line or after the nozzle stood
            // (an unretract): a travel, or the extruder seen late - the next sample says
            self.held = Some([a[0], a[1], b[0], b[1]]);
        } else {
            self.end_run();
            self.held = None;
            self.laid = false;
        }
    }
}

/// The colour a tag's 40 characters give (characters 18..24 after the "0" at 17), as 0xRRGGBB.
pub fn tag_colour(tag: &str) -> Option<u32> {
    if tag.len() != 40 || !tag.is_ascii() {
        return None;
    }
    u32::from_str_radix(&tag[18..24], 16).ok()
}

/// The filament that reaches the nozzle, from the boxes' shared file's at_toolhead and in_head
/// and the printer's status: (feed, colour) as a `tool` line has them.
pub fn feed_of(status: &serde_json::Value, at_toolhead: i32, in_head: i32) -> (u32, Option<u32>) {
    let slot_colour = |s: &serde_json::Value| -> Option<u32> {
        ["tag", "record"].iter().find_map(|k| s[*k].as_str().and_then(tag_colour))
    };
    if status["printer"]["changer"].is_object() {
        // a nozzle changer: each hot end keeps its own filament, from the feed unit's inlet of its number
        if in_head < 0 || in_head > 15 {
            return (0, None);
        }
        let i = in_head as usize;
        let tags = &status["tags"]["tags"][i];
        let rgb = (tags["read"].as_bool() != Some(false)).then(|| tags["tag"].as_str().and_then(tag_colour)).flatten()
            .or_else(|| slot_colour(&status["feed_unit"]["slots"][i]));
        return (65 + i as u32, rgb);
    }
    if at_toolhead <= 0 || at_toolhead > 64 {
        return (0, None);
    }
    let (b, s) = (((at_toolhead - 1) / 4) as usize, ((at_toolhead - 1) % 4) as usize);
    let slot = &status["cfs"]["boxes"][b]["slots"][s];
    let rgb = slot_colour(slot).or_else(|| slot_colour(&status["feed_unit"]["slots"][s]));
    (at_toolhead as u32, rgb)
}

/// The colour of each tool head's filament as the printer itself has it: the Snapmaker U1's
/// Klipper object print_task_config (Moonraker's objects), filament_color_rgba, "RRGGBBAA" for
/// each head - set at its screen, by SET_PRINT_FILAMENT_CONFIG or from a spool's tag. None where
/// it says nothing; all four the factory's white says nothing either.
pub fn head_colours(objects: &serde_json::Value) -> Vec<Option<u32>> {
    let list: Vec<Option<u32>> = objects["print_task_config"]["filament_color_rgba"].as_array().map(|a| {
        a.iter().map(|c| c.as_str().filter(|c| c.len() == 8 && c.is_ascii()).and_then(|c| u32::from_str_radix(&c[..6], 16).ok())).collect()
    }).unwrap_or_default();
    if list.iter().all(|c| *c == Some(0xFF_FFFF)) {
        return vec![None; list.len()];
    }
    list
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    fn model(lines: &[String]) -> Model {
        let mut m = Model::new(PathBuf::new());
        for l in lines {
            m.line(l);
        }
        m
    }

    #[test]
    fn a_line_with_pressure_advance_and_a_late_extruder_is_one_even_strand() {
        // a straight line at 300 mm/s, sampled every 4 ms (1.2 mm); the extruder's position seen
        // a sample late, and in the middle taking back a little as at a corner
        let mut lines = vec!["0 10.000 10.000 0.200 0.000 220 60".to_string(), "4 10.000 10.000 0.200 0.000 220 60".to_string()];
        let mut e = 0.0;
        for i in 1..=40 {
            let x = 10.0 + 1.2 * i as f64;
            e += match i {
                1 => 0.0,                   // late: the extruder has not moved yet
                20 | 21 => -0.02,           // pressure advance taking back
                _ => 0.045,
            };
            lines.push(format!("{} {x:.3} 10.000 0.200 {e:.4} 220 60", 4 + 4 * i));
        }
        let m = model(&lines);
        let mut all = m.strands.clone();
        all.extend(m.run);
        assert_eq!(all.len(), 1, "{all:?}");
        let s = all[0];
        assert!((s[0] - 10.0).abs() < 0.01 && (s[2] - 58.0).abs() < 0.01, "{s:?}");
    }

    #[test]
    fn a_travel_lays_nothing_and_a_purge_is_a_heap() {
        let lines: Vec<String> = [
            "0 10 10 0.2 0 220 60", "4 20 10 0.2 0.4 220 60",      // a line
            "8 20 10 0.2 -0.4 220 60",                               // retract
            "12 60 10 0.2 -0.4 220 60", "16 100 10 0.2 -0.4 220 60", // travel
            "20 100 10 0.2 0.4 220 60",                              // unretract
            "24 100 10 0.2 30.4 220 60", "28 100 10 0.2 60.4 220 60", // purge, 60 mm
            "32 110 10 0.2 60.4 220 60",
        ].iter().map(|s| s.to_string()).collect();
        let m = model(&lines);
        assert_eq!(m.strands.len() + m.run.iter().count(), 1);
        assert_eq!(m.purges.len(), 1);
        assert!((m.purges[0][3] - 60.0).abs() < 0.01 && m.purges[0][0] == 100.0);
    }

    #[test]
    fn a_purge_shows_while_it_goes_on_and_ends_when_the_head_moves() {
        let mut m = model(&["0 -18.5 130 5 0 220 60".to_string(), "4 -18.5 130 5 1 220 60".to_string()]);
        assert!(m.purge_now().is_none());       // too little yet
        m.line("8 -18.5 130 5 20 220 60");
        assert_eq!(m.purge_now(), Some([-18.5, 130.0, 5.0, 20.0]));
        m.line("12 -18.5 130 5 19.2 220 60");   // a retraction while standing: still the same purge
        m.line("16 -18.5 130 5 40 220 60");
        assert_eq!(m.purge_now().map(|p| p[3]), Some(40.0));
        assert!(m.purges.is_empty());
        m.line("20 0 130 5 40 220 60");         // the wipe: the head moves away
        assert!(m.purge_now().is_none());
        assert_eq!(m.purges, vec![[-18.5, 130.0, 5.0, 40.0]]);
    }

    #[test]
    fn strands_carry_the_filament_that_reached_the_nozzle() {
        let lines: Vec<String> = [
            "tool 0 3 FDD835", "0 10 10 0.2 0 220 60", "4 20 10 0.2 0.4 220 60", "8 30 10 0.2 0.8 220 60",
            "tool 9 0 -",                       // pulled back: the nozzle keeps the last filament
            "tool 10 1 E53935", "12 30 20 0.2 1.2 220 60",
        ].iter().map(|s| s.to_string()).collect();
        let mut m = model(&lines);
        m.end_run();
        assert_eq!(m.feeds, vec![feed_word(3, Some(0xFDD835)), feed_word(1, Some(0xE53935))]);
    }

    #[test]
    fn heads_with_docks_each_lay_their_own_filament() {
        let lines: Vec<String> = [
            "head 0 0 -1", "tool 0 65 E53935", "0 10 10 0.2 0 220 60", "4 20 10 0.2 0.4 220 60", "8 30 10 0.2 0.8 220 60",
            "head 9 -1 0",                      // let go in its dock: the strand ends
            "12 102.7 332.2 0.2 0.8 220 60",
            "head 16 1 1", "tool 16 66 -", "20 94.2 332.2 0.2 0 220 60", "24 30 20 0.2 0 220 60", "28 40 20 0.2 0.4 220 60",
            "head 30 1 -1",                     // said again: nothing ends
            "32 50 20 0.2 0.8 220 60",
        ].iter().map(|s| s.to_string()).collect();
        let mut m = model(&lines);
        assert_eq!(m.head, Some((1, -1)));
        m.end_run();
        assert_eq!(m.feeds, vec![feed_word(65, Some(0xE53935)), feed_word(66, None)]);
        assert!((m.strands[1][0] - 30.0).abs() < 0.01 && (m.strands[1][2] - 50.0).abs() < 0.01, "{:?}", m.strands);
    }

    #[test]
    fn the_heads_colours_from_the_printer() {
        let o = json!({"print_task_config": {"filament_color_rgba": ["FF0000FF", "00FF0080", "FFFFFFFF", "nonsense"]}});
        assert_eq!(head_colours(&o), vec![Some(0xFF0000), Some(0x00FF00), Some(0xFFFFFF), None]);
        let factory = json!({"print_task_config": {"filament_color_rgba": ["FFFFFFFF", "FFFFFFFF", "FFFFFFFF", "FFFFFFFF"]}});
        assert_eq!(head_colours(&factory), vec![None; 4]);
        assert!(head_colours(&json!({})).is_empty());
    }

    #[test]
    fn the_feed_from_the_status() {
        let st = json!({"cfs": {"boxes": [{"slots": [{"tag": ""}, {"tag": "AB1240276A210100101E88E50330000002000000"}]},
                                           {"slots": [{"record": "AB1240276A21010010E539350330000001000000"}]}]}});
        assert_eq!(feed_of(&st, 2, 0), (2, Some(0x1E88E5)));
        assert_eq!(feed_of(&st, 5, 0), (5, Some(0xE53935)));
        assert_eq!(feed_of(&st, 1, 0), (1, None));
        assert_eq!(feed_of(&st, 0, 0), (0, None));
        let k3 = json!({"printer": {"changer": {}}, "tags": {"tags": [{}, {"read": true, "tag": "AB1240276A21010010FDD8350330000003000000"}]}});
        assert_eq!(feed_of(&k3, 0, 1), (66, Some(0xFDD835)));
        assert_eq!(feed_of(&k3, 0, -1), (0, None));
    }
}
