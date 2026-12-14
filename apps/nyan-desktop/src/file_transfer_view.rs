//! Dual-pane local/remote file browser and SHA-256 verified transfer queue.

use crate::runtime::format_traffic_bytes;
use gpui_kit::assets::IconName as LucideIcon;
use gpui_kit::base::StyledExt as _;
use gpui_kit::component::{
    button::{Button, ButtonVariants as _},
    h_flex,
    input::{Input, InputEvent, InputState},
    notification::NotificationType,
    progress::Progress,
    scroll::ScrollableElement as _,
    tag::Tag,
    v_flex, ActiveTheme as _, Icon, Sizable as _, WindowExt as _,
};
use gpui_kit::{
    div, prelude::FluentBuilder as _, AppContext as _, Context, Entity, InteractiveElement as _,
    IntoElement, ParentElement as _, Render, SharedString, StatefulInteractiveElement as _,
    Styled as _, Subscription, Window,
};
use nyan_session::{FileUiEvent, RemoteClientSession};
use nyan_transport::{FileTransferManager, TransferDirection, TransferProgress};
use nyan_wire::RemoteFileEntry;
use std::path::PathBuf;

pub struct FileTransferView {
    session: RemoteClientSession,
    local_path: String,
    local_parent: String,
    local_entries: Vec<RemoteFileEntry>,
    selected_local: Option<String>,
    local_path_input: Entity<InputState>,

    remote_path: String,
    remote_parent: String,
    remote_entries: Vec<RemoteFileEntry>,
    selected_remote: Option<String>,
    remote_path_input: Entity<InputState>,
    new_folder_input: Entity<InputState>,

    transfers: Vec<TransferProgress>,
    _subscriptions: Vec<Subscription>,
}

impl FileTransferView {
    pub fn new(
        session: RemoteClientSession,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) -> Self {
        let desktop = dirs::desktop_dir()
            .unwrap_or_else(|| PathBuf::from("C:\\"))
            .to_string_lossy()
            .into_owned();

        let local_path_input =
            cx.new(|cx| InputState::new(window, cx).placeholder("输入本地目录路径后回车..."));
        let remote_path_input =
            cx.new(|cx| InputState::new(window, cx).placeholder("远端路径（留空显示磁盘）..."));
        let new_folder_input =
            cx.new(|cx| InputState::new(window, cx).placeholder("新建远端文件夹名称..."));

        let sub_local = cx.subscribe_in(&local_path_input, window, |this, state, ev, window, cx| {
            if matches!(ev, InputEvent::PressEnter { .. }) {
                let p = state.read(cx).value().to_string();
                this.load_local_dir(&p, window, cx);
            }
        });
        let sub_remote =
            cx.subscribe_in(&remote_path_input, window, |this, state, ev, _, cx| {
                if matches!(ev, InputEvent::PressEnter { .. }) {
                    let p = state.read(cx).value().trim().to_string();
                    this.session.request_remote_list(p);
                }
            });

        let mut view = Self {
            session: session.clone(),
            local_path: String::new(),
            local_parent: String::new(),
            local_entries: Vec::new(),
            selected_local: None,
            local_path_input,
            remote_path: String::new(),
            remote_parent: String::new(),
            remote_entries: Vec::new(),
            selected_remote: None,
            remote_path_input,
            new_folder_input,
            transfers: Vec::new(),
            _subscriptions: vec![sub_local, sub_remote],
        };

        view.load_local_dir(&desktop, window, cx);
        session.request_remote_list(String::new());
        view
    }

    pub fn load_local_dir(&mut self, path: &str, window: &mut Window, cx: &mut Context<Self>) {
        let resp = FileTransferManager::list_local_directory(0, path);
        if !resp.ok {
            window.push_notification(
                (
                    NotificationType::Error,
                    SharedString::from(format!("读取本地目录失败: {}", resp.error)),
                ),
                cx,
            );
            return;
        }
        self.local_path = resp.current_path.clone();
        self.local_parent = resp.parent_path;
        self.local_entries = resp.entries;
        self.selected_local = None;
        let cur = self.local_path.clone();
        self.local_path_input.update(cx, |inp, cx| {
            inp.set_value(cur, window, cx);
        });
        cx.notify();
    }

    /// Consumes queued file events from `RemoteClientSession` (called by parent session window poller).
    pub fn drain_session_events(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        let events = self.session.take_file_events();
        if events.is_empty() {
            return;
        }
        for ev in events {
            match ev {
                FileUiEvent::RemoteList(resp) => {
                    if resp.ok {
                        self.remote_path = resp.current_path.clone();
                        self.remote_parent = resp.parent_path;
                        self.remote_entries = resp.entries;
                        self.selected_remote = None;
                        let cur = self.remote_path.clone();
                        self.remote_path_input.update(cx, |inp, cx| {
                            inp.set_value(cur, window, cx);
                        });
                    } else {
                        window.push_notification(
                            (
                                NotificationType::Error,
                                SharedString::from(format!("读取远端目录失败: {}", resp.error)),
                            ),
                            cx,
                        );
                    }
                }
                FileUiEvent::RemoteMkdirResult { ok, error } => {
                    if ok {
                        window.push_notification(
                            (NotificationType::Success, "远端文件夹创建成功"),
                            cx,
                        );
                        self.session.request_remote_list(self.remote_path.clone());
                    } else if !error.is_empty() {
                        window.push_notification(
                            (NotificationType::Error, SharedString::from(error)),
                            cx,
                        );
                    }
                }
                FileUiEvent::Progress(prog) => {
                    let finished_ok = prog.finished && prog.ok;
                    let finished_err = if prog.finished && !prog.ok {
                        Some(prog.error.clone())
                    } else {
                        None
                    };
                    if let Some(existing) = self
                        .transfers
                        .iter_mut()
                        .find(|t| t.transfer_id == prog.transfer_id)
                    {
                        *existing = prog;
                    } else {
                        self.transfers.insert(0, prog);
                        self.transfers.truncate(32);
                    }
                    if finished_ok {
                        let lp = self.local_path.clone();
                        self.load_local_dir(&lp, window, cx);
                        self.session.request_remote_list(self.remote_path.clone());
                    } else if let Some(err) = finished_err {
                        window.push_notification(
                            (
                                NotificationType::Warning,
                                SharedString::from(format!("传输终止: {err}")),
                            ),
                            cx,
                        );
                    }
                }
            }
        }
        cx.notify();
    }

    fn upload_selected(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        let Some(sel) = self.selected_local.clone() else {
            window.push_notification((NotificationType::Warning, "请先选择一个本地文件"), cx);
            return;
        };
        let path = PathBuf::from(&sel);
        if path.is_dir() {
            self.load_local_dir(&sel, window, cx);
            return;
        }
        self.session.start_upload(path, self.remote_path.clone());
        window.push_notification((NotificationType::Info, "已加入上传队列（SHA-256 校验）"), cx);
    }

    fn download_selected(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        let Some(sel) = self.selected_remote.clone() else {
            window.push_notification((NotificationType::Warning, "请先选择一个远端文件"), cx);
            return;
        };
        if let Some(entry) = self.remote_entries.iter().find(|e| e.full_path == sel) {
            if entry.is_dir {
                self.session.request_remote_list(sel);
                return;
            }
            let save_path = PathBuf::from(&self.local_path).join(&entry.name);
            self.session.start_download(sel, save_path);
            window.push_notification((NotificationType::Info, "已开始下载文件"), cx);
        }
    }

    fn create_remote_dir(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        let name = self.new_folder_input.read(cx).value().trim().to_string();
        if self.remote_path.is_empty() {
            window.push_notification((NotificationType::Warning, "请先进入远端盘符或目录"), cx);
            return;
        }
        if name.is_empty() {
            window.push_notification((NotificationType::Warning, "请输入文件夹名称"), cx);
            return;
        }
        self.session
            .request_remote_mkdir(self.remote_path.clone(), name);
        self.new_folder_input.update(cx, |inp, cx| {
            inp.set_value(String::new(), window, cx);
        });
    }
}

impl Render for FileTransferView {
    fn render(&mut self, _window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        let border = cx.theme().border;
        let bg = cx.theme().background;
        let card_bg = cx.theme().secondary;
        let fg = cx.theme().foreground;
        let muted_fg = cx.theme().muted_foreground;
        let accent_bg = cx.theme().accent;
        let radius = cx.theme().radius;

        v_flex()
            .size_full()
            .gap_3()
            .p_3()
            .bg(bg)
            .text_color(fg)
            // Dual-pane browser
            .child(
                h_flex()
                    .items_stretch()
                    .flex_1()
                    .min_h_0()
                    .gap_3()
                    // Left: Local pane
                    .child(
                        v_flex()
                            .flex_1()
                            .min_w_0()
                            .min_h_0()
                            .gap_2()
                            .p_3()
                            .bg(card_bg)
                            .border_1()
                            .border_color(border)
                            .rounded(radius)
                            .child(
                                h_flex()
                                    .justify_between()
                                    .gap_2()
                                    .child(div().text_sm().font_semibold().child("本机文件"))
                                    .child(
                                        h_flex()
                                            .gap_1()
                                            .child(
                                                Button::new("ft-local-up")
                                                    .ghost()
                                                    .small()
                                                    .icon(Icon::new(LucideIcon::ArrowUp))
                                                    .tooltip("上级目录")
                                                    .on_click(cx.listener(|this, _, window, cx| {
                                                        let p = this.local_parent.clone();
                                                        this.load_local_dir(&p, window, cx);
                                                    })),
                                            )
                                            .child(
                                                Button::new("ft-local-desktop")
                                                    .ghost()
                                                    .small()
                                                    .label("桌面")
                                                    .on_click(cx.listener(|this, _, window, cx| {
                                                        let d = dirs::desktop_dir()
                                                            .unwrap_or_else(|| PathBuf::from("C:\\"))
                                                            .to_string_lossy()
                                                            .into_owned();
                                                        this.load_local_dir(&d, window, cx);
                                                    })),
                                            )
                                            .child(
                                                Button::new("ft-upload-btn")
                                                    .primary()
                                                    .small()
                                                    .icon(Icon::new(LucideIcon::Upload))
                                                    .label("上传")
                                                    .on_click(cx.listener(|this, _, window, cx| {
                                                        this.upload_selected(window, cx);
                                                    })),
                                            ),
                                    ),
                            )
                            .child(Input::new(&self.local_path_input).small())
                            .child(
                                v_flex()
                                    .id("ft-local-list")
                                    .flex_1()
                                    .min_h_0()
                                    .gap_1()
                                    .overflow_y_scrollbar()
                                    .children(self.local_entries.iter().map(|entry| {
                                        let is_sel =
                                            self.selected_local.as_deref() == Some(&entry.full_path);
                                        let path_click = entry.full_path.clone();
                                        let is_dir = entry.is_dir;
                                        let size_str = if is_dir {
                                            "文件夹".to_string()
                                        } else {
                                            format_traffic_bytes(entry.size.max(0) as u64)
                                        };
                                        h_flex()
                                            .id(SharedString::from(format!("loc:{}", entry.full_path)))
                                            .px_2()
                                            .py_1()
                                            .gap_2()
                                            .rounded(radius)
                                            .when(is_sel, |el| el.bg(accent_bg))
                                            .hover(|el| el.bg(accent_bg))
                                            .on_click(cx.listener(move |this, ev: &gpui_kit::ClickEvent, window, cx| {
                                                if ev.click_count() >= 2 {
                                                    if is_dir {
                                                        this.load_local_dir(&path_click, window, cx);
                                                    } else {
                                                        this.selected_local = Some(path_click.clone());
                                                        this.upload_selected(window, cx);
                                                    }
                                                } else {
                                                    this.selected_local = Some(path_click.clone());
                                                    cx.notify();
                                                }
                                            }))
                                            .child(
                                                Icon::new(if is_dir {
                                                    LucideIcon::Folder
                                                } else {
                                                    LucideIcon::HardDrive
                                                })
                                                .small(),
                                            )
                                            .child(
                                                div()
                                                    .flex_1()
                                                    .min_w_0()
                                                    .truncate()
                                                    .text_sm()
                                                    .child(entry.name.clone()),
                                            )
                                            .child(
                                                div()
                                                    .text_xs()
                                                    .text_color(muted_fg)
                                                    .child(size_str),
                                            )
                                    })),
                            ),
                    )
                    // Right: Remote pane
                    .child(
                        v_flex()
                            .flex_1()
                            .min_w_0()
                            .min_h_0()
                            .gap_2()
                            .p_3()
                            .bg(card_bg)
                            .border_1()
                            .border_color(border)
                            .rounded(radius)
                            .child(
                                h_flex()
                                    .justify_between()
                                    .gap_2()
                                    .child(div().text_sm().font_semibold().child("远端文件"))
                                    .child(
                                        h_flex()
                                            .gap_1()
                                            .child(
                                                Button::new("ft-remote-up")
                                                    .ghost()
                                                    .small()
                                                    .icon(Icon::new(LucideIcon::ArrowUp))
                                                    .tooltip("上级目录")
                                                    .on_click(cx.listener(|this, _, _, _| {
                                                        this.session.request_remote_list(
                                                            this.remote_parent.clone(),
                                                        );
                                                    })),
                                            )
                                            .child(
                                                Button::new("ft-remote-refresh")
                                                    .ghost()
                                                    .small()
                                                    .icon(Icon::new(LucideIcon::RefreshCw))
                                                    .tooltip("刷新远端目录")
                                                    .on_click(cx.listener(|this, _, _, _| {
                                                        this.session.request_remote_list(
                                                            this.remote_path.clone(),
                                                        );
                                                    })),
                                            )
                                            .child(
                                                Button::new("ft-download-btn")
                                                    .primary()
                                                    .small()
                                                    .icon(Icon::new(LucideIcon::Download))
                                                    .label("下载")
                                                    .on_click(cx.listener(|this, _, window, cx| {
                                                        this.download_selected(window, cx);
                                                    })),
                                            ),
                                    ),
                            )
                            .child(Input::new(&self.remote_path_input).small())
                            .child(
                                h_flex()
                                    .gap_1()
                                    .child(
                                        div()
                                            .flex_1()
                                            .child(Input::new(&self.new_folder_input).small()),
                                    )
                                    .child(
                                        Button::new("ft-mkdir-btn")
                                            .small()
                                            .icon(Icon::new(LucideIcon::FolderPlus))
                                            .label("新建")
                                            .on_click(cx.listener(|this, _, window, cx| {
                                                this.create_remote_dir(window, cx);
                                            })),
                                    ),
                            )
                            .child(
                                v_flex()
                                    .id("ft-remote-list")
                                    .flex_1()
                                    .min_h_0()
                                    .gap_1()
                                    .overflow_y_scrollbar()
                                    .children(self.remote_entries.iter().map(|entry| {
                                        let is_sel = self.selected_remote.as_deref()
                                            == Some(&entry.full_path);
                                        let path_click = entry.full_path.clone();
                                        let is_dir = entry.is_dir;
                                        let size_str = if is_dir {
                                            "文件夹".to_string()
                                        } else {
                                            format_traffic_bytes(entry.size.max(0) as u64)
                                        };
                                        h_flex()
                                            .id(SharedString::from(format!("rem:{}", entry.full_path)))
                                            .px_2()
                                            .py_1()
                                            .gap_2()
                                            .rounded(radius)
                                            .when(is_sel, |el| el.bg(accent_bg))
                                            .hover(|el| el.bg(accent_bg))
                                            .on_click(cx.listener(move |this, ev: &gpui_kit::ClickEvent, window, cx| {
                                                if ev.click_count() >= 2 {
                                                    if is_dir {
                                                        this.session.request_remote_list(path_click.clone());
                                                    } else {
                                                        this.selected_remote = Some(path_click.clone());
                                                        this.download_selected(window, cx);
                                                    }
                                                } else {
                                                    this.selected_remote = Some(path_click.clone());
                                                    cx.notify();
                                                }
                                            }))
                                            .child(
                                                Icon::new(if is_dir {
                                                    LucideIcon::Folder
                                                } else {
                                                    LucideIcon::HardDrive
                                                })
                                                .small(),
                                            )
                                            .child(
                                                div()
                                                    .flex_1()
                                                    .min_w_0()
                                                    .truncate()
                                                    .text_sm()
                                                    .child(entry.name.clone()),
                                            )
                                            .child(
                                                div()
                                                    .text_xs()
                                                    .text_color(muted_fg)
                                                    .child(size_str),
                                            )
                                    })),
                            ),
                    ),
            )
            // Bottom: Transfer Queue
            .child(
                v_flex()
                    .h_40()
                    .gap_2()
                    .p_3()
                    .bg(card_bg)
                    .border_1()
                    .border_color(border)
                    .rounded(radius)
                    .child(
                        h_flex()
                            .justify_between()
                            .child(div().text_sm().font_semibold().child("传输队列"))
                            .child(
                                div()
                                    .text_xs()
                                    .text_color(muted_fg)
                                    .child("SHA-256 校验 · Bulk 队列自动限速不卡画面"),
                            ),
                    )
                    .child(
                        v_flex()
                            .id("ft-transfer-queue")
                            .flex_1()
                            .min_h_0()
                            .gap_2()
                            .overflow_y_scrollbar()
                            .when(self.transfers.is_empty(), |el| {
                                el.child(
                                    div()
                                        .text_xs()
                                        .text_color(muted_fg)
                                        .child("暂无进行中或已完成的传输任务"),
                                )
                            })
                            .children(self.transfers.iter().map(|t| {
                                let pct = if t.total_bytes > 0 {
                                    ((t.bytes_done as f64 / t.total_bytes as f64) * 100.0)
                                        .clamp(0.0, 100.0) as f32
                                } else if t.finished && t.ok {
                                    100.0
                                } else {
                                    0.0
                                };
                                let dir_tag = match t.direction {
                                    TransferDirection::Upload => Tag::info().small().child("上传"),
                                    TransferDirection::Download => {
                                        Tag::primary().small().child("下载")
                                    }
                                };
                                let status_str = if t.finished {
                                    if t.ok {
                                        "已完成".to_string()
                                    } else {
                                        format!("失败: {}", t.error)
                                    }
                                } else {
                                    format!("{pct:.0}%")
                                };
                                let tid = t.transfer_id;
                                h_flex()
                                    .id(("ft-item", tid))
                                    .gap_2()
                                    .items_center()
                                    .child(dir_tag)
                                    .child(
                                        div()
                                            .flex_1()
                                            .min_w_0()
                                            .truncate()
                                            .text_xs()
                                            .child(t.file_name.clone()),
                                    )
                                    .child(
                                        div().w_32().child(
                                            Progress::new(("ft-prog", tid)).value(pct).small(),
                                        ),
                                    )
                                    .child(
                                        div()
                                            .w_24()
                                            .text_xs()
                                            .text_color(muted_fg)
                                            .child(status_str),
                                    )
                                    .when(!t.finished, |el| {
                                        el.child(
                                            Button::new(("ft-cancel", tid))
                                                .ghost()
                                                .xsmall()
                                                .label("取消")
                                                .on_click(cx.listener(move |this, _, _, _| {
                                                    this.session.cancel_transfer(tid);
                                                })),
                                        )
                                    })
                            })),
                    ),
            )
    }
}
