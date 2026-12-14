//! Windows screen capture engine: DXGI Desktop Duplication (CPU & Stage 3 GPU zero-copy)
//! with automatic GDI fallback.

pub mod dxgi;
pub mod gdi;
pub mod monitors;

pub use monitors::{enumerate_monitors, virtual_desktop_rect, VirtualDesktopRect};

use dxgi::DxgiCapturer;
use gdi::GdiCapturer;
use nyan_codec::{CapturedFrame, PixelRect};
use nyan_wire::MonitorInfo;
use windows::Win32::Graphics::Direct3D11::{ID3D11Device, ID3D11Texture2D};

#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub enum CaptureBackendMode {
    #[default]
    AutoDxgi,
    ForceGdi,
}

#[derive(Debug)]
pub enum CaptureOutcome {
    Frame(CapturedFrame),
    Unchanged,
    Lost(String),
}

/// GPU-resident BGRA desktop frame captured via DXGI without CPU staging readback.
#[derive(Clone)]
pub struct GpuCapturedFrame {
    pub texture: ID3D11Texture2D,
    pub width: u32,
    pub height: u32,
    pub monitor_index: i32,
    pub timestamp_ms: i64,
    pub dirty_rects: Vec<PixelRect>,
    pub full_dirty: bool,
}

pub enum GpuCaptureOutcome {
    Frame(GpuCapturedFrame),
    Unchanged,
    Lost(String),
}

enum ActiveCapturer {
    Dxgi(DxgiCapturer),
    Gdi(GdiCapturer),
}

pub struct ScreenCaptureManager {
    mode: CaptureBackendMode,
    monitors: Vec<MonitorInfo>,
    active_index: usize,
    capturer: Option<ActiveCapturer>,
    last_frame: Option<CapturedFrame>,
}

impl ScreenCaptureManager {
    pub fn new(mode: CaptureBackendMode) -> Self {
        let monitors = enumerate_monitors();
        Self {
            mode,
            monitors,
            active_index: 0,
            capturer: None,
            last_frame: None,
        }
    }

    pub fn monitors(&self) -> &[MonitorInfo] {
        &self.monitors
    }

    pub fn active_monitor_index(&self) -> i32 {
        self.monitors
            .get(self.active_index)
            .map(|m| m.index)
            .unwrap_or(0)
    }

    pub fn active_monitor(&self) -> MonitorInfo {
        self.monitors
            .get(self.active_index)
            .cloned()
            .unwrap_or_default()
    }

    pub fn active_backend_label(&self) -> &'static str {
        match self.capturer {
            Some(ActiveCapturer::Dxgi(_)) => "DXGI",
            Some(ActiveCapturer::Gdi(_)) => "GDI",
            None => "未初始化",
        }
    }

    /// Exposes the active DXGI D3D11 device so `nyan-win-media` can share it for zero-copy GPU encoding.
    pub fn d3d11_device(&self) -> Option<&ID3D11Device> {
        match self.capturer.as_ref() {
            Some(ActiveCapturer::Dxgi(dxgi)) => Some(dxgi.d3d11_device()),
            _ => None,
        }
    }

    pub fn is_dxgi_active(&self) -> bool {
        matches!(self.capturer, Some(ActiveCapturer::Dxgi(_)))
    }

    pub fn refresh_monitors(&mut self) {
        let prev_idx = self.active_index;
        self.monitors = enumerate_monitors();
        self.active_index = prev_idx.min(self.monitors.len().saturating_sub(1));
    }

    pub fn set_mode(&mut self, mode: CaptureBackendMode) {
        if self.mode != mode {
            self.mode = mode;
            self.capturer = None;
        }
    }

    pub fn select_monitor(&mut self, monitor_index: i32) -> bool {
        self.refresh_monitors();
        if let Some(pos) = self.monitors.iter().position(|m| m.index == monitor_index) {
            if pos != self.active_index || self.capturer.is_none() {
                self.active_index = pos;
                self.capturer = None;
                self.last_frame = None;
            }
            true
        } else {
            false
        }
    }

    pub fn last_frame(&self) -> Option<&CapturedFrame> {
        self.last_frame.as_ref()
    }

    pub fn ensure_initialized(&mut self) -> Result<(), String> {
        self.ensure_capturer()
    }

    fn ensure_capturer(&mut self) -> Result<(), String> {
        if self.capturer.is_some() {
            return Ok(());
        }
        let mon = self.active_monitor();
        if self.mode == CaptureBackendMode::AutoDxgi {
            match DxgiCapturer::open(&mon) {
                Ok(dxgi) => {
                    tracing::info!(
                        monitor = mon.index,
                        w = mon.width,
                        h = mon.height,
                        "DXGI Desktop Duplication initialized (GPU zero-copy ready)"
                    );
                    self.capturer = Some(ActiveCapturer::Dxgi(dxgi));
                    return Ok(());
                }
                Err(e) => {
                    tracing::warn!(error = %e, "DXGI capture unavailable, falling back to GDI");
                }
            }
        }
        let gdi = GdiCapturer::open(&mon)?;
        tracing::info!(
            monitor = mon.index,
            w = mon.width,
            h = mon.height,
            "GDI capturer initialized"
        );
        self.capturer = Some(ActiveCapturer::Gdi(gdi));
        Ok(())
    }

    /// Stage 3 Zero-Copy capture entrypoint: returns a GPU-resident `ID3D11Texture2D` when DXGI is active.
    /// Returns `Ok(None)` when unchanged, or `Err` if DXGI is not active (caller should fall back to `capture_frame`).
    pub fn capture_gpu_frame(
        &mut self,
        timeout_ms: u32,
        timestamp_ms: i64,
    ) -> Result<Option<GpuCapturedFrame>, String> {
        self.ensure_capturer()?;
        let outcome = match self.capturer.as_mut() {
            Some(ActiveCapturer::Dxgi(dxgi)) => dxgi.capture_gpu(timeout_ms, timestamp_ms),
            _ => return Err("GDI backend does not expose GPU texture".to_string()),
        };

        match outcome {
            GpuCaptureOutcome::Frame(frame) => Ok(Some(frame)),
            GpuCaptureOutcome::Unchanged => Ok(None),
            GpuCaptureOutcome::Lost(reason) => {
                tracing::warn!(%reason, "DXGI GPU surface lost, reinitializing");
                self.capturer = None;
                self.refresh_monitors();
                Err(reason)
            }
        }
    }

    /// Lazily reads back the latest GPU texture to CPU BGRA (for Stage 2 Hybrid 4:4:4 still-frame refresh).
    pub fn readback_last_gpu_frame(&mut self, timestamp_ms: i64) -> Option<CapturedFrame> {
        if let Some(ActiveCapturer::Dxgi(dxgi)) = self.capturer.as_mut() {
            if let Some(f) = dxgi.readback_last_gpu_frame(timestamp_ms) {
                self.last_frame = Some(f.clone());
                return Some(f);
            }
        }
        self.last_frame.clone()
    }

    /// Captures the next CPU BGRA frame. Returns `Ok(Some(frame))` on update, `Ok(None)` when unchanged.
    pub fn capture_frame(
        &mut self,
        timeout_ms: u32,
        timestamp_ms: i64,
    ) -> Result<Option<CapturedFrame>, String> {
        self.ensure_capturer()?;
        let outcome = match self.capturer.as_mut() {
            Some(ActiveCapturer::Dxgi(dxgi)) => dxgi.capture(timeout_ms, timestamp_ms),
            Some(ActiveCapturer::Gdi(gdi)) => gdi.capture(timestamp_ms),
            None => return Err("capturer missing".to_string()),
        };

        match outcome {
            CaptureOutcome::Frame(frame) => {
                self.last_frame = Some(frame.clone());
                Ok(Some(frame))
            }
            CaptureOutcome::Unchanged => Ok(None),
            CaptureOutcome::Lost(reason) => {
                tracing::warn!(%reason, "Capture surface lost, reinitializing");
                self.capturer = None;
                self.refresh_monitors();
                let mon = self.active_monitor();
                if let Ok(gdi) = GdiCapturer::open(&mon) {
                    self.capturer = Some(ActiveCapturer::Gdi(gdi));
                    if let Some(ActiveCapturer::Gdi(g)) = self.capturer.as_mut() {
                        if let CaptureOutcome::Frame(frame) = g.capture(timestamp_ms) {
                            self.last_frame = Some(frame.clone());
                            return Ok(Some(frame));
                        }
                    }
                }
                Ok(None)
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn enumerate_monitors_and_gdi_capture_produces_valid_bgra() {
        let mons = enumerate_monitors();
        assert!(!mons.is_empty());
        assert!(mons[0].width > 0 && mons[0].height > 0);

        let mut mgr = ScreenCaptureManager::new(CaptureBackendMode::ForceGdi);
        if let Ok(Some(frame)) = mgr.capture_frame(16, 1000) {
            assert_eq!(frame.width, mons[0].width as u32);
            assert_eq!(frame.height, mons[0].height as u32);
            assert_eq!(frame.bgra.len(), (frame.width * frame.height * 4) as usize);
        }
    }
}
