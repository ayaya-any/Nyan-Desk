//! Material Design 3 (Material You) design system for Nyan-Desk Desktop.
//!
//! Defines the full M3 tonal color roles (4 dynamic seeds × Light/Dark modes),
//! 5-level tonal surface hierarchy, M3 shape tiers, and reusable presentational
//! primitives shared across all desktop views.
//!
//! Raw hex literals live exclusively inside this theme module; feature views read
//! semantic tokens via `m3(cx)` and `cx.theme()`.

use gpui_kit::assets::IconName as LucideIcon;
use gpui_kit::base::StyledExt as _;
use gpui_kit::component::{
    button::{Button, ButtonVariants as _},
    h_flex, v_flex, ActiveTheme as _, Colorize as _, Icon, Sizable as _, Theme, ThemeMode,
};
use gpui_kit::{
    div, prelude::FluentBuilder as _, px, rgb, rgba, App, Div, ElementId, Global, Hsla, Image,
    ImageFormat, ParentElement as _, Pixels, SharedString, Styled as _, Window, WindowAppearance,
};
use nyan_session::{ThemePreference, ThemeSeed};
use std::sync::{Arc, OnceLock};

#[inline]
fn hex(code: u32) -> Hsla {
    rgb(code).into()
}

/// Complete Material Design 3 tonal color & shape token snapshot for the active seed and mode.
#[derive(Debug, Clone, Copy, PartialEq)]
pub struct M3Tokens {
    pub seed: ThemeSeed,
    pub is_dark: bool,

    // Primary tonal family
    pub primary: Hsla,
    pub on_primary: Hsla,
    pub primary_container: Hsla,
    pub on_primary_container: Hsla,

    // Secondary tonal family
    pub secondary: Hsla,
    pub on_secondary: Hsla,
    pub secondary_container: Hsla,
    pub on_secondary_container: Hsla,

    // Tertiary tonal family
    pub tertiary: Hsla,
    pub on_tertiary: Hsla,
    pub tertiary_container: Hsla,
    pub on_tertiary_container: Hsla,

    // Semantic status tonal families
    pub success: Hsla,
    pub on_success: Hsla,
    pub success_container: Hsla,
    pub on_success_container: Hsla,

    pub warning: Hsla,
    pub on_warning: Hsla,
    pub warning_container: Hsla,
    pub on_warning_container: Hsla,

    pub error: Hsla,
    pub on_error: Hsla,
    pub error_container: Hsla,
    pub on_error_container: Hsla,

    // M3 5-level tonal surface hierarchy
    pub surface: Hsla,
    pub surface_dim: Hsla,
    pub surface_container_lowest: Hsla,
    pub surface_container_low: Hsla,
    pub surface_container: Hsla,
    pub surface_container_high: Hsla,
    pub surface_container_highest: Hsla,

    // Content & outline roles
    pub on_surface: Hsla,
    pub on_surface_variant: Hsla,
    pub outline: Hsla,
    pub outline_variant: Hsla,
    pub inverse_surface: Hsla,
    pub inverse_on_surface: Hsla,
    pub scrim: Hsla,

    // Semantic card surface shortcut (crisp elevated card on tonal canvas)
    pub card_surface: Hsla,
    pub card_tonal: Hsla,
    pub hairline: Hsla,

    // M3 shape scale (derived from Theme::radius so global squaring/scaling stays coherent)
    pub shape_xs: Pixels,
    pub shape_sm: Pixels,
    pub shape_md: Pixels,
    pub shape_lg: Pixels,
    pub shape_xl: Pixels,
    pub shape_full: Pixels,
}

impl Global for M3Tokens {}

/// Semantic tonal emphasis for M3 pills, icon badges, and status surfaces.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum M3Tone {
    Neutral,
    Primary,
    Secondary,
    Tertiary,
    Success,
    Warning,
    Error,
}

impl M3Tokens {
    /// Returns the complete Material Design 3 tonal palette for a seed and dark/light mode.
    /// Matches the Nyan-Desk ecosystem (`Nyan-Desk-Service/web/src/styles/m3.css` and `Nyan-Desk-android`).
    pub fn for_palette(seed: ThemeSeed, is_dark: bool) -> Self {
        let base_radius = px(8.);
        let shape_xs = base_radius * 0.5;
        let shape_sm = base_radius;
        let shape_md = base_radius * 1.5;
        let shape_lg = base_radius * 2.0;
        let shape_xl = base_radius * 3.0;
        let shape_full = px(9999.);

        let (
            primary,
            on_primary,
            primary_container,
            on_primary_container,
            secondary,
            on_secondary,
            secondary_container,
            on_secondary_container,
            tertiary,
            on_tertiary,
            tertiary_container,
            on_tertiary_container,
            surface,
            surface_dim,
            surface_container_lowest,
            surface_container_low,
            surface_container,
            surface_container_high,
            surface_container_highest,
            on_surface,
            on_surface_variant,
            outline,
            outline_variant,
            inverse_surface,
            inverse_on_surface,
        ) = match (seed, is_dark) {
            // Ocean Blue (#0B57D0) — default Nyan-Desk ecosystem palette
            (ThemeSeed::Ocean, false) => (
                hex(0x0b57d0),
                hex(0xffffff),
                hex(0xd3e3fd),
                hex(0x041e49),
                hex(0x535f70),
                hex(0xffffff),
                hex(0xd7e3f7),
                hex(0x101c2b),
                hex(0x006a60),
                hex(0xffffff),
                hex(0x9ef2e4),
                hex(0x00201c),
                hex(0xf8f9fc),
                hex(0xd8dae0),
                hex(0xffffff),
                hex(0xf2f4f9),
                hex(0xeceff5),
                hex(0xe6e9f0),
                hex(0xe0e3eb),
                hex(0x1a1c1e),
                hex(0x44474e),
                hex(0x74777f),
                hex(0xc4c6d0),
                hex(0x2f3033),
                hex(0xf1f0f4),
            ),
            (ThemeSeed::Ocean, true) => (
                hex(0xa8c7fa),
                hex(0x062e6f),
                hex(0x0842a0),
                hex(0xd3e3fd),
                hex(0xbbc7db),
                hex(0x253140),
                hex(0x3b4858),
                hex(0xd7e3f7),
                hex(0x82d5c8),
                hex(0x003731),
                hex(0x005048),
                hex(0x9ef2e4),
                hex(0x111318),
                hex(0x0c0e13),
                hex(0x0c0e13),
                hex(0x191c22),
                hex(0x1d2027),
                hex(0x272b33),
                hex(0x32363f),
                hex(0xe2e2e9),
                hex(0xc4c6d0),
                hex(0x8e9099),
                hex(0x44474f),
                hex(0xe2e2e9),
                hex(0x1a1c1e),
            ),

            // Nyan Violet (#6750A4)
            (ThemeSeed::Violet, false) => (
                hex(0x6750a4),
                hex(0xffffff),
                hex(0xeaddff),
                hex(0x21005d),
                hex(0x625b71),
                hex(0xffffff),
                hex(0xe8def8),
                hex(0x1d192b),
                hex(0x7d5260),
                hex(0xffffff),
                hex(0xffd8e4),
                hex(0x31111d),
                hex(0xfef7ff),
                hex(0xded8e1),
                hex(0xffffff),
                hex(0xf7f2fa),
                hex(0xf3edf7),
                hex(0xece6f0),
                hex(0xe6e0e9),
                hex(0x1d1b20),
                hex(0x49454f),
                hex(0x79747e),
                hex(0xcac4d0),
                hex(0x322f35),
                hex(0xf5eff7),
            ),
            (ThemeSeed::Violet, true) => (
                hex(0xd0bcff),
                hex(0x381e72),
                hex(0x4f378b),
                hex(0xeaddff),
                hex(0xccc2dc),
                hex(0x332d41),
                hex(0x4a4458),
                hex(0xe8def8),
                hex(0xefb8c8),
                hex(0x492532),
                hex(0x633b48),
                hex(0xffd8e4),
                hex(0x141218),
                hex(0x0f0d13),
                hex(0x0f0d13),
                hex(0x1d1b20),
                hex(0x211f26),
                hex(0x2b2930),
                hex(0x36343b),
                hex(0xe6e0e9),
                hex(0xcac4d0),
                hex(0x938f99),
                hex(0x49454f),
                hex(0xe6e0e9),
                hex(0x1d1b20),
            ),

            // Emerald Teal (#006A6A)
            (ThemeSeed::Emerald, false) => (
                hex(0x006a6a),
                hex(0xffffff),
                hex(0x9cf1f0),
                hex(0x002020),
                hex(0x4a6363),
                hex(0xffffff),
                hex(0xcce8e7),
                hex(0x051f1f),
                hex(0x4b607c),
                hex(0xffffff),
                hex(0xd3e4ff),
                hex(0x041c35),
                hex(0xf4fbfa),
                hex(0xd5dbda),
                hex(0xffffff),
                hex(0xeef5f4),
                hex(0xe8efef),
                hex(0xe2e9e9),
                hex(0xdce4e3),
                hex(0x161d1d),
                hex(0x3f4948),
                hex(0x6f7979),
                hex(0xbec9c8),
                hex(0x2b3232),
                hex(0xecf2f1),
            ),
            (ThemeSeed::Emerald, true) => (
                hex(0x80d5d4),
                hex(0x003737),
                hex(0x004f50),
                hex(0x9cf1f0),
                hex(0xb0cccb),
                hex(0x1b3534),
                hex(0x324b4b),
                hex(0xcce8e7),
                hex(0xb3c8e8),
                hex(0x1c314b),
                hex(0x334863),
                hex(0xd3e4ff),
                hex(0x0e1515),
                hex(0x090f0f),
                hex(0x090f0f),
                hex(0x161d1d),
                hex(0x1a2121),
                hex(0x252b2b),
                hex(0x2f3636),
                hex(0xdde4e3),
                hex(0xbec9c8),
                hex(0x889392),
                hex(0x3f4948),
                hex(0xdde4e3),
                hex(0x161d1d),
            ),

            // Rose Coral (#9C4146)
            (ThemeSeed::Rose, false) => (
                hex(0x9c4146),
                hex(0xffffff),
                hex(0xffdada),
                hex(0x40000a),
                hex(0x765657),
                hex(0xffffff),
                hex(0xffdada),
                hex(0x2c1516),
                hex(0x755a2f),
                hex(0xffffff),
                hex(0xffddae),
                hex(0x281800),
                hex(0xfff8f7),
                hex(0xe4d7d7),
                hex(0xffffff),
                hex(0xfdf1f0),
                hex(0xf7ebeb),
                hex(0xf1e5e5),
                hex(0xebdfdf),
                hex(0x22191a),
                hex(0x524343),
                hex(0x857373),
                hex(0xd7c1c1),
                hex(0x382e2e),
                hex(0xffedec),
            ),
            (ThemeSeed::Rose, true) => (
                hex(0xffb3b4),
                hex(0x5f121b),
                hex(0x7d2a30),
                hex(0xffdada),
                hex(0xe6bdbd),
                hex(0x44292a),
                hex(0x5d3f40),
                hex(0xffdada),
                hex(0xe5c18d),
                hex(0x422c05),
                hex(0x5b4319),
                hex(0xffddae),
                hex(0x1a1112),
                hex(0x140c0d),
                hex(0x140c0d),
                hex(0x22191a),
                hex(0x271d1e),
                hex(0x322828),
                hex(0x3d3233),
                hex(0xf0dede),
                hex(0xd7c1c1),
                hex(0x9f8c8c),
                hex(0x524343),
                hex(0xf0dede),
                hex(0x22191a),
            ),
        };

        let (
            success,
            on_success,
            success_container,
            on_success_container,
            warning,
            on_warning,
            warning_container,
            on_warning_container,
            error,
            on_error,
            error_container,
            on_error_container,
            scrim,
        ) = if is_dark {
            (
                hex(0x6dd58c),
                hex(0x072711),
                hex(0x0f5223),
                hex(0xc4eed0),
                hex(0xffba4b),
                hex(0x2e1800),
                hex(0x5c3700),
                hex(0xffddb3),
                hex(0xf2b8b5),
                hex(0x601410),
                hex(0x8c1d18),
                hex(0xf9dedc),
                rgba(0x0000009e).into(),
            )
        } else {
            (
                hex(0x146c2e),
                hex(0xffffff),
                hex(0xc4eed0),
                hex(0x072711),
                hex(0x8f5600),
                hex(0xffffff),
                hex(0xffddb3),
                hex(0x2e1800),
                hex(0xb3261e),
                hex(0xffffff),
                hex(0xf9dedc),
                hex(0x410e0b),
                rgba(0x0f172a6b).into(),
            )
        };

        let card_surface = if is_dark {
            surface_container_low
        } else {
            surface_container_lowest
        };
        let card_tonal = if is_dark {
            surface_container
        } else {
            surface_container_low
        };
        let hairline = outline_variant.opacity(if is_dark { 0.55 } else { 0.65 });

        Self {
            seed,
            is_dark,
            primary,
            on_primary,
            primary_container,
            on_primary_container,
            secondary,
            on_secondary,
            secondary_container,
            on_secondary_container,
            tertiary,
            on_tertiary,
            tertiary_container,
            on_tertiary_container,
            success,
            on_success,
            success_container,
            on_success_container,
            warning,
            on_warning,
            warning_container,
            on_warning_container,
            error,
            on_error,
            error_container,
            on_error_container,
            surface,
            surface_dim,
            surface_container_lowest,
            surface_container_low,
            surface_container,
            surface_container_high,
            surface_container_highest,
            on_surface,
            on_surface_variant,
            outline,
            outline_variant,
            inverse_surface,
            inverse_on_surface,
            scrim,
            card_surface,
            card_tonal,
            hairline,
            shape_xs,
            shape_sm,
            shape_md,
            shape_lg,
            shape_xl,
            shape_full,
        }
    }

    /// Returns `(background, foreground, dot_color)` for an M3 tonal pill or icon badge.
    pub fn tone_colors(&self, tone: M3Tone) -> (Hsla, Hsla, Hsla) {
        match tone {
            M3Tone::Neutral => (
                self.surface_container_high,
                self.on_surface_variant,
                self.outline,
            ),
            M3Tone::Primary => (
                self.primary_container,
                self.on_primary_container,
                self.primary,
            ),
            M3Tone::Secondary => (
                self.secondary_container,
                self.on_secondary_container,
                self.secondary,
            ),
            M3Tone::Tertiary => (
                self.tertiary_container,
                self.on_tertiary_container,
                self.tertiary,
            ),
            M3Tone::Success => (
                self.success_container,
                self.on_success_container,
                self.success,
            ),
            M3Tone::Warning => (
                self.warning_container,
                self.on_warning_container,
                self.warning,
            ),
            M3Tone::Error => (self.error_container, self.on_error_container, self.error),
        }
    }
}

/// Preview colors `(primary, primary_container, tertiary)` for the Settings Material You swatch picker.
pub fn seed_swatch_preview(seed: ThemeSeed, is_dark: bool) -> (Hsla, Hsla, Hsla) {
    let p = M3Tokens::for_palette(seed, is_dark);
    (p.primary, p.primary_container, p.tertiary)
}

/// Reads the active Material Design 3 tokens from GPUI globals.
/// Falls back cleanly to default Ocean Blue if called before `apply_m3_theme`.
pub fn m3(cx: &App) -> M3Tokens {
    cx.try_global::<M3Tokens>()
        .copied()
        .unwrap_or_else(|| M3Tokens::for_palette(ThemeSeed::Ocean, cx.theme().is_dark()))
}

/// Resolves Light/Dark mode and atomically synchronizes both GPUI Component's global `Theme`
/// (colors, tokens, radii, base scrollbars) and Nyan-Desk's `M3Tokens` global.
pub fn apply_m3_theme(
    pref: ThemePreference,
    seed: ThemeSeed,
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
    let is_dark = mode.is_dark();
    let p = M3Tokens::for_palette(seed, is_dark);

    // 1. Switch ThemeMode first so default highlight theme & platform fonts load cleanly.
    Theme::change(mode, window, cx);

    // 2. Apply full M3 tonal palette & shape scale through `Theme::update`
    //    so `colors`, `tokens`, and `gpui-base` projections stay in lockstep.
    Theme::update(cx, |theme| {
        theme.radius = p.shape_sm;
        theme.radius_lg = px(20.);
        theme.shadow = true;

        let c = &mut theme.colors;
        c.background = p.surface;
        c.foreground = p.on_surface;
        c.muted = p.surface_container;
        c.muted_foreground = p.on_surface_variant;
        c.border = p.hairline;
        c.input = p.outline.opacity(if is_dark { 0.65 } else { 0.55 });
        c.ring = p.primary;
        c.caret = p.primary;
        c.selection = p.primary_container.opacity(0.75);
        c.overlay = p.scrim;
        c.window_border = p.hairline;
        c.drag_border = p.primary;
        c.drop_target = p.primary_container.opacity(0.45);

        // Primary (M3 Filled Button & active accent)
        let primary_hover = p.primary.mix_oklab(p.on_primary, 0.90);
        let primary_active = p.primary.mix_oklab(p.on_primary, 0.82);
        c.primary = p.primary;
        c.primary_foreground = p.on_primary;
        c.primary_hover = primary_hover;
        c.primary_active = primary_active;
        c.button_primary = p.primary;
        c.button_primary_foreground = p.on_primary;
        c.button_primary_hover = primary_hover;
        c.button_primary_active = primary_active;

        // Secondary (M3 Filled Tonal Button & tonal selection)
        let sec_hover = p.secondary_container.mix_oklab(p.on_secondary_container, 0.92);
        let sec_active = p.secondary_container.mix_oklab(p.on_secondary_container, 0.85);
        c.secondary = p.secondary_container;
        c.secondary_foreground = p.on_secondary_container;
        c.secondary_hover = sec_hover;
        c.secondary_active = sec_active;
        c.button_secondary = p.secondary_container;
        c.button_secondary_foreground = p.on_secondary_container;
        c.button_secondary_hover = sec_hover;
        c.button_secondary_active = sec_active;

        // Default Button (M3 Outlined / Elevated Surface Button)
        c.button = p.card_surface;
        c.button_foreground = p.on_surface;
        c.button_hover = p.surface_container_high;
        c.button_active = p.surface_container_highest;

        // Hover / Accent surface
        c.accent = p.surface_container_high;
        c.accent_foreground = p.on_surface;

        // Semantic status roles
        let err_hover = p.error.mix_oklab(p.on_error, 0.90);
        let err_active = p.error.mix_oklab(p.on_error, 0.82);
        c.danger = p.error;
        c.danger_foreground = p.on_error;
        c.danger_hover = err_hover;
        c.danger_active = err_active;
        c.button_danger = p.error;
        c.button_danger_foreground = p.on_error;
        c.button_danger_hover = err_hover;
        c.button_danger_active = err_active;

        let suc_hover = p.success.mix_oklab(p.on_success, 0.90);
        let suc_active = p.success.mix_oklab(p.on_success, 0.82);
        c.success = p.success;
        c.success_foreground = p.on_success;
        c.success_hover = suc_hover;
        c.success_active = suc_active;
        c.button_success = p.success;
        c.button_success_foreground = p.on_success;
        c.button_success_hover = suc_hover;
        c.button_success_active = suc_active;

        let warn_hover = p.warning.mix_oklab(p.on_warning, 0.90);
        let warn_active = p.warning.mix_oklab(p.on_warning, 0.82);
        c.warning = p.warning;
        c.warning_foreground = p.on_warning;
        c.warning_hover = warn_hover;
        c.warning_active = warn_active;
        c.button_warning = p.warning;
        c.button_warning_foreground = p.on_warning;
        c.button_warning_hover = warn_hover;
        c.button_warning_active = warn_active;

        let info_hover = p.tertiary.mix_oklab(p.on_tertiary, 0.90);
        let info_active = p.tertiary.mix_oklab(p.on_tertiary, 0.82);
        c.info = p.tertiary;
        c.info_foreground = p.on_tertiary;
        c.info_hover = info_hover;
        c.info_active = info_active;
        c.button_info = p.tertiary;
        c.button_info_foreground = p.on_tertiary;
        c.button_info_hover = info_hover;
        c.button_info_active = info_active;

        // M3 Navigation Drawer (Sidebar)
        c.sidebar = p.surface_container_low;
        c.sidebar_foreground = p.on_surface_variant;
        c.sidebar_accent = p.secondary_container;
        c.sidebar_accent_foreground = p.on_secondary_container;
        c.sidebar_border = p.outline_variant.opacity(0.5);
        c.sidebar_primary = p.primary;
        c.sidebar_primary_foreground = p.on_primary;

        // Window chrome & Popovers / Menus
        c.title_bar = p.surface_container_low;
        c.title_bar_border = p.outline_variant.opacity(0.45);
        c.status_bar = p.surface_container_low;
        c.status_bar_border = p.outline_variant.opacity(0.45);
        c.popover = p.surface_container_high;
        c.popover_foreground = p.on_surface;
        c.group_box = p.card_tonal;
        c.group_box_foreground = p.on_surface;
        c.accordion = p.card_surface;

        // Switch & Progress & Slider
        c.switch = if is_dark {
            p.outline.opacity(0.65)
        } else {
            p.outline.opacity(0.48)
        };
        c.switch_thumb = if is_dark {
            p.surface_container_lowest
        } else {
            p.on_primary
        };
        c.progress_bar = p.primary;
        c.slider_bar = p.primary;
        c.slider_thumb = p.on_primary;
        c.skeleton = p.surface_container_high;

        // Tabs & Segmented controls
        c.tab = p.surface.opacity(0.0);
        c.tab_bar = p.surface_container_low;
        c.tab_bar_segmented = p.surface_container_high;
        c.tab_active = p.card_surface;
        c.tab_active_foreground = p.on_surface;
        c.tab_foreground = p.on_surface_variant;

        // Lists & Tables
        c.list = p.card_surface;
        c.list_even = p.surface_container_low;
        c.list_head = p.surface_container;
        c.list_hover = p.surface_container_high;
        c.list_active = p.secondary_container;
        c.list_active_border = p.primary;
        c.list_highlight_foreground = p.primary;

        c.table = p.card_surface;
        c.table_even = p.surface_container_low;
        c.table_head = p.surface_container;
        c.table_head_foreground = p.on_surface_variant;
        c.table_foot = p.surface_container_low;
        c.table_foot_foreground = p.on_surface_variant;
        c.table_hover = p.surface_container_high;
        c.table_active = p.secondary_container;
        c.table_active_border = p.primary;
        c.table_row_border = p.hairline;

        // Links & Scrollbars
        c.link = p.primary;
        c.link_hover = primary_hover;
        c.link_active = primary_active;
        c.scrollbar = p.surface.opacity(0.0);
        c.scrollbar_thumb = p.outline.opacity(0.45);
        c.scrollbar_thumb_hover = p.outline.opacity(0.75);
    });

    cx.set_global(p);
}

/// Embedded Nyan-Desk 64px brand icon (cached once, zero disk dependency, safe in headless tests).
pub fn brand_icon_64() -> Arc<Image> {
    static IMG: OnceLock<Arc<Image>> = OnceLock::new();
    Arc::clone(IMG.get_or_init(|| {
        Arc::new(Image::from_bytes(
            ImageFormat::Png,
            include_bytes!("../../../assets/nyan_desktop_64.png").to_vec(),
        ))
    }))
}

/// Embedded Nyan-Desk 128px brand icon for the About hero showcase.
pub fn brand_icon_128() -> Arc<Image> {
    static IMG: OnceLock<Arc<Image>> = OnceLock::new();
    Arc::clone(IMG.get_or_init(|| {
        Arc::new(Image::from_bytes(
            ImageFormat::Png,
            include_bytes!("../../../assets/nyan_desktop_128.png").to_vec(),
        ))
    }))
}

// ============================================================================
// Reusable Material Design 3 Presentational Primitives (Stateless Builders)
// ============================================================================

/// M3 Elevated / Outlined Card (`24px` Extra-Large shape, crisp tonal contrast against `surface`).
pub fn m3_elevated_card(tokens: &M3Tokens) -> Div {
    v_flex()
        .bg(tokens.card_surface)
        .border_1()
        .border_color(tokens.hairline)
        .rounded(tokens.shape_xl)
}

/// M3 Filled Tonal Card (`16px` Large shape, soft `surface_container_low` / `surface_container` fill).
pub fn m3_tonal_card(tokens: &M3Tokens) -> Div {
    v_flex()
        .bg(tokens.card_tonal)
        .border_1()
        .border_color(tokens.outline_variant.opacity(0.35))
        .rounded(tokens.shape_lg)
}

/// Concentric M3 Inset Surface (`12px` Medium shape inside a `24px` Extra-Large card).
pub fn m3_inset_box(tokens: &M3Tokens) -> Div {
    v_flex()
        .bg(tokens.card_tonal)
        .border_1()
        .border_color(tokens.outline_variant.opacity(0.3))
        .rounded(tokens.shape_md)
}

/// M3 Tonal Status Pill with optional leading semantic indicator dot (never communicates by color alone).
pub fn m3_status_pill(
    label: impl Into<SharedString>,
    tone: M3Tone,
    show_dot: bool,
    tokens: &M3Tokens,
) -> Div {
    let (bg, fg, dot) = tokens.tone_colors(tone);
    h_flex()
        .flex_shrink_0()
        .items_center()
        .gap_1p5()
        .px_2p5()
        .py_1()
        .rounded(tokens.shape_full)
        .bg(bg)
        .text_color(fg)
        .text_xs()
        .font_medium()
        .when(show_dot, |el| {
            el.child(div().size_1p5().rounded(tokens.shape_full).bg(dot))
        })
        .child(label.into())
}

/// Compact M3 Assist / Metadata Chip (`surface_container` + subtle `outline_variant` hairline).
pub fn m3_assist_chip(label: impl Into<SharedString>, tokens: &M3Tokens) -> Div {
    h_flex()
        .flex_shrink_0()
        .items_center()
        .px_3()
        .py_1()
        .rounded(tokens.shape_sm)
        .bg(tokens.surface_container)
        .border_1()
        .border_color(tokens.hairline)
        .text_color(tokens.on_surface_variant)
        .text_xs()
        .font_medium()
        .child(label.into())
}

/// M3 Tonal Icon Badge (`36px` rounded-md tonal container anchoring card & section headers).
pub fn m3_icon_badge(icon: LucideIcon, tone: M3Tone, tokens: &M3Tokens) -> Div {
    let (bg, fg, _) = tokens.tone_colors(tone);
    h_flex()
        .flex_shrink_0()
        .size_9()
        .items_center()
        .justify_center()
        .rounded(tokens.shape_md)
        .bg(bg)
        .text_color(fg)
        .child(Icon::new(icon).small())
}

/// M3 Filter Chip built on semantic `Button` (preserves full keyboard, focus ring & accessibility).
/// Selected uses M3 `secondary_container` tonal fill with checkmark; unselected uses crisp outline.
pub fn m3_filter_chip(
    id: impl Into<ElementId>,
    label: impl Into<SharedString>,
    selected: bool,
    tokens: &M3Tokens,
) -> Button {
    Button::new(id)
        .small()
        .rounded(tokens.shape_full)
        .toggled(selected)
        .label(label)
        .when(selected, |b| {
            b.secondary()
                .icon(Icon::new(LucideIcon::Check).xsmall())
                .font_medium()
        })
        .when(!selected, |b| b.outline())
}

/// M3 Segmented Choice Option built on semantic `Button` inside an `m3_segmented_shell`.
pub fn m3_segment_option(
    id: impl Into<ElementId>,
    label: impl Into<SharedString>,
    selected: bool,
    tokens: &M3Tokens,
) -> Button {
    Button::new(id)
        .small()
        .rounded(tokens.shape_full)
        .toggled(selected)
        .label(label)
        .when(selected, |b| b.secondary().font_medium())
        .when(!selected, |b| b.ghost())
}

/// Outer capsule container grouping M3 segmented choice buttons into one coherent silhouette.
pub fn m3_segmented_shell(tokens: &M3Tokens) -> Div {
    h_flex()
        .flex_shrink_0()
        .items_center()
        .gap_0p5()
        .p_0p5()
        .bg(tokens.surface_container_high)
        .border_1()
        .border_color(tokens.outline_variant.opacity(0.45))
        .rounded(tokens.shape_full)
}

/// Standard `1px` M3 horizontal divider owned by grouped list/settings cards.
pub fn m3_divider(tokens: &M3Tokens) -> Div {
    div().w_full().h(px(1.)).bg(tokens.hairline)
}
