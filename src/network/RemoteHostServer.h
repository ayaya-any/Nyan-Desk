#pragma once

#include "audio/WasapiCapture.h"
#include "capture/ScreenCapture.h"
#include "codec/AudioCodec.h"
#include "codec/VideoCodec.h"
#include "core/Crypto.h"
#include "core/Protocol.h"
#include "network/SecureConnection.h"
#include "transfer/FileTransferManager.h"

#include <QHash>
#include <QObject>
#include <QTcpServer>
#include <QVector>
#include <atomic>
#include <memory>
#include <mutex>
#include <thread>

namespace nyandesk {

struct ActiveHostSessionInfo {
    uint64_t sessionId = 0;
    QString clientName;
    QString peerIp;
    int64_t connectedAtSecs = 0;
    uint64_t bytesSent = 0;
    uint64_t bytesReceived = 0;
    SessionPermissions permissions;
    QString activeBackend;
    VideoCodecType activeCodec = VideoCodecType::TileDelta;
    QString transportLabel;
};

class HostClientSession : public QObject {
    Q_OBJECT
public:
    HostClientSession(uint64_t sessionId,
                      QTcpSocket* socket,
                      TransportKind transportKind = TransportKind::DirectTcp,
                      const QString& sameAccountAuthToken = {},
                      QObject* parent = nullptr);
    HostClientSession(uint64_t sessionId,
                      ReliableUdpChannel* udpChannel,
                      const QString& sameAccountAuthToken = {},
                      QObject* parent = nullptr);
    ~HostClientSession() override;

    uint64_t sessionId() const { return m_sessionId; }
    bool isAuthenticated() const { return m_authenticated; }
    ActiveHostSessionInfo info() const;

    void completeApproval(bool accepted, const SessionPermissions& perms, const QString& rejectReason = {});
    void updatePermissions(const SessionPermissions& perms);
    void sendClipboardText(const QString& text);
    void disconnectClient(const QString& reason = {});

signals:
    void approvalNeeded(uint64_t sessionId, const QString& clientName, const QString& peerIp);
    void authenticated(uint64_t sessionId);
    void clipboardReceivedFromClient(const QString& text);
    void sessionClosed(uint64_t sessionId);

private slots:
    void onMessageReceived(nyandesk::MsgType type, const QByteArray& payload);
    void onDisconnected();

private:
    void sendServerHello();
    void initSession();
    void handleClientHello(const QByteArray& payload);
    void finalizeAuth(bool accepted, const SessionPermissions& perms, const QString& errorMsg);
    void startMediaWorkers();
    void stopMediaWorkers();
    void videoCaptureLoop();

    uint64_t m_sessionId = 0;
    SecureConnection* m_conn = nullptr;
    FileTransferManager* m_fileTransfer = nullptr;

    crypto::EcdhKeyPair m_ecdh;
    QByteArray m_serverNonce;
    crypto::SessionKeys m_pendingKeys;

    bool m_authenticated = false;
    bool m_awaitingApproval = false;
    QString m_sameAccountAuthToken;
    QString m_clientName;
    QString m_peerIp;
    int64_t m_connectedAtSecs = 0;
    SessionPermissions m_permissions;

    std::mutex m_cfgMutex;
    SessionConfigMsg m_config;
    int m_targetMonitorIndex = 0;
    bool m_monitorChanged = false;
    bool m_forceKeyFrame = true;
    MonitorInfo m_activeMonitor;
    QString m_activeBackendName;
    VideoCodecType m_activeCodec = VideoCodecType::TileDelta;

    std::atomic<bool> m_streaming{false};
    std::atomic<int> m_clientRttMs{0};
    std::atomic<float> m_abrScale{1.0f};
    std::thread m_videoThread;

    std::mutex m_audioMutex;
    std::unique_ptr<WasapiCapture> m_audioCapture;
    std::unique_ptr<OpusStereoCodec> m_opusEncoder;
    std::atomic<uint64_t> m_audioSeq{0};
};

class RemoteHostServer : public QObject {
    Q_OBJECT
public:
    explicit RemoteHostServer(QObject* parent = nullptr);
    ~RemoteHostServer() override;

    bool startListening(uint16_t port);
    void stopListening();
    bool isListening() const;
    uint16_t listeningPort() const;
    QString lastError() const { return m_lastError; }

    void respondToApproval(uint64_t sessionId, bool accepted, const SessionPermissions& perms);
    void disconnectSession(uint64_t sessionId);
    void updateSessionPermissions(uint64_t sessionId, const SessionPermissions& perms);
    QVector<ActiveHostSessionInfo> activeSessions() const;

    // Attach incoming connections established via Rust Nyan-Desk-Service (P2P UDP punch or TCP Relay)
    void attachIncomingRelaySocket(QTcpSocket* socket, const QString& sameAccountAuthToken = {});
    void attachIncomingP2pChannel(ReliableUdpChannel* channel, const QString& sameAccountAuthToken = {});

signals:
    void listeningStateChanged(bool listening, uint16_t port);
    void approvalRequested(uint64_t sessionId, const QString& clientName, const QString& peerIp);
    void sessionsChanged();

private slots:
    void onNewConnection();
    void onLocalClipboardChanged();

private:
    void registerSession(HostClientSession* session);
    QTcpServer* m_server = nullptr;
    QHash<uint64_t, HostClientSession*> m_sessions;
    uint64_t m_nextSessionId = 1;
    QString m_lastError;
    QByteArray m_lastAppliedClipboardHash;
};

} // namespace nyandesk
