//! High-level Nyan-Desk session engine: settings, LAN discovery, Rendezvous, Host & Client sessions.

pub mod client;
pub mod host;
pub mod lan;
pub mod rendezvous;
pub mod settings;

pub use client::*;
pub use host::*;
pub use lan::*;
pub use nyan_transport::NetworkQualityGrade;
pub use nyan_win_media::{probe_hardware_video_caps, HardwareVideoCaps};
pub use rendezvous::*;
pub use settings::*;

/// RAII guard that requests 1 ms multimedia timer resolution on Windows (`timeBeginPeriod(1)`),
/// preventing the default 15.6 ms system clock tick from capping capture/encode/UI loops below 120 FPS.
pub struct HighResTimerGuard {
    #[cfg(windows)]
    active: bool,
}

#[cfg(windows)]
#[link(name = "winmm")]
extern "system" {
    fn timeBeginPeriod(uPeriod: u32) -> u32;
    fn timeEndPeriod(uPeriod: u32) -> u32;
}

impl HighResTimerGuard {
    pub fn new() -> Self {
        #[cfg(windows)]
        {
            let ok = unsafe { timeBeginPeriod(1) == 0 };
            Self { active: ok }
        }
        #[cfg(not(windows))]
        {
            Self {}
        }
    }
}

impl Default for HighResTimerGuard {
    fn default() -> Self {
        Self::new()
    }
}

impl Drop for HighResTimerGuard {
    fn drop(&mut self) {
        #[cfg(windows)]
        if self.active {
            unsafe {
                timeEndPeriod(1);
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use nyan_wire::{QualityPreset, SessionConfigMsg, VideoCodecType};
    use std::time::Duration;
    use tokio::sync::mpsc;

    #[tokio::test(flavor = "multi_thread", worker_threads = 2)]
    async fn direct_tcp_host_client_loopback_handshake_and_video_stream() {
        let host_settings = AppSettings::ephemeral_for_test("111222333", "TestHost");
        host_settings.update(|d| {
            d.host_enabled = true;
            d.listen_port = 0; // Let OS pick ephemeral port
            d.require_approval = false;
            d.capture_backend = CapturePreference::ForceGdi;
            d.audio_enabled = false;
        });
        host_settings.set_temp_password_for_test("654321");

        let client_settings = AppSettings::ephemeral_for_test("444555666", "TestClient");
        let (_rdv_tx, rdv_rx) = mpsc::unbounded_channel();
        let (host, _approval_rx) = RemoteHostServer::start(host_settings.clone(), rdv_rx);

        // Wait until host TCP listener binds
        let mut port = 0u16;
        for _ in 0..40 {
            let st = host.status();
            if st.listening && st.listen_port > 0 {
                port = st.listen_port;
                break;
            }
            tokio::time::sleep(Duration::from_millis(25)).await;
        }
        assert!(port > 0, "Host TCP server failed to start listening");

        let cfg = SessionConfigMsg {
            preferred_codec: VideoCodecType::TileDelta,
            quality: QualityPreset::Smooth,
            target_fps: 15,
            audio_enabled: false,
            clipboard_enabled: false,
            ..Default::default()
        };

        let client = RemoteClientSession::connect(
            ConnectionTarget::DirectTcp {
                host: "127.0.0.1".to_string(),
                port,
            },
            "654321".to_string(),
            cfg,
            client_settings,
            None,
            None,
        );

        let mut connected = false;
        for _ in 0..80 {
            let tel = client.telemetry();
            if tel.state == ClientConnectionState::Connected {
                connected = true;
                if client.frame_seq() >= 1 {
                    break;
                }
            } else if let ClientConnectionState::Disconnected(err) = tel.state {
                panic!("client disconnected unexpectedly: {err}");
            }
            tokio::time::sleep(Duration::from_millis(50)).await;
        }

        assert!(connected, "client should authenticate and connect to loopback host");
        assert_ne!(
            client.telemetry().peer_encode_caps,
            0,
            "host should advertise hardware codec capabilities after AuthResult"
        );
        assert!(!host.active_sessions().is_empty());

        client.disconnect();
        tokio::time::sleep(Duration::from_millis(100)).await;
        host.stop();
    }
}
