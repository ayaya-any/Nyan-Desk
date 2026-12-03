#pragma once

#include "network/RemoteClientSession.h"
#include "ui/FileTransferDialog.h"
#include "ui/RemoteCanvasWidget.h"
#include "ui/fluent/FluentWidgets.h"

#include <QLabel>
#include <QPointer>
#include <QScrollArea>
#include <QTimer>
#include <QWidget>

namespace nyandesk::ui {

class RemoteSessionWindow : public QWidget {
    Q_OBJECT
public:
    RemoteSessionWindow(const QString& host,
                        uint16_t port,
                        const QString& password,
                        const SessionConfigMsg& initialConfig,
                        QWidget* parent = nullptr);
    RemoteSessionWindow(RendezvousClient* rendezvous,
                        const QString& targetDeviceId,
                        const QString& password,
                        const SessionConfigMsg& initialConfig,
                        bool preferP2p,
                        QWidget* parent = nullptr);
    ~RemoteSessionWindow() override;

signals:
    void sessionConnectedRecord(const QString& host, uint16_t port, const QString& hostName, const QString& deviceId);
    void sessionEnded();

protected:
    void resizeEvent(QResizeEvent* event) override;
    void closeEvent(QCloseEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void showEvent(QShowEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;

private slots:
    void onAuthenticated(const QString& remoteHostName, const QVector<nyandesk::MonitorInfo>& monitors);
    void onAuthFailed(const QString& reason);
    void onDisconnected(const QString& reason);
    void onMonitorsChanged(const QVector<nyandesk::MonitorInfo>& monitors, int activeIndex);
    void onStatsUpdated(const nyandesk::SessionStats& stats);

private:
    void initUiAndSignals();
    void buildFloatingToolbar();
    void positionToolbar();
    void updateToolbarVisibility(bool expanded);
    void openQualityMenu();
    void openSpecialKeysMenu();
    void openFileTransferDialog();
    void captureScreenshot();
    void toggleFullscreen();

    RemoteClientSession* m_session = nullptr;
    QScrollArea* m_scrollArea = nullptr;
    RemoteCanvasWidget* m_canvas = nullptr;

    // Floating Fluent Control Pill
    QWidget* m_toolbar = nullptr;
    QWidget* m_handleTab = nullptr;
    bool m_toolbarPinned = true;
    bool m_toolbarExpanded = true;
    QTimer* m_autoHideTimer = nullptr;

    QLabel* m_peerLabel = nullptr;
    FluentBadge* m_statsBadge = nullptr;
    FluentComboBox* m_monitorCombo = nullptr;
    FluentButton* m_scaleBtn = nullptr;
    FluentButton* m_qualityBtn = nullptr;
    FluentButton* m_keysBtn = nullptr;
    FluentButton* m_audioBtn = nullptr;
    FluentButton* m_fileBtn = nullptr;
    FluentButton* m_shotBtn = nullptr;
    FluentButton* m_fullscreenBtn = nullptr;
    FluentButton* m_pinBtn = nullptr;
    FluentButton* m_disconnectBtn = nullptr;

    QPointer<FileTransferDialog> m_fileDialog;
};

} // namespace nyandesk::ui
