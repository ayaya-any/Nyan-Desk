//! Application-wide background services (Tokio runtime, AppSettings, HostServer, LanDiscovery, Rendezvous).

use gpui_kit::component::{Theme, ThemeMode};
use gpui_kit::{App, Global, Window, WindowAppearance};
use nyan_session::{
    AppSettings, ApprovalRequest, LanDiscovery, RemoteHostServer, RendezvousClient,
    ThemePreference,
};
use parking_lot::Mutex;
use std::sync::Arc;
use tokio::runtime::Runtime;
use tokio::sync::mpsc;

/// Global application services registered on GPUI `App`.
pub struct AppServices {
    pub runtime: Arc<Runtime>,
    pub settings: AppSettings,
    pub host_server: RemoteHostServer,
    pub lan_discovery: LanDiscovery,
    pub rendezvous: RendezvousClient,
    pub approval_rx: Arc<Mutex<Option<mpsc::UnboundedReceiver<ApprovalRequest>>>>,
}

impl Global for AppServices {}

impl AppServices {
    pub fn start_default() -> Self {
        Self::start_with_settings(AppSettings::load_default(), true)
    }

    /// Starts services with injected settings (used both by production app and headless UI tests).
    pub fn start_with_settings(settings: AppSettings, start_network_daemons: bool) -> Self {
        let runtime = Arc::new(
            tokio::runtime::Builder::new_multi_thread()
                .worker_threads(4)
                .enable_all()
                .thread_name("nyan-tokio")
                .build()
                .expect("failed to build tokio runtime"),
        );

        let _guard = runtime.enter();
        let (rdv_tx, rdv_rx) = mpsc::unbounded_channel();
        let (host_server, approval_rx) = if start_network_daemons {
            RemoteHostServer::start(settings.clone(), rdv_rx)
        } else {
            // In headless UI tests, disable host listening so tests don't bind ports
            settings.update(|d| {
                d.host_enabled = false;
                d.lan_discovery_enabled = false;
                d.service_enabled = false;
            });
            RemoteHostServer::start(settings.clone(), rdv_rx)
        };
        let lan_discovery = LanDiscovery::start(settings.clone());
        let rendezvous = RendezvousClient::start(settings.clone(), rdv_tx);

        Self {
            runtime,
            settings,
            host_server,
            lan_discovery,
            rendezvous,
            approval_rx: Arc::new(Mutex::new(Some(approval_rx))),
        }
    }

    pub fn take_approval_rx(&self) -> Option<mpsc::UnboundedReceiver<ApprovalRequest>> {
        self.approval_rx.lock().take()
    }

    pub fn shutdown(&self) {
        self.rendezvous.stop();
        self.lan_discovery.stop();
        self.host_server.stop();
    }
}

/// Applies the user's light/dark/system theme choice cleanly through `Theme::change`.
pub fn apply_theme_preference(
    pref: ThemePreference,
    window: Option<&mut Window>,
    cx: &mut App,
) {
    let mode = match pref {
        ThemePreference::Light => ThemeMode::Light,
        ThemePreference::Dark => ThemeMode::Dark,
        ThemePreference::System => match cx.window_appearance() {
            WindowAppearance::Dark | WindowAppearance::VibrantDark => ThemeMode::Dark,
            _ => ThemeMode::Light,
        },
    };
    Theme::change(mode, window, cx);
}

pub fn format_traffic_bytes(bytes: u64) -> String {
    if bytes < 1024 {
        format!("{bytes} B")
    } else if bytes < 1024 * 1024 {
        format!("{:.1} KB", bytes as f64 / 1024.0)
    } else if bytes < 1024 * 1024 * 1024 {
        format!("{:.1} MB", bytes as f64 / (1024.0 * 1024.0))
    } else {
        format!("{:.2} GB", bytes as f64 / (1024.0 * 1024.0 * 1024.0))
    }
}
