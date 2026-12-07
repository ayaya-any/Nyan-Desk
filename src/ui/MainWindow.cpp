#include "ui/MainWindow.h"
#include "core/AppSettings.h"
#include "ui/AccountLoginDialog.h"
#include "ui/ConnectionApprovalDialog.h"
#include "ui/RemoteSessionWindow.h"
#include "ui/fluent/FluentTheme.h"

#include <QApplication>
#include <QClipboard>
#include <QCloseEvent>
#include <QDateTime>
#include <QIcon>
#include <QInputDialog>
#include <QMenu>
#include <QPixmap>
#include <QScrollArea>

namespace nyandesk::ui {

namespace {

QIcon createBrandAppIcon() {
    if (!FluentTheme::brandIcon().isNull()) {
        return FluentTheme::brandIcon();
    }
    QPixmap pm(64, 64);
    pm.fill(Qt::transparent);
    QPainter p(&pm);
    FluentTheme::drawBrandLogo(p, QRectF(4, 4, 56, 56), FluentTheme::instance().palette().accent);
    return QIcon(pm);
}

QScrollArea* wrapInScrollPage(QWidget* inner) {
    auto* scroll = new QScrollArea();
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidget(inner);
    scroll->viewport()->setAutoFillBackground(false);
    inner->setAutoFillBackground(false);
    return scroll;
}

QLabel* makeSectionHeading(const QString& text, QWidget* parent) {
    auto* lbl = new QLabel(text, parent);
    lbl->setFont(FluentTheme::subtitleFont());
    auto sync = [lbl]() {
        lbl->setStyleSheet(QStringLiteral("color: %1;").arg(FluentTheme::instance().palette().textPrimary.name(QColor::HexArgb)));
    };
    sync();
    QObject::connect(&FluentTheme::instance(), &FluentTheme::themeChanged, lbl, sync);
    return lbl;
}

QLabel* makeSecondaryLabel(const QString& text, QWidget* parent, bool caption = false) {
    auto* lbl = new QLabel(text, parent);
    lbl->setFont(caption ? FluentTheme::captionFont() : FluentTheme::bodyFont());
    auto sync = [lbl]() {
        lbl->setStyleSheet(QStringLiteral("color: %1;").arg(FluentTheme::instance().palette().textSecondary.name(QColor::HexArgb)));
    };
    sync();
    QObject::connect(&FluentTheme::instance(), &FluentTheme::themeChanged, lbl, sync);
    return lbl;
}

void clearLayout(QLayout* layout) {
    while (QLayoutItem* item = layout->takeAt(0)) {
        if (QWidget* w = item->widget()) {
            w->deleteLater();
        }
        delete item;
    }
}

QString formatTraffic(uint64_t bytes) {
    if (bytes < 1024 * 1024) {
        return QStringLiteral("%1 KB").arg(static_cast<double>(bytes) / 1024.0, 0, 'f', 1);
    }
    return QStringLiteral("%1 MB").arg(static_cast<double>(bytes) / (1024.0 * 1024.0), 0, 'f', 2);
}

QString formatDeviceIdDisplay(const QString& id) {
    if (id.size() == 9) {
        return QStringLiteral("%1 %2 %3").arg(id.mid(0, 3), id.mid(3, 3), id.mid(6, 3));
    }
    return id;
}

QString formatPeerNatLabel(NatType nat) {
    switch (nat) {
        case NatType::OpenOrCone: return QStringLiteral("P2P 打洞可用");
        case NatType::Symmetric:  return QStringLiteral("中继模式");
        case NatType::Unknown:
        default:                  return QStringLiteral("在线");
    }
}

} // namespace

MainWindow::MainWindow(QWidget* parent) : FluentWindow(QStringLiteral("Nyan-Desk 远程桌面"), parent) {
    setWindowIcon(createBrandAppIcon());

    m_hostServer = new RemoteHostServer(this);
    m_lanDiscovery = new LanDiscovery(this);
    m_rendezvous = new RendezvousClient(this);

    addNavPage(FluentIcon::RemoteDesktop, QStringLiteral("远程控制"), buildHomePage());
    m_sessionsNavBtn = addNavPage(FluentIcon::Devices, QStringLiteral("被控会话"), buildSessionsPage());
    addNavPage(FluentIcon::Settings, QStringLiteral("设置"), buildSettingsPage());
    addNavPage(FluentIcon::Info, QStringLiteral("关于"), buildAboutPage(), true);

    // TitleBar account entry button (ONLY visible when Relay Service is configured)
    m_accountTitleBtn = new FluentButton(QStringLiteral("登录"), FluentButton::Subtle, this);
    m_accountTitleBtn->setCompact(true);
    m_accountTitleBtn->setIconGlyph(FluentIcon::Person);
    m_accountTitleBtn->setToolTip(QStringLiteral("登录中继服务普通成员账号"));
    connect(m_accountTitleBtn, &QAbstractButton::clicked, this, &MainWindow::openAccountLoginDialog);
    addTitleBarAction(m_accountTitleBtn);

    setupTrayIcon();

    connect(m_hostServer, &RemoteHostServer::listeningStateChanged, this, &MainWindow::onHostListeningChanged);
    connect(m_hostServer, &RemoteHostServer::sessionsChanged, this, &MainWindow::onHostSessionsChanged);
    connect(m_hostServer, &RemoteHostServer::approvalRequested, this, &MainWindow::onApprovalRequested);
    connect(m_lanDiscovery, &LanDiscovery::peersUpdated, this, &MainWindow::onLanPeersUpdated);

    connect(m_rendezvous, &RendezvousClient::incomingHostP2pChannel, m_hostServer, &RemoteHostServer::attachIncomingP2pChannel);
    connect(m_rendezvous, &RendezvousClient::incomingHostRelaySocket, m_hostServer, &RemoteHostServer::attachIncomingRelaySocket);
    connect(m_rendezvous, &RendezvousClient::accountPeersUpdated, this, &MainWindow::onAccountPeersUpdated);
    connect(m_rendezvous, &RendezvousClient::registrationChanged, this, [this](bool registered, const QString& status, NatType) {
        if (!m_serviceStatusBadge) return;
        m_serviceStatusBadge->setText(status);
        const auto& s = AppSettings::instance();
        const bool needAccount = !registered && s.hasRelayServiceConfigured() && !s.hasServiceAccountSession();
        m_serviceStatusBadge->setTone(registered ? FluentBadge::Success
                                                 : (needAccount ? FluentBadge::Warning : FluentBadge::Neutral));
        m_serviceStatusBadge->setShowDot(registered || needAccount);
        refreshAccountEntryUi();
    });
    connect(m_rendezvous, &RendezvousClient::accountStateChanged, this, [this](bool loggedIn, const QString& username, const QString& displayName) {
        if (loggedIn && !username.isEmpty()) {
            auto& s = AppSettings::instance();
            if (s.hasServiceAccountSession() && (s.serviceAccountUsername() != username || s.serviceAccountDisplayName() != displayName)) {
                s.setServiceAccountSession(s.serviceAccountToken(), username, displayName);
            }
        }
        refreshAccountEntryUi();
    });
    connect(m_rendezvous, &RendezvousClient::accountSessionInvalidated, this, [this](const QString& reason) {
        AppSettings::instance().clearServiceAccountSession();
        refreshAccountEntryUi();
        FluentToast::showMessage(this, reason.isEmpty() ? QStringLiteral("账号登录状态已失效，请重新登录") : reason, FluentToast::Warning, 3600);
    });

    auto& cfg = AppSettings::instance();
    connect(&cfg, &AppSettings::appearanceChanged, this, []() {
        FluentTheme::instance().refresh();
    });
    connect(&cfg, &AppSettings::connectionsChanged, this, &MainWindow::rebuildHistoryGrid);
    connect(&cfg, &AppSettings::tempPasswordChanged, this, &MainWindow::refreshHostInfoDisplay);
    connect(&cfg, &AppSettings::accountSessionChanged, this, &MainWindow::refreshAccountEntryUi);
    connect(&cfg, &AppSettings::settingsChanged, this, [this]() {
        auto& s = AppSettings::instance();
        if (s.hostEnabled()) {
            m_hostServer->startListening(s.listenPort());
        } else {
            m_hostServer->stopListening();
        }
        if (s.lanDiscoveryEnabled()) {
            m_lanDiscovery->start();
        } else {
            m_lanDiscovery->stop();
        }
        applyServiceConfig();
        refreshHostInfoDisplay();
        refreshAccountEntryUi();
    });

    if (cfg.hostEnabled()) {
        m_hostServer->startListening(cfg.listenPort());
    } else {
        onHostListeningChanged(false, cfg.listenPort());
    }

    if (cfg.lanDiscoveryEnabled()) {
        m_lanDiscovery->start();
    }
    applyServiceConfig();

    refreshHostInfoDisplay();
    refreshAccountEntryUi();
    rebuildAccountPeersGrid();
    rebuildHistoryGrid();
    rebuildLanGrid();
    rebuildSessionsList();

    m_sessionRefreshTimer = new QTimer(this);
    m_sessionRefreshTimer->setInterval(2000);
    connect(m_sessionRefreshTimer, &QTimer::timeout, this, [this]() {
        if (!m_hostServer->activeSessions().isEmpty()) {
            rebuildSessionsList();
        }
    });
    m_sessionRefreshTimer->start();
}

MainWindow::~MainWindow() {
    if (m_rendezvous) {
        m_rendezvous->disconnect(this);
        m_rendezvous->stop();
    }
    if (m_lanDiscovery) {
        m_lanDiscovery->disconnect(this);
        m_lanDiscovery->stop();
    }
    if (m_hostServer) {
        m_hostServer->disconnect(this);
        m_hostServer->stopListening();
    }
}

void MainWindow::applyServiceConfig() {
    if (!m_rendezvous) return;
    auto& cfg = AppSettings::instance();
    if (cfg.hasRelayServiceConfigured()) {
        m_rendezvous->configure(cfg.serviceHost(),
                                cfg.serviceSignalPort(),
                                cfg.serviceSignalPort(),
                                cfg.serviceStunSecondaryPort(),
                                cfg.serviceRelayPort(),
                                cfg.serviceUseTls(),
                                cfg.serviceCertFingerprint(),
                                cfg.serviceAccountToken());
        m_rendezvous->start();
    } else {
        m_rendezvous->stop();
    }
}

bool MainWindow::isAccountEntryVisible() const {
    return m_accountTitleBtn && !m_accountTitleBtn->isHidden();
}

void MainWindow::refreshAccountEntryUi() {
    auto& cfg = AppSettings::instance();
    const bool showEntry = cfg.hasRelayServiceConfigured();
    const bool loggedIn = showEntry && cfg.hasServiceAccountSession() && !cfg.serviceAccountUsername().isEmpty();

    const QString displayName = cfg.serviceAccountDisplayName().isEmpty()
                                    ? cfg.serviceAccountUsername()
                                    : cfg.serviceAccountDisplayName();

    if (m_accountTitleBtn) {
        m_accountTitleBtn->setVisible(showEntry);
        if (loggedIn) {
            m_accountTitleBtn->setText(displayName);
            m_accountTitleBtn->setVariant(FluentButton::Subtle);
            m_accountTitleBtn->setToolTip(QStringLiteral("已登录普通成员 @%1（点击管理或退出）").arg(cfg.serviceAccountUsername()));
        } else {
            m_accountTitleBtn->setText(QStringLiteral("登录"));
            m_accountTitleBtn->setVariant(FluentButton::Primary);
            m_accountTitleBtn->setToolTip(QStringLiteral("连接中继服务器必须先登录普通成员账号"));
        }
    }

    if (m_homeAccountBtn) {
        m_homeAccountBtn->setVisible(showEntry);
        if (loggedIn) {
            m_homeAccountBtn->setText(QStringLiteral("@%1").arg(cfg.serviceAccountUsername()));
            m_homeAccountBtn->setVariant(FluentButton::Subtle);
        } else {
            m_homeAccountBtn->setText(QStringLiteral("登录"));
            m_homeAccountBtn->setVariant(FluentButton::Primary);
        }
    }

    if (m_relayAccountRow) {
        m_relayAccountRow->setVisible(showEntry);
        if (loggedIn) {
            m_relayAccountRow->setDescription(
                QStringLiteral("已登录普通成员：%1 (@%2) · 本机设备已自动归属至该成员名下")
                    .arg(displayName, cfg.serviceAccountUsername()));
        } else {
            m_relayAccountRow->setDescription(
                QStringLiteral("连接中继服务器必须登录普通成员账号（管理员账号仅限登录后台管理页）"));
        }
    }
    if (m_relayAccountLoginBtn) {
        m_relayAccountLoginBtn->setText(loggedIn ? QStringLiteral("账号管理") : QStringLiteral("登录"));
        m_relayAccountLoginBtn->setVariant(loggedIn ? FluentButton::Standard : FluentButton::Primary);
    }
    if (m_relayAccountLogoutBtn) {
        m_relayAccountLogoutBtn->setVisible(loggedIn);
    }
    if (m_accountPeersSection) {
        m_accountPeersSection->setVisible(loggedIn);
    }
    if (!loggedIn && !m_accountPeers.isEmpty()) {
        m_accountPeers.clear();
        rebuildAccountPeersGrid();
    }
}

void MainWindow::openAccountLoginDialog() {
    auto& cfg = AppSettings::instance();
    if (!cfg.hasRelayServiceConfigured()) {
        FluentToast::showMessage(this, QStringLiteral("请先在设置中配置并启用中继服务"), FluentToast::Warning);
        return;
    }
    AccountLoginDialog dlg(m_rendezvous, this);
    if (dlg.exec() == QDialog::Accepted) {
        refreshAccountEntryUi();
        if (cfg.hasServiceAccountSession()) {
            FluentToast::showMessage(
                this,
                QStringLiteral("已登录普通成员：%1 (@%2)")
                    .arg(cfg.serviceAccountDisplayName(), cfg.serviceAccountUsername()),
                FluentToast::Success);
        }
    } else {
        refreshAccountEntryUi();
    }
}

QWidget* MainWindow::buildHomePage() {
    auto* inner = new QWidget();
    auto* lay = new QVBoxLayout(inner);
    lay->setContentsMargins(28, 22, 28, 28);
    lay->setSpacing(18);

    // Hero title
    auto* headerLbl = new QLabel(QStringLiteral("远程桌面控制台"), inner);
    headerLbl->setFont(FluentTheme::titleLargeFont());
    auto syncTitle = [headerLbl]() {
        headerLbl->setStyleSheet(QStringLiteral("color: %1;").arg(FluentTheme::instance().palette().textPrimary.name(QColor::HexArgb)));
    };
    syncTitle();
    connect(&FluentTheme::instance(), &FluentTheme::themeChanged, headerLbl, syncTitle);
    lay->addWidget(headerLbl);

    // ---- Top Two-Column Hero Cards ----
    auto* heroRow = new QHBoxLayout();
    heroRow->setSpacing(16);

    // Left Card: This Device (Host)
    auto* hostCard = new FluentCard(inner);
    auto* hostLay = new QVBoxLayout(hostCard);
    hostLay->setContentsMargins(20, 18, 20, 18);
    hostLay->setSpacing(12);

    auto* hostTop = new QHBoxLayout();
    hostTop->addWidget(makeSectionHeading(QStringLiteral("允许控制本机"), hostCard));
    hostTop->addStretch(1);
    m_hostCardBadge = new FluentBadge(QStringLiteral("监听中"), FluentBadge::Success, hostCard);
    m_hostCardBadge->setShowDot(true);
    hostTop->addWidget(m_hostCardBadge);
    m_hostSwitch = new FluentToggleSwitch(hostCard);
    m_hostSwitch->setChecked(AppSettings::instance().hostEnabled());
    connect(m_hostSwitch, &QAbstractButton::toggled, this, [](bool on) {
        AppSettings::instance().setHostEnabled(on);
    });
    hostTop->addWidget(m_hostSwitch);
    hostLay->addLayout(hostTop);

    hostLay->addWidget(makeSecondaryLabel(QStringLiteral("本机识别码与直连地址"), hostCard, true));

    m_deviceIdLabel = new QLabel(hostCard);
    m_deviceIdLabel->setFont(FluentTheme::monoFont(20));
    m_deviceIdLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
    auto syncAccentLbl = [this]() {
        m_deviceIdLabel->setStyleSheet(QStringLiteral("color: %1;").arg(FluentTheme::instance().palette().accentText.name()));
    };
    syncAccentLbl();
    connect(&FluentTheme::instance(), &FluentTheme::themeChanged, this, syncAccentLbl);
    hostLay->addWidget(m_deviceIdLabel);

    auto* addrRow = new QHBoxLayout();
    m_localAddrLabel = new QLabel(hostCard);
    m_localAddrLabel->setFont(FluentTheme::monoFont(11));
    m_localAddrLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
    auto syncAddr = [this]() {
        m_localAddrLabel->setStyleSheet(QStringLiteral("color: %1;").arg(FluentTheme::instance().palette().textPrimary.name(QColor::HexArgb)));
    };
    syncAddr();
    connect(&FluentTheme::instance(), &FluentTheme::themeChanged, this, syncAddr);
    addrRow->addWidget(m_localAddrLabel, 1);

    auto* copyAddrBtn = new FluentButton(QStringLiteral("复制地址"), FluentButton::Subtle, hostCard);
    copyAddrBtn->setCompact(true);
    copyAddrBtn->setIconGlyph(FluentIcon::Copy);
    connect(copyAddrBtn, &QAbstractButton::clicked, this, [this]() {
        const QString ip = LanDiscovery::localIpv4Addresses().first();
        const QString addr = QStringLiteral("%1:%2").arg(ip).arg(AppSettings::instance().listenPort());
        QGuiApplication::clipboard()->setText(addr);
        FluentToast::showMessage(this, QStringLiteral("已复制本机直连地址：%1").arg(addr), FluentToast::Success);
    });
    addrRow->addWidget(copyAddrBtn);
    hostLay->addLayout(addrRow);

    // Temp password bar
    auto* pwdTitle = makeSecondaryLabel(QStringLiteral("临时访问密码（本次启动有效）"), hostCard, true);
    hostLay->addWidget(pwdTitle);

    auto* pwdRow = new QHBoxLayout();
    m_tempPwdLabel = new QLabel(hostCard);
    m_tempPwdLabel->setFont(FluentTheme::monoFont(16));
    auto syncPwd = [this]() {
        m_tempPwdLabel->setStyleSheet(QStringLiteral("color: %1; letter-spacing: 2px;")
                                          .arg(FluentTheme::instance().palette().textPrimary.name(QColor::HexArgb)));
    };
    syncPwd();
    connect(&FluentTheme::instance(), &FluentTheme::themeChanged, this, syncPwd);
    pwdRow->addWidget(m_tempPwdLabel, 1);

    auto* eyeBtn = new FluentButton({}, FluentButton::Subtle, hostCard);
    eyeBtn->setCompact(true);
    eyeBtn->setIconGlyph(FluentIcon::EyeOff);
    eyeBtn->setToolTip(QStringLiteral("显示 / 隐藏密码"));
    connect(eyeBtn, &QAbstractButton::clicked, this, [this, eyeBtn]() {
        m_tempPwdVisible = !m_tempPwdVisible;
        eyeBtn->setIconGlyph(m_tempPwdVisible ? FluentIcon::EyeOff : FluentIcon::Eye);
        refreshHostInfoDisplay();
    });

    auto* copyPwdBtn = new FluentButton({}, FluentButton::Subtle, hostCard);
    copyPwdBtn->setCompact(true);
    copyPwdBtn->setIconGlyph(FluentIcon::Copy);
    copyPwdBtn->setToolTip(QStringLiteral("复制临时密码"));
    connect(copyPwdBtn, &QAbstractButton::clicked, this, [this]() {
        QGuiApplication::clipboard()->setText(AppSettings::instance().tempPassword());
        FluentToast::showMessage(this, QStringLiteral("已复制临时访问密码"), FluentToast::Success);
    });

    auto* refreshPwdBtn = new FluentButton({}, FluentButton::Subtle, hostCard);
    refreshPwdBtn->setCompact(true);
    refreshPwdBtn->setIconGlyph(FluentIcon::Refresh);
    refreshPwdBtn->setToolTip(QStringLiteral("重新生成随机密码"));
    connect(refreshPwdBtn, &QAbstractButton::clicked, this, [this]() {
        AppSettings::instance().regenerateTempPassword();
        FluentToast::showMessage(this, QStringLiteral("已刷新临时访问密码"), FluentToast::Info);
    });

    pwdRow->addWidget(eyeBtn);
    pwdRow->addWidget(copyPwdBtn);
    pwdRow->addWidget(refreshPwdBtn);
    hostLay->addLayout(pwdRow);

    auto* secFooter = new QHBoxLayout();
    secFooter->setSpacing(8);
    auto* secBadge = new FluentBadge(QStringLiteral("AES-256-GCM"), FluentBadge::Accent, hostCard);
    m_serviceStatusBadge = new FluentBadge(QStringLiteral("未启用中继服务"), FluentBadge::Neutral, hostCard);
    m_homeAccountBtn = new FluentButton(QStringLiteral("登录"), FluentButton::Standard, hostCard);
    m_homeAccountBtn->setCompact(true);
    m_homeAccountBtn->setIconGlyph(FluentIcon::Person);
    m_homeAccountBtn->setVisible(false);
    connect(m_homeAccountBtn, &QAbstractButton::clicked, this, &MainWindow::openAccountLoginDialog);
    secFooter->addWidget(secBadge);
    secFooter->addWidget(m_serviceStatusBadge);
    secFooter->addStretch(1);
    secFooter->addWidget(m_homeAccountBtn);
    hostLay->addLayout(secFooter);

    heroRow->addWidget(hostCard, 1);

    // Right Card: Connect to Remote (Client)
    auto* connCard = new FluentCard(inner);
    auto* connLay = new QVBoxLayout(connCard);
    connLay->setContentsMargins(20, 18, 20, 18);
    connLay->setSpacing(11);

    auto* connTop = new QHBoxLayout();
    connTop->addWidget(makeSectionHeading(QStringLiteral("连接远程桌面"), connCard));
    connTop->addStretch(1);
    auto* selfTestBtn = new FluentButton(QStringLiteral("本机回环测试"), FluentButton::Subtle, connCard);
    selfTestBtn->setCompact(true);
    selfTestBtn->setIconGlyph(FluentIcon::Play);
    selfTestBtn->setToolTip(QStringLiteral("自动填入 127.0.0.1 与本机临时密码用于快速验证"));
    connect(selfTestBtn, &QAbstractButton::clicked, this, [this]() {
        m_targetAddrEdit->setText(QStringLiteral("127.0.0.1:%1").arg(AppSettings::instance().listenPort()));
        m_targetPwdEdit->setText(AppSettings::instance().tempPassword());
        FluentToast::showMessage(this, QStringLiteral("已填入本机回环地址与密码，点击「立即连接」即可体验"), FluentToast::Info);
    });
    connTop->addWidget(selfTestBtn);
    connLay->addLayout(connTop);

    connLay->addWidget(makeSecondaryLabel(QStringLiteral("远程设备码 (9位) 或 IP / IP:端口"), connCard, true));
    m_targetAddrEdit = new FluentLineEdit(connCard);
    m_targetAddrEdit->setPlaceholderText(QStringLiteral("输入 9 位设备码（打洞/中继）或 192.168.1.100:19527（直连）"));
    connLay->addWidget(m_targetAddrEdit);

    connLay->addWidget(makeSecondaryLabel(QStringLiteral("访问密码（同账号设备码可留空免密直连）"), connCard, true));
    m_targetPwdEdit = new FluentLineEdit(connCard);
    m_targetPwdEdit->setPlaceholderText(QStringLiteral("输入远端 6 位临时密码或固定密码（同账号可留空）"));
    m_targetPwdEdit->setPasswordToggleEnabled(true);
    connLay->addWidget(m_targetPwdEdit);

    auto* optRow = new QHBoxLayout();
    optRow->setSpacing(10);

    m_quickCodecCombo = new FluentComboBox(connCard);
    m_quickCodecCombo->addItem(QStringLiteral("H.264 流畅流"), static_cast<int>(VideoCodecType::H264));
    m_quickCodecCombo->addItem(QStringLiteral("Tile-Delta 清晰模式"), static_cast<int>(VideoCodecType::TileDelta));
    m_quickCodecCombo->setCurrentIndex(AppSettings::instance().preferredCodec() == VideoCodecType::H264 ? 0 : 1);

    m_quickQualityCombo = new FluentComboBox(connCard);
    m_quickQualityCombo->addItem(QStringLiteral("画质：流畅"), static_cast<int>(QualityPreset::Smooth));
    m_quickQualityCombo->addItem(QStringLiteral("画质：均衡"), static_cast<int>(QualityPreset::Balanced));
    m_quickQualityCombo->addItem(QStringLiteral("画质：高清"), static_cast<int>(QualityPreset::High));
    m_quickQualityCombo->addItem(QStringLiteral("画质：原画"), static_cast<int>(QualityPreset::Ultra));
    m_quickQualityCombo->setCurrentIndex(static_cast<int>(AppSettings::instance().defaultQuality()));

    optRow->addWidget(m_quickCodecCombo, 1);
    optRow->addWidget(m_quickQualityCombo, 1);
    connLay->addLayout(optRow);

    auto* connectBtn = new FluentButton(QStringLiteral("立即连接远程桌面"), FluentButton::Primary, connCard);
    connectBtn->setIconGlyph(FluentIcon::Plug);
    connectBtn->setMinimumHeight(38);
    connect(connectBtn, &QAbstractButton::clicked, this, &MainWindow::onConnectClicked);
    connect(m_targetAddrEdit, &QLineEdit::returnPressed, this, &MainWindow::onConnectClicked);
    connect(m_targetPwdEdit, &QLineEdit::returnPressed, this, &MainWindow::onConnectClicked);
    connLay->addWidget(connectBtn);

    heroRow->addWidget(connCard, 1);
    lay->addLayout(heroRow);

    // ---- Same-Account Online Devices Section (Passwordless Direct Connect) ----
    m_accountPeersSection = new QWidget(inner);
    auto* acctPeersSecLay = new QVBoxLayout(m_accountPeersSection);
    acctPeersSecLay->setContentsMargins(0, 0, 0, 0);
    acctPeersSecLay->setSpacing(10);

    auto* acctPeersHeader = new QHBoxLayout();
    acctPeersHeader->addWidget(makeSectionHeading(QStringLiteral("我的账号可用设备"), m_accountPeersSection));
    auto* acctTrustBadge = new FluentBadge(QStringLiteral("同账号免密直连"), FluentBadge::Success, m_accountPeersSection);
    acctTrustBadge->setShowDot(true);
    acctPeersHeader->addWidget(acctTrustBadge);
    acctPeersHeader->addStretch(1);
    auto* refreshAcctPeersBtn = new FluentButton(QStringLiteral("刷新设备"), FluentButton::Standard, m_accountPeersSection);
    refreshAcctPeersBtn->setCompact(true);
    refreshAcctPeersBtn->setIconGlyph(FluentIcon::Refresh);
    connect(refreshAcctPeersBtn, &QAbstractButton::clicked, this, [this]() {
        if (m_rendezvous && m_rendezvous->isRegistered()) {
            m_rendezvous->requestAccountPeers();
            FluentToast::showMessage(this, QStringLiteral("已刷新当前账号下的在线设备列表"), FluentToast::Info, 1500);
        } else {
            FluentToast::showMessage(this, QStringLiteral("中继服务正在连接中，请稍候重试"), FluentToast::Warning, 1800);
        }
    });
    acctPeersHeader->addWidget(refreshAcctPeersBtn);
    acctPeersSecLay->addLayout(acctPeersHeader);

    m_accountPeersContainer = new QWidget(m_accountPeersSection);
    m_accountPeersGrid = new QGridLayout(m_accountPeersContainer);
    m_accountPeersGrid->setContentsMargins(0, 0, 0, 0);
    m_accountPeersGrid->setSpacing(12);
    acctPeersSecLay->addWidget(m_accountPeersContainer);

    m_accountPeersSection->setVisible(false);
    lay->addWidget(m_accountPeersSection);

    // ---- LAN Discovery Section ----
    auto* lanHeader = new QHBoxLayout();
    lanHeader->addWidget(makeSectionHeading(QStringLiteral("局域网在线设备"), inner));
    lanHeader->addStretch(1);
    auto* scanBtn = new FluentButton(QStringLiteral("刷新发现"), FluentButton::Standard, inner);
    scanBtn->setCompact(true);
    scanBtn->setIconGlyph(FluentIcon::Wifi);
    connect(scanBtn, &QAbstractButton::clicked, this, [this]() {
        m_lanDiscovery->broadcastNow();
        FluentToast::showMessage(this, QStringLiteral("已发送局域网设备广播探测"), FluentToast::Info, 1600);
    });
    lanHeader->addWidget(scanBtn);
    lay->addLayout(lanHeader);

    m_lanContainer = new QWidget(inner);
    m_lanGrid = new QGridLayout(m_lanContainer);
    m_lanGrid->setContentsMargins(0, 0, 0, 0);
    m_lanGrid->setSpacing(12);
    lay->addWidget(m_lanContainer);

    // ---- Connection History & Favorites ----
    lay->addWidget(makeSectionHeading(QStringLiteral("最近连接与收藏"), inner));
    m_historyContainer = new QWidget(inner);
    m_historyGrid = new QGridLayout(m_historyContainer);
    m_historyGrid->setContentsMargins(0, 0, 0, 0);
    m_historyGrid->setSpacing(12);
    lay->addWidget(m_historyContainer);

    lay->addStretch(1);
    return wrapInScrollPage(inner);
}

QWidget* MainWindow::buildSessionsPage() {
    auto* inner = new QWidget();
    auto* lay = new QVBoxLayout(inner);
    lay->setContentsMargins(28, 22, 28, 28);
    lay->setSpacing(16);

    auto* title = new QLabel(QStringLiteral("当前被控会话监控"), inner);
    title->setFont(FluentTheme::titleLargeFont());
    auto syncTitle = [title]() {
        title->setStyleSheet(QStringLiteral("color: %1;").arg(FluentTheme::instance().palette().textPrimary.name(QColor::HexArgb)));
    };
    syncTitle();
    connect(&FluentTheme::instance(), &FluentTheme::themeChanged, title, syncTitle);
    lay->addWidget(title);

    lay->addWidget(makeSecondaryLabel(QStringLiteral("实时查看接入本机的远程主控端，可随时动态调整权限或一键断开会话。"), inner));

    m_sessionsListHost = new QWidget(inner);
    m_sessionsListLayout = new QVBoxLayout(m_sessionsListHost);
    m_sessionsListLayout->setContentsMargins(0, 0, 0, 0);
    m_sessionsListLayout->setSpacing(12);
    lay->addWidget(m_sessionsListHost);
    lay->addStretch(1);

    return wrapInScrollPage(inner);
}

QWidget* MainWindow::buildSettingsPage() {
    auto* inner = new QWidget();
    auto* lay = new QVBoxLayout(inner);
    lay->setContentsMargins(28, 22, 28, 28);
    lay->setSpacing(10);

    auto* title = new QLabel(QStringLiteral("系统设置"), inner);
    title->setFont(FluentTheme::titleLargeFont());
    auto syncTitle = [title]() {
        title->setStyleSheet(QStringLiteral("color: %1;").arg(FluentTheme::instance().palette().textPrimary.name(QColor::HexArgb)));
    };
    syncTitle();
    connect(&FluentTheme::instance(), &FluentTheme::themeChanged, title, syncTitle);
    lay->addWidget(title);

    auto& cfg = AppSettings::instance();

    // ---- Appearance ----
    lay->addSpacing(6);
    lay->addWidget(makeSectionHeading(QStringLiteral("外观与 Windows 11 材质"), inner));

    auto* themeCombo = new FluentComboBox(inner);
    themeCombo->setFixedWidth(180);
    themeCombo->addItem(QStringLiteral("跟随 Windows 系统"), static_cast<int>(ThemeMode::System));
    themeCombo->addItem(QStringLiteral("浅色模式 (Light)"), static_cast<int>(ThemeMode::Light));
    themeCombo->addItem(QStringLiteral("深色模式 (Dark)"), static_cast<int>(ThemeMode::Dark));
    themeCombo->setCurrentIndex(static_cast<int>(cfg.themeMode()));
    connect(themeCombo, qOverload<int>(&QComboBox::currentIndexChanged), this, [](int idx) {
        AppSettings::instance().setThemeMode(static_cast<ThemeMode>(idx));
    });
    lay->addWidget(new FluentSettingRow(FluentIcon::Sun, QStringLiteral("主题色彩"), QStringLiteral("自动适配 Windows 11 深色/浅色主题与系统强调色"), themeCombo, inner));

    auto* backdropCombo = new FluentComboBox(inner);
    backdropCombo->setFixedWidth(180);
    backdropCombo->addItem(QStringLiteral("Mica 云母材质"), static_cast<int>(BackdropMode::Mica));
    backdropCombo->addItem(QStringLiteral("Mica Alt 增强云母"), static_cast<int>(BackdropMode::MicaAlt));
    backdropCombo->addItem(QStringLiteral("Acrylic 亚克力毛玻璃"), static_cast<int>(BackdropMode::Acrylic));
    backdropCombo->addItem(QStringLiteral("纯色背景"), static_cast<int>(BackdropMode::None));
    backdropCombo->setCurrentIndex(static_cast<int>(cfg.backdropMode()));
    connect(backdropCombo, qOverload<int>(&QComboBox::currentIndexChanged), this, [](int idx) {
        AppSettings::instance().setBackdropMode(static_cast<BackdropMode>(idx));
    });
    lay->addWidget(new FluentSettingRow(FluentIcon::Monitor, QStringLiteral("窗口背景材质"), QStringLiteral("调用 Win11 DWM 原生桌面透视材质"), backdropCombo, inner));

    // ---- Security ----
    lay->addSpacing(10);
    lay->addWidget(makeSectionHeading(QStringLiteral("安全与被控接入"), inner));

    auto* portSpin = new FluentSpinBox(inner);
    portSpin->setRange(1024, 65535);
    portSpin->setValue(cfg.listenPort());
    portSpin->setFixedWidth(120);
    connect(portSpin, &QSpinBox::editingFinished, this, [this, portSpin]() {
        AppSettings::instance().setListenPort(static_cast<uint16_t>(portSpin->value()));
        FluentToast::showMessage(this, QStringLiteral("监听端口已更新为 %1").arg(portSpin->value()), FluentToast::Success);
    });
    lay->addWidget(new FluentSettingRow(FluentIcon::Plug, QStringLiteral("TCP 监听端口"), QStringLiteral("本机作为被控端接收直连的端口号（默认 19527）"), portSpin, inner));

    auto* unattBtns = new QWidget(inner);
    auto* unattLay = new QHBoxLayout(unattBtns);
    unattLay->setContentsMargins(0, 0, 0, 0);
    unattLay->setSpacing(8);
    auto* setUnattBtn = new FluentButton(QStringLiteral("设置固定密码"), FluentButton::Standard, unattBtns);
    setUnattBtn->setCompact(true);
    auto* clearUnattBtn = new FluentButton(QStringLiteral("清除"), FluentButton::Subtle, unattBtns);
    clearUnattBtn->setCompact(true);
    unattLay->addWidget(setUnattBtn);
    unattLay->addWidget(clearUnattBtn);

    m_unattendedRow = new FluentSettingRow(
        FluentIcon::Lock,
        QStringLiteral("无人值守固定密码"),
        cfg.hasUnattendedPassword() ? QStringLiteral("已设置（使用 PBKDF2-HMAC-SHA256 10,000 轮安全存储）") : QStringLiteral("未设置，仅允许使用临时随机密码连接"),
        unattBtns,
        inner);
    connect(setUnattBtn, &QAbstractButton::clicked, this, [this]() {
        bool ok = false;
        const QString pwd = QInputDialog::getText(this, QStringLiteral("设置无人值守密码"), QStringLiteral("请输入至少 6 位固定访问密码："), QLineEdit::Password, {}, &ok);
        if (ok) {
            if (pwd.size() < 6) {
                FluentToast::showMessage(this, QStringLiteral("固定密码长度至少需要 6 位"), FluentToast::Warning);
                return;
            }
            AppSettings::instance().setUnattendedPassword(pwd);
            m_unattendedRow->setDescription(QStringLiteral("已设置（使用 PBKDF2-HMAC-SHA256 10,000 轮安全存储）"));
            FluentToast::showMessage(this, QStringLiteral("无人值守固定密码已保存"), FluentToast::Success);
        }
    });
    connect(clearUnattBtn, &QAbstractButton::clicked, this, [this]() {
        AppSettings::instance().clearUnattendedPassword();
        m_unattendedRow->setDescription(QStringLiteral("未设置，仅允许使用临时随机密码连接"));
        FluentToast::showMessage(this, QStringLiteral("已清除无人值守固定密码"), FluentToast::Info);
    });
    lay->addWidget(m_unattendedRow);

    auto* idBtns = new QWidget(inner);
    auto* idLay = new QHBoxLayout(idBtns);
    idLay->setContentsMargins(0, 0, 0, 0);
    idLay->setSpacing(8);
    auto* copyFpBtn = new FluentButton(QStringLiteral("复制本机指纹"), FluentButton::Standard, idBtns);
    copyFpBtn->setCompact(true);
    auto* clearTofuBtn = new FluentButton(QStringLiteral("清除受信任主机"), FluentButton::Subtle, idBtns);
    clearTofuBtn->setCompact(true);
    idLay->addWidget(copyFpBtn);
    idLay->addWidget(clearTofuBtn);
    connect(copyFpBtn, &QAbstractButton::clicked, this, [this]() {
        QGuiApplication::clipboard()->setText(AppSettings::instance().hostIdentityFingerprint());
        FluentToast::showMessage(this, QStringLiteral("已复制本机 ECDSA-P256 长期身份指纹"), FluentToast::Success);
    });
    connect(clearTofuBtn, &QAbstractButton::clicked, this, [this]() {
        AppSettings::instance().clearTrustedHosts();
        FluentToast::showMessage(this, QStringLiteral("已清除全部 TOFU 受信任主机指纹缓存"), FluentToast::Info);
    });
    const QString fpPreview = cfg.hostIdentityFingerprint().left(23) + QStringLiteral("...");
    lay->addWidget(new FluentSettingRow(
        FluentIcon::Shield,
        QStringLiteral("主机身份签名与 TOFU 防劫持"),
        QStringLiteral("本机 ECDSA-P256 指纹：%1").arg(fpPreview),
        idBtns,
        inner));

    auto* approvalSw = new FluentToggleSwitch(inner);
    approvalSw->setChecked(cfg.requireApproval());
    connect(approvalSw, &QAbstractButton::toggled, this, [](bool on) {
        AppSettings::instance().setRequireApproval(on);
    });
    lay->addWidget(new FluentSettingRow(FluentIcon::Shield, QStringLiteral("接入前弹窗人工确认"), QStringLiteral("开启后，密码验证通过仍需本机手动点击「允许接入」"), approvalSw, inner));

    // ---- Video & Audio ----
    lay->addSpacing(10);
    lay->addWidget(makeSectionHeading(QStringLiteral("画面采集、编解码与外设"), inner));

    auto* capCombo = new FluentComboBox(inner);
    capCombo->setFixedWidth(200);
    capCombo->addItem(QStringLiteral("自动 (DXGI 桌面复制优先)"), static_cast<int>(CaptureBackend::AutoDxgi));
    capCombo->addItem(QStringLiteral("强制 GDI 兼容模式"), static_cast<int>(CaptureBackend::ForceGdi));
    capCombo->setCurrentIndex(static_cast<int>(cfg.captureBackend()));
    connect(capCombo, qOverload<int>(&QComboBox::currentIndexChanged), this, [](int idx) {
        AppSettings::instance().setCaptureBackend(static_cast<CaptureBackend>(idx));
    });
    lay->addWidget(new FluentSettingRow(FluentIcon::Monitor, QStringLiteral("屏幕捕获引擎"), QStringLiteral("DXGI Desktop Duplication 性能最佳，失败时自动回退至 GDI"), capCombo, inner));

    auto* fpsCombo = new FluentComboBox(inner);
    fpsCombo->setFixedWidth(180);
    fpsCombo->addItem(QStringLiteral("15 FPS (省流)"), 15);
    fpsCombo->addItem(QStringLiteral("30 FPS (推荐)"), 30);
    fpsCombo->addItem(QStringLiteral("60 FPS (丝滑)"), 60);
    const int fpsIdx = cfg.targetFps() >= 50 ? 2 : (cfg.targetFps() >= 25 ? 1 : 0);
    fpsCombo->setCurrentIndex(fpsIdx);
    connect(fpsCombo, qOverload<int>(&QComboBox::currentIndexChanged), this, [fpsCombo](int) {
        AppSettings::instance().setTargetFps(static_cast<uint8_t>(fpsCombo->currentData().toInt()));
    });
    lay->addWidget(new FluentSettingRow(FluentIcon::Play, QStringLiteral("默认目标帧率"), QStringLiteral("主控端连接时请求的默认最大帧率"), fpsCombo, inner));

    auto* audioSw = new FluentToggleSwitch(inner);
    audioSw->setChecked(cfg.audioEnabled());
    connect(audioSw, &QAbstractButton::toggled, this, [](bool on) {
        AppSettings::instance().setAudioEnabled(on);
    });
    lay->addWidget(new FluentSettingRow(FluentIcon::Audio, QStringLiteral("启用远程音频转发"), QStringLiteral("通过 Windows WASAPI 环回采集，默认使用低延迟 Opus 48 kbps（支持 FEC 抗丢包）"), audioSw, inner));

    auto* audioCodecCombo = new FluentComboBox(inner);
    audioCodecCombo->setFixedWidth(210);
    audioCodecCombo->addItem(QStringLiteral("Opus 48 kbps (推荐 · 抗丢包)"), static_cast<int>(AudioCodecType::Opus));
    audioCodecCombo->addItem(QStringLiteral("IMA-ADPCM 384 kbps (兼容回落)"), static_cast<int>(AudioCodecType::ImaAdpcm));
    audioCodecCombo->setCurrentIndex(cfg.preferredAudioCodec() == AudioCodecType::ImaAdpcm ? 1 : 0);
    connect(audioCodecCombo, qOverload<int>(&QComboBox::currentIndexChanged), this, [audioCodecCombo](int) {
        AppSettings::instance().setPreferredAudioCodec(static_cast<AudioCodecType>(audioCodecCombo->currentData().toInt()));
    });
    lay->addWidget(new FluentSettingRow(FluentIcon::Audio, QStringLiteral("默认音频编码器"), QStringLiteral("Opus 可将音频带宽降低 ~88% 并支持丢包隐藏 (PLC)"), audioCodecCombo, inner));

    auto* clipSw = new FluentToggleSwitch(inner);
    clipSw->setChecked(cfg.clipboardSyncEnabled());
    connect(clipSw, &QAbstractButton::toggled, this, [](bool on) {
        AppSettings::instance().setClipboardSyncEnabled(on);
    });
    lay->addWidget(new FluentSettingRow(FluentIcon::Clipboard, QStringLiteral("启用双向剪贴板同步"), QStringLiteral("主控端与被控端之间自动同步文本剪贴板内容"), clipSw, inner));

    auto* lanSw = new FluentToggleSwitch(inner);
    lanSw->setChecked(cfg.lanDiscoveryEnabled());
    connect(lanSw, &QAbstractButton::toggled, this, [](bool on) {
        AppSettings::instance().setLanDiscoveryEnabled(on);
    });
    lay->addWidget(new FluentSettingRow(FluentIcon::Wifi, QStringLiteral("局域网设备自动发现"), QStringLiteral("通过 UDP 广播自动发现在线 Nyan-Desk Windows 设备"), lanSw, inner));

    // ---- Relay & NAT Hole-Punching Service (Nyan-Desk-Service) ----
    lay->addSpacing(10);
    lay->addWidget(makeSectionHeading(QStringLiteral("中继转发与 P2P 打洞服务 (Nyan-Desk-Service)"), inner));

    auto* svcEnableSw = new FluentToggleSwitch(inner);
    svcEnableSw->setChecked(cfg.serviceEnabled());
    connect(svcEnableSw, &QAbstractButton::toggled, this, [](bool on) {
        AppSettings::instance().setServiceEnabled(on);
    });
    lay->addWidget(new FluentSettingRow(FluentIcon::Plug, QStringLiteral("启用 Nyan-Desk-Service 跨网互联"), QStringLiteral("开启后将本机 9 位设备码注册到自建 Rust 服务端，支持公网打洞与加密中继"), svcEnableSw, inner));

    auto* svcHostEdit = new FluentLineEdit(inner);
    svcHostEdit->setFixedWidth(220);
    svcHostEdit->setText(cfg.serviceHost());
    svcHostEdit->setPlaceholderText(QStringLiteral("服务器 IP 或域名"));
    connect(svcHostEdit, &QLineEdit::editingFinished, this, [this, svcHostEdit]() {
        AppSettings::instance().setServiceHost(svcHostEdit->text());
        FluentToast::showMessage(this, QStringLiteral("已更新服务器地址"), FluentToast::Success);
    });
    lay->addWidget(new FluentSettingRow(FluentIcon::Devices, QStringLiteral("服务器地址"), QStringLiteral("部署 Nyan-Desk-Service 的主机地址或域名"), svcHostEdit, inner));

    auto* portsWidget = new QWidget(inner);
    auto* portsLay = new QHBoxLayout(portsWidget);
    portsLay->setContentsMargins(0, 0, 0, 0);
    portsLay->setSpacing(8);

    auto* sigSpin = new FluentSpinBox(portsWidget);
    sigSpin->setRange(1024, 65535);
    sigSpin->setValue(cfg.serviceSignalPort());
    sigSpin->setFixedWidth(104);

    auto* relaySpin = new FluentSpinBox(portsWidget);
    relaySpin->setRange(1024, 65535);
    relaySpin->setValue(cfg.serviceRelayPort());
    relaySpin->setFixedWidth(104);

    connect(sigSpin, &QSpinBox::editingFinished, this, [sigSpin]() {
        AppSettings::instance().setServiceSignalPort(static_cast<uint16_t>(sigSpin->value()));
        AppSettings::instance().setServiceStunSecondaryPort(static_cast<uint16_t>(sigSpin->value() + 1));
    });
    connect(relaySpin, &QSpinBox::editingFinished, this, [relaySpin]() {
        AppSettings::instance().setServiceRelayPort(static_cast<uint16_t>(relaySpin->value()));
    });
    portsLay->addWidget(makeSecondaryLabel(QStringLiteral("信令"), portsWidget));
    portsLay->addWidget(sigSpin);
    portsLay->addSpacing(4);
    portsLay->addWidget(makeSecondaryLabel(QStringLiteral("中继"), portsWidget));
    portsLay->addWidget(relaySpin);
    lay->addWidget(new FluentSettingRow(FluentIcon::Settings, QStringLiteral("服务端端口"), QStringLiteral("默认信令/主 STUN 为 19528（次 STUN 自动 +1），中继端口为 19530"), portsWidget, inner));

    auto* p2pSw = new FluentToggleSwitch(inner);
    p2pSw->setChecked(cfg.preferP2pPunch());
    connect(p2pSw, &QAbstractButton::toggled, this, [](bool on) {
        AppSettings::instance().setPreferP2pPunch(on);
    });
    lay->addWidget(new FluentSettingRow(FluentIcon::Play, QStringLiteral("优先尝试 IPv6/IPv4 P2P UDP 打洞直连"), QStringLiteral("优先直连公网 IPv6；关闭时强制走加密中继；打洞失败自动回退中继"), p2pSw, inner));

    auto* tlsSw = new FluentToggleSwitch(inner);
    tlsSw->setChecked(cfg.serviceUseTls());
    connect(tlsSw, &QAbstractButton::toggled, this, [](bool on) {
        AppSettings::instance().setServiceUseTls(on);
    });
    lay->addWidget(new FluentSettingRow(FluentIcon::Shield, QStringLiteral("启用信令 TLS 1.3 加密"), QStringLiteral("需服务端开启 --tls-self-signed 或配置 --tls-cert / --tls-key"), tlsSw, inner));

    auto* tlsFpEdit = new FluentLineEdit(inner);
    tlsFpEdit->setFixedWidth(260);
    tlsFpEdit->setText(cfg.serviceCertFingerprint());
    tlsFpEdit->setPlaceholderText(QStringLiteral("可选：固定服务端证书 SHA-256 指纹 (AA:BB:...)"));
    connect(tlsFpEdit, &QLineEdit::editingFinished, this, [this, tlsFpEdit]() {
        AppSettings::instance().setServiceCertFingerprint(tlsFpEdit->text());
        FluentToast::showMessage(this, QStringLiteral("已更新信令 TLS 证书指纹设置"), FluentToast::Success);
    });
    lay->addWidget(new FluentSettingRow(FluentIcon::Lock, QStringLiteral("信令 TLS 证书指纹固定 (Pinning)"), QStringLiteral("留空时允许自签证书；填写后将严格校验服务端证书指纹防劫持"), tlsFpEdit, inner));

    // Member Account Row (ONLY visible when Relay Service is configured)
    auto* acctBtns = new QWidget(inner);
    auto* acctLay = new QHBoxLayout(acctBtns);
    acctLay->setContentsMargins(0, 0, 0, 0);
    acctLay->setSpacing(8);
    m_relayAccountLoginBtn = new FluentButton(QStringLiteral("登录"), FluentButton::Primary, acctBtns);
    m_relayAccountLoginBtn->setCompact(true);
    m_relayAccountLoginBtn->setIconGlyph(FluentIcon::Person);
    m_relayAccountLogoutBtn = new FluentButton(QStringLiteral("退出登录"), FluentButton::Subtle, acctBtns);
    m_relayAccountLogoutBtn->setCompact(true);
    m_relayAccountLogoutBtn->setVisible(false);
    connect(m_relayAccountLoginBtn, &QAbstractButton::clicked, this, &MainWindow::openAccountLoginDialog);
    connect(m_relayAccountLogoutBtn, &QAbstractButton::clicked, this, [this]() {
        if (m_rendezvous) {
            m_rendezvous->logoutAccount();
        }
        AppSettings::instance().clearServiceAccountSession();
        refreshAccountEntryUi();
        FluentToast::showMessage(this, QStringLiteral("已退出中继服务成员账号"), FluentToast::Info);
    });
    acctLay->addWidget(m_relayAccountLoginBtn);
    acctLay->addWidget(m_relayAccountLogoutBtn);

    m_relayAccountRow = new FluentSettingRow(
        FluentIcon::Person,
        QStringLiteral("中继服务成员账号"),
        QStringLiteral("未登录成员账号"),
        acctBtns,
        inner);
    m_relayAccountRow->setVisible(false);
    lay->addWidget(m_relayAccountRow);

    lay->addStretch(1);
    return wrapInScrollPage(inner);
}

QWidget* MainWindow::buildAboutPage() {
    auto* inner = new QWidget();
    auto* lay = new QVBoxLayout(inner);
    lay->setContentsMargins(28, 22, 28, 28);
    lay->setSpacing(16);

    auto* heroCard = new FluentCard(inner);
    auto* heroLay = new QHBoxLayout(heroCard);
    heroLay->setContentsMargins(24, 24, 24, 24);
    heroLay->setSpacing(20);

    auto* logoLbl = new QLabel(heroCard);
    logoLbl->setFixedSize(92, 92);
    logoLbl->setAlignment(Qt::AlignCenter);
    logoLbl->setPixmap(FluentTheme::brandPixmap(92, devicePixelRatioF()));
    heroLay->addWidget(logoLbl, 0, Qt::AlignTop);

    auto* txtCol = new QVBoxLayout();
    txtCol->setSpacing(6);
    auto* nameLbl = new QLabel(
        QStringLiteral("Nyan-Desk 远程桌面控制软件  v%1").arg(QStringLiteral(NYANDESK_VERSION_STRING)),
        heroCard);
    nameLbl->setFont(FluentTheme::titleFont());
    auto syncName = [nameLbl]() {
        nameLbl->setStyleSheet(QStringLiteral("color: %1;").arg(FluentTheme::instance().palette().textPrimary.name(QColor::HexArgb)));
    };
    syncName();
    connect(&FluentTheme::instance(), &FluentTheme::themeChanged, nameLbl, syncName);
    txtCol->addWidget(nameLbl);
    txtCol->addWidget(makeSecondaryLabel(QStringLiteral("基于 C++20 + CMake + Qt 6 Widgets + Windows 11 Fluent Design 打造的轻量级高性能跨平台远程控制工具。"), heroCard));

    auto* badgeRow = new QHBoxLayout();
    badgeRow->setSpacing(8);
    for (const QString& tag : {
             QStringLiteral("NyanWire v2"),
             QStringLiteral("RUDP AIMD + ABR"),
             QStringLiteral("Opus 48kbps FEC"),
             QStringLiteral("IPv6 P2P + TLS 1.3"),
             QStringLiteral("ECDSA-P256 TOFU"),
             QStringLiteral("AES-256-GCM")}) {
        badgeRow->addWidget(new FluentBadge(tag, FluentBadge::Accent, heroCard));
    }
    badgeRow->addStretch(1);
    txtCol->addLayout(badgeRow);
    heroLay->addLayout(txtCol, 1);
    lay->addWidget(heroCard);

    auto* featCard = new FluentCard(inner);
    auto* featLay = new QVBoxLayout(featCard);
    featLay->setContentsMargins(20, 18, 20, 18);
    featLay->setSpacing(8);
    featLay->addWidget(makeSectionHeading(QStringLiteral("核心特性与快捷操作"), featCard));
    featLay->addWidget(makeSecondaryLabel(
        QStringLiteral("• 端到端安全：Windows CNG 原生 ECDH-P256 临时密钥交换 + HKDF-SHA256 + 每帧 AES-256-GCM 认证加密。\n"
                       "• 双引擎画面传输：支持 Media Foundation 低延迟 H.264 流与 64×64 脏矩形 Tile-Delta 清晰模式自动切换。\n"
                       "• 多屏精准映射：SendInput 虚拟桌面绝对坐标 + 硬件扫描码键盘透传，支持多显示器一键切换。\n"
                       "• 双向文件传输：支持直接将本地文件拖拽到远程桌面窗口上传，并提供双栏文件管理器与 SHA-256 校验。\n"
                       "• 快捷键：会话窗口按 F11 或 Ctrl + Alt + F 切换全屏模式。"),
        featCard));
    lay->addWidget(featCard);

    lay->addStretch(1);
    return wrapInScrollPage(inner);
}

void MainWindow::setupTrayIcon() {
    if (!QSystemTrayIcon::isSystemTrayAvailable()) return;
    m_trayIcon = new QSystemTrayIcon(createBrandAppIcon(), this);
    m_trayIcon->setToolTip(QStringLiteral("Nyan-Desk 远程桌面"));

    auto* menu = new QMenu(this);
    connect(menu->addAction(QStringLiteral("打开主界面")), &QAction::triggered, this, [this]() {
        showNormal();
        raise();
        activateWindow();
    });
    connect(menu->addAction(QStringLiteral("复制本机地址与临时密码")), &QAction::triggered, this, [this]() {
        const QString ip = LanDiscovery::localIpv4Addresses().first();
        const QString info = QStringLiteral("地址: %1:%2  密码: %3")
                                 .arg(ip)
                                 .arg(AppSettings::instance().listenPort())
                                 .arg(AppSettings::instance().tempPassword());
        QGuiApplication::clipboard()->setText(info);
    });
    menu->addSeparator();
    connect(menu->addAction(QStringLiteral("退出 Nyan-Desk")), &QAction::triggered, this, [this]() {
        m_quitting = true;
        close();
        qApp->quit();
    });

    m_trayIcon->setContextMenu(menu);
    connect(m_trayIcon, &QSystemTrayIcon::activated, this, [this](QSystemTrayIcon::ActivationReason reason) {
        if (reason == QSystemTrayIcon::DoubleClick || reason == QSystemTrayIcon::Trigger) {
            showNormal();
            raise();
            activateWindow();
        }
    });
    m_trayIcon->show();
}

void MainWindow::refreshHostInfoDisplay() {
    auto& cfg = AppSettings::instance();
    m_deviceIdLabel->setText(cfg.formattedDeviceId());

    const QStringList ips = LanDiscovery::localIpv4Addresses();
    const QString primaryIp = ips.first();
    m_localAddrLabel->setText(QStringLiteral("%1:%2").arg(primaryIp).arg(cfg.listenPort()));

    m_tempPwdLabel->setText(m_tempPwdVisible ? cfg.tempPassword() : QStringLiteral("••••••"));
}

void MainWindow::onHostListeningChanged(bool listening, uint16_t port) {
    if (listening) {
        titleStatusBadge()->setText(QStringLiteral("被控监听 :%1").arg(port));
        titleStatusBadge()->setTone(FluentBadge::Success);
        m_hostCardBadge->setText(QStringLiteral("在线监听"));
        m_hostCardBadge->setTone(FluentBadge::Success);
    } else {
        titleStatusBadge()->setText(QStringLiteral("被控已暂停"));
        titleStatusBadge()->setTone(FluentBadge::Neutral);
        m_hostCardBadge->setText(QStringLiteral("未开启"));
        m_hostCardBadge->setTone(FluentBadge::Neutral);
    }
    refreshHostInfoDisplay();
}

void MainWindow::onHostSessionsChanged() {
    const int count = static_cast<int>(m_hostServer->activeSessions().size());
    if (m_sessionsNavBtn) {
        m_sessionsNavBtn->setBadgeCount(count);
    }
    if (count > 0) {
        titleStatusBadge()->setText(QStringLiteral("正在被控 (%1 个会话)").arg(count));
        titleStatusBadge()->setTone(FluentBadge::Warning);
    } else if (m_hostServer->isListening()) {
        titleStatusBadge()->setText(QStringLiteral("被控监听 :%1").arg(m_hostServer->listeningPort()));
        titleStatusBadge()->setTone(FluentBadge::Success);
    }
    rebuildSessionsList();
}

void MainWindow::onApprovalRequested(uint64_t sessionId, const QString& clientName, const QString& peerIp) {
    if (!isVisible()) {
        showNormal();
        raise();
        activateWindow();
    }
    ConnectionApprovalDialog dlg(clientName, peerIp, AppSettings::instance().defaultPermissions(), this);
    const bool accepted = (dlg.exec() == QDialog::Accepted);
    m_hostServer->respondToApproval(sessionId, accepted, dlg.selectedPermissions());
}

void MainWindow::onLanPeersUpdated(const QVector<DiscoveredPeer>& peers) {
    m_latestPeers = peers;
    rebuildLanGrid();
}

void MainWindow::onAccountPeersUpdated(const QVector<AccountPeerInfo>& peers) {
    m_accountPeers = peers;
    rebuildAccountPeersGrid();
}

void MainWindow::rebuildAccountPeersGrid() {
    if (!m_accountPeersGrid || !m_accountPeersContainer) return;
    clearLayout(m_accountPeersGrid);

    QVector<AccountPeerInfo> availablePeers;
    int controllerOnlyCount = 0;
    for (const auto& p : m_accountPeers) {
        if (p.hostEnabled) {
            availablePeers.push_back(p);
        } else {
            ++controllerOnlyCount;
        }
    }

    if (availablePeers.isEmpty()) {
        auto* emptyCard = new FluentCard(m_accountPeersContainer);
        auto* l = new QHBoxLayout(emptyCard);
        l->setContentsMargins(16, 14, 16, 14);
        const QString msg = controllerOnlyCount > 0
                                ? QStringLiteral("当前账号下暂无可被控的其他在线设备（另有 %1 台仅主控设备在线），请在目标电脑开启「允许控制本机」。").arg(controllerOnlyCount)
                                : QStringLiteral("当前账号下暂无其他在线可用设备。在其他电脑登录同一成员账号并开启被控后，将自动出现在此处支持免密一键直连。");
        l->addWidget(makeSecondaryLabel(msg, emptyCard));
        m_accountPeersGrid->addWidget(emptyCard, 0, 0, 1, 2);
        return;
    }

    int idx = 0;
    for (const auto& peer : availablePeers) {
        auto* card = new FluentCard(m_accountPeersContainer);
        card->setClickable(true);
        auto* cl = new QVBoxLayout(card);
        cl->setContentsMargins(14, 12, 14, 12);
        cl->setSpacing(6);

        auto* top = new QHBoxLayout();
        auto* nameLbl = new QLabel(peer.hostName.isEmpty() ? formatDeviceIdDisplay(peer.deviceId) : peer.hostName, card);
        nameLbl->setFont(FluentTheme::bodyStrongFont());
        nameLbl->setStyleSheet(QStringLiteral("color: %1;").arg(FluentTheme::instance().palette().textPrimary.name(QColor::HexArgb)));
        top->addWidget(nameLbl, 1);

        auto* badge = new FluentBadge(QStringLiteral("免密直连"), FluentBadge::Success, card);
        badge->setShowDot(true);
        top->addWidget(badge);
        cl->addLayout(top);

        auto* bottom = new QHBoxLayout();
        bottom->addWidget(makeSecondaryLabel(QStringLiteral("设备码 %1 · %2")
                                                 .arg(formatDeviceIdDisplay(peer.deviceId), formatPeerNatLabel(peer.natType)),
                                             card,
                                             true),
                          1);
        auto* connectNowBtn = new FluentButton(QStringLiteral("直连"), FluentButton::Primary, card);
        connectNowBtn->setCompact(true);
        connectNowBtn->setIconGlyph(FluentIcon::Play);
        connect(connectNowBtn, &QAbstractButton::clicked, this, [this, peer]() {
            launchRemoteSession(peer.deviceId, QString{});
        });
        bottom->addWidget(connectNowBtn);
        cl->addLayout(bottom);

        connect(card, &FluentCard::clicked, this, [this, peer]() {
            launchRemoteSession(peer.deviceId, QString{});
        });

        m_accountPeersGrid->addWidget(card, idx / 2, idx % 2);
        ++idx;
    }

    if (controllerOnlyCount > 0) {
        const int nextRow = (idx + 1) / 2;
        m_accountPeersGrid->addWidget(
            makeSecondaryLabel(QStringLiteral("另有 %1 台登录同一账号的仅主控设备在线（未开启被控）").arg(controllerOnlyCount),
                               m_accountPeersContainer,
                               true),
            nextRow, 0, 1, 2);
    }
}

void MainWindow::rebuildLanGrid() {
    clearLayout(m_lanGrid);
    if (m_latestPeers.isEmpty()) {
        auto* emptyCard = new FluentCard(m_lanContainer);
        auto* l = new QHBoxLayout(emptyCard);
        l->setContentsMargins(16, 14, 16, 14);
        l->addWidget(makeSecondaryLabel(QStringLiteral("正在局域网内搜索其他运行 Nyan-Desk 的 Windows 设备..."), emptyCard));
        m_lanGrid->addWidget(emptyCard, 0, 0, 1, 2);
        return;
    }

    int idx = 0;
    for (const auto& peer : m_latestPeers) {
        auto* card = new FluentCard(m_lanContainer);
        card->setClickable(true);
        auto* cl = new QVBoxLayout(card);
        cl->setContentsMargins(14, 12, 14, 12);
        cl->setSpacing(6);

        auto* top = new QHBoxLayout();
        auto* nameLbl = new QLabel(peer.isSelf ? QStringLiteral("%1 (本机)").arg(peer.hostName) : peer.hostName, card);
        nameLbl->setFont(FluentTheme::bodyStrongFont());
        nameLbl->setStyleSheet(QStringLiteral("color: %1;").arg(FluentTheme::instance().palette().textPrimary.name(QColor::HexArgb)));
        top->addWidget(nameLbl, 1);

        auto* badge = new FluentBadge(peer.hostEnabled ? QStringLiteral("可连接") : QStringLiteral("仅主控"),
                                      peer.hostEnabled ? FluentBadge::Success : FluentBadge::Neutral,
                                      card);
        badge->setShowDot(peer.hostEnabled);
        top->addWidget(badge);
        cl->addLayout(top);

        cl->addWidget(makeSecondaryLabel(QStringLiteral("%1:%2 · %3 块屏幕")
                                             .arg(peer.ipAddress)
                                             .arg(peer.listenPort)
                                             .arg(peer.monitorCount),
                                         card,
                                         true));

        connect(card, &FluentCard::clicked, this, [this, peer]() {
            m_targetAddrEdit->setText(QStringLiteral("%1:%2").arg(peer.ipAddress).arg(peer.listenPort));
            if (peer.isSelf) {
                m_targetPwdEdit->setText(AppSettings::instance().tempPassword());
            } else {
                m_targetPwdEdit->setFocus();
            }
            FluentToast::showMessage(this, QStringLiteral("已选择设备 %1 (%2:%3)").arg(peer.hostName, peer.ipAddress).arg(peer.listenPort), FluentToast::Info, 1800);
        });

        m_lanGrid->addWidget(card, idx / 2, idx % 2);
        ++idx;
    }
}

void MainWindow::rebuildHistoryGrid() {
    clearLayout(m_historyGrid);
    const auto records = AppSettings::instance().connections();
    if (records.isEmpty()) {
        auto* emptyCard = new FluentCard(m_historyContainer);
        auto* l = new QHBoxLayout(emptyCard);
        l->setContentsMargins(16, 14, 16, 14);
        l->addWidget(makeSecondaryLabel(QStringLiteral("暂无历史连接记录。成功连接远端主机后将自动保存在此处。"), emptyCard));
        m_historyGrid->addWidget(emptyCard, 0, 0, 1, 2);
        return;
    }

    int idx = 0;
    for (const auto& rec : records) {
        auto* card = new FluentCard(m_historyContainer);
        card->setClickable(true);
        auto* cl = new QVBoxLayout(card);
        cl->setContentsMargins(14, 12, 14, 12);
        cl->setSpacing(6);

        auto* top = new QHBoxLayout();
        auto* aliasLbl = new QLabel(rec.alias.isEmpty() ? rec.host : rec.alias, card);
        aliasLbl->setFont(FluentTheme::bodyStrongFont());
        aliasLbl->setStyleSheet(QStringLiteral("color: %1;").arg(FluentTheme::instance().palette().textPrimary.name(QColor::HexArgb)));
        top->addWidget(aliasLbl, 1);

        auto* starBtn = new FluentButton({}, FluentButton::Subtle, card);
        starBtn->setCompact(true);
        starBtn->setIconGlyph(rec.favorite ? FluentIcon::StarFilled : FluentIcon::Star);
        starBtn->setToolTip(rec.favorite ? QStringLiteral("取消收藏") : QStringLiteral("收藏常用设备"));
        connect(starBtn, &QAbstractButton::clicked, this, [rec]() {
            AppSettings::instance().toggleFavorite(rec.host, rec.port);
        });

        auto* delBtn = new FluentButton({}, FluentButton::Subtle, card);
        delBtn->setCompact(true);
        delBtn->setIconGlyph(FluentIcon::Delete);
        delBtn->setToolTip(QStringLiteral("删除此记录"));
        connect(delBtn, &QAbstractButton::clicked, this, [rec]() {
            AppSettings::instance().removeConnection(rec.host, rec.port);
        });

        top->addWidget(starBtn);
        top->addWidget(delBtn);
        cl->addLayout(top);

        const QString timeStr = rec.lastConnectedSecs > 0
                                    ? QDateTime::fromSecsSinceEpoch(rec.lastConnectedSecs).toString(QStringLiteral("MM-dd HH:mm"))
                                    : QStringLiteral("最近");
        cl->addWidget(makeSecondaryLabel(QStringLiteral("%1:%2 · 上次连接 %3").arg(rec.host).arg(rec.port).arg(timeStr), card, true));

        connect(card, &FluentCard::clicked, this, [this, rec]() {
            m_targetAddrEdit->setText(QStringLiteral("%1:%2").arg(rec.host).arg(rec.port));
            m_targetPwdEdit->setFocus();
        });

        m_historyGrid->addWidget(card, idx / 2, idx % 2);
        ++idx;
    }
}

void MainWindow::rebuildSessionsList() {
    clearLayout(m_sessionsListLayout);
    const auto sessions = m_hostServer->activeSessions();
    if (sessions.isEmpty()) {
        auto* card = new FluentCard(m_sessionsListHost);
        auto* l = new QVBoxLayout(card);
        l->setContentsMargins(20, 22, 20, 22);
        l->setSpacing(6);
        l->addWidget(makeSectionHeading(QStringLiteral("当前没有活动远程控制会话"), card));
        l->addWidget(makeSecondaryLabel(QStringLiteral("当其他设备连接到本机时，会话详情、实时流量和权限开关将显示在此页面。"), card));
        m_sessionsListLayout->addWidget(card);
        return;
    }

    const int64_t now = QDateTime::currentSecsSinceEpoch();
    for (const auto& s : sessions) {
        auto* card = new FluentCard(m_sessionsListHost);
        auto* lay = new QVBoxLayout(card);
        lay->setContentsMargins(18, 14, 18, 14);
        lay->setSpacing(10);

        auto* top = new QHBoxLayout();
        auto* nameLbl = new QLabel(QStringLiteral("%1 (%2)").arg(s.clientName, s.peerIp), card);
        nameLbl->setFont(FluentTheme::bodyStrongFont());
        nameLbl->setStyleSheet(QStringLiteral("color: %1;").arg(FluentTheme::instance().palette().textPrimary.name(QColor::HexArgb)));
        top->addWidget(nameLbl);

        const int64_t dur = std::max<int64_t>(0, now - s.connectedAtSecs);
        const QString codecStr = s.activeCodec == VideoCodecType::H264 ? QStringLiteral("H.264") : QStringLiteral("Tile-Delta");
        auto* badge = new FluentBadge(QStringLiteral("%1 · %2 · %3 · ↑%4 ↓%5 · %6s")
                                          .arg(s.transportLabel, codecStr, s.activeBackend, formatTraffic(s.bytesSent), formatTraffic(s.bytesReceived))
                                          .arg(dur),
                                      FluentBadge::Accent,
                                      card);
        top->addWidget(badge);
        top->addStretch(1);

        auto* kickBtn = new FluentButton(QStringLiteral("断开会话"), FluentButton::Danger, card);
        kickBtn->setCompact(true);
        const uint64_t sid = s.sessionId;
        connect(kickBtn, &QAbstractButton::clicked, this, [this, sid]() {
            m_hostServer->disconnectSession(sid);
        });
        top->addWidget(kickBtn);
        lay->addLayout(top);

        // Live permission switches
        auto* permRow = new QHBoxLayout();
        permRow->setSpacing(16);
        auto addPermToggle = [&](const QString& label, bool val, auto setter) {
            auto* lbl = makeSecondaryLabel(label, card, true);
            auto* sw = new FluentToggleSwitch(card);
            sw->setChecked(val);
            connect(sw, &QAbstractButton::toggled, this, [this, sid, perms = s.permissions, setter](bool checked) mutable {
                setter(perms, checked);
                m_hostServer->updateSessionPermissions(sid, perms);
            });
            permRow->addWidget(lbl);
            permRow->addWidget(sw);
        };
        addPermToggle(QStringLiteral("键鼠控制"), s.permissions.allowInput, [](SessionPermissions& p, bool v) { p.allowInput = v; });
        addPermToggle(QStringLiteral("剪贴板"), s.permissions.allowClipboard, [](SessionPermissions& p, bool v) { p.allowClipboard = v; });
        addPermToggle(QStringLiteral("文件传输"), s.permissions.allowFileTransfer, [](SessionPermissions& p, bool v) { p.allowFileTransfer = v; });
        addPermToggle(QStringLiteral("远程音频"), s.permissions.allowAudio, [](SessionPermissions& p, bool v) { p.allowAudio = v; });
        permRow->addStretch(1);
        lay->addLayout(permRow);

        m_sessionsListLayout->addWidget(card);
    }
}

void MainWindow::onConnectClicked() {
    const QString addr = m_targetAddrEdit->text().trimmed();
    const QString pwd = m_targetPwdEdit->text();
    if (addr.isEmpty()) {
        FluentToast::showMessage(this, QStringLiteral("请输入远程设备码或主机 IP 地址"), FluentToast::Warning);
        m_targetAddrEdit->setFocus();
        return;
    }

    QString digitsOnly = addr;
    digitsOnly.remove(QLatin1Char(' '));
    bool allDigits = !digitsOnly.isEmpty() && digitsOnly.size() >= 6 && digitsOnly.size() <= 12;
    for (QChar ch : digitsOnly) {
        if (!ch.isDigit()) {
            allDigits = false;
            break;
        }
    }
    const bool isSameAccountDevice = allDigits
                                     && !addr.contains(QLatin1Char('.'))
                                     && !addr.contains(QLatin1Char(':'))
                                     && m_rendezvous
                                     && m_rendezvous->isSameAccountPeer(digitsOnly);

    if (pwd.isEmpty() && !isSameAccountDevice) {
        FluentToast::showMessage(this, QStringLiteral("请输入访问密码（同账号在线设备码可留空免密直连）"), FluentToast::Warning);
        m_targetPwdEdit->setFocus();
        return;
    }
    launchRemoteSession(addr, pwd);
}

void MainWindow::launchRemoteSession(const QString& addressText, const QString& password) {
    QString raw = addressText.trimmed();

    auto& cfg = AppSettings::instance();
    SessionConfigMsg sessionCfg;
    sessionCfg.preferredCodec = static_cast<VideoCodecType>(m_quickCodecCombo->currentData().toInt());
    sessionCfg.quality = static_cast<QualityPreset>(m_quickQualityCombo->currentData().toInt());
    sessionCfg.targetFps = cfg.targetFps();
    sessionCfg.audioEnabled = cfg.audioEnabled();
    sessionCfg.clipboardEnabled = cfg.clipboardSyncEnabled();
    sessionCfg.preferredAudioCodec = cfg.preferredAudioCodec();

    // Detect 6~12-digit Device ID (with optional spaces like "128 492 301") -> route via Nyan-Desk-Service (P2P + Relay)
    QString digitsOnly = raw;
    digitsOnly.remove(QLatin1Char(' '));
    bool allDigits = !digitsOnly.isEmpty() && digitsOnly.size() >= 6 && digitsOnly.size() <= 12;
    for (QChar ch : digitsOnly) {
        if (!ch.isDigit()) {
            allDigits = false;
            break;
        }
    }

    RemoteSessionWindow* sessionWin = nullptr;
    if (allDigits && !raw.contains(QLatin1Char('.')) && !raw.contains(QLatin1Char(':'))) {
        if (!m_rendezvous || !m_rendezvous->isRegistered()) {
            FluentToast::showMessage(this, QStringLiteral("请先在「设置」中配置并启用 Nyan-Desk-Service 服务器后再使用设备码连接"), FluentToast::Warning, 3500);
            return;
        }
        sessionWin = new RemoteSessionWindow(m_rendezvous, digitsOnly, password, sessionCfg, cfg.preferP2pPunch());
    } else {
        QString host = raw;
        uint16_t port = kDefaultListenPort;
        if (host.startsWith(QLatin1Char('['))) {
            const int closeBracket = host.indexOf(QLatin1Char(']'));
            if (closeBracket > 1) {
                const QString innerHost = host.mid(1, closeBracket - 1).trimmed();
                if (closeBracket + 2 < host.size() && host[closeBracket + 1] == QLatin1Char(':')) {
                    bool ok = false;
                    const int parsed = host.mid(closeBracket + 2).toInt(&ok);
                    if (ok && parsed > 0 && parsed <= 65535) {
                        port = static_cast<uint16_t>(parsed);
                    }
                }
                host = innerHost;
            }
        } else {
            const int firstColon = host.indexOf(QLatin1Char(':'));
            const int lastColon = host.lastIndexOf(QLatin1Char(':'));
            // Only split host:port when there is a single colon (IPv4 or hostname); leave bare IPv6 intact
            if (firstColon > 0 && firstColon == lastColon) {
                bool ok = false;
                const int parsed = host.mid(lastColon + 1).toInt(&ok);
                if (ok && parsed > 0 && parsed <= 65535) {
                    port = static_cast<uint16_t>(parsed);
                    host = host.left(lastColon).trimmed();
                }
            }
        }
        sessionWin = new RemoteSessionWindow(host, port, password, sessionCfg);
    }

    connect(sessionWin, &RemoteSessionWindow::sessionConnectedRecord, this,
            [](const QString& h, uint16_t p, const QString& name, const QString& devId) {
                AppSettings::instance().upsertConnection(h, p, name, devId);
            });
    sessionWin->show();
    sessionWin->raise();
    sessionWin->activateWindow();
}

void MainWindow::closeEvent(QCloseEvent* event) {
    if (!m_quitting && m_trayIcon && m_trayIcon->isVisible() && m_hostServer->isListening()) {
        hide();
        m_trayIcon->showMessage(QStringLiteral("Nyan-Desk 仍在后台运行"),
                                QStringLiteral("被控端继续监听中，双击系统托盘图标可重新打开主界面。"),
                                QSystemTrayIcon::Information,
                                2500);
        event->ignore();
        return;
    }
    event->accept();
}

} // namespace nyandesk::ui
