#pragma once

#include "core/AppSettings.h"

#include <QColor>
#include <QWidget>

namespace nyandesk::ui {

class Win11WindowHelper {
public:
    // Applies Win11 DWM rounded corners, dark mode, and Mica / Mica Alt / Acrylic backdrop
    static bool applyBackdrop(QWidget* widget, bool darkMode, BackdropMode backdrop);

    // Configures native Win32 frame flags so frameless windows retain shadow, snap, and resize
    static void enableFramelessNativeEffects(QWidget* widget);

    // Queries Windows system theme & accent color from Registry
    static bool isSystemDarkMode();
    static QColor systemAccentColor();

    // Checks if Windows 11 22H2+ backdrop API is supported (build >= 22621)
    static bool supportsMicaBackdrop();
};

} // namespace nyandesk::ui
