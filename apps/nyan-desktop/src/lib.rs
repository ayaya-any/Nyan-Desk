//! Nyan-Desk Windows desktop library exporting `MainWindow`, `RemoteSessionWindow`,
//! `RemoteCanvasElement`, `AppServices`, and tray integration.

pub mod file_transfer_view;
pub mod key_map;
pub mod main_window;
pub mod remote_canvas;
pub mod runtime;
pub mod session_window;
pub mod tray;

pub use main_window::{MainWindow, NavPage};
pub use runtime::{apply_theme_preference, AppServices};
pub use session_window::RemoteSessionWindow;
