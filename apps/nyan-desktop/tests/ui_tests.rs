//! Headless GPUI Kit UI integration tests verifying Material Design 3 theme/seed
//! synchronization, real pointer navigation & controls through `Root`, adaptive
//! sidebar rail collapse, quick-connect loopback filling, and dialog overlays.

use gpui_kit::component::ActiveTheme as _;
use gpui_kit::test::TestWindowExt as _;
use gpui_kit::{
    px, size, AppContext as _, Bounds, ElementId, TestAppContext, WindowBounds, WindowOptions,
};
use nyan_desktop::{apply_theme_preference, m3, AppServices, MainWindow, NavPage};
use nyan_session::{AppSettings, ThemePreference, ThemeSeed};

#[gpui_kit::test]
async fn main_window_m3_theme_navigation_controls_and_dialog(cx: &mut TestAppContext) {
    cx.update(|cx| {
        gpui_kit::init(cx);
        let settings = AppSettings::ephemeral_for_test("888777666", "UiTestPC");
        let services = AppServices::start_with_settings(settings, false);
        cx.set_global(services);
        apply_theme_preference(ThemePreference::Light, ThemeSeed::Ocean, None, cx);
    });

    let (handle, view) = cx
        .update(|cx| {
            gpui_kit::open_window(
                WindowOptions {
                    window_bounds: Some(WindowBounds::Windowed(Bounds::new(
                        Default::default(),
                        size(px(1180.), px(760.)),
                    ))),
                    ..Default::default()
                },
                cx,
                |window, cx| cx.new(|cx| MainWindow::new(window, cx)),
            )
        })
        .await
        .expect("open test window");

    // 1. Verify initial Home state, expanded M3 Navigation Drawer, and Ocean Light tokens
    cx.update_window(handle, |_, window, cx| {
        window.render_frame(cx);
        let main = view.read(cx);
        assert_eq!(main.active_page(), NavPage::Home);
        assert!(!main.is_sidebar_collapsed());
        assert_eq!(main.settings_snapshot().device_id, "888777666");
        assert_eq!(main.settings_snapshot().theme_seed, ThemeSeed::Ocean);

        let tokens = m3(cx);
        assert_eq!(tokens.seed, ThemeSeed::Ocean);
        assert!(!tokens.is_dark);
        assert_eq!(cx.theme().primary, tokens.primary);
        assert_eq!(cx.theme().sidebar, tokens.surface_container_low);
        assert_eq!(cx.theme().sidebar_accent, tokens.secondary_container);

        // 2. Click the real "回环测试" button on Home and verify input fills with loopback address
        window.click("home-loopback-btn", cx);
        let addr_input = view.read(cx).target_addr_input();
        assert_eq!(addr_input.read(cx).value().as_str(), "127.0.0.1:19527");

        // 3. Click real M3 Navigation Drawer items across all 4 pages
        for (nav_id, expected) in [
            ("nav-sessions", NavPage::Sessions),
            ("nav-settings", NavPage::Settings),
            ("nav-about", NavPage::About),
            ("nav-settings", NavPage::Settings),
        ] {
            let row_scope = ElementId::NamedChild(
                ElementId::Name(nav_id.into()).into(),
                "0-0".into(),
            );
            window.within(row_scope).click("sidebar-item", cx);
            assert_eq!(view.read(cx).active_page(), expected);
        }

        // 4. Click real Material You seed pills & Dark/Light segmented controls on Settings page
        for mode in [ThemePreference::Dark, ThemePreference::Light] {
            let expect_dark = mode == ThemePreference::Dark;
            window.click(("set-theme", mode as usize), cx);
            for seed in ThemeSeed::ALL {
                window.click(("set-seed", seed as usize), cx);
                let tokens = m3(cx);
                assert_eq!(tokens.seed, seed);
                assert_eq!(tokens.is_dark, expect_dark);
                assert_eq!(cx.theme().is_dark(), expect_dark);
                assert_eq!(cx.theme().primary, tokens.primary);
                assert_eq!(cx.theme().background, tokens.surface);
                assert_eq!(cx.theme().button_primary, tokens.primary);
                assert_eq!(cx.theme().button_secondary, tokens.secondary_container);
            }
        }

        // 5. Open the unattended password dialog via its real Settings button and dismiss via Cancel
        window.click("set-unatt-btn", cx);
        window.render_frame(cx);
        assert!(window.try_find("unatt-save-btn").is_some());
        window.click("unatt-cancel-btn", cx);
        window.render_frame(cx);
        assert!(window.try_find("unatt-save-btn").is_none());

        // 6. Cycle Material You seed via sidebar footer quick button while expanded
        let seed_before = view.read(cx).settings_snapshot().theme_seed;
        window.click("sidebar-seed-cycle", cx);
        assert_eq!(
            view.read(cx).settings_snapshot().theme_seed,
            seed_before.next()
        );

        // 7. Collapse and expand the M3 Navigation Drawer <-> Icon Rail via real toggle button
        window.click("collapse", cx);
        assert!(view.read(cx).is_sidebar_collapsed());
        // Theme quick toggle remains accessible in collapsed Icon Rail mode
        let was_dark = m3(cx).is_dark;
        window.click("sidebar-theme-toggle", cx);
        assert_eq!(m3(cx).is_dark, !was_dark);

        window.click("collapse", cx);
        assert!(!view.read(cx).is_sidebar_collapsed());
    })
    .unwrap();

    // Clean shutdown of background tokio services
    cx.update(|cx| {
        cx.global::<AppServices>().shutdown();
    });
}
