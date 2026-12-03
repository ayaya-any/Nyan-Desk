#include "ui/ConnectionApprovalDialog.h"
#include "ui/fluent/FluentTheme.h"
#include "ui/fluent/Win11WindowHelper.h"

#include <QHBoxLayout>
#include <QPainter>
#include <QVBoxLayout>

namespace nyandesk::ui {

ConnectionApprovalDialog::ConnectionApprovalDialog(const QString& clientName,
                                                   const QString& peerIp,
                                                   const SessionPermissions& defaultPerms,
                                                   QWidget* parent)
    : QDialog(parent) {
    setWindowTitle(QStringLiteral("远程控制接入请求"));
    setWindowFlags(windowFlags() | Qt::WindowStaysOnTopHint);
    setFixedWidth(420);

    const auto& pal = FluentTheme::instance().palette();

    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(22, 20, 22, 20);
    root->setSpacing(14);

    auto* titleLbl = new QLabel(QStringLiteral("新的远程控制连接请求"), this);
    titleLbl->setFont(FluentTheme::subtitleFont());
    titleLbl->setStyleSheet(QStringLiteral("color: %1;").arg(pal.textPrimary.name(QColor::HexArgb)));
    root->addWidget(titleLbl);

    auto* infoCard = new FluentCard(this);
    auto* infoLay = new QVBoxLayout(infoCard);
    infoLay->setContentsMargins(14, 12, 14, 12);
    infoLay->setSpacing(4);

    auto* peerLbl = new QLabel(QStringLiteral("主控端设备：%1").arg(clientName), infoCard);
    peerLbl->setFont(FluentTheme::bodyStrongFont());
    peerLbl->setStyleSheet(QStringLiteral("color: %1;").arg(pal.textPrimary.name(QColor::HexArgb)));
    auto* ipLbl = new QLabel(QStringLiteral("来源 IP：%1 · 已通过密码与 ECDH 加密验证").arg(peerIp), infoCard);
    ipLbl->setFont(FluentTheme::captionFont());
    ipLbl->setStyleSheet(QStringLiteral("color: %1;").arg(pal.textSecondary.name(QColor::HexArgb)));
    infoLay->addWidget(peerLbl);
    infoLay->addWidget(ipLbl);
    root->addWidget(infoCard);

    auto* permTitle = new QLabel(QStringLiteral("授予本次会话权限："), this);
    permTitle->setFont(FluentTheme::bodyStrongFont());
    permTitle->setStyleSheet(QStringLiteral("color: %1;").arg(pal.textPrimary.name(QColor::HexArgb)));
    root->addWidget(permTitle);

    const QString chkStyle = QStringLiteral("QCheckBox { color: %1; spacing: 8px; }")
                                 .arg(pal.textPrimary.name(QColor::HexArgb));
    m_chkInput = new QCheckBox(QStringLiteral("允许键鼠远程操控"), this);
    m_chkClipboard = new QCheckBox(QStringLiteral("允许双向剪贴板同步"), this);
    m_chkFile = new QCheckBox(QStringLiteral("允许双向文件传输"), this);
    m_chkAudio = new QCheckBox(QStringLiteral("允许远程音频转发"), this);

    m_chkInput->setChecked(defaultPerms.allowInput);
    m_chkClipboard->setChecked(defaultPerms.allowClipboard);
    m_chkFile->setChecked(defaultPerms.allowFileTransfer);
    m_chkAudio->setChecked(defaultPerms.allowAudio);

    for (auto* cb : {m_chkInput, m_chkClipboard, m_chkFile, m_chkAudio}) {
        cb->setStyleSheet(chkStyle);
        root->addWidget(cb);
    }

    m_countdownLabel = new QLabel(QStringLiteral("将在 30 秒后自动拒绝"), this);
    m_countdownLabel->setFont(FluentTheme::captionFont());
    m_countdownLabel->setStyleSheet(QStringLiteral("color: %1;").arg(pal.textSecondary.name(QColor::HexArgb)));
    root->addWidget(m_countdownLabel);

    auto* btnRow = new QHBoxLayout();
    btnRow->addStretch(1);
    auto* rejectBtn = new FluentButton(QStringLiteral("拒绝接入"), FluentButton::Standard, this);
    auto* acceptBtn = new FluentButton(QStringLiteral("允许接入"), FluentButton::Primary, this);
    connect(rejectBtn, &QAbstractButton::clicked, this, &QDialog::reject);
    connect(acceptBtn, &QAbstractButton::clicked, this, &QDialog::accept);
    btnRow->addWidget(rejectBtn);
    btnRow->addWidget(acceptBtn);
    root->addLayout(btnRow);

    m_timer = new QTimer(this);
    m_timer->setInterval(1000);
    connect(m_timer, &QTimer::timeout, this, [this]() {
        --m_remainingSecs;
        if (m_remainingSecs <= 0) {
            m_timer->stop();
            reject();
            return;
        }
        m_countdownLabel->setText(QStringLiteral("将在 %1 秒后自动拒绝").arg(m_remainingSecs));
    });
    m_timer->start();
}

SessionPermissions ConnectionApprovalDialog::selectedPermissions() const {
    SessionPermissions p;
    p.allowInput = m_chkInput->isChecked();
    p.allowClipboard = m_chkClipboard->isChecked();
    p.allowFileTransfer = m_chkFile->isChecked();
    p.allowAudio = m_chkAudio->isChecked();
    return p;
}

void ConnectionApprovalDialog::showEvent(QShowEvent* event) {
    QDialog::showEvent(event);
    Win11WindowHelper::applyBackdrop(this, FluentTheme::instance().isDark(), BackdropMode::None);
}

void ConnectionApprovalDialog::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.fillRect(rect(), FluentTheme::instance().palette().windowSolidBg);
}

} // namespace nyandesk::ui
