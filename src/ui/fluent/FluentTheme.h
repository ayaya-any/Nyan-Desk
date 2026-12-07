#pragma once

#include "core/AppSettings.h"

#include <QApplication>
#include <QColor>
#include <QFont>
#include <QIcon>
#include <QObject>
#include <QPainter>
#include <QPixmap>
#include <QRectF>

namespace nyandesk::ui {

struct FluentPalette {
    bool dark = false;

    // Accent shades
    QColor accent;
    QColor accentHover;
    QColor accentPressed;
    QColor accentText;
    QColor textOnAccent;

    // Window & surfaces
    QColor windowSolidBg;     // Fallback when backdrop is None
    QColor micaTintOverlay;   // Subtle tint over DWM Mica chrome
    QColor layerBg;           // Main content workspace surface
    QColor cardBg;            // Elevated card background
    QColor cardBgHover;       // Interactive card hover
    QColor cardStroke;        // 1px hairline border
    QColor dividerStroke;

    // Controls
    QColor controlBg;
    QColor controlBgHover;
    QColor controlBgPressed;
    QColor controlStroke;
    QColor controlStrokeBottom;
    QColor subtleHover;
    QColor subtlePressed;

    // Text
    QColor textPrimary;
    QColor textSecondary;
    QColor textTertiary;
    QColor textDisabled;

    // Semantic status colors
    QColor success;
    QColor successBg;
    QColor warning;
    QColor warningBg;
    QColor danger;
    QColor dangerHover;
    QColor dangerBg;
};

// Segoe Fluent Icons glyph codepoints (built into Windows 11)
namespace FluentIcon {
inline constexpr QChar Home          = QChar(0xE80F);
inline constexpr QChar RemoteDesktop = QChar(0xE836);
inline constexpr QChar Devices       = QChar(0xE770);
inline constexpr QChar Monitor       = QChar(0xE7F4);
inline constexpr QChar Settings      = QChar(0xE713);
inline constexpr QChar Info          = QChar(0xE946);
inline constexpr QChar Shield        = QChar(0xEA18);
inline constexpr QChar Lock          = QChar(0xE72E);
inline constexpr QChar Copy          = QChar(0xE8C8);
inline constexpr QChar Refresh       = QChar(0xE72C);
inline constexpr QChar Eye           = QChar(0xE7B3);
inline constexpr QChar EyeOff        = QChar(0xED1A);
inline constexpr QChar Folder        = QChar(0xE8B7);
inline constexpr QChar File          = QChar(0xE8A5);
inline constexpr QChar Upload        = QChar(0xE898);
inline constexpr QChar Download      = QChar(0xE896);
inline constexpr QChar Audio         = QChar(0xE767);
inline constexpr QChar AudioMute     = QChar(0xE74F);
inline constexpr QChar Clipboard     = QChar(0xE77F);
inline constexpr QChar Keyboard      = QChar(0xE765);
inline constexpr QChar FullScreen    = QChar(0xE740);
inline constexpr QChar BackToWindow  = QChar(0xE73F);
inline constexpr QChar Camera        = QChar(0xE722);
inline constexpr QChar Star          = QChar(0xE734);
inline constexpr QChar StarFilled    = QChar(0xE735);
inline constexpr QChar Delete        = QChar(0xE74D);
inline constexpr QChar Plug          = QChar(0xE964);
inline constexpr QChar PowerOff      = QChar(0xE7E8);
inline constexpr QChar Sun           = QChar(0xE706);
inline constexpr QChar Moon          = QChar(0xE708);
inline constexpr QChar Pin           = QChar(0xE718);
inline constexpr QChar Unpin         = QChar(0xE77A);
inline constexpr QChar CheckMark     = QChar(0xE73E);
inline constexpr QChar Cancel        = QChar(0xE711);
inline constexpr QChar Minimize      = QChar(0xE921);
inline constexpr QChar Maximize      = QChar(0xE922);
inline constexpr QChar Restore       = QChar(0xE923);
inline constexpr QChar Close         = QChar(0xE8BB);
inline constexpr QChar Up            = QChar(0xE74A);
inline constexpr QChar NewFolder     = QChar(0xE8F4);
inline constexpr QChar Wifi          = QChar(0xE701);
inline constexpr QChar Play          = QChar(0xE768);
inline constexpr QChar Person        = QChar(0xE77B);
inline constexpr QChar SignOut       = QChar(0xF3B1);
} // namespace FluentIcon

class FluentTheme : public QObject {
    Q_OBJECT
public:
    static FluentTheme& instance();

    void refresh();
    void applyToApplication(QApplication* app) const;

    const FluentPalette& palette() const { return m_palette; }
    bool isDark() const { return m_palette.dark; }
    BackdropMode backdropMode() const { return m_backdropMode; }

    static QFont titleLargeFont();
    static QFont titleFont();
    static QFont subtitleFont();
    static QFont bodyStrongFont();
    static QFont bodyFont();
    static QFont captionFont();
    static QFont monoFont(int pointSize = 13);
    static QFont iconFont(int pixelSize = 16);

    static const QIcon& brandIcon();
    static QPixmap brandPixmap(int logicalSize, qreal devicePixelRatio = 1.0);
    static void drawBrandLogo(QPainter& p, const QRectF& rect, const QColor& accent);

signals:
    void themeChanged();

private:
    FluentTheme();
    void rebuildPalette();

    FluentPalette m_palette;
    BackdropMode m_backdropMode = BackdropMode::Mica;
};

} // namespace nyandesk::ui
