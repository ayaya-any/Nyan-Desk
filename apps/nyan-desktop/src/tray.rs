//! Windows system tray icon (`tray-icon` + `muda`) embedded with the Nyan-Desk brand icon.

use muda::{Menu, MenuEvent, MenuId, MenuItem, PredefinedMenuItem};
use tray_icon::{Icon as TrayIconImage, TrayIcon, TrayIconBuilder};

const TRAY_PNG_BYTES: &[u8] = include_bytes!("../../../assets/nyan_desktop_32.png");

pub struct AppTray {
    _tray: TrayIcon,
    pub show_id: MenuId,
    pub copy_id: MenuId,
    pub quit_id: MenuId,
}

impl AppTray {
    pub fn try_create() -> Option<Self> {
        let img = image::load_from_memory(TRAY_PNG_BYTES).ok()?.to_rgba8();
        let (w, h) = img.dimensions();
        let icon = TrayIconImage::from_rgba(img.into_raw(), w, h).ok()?;

        let menu = Menu::new();
        let show_item = MenuItem::new("打开主界面", true, None);
        let copy_item = MenuItem::new("复制本机地址与临时密码", true, None);
        let quit_item = MenuItem::new("退出 Nyan-Desk", true, None);
        let show_id = show_item.id().clone();
        let copy_id = copy_item.id().clone();
        let quit_id = quit_item.id().clone();

        let _ = menu.append(&show_item);
        let _ = menu.append(&copy_item);
        let _ = menu.append(&PredefinedMenuItem::separator());
        let _ = menu.append(&quit_item);

        let tray = TrayIconBuilder::new()
            .with_tooltip("Nyan-Desk 远程桌面")
            .with_icon(icon)
            .with_menu(Box::new(menu))
            .build()
            .ok()?;

        Some(Self {
            _tray: tray,
            show_id,
            copy_id,
            quit_id,
        })
    }

    pub fn poll_menu_event(&self) -> Option<TrayAction> {
        if let Ok(ev) = MenuEvent::receiver().try_recv() {
            if ev.id == self.show_id {
                return Some(TrayAction::ShowMainWindow);
            } else if ev.id == self.copy_id {
                return Some(TrayAction::CopyHostInfo);
            } else if ev.id == self.quit_id {
                return Some(TrayAction::Quit);
            }
        }
        None
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum TrayAction {
    ShowMainWindow,
    CopyHostInfo,
    Quit,
}
