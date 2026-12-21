//! Dedicated Remote Desktop Control Window powered by GPUI Fast `DynamicTexture`.
//!
//! Features:
//! - Zero-churn up to 120 FPS GPU rendering with partial dirty-rect uploads (`RemoteCanvasElement`).
//! - Normalized mouse move (up to 125 Hz at high FPS + coalesced by `PriorityFrameQueue`), clicks,
//!   vertical/horizontal scroll wheels, and hardware-scancode keyboard passthrough.
//! - Collapsible top floating control bar (peer & live telemetry badge, monitor switcher,
//!   fit/1:1 scale toggle, codec/quality/FPS dropdown menu, special keys menu, mute toggle,
//!   file transfer sheet, PNG screenshot capture, fullscreen toggle `F11`/`Ctrl+Alt+F`, disconnect).

use crate::file_transfer_view::FileTransferView;
use crate::key_map::keystroke_to_wire;
use crate::m3_theme::{brand_icon_64, m3, m3_elevated_card, m3_icon_badge, m3_status_pill, M3Tone};
use crate::remote_canvas::{RemoteCanvasElement, RemoteCanvasState};
use crate::runtime::AppServices;
use chrono::Local;
use gpui_kit::assets::IconName as LucideIcon;
use gpui_kit::base::StyledExt as _;
use gpui_kit::component::{
    button::{Button, ButtonVariants as _},
    h_flex,
    menu::DropdownMenu as _,
    notification::NotificationType,
    spinner::Spinner,
    v_flex, ActiveTheme as _, Icon, Sizable as _, TitleBar, WindowExt as _,
};
use gpui_kit::{
    actions, div, img, prelude::FluentBuilder as _, px, size, App, AppContext as _, Bounds,
    Context, Entity, FocusHandle, Focusable, InteractiveElement as _, IntoElement, KeyDownEvent,
    KeyUpEvent, Modifiers, ModifiersChangedEvent, MouseButton, MouseDownEvent, MouseMoveEvent,
    MouseUpEvent, ObjectFit, ParentElement as _, Render, ScrollDelta, ScrollEvent, SharedString,
    Styled as _, StyledImage as _, Task, Window, WindowBounds,
};
use nyan_session::{
    ClientConnectionState, ClientTelemetrySnapshot, ConnectionTarget, NetworkQualityGrade,
    RemoteClientSession,
};
use nyan_wire::{
    DynamicQualityMode, KeyEventMsg, MouseAction, MouseEventMsg, QualityPreset, SessionConfigMsg,
    SpecialKeyAction, VideoCodecType,
};
use parking_lot::Mutex;
use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use std::time::{Duration, Instant};

actions!(
    remote_session,
    [
        CodecAuto,
        CodecAv1,
        CodecHevc,
        CodecH264,
        CodecTileDelta,
        ToggleHybridStill,
        TogglePrefer444,
        ToggleUdpFec,
        DynamicQualityBalanced,
        DynamicQualityLatencyFirst,
        DynamicQualityOff,
        QualitySmooth,
        QualityBalanced,
        QualityHigh,
        QualityUltra,
        Fps15,
        Fps30,
        Fps60,
        Fps90,
        Fps120,
        ForceKeyframe,
        SendCtrlAltDel,
        SendTaskManager,
        SendLockWorkstation,
        SendShowDesktop,
        SendAltTab,
        SwitchMon0,
        SwitchMon1,
        SwitchMon2,
        SwitchMon3,
    ]
);

pub struct RemoteSessionWindow {
    session: RemoteClientSession,
    telemetry: ClientTelemetrySnapshot,
    canvas_state: Arc<Mutex<RemoteCanvasState>>,
    focus_handle: FocusHandle,
    fit_to_window: bool,
    toolbar_collapsed: bool,
    show_file_panel: bool,
    file_view: Entity<FileTransferView>,
    last_move_sent: Instant,
    last_norm_pos: (f64, f64),
    held_mouse_mask: u8,
    held_modifiers: Modifiers,
    last_capslock: Option<bool>,
    _poll_task: Task<()>,
}

impl RemoteSessionWindow {
    pub fn open(
        target: ConnectionTarget,
        password: String,
        initial_config: SessionConfigMsg,
        cx: &mut App,
    ) {
        let mut opts = TitleBar::window_options();
        opts.window_bounds = Some(WindowBounds::Windowed(Bounds::centered(
            None,
            size(px(1280.), px(780.)),
            cx,
        )));

        gpui_kit::open_window(opts, cx, move |window, cx| {
            cx.new(|cx| RemoteSessionWindow::new(target, password, initial_config, window, cx))
        })
        .detach();
    }

    pub fn new(
        target: ConnectionTarget,
        password: String,
        initial_config: SessionConfigMsg,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) -> Self {
        let services = cx.global::<AppServices>();
        let settings = services.settings.clone();
        let rendezvous = Some(services.rendezvous.clone());
        let rt = Arc::clone(&services.runtime);

        let dirty_flag = Arc::new(AtomicBool::new(true));
        let dirty_cb_flag = Arc::clone(&dirty_flag);
        let notify_cb: Arc<dyn Fn() + Send + Sync> = Arc::new(move || {
            dirty_cb_flag.store(true, Ordering::Release);
        });

        let session = {
            let _guard = rt.enter();
            RemoteClientSession::connect(
                target,
                password,
                initial_config,
                settings,
                rendezvous,
                Some(notify_cb),
            )
        };

        let telemetry = session.telemetry();
        let file_view = cx.new(|cx| FileTransferView::new(session.clone(), window, cx));
        let focus_handle = cx.focus_handle();
        focus_handle.focus(window, cx);

        // Drive smooth up-to-120 FPS frame & telemetry refreshes strictly outside `render()`
        let poll_session = session.clone();
        let poll_dirty = Arc::clone(&dirty_flag);
        let poll_file_view = file_view.clone();
        let poll_task = cx.spawn_in(window, async move |this, cx| {
            let mut last_seq = 0u64;
            loop {
                cx.background_executor()
                    .timer(Duration::from_millis(8))
                    .await;
                let cur_seq = poll_session.frame_seq();
                let was_dirty = poll_dirty.swap(false, Ordering::AcqRel);
                if cur_seq != last_seq || was_dirty {
                    last_seq = cur_seq;
                    let res = this.update_in(cx, |view, window, cx| {
                        view.telemetry = view.session.telemetry();
                        poll_file_view.update(cx, |fv, cx| {
                            fv.drain_session_events(window, cx);
                        });
                        cx.notify();
                    });
                    if res.is_err() {
                        break;
                    }
                }
            }
        });

        Self {
            session,
            telemetry,
            canvas_state: Arc::new(Mutex::new(RemoteCanvasState::default())),
            focus_handle,
            fit_to_window: true,
            toolbar_collapsed: false,
            show_file_panel: false,
            file_view,
            last_move_sent: Instant::now() - Duration::from_secs(1),
            last_norm_pos: (0.5, 0.5),
            held_mouse_mask: 0,
            held_modifiers: Modifiers::default(),
            last_capslock: None,
            _poll_task: poll_task,
        }
    }

    fn update_session_cfg<F: FnOnce(&mut SessionConfigMsg)>(&mut self, f: F, cx: &mut Context<Self>) {
        let mut cfg = self.telemetry.config;
        f(&mut cfg);
        self.telemetry.config = cfg;
        self.session.update_config(cfg);
        cx.notify();
    }

    fn update_session_caps(
        &mut self,
        auto_select: bool,
        hybrid_still: bool,
        prefer_444: bool,
        udp_fec: bool,
        dq_mode: DynamicQualityMode,
        cx: &mut Context<Self>,
    ) {
        self.telemetry.auto_select_codec = auto_select;
        self.telemetry.hybrid_still_enabled = hybrid_still;
        self.telemetry.prefer_hevc_444 = prefer_444;
        self.telemetry.udp_fec_enabled = udp_fec;
        self.telemetry.dynamic_quality_mode = dq_mode;
        self.session.update_capabilities(
            auto_select,
            hybrid_still,
            prefer_444,
            udp_fec,
            dq_mode,
        );
        cx.notify();
    }

    fn save_screenshot(&self, window: &mut Window, cx: &mut Context<Self>) {
        let maybe_frame = self.session.with_latest_frame(|f| {
            if f.width > 0 && f.height > 0 && f.bgra.len() >= (f.width * f.height * 4) as usize {
                Some((f.width, f.height, f.bgra.clone()))
            } else {
                None
            }
        });

        let Some((w, h, bgra)) = maybe_frame else {
            window.push_notification((NotificationType::Warning, "尚未收到可保存的远端画面"), cx);
            return;
        };

        // Convert BGRA -> RGBA for PNG output
        let mut rgba = vec![0u8; (w * h * 4) as usize];
        for (src, dst) in bgra.chunks_exact(4).zip(rgba.chunks_exact_mut(4)) {
            dst[0] = src[2];
            dst[1] = src[1];
            dst[2] = src[0];
            dst[3] = 255;
        }

        let dir = dirs::desktop_dir().unwrap_or_else(|| PathBuf::from("."));
        let stamp = Local::now().format("%Y%m%d_%H%M%S");
        let path = dir.join(format!("NyanDesk_Shot_{stamp}.png"));
        match image::save_buffer(&path, &rgba, w, h, image::ColorType::Rgba8) {
            Ok(()) => {
                window.push_notification(
                    (
                        NotificationType::Success,
                        SharedString::from(format!("已保存截图到 {}", path.display())),
                    ),
                    cx,
                );
            }
            Err(e) => {
                window.push_notification(
                    (
                        NotificationType::Error,
                        SharedString::from(format!("保存截图失败: {e}")),
                    ),
                    cx,
                );
            }
        }
    }

    fn handle_mouse_move(&mut self, ev: &MouseMoveEvent) {
        if self.telemetry.state != ClientConnectionState::Connected || self.show_file_panel {
            return;
        }
        // Scale pointer move rate up to ~125 Hz at 90/120 FPS (70 Hz otherwise to save narrow-link bandwidth)
        let min_move_interval = if self.telemetry.config.target_fps >= 90 {
            Duration::from_millis(8)
        } else {
            Duration::from_millis(14)
        };
        if self.last_move_sent.elapsed() < min_move_interval {
            return;
        }
        let Some((nx, ny)) = self.canvas_state.lock().window_pos_to_norm(ev.position) else {
            return;
        };
        self.last_move_sent = Instant::now();
        self.session.send_mouse(MouseEventMsg {
            action: MouseAction::Move,
            norm_x: nx,
            norm_y: ny,
            wheel_delta: 0,
        });
    }

    fn handle_mouse_button(
        &mut self,
        button: MouseButton,
        pos: gpui_kit::Point<gpui_kit::Pixels>,
        is_down: bool,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        if self.telemetry.state != ClientConnectionState::Connected || self.show_file_panel {
            return;
        }
        if is_down {
            self.focus_handle.focus(window, cx);
        }
        let btn_bit = match button {
            MouseButton::Left => 1u8 << 0,
            MouseButton::Right => 1u8 << 1,
            MouseButton::Middle => 1u8 << 2,
            MouseButton::Navigate(gpui_kit::NavigationDirection::Back) => 1u8 << 3,
            MouseButton::Navigate(gpui_kit::NavigationDirection::Forward) => 1u8 << 4,
        };
        let (nx, ny) = match self.canvas_state.lock().window_pos_to_norm(pos) {
            Some(p) => {
                self.last_norm_pos = p;
                p
            }
            None => {
                // Allow MouseUp outside the video canvas ONLY when releasing an already-held button
                if !is_down && (self.held_mouse_mask & btn_bit) != 0 {
                    self.last_norm_pos
                } else {
                    return;
                }
            }
        };
        if is_down {
            self.held_mouse_mask |= btn_bit;
        } else {
            self.held_mouse_mask &= !btn_bit;
        }
        let action = match (button, is_down) {
            (MouseButton::Left, true) => MouseAction::LeftDown,
            (MouseButton::Left, false) => MouseAction::LeftUp,
            (MouseButton::Right, true) => MouseAction::RightDown,
            (MouseButton::Right, false) => MouseAction::RightUp,
            (MouseButton::Middle, true) => MouseAction::MiddleDown,
            (MouseButton::Middle, false) => MouseAction::MiddleUp,
            (MouseButton::Navigate(gpui_kit::NavigationDirection::Back), true) => {
                MouseAction::X1Down
            }
            (MouseButton::Navigate(gpui_kit::NavigationDirection::Back), false) => {
                MouseAction::X1Up
            }
            (MouseButton::Navigate(gpui_kit::NavigationDirection::Forward), true) => {
                MouseAction::X2Down
            }
            (MouseButton::Navigate(gpui_kit::NavigationDirection::Forward), false) => {
                MouseAction::X2Up
            }
        };
        self.session.send_mouse(MouseEventMsg {
            action,
            norm_x: nx,
            norm_y: ny,
            wheel_delta: 0,
        });
    }

    fn handle_mouse_up_out(
        &mut self,
        button: MouseButton,
        pos: gpui_kit::Point<gpui_kit::Pixels>,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        let btn_bit = match button {
            MouseButton::Left => 1u8 << 0,
            MouseButton::Right => 1u8 << 1,
            MouseButton::Middle => 1u8 << 2,
            MouseButton::Navigate(gpui_kit::NavigationDirection::Back) => 1u8 << 3,
            MouseButton::Navigate(gpui_kit::NavigationDirection::Forward) => 1u8 << 4,
        };
        if (self.held_mouse_mask & btn_bit) != 0 {
            self.handle_mouse_button(button, pos, false, window, cx);
        }
    }

    fn handle_scroll(&mut self, ev: &ScrollEvent) {
        if self.telemetry.state != ClientConnectionState::Connected || self.show_file_panel {
            return;
        }
        let Some((nx, ny)) = self.canvas_state.lock().window_pos_to_norm(ev.position) else {
            return;
        };
        // gpui-fast-windows pre-multiplies WM_MOUSEWHEEL by system wheel_scroll_lines (default 3)
        // and negates WM_MOUSEHWHEEL (* wheel_scroll_chars, default 3). Undo both so Host's
        // SendInput(MOUSEEVENTF_WHEEL/HWHEEL) receives native 120-unit notches and correct sign.
        let (dx, dy) = match ev.delta {
            ScrollDelta::Lines(p) => {
                if ev.modifiers.shift && p.y.abs() < 0.01 && p.x.abs() > 0.01 {
                    // GPUI converted Shift+WM_MOUSEWHEEL into positive x; restore vertical wheel
                    // because Shift is already forwarded to Host via handle_modifiers_changed.
                    (0.0, p.x * (120.0 / 3.0))
                } else {
                    (-p.x * (120.0 / 3.0), p.y * (120.0 / 3.0))
                }
            }
            ScrollDelta::Pixels(p) => (-f32::from(p.x) * 3.0, f32::from(p.y) * 3.0),
        };
        if dy.abs() > 0.5 {
            self.session.send_mouse(MouseEventMsg {
                action: MouseAction::WheelVertical,
                norm_x: nx,
                norm_y: ny,
                wheel_delta: dy.round() as i32,
            });
        }
        if dx.abs() > 0.5 {
            self.session.send_mouse(MouseEventMsg {
                action: MouseAction::WheelHorizontal,
                norm_x: nx,
                norm_y: ny,
                wheel_delta: dx.round() as i32,
            });
        }
    }

    fn handle_modifiers_changed(
        &mut self,
        ev: &ModifiersChangedEvent,
        cx: &mut Context<Self>,
    ) {
        let prev = self.held_modifiers;
        let next = ev.modifiers;
        self.held_modifiers = next;

        let prev_caps = self.last_capslock;
        self.last_capslock = Some(ev.capslock.on);

        if self.telemetry.state != ClientConnectionState::Connected || self.show_file_panel {
            return;
        }

        let pairs: [(bool, bool, u32, u16, bool); 4] = [
            (prev.shift, next.shift, 0x10, 0x2A, false),
            (prev.control, next.control, 0x11, 0x1D, false),
            (prev.alt, next.alt, 0x12, 0x38, false),
            (prev.platform, next.platform, 0x5B, 0x5B, true),
        ];
        let mut emitted = false;
        for (was_down, is_down, vk, scan, ext) in pairs {
            if was_down != is_down {
                self.session.send_key(KeyEventMsg {
                    virtual_key: vk,
                    scan_code: scan,
                    is_down,
                    is_extended: ext,
                });
                emitted = true;
            }
        }
        if let Some(was_caps) = prev_caps {
            if was_caps != ev.capslock.on {
                self.session.send_key(KeyEventMsg {
                    virtual_key: 0x14,
                    scan_code: 0x3A,
                    is_down: true,
                    is_extended: false,
                });
                self.session.send_key(KeyEventMsg {
                    virtual_key: 0x14,
                    scan_code: 0x3A,
                    is_down: false,
                    is_extended: false,
                });
                emitted = true;
            }
        }
        if emitted {
            cx.stop_propagation();
        }
    }

    fn handle_key_event(
        &mut self,
        keystroke: &gpui_kit::Keystroke,
        is_down: bool,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        // Local hotkey: F11 or Ctrl+Alt+F toggles fullscreen
        if is_down
            && (keystroke.key.eq_ignore_ascii_case("f11")
                || (keystroke.modifiers.control
                    && keystroke.modifiers.alt
                    && keystroke.key.eq_ignore_ascii_case("f")))
        {
            window.toggle_fullscreen();
            return;
        }
        if self.telemetry.state != ClientConnectionState::Connected || self.show_file_panel {
            return;
        }
        if let Some(msg) = keystroke_to_wire(keystroke, is_down) {
            self.session.send_key(msg);
            cx.stop_propagation();
        }
    }

    fn render_control_bar(&self, cx: &mut Context<Self>) -> impl IntoElement {
        let t = m3(cx);
        let mono_font = cx.theme().mono_font_family.clone();
        let tel = &self.telemetry;
        let peer_title = if tel.peer_name.is_empty() {
            "远程桌面会话".to_string()
        } else {
            tel.peer_name.clone()
        };
        let transport_badge = if tel.udp_fec_active {
            if tel.fec_recovered_frames > 0 {
                format!("{}+FEC({}修)", tel.transport_label, tel.fec_recovered_frames)
            } else {
                format!("{}+FEC", tel.transport_label)
            }
        } else {
            tel.transport_label.clone()
        };
        let codec_badge = if tel.still_frame_active {
            format!("{}+4:4:4静帧", tel.active_codec.label())
        } else {
            tel.active_codec.label().to_string()
        };
        let scale_badge = if tel.dynamic_quality_mode != DynamicQualityMode::Off
            && tel.render_scale_pct < 98
        {
            format!(" · {}%", tel.render_scale_pct)
        } else {
            String::new()
        };
        let metrics_label = format!(
            "{} · {} · {:.0} FPS · {} ms · {:.2} Mbps · {}×{}{}",
            transport_badge,
            codec_badge,
            tel.fps,
            tel.rtt_ms,
            tel.recv_mbps,
            tel.frame_width,
            tel.frame_height,
            scale_badge,
        );
        let metrics_tone = match tel.network_grade {
            NetworkQualityGrade::Critical => M3Tone::Error,
            NetworkQualityGrade::Poor => M3Tone::Warning,
            _ => M3Tone::Neutral,
        };
        let (pill_bg, pill_fg, pill_dot) = t.tone_colors(metrics_tone);

        let cur_cfg = tel.config;
        let auto_codec = tel.auto_select_codec;
        let hybrid_still = tel.hybrid_still_enabled;
        let prefer_444 = tel.prefer_hevc_444;
        let udp_fec = tel.udp_fec_enabled;
        let dq_mode = tel.dynamic_quality_mode;
        let monitors = tel.monitors.clone();
        let active_mon = tel.active_monitor;
        let is_muted = tel.muted;
        let show_files = self.show_file_panel;

        h_flex()
            .w_full()
            .px_4()
            .py_2()
            .gap_3()
            .bg(t.surface_container_low)
            .border_b_1()
            .border_color(t.hairline)
            .justify_between()
            .items_center()
            .child(
                h_flex()
                    .gap_2p5()
                    .items_center()
                    .min_w_0()
                    .child(
                        h_flex()
                            .size_7()
                            .flex_shrink_0()
                            .items_center()
                            .justify_center()
                            .rounded(t.shape_sm)
                            .bg(t.primary_container)
                            .text_color(t.on_primary_container)
                            .child(Icon::new(LucideIcon::Monitor).xsmall()),
                    )
                    .child(div().text_sm().font_semibold().truncate().child(peer_title))
                    .child(
                        h_flex()
                            .flex_shrink_0()
                            .items_center()
                            .gap_1p5()
                            .px_2p5()
                            .py_1()
                            .rounded(t.shape_full)
                            .bg(pill_bg)
                            .text_color(pill_fg)
                            .text_xs()
                            .font_medium()
                            .font_family(mono_font)
                            .child(div().size_1p5().rounded(t.shape_full).bg(pill_dot))
                            .child(metrics_label),
                    ),
            )
            .child(
                h_flex()
                    .gap_1()
                    .items_center()
                    .flex_shrink_0()
                    // Monitor selector dropdown when host has multiple monitors
                    .when(monitors.len() > 1, |el| {
                        el.child(
                            Button::new("rs-monitor-btn")
                                .ghost()
                                .small()
                                .rounded(t.shape_full)
                                .icon(Icon::new(LucideIcon::Monitor))
                                .label(format!("屏幕 {}", active_mon + 1))
                                .dropdown_menu(move |mut menu, _, _| {
                                    for (i, m) in monitors.iter().enumerate().take(4) {
                                        let label = format!("{} ({}×{})", m.name, m.width, m.height);
                                        let checked = m.index == active_mon;
                                        let act: Box<dyn gpui_kit::Action> = match i {
                                            0 => Box::new(SwitchMon0),
                                            1 => Box::new(SwitchMon1),
                                            2 => Box::new(SwitchMon2),
                                            _ => Box::new(SwitchMon3),
                                        };
                                        menu = menu.menu_with_check(label, checked, act);
                                    }
                                    menu
                                }),
                        )
                    })
                    // Fit vs 1:1 scale toggle
                    .child(
                        Button::new("rs-scale-toggle")
                            .ghost()
                            .small()
                            .rounded(t.shape_full)
                            .label(if self.fit_to_window { "适应窗口" } else { "1:1 原尺寸" })
                            .on_click(cx.listener(|this, _, _, cx| {
                                this.fit_to_window = !this.fit_to_window;
                                cx.notify();
                            })),
                    )
                    // Video quality / codec / FPS menu
                    .child(
                        Button::new("rs-quality-menu")
                            .ghost()
                            .small()
                            .rounded(t.shape_full)
                            .icon(Icon::new(LucideIcon::SlidersHorizontal))
                            .label("画质与编码")
                            .dropdown_menu(move |menu, _, _| {
                                menu.label("视频编码")
                                    .menu_with_check(
                                        "自动最优 (≤60帧 AV1 / 高刷 H.265)",
                                        auto_codec,
                                        Box::new(CodecAuto),
                                    )
                                    .menu_with_check(
                                        "AV1 硬件编码",
                                        !auto_codec && cur_cfg.preferred_codec == VideoCodecType::Av1,
                                        Box::new(CodecAv1),
                                    )
                                    .menu_with_check(
                                        "H.265 (HEVC) 硬件编码",
                                        !auto_codec && cur_cfg.preferred_codec == VideoCodecType::Hevc,
                                        Box::new(CodecHevc),
                                    )
                                    .menu_with_check(
                                        "H.264 硬件低延迟流",
                                        !auto_codec && cur_cfg.preferred_codec == VideoCodecType::H264,
                                        Box::new(CodecH264),
                                    )
                                    .menu_with_check(
                                        "Tile-Delta 清晰模式",
                                        !auto_codec
                                            && cur_cfg.preferred_codec == VideoCodecType::TileDelta,
                                        Box::new(CodecTileDelta),
                                    )
                                    .separator()
                                    .label("画质增强与传输")
                                    .menu_with_check(
                                        "静止画面 4:4:4 清晰补帧 (Hybrid)",
                                        hybrid_still,
                                        Box::new(ToggleHybridStill),
                                    )
                                    .menu_with_check(
                                        "优先 H.265 4:4:4 色度",
                                        prefer_444,
                                        Box::new(TogglePrefer444),
                                    )
                                    .menu_with_check(
                                        "P2P UDP 零阻塞 + RS-FEC",
                                        udp_fec,
                                        Box::new(ToggleUdpFec),
                                    )
                                    .separator()
                                    .label("动态画质调节（弱网保延时/帧率）")
                                    .menu_with_check(
                                        "均衡自适应 (推荐)",
                                        dq_mode == DynamicQualityMode::Balanced,
                                        Box::new(DynamicQualityBalanced),
                                    )
                                    .menu_with_check(
                                        "低延时优先 (弱网迅速降质保帧率)",
                                        dq_mode == DynamicQualityMode::LatencyFirst,
                                        Box::new(DynamicQualityLatencyFirst),
                                    )
                                    .menu_with_check(
                                        "关闭 (锁定原画与原生分辨率)",
                                        dq_mode == DynamicQualityMode::Off,
                                        Box::new(DynamicQualityOff),
                                    )
                                    .separator()
                                    .label("画质档位")
                                    .menu_with_check(
                                        "流畅（低带宽优先）",
                                        cur_cfg.quality == QualityPreset::Smooth,
                                        Box::new(QualitySmooth),
                                    )
                                    .menu_with_check(
                                        "均衡",
                                        cur_cfg.quality == QualityPreset::Balanced,
                                        Box::new(QualityBalanced),
                                    )
                                    .menu_with_check(
                                        "高清",
                                        cur_cfg.quality == QualityPreset::High,
                                        Box::new(QualityHigh),
                                    )
                                    .menu_with_check(
                                        "原画",
                                        cur_cfg.quality == QualityPreset::Ultra,
                                        Box::new(QualityUltra),
                                    )
                                    .separator()
                                    .label("目标帧率")
                                    .menu_with_check("15 FPS", cur_cfg.target_fps <= 18, Box::new(Fps15))
                                    .menu_with_check(
                                        "30 FPS",
                                        cur_cfg.target_fps > 18 && cur_cfg.target_fps <= 45,
                                        Box::new(Fps30),
                                    )
                                    .menu_with_check(
                                        "60 FPS",
                                        cur_cfg.target_fps > 45 && cur_cfg.target_fps <= 75,
                                        Box::new(Fps60),
                                    )
                                    .menu_with_check(
                                        "90 FPS",
                                        cur_cfg.target_fps > 75 && cur_cfg.target_fps <= 105,
                                        Box::new(Fps90),
                                    )
                                    .menu_with_check("120 FPS", cur_cfg.target_fps > 105, Box::new(Fps120))
                                    .separator()
                                    .menu("强制刷新关键帧", Box::new(ForceKeyframe))
                            }),
                    )
                    // Special keys menu
                    .child(
                        Button::new("rs-keys-menu")
                            .ghost()
                            .small()
                            .rounded(t.shape_full)
                            .icon(Icon::new(LucideIcon::Keyboard))
                            .label("组合键")
                            .dropdown_menu(|menu, _, _| {
                                menu.menu("发送 Ctrl + Alt + Del", Box::new(SendCtrlAltDel))
                                    .menu("打开任务管理器 (Ctrl+Shift+Esc)", Box::new(SendTaskManager))
                                    .menu("锁定远端计算机", Box::new(SendLockWorkstation))
                                    .menu("显示桌面 (Win+D)", Box::new(SendShowDesktop))
                                    .menu("切换窗口 (Alt+Tab)", Box::new(SendAltTab))
                            }),
                    )
                    // File transfer panel toggle (shows tonal active fill when open)
                    .child(
                        Button::new("rs-file-btn")
                            .small()
                            .rounded(t.shape_full)
                            .toggled(show_files)
                            .when(show_files, |b| b.secondary())
                            .when(!show_files, |b| b.ghost())
                            .icon(Icon::new(LucideIcon::FolderOpen))
                            .label("文件")
                            .on_click(cx.listener(|this, _, _, cx| {
                                this.show_file_panel = !this.show_file_panel;
                                cx.notify();
                            })),
                    )
                    // Mute toggle
                    .child(
                        Button::new("rs-mute-btn")
                            .small()
                            .rounded(t.shape_full)
                            .toggled(is_muted)
                            .when(is_muted, |b| b.secondary())
                            .when(!is_muted, |b| b.ghost())
                            .accessibility_label(if is_muted { "取消静音" } else { "静音远端音频" })
                            .icon(Icon::new(if is_muted {
                                LucideIcon::VolumeX
                            } else {
                                LucideIcon::Volume2
                            }))
                            .tooltip(if is_muted { "取消静音" } else { "静音远端音频" })
                            .on_click(cx.listener(move |this, _, _, _| {
                                this.session.set_muted(!is_muted);
                            })),
                    )
                    // Screenshot button
                    .child(
                        Button::new("rs-shot-btn")
                            .ghost()
                            .small()
                            .rounded(t.shape_full)
                            .accessibility_label("保存画面截图")
                            .icon(Icon::new(LucideIcon::Camera))
                            .tooltip("保存当前画面 PNG 截图到桌面")
                            .on_click(cx.listener(|this, _, window, cx| {
                                this.save_screenshot(window, cx);
                            })),
                    )
                    // Fullscreen toggle
                    .child(
                        Button::new("rs-fullscreen-btn")
                            .ghost()
                            .small()
                            .rounded(t.shape_full)
                            .accessibility_label("切换全屏")
                            .icon(Icon::new(LucideIcon::Maximize2))
                            .tooltip("全屏切换 (F11 / Ctrl+Alt+F)")
                            .on_click(|_, window, _| {
                                window.toggle_fullscreen();
                            }),
                    )
                    // Collapse toolbar button
                    .child(
                        Button::new("rs-collapse-bar")
                            .ghost()
                            .small()
                            .rounded(t.shape_full)
                            .accessibility_label("收起控制栏")
                            .icon(Icon::new(LucideIcon::PinOff))
                            .tooltip("收起控制栏")
                            .on_click(cx.listener(|this, _, _, cx| {
                                this.toolbar_collapsed = true;
                                cx.notify();
                            })),
                    )
                    // Disconnect
                    .child(
                        Button::new("rs-disconnect-btn")
                            .danger()
                            .small()
                            .rounded(t.shape_full)
                            .icon(Icon::new(LucideIcon::Power))
                            .label("断开")
                            .on_click(cx.listener(|this, _, window, _| {
                                this.session.disconnect();
                                window.remove_window();
                            })),
                    ),
            )
    }
}

impl Focusable for RemoteSessionWindow {
    fn focus_handle(&self, _: &App) -> FocusHandle {
        self.focus_handle.clone()
    }
}

impl Drop for RemoteSessionWindow {
    fn drop(&mut self) {
        self.session.disconnect();
        self.canvas_state.lock().release_texture();
    }
}

impl Render for RemoteSessionWindow {
    fn render(&mut self, _window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        let is_connected = self.telemetry.state == ClientConnectionState::Connected;
        let peer_label = if self.telemetry.peer_name.is_empty() {
            "Nyan-Desk 远程会话".to_string()
        } else {
            format!("Nyan-Desk · {}", self.telemetry.peer_name)
        };

        v_flex()
            .id("remote-session-root")
            .size_full()
            .bg(cx.theme().background)
            .text_color(cx.theme().foreground)
            .track_focus(&self.focus_handle)
            .on_action(cx.listener(|this, _: &CodecAuto, _, cx| {
                let t = &this.telemetry;
                this.update_session_caps(
                    true,
                    t.hybrid_still_enabled,
                    t.prefer_hevc_444,
                    t.udp_fec_enabled,
                    t.dynamic_quality_mode,
                    cx,
                );
            }))
            .on_action(cx.listener(|this, _: &CodecAv1, _, cx| {
                let t = &this.telemetry;
                this.update_session_caps(
                    false,
                    t.hybrid_still_enabled,
                    t.prefer_hevc_444,
                    t.udp_fec_enabled,
                    t.dynamic_quality_mode,
                    cx,
                );
                this.update_session_cfg(|c| c.preferred_codec = VideoCodecType::Av1, cx);
            }))
            .on_action(cx.listener(|this, _: &CodecHevc, _, cx| {
                let t = &this.telemetry;
                this.update_session_caps(
                    false,
                    t.hybrid_still_enabled,
                    t.prefer_hevc_444,
                    t.udp_fec_enabled,
                    t.dynamic_quality_mode,
                    cx,
                );
                this.update_session_cfg(|c| c.preferred_codec = VideoCodecType::Hevc, cx);
            }))
            .on_action(cx.listener(|this, _: &CodecH264, _, cx| {
                let t = &this.telemetry;
                this.update_session_caps(
                    false,
                    t.hybrid_still_enabled,
                    t.prefer_hevc_444,
                    t.udp_fec_enabled,
                    t.dynamic_quality_mode,
                    cx,
                );
                this.update_session_cfg(|c| c.preferred_codec = VideoCodecType::H264, cx);
            }))
            .on_action(cx.listener(|this, _: &CodecTileDelta, _, cx| {
                let t = &this.telemetry;
                this.update_session_caps(
                    false,
                    t.hybrid_still_enabled,
                    t.prefer_hevc_444,
                    t.udp_fec_enabled,
                    t.dynamic_quality_mode,
                    cx,
                );
                this.update_session_cfg(|c| c.preferred_codec = VideoCodecType::TileDelta, cx);
            }))
            .on_action(cx.listener(|this, _: &ToggleHybridStill, _, cx| {
                let t = &this.telemetry;
                this.update_session_caps(
                    t.auto_select_codec,
                    !t.hybrid_still_enabled,
                    t.prefer_hevc_444,
                    t.udp_fec_enabled,
                    t.dynamic_quality_mode,
                    cx,
                );
            }))
            .on_action(cx.listener(|this, _: &TogglePrefer444, _, cx| {
                let t = &this.telemetry;
                this.update_session_caps(
                    t.auto_select_codec,
                    t.hybrid_still_enabled,
                    !t.prefer_hevc_444,
                    t.udp_fec_enabled,
                    t.dynamic_quality_mode,
                    cx,
                );
            }))
            .on_action(cx.listener(|this, _: &ToggleUdpFec, _, cx| {
                let t = &this.telemetry;
                this.update_session_caps(
                    t.auto_select_codec,
                    t.hybrid_still_enabled,
                    t.prefer_hevc_444,
                    !t.udp_fec_enabled,
                    t.dynamic_quality_mode,
                    cx,
                );
            }))
            .on_action(cx.listener(|this, _: &DynamicQualityBalanced, _, cx| {
                let t = &this.telemetry;
                this.update_session_caps(
                    t.auto_select_codec,
                    t.hybrid_still_enabled,
                    t.prefer_hevc_444,
                    t.udp_fec_enabled,
                    DynamicQualityMode::Balanced,
                    cx,
                );
            }))
            .on_action(cx.listener(|this, _: &DynamicQualityLatencyFirst, _, cx| {
                let t = &this.telemetry;
                this.update_session_caps(
                    t.auto_select_codec,
                    t.hybrid_still_enabled,
                    t.prefer_hevc_444,
                    t.udp_fec_enabled,
                    DynamicQualityMode::LatencyFirst,
                    cx,
                );
            }))
            .on_action(cx.listener(|this, _: &DynamicQualityOff, _, cx| {
                let t = &this.telemetry;
                this.update_session_caps(
                    t.auto_select_codec,
                    t.hybrid_still_enabled,
                    t.prefer_hevc_444,
                    t.udp_fec_enabled,
                    DynamicQualityMode::Off,
                    cx,
                );
            }))
            .on_action(cx.listener(|this, _: &QualitySmooth, _, cx| {
                this.update_session_cfg(|c| c.quality = QualityPreset::Smooth, cx);
            }))
            .on_action(cx.listener(|this, _: &QualityBalanced, _, cx| {
                this.update_session_cfg(|c| c.quality = QualityPreset::Balanced, cx);
            }))
            .on_action(cx.listener(|this, _: &QualityHigh, _, cx| {
                this.update_session_cfg(|c| c.quality = QualityPreset::High, cx);
            }))
            .on_action(cx.listener(|this, _: &QualityUltra, _, cx| {
                this.update_session_cfg(|c| c.quality = QualityPreset::Ultra, cx);
            }))
            .on_action(cx.listener(|this, _: &Fps15, _, cx| {
                this.update_session_cfg(|c| c.target_fps = 15, cx);
            }))
            .on_action(cx.listener(|this, _: &Fps30, _, cx| {
                this.update_session_cfg(|c| c.target_fps = 30, cx);
            }))
            .on_action(cx.listener(|this, _: &Fps60, _, cx| {
                this.update_session_cfg(|c| c.target_fps = 60, cx);
            }))
            .on_action(cx.listener(|this, _: &Fps90, _, cx| {
                this.update_session_cfg(|c| c.target_fps = 90, cx);
            }))
            .on_action(cx.listener(|this, _: &Fps120, _, cx| {
                this.update_session_cfg(|c| c.target_fps = 120, cx);
            }))
            .on_action(cx.listener(|this, _: &ForceKeyframe, _, _| {
                this.session.request_keyframe();
            }))
            .on_action(cx.listener(|this, _: &SendCtrlAltDel, _, _| {
                this.session.send_special_action(SpecialKeyAction::CtrlAltDel);
            }))
            .on_action(cx.listener(|this, _: &SendTaskManager, _, _| {
                this.session.send_special_action(SpecialKeyAction::TaskManager);
            }))
            .on_action(cx.listener(|this, _: &SendLockWorkstation, _, _| {
                this.session.send_special_action(SpecialKeyAction::LockWorkstation);
            }))
            .on_action(cx.listener(|this, _: &SendShowDesktop, _, _| {
                this.session.send_special_action(SpecialKeyAction::ShowDesktop);
            }))
            .on_action(cx.listener(|this, _: &SendAltTab, _, _| {
                this.session.send_special_action(SpecialKeyAction::AltTab);
            }))
            .on_action(cx.listener(|this, _: &SwitchMon0, _, _| {
                this.session.switch_monitor(0);
            }))
            .on_action(cx.listener(|this, _: &SwitchMon1, _, _| {
                this.session.switch_monitor(1);
            }))
            .on_action(cx.listener(|this, _: &SwitchMon2, _, _| {
                this.session.switch_monitor(2);
            }))
            .on_action(cx.listener(|this, _: &SwitchMon3, _, _| {
                this.session.switch_monitor(3);
            }))
            .on_key_down(cx.listener(|this, ev: &KeyDownEvent, window, cx| {
                this.handle_key_event(&ev.keystroke, true, window, cx);
            }))
            .on_key_up(cx.listener(|this, ev: &KeyUpEvent, window, cx| {
                this.handle_key_event(&ev.keystroke, false, window, cx);
            }))
            .on_modifiers_changed(cx.listener(|this, ev: &ModifiersChangedEvent, _, cx| {
                this.handle_modifiers_changed(ev, cx);
            }))
            // Custom M3 Window TitleBar
            .child({
                let t = m3(cx);
                TitleBar::new().child(
                    h_flex()
                        .gap_2()
                        .items_center()
                        .child(
                            img(brand_icon_64())
                                .size_4()
                                .object_fit(ObjectFit::Contain),
                        )
                        .child(div().text_xs().font_semibold().child(peer_label))
                        .when(self.show_file_panel, |el| {
                            el.child(m3_status_pill("文件传输", M3Tone::Primary, false, &t))
                        }),
                )
            })
            // Collapsible M3 control bar
            .when(!self.toolbar_collapsed, |el| {
                el.child(self.render_control_bar(cx))
            })
            .when(self.toolbar_collapsed, |el| {
                let t = m3(cx);
                el.child(
                    h_flex()
                        .w_full()
                        .justify_center()
                        .py_1()
                        .bg(t.surface_container_low)
                        .border_b_1()
                        .border_color(t.hairline)
                        .child(
                            Button::new("rs-expand-bar")
                                .secondary()
                                .xsmall()
                                .rounded(t.shape_full)
                                .icon(Icon::new(LucideIcon::Pin))
                                .label("展开远程控制栏")
                                .on_click(cx.listener(|this, _, _, cx| {
                                    this.toolbar_collapsed = false;
                                    cx.notify();
                                })),
                        ),
                )
            })
            // Main Viewport: GPU DynamicTexture Video Surface OR File Transfer Overlay OR M3 Status Card
            .child(
                div()
                    .relative()
                    .flex_1()
                    .min_h_0()
                    .w_full()
                    .bg(m3(cx).surface_dim)
                    .on_mouse_move(cx.listener(|this, ev: &MouseMoveEvent, _, _| {
                        this.handle_mouse_move(ev);
                    }))
                    .on_mouse_down(
                        MouseButton::Left,
                        cx.listener(|this, ev: &MouseDownEvent, window, cx| {
                            this.handle_mouse_button(MouseButton::Left, ev.position, true, window, cx);
                        }),
                    )
                    .on_mouse_up(
                        MouseButton::Left,
                        cx.listener(|this, ev: &MouseUpEvent, window, cx| {
                            this.handle_mouse_button(MouseButton::Left, ev.position, false, window, cx);
                        }),
                    )
                    .on_mouse_up_out(
                        MouseButton::Left,
                        cx.listener(|this, ev: &MouseUpEvent, window, cx| {
                            this.handle_mouse_up_out(MouseButton::Left, ev.position, window, cx);
                        }),
                    )
                    .on_mouse_down(
                        MouseButton::Right,
                        cx.listener(|this, ev: &MouseDownEvent, window, cx| {
                            this.handle_mouse_button(MouseButton::Right, ev.position, true, window, cx);
                        }),
                    )
                    .on_mouse_up(
                        MouseButton::Right,
                        cx.listener(|this, ev: &MouseUpEvent, window, cx| {
                            this.handle_mouse_button(MouseButton::Right, ev.position, false, window, cx);
                        }),
                    )
                    .on_mouse_up_out(
                        MouseButton::Right,
                        cx.listener(|this, ev: &MouseUpEvent, window, cx| {
                            this.handle_mouse_up_out(MouseButton::Right, ev.position, window, cx);
                        }),
                    )
                    .on_mouse_down(
                        MouseButton::Middle,
                        cx.listener(|this, ev: &MouseDownEvent, window, cx| {
                            this.handle_mouse_button(MouseButton::Middle, ev.position, true, window, cx);
                        }),
                    )
                    .on_mouse_up(
                        MouseButton::Middle,
                        cx.listener(|this, ev: &MouseUpEvent, window, cx| {
                            this.handle_mouse_button(MouseButton::Middle, ev.position, false, window, cx);
                        }),
                    )
                    .on_mouse_up_out(
                        MouseButton::Middle,
                        cx.listener(|this, ev: &MouseUpEvent, window, cx| {
                            this.handle_mouse_up_out(MouseButton::Middle, ev.position, window, cx);
                        }),
                    )
                    .on_mouse_down(
                        MouseButton::Navigate(gpui_kit::NavigationDirection::Back),
                        cx.listener(|this, ev: &MouseDownEvent, window, cx| {
                            this.handle_mouse_button(
                                MouseButton::Navigate(gpui_kit::NavigationDirection::Back),
                                ev.position,
                                true,
                                window,
                                cx,
                            );
                        }),
                    )
                    .on_mouse_up(
                        MouseButton::Navigate(gpui_kit::NavigationDirection::Back),
                        cx.listener(|this, ev: &MouseUpEvent, window, cx| {
                            this.handle_mouse_button(
                                MouseButton::Navigate(gpui_kit::NavigationDirection::Back),
                                ev.position,
                                false,
                                window,
                                cx,
                            );
                        }),
                    )
                    .on_mouse_up_out(
                        MouseButton::Navigate(gpui_kit::NavigationDirection::Back),
                        cx.listener(|this, ev: &MouseUpEvent, window, cx| {
                            this.handle_mouse_up_out(
                                MouseButton::Navigate(gpui_kit::NavigationDirection::Back),
                                ev.position,
                                window,
                                cx,
                            );
                        }),
                    )
                    .on_mouse_down(
                        MouseButton::Navigate(gpui_kit::NavigationDirection::Forward),
                        cx.listener(|this, ev: &MouseDownEvent, window, cx| {
                            this.handle_mouse_button(
                                MouseButton::Navigate(gpui_kit::NavigationDirection::Forward),
                                ev.position,
                                true,
                                window,
                                cx,
                            );
                        }),
                    )
                    .on_mouse_up(
                        MouseButton::Navigate(gpui_kit::NavigationDirection::Forward),
                        cx.listener(|this, ev: &MouseUpEvent, window, cx| {
                            this.handle_mouse_button(
                                MouseButton::Navigate(gpui_kit::NavigationDirection::Forward),
                                ev.position,
                                false,
                                window,
                                cx,
                            );
                        }),
                    )
                    .on_mouse_up_out(
                        MouseButton::Navigate(gpui_kit::NavigationDirection::Forward),
                        cx.listener(|this, ev: &MouseUpEvent, window, cx| {
                            this.handle_mouse_up_out(
                                MouseButton::Navigate(gpui_kit::NavigationDirection::Forward),
                                ev.position,
                                window,
                                cx,
                            );
                        }),
                    )
                    .on_scroll(cx.listener(|this, ev: &ScrollEvent, _, _| {
                        this.handle_scroll(ev);
                    }))
                    .when(is_connected && !self.show_file_panel, |el| {
                        el.child(RemoteCanvasElement::new(
                            self.session.clone(),
                            Arc::clone(&self.canvas_state),
                            self.fit_to_window,
                        ))
                    })
                    .when(self.show_file_panel, |el| {
                        el.child(self.file_view.clone())
                    })
                    .when(!is_connected, |el| {
                        let t = m3(cx);
                        let (title, detail, is_err) = match &self.telemetry.state {
                            ClientConnectionState::Connecting(s) => ("正在建立安全连接", s.clone(), false),
                            ClientConnectionState::Authenticating => (
                                "正在进行端到端加密认证",
                                "ECDH-P256 密钥交换 · ECDSA-P256 主机指纹校验中…".to_string(),
                                false,
                            ),
                            ClientConnectionState::Disconnected(reason) => {
                                ("会话已断开", reason.clone(), true)
                            }
                            ClientConnectionState::Connected => ("已连接", String::new(), false),
                        };
                        el.child(
                            v_flex()
                                .size_full()
                                .items_center()
                                .justify_center()
                                .p_6()
                                .child(
                                    m3_elevated_card(&t)
                                        .w_96()
                                        .p_6()
                                        .gap_4()
                                        .child(
                                            h_flex()
                                                .gap_3()
                                                .items_center()
                                                .child(if is_err {
                                                    m3_icon_badge(
                                                        LucideIcon::CircleAlert,
                                                        M3Tone::Error,
                                                        &t,
                                                    )
                                                    .into_any_element()
                                                } else {
                                                    h_flex()
                                                        .size_9()
                                                        .flex_shrink_0()
                                                        .items_center()
                                                        .justify_center()
                                                        .rounded(t.shape_md)
                                                        .bg(t.primary_container)
                                                        .text_color(t.on_primary_container)
                                                        .child(Spinner::new().small())
                                                        .into_any_element()
                                                })
                                                .child(
                                                    div()
                                                        .text_base()
                                                        .font_semibold()
                                                        .child(title),
                                                ),
                                        )
                                        .child(
                                            div()
                                                .text_sm()
                                                .text_color(t.on_surface_variant)
                                                .child(detail),
                                        )
                                        .when(is_err, |card| {
                                            card.child(
                                                h_flex().justify_end().gap_2().child(
                                                    Button::new("rs-close-disconnected")
                                                        .primary()
                                                        .rounded(t.shape_full)
                                                        .label("关闭窗口")
                                                        .on_click(|_, window, _| {
                                                            window.remove_window();
                                                        }),
                                                ),
                                            )
                                        }),
                                ),
                        )
                    }),
            )
    }
}
