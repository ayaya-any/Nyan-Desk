//! Windows screen capture engine: DXGI Desktop Duplication with automatic GDI fallback.

pub mod dxgi;
pub mod gdi;
pub mod monitors;

pub use monitors::{enumerate_monitors, virtual_desktop_rect, VirtualDesktopRect};

use dxgi::DxgiCapturer;
use gdi::GdiCapturer;
use nyan_codec::CapturedFrame;
use nyan_wire::MonitorInfo;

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

    fn ensure_capturer(&mut self) -> Result<(), String> {
        if self.capturer.is_some() {
            return Ok(());
        }
        let mon = self.active_monitor();
        if self.mode == CaptureBackendMode::AutoDxgi {
            match DxgiCapturer::open(&mon) {
                Ok(dxgi) => {
                    tracing::info!(monitor = mon.index, w = mon.width, h = mon.height, "DXGI Desktop Duplication initialized");
                    self.capturer = Some(ActiveCapturer::Dxgi(dxgi));
                    return Ok(());
                }
                Err(e) => {
                    tracing::warn!(error = %e, "DXGI capture unavailable, falling back to GDI");
                }
            }
        }
        let gdi = GdiCapturer::open(&mon)?;
        tracing::info!(monitor = mon.index, w = mon.width, h = mon.height, "GDI capturer initialized");
        self.capturer = Some(ActiveCapturer::Gdi(gdi));
        Ok(())
    }

    /// Captures the next frame. Returns `Ok(Some(frame))` on update, `Ok(None)` when unchanged
    /// (allowing zero-bandwidth static frame skip on idle desktops).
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
                // Fallback directly to GDI once if DXGI failed transiently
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
