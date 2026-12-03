//! A flattened device tree changed in place, without changing its size: a node's "status" set,
//! properties blanked. Enough to switch on a UART that a printer's tree has off, where the
//! tree is inside the kernel's boot image (`nand`: the K3, the SPARKX i8's own board) and the
//! emulator's own switch (-M ...,debug-uart=on, which changes the boot package's tree) does
//! not reach it. What qemu/hw/arm/t113.c does to the boot package's tree with libfdt.

use anyhow::{bail, Result};

const MAGIC: u32 = 0xd00d_feed;
const BEGIN_NODE: u32 = 1;
const END_NODE: u32 = 2;
const PROP: u32 = 3;
const NOP: u32 = 4;

fn be(b: &[u8], at: usize) -> Option<u32> {
    Some(u32::from_be_bytes(b.get(at..at + 4)?.try_into().ok()?))
}

/// The device trees in `data` (a kernel's boot image): (where, how long), each with a sound header.
pub fn find(data: &[u8]) -> Vec<(usize, usize)> {
    let mut out = Vec::new();
    let mut at = 0;
    while at + 40 <= data.len() {
        if be(data, at) == Some(MAGIC) {
            let (total, structs, strings, version) = (be(data, at + 4).unwrap() as usize, be(data, at + 8).unwrap() as usize, be(data, at + 12).unwrap() as usize, be(data, at + 20).unwrap());
            if total >= 40 && at + total <= data.len() && structs < total && strings < total && (16..=17).contains(&version) {
                out.push((at, total));
                at += total;
                continue;
            }
        }
        at += 4;
    }
    out
}

/// The properties of the node at `path` in the tree `t`: (name, where its data is, the data's length, where its PROP mark is).
fn properties(t: &[u8], path: &str) -> Option<Vec<(String, usize, usize, usize)>> {
    let (structs, strings) = (be(t, 8)? as usize, be(t, 12)? as usize);
    let name = |off: usize| -> Option<String> {
        let s = t.get(strings + off..)?;
        Some(String::from_utf8_lossy(&s[..s.iter().position(|c| *c == 0)?]).to_string())
    };
    let mut at = structs;
    let mut here: Vec<String> = Vec::new();
    let mut found: Option<Vec<(String, usize, usize, usize)>> = None;
    loop {
        match be(t, at)? {
            BEGIN_NODE => {
                let s = t.get(at + 4..)?;
                let len = s.iter().position(|c| *c == 0)?;
                here.push(String::from_utf8_lossy(&s[..len]).to_string());
                at += 4 + (len + 1 + 3) / 4 * 4;
                if here[1..].iter().map(|n| format!("/{n}")).collect::<String>() == path {
                    found = Some(Vec::new());
                }
            }
            END_NODE => {
                if here[1..].iter().map(|n| format!("/{n}")).collect::<String>() == path {
                    return found;
                }
                here.pop()?;
                at += 4;
            }
            PROP => {
                let (len, nameoff) = (be(t, at + 4)? as usize, be(t, at + 8)? as usize);
                if let (Some(f), true) = (found.as_mut(), here[1..].iter().map(|n| format!("/{n}")).collect::<String>() == path) {
                    f.push((name(nameoff)?, at + 12, len, at));
                }
                at += 12 + (len + 3) / 4 * 4;
            }
            NOP => at += 4,
            _ => return found,
        }
    }
}

/// Whether the tree has the node, switched off or on.
pub fn has_node(t: &[u8], path: &str) -> bool {
    properties(t, path).is_some_and(|p| p.iter().any(|(n, ..)| n == "status"))
}

/// Switches the node on: its "status" becomes "okay" (in the room of what it was), and the
/// properties named in `blank` are taken out (their room filled with marks that mean nothing) -
/// a UART's pins, which in the printer's tree may be another part's.
pub fn switch_on(t: &mut [u8], path: &str, blank: &[&str]) -> Result<()> {
    let Some(props) = properties(t, path) else { bail!("the device tree has no {path}") };
    let Some((_, at, len, _)) = props.iter().find(|(n, ..)| n == "status") else { bail!("{path} has no status") };
    if *len < 5 {
        bail!("{path}: no room for \"okay\" in its status");
    }
    t[*at..*at + *len].fill(0);
    t[*at..*at + 4].copy_from_slice(b"okay");
    for (name, _, len, mark) in &props {
        if blank.contains(&name.as_str()) {
            let end = mark + 12 + (len + 3) / 4 * 4;
            for word in t[*mark..end].chunks_mut(4) {
                word.copy_from_slice(&NOP.to_be_bytes());
            }
        }
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    /// A tree: / { soc@3000000 { uart@2501000 { status = "disabled"; pinctrl-names = "default"; pinctrl-0 = <7>; reg = <1 2>; }; other { status = "okay"; }; }; };
    fn tree() -> Vec<u8> {
        let names = b"status\0pinctrl-names\0pinctrl-0\0reg\0";
        let off = |n: &str| names.windows(n.len() + 1).position(|w| &w[..n.len()] == n.as_bytes() && w[n.len()] == 0).unwrap() as u32;
        let mut s: Vec<u8> = Vec::new();
        let word = |s: &mut Vec<u8>, v: u32| s.extend_from_slice(&v.to_be_bytes());
        let node = |s: &mut Vec<u8>, n: &str| {
            s.extend_from_slice(&BEGIN_NODE.to_be_bytes());
            s.extend_from_slice(n.as_bytes());
            s.push(0);
            while s.len() % 4 != 0 {
                s.push(0);
            }
        };
        let prop = |s: &mut Vec<u8>, n: &str, d: &[u8]| {
            s.extend_from_slice(&PROP.to_be_bytes());
            s.extend_from_slice(&(d.len() as u32).to_be_bytes());
            s.extend_from_slice(&off(n).to_be_bytes());
            s.extend_from_slice(d);
            while s.len() % 4 != 0 {
                s.push(0);
            }
        };
        node(&mut s, "");
        node(&mut s, "soc@3000000");
        node(&mut s, "uart@2501000");
        prop(&mut s, "status", b"disabled\0");
        prop(&mut s, "pinctrl-names", b"default\0");
        prop(&mut s, "pinctrl-0", &7u32.to_be_bytes());
        prop(&mut s, "reg", &[0, 0, 0, 1, 0, 0, 0, 2]);
        word(&mut s, END_NODE);
        node(&mut s, "other");
        prop(&mut s, "status", b"okay\0");
        word(&mut s, END_NODE);
        word(&mut s, END_NODE);
        word(&mut s, END_NODE);
        word(&mut s, 9);
        let mut t = Vec::new();
        let total = 40 + s.len() + names.len();
        for v in [MAGIC, total as u32, 40, (40 + s.len()) as u32, 40, 17, 16, 0, names.len() as u32, s.len() as u32] {
            word(&mut t, v);
        }
        t.extend_from_slice(&s);
        t.extend_from_slice(names);
        t
    }

    #[test]
    fn a_uart_switched_on_in_place() {
        let t = tree();
        // inside something larger, as in a kernel's boot image
        let mut image = vec![0x5au8; 4096];
        image.extend_from_slice(&t);
        image.extend_from_slice(&[0xa5; 100]);
        assert_eq!(find(&image), [(4096, t.len())]);
        let path = "/soc@3000000/uart@2501000";
        let tree = &mut image[4096..4096 + t.len()];
        assert!(has_node(tree, path) && !has_node(tree, "/soc@3000000/uart@2500400") && !has_node(tree, "/soc@3000000"));
        switch_on(tree, path, &["pinctrl-names", "pinctrl-0", "pinctrl-1"]).unwrap();
        let p = properties(tree, path).unwrap();
        // "okay" in the room of "disabled"; the pins gone; the rest as it was, the other node too
        assert_eq!(p.iter().map(|(n, ..)| n.as_str()).collect::<Vec<_>>(), ["status", "reg"]);
        assert_eq!(&tree[p[0].1..p[0].1 + p[0].2], b"okay\0\0\0\0\0");
        assert_eq!(&tree[p[1].1..p[1].1 + 8], [0, 0, 0, 1, 0, 0, 0, 2]);
        let other = properties(tree, "/soc@3000000/other").unwrap();
        assert_eq!(&tree[other[0].1..other[0].1 + 5], b"okay\0");
        assert_eq!(tree.len(), t.len());
        assert!(switch_on(tree, "/soc@3000000/none", &[]).is_err());
    }
}
