#include "ui/fluent/FluentTheme.h"
#include "ui/fluent/Win11WindowHelper.h"

#include <QFontDatabase>
#include <QPaintDevice>
#include <QPainterPath>
#include <algorithm>
#include <cmath>

namespace nyandesk::ui {

FluentTheme& FluentTheme::instance() {
    static FluentTheme inst;
    return inst;
}

FluentTheme::FluentTheme() {
    rebuildPalette();
}

void FluentTheme::refresh() {
    rebuildPalette();
    if (auto* app = qobject_cast<QApplication*>(QCoreApplication::instance())) {
        applyToApplication(app);
    }
    emit themeChanged();
}

void FluentTheme::rebuildPalette() {
    const auto& cfg = AppSettings::instance();
    m_backdropMode = cfg.backdropMode();

    bool dark = false;
    switch (cfg.themeMode()) {
        case ThemeMode::System: dark = Win11WindowHelper::isSystemDarkMode(); break;
        case ThemeMode::Light:  dark = false; break;
        case ThemeMode::Dark:   dark = true; break;
    }

    QColor sysAccent = Win11WindowHelper::systemAccentColor();
    FluentPalette p;
    p.dark = dark;

    if (dark) {
        // Lighten accent slightly for crisp dark-mode contrast (WinUI 3 AccentLight2)
        float h = 0, s = 0, l = 0;
        sysAccent.getHslF(&h, &s, &l);
        if (h < 0) h = 0.56f;
        const QColor darkAccent = QColor::fromHslF(h, std::clamp(s, 0.55f, 0.92f), std::clamp(std::max(l, 0.64f), 0.58f, 0.72f));

        p.accent = darkAccent;
        p.accentHover = darkAccent.lighter(108);
        p.accentPressed = darkAccent.darker(110);
        p.accentText = darkAccent.lighter(115);
        p.textOnAccent = QColor(0x0B, 0x0B, 0x0B);

        p.windowSolidBg = QColor(0x20, 0x20, 0x20);
        p.micaTintOverlay = QColor(0x1E, 0x1E, 0x1E, 14);
        p.layerBg = QColor(0x27, 0x27, 0x27, 170);
        p.cardBg = QColor(0x32, 0x32, 0x32, 185);
        p.cardBgHover = QColor(0x3A, 0x3A, 0x3A, 210);
        p.cardStroke = QColor(255, 255, 255, 22);
        p.dividerStroke = QColor(255, 255, 255, 18);

        p.controlBg = QColor(255, 255, 255, 16);
        p.controlBgHover = QColor(255, 255, 255, 25);
        p.controlBgPressed = QColor(255, 255, 255, 10);
        p.controlStroke = QColor(255, 255, 255, 24);
        p.controlStrokeBottom = QColor(255, 255, 255, 36);
        p.subtleHover = QColor(255, 255, 255, 16);
        p.subtlePressed = QColor(255, 255, 255, 10);

        p.textPrimary = QColor(255, 255, 255, 255);
        p.textSecondary = QColor(255, 255, 255, 195);
        p.textTertiary = QColor(255, 255, 255, 138);
        p.textDisabled = QColor(255, 255, 255, 92);

        p.success = QColor(0x6C, 0xCB, 0x5F);
        p.successBg = QColor(0x39, 0x3D, 0x1B, 210);
        p.warning = QColor(0xFC, 0xE1, 0x00);
        p.warningBg = QColor(0x43, 0x35, 0x19, 210);
        p.danger = QColor(0xFF, 0x99, 0xA4);
        p.dangerHover = QColor(0xE8, 0x11, 0x23);
        p.dangerBg = QColor(0x44, 0x27, 0x26, 215);
    } else {
        float h = 0, s = 0, l = 0;
        sysAccent.getHslF(&h, &s, &l);
        if (h < 0) h = 0.57f;
        const QColor lightAccent = QColor::fromHslF(h, std::clamp(s, 0.60f, 0.95f), std::clamp(l, 0.34f, 0.45f));

        p.accent = lightAccent;
        p.accentHover = lightAccent.lighter(112);
        p.accentPressed = lightAccent.darker(110);
        p.accentText = lightAccent.darker(115);
        p.textOnAccent = QColor(255, 255, 255);

        p.windowSolidBg = QColor(0xF3, 0xF3, 0xF3);
        p.micaTintOverlay = QColor(0xF3, 0xF3, 0xF3, 18);
        p.layerBg = QColor(0xFC, 0xFC, 0xFC, 185);
        p.cardBg = QColor(255, 255, 255, 215);
        p.cardBgHover = QColor(255, 255, 255, 242);
        p.cardStroke = QColor(0, 0, 0, 18);
        p.dividerStroke = QColor(0, 0, 0, 15);

        p.controlBg = QColor(255, 255, 255, 210);
        p.controlBgHover = QColor(249, 249, 249, 235);
        p.controlBgPressed = QColor(244, 244, 244, 220);
        p.controlStroke = QColor(0, 0, 0, 20);
        p.controlStrokeBottom = QColor(0, 0, 0, 44);
        p.subtleHover = QColor(0, 0, 0, 11);
        p.subtlePressed = QColor(0, 0, 0, 18);

        p.textPrimary = QColor(0, 0, 0, 228);
        p.textSecondary = QColor(0, 0, 0, 154);
        p.textTertiary = QColor(0, 0, 0, 114);
        p.textDisabled = QColor(0, 0, 0, 92);

        p.success = QColor(0x0F, 0x7B, 0x0F);
        p.successBg = QColor(0xDF, 0xF6, 0xDD, 225);
        p.warning = QColor(0x9D, 0x5D, 0x00);
        p.warningBg = QColor(0xFF, 0xF4, 0xCE, 225);
        p.danger = QColor(0xC4, 0x2B, 0x1C);
        p.dangerHover = QColor(0xC4, 0x2B, 0x1C);
        p.dangerBg = QColor(0xFD, 0xE7, 0xE9, 225);
    }

    m_palette = p;
}

void FluentTheme::applyToApplication(QApplication* app) const {
    if (!app) return;
    const auto& p = m_palette;

    app->setFont(bodyFont());

    const QString bgMenu = p.dark ? QStringLiteral("#2C2C2C") : QStringLiteral("#F9F9F9");
    const QString borderCol = p.cardStroke.name(QColor::HexArgb);
    const QString textPri = p.textPrimary.name(QColor::HexArgb);
    const QString textSec = p.textSecondary.name(QColor::HexArgb);
    const QString hoverCol = p.subtleHover.name(QColor::HexArgb);
    const QString accentCol = p.accent.name();
    const QString scrollThumb = p.dark ? QStringLiteral("rgba(255,255,255,70)") : QStringLiteral("rgba(0,0,0,75)");
    const QString scrollThumbHover = p.dark ? QStringLiteral("rgba(255,255,255,115)") : QStringLiteral("rgba(0,0,0,120)");

    const QString qss = QStringLiteral(R"(
        QToolTip {
            background-color: %1;
            color: %2;
            border: 1px solid %3;
            border-radius: 6px;
            padding: 5px 9px;
            font-size: 12px;
        }
        QMenu {
            background-color: %1;
            color: %2;
            border: 1px solid %3;
            border-radius: 8px;
            padding: 4px;
        }
        QMenu::item {
            padding: 7px 22px 7px 14px;
            border-radius: 5px;
            margin: 1px 2px;
        }
        QMenu::item:selected {
            background-color: %4;
        }
        QMenu::separator {
            height: 1px;
            background: %3;
            margin: 4px 8px;
        }
        QComboBox QAbstractItemView {
            background-color: %1;
            color: %2;
            border: 1px solid %3;
            border-radius: 6px;
            padding: 3px;
            selection-background-color: %4;
            selection-color: %2;
            outline: none;
        }
        QScrollArea {
            background: transparent;
            border: none;
        }
        QScrollBar:vertical {
            background: transparent;
            width: 8px;
            margin: 2px;
        }
        QScrollBar::handle:vertical {
            background: %6;
            border-radius: 4px;
            min-height: 28px;
        }
        QScrollBar::handle:vertical:hover {
            background: %7;
        }
        QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical,
        QScrollBar::add-page:vertical, QScrollBar::sub-page:vertical {
            background: transparent;
            height: 0px;
        }
        QScrollBar:horizontal {
            background: transparent;
            height: 8px;
            margin: 2px;
        }
        QScrollBar::handle:horizontal {
            background: %6;
            border-radius: 4px;
            min-width: 28px;
        }
        QScrollBar::handle:horizontal:hover {
            background: %7;
        }
        QScrollBar::add-line:horizontal, QScrollBar::sub-line:horizontal,
        QScrollBar::add-page:horizontal, QScrollBar::sub-page:horizontal {
            background: transparent;
            width: 0px;
        }
        QTableWidget, QTreeWidget {
            background-color: %8;
            color: %2;
            border: 1px solid %3;
            border-radius: 8px;
            gridline-color: transparent;
            selection-background-color: %4;
            selection-color: %2;
            outline: none;
        }
        QHeaderView::section {
            background: transparent;
            color: %9;
            border: none;
            border-bottom: 1px solid %3;
            padding: 6px 8px;
            font-weight: 600;
            font-size: 12px;
        }
        QTableWidget::item {
            padding: 5px 8px;
            border-radius: 4px;
        }
        QTableWidget::item:selected {
            background-color: %4;
        }
        QSpinBox {
            background-color: %8;
            color: %2;
            border: 1px solid %3;
            border-radius: 5px;
            padding: 4px 26px 4px 10px;
            min-height: 24px;
        }
        QSpinBox:focus {
            border-bottom: 2px solid %5;
        }
        QSpinBox::up-button, QSpinBox::down-button {
            subcontrol-origin: border;
            width: 22px;
            background: transparent;
            border: none;
        }
        QSpinBox::up-button {
            subcontrol-position: top right;
            margin: 2px 3px 0px 0px;
            border-radius: 3px;
        }
        QSpinBox::down-button {
            subcontrol-position: bottom right;
            margin: 0px 3px 2px 0px;
            border-radius: 3px;
        }
        QSpinBox::up-button:hover, QSpinBox::down-button:hover {
            background-color: %4;
        }
        QProgressBar {
            background-color: %4;
            border: none;
            border-radius: 3px;
            height: 6px;
            text-align: center;
        }
        QProgressBar::chunk {
            background-color: %5;
            border-radius: 3px;
        }
    )")
        .arg(bgMenu,
             textPri,
             borderCol,
             hoverCol,
             accentCol,
             scrollThumb,
             scrollThumbHover,
             p.controlBg.name(QColor::HexArgb),
             textSec);

    app->setStyleSheet(qss);
}

QFont FluentTheme::titleLargeFont() {
    QFont f(QStringLiteral("Microsoft YaHei UI"), 20, QFont::DemiBold);
    return f;
}

QFont FluentTheme::titleFont() {
    QFont f(QStringLiteral("Microsoft YaHei UI"), 15, QFont::DemiBold);
    return f;
}

QFont FluentTheme::subtitleFont() {
    QFont f(QStringLiteral("Microsoft YaHei UI"), 12, QFont::DemiBold);
    return f;
}

QFont FluentTheme::bodyStrongFont() {
    QFont f(QStringLiteral("Microsoft YaHei UI"), 10, QFont::DemiBold);
    return f;
}

QFont FluentTheme::bodyFont() {
    QFont f(QStringLiteral("Microsoft YaHei UI"), 10, QFont::Normal);
    return f;
}

QFont FluentTheme::captionFont() {
    QFont f(QStringLiteral("Microsoft YaHei UI"), 8, QFont::Normal);
    return f;
}

QFont FluentTheme::monoFont(int pointSize) {
    QFont f(QStringLiteral("Cascadia Code"), pointSize, QFont::DemiBold);
    if (!QFontDatabase::families().contains(QStringLiteral("Cascadia Code"))) {
        f.setFamily(QStringLiteral("Consolas"));
    }
    return f;
}

QFont FluentTheme::iconFont(int pixelSize) {
    static QString family = []() {
        const QStringList fams = QFontDatabase::families();
        if (fams.contains(QStringLiteral("Segoe Fluent Icons"))) {
            return QStringLiteral("Segoe Fluent Icons");
        }
        return QStringLiteral("Segoe MDL2 Assets");
    }();
    QFont f(family);
    f.setPixelSize(pixelSize);
    return f;
}

const QIcon& FluentTheme::brandIcon() {
    static const QIcon icon = []() {
        QIcon ic;
        for (int sz : {16, 24, 32, 48, 64, 128, 256}) {
            const QString path = QStringLiteral(":/icons/nyan_desktop_%1.png").arg(sz);
            QPixmap pm(path);
            if (!pm.isNull()) {
                ic.addPixmap(pm);
            }
        }
        return ic;
    }();
    return icon;
}

QPixmap FluentTheme::brandPixmap(int logicalSize, qreal devicePixelRatio) {
    const qreal dpr = std::max<qreal>(1.0, devicePixelRatio);
    const int physicalPx = std::max(16, static_cast<int>(std::ceil(logicalSize * dpr)));

    // Pick the smallest pre-rendered asset >= physicalPx (or largest available) for crisp HiDPI rendering
    static constexpr int kAvailableSizes[] = {16, 24, 32, 48, 64, 128, 256};
    int chosen = 256;
    for (int s : kAvailableSizes) {
        if (s >= physicalPx) {
            chosen = s;
            break;
        }
    }

    QPixmap src(QStringLiteral(":/icons/nyan_desktop_%1.png").arg(chosen));
    if (!src.isNull()) {
        QPixmap scaled = (src.width() == physicalPx && src.height() == physicalPx)
                             ? src
                             : src.scaled(physicalPx, physicalPx, Qt::KeepAspectRatio, Qt::SmoothTransformation);
        scaled.setDevicePixelRatio(dpr);
        return scaled;
    }

    // Fallback: draw vector logo if Qt resources were not linked
    QPixmap fallback(physicalPx, physicalPx);
    fallback.fill(Qt::transparent);
    fallback.setDevicePixelRatio(dpr);
    QPainter p(&fallback);
    drawBrandLogo(p, QRectF(0, 0, logicalSize, logicalSize), FluentTheme::instance().palette().accent);
    return fallback;
}

void FluentTheme::drawBrandLogo(QPainter& p, const QRectF& rect, const QColor& accent) {
    p.save();
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setRenderHint(QPainter::SmoothPixmapTransform, true);

    const qreal dpr = p.device() ? std::max<qreal>(1.0, p.device()->devicePixelRatioF()) : 1.0;
    const int logicalPx = std::max(16, static_cast<int>(std::ceil(std::max(rect.width(), rect.height()))));
    const int physicalPx = static_cast<int>(std::ceil(logicalPx * dpr));

    static constexpr int kAvailableSizes[] = {16, 24, 32, 48, 64, 128, 256};
    int chosen = 256;
    for (int s : kAvailableSizes) {
        if (s >= physicalPx) {
            chosen = s;
            break;
        }
    }

    QPixmap pm(QStringLiteral(":/icons/nyan_desktop_%1.png").arg(chosen));
    if (!pm.isNull()) {
        const qreal side = std::min(rect.width(), rect.height());
        const QRectF target(rect.center().x() - side * 0.5, rect.center().y() - side * 0.5, side, side);
        p.drawPixmap(target, pm, QRectF(0, 0, pm.width(), pm.height()));
        p.restore();
        return;
    }

    // Fallback geometric logo when resources are unavailable
    QLinearGradient grad(rect.topLeft(), rect.bottomRight());
    grad.setColorAt(0.0, accent.lighter(118));
    grad.setColorAt(1.0, accent.darker(115));

    QPainterPath bg;
    bg.addRoundedRect(rect, rect.width() * 0.24, rect.height() * 0.24);
    p.fillPath(bg, grad);

    // Draw stylized geometric cat-ear monitor icon ("Nyan-Desk")
    const qreal w = rect.width();
    const qreal h = rect.height();
    const qreal x = rect.x();
    const qreal y = rect.y();

    QPainterPath catScreen;
    catScreen.moveTo(x + w * 0.22, y + h * 0.36);
    catScreen.lineTo(x + w * 0.26, y + h * 0.20); // Left ear
    catScreen.lineTo(x + w * 0.39, y + h * 0.32);
    catScreen.lineTo(x + w * 0.61, y + h * 0.32);
    catScreen.lineTo(x + w * 0.74, y + h * 0.20); // Right ear
    catScreen.lineTo(x + w * 0.78, y + h * 0.36);
    catScreen.lineTo(x + w * 0.78, y + h * 0.68);
    catScreen.quadTo(x + w * 0.78, y + h * 0.74, x + w * 0.72, y + h * 0.74);
    catScreen.lineTo(x + w * 0.28, y + h * 0.74);
    catScreen.quadTo(x + w * 0.22, y + h * 0.74, x + w * 0.22, y + h * 0.68);
    catScreen.closeSubpath();

    p.setPen(QPen(Qt::white, std::max(1.4, w * 0.065), Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    p.setBrush(QColor(255, 255, 255, 32));
    p.drawPath(catScreen);

    // Monitor stand line
    p.drawLine(QPointF(x + w * 0.38, y + h * 0.84), QPointF(x + w * 0.62, y + h * 0.84));
    // Two cute eyes inside screen
    p.setPen(Qt::NoPen);
    p.setBrush(Qt::white);
    const qreal eyeR = std::max(1.2, w * 0.055);
    p.drawEllipse(QPointF(x + w * 0.40, y + h * 0.53), eyeR, eyeR);
    p.drawEllipse(QPointF(x + w * 0.60, y + h * 0.53), eyeR, eyeR);

    p.restore();
}

} // namespace nyandesk::ui
