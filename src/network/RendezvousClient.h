#pragma once

#include "network/ReliableUdpChannel.h"

#include <QHash>
#include <QList>
#include <QObject>
#include <QSslError>
#include <QSslSocket>
#include <QTcpSocket>
#include <QTimer>
#include <QUdpSocket>

namespace nyandesk {

enum class NatType {
    Unknown,
    OpenOrCone,
    Symmetric,
};

struct AccountPeerInfo {
    QString deviceId;
    QString hostName;
    bool hostEnabled = false;
    NatType natType = NatType::Unknown;
    QString observedIp;
    uint16_t tcpListenPort = 0;
    int64_t connectedAtMs = 0;
};

// Persistent client for Rust Nyan-Desk-Service:
// - Dual-port UDP STUN / NAT type probing (maintaining a warm dual-stack NAT-mapped QUdpSocket)
// - Optional TLS 1.3 Signaling registration (with SHA-256 cert fingerprint pinning), heartbeat, and 9-digit Device ID rendezvous
// - IPv6-first synchronized P2P UDP Hole Punching with automatic TCP Relay Fallback
class RendezvousClient : public QObject {
    Q_OBJECT
public:
    explicit RendezvousClient(QObject* parent = nullptr);
    ~RendezvousClient() override;

    void configure(const QString& serverHost,
                   uint16_t signalPort,
                   uint16_t stunPrimaryPort,
                   uint16_t stunSecondaryPort,
                   uint16_t relayPort,
                   bool useTls = false,
                   const QString& certFingerprint = {},
                   const QString& accountToken = {});
    void start();
    void stop();
    void setDeviceIdOverride(const QString& deviceId) { m_deviceIdOverride = deviceId; }
    void setAccountToken(const QString& accountToken);
    void loginAccount(const QString& username, const QString& password);
    void logoutAccount();

    bool isRegistered() const { return m_registered; }
    bool isTlsEnabled() const { return m_useTls; }
    bool isAccountLoggedIn() const { return !m_loggedInUsername.isEmpty(); }
    QString loggedInUsername() const { return m_loggedInUsername; }
    QString loggedInDisplayName() const { return m_loggedInDisplayName; }
    QString peerTlsFingerprint() const { return m_peerTlsFingerprint; }
    QString statusText() const { return m_statusText; }
    QString publicUdpAddr() const { return m_publicUdpAddr; }
    NatType natType() const { return m_natType; }
    QString natTypeLabel() const;
    QVector<AccountPeerInfo> accountPeers() const { return m_accountPeers; }
    bool isSameAccountPeer(const QString& deviceId) const;

    // Controller calls this to initiate P2P hole punch / Relay connection to a 9-digit device ID
    void requestConnect(const QString& targetDeviceId, bool preferP2p);

    // Explicitly refresh other online peers under the currently logged-in Member account
    void requestAccountPeers();

    // Notify server of current host status changes immediately
    void sendHeartbeatNow();

    // Builds the 40-byte NYRL binary handshake for the Rust relay server
    static QByteArray buildRelayHandshake(bool isClientRole, const QString& sessionToken);

signals:
    void registrationChanged(bool registered, const QString& statusText, nyandesk::NatType natType);
    void connectFailed(const QString& targetDeviceId, const QString& error);
    void accountLoginResult(bool ok,
                            const QString& username,
                            const QString& displayName,
                            const QString& sessionToken,
                            const QString& message);
    void accountStateChanged(bool loggedIn,
                             const QString& username,
                             const QString& displayName);
    void accountSessionInvalidated(const QString& reason);
    void accountPeersUpdated(const QVector<nyandesk::AccountPeerInfo>& peers);

    // Host-side incoming connections delivered via P2P UDP punch or TCP Relay
    void incomingHostP2pChannel(nyandesk::ReliableUdpChannel* channel, const QString& sameAccountAuthToken);
    void incomingHostRelaySocket(QTcpSocket* socket, const QString& sameAccountAuthToken);

    // Client-side outgoing connections established via P2P UDP punch or TCP Relay
    void outgoingStatusUpdate(const QString& text);
    void outgoingP2pConnected(const QString& sessionToken, nyandesk::ReliableUdpChannel* channel, const QString& sameAccountAuthToken);
    void outgoingRelayConnected(const QString& sessionToken, QTcpSocket* socket, const QString& reason, const QString& sameAccountAuthToken);

private slots:
    void onSignalConnected();
    void onSignalEncrypted();
    void onSignalSslErrors(const QList<QSslError>& errors);
    void onSignalReadyRead();
    void onSignalDisconnected();
    void onSignalError(QAbstractSocket::SocketError err);
    void onReconnectTick();
    void onHeartbeatTick();
    void onStunReadyRead();

private:
    void connectSignalSocket();
    void sendRegistration();
    void sendPendingAccountLogin();
    void sendSignalJson(const QJsonObject& obj);
    void handleServerSignal(const QJsonObject& obj);
    void ensureWarmUdpSocket();
    void probeStun();
    QUdpSocket* takeWarmUdpSocket();

    void startPunchSession(const QString& sessionToken,
                           bool isHostRole,
                           const QString& peerPublicUdp,
                           const QStringList& peerLocalUdps,
                           int timeoutMs,
                           const QString& sameAccountAuthToken);
    void startRelayPairing(const QString& sessionToken,
                           bool isHostRole,
                           uint16_t relayPort,
                           const QString& reason,
                           const QString& sameAccountAuthToken);
    void updateAccountPeersFromJson(const QJsonArray& arr);
    void clearAccountPeers();

    QString m_serverHost;
    uint16_t m_signalPort = 19528;
    uint16_t m_stunPrimaryPort = 19528;
    uint16_t m_stunSecondaryPort = 19529;
    uint16_t m_relayPort = 19530;
    bool m_useTls = false;
    QString m_certFingerprint;
    QString m_peerTlsFingerprint;
    QString m_deviceIdOverride;
    QString m_accountToken;
    QString m_loggedInUsername;
    QString m_loggedInDisplayName;

    bool m_hasPendingLogin = false;
    QString m_pendingLoginUser;
    QString m_pendingLoginPass;
    QTimer* m_loginTimeoutTimer = nullptr;

    bool m_running = false;
    bool m_registered = false;
    QString m_statusText;
    QString m_observedIp;

    QSslSocket* m_signalSocket = nullptr;
    QByteArray m_signalRecvBuf;
    QTimer* m_reconnectTimer = nullptr;
    QTimer* m_heartbeatTimer = nullptr;

    // Warm dual-stack STUN-mapped UDP socket ready to hand straight into ReliableUdpChannel for NAT hole punching
    QUdpSocket* m_warmUdp = nullptr;
    QHostAddress m_resolvedServerIp;
    uint64_t m_stunTxPrimary = 0;
    uint64_t m_stunTxSecondary = 0;
    QString m_primaryMappedAddr;
    QString m_secondaryMappedAddr;
    QString m_publicUdpAddr;
    NatType m_natType = NatType::Unknown;
    uint64_t m_nextTxId = 1;

    // Active pending punch channels keyed by sessionToken
    QHash<QString, ReliableUdpChannel*> m_pendingPunches;
    QVector<AccountPeerInfo> m_accountPeers;
};

} // namespace nyandesk
