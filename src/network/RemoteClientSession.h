#pragma once

#include "audio/WasapiPlayer.h"
#include "codec/AudioCodec.h"
#include "codec/VideoCodec.h"
#include "core/Crypto.h"
#include "core/Protocol.h"
#include "network/RendezvousClient.h"
#include "network/SecureConnection.h"
#include "transfer/FileTransferManager.h"

#include <QImage>
#include <QObject>
#include <QPointer>
#include <QTimer>
#include <memory>

namespace nyandesk {

struct SessionStats {
    int rttMs = 0;
    double fps = 0.0;
    double mbps = 0.0;
    QString codecName;
    QString audioCodecName;
    QString transportLabel;
    QString hostFingerprint;
    int videoWidth = 0;
    int videoHeight = 0;
};

class RemoteClientSession : public QObject {
    Q_OBJECT
public:
    explicit RemoteClientSession(QObject* parent = nullptr);
    ~RemoteClientSession() override;

    void connectToHost(const QString& host,
                       uint16_t port,
                       const QString& password,
                       const SessionConfigMsg& initialConfig);
    void connectViaRendezvous(RendezvousClient* rendezvous,
                              const QString& targetDeviceId,
                              const QString& password,
                              const SessionConfigMsg& initialConfig,
                              bool preferP2p = true);
    void disconnectFromHost();
    bool isAuthenticated() const { return m_authenticated; }

    QString hostAddress() const { return m_host; }
    uint16_t hostPort() const { return m_port; }
    QString remoteHostName() const { return m_remoteHostName; }
    QString remoteDeviceId() const { return m_remoteDeviceId; }
    QString remoteIdentityFingerprint() const { return m_remoteIdentityFingerprint; }
    QString transportLabel() const { return m_conn ? m_conn->transportLabel() : QStringLiteral("连接中"); }
    SessionPermissions permissions() const { return m_permissions; }
    QVector<MonitorInfo> monitors() const { return m_monitors; }
    int activeMonitor() const { return m_activeMonitor; }
    SessionConfigMsg sessionConfig() const { return m_config; }

    void updateConfig(const SessionConfigMsg& cfg);
    void switchMonitor(int monitorIndex);
    void requestKeyframe();
    void sendMouseEvent(const MouseEventMsg& msg);
    void sendKeyEvent(const KeyEventMsg& msg);
    void sendSpecialAction(SpecialKeyAction action);
    void sendClipboardText(const QString& text);

    void setAudioVolume(float volume01);
    void setAudioMuted(bool muted);
    bool isAudioMuted() const;
    float audioVolume() const;

    FileTransferManager* fileTransfer() const { return m_fileTransfer; }

signals:
    void statusTextChanged(const QString& text);
    void connectedAndAuthenticated(const QString& remoteHostName, const QVector<nyandesk::MonitorInfo>& monitors);
    void authFailed(const QString& reason);
    void disconnected(const QString& reason);
    void frameReady(const QImage& image);
    void monitorsChanged(const QVector<nyandesk::MonitorInfo>& monitors, int activeIndex);
    void statsUpdated(const nyandesk::SessionStats& stats);

private slots:
    void onMessageReceived(nyandesk::MsgType type, const QByteArray& payload);
    void onDisconnected();
    void onSocketError(const QString& error);
    void onPingTimer();
    void onStatsTimer();
    void onLocalClipboardChanged();

private:
    void attachConnection(SecureConnection* conn);
    void detachRendezvousSignals();
    void handleServerHello(const QByteArray& payload);
    void handleAuthResult(const QByteArray& payload);
    void handleVideoFrame(const QByteArray& payload);
    void handleAudioFrame(const QByteArray& payload);

    QString m_host;
    uint16_t m_port = kDefaultListenPort;
    QString m_password;
    QString m_sameAccountAuthToken;
    QString m_remoteHostName;
    QString m_remoteDeviceId;
    QString m_remoteIdentityFingerprint;
    SessionConfigMsg m_config;
    SessionPermissions m_permissions;
    QVector<MonitorInfo> m_monitors;
    int m_activeMonitor = 0;

    QPointer<RendezvousClient> m_rendezvous;
    bool m_waitingRendezvous = false;
    SecureConnection* m_conn = nullptr;
    FileTransferManager* m_fileTransfer = nullptr;
    crypto::EcdhKeyPair m_ecdh;
    crypto::SessionKeys m_pendingKeys;
    bool m_authenticated = false;
    bool m_manualDisconnect = false;

    std::unique_ptr<IVideoDecoder> m_decoder;
    std::unique_ptr<WasapiPlayer> m_audioPlayer;
    std::unique_ptr<OpusStereoCodec> m_opusDecoder;

    QTimer* m_pingTimer = nullptr;
    QTimer* m_statsTimer = nullptr;
    int m_lastRttMs = 0;
    int m_framesThisSecond = 0;
    uint64_t m_lastRxBytes = 0;
    int m_lastVideoW = 0;
    int m_lastVideoH = 0;
    QString m_lastCodecName;
    QString m_lastAudioCodecName;
    QByteArray m_lastClipboardHash;
};

} // namespace nyandesk
