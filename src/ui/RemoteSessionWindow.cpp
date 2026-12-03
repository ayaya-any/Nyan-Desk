#include "ui/RemoteSessionWindow.h"
#include "ui/fluent/FluentTheme.h"
#include "ui/fluent/Win11WindowHelper.h"

#include <QActionGroup>
#include <QDateTime>
#include <QDir>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QMenu>
#include <QMessageBox>
#include <QPainter>
#include <QStandardPaths>
#include <QVBoxLayout>

namespace nyandesk::ui {

namespace {

class FloatingPillWidget : public QWidget {
public:
    explicit FloatingPillWidget(QWidget* parent = nullptr) : QWidget(parent) {}

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        const bool dark = FluentTheme::instance().isDark();
        const QColor bg = dark ? QColor(0x22, 0x24, 0x2A, 232) : QColor(0xFC, 0xFC, 0xFD, 236);
        const QColor border = dark ? QColor(255, 255, 255, 36) : QColor(0, 0, 0, 26);
        const QRectF r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
        p.setPen(QPen(border, 1.0));
        p.setBrush(bg);
        p.drawRoundedRect(r, 12.0, 12.0);
    }
};

class TopHandleTab : public QWidget {
public:
    explicit TopHandleTab(QWidget* parent = nullptr) : QWidget(parent) {
        setFixedSize(96, 14);
        setCursor(Qt::PointingHandCursor);
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(0x22, 0x24, 0x2A, 210));
        p.drawRoundedRect(QRectF(0, -6, width(), height() + 6), 7.0, 7.0);
        p.setBrush(QColor(255, 255, 255, 160));
        p.drawRoundedRect(QRectF(30, 5, 36, 3.5), 1.8, 1.8);
    }
};

} // namespace

RemoteSessionWindow::RemoteSessionWindow(const QString& host,
                                         uint16_t port,
                                         const QString& password,
                                         const SessionConfigMsg& initialConfig,
                                         QWidget* parent)
    : QWidget(parent) {
    setWindowTitle(QStringLiteral("Nyan-Desk · 正在连接 %1:%2").arg(host).arg(port));
    initUiAndSignals();
    m_session->connectToHost(host, port, password, initialConfig);
}

RemoteSessionWindow::RemoteSessionWindow(RendezvousClient* rendezvous,
                                         const QString& targetDeviceId,
                                         const QString& password,
                                         const SessionConfigMsg& initialConfig,
                                         bool preferP2p,
                                         QWidget* parent)
    : QWidget(parent) {
    setWindowTitle(QStringLiteral("Nyan-Desk · 正在连接设备 %1").arg(targetDeviceId));
    initUiAndSignals();
    m_session->connectViaRendezvous(rendezvous, targetDeviceId, password, initialConfig, preferP2p);
}

void RemoteSessionWindow::initUiAndSignals() {
    setAttribute(Qt::WA_DeleteOnClose, true);
    resize(1280, 780);
    setMinimumSize(800, 520);

    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    m_scrollArea = new QScrollArea(this);
    m_scrollArea->setFrameShape(QFrame::NoFrame);
    m_scrollArea->setWidgetResizable(true);
    m_scrollArea->setAlignment(Qt::AlignCenter);
    m_scrollArea->setStyleSheet(QStringLiteral("QScrollArea { background: #111318; }"));

    m_canvas = new RemoteCanvasWidget(m_scrollArea);
    m_scrollArea->setWidget(m_canvas);
    layout->addWidget(m_scrollArea, 1);

    buildFloatingToolbar();

    m_session = new RemoteClientSession(this);
    connect(m_session, &RemoteClientSession::statusTextChanged, this, [this](const QString& txt) {
        m_canvas->setPlaceholderText(txt);
    });
    connect(m_session, &RemoteClientSession::connectedAndAuthenticated, this, &RemoteSessionWindow::onAuthenticated);
    connect(m_session, &RemoteClientSession::authFailed, this, &RemoteSessionWindow::onAuthFailed);
    connect(m_session, &RemoteClientSession::disconnected, this, &RemoteSessionWindow::onDisconnected);
    connect(m_session, &RemoteClientSession::frameReady, m_canvas, &RemoteCanvasWidget::setFrame);
    connect(m_session, &RemoteClientSession::monitorsChanged, this, &RemoteSessionWindow::onMonitorsChanged);
    connect(m_session, &RemoteClientSession::statsUpdated, this, &RemoteSessionWindow::onStatsUpdated);

    connect(m_canvas, &RemoteCanvasWidget::mouseEventGenerated, m_session, &RemoteClientSession::sendMouseEvent);
    connect(m_canvas, &RemoteCanvasWidget::keyEventGenerated, m_session, &RemoteClientSession::sendKeyEvent);
    connect(m_canvas, &RemoteCanvasWidget::toggleFullscreenRequested, this, &RemoteSessionWindow::toggleFullscreen);
    connect(m_canvas, &RemoteCanvasWidget::filesDropped, this, [this](const QStringList& paths) {
        if (!m_session->isAuthenticated()) return;
        if (!m_session->permissions().allowFileTransfer) {
            FluentToast::showMessage(this, QStringLiteral("远端未开放文件传输权限"), FluentToast::Warning);
            return;
        }
        openFileTransferDialog();
        if (m_fileDialog) {
            m_fileDialog->queueLocalUploads(paths);
        }
    });
}

RemoteSessionWindow::~RemoteSessionWindow() {
    if (m_session) {
        m_session->disconnectFromHost();
    }
}

void RemoteSessionWindow::buildFloatingToolbar() {
    m_toolbar = new FloatingPillWidget(this);
    m_toolbar->installEventFilter(this);

    auto* row = new QHBoxLayout(m_toolbar);
    row->setContentsMargins(12, 6, 10, 6);
    row->setSpacing(6);

    m_peerLabel = new QLabel(QStringLiteral("连接中..."), m_toolbar);
    m_peerLabel->setFont(FluentTheme::bodyStrongFont());
    row->addWidget(m_peerLabel);

    m_statsBadge = new FluentBadge(QStringLiteral("AES-256-GCM"), FluentBadge::Accent, m_toolbar);
    m_statsBadge->setShowDot(true);
    row->addWidget(m_statsBadge);

    m_monitorCombo = new FluentComboBox(m_toolbar);
    m_monitorCombo->setFixedHeight(28);
    m_monitorCombo->setMinimumWidth(145);
    m_monitorCombo->setToolTip(QStringLiteral("切换远端显示器"));
    connect(m_monitorCombo, qOverload<int>(&QComboBox::activated), this, [this](int idx) {
        if (m_session && idx >= 0) {
            m_session->switchMonitor(idx);
        }
    });
    row->addWidget(m_monitorCombo);

    auto makeToolBtn = [&](QChar icon, const QString& tip, FluentButton::Variant v = FluentButton::Subtle) {
        auto* btn = new FluentButton({}, v, m_toolbar);
        btn->setCompact(true);
        btn->setIconGlyph(icon);
        btn->setToolTip(tip);
        return btn;
    };

    m_scaleBtn = makeToolBtn(FluentIcon::Monitor, QStringLiteral("切换 适应窗口 / 1:1 原始比例"));
    connect(m_scaleBtn, &QAbstractButton::clicked, this, [this]() {
        const bool toOrig = (m_canvas->viewMode() == CanvasViewMode::FitWindow);
        m_scrollArea->setWidgetResizable(!toOrig);
        m_canvas->setViewMode(toOrig ? CanvasViewMode::Original1To1 : CanvasViewMode::FitWindow);
        FluentToast::showMessage(this, toOrig ? QStringLiteral("已切换为 1:1 原始分辨率") : QStringLiteral("已切换为适应窗口缩放"), FluentToast::Info, 1600);
    });
    row->addWidget(m_scaleBtn);

    m_qualityBtn = makeToolBtn(FluentIcon::Settings, QStringLiteral("编码器 / 画质 / 帧率 / 剪贴板"));
    connect(m_qualityBtn, &QAbstractButton::clicked, this, &RemoteSessionWindow::openQualityMenu);
    row->addWidget(m_qualityBtn);

    m_keysBtn = makeToolBtn(FluentIcon::Keyboard, QStringLiteral("发送组合快捷键"));
    connect(m_keysBtn, &QAbstractButton::clicked, this, &RemoteSessionWindow::openSpecialKeysMenu);
    row->addWidget(m_keysBtn);

    m_audioBtn = makeToolBtn(FluentIcon::Audio, QStringLiteral("静音 / 取消静音远端音频"));
    connect(m_audioBtn, &QAbstractButton::clicked, this, [this]() {
        if (!m_session) return;
        const bool mute = !m_session->isAudioMuted();
        m_session->setAudioMuted(mute);
        m_audioBtn->setIconGlyph(mute ? FluentIcon::AudioMute : FluentIcon::Audio);
        FluentToast::showMessage(this, mute ? QStringLiteral("远端音频已静音") : QStringLiteral("远端音频已恢复"), FluentToast::Info, 1400);
    });
    row->addWidget(m_audioBtn);

    m_fileBtn = makeToolBtn(FluentIcon::Folder, QStringLiteral("双向文件传输"));
    connect(m_fileBtn, &QAbstractButton::clicked, this, &RemoteSessionWindow::openFileTransferDialog);
    row->addWidget(m_fileBtn);

    m_shotBtn = makeToolBtn(FluentIcon::Camera, QStringLiteral("保存远端屏幕截图"));
    connect(m_shotBtn, &QAbstractButton::clicked, this, &RemoteSessionWindow::captureScreenshot);
    row->addWidget(m_shotBtn);

    m_fullscreenBtn = makeToolBtn(FluentIcon::FullScreen, QStringLiteral("全屏模式 (F11 / Ctrl+Alt+F)"));
    connect(m_fullscreenBtn, &QAbstractButton::clicked, this, &RemoteSessionWindow::toggleFullscreen);
    row->addWidget(m_fullscreenBtn);

    m_pinBtn = makeToolBtn(FluentIcon::Pin, QStringLiteral("固定 / 自动隐藏控制条"));
    connect(m_pinBtn, &QAbstractButton::clicked, this, [this]() {
        m_toolbarPinned = !m_toolbarPinned;
        m_pinBtn->setIconGlyph(m_toolbarPinned ? FluentIcon::Pin : FluentIcon::Unpin);
        if (!m_toolbarPinned) {
            m_autoHideTimer->start();
        } else {
            m_autoHideTimer->stop();
            updateToolbarVisibility(true);
        }
    });
    row->addWidget(m_pinBtn);

    m_disconnectBtn = new FluentButton(QStringLiteral("断开"), FluentButton::Danger, m_toolbar);
    m_disconnectBtn->setCompact(true);
    m_disconnectBtn->setIconGlyph(FluentIcon::PowerOff);
    connect(m_disconnectBtn, &QAbstractButton::clicked, this, &QWidget::close);
    row->addWidget(m_disconnectBtn);

    m_handleTab = new TopHandleTab(this);
    m_handleTab->installEventFilter(this);
    m_handleTab->hide();

    m_autoHideTimer = new QTimer(this);
    m_autoHideTimer->setSingleShot(true);
    m_autoHideTimer->setInterval(2000);
    connect(m_autoHideTimer, &QTimer::timeout, this, [this]() {
        if (!m_toolbarPinned && !m_toolbar->underMouse()) {
            updateToolbarVisibility(false);
        }
    });

    auto refreshColors = [this]() {
        const auto& pal = FluentTheme::instance().palette();
        m_peerLabel->setStyleSheet(QStringLiteral("color: %1;").arg(pal.textPrimary.name(QColor::HexArgb)));
    };
    refreshColors();
    connect(&FluentTheme::instance(), &FluentTheme::themeChanged, this, refreshColors);

    m_toolbar->adjustSize();
    positionToolbar();
}

void RemoteSessionWindow::positionToolbar() {
    if (m_toolbar) {
        m_toolbar->adjustSize();
        const int x = (width() - m_toolbar->width()) / 2;
        m_toolbar->move(std::max(10, x), 10);
        m_toolbar->raise();
    }
    if (m_handleTab) {
        m_handleTab->move((width() - m_handleTab->width()) / 2, 0);
        m_handleTab->raise();
    }
}

void RemoteSessionWindow::updateToolbarVisibility(bool expanded) {
    m_toolbarExpanded = expanded;
    m_toolbar->setVisible(expanded);
    m_handleTab->setVisible(!expanded);
    positionToolbar();
}

bool RemoteSessionWindow::eventFilter(QObject* watched, QEvent* event) {
    if (watched == m_handleTab && (event->type() == QEvent::Enter || event->type() == QEvent::MouseButtonPress)) {
        updateToolbarVisibility(true);
        m_autoHideTimer->stop();
    } else if (watched == m_toolbar) {
        if (event->type() == QEvent::Enter) {
            m_autoHideTimer->stop();
        } else if (event->type() == QEvent::Leave && !m_toolbarPinned) {
            m_autoHideTimer->start();
        }
    }
    return QWidget::eventFilter(watched, event);
}

void RemoteSessionWindow::onAuthenticated(const QString& remoteHostName, const QVector<MonitorInfo>& monitors) {
    const QString endpointDesc = m_session->hostPort() > 0
                                     ? QStringLiteral("%1:%2").arg(m_session->hostAddress()).arg(m_session->hostPort())
                                     : QStringLiteral("ID %1").arg(m_session->hostAddress());
    setWindowTitle(QStringLiteral("Nyan-Desk · %1 (%2 · %3)")
                       .arg(remoteHostName, endpointDesc, m_session->transportLabel()));
    m_peerLabel->setText(remoteHostName);
    if (!m_session->remoteIdentityFingerprint().isEmpty()) {
        m_peerLabel->setToolTip(QStringLiteral("已通过 ECDSA-P256 TOFU 校验\n主机指纹: %1")
                                    .arg(m_session->remoteIdentityFingerprint()));
    }
    onMonitorsChanged(monitors, m_session->activeMonitor());

    const auto perms = m_session->permissions();
    m_canvas->setInputEnabled(perms.allowInput);
    m_fileBtn->setEnabled(perms.allowFileTransfer);
    m_audioBtn->setEnabled(perms.allowAudio);

    positionToolbar();
    if (m_session->hostPort() > 0) {
        emit sessionConnectedRecord(m_session->hostAddress(), m_session->hostPort(), remoteHostName, m_session->remoteDeviceId());
    }
    FluentToast::showMessage(this, QStringLiteral("已通过 %1 (AES-256-GCM) 连接至 %2").arg(m_session->transportLabel(), remoteHostName), FluentToast::Success);
}

void RemoteSessionWindow::onAuthFailed(const QString& reason) {
    m_canvas->setPlaceholderText(reason);
    QMessageBox::warning(this, QStringLiteral("连接失败"), reason);
    close();
}

void RemoteSessionWindow::onDisconnected(const QString& reason) {
    m_canvas->setPlaceholderText(reason);
    m_statsBadge->setText(QStringLiteral("已断开"));
    m_statsBadge->setTone(FluentBadge::Danger);
    FluentToast::showMessage(this, reason, FluentToast::Warning, 4000);
}

void RemoteSessionWindow::onMonitorsChanged(const QVector<MonitorInfo>& monitors, int activeIndex) {
    m_monitorCombo->blockSignals(true);
    m_monitorCombo->clear();
    for (const auto& m : monitors) {
        m_monitorCombo->addItem(m.name);
    }
    if (activeIndex >= 0 && activeIndex < monitors.size()) {
        m_monitorCombo->setCurrentIndex(activeIndex);
    }
    m_monitorCombo->blockSignals(false);
    positionToolbar();
}

void RemoteSessionWindow::onStatsUpdated(const SessionStats& stats) {
    const QString text = QStringLiteral("%1 · %2 · %3 FPS · %4 ms · %5 Mbps")
                             .arg(stats.transportLabel, stats.codecName)
                             .arg(static_cast<int>(stats.fps))
                             .arg(stats.rttMs)
                             .arg(stats.mbps, 0, 'f', 1);
    m_statsBadge->setText(text);
    m_statsBadge->setTone(stats.rttMs < 40 ? FluentBadge::Success : (stats.rttMs < 120 ? FluentBadge::Accent : FluentBadge::Warning));
    positionToolbar();
}

void RemoteSessionWindow::openQualityMenu() {
    if (!m_session) return;
    auto cfg = m_session->sessionConfig();

    QMenu menu(this);
    auto* codecMenu = menu.addMenu(QStringLiteral("视频编码"));
    auto* actH264 = codecMenu->addAction(QStringLiteral("H.264 硬件/低延迟流"));
    auto* actTile = codecMenu->addAction(QStringLiteral("Tile-Delta 清晰增量模式"));
    actH264->setCheckable(true);
    actTile->setCheckable(true);
    actH264->setChecked(cfg.preferredCodec == VideoCodecType::H264);
    actTile->setChecked(cfg.preferredCodec == VideoCodecType::TileDelta);
    connect(actH264, &QAction::triggered, this, [this, cfg]() mutable {
        cfg.preferredCodec = VideoCodecType::H264;
        m_session->updateConfig(cfg);
    });
    connect(actTile, &QAction::triggered, this, [this, cfg]() mutable {
        cfg.preferredCodec = VideoCodecType::TileDelta;
        m_session->updateConfig(cfg);
    });

    auto* qualMenu = menu.addMenu(QStringLiteral("画面质量"));
    const QList<QPair<QString, QualityPreset>> presets = {
        {QStringLiteral("流畅 (低带宽)"), QualityPreset::Smooth},
        {QStringLiteral("均衡 (推荐)"), QualityPreset::Balanced},
        {QStringLiteral("高清"), QualityPreset::High},
        {QStringLiteral("原画清晰"), QualityPreset::Ultra},
    };
    for (const auto& [label, preset] : presets) {
        auto* a = qualMenu->addAction(label);
        a->setCheckable(true);
        a->setChecked(cfg.quality == preset);
        connect(a, &QAction::triggered, this, [this, cfg, preset]() mutable {
            cfg.quality = preset;
            m_session->updateConfig(cfg);
        });
    }

    auto* fpsMenu = menu.addMenu(QStringLiteral("目标帧率"));
    for (uint8_t fps : {15, 30, 60}) {
        auto* a = fpsMenu->addAction(QStringLiteral("%1 FPS").arg(fps));
        a->setCheckable(true);
        a->setChecked(cfg.targetFps == fps);
        connect(a, &QAction::triggered, this, [this, cfg, fps]() mutable {
            cfg.targetFps = fps;
            m_session->updateConfig(cfg);
        });
    }

    menu.addSeparator();
    auto* clipAct = menu.addAction(QStringLiteral("启用双向剪贴板同步"));
    clipAct->setCheckable(true);
    clipAct->setChecked(cfg.clipboardEnabled);
    connect(clipAct, &QAction::toggled, this, [this, cfg](bool on) mutable {
        cfg.clipboardEnabled = on;
        m_session->updateConfig(cfg);
    });

    auto* audioAct = menu.addAction(QStringLiteral("启用远端音频流"));
    audioAct->setCheckable(true);
    audioAct->setChecked(cfg.audioEnabled);
    connect(audioAct, &QAction::toggled, this, [this, cfg](bool on) mutable {
        cfg.audioEnabled = on;
        m_session->updateConfig(cfg);
    });

    auto* audioCodecMenu = menu.addMenu(QStringLiteral("音频编码"));
    auto* actOpus = audioCodecMenu->addAction(QStringLiteral("Opus 48 kbps (抗丢包推荐)"));
    auto* actAdpcm = audioCodecMenu->addAction(QStringLiteral("IMA-ADPCM 384 kbps (兼容)"));
    actOpus->setCheckable(true);
    actAdpcm->setCheckable(true);
    actOpus->setChecked(cfg.preferredAudioCodec == AudioCodecType::Opus);
    actAdpcm->setChecked(cfg.preferredAudioCodec == AudioCodecType::ImaAdpcm);
    connect(actOpus, &QAction::triggered, this, [this, cfg]() mutable {
        cfg.preferredAudioCodec = AudioCodecType::Opus;
        m_session->updateConfig(cfg);
    });
    connect(actAdpcm, &QAction::triggered, this, [this, cfg]() mutable {
        cfg.preferredAudioCodec = AudioCodecType::ImaAdpcm;
        m_session->updateConfig(cfg);
    });

    menu.addSeparator();
    auto* keyframeAct = menu.addAction(QStringLiteral("强制刷新关键帧"));
    connect(keyframeAct, &QAction::triggered, m_session, &RemoteClientSession::requestKeyframe);

    menu.exec(m_qualityBtn->mapToGlobal(QPoint(0, m_qualityBtn->height() + 4)));
}

void RemoteSessionWindow::openSpecialKeysMenu() {
    if (!m_session) return;
    QMenu menu(this);
    connect(menu.addAction(QStringLiteral("发送 Ctrl + Shift + Esc (任务管理器)")), &QAction::triggered, this, [this]() {
        m_session->sendSpecialAction(SpecialKeyAction::TaskManager);
    });
    connect(menu.addAction(QStringLiteral("发送 Win + D (显示桌面)")), &QAction::triggered, this, [this]() {
        m_session->sendSpecialAction(SpecialKeyAction::ShowDesktop);
    });
    connect(menu.addAction(QStringLiteral("发送 Alt + Tab (切换窗口)")), &QAction::triggered, this, [this]() {
        m_session->sendSpecialAction(SpecialKeyAction::AltTab);
    });
    connect(menu.addAction(QStringLiteral("发送 Win + L (锁定远端计算机)")), &QAction::triggered, this, [this]() {
        m_session->sendSpecialAction(SpecialKeyAction::LockWorkstation);
    });
    menu.addSeparator();
    connect(menu.addAction(QStringLiteral("发送 Ctrl + Alt + Del (需服务权限)")), &QAction::triggered, this, [this]() {
        m_session->sendSpecialAction(SpecialKeyAction::CtrlAltDel);
    });
    menu.exec(m_keysBtn->mapToGlobal(QPoint(0, m_keysBtn->height() + 4)));
}

void RemoteSessionWindow::openFileTransferDialog() {
    if (!m_session || !m_session->fileTransfer()) return;
    if (!m_fileDialog) {
        m_fileDialog = new FileTransferDialog(m_session->fileTransfer(), m_session->remoteHostName(), this);
    }
    m_fileDialog->show();
    m_fileDialog->raise();
    m_fileDialog->activateWindow();
}

void RemoteSessionWindow::captureScreenshot() {
    const QImage img = m_canvas->currentFrame();
    if (img.isNull()) {
        FluentToast::showMessage(this, QStringLiteral("暂无可保存的远端画面"), FluentToast::Warning);
        return;
    }
    QString dir = QStandardPaths::writableLocation(QStandardPaths::PicturesLocation);
    if (dir.isEmpty()) dir = QStandardPaths::writableLocation(QStandardPaths::DesktopLocation);
    dir += QStringLiteral("/NyanDesk_Screenshots");
    QDir().mkpath(dir);

    const QString path = QStringLiteral("%1/NyanDesk_%2.png")
                             .arg(dir, QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss")));
    if (img.save(path, "PNG")) {
        FluentToast::showMessage(this, QStringLiteral("截图已保存：%1").arg(QDir::toNativeSeparators(path)), FluentToast::Success, 3200);
    } else {
        FluentToast::showMessage(this, QStringLiteral("截图保存失败"), FluentToast::Error);
    }
}

void RemoteSessionWindow::toggleFullscreen() {
    if (isFullScreen()) {
        showNormal();
        m_fullscreenBtn->setIconGlyph(FluentIcon::FullScreen);
    } else {
        showFullScreen();
        m_fullscreenBtn->setIconGlyph(FluentIcon::BackToWindow);
    }
}

void RemoteSessionWindow::resizeEvent(QResizeEvent* event) {
    QWidget::resizeEvent(event);
    positionToolbar();
}

void RemoteSessionWindow::showEvent(QShowEvent* event) {
    QWidget::showEvent(event);
    Win11WindowHelper::applyBackdrop(this, true, BackdropMode::None);
    positionToolbar();
}

void RemoteSessionWindow::keyPressEvent(QKeyEvent* event) {
    if (event->key() == Qt::Key_F11) {
        toggleFullscreen();
        event->accept();
        return;
    }
    QWidget::keyPressEvent(event);
}

void RemoteSessionWindow::closeEvent(QCloseEvent* event) {
    if (m_session) {
        m_session->disconnectFromHost();
    }
    emit sessionEnded();
    QWidget::closeEvent(event);
}

} // namespace nyandesk::ui
