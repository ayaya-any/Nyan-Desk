//! GDI `BitBlt` fallback capturer with reusable top-down BGRA DIBSection and cursor drawing.

use crate::CaptureOutcome;
use nyan_codec::CapturedFrame;
use nyan_wire::MonitorInfo;
use std::ffi::c_void;
use windows::Win32::Graphics::Gdi::{
    BitBlt, CreateCompatibleDC, CreateDIBSection, DeleteDC, DeleteObject, GetDC, ReleaseDC,
    SelectObject, BITMAPINFO, BITMAPINFOHEADER, BI_RGB, CAPTUREBLT, DIB_RGB_COLORS, HBITMAP, HDC,
    HGDIOBJ, SRCCOPY,
};
use windows::Win32::UI::WindowsAndMessaging::{
    DrawIconEx, GetCursorInfo, GetIconInfo, CURSORINFO, CURSOR_SHOWING, DI_NORMAL, ICONINFO,
};

pub struct GdiCapturer {
    monitor: MonitorInfo,
    mem_dc: HDC,
    bitmap: HBITMAP,
    old_obj: HGDIOBJ,
    bits_ptr: *mut u8,
    width: u32,
    height: u32,
}

unsafe impl Send for GdiCapturer {}

impl GdiCapturer {
    pub fn open(monitor: &MonitorInfo) -> Result<Self, String> {
        unsafe {
            let screen_dc = GetDC(None);
            if screen_dc.is_invalid() {
                return Err("GetDC(NULL) failed".to_string());
            }
            let mem_dc = CreateCompatibleDC(Some(screen_dc));
            if mem_dc.is_invalid() {
                let _ = ReleaseDC(None, screen_dc);
                return Err("CreateCompatibleDC failed".to_string());
            }

            let width = monitor.width.max(1) as u32;
            let height = monitor.height.max(1) as u32;
            let mut bmi: BITMAPINFO = std::mem::zeroed();
            bmi.bmiHeader.biSize = std::mem::size_of::<BITMAPINFOHEADER>() as u32;
            bmi.bmiHeader.biWidth = width as i32;
            bmi.bmiHeader.biHeight = -(height as i32); // top-down BGRA
            bmi.bmiHeader.biPlanes = 1;
            bmi.bmiHeader.biBitCount = 32;
            bmi.bmiHeader.biCompression = BI_RGB.0;

            let mut bits: *mut c_void = std::ptr::null_mut();
            let bitmap = CreateDIBSection(
                Some(screen_dc),
                &bmi,
                DIB_RGB_COLORS,
                &mut bits,
                None,
                0,
            )
            .map_err(|e| {
                let _ = DeleteDC(mem_dc);
                let _ = ReleaseDC(None, screen_dc);
                format!("CreateDIBSection failed: {e}")
            })?;

            let _ = ReleaseDC(None, screen_dc);
            if bits.is_null() {
                let _ = DeleteObject(bitmap.into());
                let _ = DeleteDC(mem_dc);
                return Err("CreateDIBSection returned null bits".to_string());
            }

            let old_obj = SelectObject(mem_dc, bitmap.into());
            Ok(Self {
                monitor: monitor.clone(),
                mem_dc,
                bitmap,
                old_obj,
                bits_ptr: bits as *mut u8,
                width,
                height,
            })
        }
    }

    pub fn capture(&mut self, timestamp_ms: i64) -> CaptureOutcome {
        unsafe {
            let screen_dc = GetDC(None);
            if screen_dc.is_invalid() {
                return CaptureOutcome::Lost("GetDC failed".to_string());
            }
            let ok = BitBlt(
                self.mem_dc,
                0,
                0,
                self.width as i32,
                self.height as i32,
                Some(screen_dc),
                self.monitor.x,
                self.monitor.y,
                SRCCOPY | CAPTUREBLT,
            )
            .is_ok();
            let _ = ReleaseDC(None, screen_dc);
            if !ok {
                return CaptureOutcome::Lost("BitBlt failed".to_string());
            }

            // Composite cursor onto mem_dc if visible inside this monitor.
            let mut ci = CURSORINFO {
                cbSize: std::mem::size_of::<CURSORINFO>() as u32,
                ..Default::default()
            };
            if GetCursorInfo(&mut ci).is_ok() && (ci.flags.0 & CURSOR_SHOWING.0) != 0 {
                let mut hx = 0i32;
                let mut hy = 0i32;
                let mut ii = ICONINFO::default();
                if GetIconInfo(ci.hCursor.into(), &mut ii).is_ok() {
                    hx = ii.xHotspot as i32;
                    hy = ii.yHotspot as i32;
                    if !ii.hbmColor.is_invalid() {
                        let _ = DeleteObject(ii.hbmColor.into());
                    }
                    if !ii.hbmMask.is_invalid() {
                        let _ = DeleteObject(ii.hbmMask.into());
                    }
                }
                let cx = ci.ptScreenPos.x - self.monitor.x - hx;
                let cy = ci.ptScreenPos.y - self.monitor.y - hy;
                if cx >= -64
                    && cy >= -64
                    && cx < self.width as i32 + 64
                    && cy < self.height as i32 + 64
                {
                    let _ = DrawIconEx(
                        self.mem_dc,
                        cx,
                        cy,
                        ci.hCursor.into(),
                        0,
                        0,
                        0,
                        None,
                        DI_NORMAL,
                    );
                }
            }

            let byte_len = (self.width * self.height * 4) as usize;
            let mut bgra = vec![0u8; byte_len];
            std::ptr::copy_nonoverlapping(self.bits_ptr, bgra.as_mut_ptr(), byte_len);

            // Force opaque alpha channel so D3D11/GPUI DynamicTexture renders solidly.
            for px in bgra.chunks_exact_mut(4) {
                px[3] = 255;
            }

            CaptureOutcome::Frame(CapturedFrame {
                width: self.width,
                height: self.height,
                stride: self.width * 4,
                monitor_index: self.monitor.index,
                timestamp_ms,
                bgra,
                dirty_rects: Vec::new(),
                full_dirty: true,
            })
        }
    }
}

impl Drop for GdiCapturer {
    fn drop(&mut self) {
        unsafe {
            let _ = SelectObject(self.mem_dc, self.old_obj);
            let _ = DeleteObject(self.bitmap.into());
            let _ = DeleteDC(self.mem_dc);
        }
    }
}
