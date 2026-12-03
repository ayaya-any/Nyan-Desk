#pragma once

#include <QByteArray>
#include <QHostAddress>
#include <QObject>
#include <QTimer>
#include <QUdpSocket>
#include <QVector>
#include <atomic>
#include <cstdint>
#include <deque>
#include <map>

namespace nyandesk {

struct UdpEndpoint {
    QHostAddress address;
    uint16_t port = 0;
};

// NAT-punched P2P reliable ordered byte stream over dual-stack QUdpSocket
// Features: IPv6-first candidate priority, RFC 6298 EWMA RTT/RTO, AIMD congestion window (cwnd), SACK fast-retransmit
class ReliableUdpChannel : public QObject {
    Q_OBJECT
public:
    static constexpr uint16_t kMagic = 0x4E55; // "NU"
    static constexpr int kHeaderSize = 18;
    static constexpr int kMaxChunkSize = 1160;
    static constexpr double kMinCwnd = 16.0;
    static constexpr double kInitialCwnd = 32.0;
    static constexpr double kInitialSsthresh = 64.0;
    static constexpr double kMaxCwnd = 192.0;
    static constexpr double kMinRtoMs = 45.0;
    static constexpr double kMaxRtoMs = 600.0;

    // Takes ownership of an existing bound QUdpSocket (e.g., STUN-probed socket with active NAT mapping)
    // or creates a fresh dual-stack UDP socket if `existingSocket` is nullptr.
    explicit ReliableUdpChannel(QUdpSocket* existingSocket = nullptr, QObject* parent = nullptr);
    ~ReliableUdpChannel() override;

    uint16_t localPort() const;
    QString peerAddress() const;
    uint16_t peerPort() const { return m_peerPort; }
    bool isEstablished() const { return m_established && !m_closed; }
    qint64 pendingBytesToWrite() const { return m_pendingBytes.load(); }
    int estimatedRttMs() const { return m_estimatedRttMs.load(); }
    uint32_t cwnd() const { return m_cwndAtomic.load(); }

    // Begins simultaneous UDP hole punching against candidate endpoints
    void startPunching(const QString& sessionToken,
                       const QVector<UdpEndpoint>& candidates,
                       int timeoutMs = 2800);

    // Enqueues raw stream bytes for reliable, ordered delivery to the punched peer
    bool writeBytes(const QByteArray& data);

    void closeChannel();

    // Parses IPv4 "a.b.c.d:port" and bracketed IPv6 "[2001:db8::1]:port", sorting global IPv6 first
    static QVector<UdpEndpoint> parseEndpoints(const QStringList& addrStrings);
    static bool isGlobalUnicastIpv6(const QHostAddress& addr);
    static QString formatEndpoint(const QString& ip, uint16_t port);

signals:
    void punchSucceeded(const QString& peerIp, uint16_t peerPort);
    void punchFailed(const QString& reason);
    void dataReceived(const QByteArray& bytes);
    void disconnected();

private slots:
    void onReadyRead();
    void onPunchTick();
    void onPunchTimeout();
    void onArqTick();
    void onKeepAliveTick();

private:
    enum PacketType : uint8_t {
        PktPunch     = 1,
        PktPunchAck  = 2,
        PktData      = 3,
        PktAck       = 4,
        PktKeepAlive = 5,
        PktClose     = 6,
    };

    struct InFlightPacket {
        uint32_t seq = 0;
        QByteArray rawDatagram;
        int64_t firstSentMs = 0;
        int64_t lastSentMs = 0;
        int retries = 0;
    };

    static QByteArray buildPacket(PacketType type,
                                  uint32_t seq,
                                  uint32_t ack,
                                  uint32_t sackMask,
                                  const QByteArray& payload = {});
    void sendRawTo(const QByteArray& datagram, const QHostAddress& addr, uint16_t port);
    void sendAck();
    uint32_t computeSackMask() const;
    void flushSendWindow();
    void handleAckInfo(uint32_t cumAck, uint32_t sackMask);
    void updateRttSample(int64_t sampleMs);
    void onCongestionEvent(int64_t nowMs);
    void updatePendingAtomic();

    QUdpSocket* m_socket = nullptr;
    QByteArray m_tokenBytes;
    QVector<UdpEndpoint> m_candidates;

    QHostAddress m_peerAddr;
    uint16_t m_peerPort = 0;
    bool m_gotPeerPunch = false;
    bool m_gotPeerAck = false;
    bool m_established = false;
    bool m_closed = false;

    uint32_t m_nextSendSeq = 1;
    uint32_t m_sendUnackedBase = 1;
    uint32_t m_expectedRecvSeq = 1;

    // RFC 6298 EWMA RTT/RTO & AIMD congestion control state
    double m_srttMs = 40.0;
    double m_rttvarMs = 20.0;
    double m_rtoMs = 120.0;
    bool m_hasRttSample = false;
    double m_cwnd = kInitialCwnd;
    double m_ssthresh = kInitialSsthresh;
    int64_t m_lastCongestionEpochMs = 0;

    std::deque<QByteArray> m_sendPending;
    std::map<uint32_t, InFlightPacket> m_inFlight;
    std::map<uint32_t, QByteArray> m_recvReorder;
    int64_t m_lastPeerActivityMs = 0;
    std::atomic<qint64> m_pendingBytes{0};
    std::atomic<int> m_estimatedRttMs{0};
    std::atomic<uint32_t> m_cwndAtomic{32};

    QTimer* m_punchTimer = nullptr;
    QTimer* m_punchTimeoutTimer = nullptr;
    QTimer* m_arqTimer = nullptr;
    QTimer* m_keepAliveTimer = nullptr;
};

} // namespace nyandesk
