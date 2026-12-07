#pragma once

#include "network/LanDiscovery.h"
#include "network/RemoteHostServer.h"
#include "network/RendezvousClient.h"
#include "ui/fluent/FluentWindow.h"

#include <QGridLayout>
#include <QLabel>
#include <QSpinBox>
#include <QSystemTrayIcon>
#include <QVBoxLayout>

namespace nyandesk::ui {

class MainWindow : public FluentWindow {
    Q_OBJECT
public:
    explicit MainWindow(QWidget* parent = nullptr);
    ~MainWindow() override;

    bool isAccountEntryVisible() const;

protected:
    void closeEvent(QCloseEvent* event) override;

private slots:
    void onHostListeningChanged(bool listening, uint16_t port);
    void onHostSessionsChanged();
    void onApprovalRequested(uint64_t sessionId, const QString& clientName, const QString& peerIp);
    void onLanPeersUpdated(const QVector<nyandesk::DiscoveredPeer>& peers);
    void onAccountPeersUpdated(const QVector<nyandesk::AccountPeerInfo>& peers);
    void onConnectClicked();

private:
    QWidget* buildHomePage();
    QWidget* buildSessionsPage();
    QWidget* buildSettingsPage();
    QWidget* buildAboutPage();
    void setupTrayIcon();

    void refreshHostInfoDisplay();
    void refreshAccountEntryUi();
    void openAccountLoginDialog();
    void applyServiceConfig();
    void rebuildAccountPeersGrid();
    void rebuildLanGrid();
    void rebuildHistoryGrid();
    void rebuildSessionsList();
    void launchRemoteSession(const QString& addressText, const QString& password);

    RemoteHostServer* m_hostServer = nullptr;
    LanDiscovery* m_lanDiscovery = nullptr;
    RendezvousClient* m_rendezvous = nullptr;
    QSystemTrayIcon* m_trayIcon = nullptr;
    bool m_quitting = false;

    FluentNavButton* m_sessionsNavBtn = nullptr;

    // Home page widgets
    QLabel* m_deviceIdLabel = nullptr;
    QLabel* m_localAddrLabel = nullptr;
    QLabel* m_tempPwdLabel = nullptr;
    bool m_tempPwdVisible = true;
    FluentToggleSwitch* m_hostSwitch = nullptr;
    FluentBadge* m_hostCardBadge = nullptr;
    FluentBadge* m_serviceStatusBadge = nullptr;
    FluentButton* m_accountTitleBtn = nullptr;
    FluentButton* m_homeAccountBtn = nullptr;

    FluentLineEdit* m_targetAddrEdit = nullptr;
    FluentLineEdit* m_targetPwdEdit = nullptr;
    FluentComboBox* m_quickCodecCombo = nullptr;
    FluentComboBox* m_quickQualityCombo = nullptr;

    QWidget* m_accountPeersSection = nullptr;
    QWidget* m_accountPeersContainer = nullptr;
    QGridLayout* m_accountPeersGrid = nullptr;
    QVector<AccountPeerInfo> m_accountPeers;

    QWidget* m_lanContainer = nullptr;
    QGridLayout* m_lanGrid = nullptr;
    QVector<DiscoveredPeer> m_latestPeers;

    QWidget* m_historyContainer = nullptr;
    QGridLayout* m_historyGrid = nullptr;

    // Sessions page widgets
    QWidget* m_sessionsListHost = nullptr;
    QVBoxLayout* m_sessionsListLayout = nullptr;
    QTimer* m_sessionRefreshTimer = nullptr;

    // Settings page widgets
    FluentSettingRow* m_unattendedRow = nullptr;
    FluentSettingRow* m_relayAccountRow = nullptr;
    FluentButton* m_relayAccountLoginBtn = nullptr;
    FluentButton* m_relayAccountLogoutBtn = nullptr;
};

} // namespace nyandesk::ui
