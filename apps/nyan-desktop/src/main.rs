#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

use gpui_kit::component::TitleBar;
use gpui_kit::{px, size, AppContext as _, Bounds, ClipboardItem, WindowBounds};
use nyan_desktop::tray::{AppTray, TrayAction};
use nyan_desktop::{apply_theme_preference, AppServices, MainWindow};
use nyan_session::{local_ipv4_addresses, HighResTimerGuard};
use std::time::Duration;
use tracing_subscriber::EnvFilter;

fn main() {
    tracing_subscriber::fmt()
        .with_env_filter(
            EnvFilter::try_from_default_env().unwrap_or_else(|_| EnvFilter::new("info")),
        )
        .init();

    // Request 1 ms Windows multimedia timer resolution so 120 FPS capture & 125 Hz GPUI polling are accurate
    let _timer_guard = HighResTimerGuard::new();

    let services = AppServices::start_default();
    let initial_snap = services.settings.snapshot();
    let initial_theme = initial_snap.theme;
    let initial_seed = initial_snap.theme_seed;
    let tray = AppTray::try_create();

    gpui_kit::application()
        .with_assets(gpui_kit::assets::AllAssets)
        .run(move |cx| {
            gpui_kit::init(cx);
            cx.set_global(services);
            apply_theme_preference(initial_theme, initial_seed, None, cx);

            let mut opts = TitleBar::window_options();
            opts.window_bounds = Some(WindowBounds::Windowed(Bounds::centered(
                None,
                size(px(1180.), px(760.)),
                cx,
            )));
            opts.window_min_size = Some(size(px(880.), px(620.)));

            gpui_kit::open_window(opts, cx, |window, cx| {
                cx.new(|cx| MainWindow::new(window, cx))
            })
            .detach();

            // Poll Windows system tray actions on a lightweight background timer
            if let Some(tray_icon) = tray {
                cx.spawn(async move |cx| loop {
                    cx.background_executor()
                        .timer(Duration::from_millis(200))
                        .await;
                    if let Some(action) = tray_icon.poll_menu_event() {
                        cx.update(|cx| match action {
                            TrayAction::ShowMainWindow => {
                                cx.activate(true);
                            }
                            TrayAction::CopyHostInfo => {
                                let svc = cx.global::<AppServices>();
                                let snap = svc.settings.snapshot();
                                let ip = local_ipv4_addresses()
                                    .into_iter()
                                    .next()
                                    .unwrap_or_else(|| "127.0.0.1".to_string());
                                let text = format!(
                                    "地址: {}:{}  密码: {}",
                                    ip,
                                    snap.listen_port,
                                    svc.settings.temp_password()
                                );
                                cx.write_to_clipboard(ClipboardItem::new_string(text));
                            }
                            TrayAction::Quit => {
                                cx.global::<AppServices>().shutdown();
                                cx.quit();
                            }
                        });
                    }
                })
                .detach();
            }
        });
}
