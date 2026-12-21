//! Windows `SendInput` mouse & keyboard injection + Win32 Clipboard sync.

use nyan_wire::{KeyEventMsg, MonitorInfo, MouseAction, MouseEventMsg, SpecialKeyAction};
use windows::core::PCSTR;
use windows::Win32::Foundation::{HANDLE, HGLOBAL};
use windows::Win32::System::DataExchange::{
    CloseClipboard, EmptyClipboard, GetClipboardData, GetClipboardSequenceNumber, OpenClipboard,
    SetClipboardData,
};
use windows::Win32::System::LibraryLoader::{GetProcAddress, LoadLibraryA};
use windows::Win32::System::Memory::{GlobalAlloc, GlobalLock, GlobalUnlock, GMEM_MOVEABLE};
use windows::Win32::System::Shutdown::LockWorkStation;
use windows::Win32::UI::Input::KeyboardAndMouse::{
    SendInput, INPUT, INPUT_0, INPUT_KEYBOARD, INPUT_MOUSE, KEYBDINPUT, KEYEVENTF_EXTENDEDKEY,
    KEYEVENTF_KEYUP, KEYEVENTF_SCANCODE, MOUSEEVENTF_ABSOLUTE, MOUSEEVENTF_HWHEEL,
    MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_LEFTUP, MOUSEEVENTF_MIDDLEDOWN, MOUSEEVENTF_MIDDLEUP,
    MOUSEEVENTF_MOVE, MOUSEEVENTF_RIGHTDOWN, MOUSEEVENTF_RIGHTUP, MOUSEEVENTF_VIRTUALDESK,
    MOUSEEVENTF_WHEEL, MOUSEEVENTF_XDOWN, MOUSEEVENTF_XUP, MOUSEINPUT, VIRTUAL_KEY, VK_CONTROL,
    VK_D, VK_ESCAPE, VK_LWIN, VK_MENU, VK_SHIFT, VK_TAB,
};
use windows::Win32::UI::WindowsAndMessaging::{
    GetSystemMetrics, SM_CXVIRTUALSCREEN, SM_CYVIRTUALSCREEN, SM_XVIRTUALSCREEN, SM_YVIRTUALSCREEN,
    XBUTTON1, XBUTTON2,
};

const CF_UNICODETEXT: u32 = 13;

pub struct InputInjector;

impl InputInjector {
    /// Injects a normalized mouse event mapped precisely onto the active monitor within
    /// the multi-monitor Windows Virtual Desktop coordinate space (`0..65535`).
    pub fn inject_mouse(msg: &MouseEventMsg, monitor: &MonitorInfo) {
        unsafe {
            let vx = GetSystemMetrics(SM_XVIRTUALSCREEN) as f64;
            let vy = GetSystemMetrics(SM_YVIRTUALSCREEN) as f64;
            let vw = GetSystemMetrics(SM_CXVIRTUALSCREEN).max(1) as f64;
            let vh = GetSystemMetrics(SM_CYVIRTUALSCREEN).max(1) as f64;

            let nx = msg.norm_x.clamp(0.0, 1.0);
            let ny = msg.norm_y.clamp(0.0, 1.0);
            let mon_w = (monitor.width.max(1) - 1).max(1) as f64;
            let mon_h = (monitor.height.max(1) - 1).max(1) as f64;

            let screen_x = monitor.x as f64 + nx * mon_w;
            let screen_y = monitor.y as f64 + ny * mon_h;

            let abs_x = (((screen_x - vx) * 65535.0) / (vw - 1.0).max(1.0))
                .round()
                .clamp(0.0, 65535.0) as i32;
            let abs_y = (((screen_y - vy) * 65535.0) / (vh - 1.0).max(1.0))
                .round()
                .clamp(0.0, 65535.0) as i32;

            let mut mi = MOUSEINPUT {
                dx: abs_x,
                dy: abs_y,
                mouseData: 0,
                dwFlags: MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK | MOUSEEVENTF_MOVE,
                time: 0,
                dwExtraInfo: 0,
            };

            match msg.action {
                MouseAction::Move => {}
                MouseAction::LeftDown => mi.dwFlags |= MOUSEEVENTF_LEFTDOWN,
                MouseAction::LeftUp => mi.dwFlags |= MOUSEEVENTF_LEFTUP,
                MouseAction::RightDown => mi.dwFlags |= MOUSEEVENTF_RIGHTDOWN,
                MouseAction::RightUp => mi.dwFlags |= MOUSEEVENTF_RIGHTUP,
                MouseAction::MiddleDown => mi.dwFlags |= MOUSEEVENTF_MIDDLEDOWN,
                MouseAction::MiddleUp => mi.dwFlags |= MOUSEEVENTF_MIDDLEUP,
                MouseAction::X1Down => {
                    mi.dwFlags |= MOUSEEVENTF_XDOWN;
                    mi.mouseData = XBUTTON1 as u32;
                }
                MouseAction::X1Up => {
                    mi.dwFlags |= MOUSEEVENTF_XUP;
                    mi.mouseData = XBUTTON1 as u32;
                }
                MouseAction::X2Down => {
                    mi.dwFlags |= MOUSEEVENTF_XDOWN;
                    mi.mouseData = XBUTTON2 as u32;
                }
                MouseAction::X2Up => {
                    mi.dwFlags |= MOUSEEVENTF_XUP;
                    mi.mouseData = XBUTTON2 as u32;
                }
                MouseAction::WheelVertical => {
                    mi.dwFlags |= MOUSEEVENTF_WHEEL;
                    mi.mouseData = msg.wheel_delta as u32;
                }
                MouseAction::WheelHorizontal => {
                    mi.dwFlags |= MOUSEEVENTF_HWHEEL;
                    mi.mouseData = msg.wheel_delta as u32;
                }
            }

            let input = INPUT {
                r#type: INPUT_MOUSE,
                Anonymous: INPUT_0 { mi },
            };
            SendInput(&[input], std::mem::size_of::<INPUT>() as i32);
        }
    }

    /// Injects a keyboard event using hardware scan codes when provided (preferred for games/RDP/IME),
    /// falling back to virtual key codes when `scan_code == 0`.
    pub fn inject_key(msg: &KeyEventMsg) {
        unsafe {
            let mut flags = windows::Win32::UI::Input::KeyboardAndMouse::KEYBD_EVENT_FLAGS(0);
            if !msg.is_down {
                flags |= KEYEVENTF_KEYUP;
            }
            if msg.is_extended {
                flags |= KEYEVENTF_EXTENDEDKEY;
            }

            let ki = if msg.scan_code != 0 {
                flags |= KEYEVENTF_SCANCODE;
                KEYBDINPUT {
                    wVk: VIRTUAL_KEY(0),
                    wScan: msg.scan_code,
                    dwFlags: flags,
                    time: 0,
                    dwExtraInfo: 0,
                }
            } else {
                KEYBDINPUT {
                    wVk: VIRTUAL_KEY((msg.virtual_key & 0xFFFF) as u16),
                    wScan: 0,
                    dwFlags: flags,
                    time: 0,
                    dwExtraInfo: 0,
                }
            };

            let input = INPUT {
                r#type: INPUT_KEYBOARD,
                Anonymous: INPUT_0 { ki },
            };
            SendInput(&[input], std::mem::size_of::<INPUT>() as i32);
        }
    }

    pub fn inject_special_action(action: SpecialKeyAction) {
        match action {
            SpecialKeyAction::CtrlAltDel => unsafe {
                if let Ok(hmod) = LoadLibraryA(PCSTR(b"sas.dll\0".as_ptr())) {
                    if let Some(proc_fn) = GetProcAddress(hmod, PCSTR(b"SendSAS\0".as_ptr())) {
                        let send_sas: extern "system" fn(i32) = std::mem::transmute(proc_fn);
                        send_sas(0);
                    }
                }
            },
            SpecialKeyAction::TaskManager => {
                send_vk_combo(&[VK_CONTROL, VK_SHIFT, VK_ESCAPE]);
            }
            SpecialKeyAction::LockWorkstation => unsafe {
                let _ = LockWorkStation();
            },
            SpecialKeyAction::ShowDesktop => {
                send_vk_combo(&[VK_LWIN, VK_D]);
            }
            SpecialKeyAction::AltTab => {
                send_vk_combo(&[VK_MENU, VK_TAB]);
            }
        }
    }
}

fn send_vk_combo(keys: &[VIRTUAL_KEY]) {
    let mut inputs = Vec::with_capacity(keys.len() * 2);
    for &vk in keys {
        inputs.push(INPUT {
            r#type: INPUT_KEYBOARD,
            Anonymous: INPUT_0 {
                ki: KEYBDINPUT {
                    wVk: vk,
                    wScan: 0,
                    dwFlags: Default::default(),
                    time: 0,
                    dwExtraInfo: 0,
                },
            },
        });
    }
    for &vk in keys.iter().rev() {
        inputs.push(INPUT {
            r#type: INPUT_KEYBOARD,
            Anonymous: INPUT_0 {
                ki: KEYBDINPUT {
                    wVk: vk,
                    wScan: 0,
                    dwFlags: KEYEVENTF_KEYUP,
                    time: 0,
                    dwExtraInfo: 0,
                },
            },
        });
    }
    unsafe {
        SendInput(&inputs, std::mem::size_of::<INPUT>() as i32);
    }
}

/// Win32 UTF-16 clipboard reader/writer with change detection and echo suppression.
pub struct ClipboardBridge {
    last_seq: u32,
    last_set_text: String,
}

impl Default for ClipboardBridge {
    fn default() -> Self {
        Self::new()
    }
}

impl ClipboardBridge {
    pub fn new() -> Self {
        Self {
            last_seq: unsafe { GetClipboardSequenceNumber() },
            last_set_text: String::new(),
        }
    }

    pub fn poll_changed_text(&mut self) -> Option<String> {
        let seq = unsafe { GetClipboardSequenceNumber() };
        if seq == self.last_seq {
            return None;
        }
        // Only advance last_seq once OpenClipboard succeeds so a transient clipboard lock
        // never permanently drops a copy event; if the new clipboard holds non-text (e.g. an
        // image/file), clear last_set_text so pushing the previous text again is not skipped.
        match Self::try_get_text() {
            Ok(Some(text)) => {
                self.last_seq = seq;
                if text == self.last_set_text || text.is_empty() {
                    return None;
                }
                self.last_set_text = text.clone();
                Some(text)
            }
            Ok(None) => {
                self.last_seq = seq;
                self.last_set_text.clear();
                None
            }
            Err(()) => None,
        }
    }

    fn try_get_text() -> Result<Option<String>, ()> {
        unsafe {
            if OpenClipboard(None).is_err() {
                return Err(());
            }
            let result = (|| {
                let handle = GetClipboardData(CF_UNICODETEXT).ok()?;
                let hglob = HGLOBAL(handle.0);
                let ptr = GlobalLock(hglob) as *const u16;
                if ptr.is_null() {
                    return None;
                }
                let mut len = 0usize;
                while *ptr.add(len) != 0 && len < 512 * 1024 {
                    len += 1;
                }
                let slice = std::slice::from_raw_parts(ptr, len);
                let s = String::from_utf16_lossy(slice);
                let _ = GlobalUnlock(hglob);
                Some(s)
            })();
            let _ = CloseClipboard();
            Ok(result)
        }
    }

    pub fn get_text() -> Option<String> {
        Self::try_get_text().ok().flatten()
    }

    pub fn set_text(&mut self, text: &str) -> bool {
        if text == self.last_set_text {
            return true;
        }
        let ok = Self::write_text_raw(text);
        if ok {
            self.last_set_text = text.to_string();
            self.last_seq = unsafe { GetClipboardSequenceNumber() };
        }
        ok
    }

    pub fn write_text_raw(text: &str) -> bool {
        let wide: Vec<u16> = text.encode_utf16().chain(std::iter::once(0)).collect();
        let bytes = wide.len() * std::mem::size_of::<u16>();
        unsafe {
            if OpenClipboard(None).is_err() {
                return false;
            }
            let _ = EmptyClipboard();
            let ok = match GlobalAlloc(GMEM_MOVEABLE, bytes) {
                Ok(hglob) => {
                    let dst = GlobalLock(hglob) as *mut u16;
                    if !dst.is_null() {
                        std::ptr::copy_nonoverlapping(wide.as_ptr(), dst, wide.len());
                        let _ = GlobalUnlock(hglob);
                        SetClipboardData(CF_UNICODETEXT, Some(HANDLE(hglob.0))).is_ok()
                    } else {
                        false
                    }
                }
                Err(_) => false,
            };
            let _ = CloseClipboard();
            ok
        }
    }
}
