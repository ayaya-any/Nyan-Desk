#pragma once

#include "core/Protocol.h"
#include "ui/fluent/FluentWidgets.h"

#include <QCheckBox>
#include <QDialog>
#include <QLabel>
#include <QTimer>

namespace nyandesk::ui {

class ConnectionApprovalDialog : public QDialog {
    Q_OBJECT
public:
    ConnectionApprovalDialog(const QString& clientName,
                             const QString& peerIp,
                             const SessionPermissions& defaultPerms,
                             QWidget* parent = nullptr);

    SessionPermissions selectedPermissions() const;

protected:
    void paintEvent(QPaintEvent* event) override;
    void showEvent(QShowEvent* event) override;

private:
    QCheckBox* m_chkInput = nullptr;
    QCheckBox* m_chkClipboard = nullptr;
    QCheckBox* m_chkFile = nullptr;
    QCheckBox* m_chkAudio = nullptr;
    QLabel* m_countdownLabel = nullptr;
    QTimer* m_timer = nullptr;
    int m_remainingSecs = 30;
};

} // namespace nyandesk::ui
