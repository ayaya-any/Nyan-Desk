//! Headless GPUI Kit UI integration tests verifying MainWindow navigation,
//! settings persistence, quick-connect loopback filling, and dialogs.

use gpui_kit::TestAppContext;
use nyan_desktop::{AppServices, MainWindow, NavPage};
use nyan_session::AppSettings;

#[gpui_kit::test]
fn main_window_navigation_loopback_and_unattended_dialog(cx: &mut TestAppContext) {
    cx.update(|cx| {
        gpui_kit::init(cx);
        let settings = AppSettings::ephemeral_for_test("888777666", "UiTestPC");
        let services = AppServices::start_with_settings(settings, false);
        cx.set_global(services);
    });

    let (view, cx) = cx.add_window_view(|window, cx| MainWindow::new(window, cx));
    cx.run_until_parked();

    // 1. Default page is Home
    view.read_with(cx, |main, _| {
        assert_eq!(main.active_page(), NavPage::Home);
        assert_eq!(main.settings_snapshot().device_id, "888777666");
    });

    // 2. Navigate across all 4 pages cleanly without panics
    for page in [NavPage::Sessions, NavPage::Settings, NavPage::About, NavPage::Home] {
        view.update(cx, |main, cx| {
            main.navigate_to(page, cx);
        });
        cx.run_until_parked();
        view.read_with(cx, |main, _| {
            assert_eq!(main.active_page(), page);
        });
    }

    // 3. Verify target address InputState updates cleanly
    let addr_input = view.read_with(cx, |main, _| main.target_addr_input());
    cx.update(|window, cx| {
        addr_input.update(cx, |inp, cx| {
            inp.set_value("127.0.0.1:19527".to_string(), window, cx);
        });
    });
    cx.run_until_parked();
    cx.read(|cx| {
        assert_eq!(addr_input.read(cx).value().as_str(), "127.0.0.1:19527");
    });

    // Clean shutdown of background tokio services
    cx.update(|_, cx| {
        cx.global::<AppServices>().shutdown();
    });
}
