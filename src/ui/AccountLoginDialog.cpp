#include "ui/AccountLoginDialog.h"
#include "core/AppSettings.h"
#include "ui/fluent/FluentTheme.h"
#include "ui/fluent/Win11WindowHelper.h"

#include <QHBoxLayout>
#include <QPainter>
#include <QVBoxLayout>

namespace nyandesk::ui {

AccountLoginDialog::AccountLoginDialog(RendezvousClient* rendezvous, QWidget* parent)
    : QDialog(parent), m_rendezvous(rendezvous) {
    setWindowTitle(QStringLiteral("中继服务成员账号"));
    setFixedWidth(430);

    const auto& pal = FluentTheme::instance().palette();
    auto& cfg = AppSettings::instance();

    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(22, 20, 22, 20);
    root->setSpacing(14);

    // Header
    auto* hdrRow = new QHBoxLayout();
    hdrRow->setSpacing(10);
    auto* iconLbl = new QLabel(QString(FluentIcon::Person), this);
    iconLbl->setFont(FluentTheme::iconFont(22));
    iconLbl->setStyleSheet(QStringLiteral("color: %1;").arg(pal.accentText.name()));
    hdrRow->addWidget(iconLbl, 0, Qt::AlignTop);

    auto* hdrCol = new QVBoxLayout();
    hdrCol->setSpacing(2);
    auto* titleLbl = new QLabel(QStringLiteral("Nyan-Desk 成员账号"), this);
    titleLbl->setFont(FluentTheme::subtitleFont());
    titleLbl->setStyleSheet(QStringLiteral("color: %1;").arg(pal.textPrimary.name(QColor::HexArgb)));
    auto* serverLbl = new QLabel(
        QStringLiteral("中继服务器：%1:%2").arg(cfg.serviceHost()).arg(cfg.serviceSignalPort()),
        this);
    serverLbl->setFont(FluentTheme::captionFont());
    serverLbl->setStyleSheet(QStringLiteral("color: %1;").arg(pal.textSecondary.name(QColor::HexArgb)));
    hdrCol->addWidget(titleLbl);
    hdrCol->addWidget(serverLbl);
    hdrRow->addLayout(hdrCol, 1);
    root->addLayout(hdrRow);

    m_pages = new QStackedWidget(this);

    // ---- Page 0: Member Login Form ----
    auto* loginPage = new QWidget(m_pages);
    auto* loginLay = new QVBoxLayout(loginPage);
    loginLay->setContentsMargins(0, 0, 0, 0);
    loginLay->setSpacing(12);

    auto* hintCard = new FluentCard(loginPage);
    auto* hintLay = new QVBoxLayout(hintCard);
    hintLay->setContentsMargins(14, 10, 14, 10);
    auto* hintLbl = new QLabel(
        QStringLiteral("仅支持普通成员账号登录客户端（管理员账号仅限登录 Web 后台管理页面）。"),
        hintCard);
    hintLbl->setWordWrap(true);
    hintLbl->setFont(FluentTheme::captionFont());
    hintLbl->setStyleSheet(QStringLiteral("color: %1;").arg(pal.textSecondary.name(QColor::HexArgb)));
    hintLay->addWidget(hintLbl);
    loginLay->addWidget(hintCard);

    auto* userLbl = new QLabel(QStringLiteral("普通成员用户名"), loginPage);
    userLbl->setFont(FluentTheme::captionFont());
    userLbl->setStyleSheet(QStringLiteral("color: %1;").arg(pal.textSecondary.name(QColor::HexArgb)));
    loginLay->addWidget(userLbl);

    m_usernameEdit = new FluentLineEdit(loginPage);
    m_usernameEdit->setPlaceholderText(QStringLiteral("输入管理员分配的普通成员用户名"));
    if (!cfg.serviceAccountUsername().isEmpty()) {
        m_usernameEdit->setText(cfg.serviceAccountUsername());
    }
    loginLay->addWidget(m_usernameEdit);

    auto* pwdLbl = new QLabel(QStringLiteral("登录密码"), loginPage);
    pwdLbl->setFont(FluentTheme::captionFont());
    pwdLbl->setStyleSheet(QStringLiteral("color: %1;").arg(pal.textSecondary.name(QColor::HexArgb)));
    loginLay->addWidget(pwdLbl);

    m_passwordEdit = new FluentLineEdit(loginPage);
    m_passwordEdit->setPlaceholderText(QStringLiteral("输入账号密码"));
    m_passwordEdit->setPasswordToggleEnabled(true);
    loginLay->addWidget(m_passwordEdit);

    m_errorLabel = new QLabel(loginPage);
    m_errorLabel->setWordWrap(true);
    m_errorLabel->setFont(FluentTheme::captionFont());
    m_errorLabel->setStyleSheet(QStringLiteral("color: %1; padding: 6px 10px; border-radius: 6px; background: %2;")
                                    .arg(pal.danger.name(), pal.dangerBg.name(QColor::HexArgb)));
    m_errorLabel->setVisible(false);
    loginLay->addWidget(m_errorLabel);

    auto* loginBtns = new QHBoxLayout();
    loginBtns->addStretch(1);
    auto* cancelBtn = new FluentButton(QStringLiteral("取消"), FluentButton::Standard, loginPage);
    m_loginBtn = new FluentButton(QStringLiteral("登录账号"), FluentButton::Primary, loginPage);
    m_loginBtn->setIconGlyph(FluentIcon::Person);
    connect(cancelBtn, &QAbstractButton::clicked, this, &QDialog::reject);
    connect(m_loginBtn, &QAbstractButton::clicked, this, &AccountLoginDialog::onSubmitLogin);
    connect(m_usernameEdit, &QLineEdit::returnPressed, this, &AccountLoginDialog::onSubmitLogin);
    connect(m_passwordEdit, &QLineEdit::returnPressed, this, &AccountLoginDialog::onSubmitLogin);
    loginBtns->addWidget(cancelBtn);
    loginBtns->addWidget(m_loginBtn);
    loginLay->addLayout(loginBtns);

    m_pages->addWidget(loginPage);

    // ---- Page 1: Signed-In Profile ----
    auto* profilePage = new QWidget(m_pages);
    auto* profLay = new QVBoxLayout(profilePage);
    profLay->setContentsMargins(0, 0, 0, 0);
    profLay->setSpacing(12);

    auto* infoCard = new FluentCard(profilePage);
    auto* infoLay = new QVBoxLayout(infoCard);
    infoLay->setContentsMargins(16, 14, 16, 14);
    infoLay->setSpacing(6);

    auto* topRow = new QHBoxLayout();
    m_profileNameLabel = new QLabel(infoCard);
    m_profileNameLabel->setFont(FluentTheme::subtitleFont());
    m_profileNameLabel->setStyleSheet(QStringLiteral("color: %1;").arg(pal.textPrimary.name(QColor::HexArgb)));
    topRow->addWidget(m_profileNameLabel, 1);
    auto* roleBadge = new FluentBadge(QStringLiteral("普通成员"), FluentBadge::Success, infoCard);
    roleBadge->setShowDot(true);
    topRow->addWidget(roleBadge);
    infoLay->addLayout(topRow);

    m_profileUserLabel = new QLabel(infoCard);
    m_profileUserLabel->setFont(FluentTheme::monoFont(11));
    m_profileUserLabel->setStyleSheet(QStringLiteral("color: %1;").arg(pal.textSecondary.name(QColor::HexArgb)));
    infoLay->addWidget(m_profileUserLabel);

    m_profileServerLabel = new QLabel(infoCard);
    m_profileServerLabel->setFont(FluentTheme::captionFont());
    m_profileServerLabel->setStyleSheet(QStringLiteral("color: %1;").arg(pal.textSecondary.name(QColor::HexArgb)));
    infoLay->addWidget(m_profileServerLabel);

    profLay->addWidget(infoCard);

    auto* profBtns = new QHBoxLayout();
    auto* switchBtn = new FluentButton(QStringLiteral("切换账号"), FluentButton::Standard, profilePage);
    auto* logoutBtn = new FluentButton(QStringLiteral("退出登录"), FluentButton::Danger, profilePage);
    auto* closeBtn = new FluentButton(QStringLiteral("关闭"), FluentButton::Primary, profilePage);
    connect(switchBtn, &QAbstractButton::clicked, this, [this]() {
        m_errorLabel->setVisible(false);
        m_passwordEdit->clear();
        m_pages->setCurrentIndex(0);
        m_usernameEdit->setFocus();
    });
    connect(logoutBtn, &QAbstractButton::clicked, this, &AccountLoginDialog::onLogoutClicked);
    connect(closeBtn, &QAbstractButton::clicked, this, &QDialog::accept);
    profBtns->addWidget(switchBtn);
    profBtns->addWidget(logoutBtn);
    profBtns->addStretch(1);
    profBtns->addWidget(closeBtn);
    profLay->addLayout(profBtns);

    m_pages->addWidget(profilePage);
    root->addWidget(m_pages);

    if (m_rendezvous) {
        connect(m_rendezvous, &RendezvousClient::accountLoginResult, this, &AccountLoginDialog::onLoginResult);
    }

    refreshMode();
}

void AccountLoginDialog::refreshMode() {
    auto& cfg = AppSettings::instance();
    const bool loggedIn = cfg.hasServiceAccountSession() && !cfg.serviceAccountUsername().isEmpty();
    if (loggedIn) {
        m_profileNameLabel->setText(cfg.serviceAccountDisplayName().isEmpty()
                                        ? cfg.serviceAccountUsername()
                                        : cfg.serviceAccountDisplayName());
        m_profileUserLabel->setText(QStringLiteral("账号：@%1 · 本机设备码 %2")
                                        .arg(cfg.serviceAccountUsername(), cfg.formattedDeviceId()));
        m_profileServerLabel->setText(QStringLiteral("已绑定中继服务：%1:%2")
                                          .arg(cfg.serviceHost())
                                          .arg(cfg.serviceSignalPort()));
        m_pages->setCurrentIndex(1);
    } else {
        m_pages->setCurrentIndex(0);
        m_usernameEdit->setFocus();
    }
}

void AccountLoginDialog::onSubmitLogin() {
    if (m_busy) return;
    const QString user = m_usernameEdit->text().trimmed();
    const QString pwd = m_passwordEdit->text();
    if (user.isEmpty() || pwd.isEmpty()) {
        m_errorLabel->setText(QStringLiteral("请输入用户名和密码"));
        m_errorLabel->setVisible(true);
        return;
    }
    if (!m_rendezvous) {
        m_errorLabel->setText(QStringLiteral("中继服务客户端未初始化"));
        m_errorLabel->setVisible(true);
        return;
    }

    m_busy = true;
    m_errorLabel->setVisible(false);
    m_loginBtn->setEnabled(false);
    m_loginBtn->setText(QStringLiteral("正在验证..."));
    m_rendezvous->loginAccount(user, pwd);
}

void AccountLoginDialog::onLoginResult(bool ok,
                                       const QString& username,
                                       const QString& displayName,
                                       const QString& sessionToken,
                                       const QString& message) {
    m_busy = false;
    m_loginBtn->setEnabled(true);
    m_loginBtn->setText(QStringLiteral("登录账号"));

    if (ok) {
        AppSettings::instance().setServiceAccountSession(sessionToken, username, displayName);
        accept();
    } else {
        m_errorLabel->setText(message.isEmpty() ? QStringLiteral("登录失败，请检查账号和密码") : message);
        m_errorLabel->setVisible(true);
    }
}

void AccountLoginDialog::onLogoutClicked() {
    if (m_rendezvous) {
        m_rendezvous->logoutAccount();
    }
    AppSettings::instance().clearServiceAccountSession();
    m_passwordEdit->clear();
    m_errorLabel->setVisible(false);
    refreshMode();
}

void AccountLoginDialog::showEvent(QShowEvent* event) {
    QDialog::showEvent(event);
    Win11WindowHelper::applyBackdrop(this, FluentTheme::instance().isDark(), BackdropMode::None);
}

void AccountLoginDialog::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.fillRect(rect(), FluentTheme::instance().palette().windowSolidBg);
}

} // namespace nyandesk::ui
