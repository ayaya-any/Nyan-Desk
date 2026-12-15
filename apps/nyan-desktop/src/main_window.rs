//! Main Nyan-Desk desktop workspace built with GPUI Kit 0.13.0 and Material Design 3.
//!
//! Shell layout:
//! - Custom `TitleBar` (sidebar rail toggle, brand identity, live host status pill, relay account action)
//! - Adaptive M3 Navigation Drawer / Icon Rail (`Sidebar`) with embedded mascot lockup,
//!   pill-shaped `secondary_container` active indicators, and tonal status/appearance footer
//! - Scrollable tonal `surface` content viewport (`flex_1().min_w_0().min_h_0().overflow_y_scrollbar()`)
//! - Native overlay dialogs (`window.open_dialog`) for Member Login, Unattended Password, and Incoming Approval

use crate::m3_theme::{
    brand_icon_128, brand_icon_64, m3, m3_assist_chip, m3_divider, m3_elevated_card,
    m3_filter_chip, m3_icon_badge, m3_inset_box, m3_segment_option, m3_segmented_shell,
    m3_status_pill, m3_tonal_card, seed_swatch_preview, M3Tokens, M3Tone,
};
use crate::runtime::{apply_theme_preference, format_traffic_bytes, AppServices};
use crate::session_window::RemoteSessionWindow;
use chrono::{DateTime, Local, Utc};
use gpui_kit::assets::IconName as LucideIcon;
use gpui_kit::base::StyledExt as _;
use gpui_kit::component::{
    button::{Button, ButtonVariants as _},
    checkbox::Checkbox,
    dialog::DialogFooter,
    h_flex,
    input::{Input, InputEvent, InputState},
    notification::NotificationType,
    scroll::ScrollableElement as _,
    sidebar::{
        Sidebar, SidebarCollapsible, SidebarGroup, SidebarMenu, SidebarMenuItem,
        SidebarToggleButton,
    },
    switch::Switch,
    v_flex, ActiveTheme as _, Icon, Sizable as _, TitleBar, WindowExt as _,
};
use gpui_kit::{
    div, img, prelude::FluentBuilder as _, AppContext as _, ClipboardItem, Context, Entity,
    InteractiveElement as _, IntoElement, ObjectFit, ParentElement as _, Render, SharedString,
    Styled as _, StyledImage as _, Subscription, Task, Window,
};
use nyan_session::{
    format_device_id_display, local_ipv4_addresses, probe_hardware_video_caps, ApprovalRequest,
    CapturePreference, ConnectionTarget, DiscoveredPeer, HostServerStatus, HostSessionInfo,
    RendezvousStatus, SettingsData, ThemePreference, ThemeSeed,
};
use nyan_wire::{
    AudioCodecType, DynamicQualityMode, QualityPreset, SessionConfigMsg, SessionPermissions,
    VideoCodecType, DEFAULT_LISTEN_PORT,
};
use std::cell::Cell;
use std::rc::Rc;
use std::sync::Arc;
use std::time::Duration;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum NavPage {
    Home,
    Sessions,
    Settings,
    About,
}

pub struct MainWindow {
    page: NavPage,
    sidebar_collapsed: bool,
    settings_snap: SettingsData,
    host_status: HostServerStatus,
    active_sessions: Vec<HostSessionInfo>,
    lan_peers: Vec<DiscoveredPeer>,
    rdv_status: RendezvousStatus,

    temp_pwd_visible: bool,
    quick_codec: VideoCodecType,
    quick_quality: QualityPreset,

    // Retained text inputs (owned by the view, never constructed in render)
    target_addr_input: Entity<InputState>,
    target_pwd_input: Entity<InputState>,
    listen_port_input: Entity<InputState>,
    svc_host_input: Entity<InputState>,
    svc_signal_port_input: Entity<InputState>,
    svc_relay_port_input: Entity<InputState>,
    svc_tls_fp_input: Entity<InputState>,

    _subscriptions: Vec<Subscription>,
    _poll_task: Task<()>,
}

impl MainWindow {
    pub fn new(window: &mut Window, cx: &mut Context<Self>) -> Self {
        let services = cx.global::<AppServices>();
        let snap = services.settings.snapshot();
        let host_status = services.host_server.status();
        let active_sessions = services.host_server.active_sessions();
        let lan_peers = services.lan_discovery.peers();
        let rdv_status = services.rendezvous.status();
        let approval_rx = services.take_approval_rx();

        let target_addr_input = cx.new(|cx| {
            InputState::new(window, cx)
                .placeholder("输入 9 位设备码（打洞/中继）或 192.168.1.100:19527")
        });
        let target_pwd_input = cx.new(|cx| {
            InputState::new(window, cx)
                .placeholder("输入远端 6 位临时密码或固定密码（同账号可留空）")
                .masked(true)
        });

        let listen_port_str = snap.listen_port.to_string();
        let listen_port_input = cx.new(|cx| {
            InputState::new(window, cx)
                .default_value(listen_port_str)
                .placeholder("19527")
        });
        let svc_host_val = snap.service_host.clone();
        let svc_host_input = cx.new(|cx| {
            InputState::new(window, cx)
                .default_value(svc_host_val)
                .placeholder("中继服务器 IP 或域名")
        });
        let sig_port_val = snap.service_signal_port.to_string();
        let svc_signal_port_input = cx.new(|cx| {
            InputState::new(window, cx)
                .default_value(sig_port_val)
                .placeholder("19528")
        });
        let rel_port_val = snap.service_relay_port.to_string();
        let svc_relay_port_input = cx.new(|cx| {
            InputState::new(window, cx)
                .default_value(rel_port_val)
                .placeholder("19530")
        });
        let tls_fp_val = snap.service_cert_fingerprint.clone();
        let svc_tls_fp_input = cx.new(|cx| {
            InputState::new(window, cx)
                .default_value(tls_fp_val)
                .placeholder("可选：固定服务端证书 SHA-256 指纹 (AA:BB:...)")
        });

        let sub_addr = cx.subscribe_in(&target_addr_input, window, |this, _, ev, window, cx| {
            if matches!(ev, InputEvent::PressEnter { .. }) {
                this.on_connect_clicked(window, cx);
            }
        });
        let sub_pwd = cx.subscribe_in(&target_pwd_input, window, |this, _, ev, window, cx| {
            if matches!(ev, InputEvent::PressEnter { .. }) {
                this.on_connect_clicked(window, cx);
            }
        });

        // Background poller updating live host sessions, LAN peers, Rendezvous status & approval requests
        let poll_task = cx.spawn_in(window, async move |this, cx| {
            let mut approval_rx = approval_rx;
            loop {
                cx.background_executor()
                    .timer(Duration::from_millis(750))
                    .await;
                let maybe_req = approval_rx.as_mut().and_then(|rx| rx.try_recv().ok());
                let res = this.update_in(cx, |view, window, cx| {
                    view.sync_from_services(cx);
                    if let Some(req) = maybe_req {
                        view.open_approval_dialog(req, window, cx);
                    }
                    cx.notify();
                });
                if res.is_err() {
                    break;
                }
            }
        });

        Self {
            page: NavPage::Home,
            sidebar_collapsed: false,
            quick_codec: snap.preferred_codec,
            quick_quality: snap.default_quality,
            settings_snap: snap,
            host_status,
            active_sessions,
            lan_peers,
            rdv_status,
            temp_pwd_visible: false,
            target_addr_input,
            target_pwd_input,
            listen_port_input,
            svc_host_input,
            svc_signal_port_input,
            svc_relay_port_input,
            svc_tls_fp_input,
            _subscriptions: vec![sub_addr, sub_pwd],
            _poll_task: poll_task,
        }
    }

    pub fn active_page(&self) -> NavPage {
        self.page
    }

    pub fn navigate_to(&mut self, page: NavPage, cx: &mut Context<Self>) {
        if self.page != page {
            self.page = page;
            cx.notify();
        }
    }

    pub fn is_sidebar_collapsed(&self) -> bool {
        self.sidebar_collapsed
    }

    pub fn set_sidebar_collapsed(&mut self, collapsed: bool, cx: &mut Context<Self>) {
        if self.sidebar_collapsed != collapsed {
            self.sidebar_collapsed = collapsed;
            cx.notify();
        }
    }

    pub fn set_theme_preference(
        &mut self,
        pref: ThemePreference,
        window: Option<&mut Window>,
        cx: &mut Context<Self>,
    ) {
        let seed = self.settings_snap.theme_seed;
        cx.global::<AppServices>()
            .settings
            .update(|d| d.theme = pref);
        apply_theme_preference(pref, seed, window, cx);
        self.sync_from_services(cx);
        cx.notify();
    }

    pub fn set_theme_seed(
        &mut self,
        seed: ThemeSeed,
        window: Option<&mut Window>,
        cx: &mut Context<Self>,
    ) {
        let pref = self.settings_snap.theme;
        cx.global::<AppServices>()
            .settings
            .update(|d| d.theme_seed = seed);
        apply_theme_preference(pref, seed, window, cx);
        self.sync_from_services(cx);
        cx.notify();
    }

    pub fn target_addr_input(&self) -> Entity<InputState> {
        self.target_addr_input.clone()
    }

    pub fn settings_snapshot(&self) -> &SettingsData {
        &self.settings_snap
    }

    fn sync_from_services(&mut self, cx: &mut Context<Self>) {
        let services = cx.global::<AppServices>();
        self.settings_snap = services.settings.snapshot();
        self.host_status = services.host_server.status();
        self.active_sessions = services.host_server.active_sessions();
        self.lan_peers = services.lan_discovery.peers();
        self.rdv_status = services.rendezvous.status();
    }

    fn on_connect_clicked(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        let addr = self.target_addr_input.read(cx).value().trim().to_string();
        let pwd = self.target_pwd_input.read(cx).value().to_string();
        if addr.is_empty() {
            window.push_notification(
                (NotificationType::Warning, "请输入远程设备码或主机 IP 地址"),
                cx,
            );
            return;
        }

        let digits: String = addr.chars().filter(|c| !c.is_whitespace()).collect();
        let is_device_id = !addr.contains('.')
            && !addr.contains(':')
            && digits.len() >= 6
            && digits.len() <= 12
            && digits.chars().all(|c| c.is_ascii_digit());

        let is_same_acct =
            is_device_id && cx.global::<AppServices>().rendezvous.is_same_account_peer(&digits);

        if pwd.is_empty() && !is_same_acct {
            window.push_notification(
                (
                    NotificationType::Warning,
                    "请输入访问密码（同账号在线设备码可留空免密直连）",
                ),
                cx,
            );
            return;
        }
        self.launch_remote_session(&addr, pwd, window, cx);
    }

    fn launch_remote_session(
        &self,
        address_text: &str,
        password: String,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        let raw = address_text.trim();
        let snap = &self.settings_snap;
        let session_cfg = SessionConfigMsg {
            preferred_codec: self.quick_codec,
            quality: self.quick_quality,
            target_fps: snap.target_fps,
            audio_enabled: snap.audio_enabled,
            clipboard_enabled: snap.clipboard_sync_enabled,
            preferred_audio_codec: snap.preferred_audio_codec,
        };

        let digits: String = raw.chars().filter(|c| !c.is_whitespace()).collect();
        let is_device_id = !raw.contains('.')
            && !raw.contains(':')
            && digits.len() >= 6
            && digits.len() <= 12
            && digits.chars().all(|c| c.is_ascii_digit());

        let target = if is_device_id {
            if !cx.global::<AppServices>().rendezvous.is_registered() {
                window.push_notification(
                    (
                        NotificationType::Warning,
                        "请先在「设置」中配置并登录 Nyan-Desk-Service 后再使用设备码连接",
                    ),
                    cx,
                );
                return;
            }
            ConnectionTarget::DeviceId {
                device_id: digits,
                prefer_p2p: snap.prefer_p2p_punch,
            }
        } else {
            let (host, port) = parse_host_port(raw, DEFAULT_LISTEN_PORT);
            ConnectionTarget::DirectTcp { host, port }
        };

        RemoteSessionWindow::open(target, password, session_cfg, cx);
    }

    fn save_relay_settings(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        let host = self.svc_host_input.read(cx).value().trim().to_string();
        let sig_port = self
            .svc_signal_port_input
            .read(cx)
            .value()
            .trim()
            .parse::<u16>()
            .ok()
            .filter(|&p| p >= 1024)
            .unwrap_or(self.settings_snap.service_signal_port);
        let rel_port = self
            .svc_relay_port_input
            .read(cx)
            .value()
            .trim()
            .parse::<u16>()
            .ok()
            .filter(|&p| p >= 1024)
            .unwrap_or(self.settings_snap.service_relay_port);
        let tls_fp = self.svc_tls_fp_input.read(cx).value().trim().to_string();

        let services = cx.global::<AppServices>();
        services.settings.update(|d| {
            d.service_host = host;
            d.service_signal_port = sig_port;
            d.service_stun_secondary_port = sig_port.saturating_add(1);
            d.service_relay_port = rel_port;
            d.service_cert_fingerprint = tls_fp;
        });
        services.rendezvous.reconfigure();
        self.sync_from_services(cx);
        window.push_notification((NotificationType::Success, "已保存并应用 Nyan-Desk-Service 配置"), cx);
        cx.notify();
    }

    pub fn open_unattended_password_dialog(
        &mut self,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        let pwd_input = cx.new(|cx| {
            InputState::new(window, cx)
                .placeholder("请输入至少 6 位固定访问密码")
                .masked(true)
        });
        let main_entity = cx.entity().clone();

        window.open_dialog(cx, move |dialog, _, cx| {
            let t = m3(cx);
            let input_ref_ok = pwd_input.clone();
            let main_ref_ok = main_entity.clone();
            let input_ref_btn = pwd_input.clone();
            let main_ref_btn = main_entity.clone();
            dialog
                .title("设置无人值守固定密码")
                .child(
                    v_flex()
                        .gap_3()
                        .child(
                            m3_inset_box(&t).p_3().child(
                                h_flex()
                                    .gap_3()
                                    .items_center()
                                    .child(m3_icon_badge(
                                        LucideIcon::KeyRound,
                                        M3Tone::Primary,
                                        &t,
                                    ))
                                    .child(
                                        div()
                                            .flex_1()
                                            .min_w_0()
                                            .text_xs()
                                            .text_color(t.on_surface_variant)
                                            .child("固定密码将通过 PBKDF2-HMAC-SHA256 (10,000 轮) 安全存储在本地，可用于无人值守远程接入。"),
                                    ),
                            ),
                        )
                        .child(
                            v_flex()
                                .gap_1p5()
                                .child(
                                    div()
                                        .text_xs()
                                        .font_medium()
                                        .text_color(t.on_surface_variant)
                                        .child("新固定密码（至少 6 位）"),
                                )
                                .child(Input::new(&pwd_input).mask_toggle()),
                        ),
                )
                .footer(
                    DialogFooter::new()
                        .child(
                            Button::new("unatt-cancel-btn")
                                .ghost()
                                .rounded(t.shape_full)
                                .label("取消")
                                .on_click(|_, window, cx| {
                                    window.close_dialog(cx);
                                }),
                        )
                        .child(
                            Button::new("unatt-save-btn")
                                .primary()
                                .rounded(t.shape_full)
                                .label("保存密码")
                                .on_click(move |_, window, cx| {
                                    let val = input_ref_btn.read(cx).value().to_string();
                                    if val.len() < 6 {
                                        window.push_notification(
                                            (NotificationType::Warning, "固定密码长度至少需要 6 位"),
                                            cx,
                                        );
                                        return;
                                    }
                                    cx.global::<AppServices>()
                                        .settings
                                        .set_unattended_password(&val);
                                    main_ref_btn.update(cx, |this, cx| {
                                        this.sync_from_services(cx);
                                        cx.notify();
                                    });
                                    window.close_dialog(cx);
                                    window.push_notification(
                                        (NotificationType::Success, "无人值守固定密码已保存"),
                                        cx,
                                    );
                                }),
                        ),
                )
                .on_ok(move |_, window, cx| {
                    let val = input_ref_ok.read(cx).value().to_string();
                    if val.len() < 6 {
                        window.push_notification(
                            (NotificationType::Warning, "固定密码长度至少需要 6 位"),
                            cx,
                        );
                        return false;
                    }
                    cx.global::<AppServices>()
                        .settings
                        .set_unattended_password(&val);
                    main_ref_ok.update(cx, |this, cx| {
                        this.sync_from_services(cx);
                        cx.notify();
                    });
                    window.push_notification(
                        (NotificationType::Success, "无人值守固定密码已保存"),
                        cx,
                    );
                    true
                })
        });
    }

    fn open_account_login_dialog(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        let services = cx.global::<AppServices>();
        if !services.settings.has_relay_service_configured() {
            window.push_notification(
                (NotificationType::Warning, "请先在「设置」中配置并启用中继服务"),
                cx,
            );
            return;
        }

        let snap = services.settings.snapshot();
        let logged_in = services.settings.has_service_account_session();
        let user_input = cx.new(|cx| {
            InputState::new(window, cx)
                .default_value(snap.service_account_username.clone())
                .placeholder("输入管理员分配的普通成员用户名")
        });
        let pwd_input = cx.new(|cx| {
            InputState::new(window, cx)
                .placeholder("输入成员账号密码")
                .masked(true)
        });
        let main_entity = cx.entity().clone();

        if logged_in {
            let display_name = if snap.service_account_display_name.is_empty() {
                snap.service_account_username.clone()
            } else {
                snap.service_account_display_name.clone()
            };
            let username = snap.service_account_username.clone();
            let server_str = format!("{}:{}", snap.service_host, snap.service_signal_port);
            let dev_str = format_device_id_display(&snap.device_id);

            window.open_dialog(cx, move |dialog, _, cx| {
                let t = m3(cx);
                let mono_font = cx.theme().mono_font_family.clone();
                let main_ref = main_entity.clone();
                dialog
                    .title("中继服务成员账号")
                    .child(
                        m3_inset_box(&t)
                            .p_4()
                            .gap_2p5()
                            .child(
                                h_flex()
                                    .justify_between()
                                    .items_center()
                                    .gap_3()
                                    .child(
                                        h_flex()
                                            .gap_3()
                                            .items_center()
                                            .child(m3_icon_badge(
                                                LucideIcon::UserCheck,
                                                M3Tone::Success,
                                                &t,
                                            ))
                                            .child(
                                                v_flex()
                                                    .child(
                                                        div()
                                                            .text_sm()
                                                            .font_semibold()
                                                            .child(display_name.clone()),
                                                    )
                                                    .child(
                                                        div()
                                                            .text_xs()
                                                            .text_color(t.on_surface_variant)
                                                            .child(format!("@{username}")),
                                                    ),
                                            ),
                                    )
                                    .child(m3_status_pill("普通成员", M3Tone::Success, true, &t)),
                            )
                            .child(m3_divider(&t))
                            .child(
                                v_flex()
                                    .gap_1()
                                    .child(
                                        div()
                                            .text_xs()
                                            .font_family(mono_font.clone())
                                            .text_color(t.on_surface_variant)
                                            .child(format!("本机设备码：{dev_str}")),
                                    )
                                    .child(
                                        div()
                                            .text_xs()
                                            .font_family(mono_font)
                                            .text_color(t.on_surface_variant)
                                            .child(format!("已绑定中继服务：{server_str}")),
                                    ),
                            ),
                    )
                    .footer({
                        let main_logout = main_ref.clone();
                        DialogFooter::new()
                            .child(
                                Button::new("acct-logout-dlg")
                                    .danger()
                                    .outline()
                                    .rounded(t.shape_full)
                                    .icon(Icon::new(LucideIcon::LogOut))
                                    .label("退出登录")
                                    .on_click(move |_, window, cx| {
                                        cx.global::<AppServices>().rendezvous.logout_account();
                                        cx.global::<AppServices>()
                                            .settings
                                            .clear_service_account_session();
                                        main_logout.update(cx, |this, cx| {
                                            this.sync_from_services(cx);
                                            cx.notify();
                                        });
                                        window.close_dialog(cx);
                                        window.push_notification(
                                            (NotificationType::Info, "已退出中继服务成员账号"),
                                            cx,
                                        );
                                    }),
                            )
                            .child(
                                Button::new("acct-close-dlg")
                                    .primary()
                                    .rounded(t.shape_full)
                                    .label("完成")
                                    .on_click(|_, window, cx| {
                                        window.close_dialog(cx);
                                    }),
                            )
                    })
            });
            return;
        }

        let server_label = format!("中继服务器：{}:{}", snap.service_host, snap.service_signal_port);
        window.open_dialog(cx, move |dialog, _, cx| {
            let t = m3(cx);
            let u_ref_btn = user_input.clone();
            let p_ref_btn = pwd_input.clone();
            let main_ref_btn = main_entity.clone();
            let u_ref_ok = user_input.clone();
            let p_ref_ok = pwd_input.clone();
            let main_ref_ok = main_entity.clone();
            dialog
                .title("登录 Nyan-Desk 成员账号")
                .child(
                    v_flex()
                        .gap_3()
                        .child(
                            m3_inset_box(&t).p_3().child(
                                h_flex()
                                    .gap_3()
                                    .items_center()
                                    .child(m3_icon_badge(
                                        LucideIcon::Server,
                                        M3Tone::Primary,
                                        &t,
                                    ))
                                    .child(
                                        div()
                                            .flex_1()
                                            .min_w_0()
                                            .text_xs()
                                            .text_color(t.on_surface_variant)
                                            .child(format!(
                                                "{server_label} · 仅支持普通成员账号登录客户端（管理员账号仅限 Web 后台）"
                                            )),
                                    ),
                            ),
                        )
                        .child(
                            v_flex()
                                .gap_1p5()
                                .child(
                                    div()
                                        .text_xs()
                                        .font_medium()
                                        .text_color(t.on_surface_variant)
                                        .child("普通成员用户名"),
                                )
                                .child(Input::new(&user_input)),
                        )
                        .child(
                            v_flex()
                                .gap_1p5()
                                .child(
                                    div()
                                        .text_xs()
                                        .font_medium()
                                        .text_color(t.on_surface_variant)
                                        .child("登录密码"),
                                )
                                .child(Input::new(&pwd_input).mask_toggle()),
                        ),
                )
                .footer(
                    DialogFooter::new()
                        .child(
                            Button::new("acct-login-cancel")
                                .ghost()
                                .rounded(t.shape_full)
                                .label("取消")
                                .on_click(|_, window, cx| {
                                    window.close_dialog(cx);
                                }),
                        )
                        .child(
                            Button::new("acct-login-submit")
                                .primary()
                                .rounded(t.shape_full)
                                .label("登录")
                                .on_click(move |_, window, cx| {
                                    let username = u_ref_btn.read(cx).value().trim().to_string();
                                    let password = p_ref_btn.read(cx).value().to_string();
                                    if username.is_empty() || password.is_empty() {
                                        window.push_notification(
                                            (NotificationType::Warning, "请输入用户名和密码"),
                                            cx,
                                        );
                                        return;
                                    }
                                    let services = cx.global::<AppServices>();
                                    let rdv = services.rendezvous.clone();
                                    let rt = Arc::clone(&services.runtime);
                                    let main_async = main_ref_btn.clone();

                                    window.close_dialog(cx);
                                    window.push_notification(
                                        (NotificationType::Info, "正在验证成员账号…"),
                                        cx,
                                    );
                                    window
                                        .spawn(cx, async move |cx| {
                                            let resp = rt
                                                .spawn(async move {
                                                    rdv.login_account(username, password).await
                                                })
                                                .await
                                                .ok();
                                            let _ = cx.update(|window, cx| {
                                                if let Some(r) = resp {
                                                    if r.ok {
                                                        window.push_notification(
                                                            (
                                                                NotificationType::Success,
                                                                SharedString::from(format!(
                                                                    "已登录成员：{} (@{})",
                                                                    r.display_name, r.username
                                                                )),
                                                            ),
                                                            cx,
                                                        );
                                                    } else {
                                                        window.push_notification(
                                                            (
                                                                NotificationType::Error,
                                                                SharedString::from(r.message),
                                                            ),
                                                            cx,
                                                        );
                                                    }
                                                }
                                                main_async.update(cx, |this, cx| {
                                                    this.sync_from_services(cx);
                                                    cx.notify();
                                                });
                                            });
                                        })
                                        .detach();
                                }),
                        ),
                )
                .on_ok(move |_, window, cx| {
                    let username = u_ref_ok.read(cx).value().trim().to_string();
                    let password = p_ref_ok.read(cx).value().to_string();
                    if username.is_empty() || password.is_empty() {
                        window.push_notification(
                            (NotificationType::Warning, "请输入用户名和密码"),
                            cx,
                        );
                        return false;
                    }
                    let services = cx.global::<AppServices>();
                    let rdv = services.rendezvous.clone();
                    let rt = Arc::clone(&services.runtime);
                    let main_async = main_ref_ok.clone();

                    window.push_notification((NotificationType::Info, "正在验证成员账号…"), cx);
                    window
                        .spawn(cx, async move |cx| {
                            let resp = rt
                                .spawn(async move { rdv.login_account(username, password).await })
                                .await
                                .ok();
                            let _ = cx.update(|window, cx| {
                                if let Some(r) = resp {
                                    if r.ok {
                                        window.push_notification(
                                            (
                                                NotificationType::Success,
                                                SharedString::from(format!(
                                                    "已登录成员：{} (@{})",
                                                    r.display_name, r.username
                                                )),
                                            ),
                                            cx,
                                        );
                                    } else {
                                        window.push_notification(
                                            (
                                                NotificationType::Error,
                                                SharedString::from(r.message),
                                            ),
                                            cx,
                                        );
                                    }
                                }
                                main_async.update(cx, |this, cx| {
                                    this.sync_from_services(cx);
                                    cx.notify();
                                });
                            });
                        })
                        .detach();
                    true
                })
        });
    }

    fn open_approval_dialog(
        &mut self,
        req: ApprovalRequest,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        let perms = Rc::new(Cell::new(req.default_permissions));
        let responder = Rc::new(std::cell::RefCell::new(Some(req.responder)));
        let client_name = req.client_name;
        let peer_ip = req.peer_ip;

        let perms_ok = Rc::clone(&perms);
        let resp_ok = Rc::clone(&responder);
        let resp_cancel = Rc::clone(&responder);

        window.open_dialog(cx, move |dialog, _, cx| {
            let t = m3(cx);
            let p_cur = perms.get();
            let p1 = Rc::clone(&perms);
            let p2 = Rc::clone(&perms);
            let p3 = Rc::clone(&perms);
            let p4 = Rc::clone(&perms);
            let r_ok = Rc::clone(&resp_ok);
            let p_ok = Rc::clone(&perms_ok);
            let r_cancel = Rc::clone(&resp_cancel);

            let r_ok_btn = Rc::clone(&resp_ok);
            let p_ok_btn = Rc::clone(&perms_ok);
            let r_cancel_btn = Rc::clone(&resp_cancel);

            dialog
                .title("远程控制接入请求")
                .child(
                    v_flex()
                        .gap_3()
                        .child(
                            m3_inset_box(&t).p_4().child(
                                h_flex()
                                    .gap_3()
                                    .items_center()
                                    .child(m3_icon_badge(
                                        LucideIcon::ShieldCheck,
                                        M3Tone::Warning,
                                        &t,
                                    ))
                                    .child(
                                        v_flex()
                                            .gap_0p5()
                                            .min_w_0()
                                            .child(
                                                div()
                                                    .text_sm()
                                                    .font_semibold()
                                                    .truncate()
                                                    .child(format!("主控端设备：{client_name}")),
                                            )
                                            .child(
                                                div()
                                                    .text_xs()
                                                    .text_color(t.on_surface_variant)
                                                    .child(format!(
                                                        "来源 IP：{peer_ip} · 已通过密码与 ECDH 加密验证"
                                                    )),
                                            ),
                                    ),
                            ),
                        )
                        .child(
                            div()
                                .text_xs()
                                .font_medium()
                                .text_color(t.on_surface_variant)
                                .child("授予本次会话权限"),
                        )
                        .child(
                            v_flex()
                                .gap_2()
                                .px_1()
                                .child(
                                    Checkbox::new("appr-input")
                                        .label("允许键鼠远程操控")
                                        .checked(p_cur.allow_input)
                                        .on_change(move |v, _, _| {
                                            let mut p = p1.get();
                                            p.allow_input = *v;
                                            p1.set(p);
                                        }),
                                )
                                .child(
                                    Checkbox::new("appr-clip")
                                        .label("允许双向剪贴板同步")
                                        .checked(p_cur.allow_clipboard)
                                        .on_change(move |v, _, _| {
                                            let mut p = p2.get();
                                            p.allow_clipboard = *v;
                                            p2.set(p);
                                        }),
                                )
                                .child(
                                    Checkbox::new("appr-file")
                                        .label("允许双向文件传输")
                                        .checked(p_cur.allow_file_transfer)
                                        .on_change(move |v, _, _| {
                                            let mut p = p3.get();
                                            p.allow_file_transfer = *v;
                                            p3.set(p);
                                        }),
                                )
                                .child(
                                    Checkbox::new("appr-audio")
                                        .label("允许远程音频转发")
                                        .checked(p_cur.allow_audio)
                                        .on_change(move |v, _, _| {
                                            let mut p = p4.get();
                                            p.allow_audio = *v;
                                            p4.set(p);
                                        }),
                                ),
                        ),
                )
                .footer(
                    DialogFooter::new()
                        .child(
                            Button::new("appr-reject-btn")
                                .danger()
                                .outline()
                                .rounded(t.shape_full)
                                .label("拒绝接入")
                                .on_click(move |_, window, cx| {
                                    if let Some(tx) = r_cancel_btn.borrow_mut().take() {
                                        let _ = tx.send((false, SessionPermissions::default()));
                                    }
                                    window.close_dialog(cx);
                                }),
                        )
                        .child(
                            Button::new("appr-accept-btn")
                                .primary()
                                .rounded(t.shape_full)
                                .label("允许接入")
                                .on_click(move |_, window, cx| {
                                    if let Some(tx) = r_ok_btn.borrow_mut().take() {
                                        let _ = tx.send((true, p_ok_btn.get()));
                                    }
                                    window.close_dialog(cx);
                                }),
                        ),
                )
                .on_ok(move |_, _, _| {
                    if let Some(tx) = r_ok.borrow_mut().take() {
                        let _ = tx.send((true, p_ok.get()));
                    }
                    true
                })
                .on_cancel(move |_, _, _| {
                    if let Some(tx) = r_cancel.borrow_mut().take() {
                        let _ = tx.send((false, SessionPermissions::default()));
                    }
                    true
                })
        });
    }

    #[inline(never)]
    fn render_home_page(&self, cx: &mut Context<Self>) -> gpui_kit::AnyElement {
        let t = m3(cx);
        let snap = &self.settings_snap;
        let (relay_pill_label, relay_pill_tone) = if self.rdv_status.registered {
            (self.rdv_status.status_text.clone(), M3Tone::Success)
        } else if snap.service_enabled {
            (self.rdv_status.status_text.clone(), M3Tone::Warning)
        } else {
            ("局域网直连模式".to_string(), M3Tone::Neutral)
        };

        v_flex()
            .w_full()
            .max_w(gpui_kit::rems(78.))
            .mx_auto()
            .px_7()
            .py_6()
            .gap_6()
            // M3 Top Headline Band
            .child(
                h_flex()
                    .w_full()
                    .justify_between()
                    .items_end()
                    .gap_4()
                    .child(
                        v_flex()
                            .gap_1()
                            .child(div().text_2xl().font_semibold().child("远程控制"))
                            .child(
                                div()
                                    .text_sm()
                                    .text_color(t.on_surface_variant)
                                    .child(format!(
                                        "{} · 端到端 AES-256-GCM 加密与 ECDSA-P256 身份验签",
                                        snap.host_name
                                    )),
                            ),
                    )
                    .child(m3_status_pill(relay_pill_label, relay_pill_tone, true, &t)),
            )
            // Top Two-Column M3 Hero Cards
            .child(
                h_flex()
                    .items_stretch()
                    .gap_5()
                    .child(self.render_home_host_card(cx))
                    .child(self.render_home_connect_card(cx)),
            )
            .when_some(self.render_home_account_peers(cx), |el, sec| el.child(sec))
            .child(self.render_home_lan_peers(cx))
            .child(self.render_home_recent_connections(cx))
            .into_any_element()
    }

    #[inline(never)]
    fn render_home_host_card(&self, cx: &mut Context<Self>) -> gpui_kit::AnyElement {
        let t = m3(cx);
        let mono_font = cx.theme().mono_font_family.clone();
        let snap = &self.settings_snap;
        let primary_ip = local_ipv4_addresses()
            .into_iter()
            .next()
            .unwrap_or_else(|| "127.0.0.1".to_string());
        let direct_addr = format!("{primary_ip}:{}", snap.listen_port);
        let direct_addr_copy = direct_addr.clone();
        let device_id_display = format_device_id_display(&snap.device_id);
        let device_id_copy = snap.device_id.clone();
        let temp_pwd = cx.global::<AppServices>().settings.temp_password();
        let temp_pwd_copy = temp_pwd.clone();
        let temp_pwd_display = if self.temp_pwd_visible {
            temp_pwd
        } else {
            "••••••".to_string()
        };
        let show_acct = cx
            .global::<AppServices>()
            .settings
            .has_relay_service_configured();
        let logged_in = show_acct
            && cx
                .global::<AppServices>()
                .settings
                .has_service_account_session();
        let (host_pill_label, host_pill_tone) = if self.host_status.listening {
            ("在线监听", M3Tone::Success)
        } else {
            ("已暂停", M3Tone::Neutral)
        };
        let device_code_bg = if t.is_dark {
            t.primary_container.opacity(0.32)
        } else {
            t.primary_container.opacity(0.45)
        };

        m3_elevated_card(&t)
            .flex_1()
            .min_w_0()
            .p_5()
            .gap_4()
                            .child(
                                h_flex()
                                    .justify_between()
                                    .items_center()
                                    .gap_3()
                                    .child(
                                        h_flex()
                                            .gap_3()
                                            .items_center()
                                            .min_w_0()
                                            .child(m3_icon_badge(
                                                LucideIcon::ShieldCheck,
                                                M3Tone::Primary,
                                                &t,
                                            ))
                                            .child(
                                                v_flex()
                                                    .min_w_0()
                                                    .child(
                                                        div()
                                                            .text_base()
                                                            .font_semibold()
                                                            .child("允许控制本机"),
                                                    )
                                                    .child(
                                                        div()
                                                            .text_xs()
                                                            .text_color(t.on_surface_variant)
                                                            .child("分享设备码或局域网地址供主控端接入"),
                                                    ),
                                            ),
                                    )
                                    .child(
                                        h_flex()
                                            .gap_2p5()
                                            .items_center()
                                            .flex_shrink_0()
                                            .child(m3_status_pill(
                                                host_pill_label,
                                                host_pill_tone,
                                                true,
                                                &t,
                                            ))
                                            .child(
                                                Switch::new("home-host-switch")
                                                    .checked(snap.host_enabled)
                                                    .accessibility_label("允许控制本机")
                                                    .on_change(cx.listener(|this, on, _, cx| {
                                                        let svc = cx.global::<AppServices>();
                                                        svc.settings.update(|d| d.host_enabled = *on);
                                                        svc.host_server.notify_config_changed();
                                                        this.sync_from_services(cx);
                                                        cx.notify();
                                                    })),
                                            ),
                                    ),
                            )
                            // Concentric M3 Primary-Tinted Device Identity Panel
                            .child(
                                v_flex()
                                    .p_4()
                                    .gap_2()
                                    .bg(device_code_bg)
                                    .border_1()
                                    .border_color(t.primary.opacity(0.22))
                                    .rounded(t.shape_md)
                                    .child(
                                        h_flex()
                                            .justify_between()
                                            .items_center()
                                            .child(
                                                div()
                                                    .text_xs()
                                                    .font_medium()
                                                    .text_color(t.on_primary_container)
                                                    .child("本机 9 位设备码"),
                                            )
                                            .child(
                                                Button::new("home-copy-id")
                                                    .ghost()
                                                    .small()
                                                    .rounded(t.shape_full)
                                                    .icon(Icon::new(LucideIcon::Copy))
                                                    .label("复制设备码")
                                                    .on_click(move |_, window, cx| {
                                                        cx.write_to_clipboard(
                                                            ClipboardItem::new_string(
                                                                device_id_copy.clone(),
                                                            ),
                                                        );
                                                        window.push_notification(
                                                            (
                                                                NotificationType::Success,
                                                                SharedString::from(format!(
                                                                    "已复制设备码：{}",
                                                                    format_device_id_display(
                                                                        &device_id_copy
                                                                    )
                                                                )),
                                                            ),
                                                            cx,
                                                        );
                                                    }),
                                            ),
                                    )
                                    .child(
                                        div()
                                            .text_3xl()
                                            .font_bold()
                                            .font_family(mono_font.clone())
                                            .text_color(t.primary)
                                            .child(device_id_display),
                                    )
                                    .child(m3_divider(&t))
                                    .child(
                                        h_flex()
                                            .justify_between()
                                            .items_center()
                                            .gap_2()
                                            .pt_0p5()
                                            .child(
                                                h_flex()
                                                    .gap_1p5()
                                                    .items_center()
                                                    .min_w_0()
                                                    .child(
                                                        div()
                                                            .text_xs()
                                                            .text_color(t.on_surface_variant)
                                                            .child("直连地址"),
                                                    )
                                                    .child(
                                                        div()
                                                            .text_sm()
                                                            .font_medium()
                                                            .font_family(mono_font.clone())
                                                            .truncate()
                                                            .child(direct_addr),
                                                    ),
                                            )
                                            .child(
                                                Button::new("home-copy-addr")
                                                    .ghost()
                                                    .small()
                                                    .rounded(t.shape_full)
                                                    .icon(Icon::new(LucideIcon::Copy))
                                                    .label("复制地址")
                                                    .on_click(move |_, window, cx| {
                                                        cx.write_to_clipboard(
                                                            ClipboardItem::new_string(
                                                                direct_addr_copy.clone(),
                                                            ),
                                                        );
                                                        window.push_notification(
                                                            (
                                                                NotificationType::Success,
                                                                SharedString::from(format!(
                                                                    "已复制本机地址：{direct_addr_copy}"
                                                                )),
                                                            ),
                                                            cx,
                                                        );
                                                    }),
                                            ),
                                    ),
                            )
                            // Concentric M3 Temporary Password Panel
                            .child(
                                m3_inset_box(&t)
                                    .px_4()
                                    .py_3()
                                    .gap_1p5()
                                    .child(
                                        div()
                                            .text_xs()
                                            .text_color(t.on_surface_variant)
                                            .child("临时访问密码（本次启动有效）"),
                                    )
                                    .child(
                                        h_flex()
                                            .justify_between()
                                            .items_center()
                                            .gap_2()
                                            .child(
                                                div()
                                                    .text_lg()
                                                    .font_semibold()
                                                    .font_family(mono_font.clone())
                                                    .child(temp_pwd_display),
                                            )
                                            .child(
                                                h_flex()
                                                    .gap_1()
                                                    .child(
                                                        Button::new("home-toggle-pwd")
                                                            .ghost()
                                                            .small()
                                                            .rounded(t.shape_full)
                                                            .accessibility_label("显示或隐藏临时密码")
                                                            .icon(Icon::new(
                                                                if self.temp_pwd_visible {
                                                                    LucideIcon::EyeOff
                                                                } else {
                                                                    LucideIcon::Eye
                                                                },
                                                            ))
                                                            .tooltip(if self.temp_pwd_visible {
                                                                "隐藏密码"
                                                            } else {
                                                                "显示密码"
                                                            })
                                                            .on_click(cx.listener(|this, _, _, cx| {
                                                                this.temp_pwd_visible =
                                                                    !this.temp_pwd_visible;
                                                                cx.notify();
                                                            })),
                                                    )
                                                    .child(
                                                        Button::new("home-copy-pwd")
                                                            .ghost()
                                                            .small()
                                                            .rounded(t.shape_full)
                                                            .accessibility_label("复制临时密码")
                                                            .icon(Icon::new(LucideIcon::Copy))
                                                            .tooltip("复制临时密码")
                                                            .on_click(move |_, window, cx| {
                                                                cx.write_to_clipboard(
                                                                    ClipboardItem::new_string(
                                                                        temp_pwd_copy.clone(),
                                                                    ),
                                                                );
                                                                window.push_notification(
                                                                    (
                                                                        NotificationType::Success,
                                                                        "已复制临时访问密码",
                                                                    ),
                                                                    cx,
                                                                );
                                                            }),
                                                    )
                                                    .child(
                                                        Button::new("home-refresh-pwd")
                                                            .ghost()
                                                            .small()
                                                            .rounded(t.shape_full)
                                                            .accessibility_label("重新生成随机密码")
                                                            .icon(Icon::new(LucideIcon::RefreshCw))
                                                            .tooltip("重新生成随机密码")
                                                            .on_click(cx.listener(
                                                                |_, _, window, cx| {
                                                                    cx.global::<AppServices>()
                                                                        .settings
                                                                        .regenerate_temp_password();
                                                                    window.push_notification(
                                                                        (
                                                                            NotificationType::Info,
                                                                            "已刷新临时访问密码",
                                                                        ),
                                                                        cx,
                                                                    );
                                                                    cx.notify();
                                                                },
                                                            )),
                                                    ),
                                            ),
                                    ),
                            )
                            .child(div().flex_1())
                            // Quiet Card Footer Metadata & Account Entry
                            .child(
                                h_flex()
                                    .gap_2()
                                    .justify_between()
                                    .items_center()
                                    .child(
                                        h_flex()
                                            .gap_1p5()
                                            .child(m3_assist_chip("AES-256-GCM", &t))
                                            .child(m3_assist_chip(
                                                if snap.require_approval {
                                                    "人工确认"
                                                } else {
                                                    "密码直通"
                                                },
                                                &t,
                                            )),
                                    )
                                    .when(show_acct, |el| {
                                        el.child(
                                            Button::new("home-acct-btn")
                                                .small()
                                                .rounded(t.shape_full)
                                                .secondary()
                                                .icon(Icon::new(if logged_in {
                                                    LucideIcon::UserCheck
                                                } else {
                                                    LucideIcon::User
                                                }))
                                                .label(if logged_in {
                                                    format!("@{}", snap.service_account_username)
                                                } else {
                                                    "登录成员账号…".to_string()
                                                })
                                                .on_click(cx.listener(|this, _, window, cx| {
                                                    this.open_account_login_dialog(window, cx);
                                                })),
                                        )
                                    }),
                            )
            .into_any_element()
    }

    #[inline(never)]
    fn render_home_connect_card(&self, cx: &mut Context<Self>) -> gpui_kit::AnyElement {
        let t = m3(cx);
        let snap = &self.settings_snap;
        let loopback_addr = format!("127.0.0.1:{}", snap.listen_port);
        let loopback_pwd = cx.global::<AppServices>().settings.temp_password();

        m3_elevated_card(&t)
            .flex_1()
            .min_w_0()
            .p_5()
            .gap_4()
                            .child(
                                h_flex()
                                    .justify_between()
                                    .items_center()
                                    .gap_3()
                                    .child(
                                        h_flex()
                                            .gap_3()
                                            .items_center()
                                            .min_w_0()
                                            .child(m3_icon_badge(
                                                LucideIcon::Cast,
                                                M3Tone::Tertiary,
                                                &t,
                                            ))
                                            .child(
                                                v_flex()
                                                    .min_w_0()
                                                    .child(
                                                        div()
                                                            .text_base()
                                                            .font_semibold()
                                                            .child("连接远程桌面"),
                                                    )
                                                    .child(
                                                        div()
                                                            .text_xs()
                                                            .text_color(t.on_surface_variant)
                                                            .child("输入 9 位设备码或局域网 IP 发起会话"),
                                                    ),
                                            ),
                                    )
                                    .child(
                                        Button::new("home-loopback-btn")
                                            .ghost()
                                            .small()
                                            .rounded(t.shape_full)
                                            .icon(Icon::new(LucideIcon::Play))
                                            .label("回环测试")
                                            .on_click(cx.listener(move |this, _, window, cx| {
                                                let addr = loopback_addr.clone();
                                                let pwd = loopback_pwd.clone();
                                                this.target_addr_input.update(cx, |i, cx| {
                                                    i.set_value(addr, window, cx);
                                                });
                                                this.target_pwd_input.update(cx, |i, cx| {
                                                    i.set_value(pwd, window, cx);
                                                });
                                                window.push_notification(
                                                    (
                                                        NotificationType::Info,
                                                        "已填入本机回环地址与临时密码，点击「立即连接」即可体验",
                                                    ),
                                                    cx,
                                                );
                                            })),
                                    ),
                            )
                            .child(
                                v_flex()
                                    .gap_3()
                                    .child(
                                        v_flex()
                                            .gap_1p5()
                                            .child(
                                                div()
                                                    .text_xs()
                                                    .font_medium()
                                                    .text_color(t.on_surface_variant)
                                                    .child("远程设备码 (9 位) 或 IP / IP:端口"),
                                            )
                                            .child(Input::new(&self.target_addr_input)),
                                    )
                                    .child(
                                        v_flex()
                                            .gap_1p5()
                                            .child(
                                                div()
                                                    .text_xs()
                                                    .font_medium()
                                                    .text_color(t.on_surface_variant)
                                                    .child("访问密码（同账号设备码可留空免密直连）"),
                                            )
                                            .child(
                                                Input::new(&self.target_pwd_input).mask_toggle(),
                                            ),
                                    ),
                            )
                            // M3 Filter Chips for Codec & Quality
                            .child(
                                v_flex()
                                    .gap_2()
                                    .child(
                                        h_flex()
                                            .flex_wrap()
                                            .items_center()
                                            .gap_1p5()
                                            .child(
                                                div()
                                                    .w_9()
                                                    .text_xs()
                                                    .font_medium()
                                                    .text_color(t.on_surface_variant)
                                                    .child("编码"),
                                            )
                                            .child(
                                                m3_filter_chip(
                                                    "quick-codec-auto",
                                                    "自动最优",
                                                    snap.auto_select_codec,
                                                    &t,
                                                )
                                                .on_click(cx.listener(|this, _, _, cx| {
                                                    cx.global::<AppServices>()
                                                        .settings
                                                        .update(|d| d.auto_select_codec = true);
                                                    this.sync_from_services(cx);
                                                    cx.notify();
                                                })),
                                            )
                                            .children(
                                                [
                                                    (VideoCodecType::Av1, "AV1"),
                                                    (VideoCodecType::Hevc, "H.265"),
                                                    (VideoCodecType::H264, "H.264"),
                                                    (VideoCodecType::TileDelta, "Tile"),
                                                ]
                                                .into_iter()
                                                .map(|(codec, label)| {
                                                    let active = !snap.auto_select_codec
                                                        && self.quick_codec == codec;
                                                    m3_filter_chip(
                                                        ("quick-codec", codec as u8 as usize),
                                                        label,
                                                        active,
                                                        &t,
                                                    )
                                                    .on_click(cx.listener(move |this, _, _, cx| {
                                                        this.quick_codec = codec;
                                                        cx.global::<AppServices>().settings.update(
                                                            |d| {
                                                                d.auto_select_codec = false;
                                                                d.preferred_codec = codec;
                                                            },
                                                        );
                                                        this.sync_from_services(cx);
                                                        cx.notify();
                                                    }))
                                                }),
                                            ),
                                    )
                                    .child(
                                        h_flex()
                                            .flex_wrap()
                                            .items_center()
                                            .gap_1p5()
                                            .child(
                                                div()
                                                    .w_9()
                                                    .text_xs()
                                                    .font_medium()
                                                    .text_color(t.on_surface_variant)
                                                    .child("画质"),
                                            )
                                            .children(
                                                [
                                                    QualityPreset::Smooth,
                                                    QualityPreset::Balanced,
                                                    QualityPreset::High,
                                                    QualityPreset::Ultra,
                                                ]
                                                .into_iter()
                                                .map(|q| {
                                                    let active = self.quick_quality == q;
                                                    m3_filter_chip(
                                                        ("quick-q", q as u8 as usize),
                                                        q.label_zh(),
                                                        active,
                                                        &t,
                                                    )
                                                    .on_click(cx.listener(move |this, _, _, cx| {
                                                        this.quick_quality = q;
                                                        cx.notify();
                                                    }))
                                                }),
                                            ),
                                    ),
                            )
                            .child(div().flex_1())
                            // Single Primary M3 Filled Pill CTA
                            .child(
                                Button::new("home-connect-btn")
                                    .primary()
                                    .h_10()
                                    .rounded(t.shape_full)
                                    .icon(Icon::new(LucideIcon::Plug))
                                    .label("立即连接")
                                    .on_click(cx.listener(|this, _, window, cx| {
                                        this.on_connect_clicked(window, cx);
                                    })),
                            )
            .into_any_element()
    }

    #[inline(never)]
    fn render_home_account_peers(&self, cx: &mut Context<Self>) -> Option<gpui_kit::AnyElement> {
        let services = cx.global::<AppServices>();
        let logged_in = services.settings.has_relay_service_configured()
            && services.settings.has_service_account_session();
        if !logged_in {
            return None;
        }
        let t = m3(cx);
        let mono_font = cx.theme().mono_font_family.clone();
        let account_peers: Vec<_> = self
            .rdv_status
            .account_peers
            .iter()
            .filter(|p| p.host_enabled)
            .cloned()
            .collect();
        let count = account_peers.len();

        Some(
            v_flex()
                .gap_3()
                        .child(
                            h_flex()
                                .justify_between()
                                .items_center()
                                .child(
                                    h_flex()
                                        .gap_2p5()
                                        .items_center()
                                        .child(
                                            div()
                                                .text_base()
                                                .font_semibold()
                                                .child("我的账号设备"),
                                        )
                                        .child(m3_status_pill(
                                            format!("{count} 台在线 · 免密直连"),
                                            M3Tone::Success,
                                            false,
                                            &t,
                                        )),
                                )
                                .child(
                                    Button::new("acct-peers-refresh")
                                        .small()
                                        .outline()
                                        .rounded(t.shape_full)
                                        .icon(Icon::new(LucideIcon::RefreshCw))
                                        .label("刷新设备")
                                        .on_click(|_, window, cx| {
                                            cx.global::<AppServices>()
                                                .rendezvous
                                                .refresh_account_peers();
                                            window.push_notification(
                                                (NotificationType::Info, "已刷新同账号在线设备"),
                                                cx,
                                            );
                                        }),
                                ),
                        )
                        .when(account_peers.is_empty(), |sec| {
                            sec.child(
                                m3_tonal_card(&t).p_5().child(
                                    h_flex()
                                        .gap_3()
                                        .items_center()
                                        .child(m3_icon_badge(
                                            LucideIcon::Laptop,
                                            M3Tone::Neutral,
                                            &t,
                                        ))
                                        .child(
                                            div()
                                                .text_sm()
                                                .text_color(t.on_surface_variant)
                                                .child("当前账号下暂无其他开启被控的在线设备。在其他电脑登录同一成员账号后将自动出现在此处。"),
                                        ),
                                ),
                            )
                        })
                        .when(!account_peers.is_empty(), |sec| {
                            sec.child(h_flex().flex_wrap().gap_3().children(
                                account_peers.into_iter().map(|peer| {
                                    let dev_id = peer.device_id.clone();
                                    let display = if peer.host_name.is_empty() {
                                        format_device_id_display(&peer.device_id)
                                    } else {
                                        peer.host_name.clone()
                                    };
                                    m3_tonal_card(&t)
                                        .id(SharedString::from(format!(
                                            "acct-peer:{}",
                                            peer.device_id
                                        )))
                                        .w_72()
                                        .p_4()
                                        .gap_3()
                                        .child(
                                            h_flex()
                                                .justify_between()
                                                .items_center()
                                                .gap_2()
                                                .child(
                                                    h_flex()
                                                        .gap_2()
                                                        .items_center()
                                                        .min_w_0()
                                                        .child(
                                                            Icon::new(LucideIcon::Laptop)
                                                                .small()
                                                                .text_color(t.primary),
                                                        )
                                                        .child(
                                                            div()
                                                                .text_sm()
                                                                .font_semibold()
                                                                .truncate()
                                                                .child(display),
                                                        ),
                                                )
                                                .child(m3_status_pill(
                                                    "免密",
                                                    M3Tone::Success,
                                                    true,
                                                    &t,
                                                )),
                                        )
                                        .child(
                                            h_flex()
                                                .justify_between()
                                                .items_center()
                                                .gap_2()
                                                .child(
                                                    div()
                                                        .text_xs()
                                                        .font_family(mono_font.clone())
                                                        .text_color(t.on_surface_variant)
                                                        .truncate()
                                                        .child(format!(
                                                            "{} · {}",
                                                            format_device_id_display(
                                                                &peer.device_id
                                                            ),
                                                            peer.nat_type.label_zh()
                                                        )),
                                                )
                                                .child(
                                                    Button::new(SharedString::from(format!(
                                                        "acct-conn:{}",
                                                        peer.device_id
                                                    )))
                                                    .secondary()
                                                    .small()
                                                    .rounded(t.shape_full)
                                                    .icon(Icon::new(LucideIcon::Play))
                                                    .label("直连")
                                                    .on_click(cx.listener(
                                                        move |this, _, window, cx| {
                                                            this.launch_remote_session(
                                                                &dev_id,
                                                                String::new(),
                                                                window,
                                                                cx,
                                                            );
                                                        },
                                                    )),
                                                ),
                                        )
                                }),
                            ))
                        })
                .into_any_element(),
        )
    }

    #[inline(never)]
    fn render_home_lan_peers(&self, cx: &mut Context<Self>) -> gpui_kit::AnyElement {
        let t = m3(cx);
        let mono_font = cx.theme().mono_font_family.clone();

        v_flex()
            .gap_3()
                    .child(
                        h_flex()
                            .justify_between()
                            .items_center()
                            .child(
                                h_flex()
                                    .gap_2p5()
                                    .items_center()
                                    .child(div().text_base().font_semibold().child("局域网设备"))
                                    .when(!self.lan_peers.is_empty(), |el| {
                                        el.child(m3_status_pill(
                                            format!("{} 台发现", self.lan_peers.len()),
                                            M3Tone::Neutral,
                                            false,
                                            &t,
                                        ))
                                    }),
                            )
                            .child(
                                Button::new("lan-scan-btn")
                                    .small()
                                    .outline()
                                    .rounded(t.shape_full)
                                    .icon(Icon::new(LucideIcon::Radar))
                                    .label("扫描局域网")
                                    .on_click(|_, window, cx| {
                                        cx.global::<AppServices>().lan_discovery.broadcast_now();
                                        window.push_notification(
                                            (NotificationType::Info, "已发送局域网 UDP 广播探测"),
                                            cx,
                                        );
                                    }),
                            ),
                    )
                    .when(self.lan_peers.is_empty(), |sec| {
                        sec.child(
                            m3_tonal_card(&t).p_5().child(
                                h_flex()
                                    .gap_3()
                                    .items_center()
                                    .child(m3_icon_badge(
                                        LucideIcon::Radar,
                                        M3Tone::Secondary,
                                        &t,
                                    ))
                                    .child(
                                        v_flex()
                                            .gap_0p5()
                                            .child(
                                                div()
                                                    .text_sm()
                                                    .font_medium()
                                                    .child("正在监听局域网设备广播…"),
                                            )
                                            .child(
                                                div()
                                                    .text_xs()
                                                    .text_color(t.on_surface_variant)
                                                    .child("同一局域网内运行 Nyan-Desk 的主机将自动显示在此处。"),
                                            ),
                                    ),
                            ),
                        )
                    })
                    .when(!self.lan_peers.is_empty(), |sec| {
                        sec.child(h_flex().flex_wrap().gap_3().children(
                            self.lan_peers.iter().map(|peer| {
                                let name = if peer.is_self {
                                    format!("{} (本机)", peer.host_name)
                                } else {
                                    peer.host_name.clone()
                                };
                                let addr_val = format!("{}:{}", peer.ip_address, peer.listen_port);
                                let addr_fill = addr_val.clone();
                                let is_self = peer.is_self;
                                m3_tonal_card(&t)
                                    .id(SharedString::from(format!("lan-peer:{}", peer.device_id)))
                                    .w_72()
                                    .p_4()
                                    .gap_3()
                                    .child(
                                        h_flex()
                                            .justify_between()
                                            .items_center()
                                            .gap_2()
                                            .child(
                                                h_flex()
                                                    .gap_2()
                                                    .items_center()
                                                    .min_w_0()
                                                    .child(
                                                        Icon::new(LucideIcon::Monitor)
                                                            .small()
                                                            .text_color(t.primary),
                                                    )
                                                    .child(
                                                        div()
                                                            .text_sm()
                                                            .font_semibold()
                                                            .truncate()
                                                            .child(name),
                                                    ),
                                            )
                                            .child(if peer.host_enabled {
                                                m3_status_pill("可连接", M3Tone::Success, true, &t)
                                            } else {
                                                m3_status_pill("仅主控", M3Tone::Neutral, false, &t)
                                            }),
                                    )
                                    .child(
                                        h_flex()
                                            .justify_between()
                                            .items_center()
                                            .gap_2()
                                            .child(
                                                div()
                                                    .text_xs()
                                                    .font_family(mono_font.clone())
                                                    .text_color(t.on_surface_variant)
                                                    .truncate()
                                                    .child(format!(
                                                        "{addr_val} · {} 屏",
                                                        peer.monitor_count
                                                    )),
                                            )
                                            .child(
                                                Button::new(SharedString::from(format!(
                                                    "lan-pick:{}",
                                                    peer.device_id
                                                )))
                                                .secondary()
                                                .small()
                                                .rounded(t.shape_full)
                                                .label("填入")
                                                .on_click(cx.listener(move |this, _, window, cx| {
                                                    let a = addr_fill.clone();
                                                    this.target_addr_input.update(cx, |i, cx| {
                                                        i.set_value(a, window, cx);
                                                    });
                                                    if is_self {
                                                        let tp = cx
                                                            .global::<AppServices>()
                                                            .settings
                                                            .temp_password();
                                                        this.target_pwd_input.update(cx, |i, cx| {
                                                            i.set_value(tp, window, cx);
                                                        });
                                                    }
                                                })),
                                            ),
                                    )
                            }),
                        ))
                    })
            .into_any_element()
    }

    #[inline(never)]
    fn render_home_recent_connections(&self, cx: &mut Context<Self>) -> gpui_kit::AnyElement {
        let t = m3(cx);
        let mono_font = cx.theme().mono_font_family.clone();
        let snap = &self.settings_snap;

        v_flex()
            .gap_3()
                    .child(
                        h_flex()
                            .gap_2p5()
                            .items_center()
                            .child(div().text_base().font_semibold().child("最近连接与收藏"))
                            .when(!snap.connections.is_empty(), |el| {
                                el.child(m3_status_pill(
                                    format!("{} 条记录", snap.connections.len()),
                                    M3Tone::Neutral,
                                    false,
                                    &t,
                                ))
                            }),
                    )
                    .when(snap.connections.is_empty(), |sec| {
                        sec.child(
                            m3_tonal_card(&t).p_5().child(
                                h_flex()
                                    .gap_3()
                                    .items_center()
                                    .child(m3_icon_badge(
                                        LucideIcon::Clock,
                                        M3Tone::Neutral,
                                        &t,
                                    ))
                                    .child(
                                        v_flex()
                                            .gap_0p5()
                                            .child(
                                                div()
                                                    .text_sm()
                                                    .font_medium()
                                                    .child("暂无历史连接记录"),
                                            )
                                            .child(
                                                div()
                                                    .text_xs()
                                                    .text_color(t.on_surface_variant)
                                                    .child("成功连接远端主机后将自动保存在此处，支持星标收藏快速复用。"),
                                            ),
                                    ),
                            ),
                        )
                    })
                    .when(!snap.connections.is_empty(), |sec| {
                        sec.child(h_flex().flex_wrap().gap_3().children(
                            snap.connections.iter().map(|rec| {
                                let title = if rec.alias.is_empty() {
                                    rec.host.clone()
                                } else {
                                    rec.alias.clone()
                                };
                                let addr = format!("{}:{}", rec.host, rec.port);
                                let addr_fill = addr.clone();
                                let h_fav = rec.host.clone();
                                let p_fav = rec.port;
                                let h_del = rec.host.clone();
                                let p_del = rec.port;
                                let time_str =
                                    DateTime::from_timestamp(rec.last_connected_secs, 0)
                                        .map(|dt| {
                                            dt.with_timezone(&Local)
                                                .format("%m-%d %H:%M")
                                                .to_string()
                                        })
                                        .unwrap_or_else(|| "最近".to_string());

                                m3_tonal_card(&t)
                                    .id(SharedString::from(format!("hist:{addr}")))
                                    .w_72()
                                    .p_4()
                                    .gap_3()
                                    .child(
                                        h_flex()
                                            .justify_between()
                                            .items_center()
                                            .gap_2()
                                            .child(
                                                div()
                                                    .text_sm()
                                                    .font_semibold()
                                                    .truncate()
                                                    .child(title),
                                            )
                                            .child(
                                                h_flex()
                                                    .gap_1()
                                                    .flex_shrink_0()
                                                    .child(
                                                        Button::new(SharedString::from(format!(
                                                            "fav:{addr}"
                                                        )))
                                                        .ghost()
                                                        .xsmall()
                                                        .rounded(t.shape_full)
                                                        .accessibility_label(if rec.favorite {
                                                            "取消收藏"
                                                        } else {
                                                            "收藏主机"
                                                        })
                                                        .icon(
                                                            Icon::new(if rec.favorite {
                                                                LucideIcon::StarFill
                                                            } else {
                                                                LucideIcon::Star
                                                            })
                                                            .when(rec.favorite, |ic| {
                                                                ic.text_color(t.warning)
                                                            }),
                                                        )
                                                        .tooltip(if rec.favorite {
                                                            "取消收藏"
                                                        } else {
                                                            "收藏此主机"
                                                        })
                                                        .on_click(cx.listener(
                                                            move |this, _, _, cx| {
                                                                cx.global::<AppServices>()
                                                                    .settings
                                                                    .toggle_favorite(&h_fav, p_fav);
                                                                this.sync_from_services(cx);
                                                                cx.notify();
                                                            },
                                                        )),
                                                    )
                                                    .child(
                                                        Button::new(SharedString::from(format!(
                                                            "del:{addr}"
                                                        )))
                                                        .ghost()
                                                        .xsmall()
                                                        .rounded(t.shape_full)
                                                        .accessibility_label("删除历史记录")
                                                        .icon(Icon::new(LucideIcon::Trash))
                                                        .tooltip("删除此记录")
                                                        .on_click(cx.listener(
                                                            move |this, _, _, cx| {
                                                                cx.global::<AppServices>()
                                                                    .settings
                                                                    .remove_connection(
                                                                        &h_del, p_del,
                                                                    );
                                                                this.sync_from_services(cx);
                                                                cx.notify();
                                                            },
                                                        )),
                                                    ),
                                            ),
                                    )
                                    .child(
                                        h_flex()
                                            .justify_between()
                                            .items_center()
                                            .gap_2()
                                            .child(
                                                div()
                                                    .text_xs()
                                                    .font_family(mono_font.clone())
                                                    .text_color(t.on_surface_variant)
                                                    .truncate()
                                                    .child(format!("{addr} · {time_str}")),
                                            )
                                            .child(
                                                Button::new(SharedString::from(format!(
                                                    "fill:{addr}"
                                                )))
                                                .secondary()
                                                .small()
                                                .rounded(t.shape_full)
                                                .label("填入")
                                                .on_click(cx.listener(move |this, _, window, cx| {
                                                    let a = addr_fill.clone();
                                                    this.target_addr_input.update(cx, |i, cx| {
                                                        i.set_value(a, window, cx);
                                                    });
                                                })),
                                            ),
                                    )
                            }),
                        ))
                    })
            .into_any_element()
    }

    #[inline(never)]
    fn render_sessions_page(&self, cx: &mut Context<Self>) -> gpui_kit::AnyElement {
        let t = m3(cx);
        let mono_font = cx.theme().mono_font_family.clone();
        let now_secs = Utc::now().timestamp();
        let active_count = self.active_sessions.len();

        v_flex()
            .w_full()
            .max_w(gpui_kit::rems(78.))
            .mx_auto()
            .px_7()
            .py_6()
            .gap_6()
            // M3 Top Headline Band
            .child(
                h_flex()
                    .w_full()
                    .justify_between()
                    .items_end()
                    .gap_4()
                    .child(
                        v_flex()
                            .gap_1()
                            .child(div().text_2xl().font_semibold().child("被控会话"))
                            .child(
                                div()
                                    .text_sm()
                                    .text_color(t.on_surface_variant)
                                    .child("实时监控接入本机的主控端、自适应码率遥测与细粒度权限开关。"),
                            ),
                    )
                    .child(if active_count > 0 {
                        m3_status_pill(
                            format!("{active_count} 个活动会话"),
                            M3Tone::Warning,
                            true,
                            &t,
                        )
                    } else {
                        m3_status_pill("当前空闲", M3Tone::Neutral, true, &t)
                    }),
            )
            // Rich M3 Empty State
            .when(self.active_sessions.is_empty(), |el| {
                el.child(
                    m3_elevated_card(&t)
                        .p_8()
                        .items_center()
                        .justify_center()
                        .gap_3()
                        .child(
                            h_flex()
                                .size_12()
                                .items_center()
                                .justify_center()
                                .rounded(t.shape_lg)
                                .bg(t.secondary_container)
                                .text_color(t.on_secondary_container)
                                .child(Icon::new(LucideIcon::Activity)),
                        )
                        .child(
                            div()
                                .text_base()
                                .font_semibold()
                                .child("暂无活动被控会话"),
                        )
                        .child(
                            div()
                                .text_sm()
                                .text_color(t.on_surface_variant)
                                .child("当其他设备连接到本机时，实时帧率、码率缩放、网络评级与独立权限控制将显示在此处。"),
                        ),
                )
            })
            // Active Session M3 Cards
            .children(self.active_sessions.iter().map(|s| {
                let dur = (now_secs - s.connected_at_secs).max(0);
                let sid = s.session_id;
                let perms = s.permissions;
                let transport_str = if s.udp_fec_active {
                    if s.fec_recovered_frames > 0 {
                        format!("{} + FEC({}修)", s.transport_label, s.fec_recovered_frames)
                    } else {
                        format!("{} + FEC", s.transport_label)
                    }
                } else {
                    s.transport_label.clone()
                };
                let net_tone = match s.network_grade {
                    nyan_session::NetworkQualityGrade::Excellent
                    | nyan_session::NetworkQualityGrade::Good => M3Tone::Success,
                    nyan_session::NetworkQualityGrade::Fair => M3Tone::Warning,
                    nyan_session::NetworkQualityGrade::Poor
                    | nyan_session::NetworkQualityGrade::Critical => M3Tone::Error,
                };
                let dur_str = if dur >= 3600 {
                    format!("{}h {}m", dur / 3600, (dur % 3600) / 60)
                } else if dur >= 60 {
                    format!("{}m {}s", dur / 60, dur % 60)
                } else {
                    format!("{dur}s")
                };

                let kpi_cell = |label: &'static str, value: String| {
                    v_flex()
                        .flex_1()
                        .min_w_0()
                        .gap_0p5()
                        .child(
                            div()
                                .text_xs()
                                .text_color(t.on_surface_variant)
                                .child(label),
                        )
                        .child(
                            div()
                                .text_sm()
                                .font_semibold()
                                .font_family(mono_font.clone())
                                .truncate()
                                .child(value),
                        )
                };

                m3_elevated_card(&t)
                    .id(("host-session-card", sid))
                    .p_5()
                    .gap_4()
                    .child(
                        h_flex()
                            .justify_between()
                            .items_center()
                            .gap_3()
                            .child(
                                h_flex()
                                    .gap_3()
                                    .items_center()
                                    .min_w_0()
                                    .child(m3_icon_badge(
                                        LucideIcon::Monitor,
                                        M3Tone::Primary,
                                        &t,
                                    ))
                                    .child(
                                        v_flex()
                                            .min_w_0()
                                            .gap_0p5()
                                            .child(
                                                div()
                                                    .text_base()
                                                    .font_semibold()
                                                    .truncate()
                                                    .child(s.client_name.clone()),
                                            )
                                            .child(
                                                div()
                                                    .text_xs()
                                                    .font_family(mono_font.clone())
                                                    .text_color(t.on_surface_variant)
                                                    .child(format!(
                                                        "{} · {} ({})",
                                                        s.peer_ip,
                                                        s.encoder_label,
                                                        s.active_backend
                                                    )),
                                            ),
                                    ),
                            )
                            .child(
                                h_flex()
                                    .gap_2()
                                    .items_center()
                                    .flex_shrink_0()
                                    .child(m3_status_pill(transport_str, M3Tone::Neutral, false, &t))
                                    .child(m3_status_pill(
                                        s.network_grade.label_zh(),
                                        net_tone,
                                        true,
                                        &t,
                                    ))
                                    .child(
                                        Button::new(("kick-session", sid))
                                            .danger()
                                            .small()
                                            .rounded(t.shape_full)
                                            .icon(Icon::new(LucideIcon::Power))
                                            .label("断开会话")
                                            .on_click(cx.listener(move |this, _, _, cx| {
                                                cx.global::<AppServices>()
                                                    .host_server
                                                    .disconnect_session(sid);
                                                this.sync_from_services(cx);
                                                cx.notify();
                                            })),
                                    ),
                            ),
                    )
                    // Structured M3 Telemetry KPI Strip
                    .child(
                        m3_inset_box(&t).px_4().py_3().child(
                            h_flex()
                                .gap_4()
                                .child(kpi_cell("帧率", format!("{} FPS", s.current_fps)))
                                .child(kpi_cell("实时码率", format!("{} kbps", s.current_bitrate_kbps)))
                                .child(kpi_cell(
                                    "画质与缩放",
                                    format!(
                                        "{} ({}% · {}%)",
                                        s.effective_quality.label_zh(),
                                        s.quality_level,
                                        (s.render_scale * 100.0).round() as u32
                                    ),
                                ))
                                .child(kpi_cell(
                                    "累计流量",
                                    format!(
                                        "↑{} ↓{}",
                                        format_traffic_bytes(s.bytes_sent),
                                        format_traffic_bytes(s.bytes_received)
                                    ),
                                ))
                                .child(kpi_cell("已连接", dur_str)),
                        ),
                    )
                    // Live Session Permissions Bar
                    .child(
                        h_flex()
                            .flex_wrap()
                            .gap_5()
                            .items_center()
                            .child(
                                div()
                                    .text_xs()
                                    .font_medium()
                                    .text_color(t.on_surface_variant)
                                    .child("实时权限"),
                            )
                            .child(
                                Switch::new(("sess-perm-input", sid))
                                    .label("键鼠控制")
                                    .checked(perms.allow_input)
                                    .on_change(cx.listener(move |this, on, _, cx| {
                                        let mut p = perms;
                                        p.allow_input = *on;
                                        cx.global::<AppServices>()
                                            .host_server
                                            .update_session_permissions(sid, p);
                                        this.sync_from_services(cx);
                                        cx.notify();
                                    })),
                            )
                            .child(
                                Switch::new(("sess-perm-clip", sid))
                                    .label("剪贴板")
                                    .checked(perms.allow_clipboard)
                                    .on_change(cx.listener(move |this, on, _, cx| {
                                        let mut p = perms;
                                        p.allow_clipboard = *on;
                                        cx.global::<AppServices>()
                                            .host_server
                                            .update_session_permissions(sid, p);
                                        this.sync_from_services(cx);
                                        cx.notify();
                                    })),
                            )
                            .child(
                                Switch::new(("sess-perm-file", sid))
                                    .label("文件传输")
                                    .checked(perms.allow_file_transfer)
                                    .on_change(cx.listener(move |this, on, _, cx| {
                                        let mut p = perms;
                                        p.allow_file_transfer = *on;
                                        cx.global::<AppServices>()
                                            .host_server
                                            .update_session_permissions(sid, p);
                                        this.sync_from_services(cx);
                                        cx.notify();
                                    })),
                            )
                            .child(
                                Switch::new(("sess-perm-audio", sid))
                                    .label("远程音频")
                                    .checked(perms.allow_audio)
                                    .on_change(cx.listener(move |this, on, _, cx| {
                                        let mut p = perms;
                                        p.allow_audio = *on;
                                        cx.global::<AppServices>()
                                            .host_server
                                            .update_session_permissions(sid, p);
                                        this.sync_from_services(cx);
                                        cx.notify();
                                    })),
                            ),
                    )
            }))
            .into_any_element()
    }

    #[inline(never)]
    fn render_settings_page(&self, cx: &mut Context<Self>) -> gpui_kit::AnyElement {
        let t = m3(cx);
        v_flex()
            .w_full()
            .max_w(gpui_kit::rems(78.))
            .mx_auto()
            .px_7()
            .py_6()
            .gap_5()
            // M3 Top Headline Band
            .child(
                v_flex()
                    .gap_1()
                    .child(div().text_2xl().font_semibold().child("设置"))
                    .child(
                        div()
                            .text_sm()
                            .text_color(t.on_surface_variant)
                            .child("自定义 Material You 外观、主机安全策略、低延迟编解码与中继互联服务。"),
                    ),
            )
            .child(self.render_settings_appearance_card(cx))
            .child(self.render_settings_security_card(cx))
            .child(self.render_settings_media_card(cx))
            .child(self.render_settings_relay_card(cx))
            .into_any_element()
    }

    #[inline(never)]
    fn render_settings_appearance_card(&self, cx: &mut Context<Self>) -> gpui_kit::AnyElement {
        let t = m3(cx);
        let snap = &self.settings_snap;
        let is_dark = t.is_dark;
        let setting_row = |title: &'static str, desc: String, right: gpui_kit::AnyElement| {
            m3_setting_row(&t, title, desc, right)
        };
        let section_header =
            |icon: LucideIcon, tone: M3Tone, title: &'static str, subtitle: &'static str| {
                m3_section_header(&t, icon, tone, title, subtitle)
            };

        m3_elevated_card(&t)
            .child(section_header(
                LucideIcon::Palette,
                M3Tone::Primary,
                "外观与 Material You",
                "遵循 Material Design 3 色调层级，所有主题变更实时生效",
            ))
                    .child(m3_divider(&t))
                    .child(setting_row(
                        "深浅色模式",
                        "选择跟随 Windows 系统外观，或手动锁定浅色 / 深色模式".to_string(),
                        m3_segmented_shell(&t)
                            .children(
                                [
                                    (ThemePreference::System, "跟随系统"),
                                    (ThemePreference::Light, "浅色"),
                                    (ThemePreference::Dark, "深色"),
                                ]
                                .into_iter()
                                .map(|(pref, label)| {
                                    let active = snap.theme == pref;
                                    m3_segment_option(
                                        ("set-theme", pref as usize),
                                        label,
                                        active,
                                        &t,
                                    )
                                    .on_click(cx.listener(
                                        move |this, _, window, cx| {
                                            this.set_theme_preference(pref, Some(window), cx);
                                        },
                                    ))
                                }),
                            )
                            .into_any_element(),
                    ))
                    .child(m3_divider(&t))
                    .child(setting_row(
                        "Material You 动态主题色",
                        "切换与 Nyan-Desk 全生态一致的 4 套 M3 色调种子（海洋蓝 / 喵紫 / 翠青 / 珊瑚粉）"
                            .to_string(),
                        h_flex()
                            .flex_wrap()
                            .gap_2()
                            .children(ThemeSeed::ALL.into_iter().map(|seed| {
                                let active = snap.theme_seed == seed;
                                let (swatch_primary, swatch_container, _) =
                                    seed_swatch_preview(seed, is_dark);
                                Button::new(("set-seed", seed as usize))
                                    .small()
                                    .rounded(t.shape_full)
                                    .toggled(active)
                                    .accessibility_label(format!(
                                        "选择 {} 主题色",
                                        seed.label_zh()
                                    ))
                                    .when(active, |b| b.secondary().font_medium())
                                    .when(!active, |b| b.outline())
                                    .on_click(cx.listener(move |this, _, window, cx| {
                                        this.set_theme_seed(seed, Some(window), cx);
                                    }))
                                    .child(
                                        h_flex()
                                            .gap_1p5()
                                            .items_center()
                                            .child(
                                                h_flex()
                                                    .size_4()
                                                    .items_center()
                                                    .justify_center()
                                                    .rounded(t.shape_full)
                                                    .bg(swatch_container)
                                                    .border_1()
                                                    .border_color(swatch_primary.opacity(0.6))
                                                    .child(
                                                        div()
                                                            .size_2()
                                                            .rounded(t.shape_full)
                                                            .bg(swatch_primary),
                                                    ),
                                            )
                                            .child(seed.label_zh())
                                            .when(active, |el| {
                                                el.child(Icon::new(LucideIcon::Check).xsmall())
                                            }),
                                    )
                            }))
                            .into_any_element(),
                    ))
            .into_any_element()
    }

    #[inline(never)]
    fn render_settings_security_card(&self, cx: &mut Context<Self>) -> gpui_kit::AnyElement {
        let t = m3(cx);
        let snap = &self.settings_snap;
        let services = cx.global::<AppServices>();
        let has_unatt = services.settings.has_unattended_password();
        let fp_full = services.settings.host_identity_fingerprint();
        let fp_preview: String = fp_full.chars().take(23).collect();
        let setting_row = |title: &'static str, desc: String, right: gpui_kit::AnyElement| {
            m3_setting_row(&t, title, desc, right)
        };
        let section_header =
            |icon: LucideIcon, tone: M3Tone, title: &'static str, subtitle: &'static str| {
                m3_section_header(&t, icon, tone, title, subtitle)
            };

        m3_elevated_card(&t)
            .child(section_header(
                LucideIcon::ShieldCheck,
                M3Tone::Success,
                "安全与被控接入",
                "控制本机监听端口、无人值守访问密码与主机身份验签",
            ))
                    .child(m3_divider(&t))
                    .child(setting_row(
                        "TCP 监听端口",
                        "本机作为被控端接收直连的端口号（默认 19527）".to_string(),
                        h_flex()
                            .gap_2()
                            .items_center()
                            .child(div().w_24().child(Input::new(&self.listen_port_input).small()))
                            .child(
                                Button::new("set-port-save")
                                    .small()
                                    .secondary()
                                    .rounded(t.shape_full)
                                    .label("应用")
                                    .on_click(cx.listener(|this, _, window, cx| {
                                        let raw =
                                            this.listen_port_input.read(cx).value().to_string();
                                        if let Ok(port) = raw.trim().parse::<u16>() {
                                            if port >= 1024 {
                                                let svc = cx.global::<AppServices>();
                                                svc.settings.update(|d| d.listen_port = port);
                                                svc.host_server.notify_config_changed();
                                                this.sync_from_services(cx);
                                                window.push_notification(
                                                    (
                                                        NotificationType::Success,
                                                        SharedString::from(format!(
                                                            "监听端口已更新为 {port}"
                                                        )),
                                                    ),
                                                    cx,
                                                );
                                                cx.notify();
                                                return;
                                            }
                                        }
                                        window.push_notification(
                                            (
                                                NotificationType::Warning,
                                                "请输入 1024–65535 之间的端口号",
                                            ),
                                            cx,
                                        );
                                    })),
                            )
                            .into_any_element(),
                    ))
                    .child(m3_divider(&t))
                    .child(setting_row(
                        "无人值守固定密码",
                        if has_unatt {
                            "已设置（PBKDF2-HMAC-SHA256 10,000 轮安全存储）".to_string()
                        } else {
                            "未设置，仅允许使用临时随机密码或同账号直连".to_string()
                        },
                        h_flex()
                            .gap_2()
                            .child(
                                Button::new("set-unatt-btn")
                                    .small()
                                    .secondary()
                                    .rounded(t.shape_full)
                                    .icon(Icon::new(LucideIcon::KeyRound))
                                    .label("设置固定密码…")
                                    .on_click(cx.listener(|this, _, window, cx| {
                                        this.open_unattended_password_dialog(window, cx);
                                    })),
                            )
                            .when(has_unatt, |el| {
                                el.child(
                                    Button::new("clear-unatt-btn")
                                        .ghost()
                                        .small()
                                        .rounded(t.shape_full)
                                        .label("清除")
                                        .on_click(cx.listener(|this, _, window, cx| {
                                            cx.global::<AppServices>()
                                                .settings
                                                .clear_unattended_password();
                                            this.sync_from_services(cx);
                                            window.push_notification(
                                                (NotificationType::Info, "已清除无人值守固定密码"),
                                                cx,
                                            );
                                            cx.notify();
                                        })),
                                )
                            })
                            .into_any_element(),
                    ))
                    .child(m3_divider(&t))
                    .child(setting_row(
                        "主机身份签名与 TOFU 防劫持",
                        format!("本机 ECDSA-P256 指纹：{fp_preview}…"),
                        h_flex()
                            .gap_2()
                            .child(
                                Button::new("copy-fp-btn")
                                    .small()
                                    .outline()
                                    .rounded(t.shape_full)
                                    .icon(Icon::new(LucideIcon::FingerprintPattern))
                                    .label("复制指纹")
                                    .on_click(move |_, window, cx| {
                                        cx.write_to_clipboard(ClipboardItem::new_string(
                                            fp_full.clone(),
                                        ));
                                        window.push_notification(
                                            (
                                                NotificationType::Success,
                                                "已复制本机 ECDSA-P256 长期身份指纹",
                                            ),
                                            cx,
                                        );
                                    }),
                            )
                            .child(
                                Button::new("clear-tofu-btn")
                                    .ghost()
                                    .small()
                                    .rounded(t.shape_full)
                                    .label("清除受信任主机")
                                    .on_click(cx.listener(|this, _, window, cx| {
                                        cx.global::<AppServices>().settings.clear_trusted_hosts();
                                        this.sync_from_services(cx);
                                        window.push_notification(
                                            (
                                                NotificationType::Info,
                                                "已清除全部 TOFU 受信任主机指纹缓存",
                                            ),
                                            cx,
                                        );
                                        cx.notify();
                                    })),
                            )
                            .into_any_element(),
                    ))
                    .child(m3_divider(&t))
                    .child(setting_row(
                        "接入前弹窗人工确认",
                        "开启后，密码验证通过仍需本机手动点击「允许接入」".to_string(),
                        Switch::new("set-approval-sw")
                            .checked(snap.require_approval)
                            .accessibility_label("接入前弹窗人工确认")
                            .on_change(cx.listener(|this, on, _, cx| {
                                cx.global::<AppServices>()
                                    .settings
                                    .update(|d| d.require_approval = *on);
                                this.sync_from_services(cx);
                                cx.notify();
                            }))
                            .into_any_element(),
                    ))
            .into_any_element()
    }

    #[inline(never)]
    fn render_settings_media_card(&self, cx: &mut Context<Self>) -> gpui_kit::AnyElement {
        let t = m3(cx);
        let snap = &self.settings_snap;
        let setting_row = |title: &'static str, desc: String, right: gpui_kit::AnyElement| {
            m3_setting_row(&t, title, desc, right)
        };
        let section_header =
            |icon: LucideIcon, tone: M3Tone, title: &'static str, subtitle: &'static str| {
                m3_section_header(&t, icon, tone, title, subtitle)
            };
        let hw = probe_hardware_video_caps();
        let mut enc_list = vec!["H.264"];
        if hw.hevc_hw_encode {
            enc_list.insert(0, "H.265");
        }
        if hw.av1_hw_encode {
            enc_list.insert(0, "AV1");
        }
        let mut dec_list = vec!["H.264"];
        if hw.hevc_decode {
            dec_list.insert(0, "H.265");
        }
        if hw.av1_decode {
            dec_list.insert(0, "AV1");
        }
        let cap_summary = format!(
            "自动按 AV1 > H.265 > H.264 协商最优硬件管线（本机编码：{} · 解码：{}）",
            enc_list.join("/"),
            dec_list.join("/")
        );

        m3_elevated_card(&t)
            .child(section_header(
                LucideIcon::SlidersHorizontal,
                M3Tone::Tertiary,
                "画质、编解码与外设",
                "硬件加速编码策略、自适应降质、4:4:4 静帧清晰度与音频剪贴板",
            ))
                    .child(m3_divider(&t))
                    .child(setting_row(
                        "默认视频编码策略",
                        cap_summary,
                        m3_segmented_shell(&t)
                            .child(
                                m3_segment_option(
                                    "set-codec-auto",
                                    "自动最优",
                                    snap.auto_select_codec,
                                    &t,
                                )
                                .on_click(cx.listener(|this, _, _, cx| {
                                    cx.global::<AppServices>()
                                        .settings
                                        .update(|d| d.auto_select_codec = true);
                                    this.sync_from_services(cx);
                                    cx.notify();
                                })),
                            )
                            .children(
                                [
                                    (VideoCodecType::Av1, "AV1"),
                                    (VideoCodecType::Hevc, "H.265"),
                                    (VideoCodecType::H264, "H.264"),
                                    (VideoCodecType::TileDelta, "Tile"),
                                ]
                                .into_iter()
                                .map(|(codec, label)| {
                                    let active =
                                        !snap.auto_select_codec && snap.preferred_codec == codec;
                                    m3_segment_option(
                                        ("set-codec", codec as u8 as usize),
                                        label,
                                        active,
                                        &t,
                                    )
                                    .on_click(cx.listener(move |this, _, _, cx| {
                                        this.quick_codec = codec;
                                        cx.global::<AppServices>().settings.update(|d| {
                                            d.auto_select_codec = false;
                                            d.preferred_codec = codec;
                                        });
                                        this.sync_from_services(cx);
                                        cx.notify();
                                    }))
                                }),
                            )
                            .into_any_element(),
                    ))
                    .child(m3_divider(&t))
                    .child(setting_row(
                        "动态画质调节（弱网保延时与帧率）",
                        "网络变差时自动下调码率、QP 与多级分辨率缩放；网络恢复后自动回升清晰度"
                            .to_string(),
                        m3_segmented_shell(&t)
                            .children(
                                [
                                    DynamicQualityMode::Balanced,
                                    DynamicQualityMode::LatencyFirst,
                                    DynamicQualityMode::Off,
                                ]
                                .into_iter()
                                .map(|mode| {
                                    let active = snap.dynamic_quality_mode == mode;
                                    m3_segment_option(
                                        ("set-dq-mode", mode as u8 as usize),
                                        mode.label_zh(),
                                        active,
                                        &t,
                                    )
                                    .on_click(cx.listener(move |this, _, _, cx| {
                                        cx.global::<AppServices>()
                                            .settings
                                            .update(|d| d.dynamic_quality_mode = mode);
                                        this.sync_from_services(cx);
                                        cx.notify();
                                    }))
                                }),
                            )
                            .into_any_element(),
                    ))
                    .child(m3_divider(&t))
                    .child(setting_row(
                        "静止画面 4:4:4 清晰补帧 (Hybrid)",
                        "画面停止变动约 260ms 后自动补发一帧 4:4:4 无损文字/高画质静帧，消除 4:2:0 红蓝文字发虚"
                            .to_string(),
                        Switch::new("set-hybrid-still-sw")
                            .checked(snap.hybrid_still_enabled)
                            .accessibility_label("静止画面 4:4:4 清晰补帧")
                            .on_change(cx.listener(|this, on, _, cx| {
                                cx.global::<AppServices>()
                                    .settings
                                    .update(|d| d.hybrid_still_enabled = *on);
                                this.sync_from_services(cx);
                                cx.notify();
                            }))
                            .into_any_element(),
                    ))
                    .child(m3_divider(&t))
                    .child(setting_row(
                        "优先 H.265 4:4:4 色度 (Win↔Win)",
                        if hw.hevc_444_encode {
                            "本机 GPU 支持 H.265 4:4:4 硬件编码，开启后在双方支持时动态流也保持全色度清晰"
                                .to_string()
                        } else {
                            "本机 GPU 仅支持 4:2:0 编码（作为主控端时可向支持 4:4:4 的远端请求全色度流）"
                                .to_string()
                        },
                        Switch::new("set-hevc444-sw")
                            .checked(snap.prefer_hevc_444)
                            .accessibility_label("优先 H.265 4:4:4 色度")
                            .on_change(cx.listener(|this, on, _, cx| {
                                cx.global::<AppServices>()
                                    .settings
                                    .update(|d| d.prefer_hevc_444 = *on);
                                this.sync_from_services(cx);
                                cx.notify();
                            }))
                            .into_any_element(),
                    ))
                    .child(m3_divider(&t))
                    .child(setting_row(
                        "P2P UDP 零队头阻塞 + RS-FEC 抗丢包",
                        "在 P2P UDP 直连下将视频/音频通过无序数据报 + GF(256) 柯西里德-所罗门前向纠错发送，丢包无需重传等待"
                            .to_string(),
                        Switch::new("set-udp-fec-sw")
                            .checked(snap.udp_fec_datagrams_enabled)
                            .accessibility_label("P2P UDP 零队头阻塞与 RS-FEC")
                            .on_change(cx.listener(|this, on, _, cx| {
                                cx.global::<AppServices>()
                                    .settings
                                    .update(|d| d.udp_fec_datagrams_enabled = *on);
                                this.sync_from_services(cx);
                                cx.notify();
                            }))
                            .into_any_element(),
                    ))
                    .child(m3_divider(&t))
                    .child(setting_row(
                        "屏幕捕获引擎",
                        "DXGI Desktop Duplication 支持 D3D11 GPU 零拷贝直通硬编与脏矩形传递，不可用时自动回退至 GDI"
                            .to_string(),
                        m3_segmented_shell(&t)
                            .child(
                                m3_segment_option(
                                    "set-cap-dxgi",
                                    "自动 (DXGI 优先)",
                                    snap.capture_backend == CapturePreference::AutoDxgi,
                                    &t,
                                )
                                .on_click(cx.listener(|this, _, _, cx| {
                                    cx.global::<AppServices>()
                                        .settings
                                        .update(|d| d.capture_backend = CapturePreference::AutoDxgi);
                                    this.sync_from_services(cx);
                                    cx.notify();
                                })),
                            )
                            .child(
                                m3_segment_option(
                                    "set-cap-gdi",
                                    "强制 GDI",
                                    snap.capture_backend == CapturePreference::ForceGdi,
                                    &t,
                                )
                                .on_click(cx.listener(|this, _, _, cx| {
                                    cx.global::<AppServices>()
                                        .settings
                                        .update(|d| d.capture_backend = CapturePreference::ForceGdi);
                                    this.sync_from_services(cx);
                                    cx.notify();
                                })),
                            )
                            .into_any_element(),
                    ))
                    .child(m3_divider(&t))
                    .child(setting_row(
                        "默认目标帧率",
                        "主控端连接时请求的默认最大帧率（支持最高 120 FPS，ABR 优先保障低延迟和帧率）"
                            .to_string(),
                        m3_segmented_shell(&t)
                            .children([15u8, 30, 60, 90, 120].into_iter().map(|fps| {
                                let active = snap.target_fps == fps;
                                m3_segment_option(
                                    ("set-fps", fps as usize),
                                    format!("{fps} FPS"),
                                    active,
                                    &t,
                                )
                                .on_click(cx.listener(move |this, _, _, cx| {
                                    cx.global::<AppServices>()
                                        .settings
                                        .update(|d| d.target_fps = fps);
                                    this.sync_from_services(cx);
                                    cx.notify();
                                }))
                            }))
                            .into_any_element(),
                    ))
                    .child(m3_divider(&t))
                    .child(setting_row(
                        "启用远程音频转发",
                        "通过 WASAPI 环回采集，默认采用动态码率 Opus (16–48 kbps + FEC + DTX)"
                            .to_string(),
                        Switch::new("set-audio-sw")
                            .checked(snap.audio_enabled)
                            .accessibility_label("启用远程音频转发")
                            .on_change(cx.listener(|this, on, _, cx| {
                                cx.global::<AppServices>()
                                    .settings
                                    .update(|d| d.audio_enabled = *on);
                                this.sync_from_services(cx);
                                cx.notify();
                            }))
                            .into_any_element(),
                    ))
                    .child(m3_divider(&t))
                    .child(setting_row(
                        "默认音频编码器",
                        "Opus 在低带宽下自动缩放到 16–32 kbps 并支持丢包隐藏 (PLC)".to_string(),
                        m3_segmented_shell(&t)
                            .child(
                                m3_segment_option(
                                    "set-aud-opus",
                                    "Opus (推荐)",
                                    snap.preferred_audio_codec == AudioCodecType::Opus,
                                    &t,
                                )
                                .on_click(cx.listener(|this, _, _, cx| {
                                    cx.global::<AppServices>().settings.update(|d| {
                                        d.preferred_audio_codec = AudioCodecType::Opus
                                    });
                                    this.sync_from_services(cx);
                                    cx.notify();
                                })),
                            )
                            .child(
                                m3_segment_option(
                                    "set-aud-adpcm",
                                    "IMA-ADPCM",
                                    snap.preferred_audio_codec == AudioCodecType::ImaAdpcm,
                                    &t,
                                )
                                .on_click(cx.listener(|this, _, _, cx| {
                                    cx.global::<AppServices>().settings.update(|d| {
                                        d.preferred_audio_codec = AudioCodecType::ImaAdpcm
                                    });
                                    this.sync_from_services(cx);
                                    cx.notify();
                                })),
                            )
                            .into_any_element(),
                    ))
                    .child(m3_divider(&t))
                    .child(setting_row(
                        "启用双向剪贴板同步",
                        "主控端与被控端之间自动同步文本剪贴板内容".to_string(),
                        Switch::new("set-clip-sw")
                            .checked(snap.clipboard_sync_enabled)
                            .accessibility_label("启用双向剪贴板同步")
                            .on_change(cx.listener(|this, on, _, cx| {
                                cx.global::<AppServices>()
                                    .settings
                                    .update(|d| d.clipboard_sync_enabled = *on);
                                this.sync_from_services(cx);
                                cx.notify();
                            }))
                            .into_any_element(),
                    ))
                    .child(m3_divider(&t))
                    .child(setting_row(
                        "局域网设备自动发现",
                        "通过 UDP 45819 广播自动发现在线 Nyan-Desk 设备".to_string(),
                        Switch::new("set-lan-sw")
                            .checked(snap.lan_discovery_enabled)
                            .accessibility_label("局域网设备自动发现")
                            .on_change(cx.listener(|this, on, _, cx| {
                                cx.global::<AppServices>()
                                    .settings
                                    .update(|d| d.lan_discovery_enabled = *on);
                                this.sync_from_services(cx);
                                cx.notify();
                            }))
                            .into_any_element(),
                    ))
            .into_any_element()
    }

    #[inline(never)]
    fn render_settings_relay_card(&self, cx: &mut Context<Self>) -> gpui_kit::AnyElement {
        let t = m3(cx);
        let snap = &self.settings_snap;
        let services = cx.global::<AppServices>();
        let show_acct = services.settings.has_relay_service_configured();
        let logged_in = show_acct && services.settings.has_service_account_session();
        let setting_row = |title: &'static str, desc: String, right: gpui_kit::AnyElement| {
            m3_setting_row(&t, title, desc, right)
        };
        let section_header =
            |icon: LucideIcon, tone: M3Tone, title: &'static str, subtitle: &'static str| {
                m3_section_header(&t, icon, tone, title, subtitle)
            };

        m3_elevated_card(&t)
            .child(section_header(
                LucideIcon::Globe,
                M3Tone::Secondary,
                "中继与 P2P 打洞服务",
                "连接自建 Nyan-Desk-Service 实现跨网 9 位设备码打洞直连与平滑中继",
            ))
                    .child(m3_divider(&t))
                    .child(setting_row(
                        "启用 Nyan-Desk-Service 跨网互联",
                        "开启后将本机 9 位设备码注册到自建 Rust 服务端，支持 IPv6/IPv4 P2P 与平滑限速中继"
                            .to_string(),
                        Switch::new("set-svc-enable")
                            .checked(snap.service_enabled)
                            .accessibility_label("启用跨网互联")
                            .on_change(cx.listener(|this, on, _, cx| {
                                let svc = cx.global::<AppServices>();
                                svc.settings.update(|d| d.service_enabled = *on);
                                svc.rendezvous.reconfigure();
                                this.sync_from_services(cx);
                                cx.notify();
                            }))
                            .into_any_element(),
                    ))
                    .child(m3_divider(&t))
                    .child(setting_row(
                        "服务器地址与端口",
                        "部署 Nyan-Desk-Service 的 IP/域名及信令/中继端口（默认 19528 / 19530）"
                            .to_string(),
                        h_flex()
                            .gap_2()
                            .items_center()
                            .child(div().w_48().child(Input::new(&self.svc_host_input).small()))
                            .child(
                                div()
                                    .w_20()
                                    .child(Input::new(&self.svc_signal_port_input).small()),
                            )
                            .child(
                                div()
                                    .w_20()
                                    .child(Input::new(&self.svc_relay_port_input).small()),
                            )
                            .child(
                                Button::new("set-svc-save")
                                    .small()
                                    .secondary()
                                    .rounded(t.shape_full)
                                    .label("保存应用")
                                    .on_click(cx.listener(|this, _, window, cx| {
                                        this.save_relay_settings(window, cx);
                                    })),
                            )
                            .into_any_element(),
                    ))
                    .child(m3_divider(&t))
                    .child(setting_row(
                        "优先尝试 IPv6/IPv4 P2P UDP 打洞直连",
                        "使用延迟感知拥塞控制与 Token-Bucket 发包平滑的可靠 UDP；打洞失败自动回退中继"
                            .to_string(),
                        Switch::new("set-p2p-sw")
                            .checked(snap.prefer_p2p_punch)
                            .accessibility_label("优先 P2P UDP 打洞")
                            .on_change(cx.listener(|this, on, _, cx| {
                                cx.global::<AppServices>()
                                    .settings
                                    .update(|d| d.prefer_p2p_punch = *on);
                                this.sync_from_services(cx);
                                cx.notify();
                            }))
                            .into_any_element(),
                    ))
                    .child(m3_divider(&t))
                    .child(setting_row(
                        "信令 TLS 1.3 加密与证书指纹固定",
                        "开启后使用 rustls TLS 1.3；填写 SHA-256 指纹将严格校验防劫持".to_string(),
                        h_flex()
                            .gap_2()
                            .items_center()
                            .child(
                                Switch::new("set-tls-sw")
                                    .checked(snap.service_use_tls)
                                    .accessibility_label("信令 TLS 1.3")
                                    .on_change(cx.listener(|this, on, _, cx| {
                                        let svc = cx.global::<AppServices>();
                                        svc.settings.update(|d| d.service_use_tls = *on);
                                        svc.rendezvous.reconfigure();
                                        this.sync_from_services(cx);
                                        cx.notify();
                                    })),
                            )
                            .child(div().w_56().child(Input::new(&self.svc_tls_fp_input).small()))
                            .child(
                                Button::new("set-tls-save")
                                    .small()
                                    .secondary()
                                    .rounded(t.shape_full)
                                    .label("应用")
                                    .on_click(cx.listener(|this, _, window, cx| {
                                        this.save_relay_settings(window, cx);
                                    })),
                            )
                            .into_any_element(),
                    ))
                    .when(show_acct, |card| {
                        card.child(m3_divider(&t)).child(setting_row(
                            "中继服务成员账号",
                            if logged_in {
                                format!(
                                    "已登录普通成员：{} (@{}) · 本机设备已归属至该成员",
                                    if snap.service_account_display_name.is_empty() {
                                        &snap.service_account_username
                                    } else {
                                        &snap.service_account_display_name
                                    },
                                    snap.service_account_username
                                )
                            } else {
                                "连接中继服务器需登录普通成员账号（管理员账号仅限 Web 后台）"
                                    .to_string()
                            },
                            Button::new("set-acct-btn")
                                .small()
                                .rounded(t.shape_full)
                                .when(!logged_in, |b| b.primary())
                                .when(logged_in, |b| b.secondary())
                                .icon(Icon::new(if logged_in {
                                    LucideIcon::UserCheck
                                } else {
                                    LucideIcon::User
                                }))
                                .label(if logged_in {
                                    "账号管理…"
                                } else {
                                    "登录成员账号…"
                                })
                                .on_click(cx.listener(|this, _, window, cx| {
                                    this.open_account_login_dialog(window, cx);
                                }))
                                .into_any_element(),
                        ))
                    })
            .into_any_element()
    }

    #[inline(never)]
    fn render_about_page(&self, cx: &mut Context<Self>) -> gpui_kit::AnyElement {
        let t = m3(cx);

        let feature_card = |icon: LucideIcon, tone: M3Tone, title: &'static str, body: &'static str| {
            m3_tonal_card(&t)
                .flex_1()
                .min_w_0()
                .p_5()
                .gap_3()
                .child(
                    h_flex()
                        .gap_3()
                        .items_center()
                        .child(m3_icon_badge(icon, tone, &t))
                        .child(div().text_sm().font_semibold().child(title)),
                )
                .child(
                    div()
                        .text_xs()
                        .text_color(t.on_surface_variant)
                        .child(body),
                )
        };

        v_flex()
            .w_full()
            .max_w(gpui_kit::rems(78.))
            .mx_auto()
            .px_7()
            .py_6()
            .gap_5()
            // M3 Brand Identity Hero Card
            .child(
                m3_elevated_card(&t)
                    .p_6()
                    .gap_5()
                    .child(
                        h_flex()
                            .gap_4()
                            .items_center()
                            .child(
                                h_flex()
                                    .size_16()
                                    .flex_shrink_0()
                                    .items_center()
                                    .justify_center()
                                    .rounded(t.shape_lg)
                                    .bg(t.primary_container.opacity(if t.is_dark { 0.35 } else { 0.5 }))
                                    .child(
                                        img(brand_icon_128())
                                            .size_12()
                                            .object_fit(ObjectFit::Contain),
                                    ),
                            )
                            .child(
                                v_flex()
                                    .gap_1()
                                    .min_w_0()
                                    .child(
                                        h_flex()
                                            .gap_2p5()
                                            .items_center()
                                            .child(
                                                div()
                                                    .text_2xl()
                                                    .font_bold()
                                                    .child("Nyan-Desk"),
                                            )
                                            .child(m3_status_pill(
                                                concat!("v", env!("CARGO_PKG_VERSION"), " · Material 3"),
                                                M3Tone::Primary,
                                                false,
                                                &t,
                                            )),
                                    )
                                    .child(
                                        div()
                                            .text_sm()
                                            .text_color(t.on_surface_variant)
                                            .child("基于纯 Rust + GPUI Kit (GPUI Fast D3D11 DynamicTexture) + Nyan-Desk-Core 跨端协议/编解码核心构建的高帧率低延迟远程桌面。"),
                                    ),
                            ),
                    )
                    .child(m3_divider(&t))
                    .child(
                        h_flex()
                            .flex_wrap()
                            .gap_2()
                            .child(m3_assist_chip("NyanWire v2", &t))
                            .child(m3_assist_chip("AV1 / H.265 / H.264 GPU 零拷贝", &t))
                            .child(m3_assist_chip("Hybrid 4:4:4 静帧无损", &t))
                            .child(m3_assist_chip("ABR + DRS 动态缩放", &t))
                            .child(m3_assist_chip("Opus 16–48 kbps FEC", &t))
                            .child(m3_assist_chip("Zero-HoL UDP + Cauchy RS-FEC", &t))
                            .child(m3_assist_chip("ECDSA-P256 TOFU", &t))
                            .child(m3_assist_chip("AES-256-GCM", &t)),
                    ),
            )
            // 2x2 M3 Architecture Feature Grid
            .child(
                v_flex()
                    .gap_4()
                    .child(
                        h_flex()
                            .items_stretch()
                            .gap_4()
                            .child(feature_card(
                                LucideIcon::Gauge,
                                M3Tone::Primary,
                                "闭环自适应码率 (ABR + DRS)",
                                "基于 200ms NetworkFeedback 遥测与排队延时 (RTT − minRTT)，在低带宽下优先调节码率与启用 0.75× / 0.5× 动态分辨率缩放，最大限度保持流畅帧率与低操作延时。",
                            ))
                            .child(feature_card(
                                LucideIcon::Layers,
                                M3Tone::Tertiary,
                                "4 级严格 QoS 队列调度",
                                "Critical（控制/输入）> Audio > Video > Bulk（文件传输），大文件传输与视频背压彻底隔离，高刷指针移动自动合并以减少抖动。",
                            )),
                    )
                    .child(
                        h_flex()
                            .items_stretch()
                            .gap_4()
                            .child(feature_card(
                                LucideIcon::Zap,
                                M3Tone::Success,
                                "D3D11 零拷贝 GPU 渲染",
                                "借助 GPUI Fast 原生 D3D11 DynamicTexture 直接上传 BGRA8 帧与 Tile-Delta 脏矩形局部区域，最高支持 120 FPS 低开销流畅呈现。",
                            ))
                            .child(feature_card(
                                LucideIcon::Lock,
                                M3Tone::Secondary,
                                "端到端安全与桌面快捷键",
                                "全链路采用 ECDH-P256 密钥交换与 AES-256-GCM 加密，配合 ECDSA-P256 TOFU 防劫持。远程会话窗口按 F11 或 Ctrl + Alt + F 随时切换全屏。",
                            )),
                    ),
            )
            .into_any_element()
    }
}

#[inline(never)]
fn m3_setting_row(
    t: &M3Tokens,
    title: &'static str,
    desc: String,
    right: gpui_kit::AnyElement,
) -> gpui_kit::AnyElement {
    h_flex()
        .w_full()
        .justify_between()
        .items_center()
        .gap_5()
        .px_5()
        .py_3p5()
        .child(
            v_flex()
                .flex_1()
                .min_w_0()
                .gap_0p5()
                .child(div().text_sm().font_medium().child(title))
                .child(
                    div()
                        .text_xs()
                        .text_color(t.on_surface_variant)
                        .child(desc),
                ),
        )
        .child(right)
        .into_any_element()
}

#[inline(never)]
fn m3_section_header(
    t: &M3Tokens,
    icon: LucideIcon,
    tone: M3Tone,
    title: &'static str,
    subtitle: &'static str,
) -> gpui_kit::AnyElement {
    h_flex()
        .w_full()
        .px_5()
        .pt_4()
        .pb_3()
        .gap_3()
        .items_center()
        .child(m3_icon_badge(icon, tone, t))
        .child(
            v_flex()
                .min_w_0()
                .child(div().text_base().font_semibold().child(title))
                .child(
                    div()
                        .text_xs()
                        .text_color(t.on_surface_variant)
                        .child(subtitle),
                ),
        )
        .into_any_element()
}

fn parse_host_port(raw: &str, default_port: u16) -> (String, u16) {
    let trimmed = raw.trim();
    if let Some(rest) = trimmed.strip_prefix('[') {
        if let Some(end) = rest.find(']') {
            let host = rest[..end].trim().to_string();
            let port = rest[end + 1..]
                .strip_prefix(':')
                .and_then(|p| p.parse::<u16>().ok())
                .filter(|&p| p > 0)
                .unwrap_or(default_port);
            return (host, port);
        }
    }
    if let Some(first) = trimmed.find(':') {
        if Some(first) == trimmed.rfind(':') {
            if let Ok(port) = trimmed[first + 1..].parse::<u16>() {
                if port > 0 {
                    return (trimmed[..first].trim().to_string(), port);
                }
            }
        }
    }
    (trimmed.to_string(), default_port)
}

impl Render for MainWindow {
    fn render(&mut self, _window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        let t = m3(cx);
        let active_count = self.active_sessions.len();
        let (status_label, status_tone) = if active_count > 0 {
            (format!("正在被控 ({active_count})"), M3Tone::Warning)
        } else if self.host_status.listening {
            (
                format!("在线监听 :{}", self.host_status.listen_port),
                M3Tone::Success,
            )
        } else {
            ("被控已暂停".to_string(), M3Tone::Neutral)
        };

        let services = cx.global::<AppServices>();
        let show_acct = services.settings.has_relay_service_configured();
        let logged_in = show_acct && services.settings.has_service_account_session();
        let acct_label = if logged_in {
            if self.settings_snap.service_account_display_name.is_empty() {
                self.settings_snap.service_account_username.clone()
            } else {
                self.settings_snap.service_account_display_name.clone()
            }
        } else {
            "登录成员账号…".to_string()
        };

        let is_dark = t.is_dark;
        let current_seed = self.settings_snap.theme_seed;
        let collapsed = self.sidebar_collapsed;

        let sidebar_header = if collapsed {
            h_flex()
                .w_full()
                .justify_center()
                .py_1()
                .child(
                    img(brand_icon_64())
                        .size_7()
                        .object_fit(ObjectFit::Contain),
                )
                .into_any_element()
        } else {
            h_flex()
                .w_full()
                .items_center()
                .gap_3()
                .px_1p5()
                .py_1()
                .child(
                    img(brand_icon_64())
                        .size_9()
                        .object_fit(ObjectFit::Contain),
                )
                .child(
                    v_flex()
                        .min_w_0()
                        .child(div().text_sm().font_bold().truncate().child("Nyan-Desk"))
                        .child(
                            div()
                                .text_xs()
                                .text_color(t.on_surface_variant)
                                .truncate()
                                .child(concat!("远程桌面 · v", env!("CARGO_PKG_VERSION"))),
                        ),
                )
                .into_any_element()
        };

        let sidebar_footer = if collapsed {
            v_flex()
                .w_full()
                .items_center()
                .gap_1()
                .child(
                    Button::new("sidebar-theme-toggle")
                        .ghost()
                        .small()
                        .rounded(t.shape_full)
                        .accessibility_label("切换深浅色主题")
                        .icon(Icon::new(if is_dark {
                            LucideIcon::Sun
                        } else {
                            LucideIcon::Moon
                        }))
                        .tooltip(if is_dark {
                            "切换到浅色主题"
                        } else {
                            "切换到深色主题"
                        })
                        .on_click(cx.listener(move |this, _, window, cx| {
                            let next = if is_dark {
                                ThemePreference::Light
                            } else {
                                ThemePreference::Dark
                            };
                            this.set_theme_preference(next, Some(window), cx);
                        })),
                )
                .into_any_element()
        } else {
            v_flex()
                .w_full()
                .p_3()
                .gap_2()
                .bg(t.surface_container)
                .border_1()
                .border_color(t.outline_variant.opacity(0.35))
                .rounded(t.shape_lg)
                .child(
                    h_flex()
                        .w_full()
                        .justify_between()
                        .items_center()
                        .child(
                            h_flex()
                                .gap_1p5()
                                .items_center()
                                .child(
                                    div()
                                        .size_2()
                                        .rounded(t.shape_full)
                                        .bg(t.primary),
                                )
                                .child(
                                    div()
                                        .text_xs()
                                        .font_medium()
                                        .text_color(t.on_surface)
                                        .child(format!("{} · {}", current_seed.label_zh(), if is_dark { "深色" } else { "浅色" })),
                                ),
                        )
                        .child(
                            h_flex()
                                .gap_1()
                                .child(
                                    Button::new("sidebar-seed-cycle")
                                        .ghost()
                                        .xsmall()
                                        .rounded(t.shape_full)
                                        .accessibility_label("切换 Material You 主题色")
                                        .icon(Icon::new(LucideIcon::Palette))
                                        .tooltip("切换 Material You 主题色")
                                        .on_click(cx.listener(move |this, _, window, cx| {
                                            this.set_theme_seed(
                                                current_seed.next(),
                                                Some(window),
                                                cx,
                                            );
                                        })),
                                )
                                .child(
                                    Button::new("sidebar-theme-toggle")
                                        .ghost()
                                        .xsmall()
                                        .rounded(t.shape_full)
                                        .accessibility_label("切换深浅色主题")
                                        .icon(Icon::new(if is_dark {
                                            LucideIcon::Sun
                                        } else {
                                            LucideIcon::Moon
                                        }))
                                        .tooltip(if is_dark {
                                            "切换到浅色主题"
                                        } else {
                                            "切换到深色主题"
                                        })
                                        .on_click(cx.listener(move |this, _, window, cx| {
                                            let next = if is_dark {
                                                ThemePreference::Light
                                            } else {
                                                ThemePreference::Dark
                                            };
                                            this.set_theme_preference(next, Some(window), cx);
                                        })),
                                ),
                        ),
                )
                .child(
                    div()
                        .text_xs()
                        .text_color(t.on_surface_variant)
                        .truncate()
                        .child("Rust · GPUI Fast · Material 3"),
                )
                .into_any_element()
        };

        let nav_pill_radius = t.shape_full;
        let session_badge_bg = if self.page == NavPage::Sessions {
            t.primary
        } else {
            t.warning_container
        };
        let session_badge_fg = if self.page == NavPage::Sessions {
            t.on_primary
        } else {
            t.on_warning_container
        };

        v_flex()
            .id("nyan-main-window")
            .size_full()
            .bg(t.surface)
            .text_color(t.on_surface)
            // Custom M3 Window TitleBar
            .child(
                TitleBar::new().child(
                    h_flex()
                        .w_full()
                        .justify_between()
                        .items_center()
                        .pr_3()
                        .child(
                            h_flex()
                                .gap_2()
                                .items_center()
                                .child(
                                    SidebarToggleButton::new()
                                        .collapsed(collapsed)
                                        .accessibility_label(if collapsed {
                                            "展开导航抽屉"
                                        } else {
                                            "折叠为图标导航栏"
                                        })
                                        .on_click(cx.listener(|this, _, _, cx| {
                                            this.set_sidebar_collapsed(!this.sidebar_collapsed, cx);
                                        })),
                                )
                                .child(
                                    div()
                                        .text_sm()
                                        .font_semibold()
                                        .text_color(t.on_surface)
                                        .child("Nyan-Desk"),
                                )
                                .child(m3_status_pill(status_label, status_tone, true, &t)),
                        )
                        .when(show_acct, |el| {
                            el.child(
                                Button::new("title-account-btn")
                                    .xsmall()
                                    .rounded(t.shape_full)
                                    .when(!logged_in, |b| b.secondary())
                                    .when(logged_in, |b| b.ghost())
                                    .icon(Icon::new(if logged_in {
                                        LucideIcon::UserCheck
                                    } else {
                                        LucideIcon::User
                                    }))
                                    .label(acct_label)
                                    .on_click(cx.listener(|this, _, window, cx| {
                                        this.open_account_login_dialog(window, cx);
                                    })),
                            )
                        }),
                ),
            )
            // Main workspace row: M3 Navigation Drawer / Rail + Tonal Surface Canvas
            .child(
                h_flex()
                    .items_stretch()
                    .flex_1()
                    .min_h_0()
                    .child(
                        Sidebar::new("app-sidebar")
                            .collapsible(SidebarCollapsible::Icon)
                            .collapsed(collapsed)
                            .header(sidebar_header)
                            .child(
                                SidebarGroup::new("工作区").child(
                                    SidebarMenu::new()
                                        .child(
                                            SidebarMenuItem::new("远程控制")
                                                .id("nav-home")
                                                .icon(Icon::new(LucideIcon::Monitor))
                                                .active(self.page == NavPage::Home)
                                                .rounded(nav_pill_radius)
                                                .px_3()
                                                .min_h_9()
                                                .on_click(cx.listener(|this, _, _, cx| {
                                                    this.navigate_to(NavPage::Home, cx);
                                                })),
                                        )
                                        .child(
                                            SidebarMenuItem::new("被控会话")
                                                .id("nav-sessions")
                                                .icon(Icon::new(LucideIcon::Activity))
                                                .active(self.page == NavPage::Sessions)
                                                .rounded(nav_pill_radius)
                                                .px_3()
                                                .min_h_9()
                                                .when(active_count > 0, |item| {
                                                    item.suffix(move |_, _| {
                                                        h_flex()
                                                            .px_2()
                                                            .py_0p5()
                                                            .rounded(nav_pill_radius)
                                                            .bg(session_badge_bg)
                                                            .text_color(session_badge_fg)
                                                            .text_xs()
                                                            .font_semibold()
                                                            .child(active_count.to_string())
                                                    })
                                                })
                                                .on_click(cx.listener(|this, _, _, cx| {
                                                    this.navigate_to(NavPage::Sessions, cx);
                                                })),
                                        )
                                        .child(
                                            SidebarMenuItem::new("设置")
                                                .id("nav-settings")
                                                .icon(Icon::new(LucideIcon::Settings))
                                                .active(self.page == NavPage::Settings)
                                                .rounded(nav_pill_radius)
                                                .px_3()
                                                .min_h_9()
                                                .on_click(cx.listener(|this, _, _, cx| {
                                                    this.navigate_to(NavPage::Settings, cx);
                                                })),
                                        )
                                        .child(
                                            SidebarMenuItem::new("关于")
                                                .id("nav-about")
                                                .icon(Icon::new(LucideIcon::Info))
                                                .active(self.page == NavPage::About)
                                                .rounded(nav_pill_radius)
                                                .px_3()
                                                .min_h_9()
                                                .on_click(cx.listener(|this, _, _, cx| {
                                                    this.navigate_to(NavPage::About, cx);
                                                })),
                                        ),
                                ),
                            )
                            .footer(sidebar_footer),
                    )
                    .child(
                        div()
                            .id("main-content-scroll")
                            .flex_1()
                            .min_w_0()
                            .min_h_0()
                            .bg(t.surface)
                            .overflow_y_scrollbar()
                            .child(match self.page {
                                NavPage::Home => self.render_home_page(cx),
                                NavPage::Sessions => self.render_sessions_page(cx),
                                NavPage::Settings => self.render_settings_page(cx),
                                NavPage::About => self.render_about_page(cx),
                            }),
                    ),
            )
    }
}
