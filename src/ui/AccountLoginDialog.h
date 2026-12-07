#pragma once

#include "network/RendezvousClient.h"
#include "ui/fluent/FluentWidgets.h"

#include <QDialog>
#include <QLabel>
#include <QStackedWidget>

namespace nyandesk::ui {

// Fluent Win11 dialog for Relay Service Member account login / session info
class AccountLoginDialog : public QDialog {
    Q_OBJECT
public:
    explicit AccountLoginDialog(RendezvousClient* rendezvous, QWidget* parent = nullptr);

protected:
    void paintEvent(QPaintEvent* event) override;
    void showEvent(QShowEvent* event) override;

private slots:
    void onSubmitLogin();
    void onLoginResult(bool ok,
                       const QString& username,
                       const QString& displayName,
                       const QString& sessionToken,
                       const QString& message);
    void onLogoutClicked();

private:
    void refreshMode();

    RendezvousClient* m_rendezvous = nullptr;
    QStackedWidget* m_pages = nullptr;

    // Login page widgets
    FluentLineEdit* m_usernameEdit = nullptr;
    FluentLineEdit* m_passwordEdit = nullptr;
    QLabel* m_errorLabel = nullptr;
    FluentButton* m_loginBtn = nullptr;

    // Signed-in info page widgets
    QLabel* m_profileNameLabel = nullptr;
    QLabel* m_profileUserLabel = nullptr;
    QLabel* m_profileServerLabel = nullptr;

    bool m_busy = false;
};

} // namespace nyandesk::ui
