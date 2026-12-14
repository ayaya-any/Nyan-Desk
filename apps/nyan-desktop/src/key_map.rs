//! Translates GPUI `Keystroke` into Windows Virtual Key (`wVk`), hardware scan code (`wScan`),
//! and `is_extended` flag for accurate remote desktop keyboard injection.

use gpui_kit::Keystroke;
use nyan_wire::KeyEventMsg;

/// Maps a GPUI key name + down/up state into a `KeyEventMsg`.
/// Returns `None` if the key is unrecognized.
pub fn keystroke_to_wire(keystroke: &Keystroke, is_down: bool) -> Option<KeyEventMsg> {
    let key = keystroke.key.as_str();
    let (vk, scan, ext) = map_key_name(key)?;
    Some(KeyEventMsg {
        virtual_key: vk,
        scan_code: scan,
        is_down,
        is_extended: ext,
    })
}

fn map_key_name(key: &str) -> Option<(u32, u16, bool)> {
    // Single ASCII letters a..=z
    if key.len() == 1 {
        let b = key.as_bytes()[0];
        if b.is_ascii_alphabetic() {
            let up = b.to_ascii_uppercase();
            let scan = ascii_letter_scan(up);
            return Some((up as u32, scan, false));
        }
        if b.is_ascii_digit() {
            let scan = match b {
                b'1'..=b'9' => (b - b'1' + 0x02) as u16,
                b'0' => 0x0B,
                _ => 0,
            };
            return Some((b as u32, scan, false));
        }
        return match b {
            b'-' | b'_' => Some((0xBD, 0x0C, false)),
            b'=' | b'+' => Some((0xBB, 0x0D, false)),
            b'[' | b'{' => Some((0xDB, 0x1A, false)),
            b']' | b'}' => Some((0xDD, 0x1B, false)),
            b'\\' | b'|' => Some((0xDC, 0x2B, false)),
            b';' | b':' => Some((0xBA, 0x27, false)),
            b'\'' | b'"' => Some((0xDE, 0x28, false)),
            b'`' | b'~' => Some((0xC0, 0x29, false)),
            b',' | b'<' => Some((0xBC, 0x33, false)),
            b'.' | b'>' => Some((0xBE, 0x34, false)),
            b'/' | b'?' => Some((0xBF, 0x35, false)),
            b' ' => Some((0x20, 0x39, false)),
            b'!' => Some((b'1' as u32, 0x02, false)),
            b'@' => Some((b'2' as u32, 0x03, false)),
            b'#' => Some((b'3' as u32, 0x04, false)),
            b'$' => Some((b'4' as u32, 0x05, false)),
            b'%' => Some((b'5' as u32, 0x06, false)),
            b'^' => Some((b'6' as u32, 0x07, false)),
            b'&' => Some((b'7' as u32, 0x08, false)),
            b'*' => Some((b'8' as u32, 0x09, false)),
            b'(' => Some((b'9' as u32, 0x0A, false)),
            b')' => Some((b'0' as u32, 0x0B, false)),
            _ => None,
        };
    }

    match key.to_ascii_lowercase().as_str() {
        "space" => Some((0x20, 0x39, false)),
        "enter" | "return" => Some((0x0D, 0x1C, false)),
        "tab" => Some((0x09, 0x0F, false)),
        "backspace" => Some((0x08, 0x0E, false)),
        "escape" | "esc" => Some((0x1B, 0x01, false)),
        "delete" => Some((0x2E, 0x53, true)),
        "insert" => Some((0x2D, 0x52, true)),
        "home" => Some((0x24, 0x47, true)),
        "end" => Some((0x23, 0x4F, true)),
        "pageup" => Some((0x21, 0x49, true)),
        "pagedown" => Some((0x22, 0x51, true)),
        "up" => Some((0x26, 0x48, true)),
        "down" => Some((0x28, 0x50, true)),
        "left" => Some((0x25, 0x4B, true)),
        "right" => Some((0x27, 0x4D, true)),
        "capslock" => Some((0x14, 0x3A, false)),
        "shift" => Some((0x10, 0x2A, false)),
        "control" | "ctrl" => Some((0x11, 0x1D, false)),
        "alt" => Some((0x12, 0x38, false)),
        "platform" | "meta" | "super" | "cmd" => Some((0x5B, 0x5B, true)),
        "f1" => Some((0x70, 0x3B, false)),
        "f2" => Some((0x71, 0x3C, false)),
        "f3" => Some((0x72, 0x3D, false)),
        "f4" => Some((0x73, 0x3E, false)),
        "f5" => Some((0x74, 0x3F, false)),
        "f6" => Some((0x75, 0x40, false)),
        "f7" => Some((0x76, 0x41, false)),
        "f8" => Some((0x77, 0x42, false)),
        "f9" => Some((0x78, 0x43, false)),
        "f10" => Some((0x79, 0x44, false)),
        "f11" => Some((0x7A, 0x57, false)),
        "f12" => Some((0x7B, 0x58, false)),
        _ => None,
    }
}

fn ascii_letter_scan(ch: u8) -> u16 {
    match ch {
        b'Q' => 0x10,
        b'W' => 0x11,
        b'E' => 0x12,
        b'R' => 0x13,
        b'T' => 0x14,
        b'Y' => 0x15,
        b'U' => 0x16,
        b'I' => 0x17,
        b'O' => 0x18,
        b'P' => 0x19,
        b'A' => 0x1E,
        b'S' => 0x1F,
        b'D' => 0x20,
        b'F' => 0x21,
        b'G' => 0x22,
        b'H' => 0x23,
        b'J' => 0x24,
        b'K' => 0x25,
        b'L' => 0x26,
        b'Z' => 0x2C,
        b'X' => 0x2D,
        b'C' => 0x2E,
        b'V' => 0x2F,
        b'B' => 0x30,
        b'N' => 0x31,
        b'M' => 0x32,
        _ => 0,
    }
}
