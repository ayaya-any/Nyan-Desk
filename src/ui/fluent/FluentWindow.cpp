#include "ui/fluent/FluentWindow.h"
#include "ui/fluent/Win11WindowHelper.h"

#include <windows.h>
#include <windowsx.h>

#include <QPainter>
#include <QPainterPath>

namespace nyandesk::ui {

namespace {

class BrandIconWidget : public QWidget {
public:
    explicit BrandIconWidget(QWidget* parent = nullptr) : QWidget(parent) {
        setFixedSize(22, 22);
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter p(this);
        FluentTheme::drawBrandLogo(p, QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5),
                                   FluentTheme::instance().palette().accent);
    }
};

class ContentLayerContainer : public QWidget {
public:
    explicit ContentLayerContainer(QWidget* parent = nullptr) : QWidget(parent) {
        connect(&FluentTheme::instance(), &FluentTheme::themeChanged, this, qOverload<>(&QWidget::update));
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        const auto& pal = FluentTheme::instance().palette();
        const QRectF r = QRectF(rect()).adjusted(0.5, 0.5, 8.0, 8.0);
        p.setPen(QPen(pal.cardStroke, 1.0));
        p.setBrush(pal.layerBg);
        p.drawRoundedRect(r, 10.0, 10.0);
    }
};

} // namespace

FluentWindow::FluentWindow(const QString& title, QWidget* parent) : QWidget(parent) {
    setWindowTitle(title);
    setMinimumSize(940, 620);
    resize(1120, 720);
    setAttribute(Qt::WA_TranslucentBackground, true);

    auto* rootLayout = new QVBoxLayout(this);
    rootLayout->setContentsMargins(0, 0, 0, 0);
    rootLayout->setSpacing(0);

    // ---- Custom Win11 TitleBar ----
    m_titleBar = new QWidget(this);
    m_titleBar->setFixedHeight(44);
    auto* tbLayout = new QHBoxLayout(m_titleBar);
    tbLayout->setContentsMargins(16, 0, 0, 0);
    tbLayout->setSpacing(10);

    tbLayout->addWidget(new BrandIconWidget(m_titleBar));

    m_titleLabel = new QLabel(title, m_titleBar);
    m_titleLabel->setFont(FluentTheme::bodyStrongFont());
    tbLayout->addWidget(m_titleLabel);

    m_statusBadge = new FluentBadge(QStringLiteral("被控端就绪"), FluentBadge::Success, m_titleBar);
    m_statusBadge->setShowDot(true);
    tbLayout->addWidget(m_statusBadge);

    tbLayout->addStretch(1);

    m_themeBtn = new FluentButton({}, FluentButton::Subtle, m_titleBar);
    m_themeBtn->setCompact(true);
    m_themeBtn->setFixedSize(36, 30);
    m_themeBtn->setToolTip(QStringLiteral("切换浅色 / 深色主题"));
    connect(m_themeBtn, &QAbstractButton::clicked, this, []() {
        auto& cfg = AppSettings::instance();
        const bool nowDark = FluentTheme::instance().isDark();
        cfg.setThemeMode(nowDark ? ThemeMode::Light : ThemeMode::Dark);
    });
    tbLayout->addWidget(m_themeBtn);

    auto makeCaptionBtn = [&](QChar glyph, const QString& tip) {
        auto* btn = new FluentButton({}, FluentButton::Subtle, m_titleBar);
        btn->setCompact(true);
        btn->setIconGlyph(glyph);
        btn->setFixedSize(46, 44);
        btn->setToolTip(tip);
        return btn;
    };

    m_minBtn = makeCaptionBtn(FluentIcon::Minimize, QStringLiteral("最小化"));
    m_maxBtn = makeCaptionBtn(FluentIcon::Maximize, QStringLiteral("最大化"));
    m_closeBtn = makeCaptionBtn(FluentIcon::Close, QStringLiteral("关闭"));

    connect(m_minBtn, &QAbstractButton::clicked, this, &QWidget::showMinimized);
    connect(m_maxBtn, &QAbstractButton::clicked, this, [this]() {
        if (isMaximized()) showNormal();
        else showMaximized();
    });
    connect(m_closeBtn, &QAbstractButton::clicked, this, &QWidget::close);

    tbLayout->addWidget(m_minBtn);
    tbLayout->addWidget(m_maxBtn);
    tbLayout->addWidget(m_closeBtn);

    rootLayout->addWidget(m_titleBar);

    // ---- Body: NavigationView + Rounded Fluent Layer ----
    auto* bodyRow = new QHBoxLayout();
    bodyRow->setContentsMargins(0, 0, 0, 0);
    bodyRow->setSpacing(0);

    m_navRail = new QWidget(this);
    m_navRail->setFixedWidth(216);
    auto* navOuter = new QVBoxLayout(m_navRail);
    navOuter->setContentsMargins(6, 6, 6, 12);
    navOuter->setSpacing(4);

    m_navTopLayout = new QVBoxLayout();
    m_navTopLayout->setSpacing(3);
    navOuter->addLayout(m_navTopLayout);
    navOuter->addStretch(1);

    m_navBottomLayout = new QVBoxLayout();
    m_navBottomLayout->setSpacing(3);
    navOuter->addLayout(m_navBottomLayout);

    bodyRow->addWidget(m_navRail);

    m_contentHost = new ContentLayerContainer(this);
    auto* hostLayout = new QVBoxLayout(m_contentHost);
    hostLayout->setContentsMargins(0, 0, 0, 0);
    m_stack = new QStackedWidget(m_contentHost);
    hostLayout->addWidget(m_stack);

    bodyRow->addWidget(m_contentHost, 1);
    rootLayout->addLayout(bodyRow, 1);

    connect(&FluentTheme::instance(), &FluentTheme::themeChanged, this, [this]() {
        applyThemeColors();
        refreshWin11Backdrop();
        update();
    });
    applyThemeColors();
}

FluentNavButton* FluentWindow::addNavPage(QChar iconGlyph, const QString& title, QWidget* page, bool bottomSection) {
    const int idx = m_stack->addWidget(page);
    auto* btn = new FluentNavButton(iconGlyph, title, m_navRail);
    connect(btn, &QAbstractButton::clicked, this, [this, idx]() {
        selectPage(idx);
    });
    if (bottomSection) {
        m_navBottomLayout->addWidget(btn);
    } else {
        m_navTopLayout->addWidget(btn);
    }
    m_navButtons.push_back(btn);
    if (m_navButtons.size() == 1) {
        selectPage(0);
    }
    return btn;
}

void FluentWindow::selectPage(int index) {
    if (index < 0 || index >= m_stack->count()) return;
    m_stack->setCurrentIndex(index);
    for (int i = 0; i < m_navButtons.size(); ++i) {
        m_navButtons[i]->setChecked(i == index);
    }
}

void FluentWindow::applyThemeColors() {
    const auto& pal = FluentTheme::instance().palette();
    m_titleLabel->setStyleSheet(QStringLiteral("color: %1;").arg(pal.textPrimary.name(QColor::HexArgb)));
    m_themeBtn->setIconGlyph(pal.dark ? FluentIcon::Sun : FluentIcon::Moon);
    m_closeBtn->setVariant(FluentButton::Subtle);
}

void FluentWindow::refreshWin11Backdrop() {
    const auto& theme = FluentTheme::instance();
    Win11WindowHelper::applyBackdrop(this, theme.isDark(), theme.backdropMode());
    update();
}

void FluentWindow::showEvent(QShowEvent* event) {
    QWidget::showEvent(event);
    if (!m_nativeInitDone) {
        m_nativeInitDone = true;
        Win11WindowHelper::enableFramelessNativeEffects(this);
        refreshWin11Backdrop();
    }
}

void FluentWindow::changeEvent(QEvent* event) {
    if (event->type() == QEvent::WindowStateChange) {
        updateMaximizeIcon();
    }
    QWidget::changeEvent(event);
}

void FluentWindow::updateMaximizeIcon() {
    if (!m_maxBtn) return;
    m_maxBtn->setIconGlyph(isMaximized() ? FluentIcon::Restore : FluentIcon::Maximize);
    m_maxBtn->setToolTip(isMaximized() ? QStringLiteral("向下还原") : QStringLiteral("最大化"));
}

void FluentWindow::paintEvent(QPaintEvent*) {
    QPainter p(this);
    const auto& theme = FluentTheme::instance();
    const auto& pal = theme.palette();

    const bool micaActive = (theme.backdropMode() != BackdropMode::None) && Win11WindowHelper::supportsMicaBackdrop();
    p.setCompositionMode(QPainter::CompositionMode_Source);
    if (micaActive) {
        // Clear to near-transparent so Windows 11 DWM Mica wallpaper shines right through
        p.fillRect(rect(), pal.micaTintOverlay);
    } else {
        p.fillRect(rect(), pal.windowSolidBg);
    }
}

bool FluentWindow::nativeEvent(const QByteArray& eventType, void* message, qintptr* result) {
    if (eventType != "windows_generic_MSG" || !message) {
        return QWidget::nativeEvent(eventType, message, result);
    }

    auto* msg = static_cast<MSG*>(message);
    switch (msg->message) {
        case WM_NCCALCSIZE: {
            if (msg->wParam == TRUE) {
                auto* params = reinterpret_cast<NCCALCSIZE_PARAMS*>(msg->lParam);
                if (IsZoomed(msg->hwnd)) {
                    // Prevent maximized window from extending beyond screen work area
                    HMONITOR mon = MonitorFromWindow(msg->hwnd, MONITOR_DEFAULTTONEAREST);
                    MONITORINFO mi{};
                    mi.cbSize = sizeof(mi);
                    if (GetMonitorInfoW(mon, &mi)) {
                        params->rgrc[0] = mi.rcWork;
                    }
                }
                *result = 0;
                return true;
            }
            break;
        }

        case WM_NCHITTEST: {
            const qreal dpr = devicePixelRatioF();
            const int gx = GET_X_LPARAM(msg->lParam);
            const int gy = GET_Y_LPARAM(msg->lParam);

            RECT winRect{};
            GetWindowRect(msg->hwnd, &winRect);

            const int borderPx = static_cast<int>(6 * dpr);
            const bool maximized = IsZoomed(msg->hwnd);

            if (!maximized) {
                const bool left = gx >= winRect.left && gx < winRect.left + borderPx;
                const bool right = gx < winRect.right && gx >= winRect.right - borderPx;
                const bool top = gy >= winRect.top && gy < winRect.top + borderPx;
                const bool bottom = gy < winRect.bottom && gy >= winRect.bottom - borderPx;

                if (top && left)     { *result = HTTOPLEFT; return true; }
                if (top && right)    { *result = HTTOPRIGHT; return true; }
                if (bottom && left)  { *result = HTBOTTOMLEFT; return true; }
                if (bottom && right) { *result = HTBOTTOMRIGHT; return true; }
                if (left)            { *result = HTLEFT; return true; }
                if (right)           { *result = HTRIGHT; return true; }
                if (top)             { *result = HTTOP; return true; }
                if (bottom)          { *result = HTBOTTOM; return true; }
            }

            // Convert to widget logical coords using DPI-aware cursor position
            const QPoint localPos = mapFromGlobal(QCursor::pos());
            if (m_titleBar && m_titleBar->geometry().contains(localPos)) {
                QWidget* child = childAt(localPos);
                if (!child || child == m_titleBar || child == m_titleLabel || child == m_statusBadge) {
                    *result = HTCAPTION;
                    return true;
                }
            }
            break;
        }

        case WM_SETTINGCHANGE: {
            if (AppSettings::instance().themeMode() == ThemeMode::System) {
                FluentTheme::instance().refresh();
            }
            break;
        }

        default:
            break;
    }

    return QWidget::nativeEvent(eventType, message, result);
}

} // namespace nyandesk::ui
