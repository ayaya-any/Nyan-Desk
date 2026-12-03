#include "ui/fluent/Win11WindowHelper.h"

#include <windows.h>
#include <dwmapi.h>

#include <QSettings>

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif

#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#endif

#ifndef DWMWA_SYSTEMBACKDROP_TYPE
#define DWMWA_SYSTEMBACKDROP_TYPE 38
#endif

namespace nyandesk::ui {

namespace {

int windowsBuildNumber() {
    static int build = []() {
        QSettings reg(QStringLiteral("HKEY_LOCAL_MACHINE\\SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion"),
                      QSettings::NativeFormat);
        return reg.value(QStringLiteral("CurrentBuildNumber")).toInt();
    }();
    return build;
}

} // namespace

bool Win11WindowHelper::supportsMicaBackdrop() {
    return windowsBuildNumber() >= 22621;
}

bool Win11WindowHelper::isSystemDarkMode() {
    QSettings reg(QStringLiteral("HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize"),
                  QSettings::NativeFormat);
    const int lightVal = reg.value(QStringLiteral("AppsUseLightTheme"), 1).toInt();
    return lightVal == 0;
}

QColor Win11WindowHelper::systemAccentColor() {
    QSettings reg(QStringLiteral("HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\DWM"),
                  QSettings::NativeFormat);
    const QVariant v = reg.value(QStringLiteral("AccentColor"));
    if (v.isValid()) {
        const uint32_t abgr = v.toUInt();
        const int r = static_cast<int>(abgr & 0xFF);
        const int g = static_cast<int>((abgr >> 8) & 0xFF);
        const int b = static_cast<int>((abgr >> 16) & 0xFF);
        QColor c(r, g, b);
        if (c.isValid() && (r + g + b) > 30) {
            return c;
        }
    }
    return QColor(0x00, 0x67, 0xC0); // Classic Win11 Fluent Blue fallback
}

void Win11WindowHelper::enableFramelessNativeEffects(QWidget* widget) {
    if (!widget) return;
    HWND hwnd = reinterpret_cast<HWND>(widget->winId());
    if (!hwnd || !IsWindow(hwnd)) return;

    LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    // Keep WS_CAPTION | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX for Win11 Mica,
    // rounded corners, drop shadow, and Aero Snap, while clearing WS_SYSMENU so Windows/DWM
    // never renders duplicate native Min/Max/Close icons over our custom titlebar buttons.
    style = (style & ~WS_SYSMENU) | WS_THICKFRAME | WS_CAPTION | WS_MINIMIZEBOX | WS_MAXIMIZEBOX;
    SetWindowLongPtrW(hwnd, GWL_STYLE, style);

    // Ensure rounded corners on Windows 11
    const DWORD cornerPref = 2; // DWMWCP_ROUND
    DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &cornerPref, sizeof(cornerPref));

    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
}

bool Win11WindowHelper::applyBackdrop(QWidget* widget, bool darkMode, BackdropMode backdrop) {
    if (!widget) return false;
    HWND hwnd = reinterpret_cast<HWND>(widget->winId());
    if (!hwnd || !IsWindow(hwnd)) return false;

    const BOOL darkFlag = darkMode ? TRUE : FALSE;
    DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &darkFlag, sizeof(darkFlag));

    const DWORD cornerPref = 2; // DWMWCP_ROUND
    DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &cornerPref, sizeof(cornerPref));

    const bool useMica = (backdrop != BackdropMode::None) && supportsMicaBackdrop();
    const MARGINS margins = useMica ? MARGINS{-1, -1, -1, -1} : MARGINS{0, 0, 0, 0};
    DwmExtendFrameIntoClientArea(hwnd, &margins);

    if (supportsMicaBackdrop()) {
        int backdropVal = 1; // DWMSBT_NONE
        switch (backdrop) {
            case BackdropMode::Mica:    backdropVal = 2; break; // DWMSBT_MAINWINDOW
            case BackdropMode::Acrylic: backdropVal = 3; break; // DWMSBT_TRANSIENTWINDOW
            case BackdropMode::MicaAlt: backdropVal = 4; break; // DWMSBT_TABBEDWINDOW
            case BackdropMode::None:    backdropVal = 1; break; // DWMSBT_NONE
        }
        HRESULT hr = DwmSetWindowAttribute(hwnd, DWMWA_SYSTEMBACKDROP_TYPE, &backdropVal, sizeof(backdropVal));
        return SUCCEEDED(hr);
    }

    return false;
}

} // namespace nyandesk::ui
