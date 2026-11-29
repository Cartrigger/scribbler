//! Klipper's host<->microcontroller protocol, enough to read what passed on a chip's serial line.
//!
//! A message block is: length, sequence (0x10 | n), the messages, CRC-16/CCITT (high, low), 0x7e.
//! Each message is its id and its arguments as variable-length integers.

use serde_json::Value;
use std::collections::HashMap;

pub fn crc16(data: &[u8]) -> u16 {
    let mut crc: u16 = 0xffff;
    for &b in data {
        let mut b = b ^ (crc & 0xff) as u8;
        b ^= b << 4;
        crc = (((b as u16) << 8) | (crc >> 8)) ^ ((b >> 4) as u16) ^ ((b as u16) << 3);
    }
    crc
}

fn dec_int(data: &[u8], pos: &mut usize) -> Option<i64> {
    let mut c = *data.get(*pos)?;
    *pos += 1;
    let mut v = (c & 0x7f) as i64;
    if c & 0x60 == 0x60 {
        v |= -0x20;
    }
    while c & 0x80 != 0 {
        c = *data.get(*pos)?;
        *pos += 1;
        v = (v << 7) | (c & 0x7f) as i64;
    }
    Some(v)
}

/// Message formats by id, from the dictionary a chip's firmware carries.
pub struct Dictionary {
    by_id: HashMap<i64, (String, Vec<(String, String)>, String)>,
    enum_names: HashMap<String, HashMap<i64, String>>,
}

impl Dictionary {
    pub fn new(d: &Value) -> Dictionary {
        let mut formats: HashMap<i64, String> = HashMap::new();
        formats.insert(0, "identify_response offset=%u data=%.*s".into());
        formats.insert(1, "identify offset=%u count=%c".into());
        for group in ["commands", "responses", "output"] {
            for (fmt, id) in d[group].as_object().into_iter().flatten() {
                if let Some(id) = id.as_i64() {
                    formats.insert(id, fmt.clone());
                }
            }
        }
        let mut enum_names = HashMap::new();
        for (name, values) in d["enumerations"].as_object().into_iter().flatten() {
            if name == "pin" {
                continue;
            }
            let mut table = HashMap::new();
            for (k, v) in values.as_object().into_iter().flatten() {
                if let Some(range) = v.as_array() {
                    // a range: first name, first value, count
                    let digits = k.len() - k.trim_end_matches(|c: char| c.is_ascii_digit()).len();
                    let (stem, first) = k.split_at(k.len() - digits);
                    let (Some(base), Some(count), Ok(first)) = (range.first().and_then(Value::as_i64), range.get(1).and_then(Value::as_i64), first.parse::<i64>()) else { continue };
                    for i in 0..count {
                        table.insert(base + i, format!("{stem}{}", first + i));
                    }
                } else if let Some(v) = v.as_i64() {
                    table.insert(v, k.clone());
                }
            }
            enum_names.insert(name.clone(), table);
        }
        let by_id = formats
            .into_iter()
            .map(|(id, fmt)| {
                let mut parts = fmt.split_whitespace();
                let name = parts.next().unwrap_or("").to_string();
                let args = if fmt.contains('=') {
                    parts.filter_map(|p| p.split_once('=')).map(|(a, t)| (a.to_string(), t.to_string())).collect()
                } else {
                    Vec::new()
                };
                (id, (name, args, fmt))
            })
            .collect();
        Dictionary { by_id, enum_names }
    }

    /// All messages of one block's payload, as text.
    pub fn decode(&self, data: &[u8]) -> Vec<String> {
        self.try_decode(data).unwrap_or_else(|| vec![format!("?undecodable {}", hex(data))])
    }

    fn try_decode(&self, data: &[u8]) -> Option<Vec<String>> {
        let mut out = Vec::new();
        let mut pos = 0;
        while pos < data.len() {
            let id = dec_int(data, &mut pos)?;
            let Some((name, args, fmt)) = self.by_id.get(&id) else {
                out.push(format!("?id={id} {}", hex(&data[pos..])));
                break;
            };
            if !fmt.contains('=') && fmt.contains('%') {
                // an "output" message: printf arguments only
                let mut vals = Vec::new();
                for _ in 0..fmt.matches('%').count() {
                    vals.push(dec_int(data, &mut pos)?.to_string());
                }
                out.push(format!("output: {fmt} <- {}", vals.join(" ")));
                continue;
            }
            let mut fields = vec![name.clone()];
            for (arg, typ) in args {
                if typ == "%*s" || typ == "%.*s" {
                    let n = *data.get(pos)? as usize;
                    pos += 1;
                    fields.push(format!("{arg}={}", hex(data.get(pos..pos + n)?)));
                    pos += n;
                } else {
                    let mut v = dec_int(data, &mut pos)?;
                    if typ == "%u" {
                        v &= 0xffff_ffff;
                    }
                    match self.enum_names.get(arg).and_then(|t| t.get(&v)) {
                        Some(n) => fields.push(format!("{arg}={n}")),
                        None => fields.push(format!("{arg}={v}")),
                    }
                }
            }
            out.push(fields.join(" "));
        }
        Some(out)
    }
}

pub fn hex(b: &[u8]) -> String {
    b.iter().map(|b| format!("{b:02x}")).collect()
}

pub fn unhex(s: &str) -> Option<Vec<u8>> {
    if s.len() % 2 != 0 {
        return None;
    }
    (0..s.len()).step_by(2).map(|i| u8::from_str_radix(s.get(i..i + 2)?, 16).ok()).collect()
}

/// Takes whole blocks off the front of `buf`: their payloads.
pub fn split_blocks(buf: &mut Vec<u8>) -> Vec<Vec<u8>> {
    let mut out = Vec::new();
    let mut at = 0;
    loop {
        while at < buf.len() && !(5..=64).contains(&buf[at]) {
            at += 1;
        }
        if buf.len() - at < 5 || buf.len() - at < buf[at] as usize {
            break;
        }
        let n = buf[at] as usize;
        let blk = &buf[at..at + n];
        if blk[n - 1] != 0x7e || crc16(&blk[..n - 3]) != ((blk[n - 3] as u16) << 8 | blk[n - 2] as u16) {
            at += 1;
            continue;
        }
        out.push(blk[2..n - 3].to_vec());
        at += n;
    }
    buf.drain(..at);
    out
}
