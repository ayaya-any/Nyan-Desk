use nyan_wire::MonitorInfo;
use windows::Win32::Foundation::{LPARAM, RECT};
use windows::Win32::Graphics::Gdi::{
    EnumDisplayMonitors, GetMonitorInfoW, HDC, HMONITOR, MONITORINFOEXW,
};
use windows::Win32::UI::HiDpi::{GetDpiForMonitor, MDT_EFFECTIVE_DPI};
use windows::Win32::UI::WindowsAndMessaging::{
    GetSystemMetrics, MONITORINFOF_PRIMARY, SM_CXSCREEN, SM_CXVIRTUALSCREEN, SM_CYSCREEN,
    SM_CYVIRTUALSCREEN, SM_XVIRTUALSCREEN, SM_YVIRTUALSCREEN,
};

#[derive(Debug, Clone, Copy)]
pub struct VirtualDesktopRect {
    pub x: i32,
    pub y: i32,
    pub width: i32,
    pub height: i32,
}

pub fn virtual_desktop_rect() -> VirtualDesktopRect {
    unsafe {
        let x = GetSystemMetrics(SM_XVIRTUALSCREEN);
        let y = GetSystemMetrics(SM_YVIRTUALSCREEN);
        let width = GetSystemMetrics(SM_CXVIRTUALSCREEN).max(GetSystemMetrics(SM_CXSCREEN)).max(1);
        let height = GetSystemMetrics(SM_CYVIRTUALSCREEN).max(GetSystemMetrics(SM_CYSCREEN)).max(1);
        VirtualDesktopRect {
            x,
            y,
            width,
            height,
        }
    }
}

unsafe extern "system" fn enum_monitor_cb(
    hmon: HMONITOR,
    _hdc: HDC,
    _rect: *mut RECT,
    lparam: LPARAM,
) -> windows::core::BOOL {
    let list = &mut *(lparam.0 as *mut Vec<MonitorInfo>);
    let mut info: MONITORINFOEXW = std::mem::zeroed();
    info.monitorInfo.cbSize = std::mem::size_of::<MONITORINFOEXW>() as u32;
    if GetMonitorInfoW(hmon, &mut info.monitorInfo as *mut _).as_bool() {
        let r = info.monitorInfo.rcMonitor;
        let mut dpi_x = 96u32;
        let mut dpi_y = 96u32;
        let dpi_scale = if GetDpiForMonitor(hmon, MDT_EFFECTIVE_DPI, &mut dpi_x, &mut dpi_y).is_ok()
            && dpi_x > 0
        {
            dpi_x as f32 / 96.0
        } else {
            1.0
        };

        let raw_name = &info.szDevice;
        let end = raw_name
            .iter()
            .position(|&c| c == 0)
            .unwrap_or(raw_name.len());
        let dev_name = String::from_utf16_lossy(&raw_name[..end]);
        let idx = list.len() as i32;
        let is_primary = (info.monitorInfo.dwFlags & MONITORINFOF_PRIMARY) != 0;
        let friendly = if dev_name.is_empty() {
            format!("显示器 {}", idx + 1)
        } else {
            format!("显示器 {} ({})", idx + 1, dev_name.trim_start_matches("\\\\.\\"))
        };
        list.push(MonitorInfo {
            index: idx,
            name: friendly,
            x: r.left,
            y: r.top,
            width: (r.right - r.left).max(1),
            height: (r.bottom - r.top).max(1),
            is_primary,
            dpi_scale,
        });
    }
    true.into()
}

pub fn enumerate_monitors() -> Vec<MonitorInfo> {
    let mut list: Vec<MonitorInfo> = Vec::new();
    unsafe {
        let ptr = &mut list as *mut Vec<MonitorInfo>;
        let _ = EnumDisplayMonitors(
            None,
            None,
            Some(enum_monitor_cb),
            LPARAM(ptr as isize),
        );
    }

    if list.is_empty() {
        let vd = virtual_desktop_rect();
        list.push(MonitorInfo {
            index: 0,
            name: "主显示器".to_string(),
            x: vd.x,
            y: vd.y,
            width: vd.width,
            height: vd.height,
            is_primary: true,
            dpi_scale: 1.0,
        });
    } else {
        // Put primary monitor first while re-indexing cleanly.
        list.sort_by_key(|m| (!m.is_primary, m.x, m.y));
        for (i, m) in list.iter_mut().enumerate() {
            m.index = i as i32;
        }
    }
    list
}
