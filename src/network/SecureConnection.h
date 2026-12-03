#pragma once

#include "core/Crypto.h"
#include "core/Protocol.h"
#include "network/ReliableUdpChannel.h"

#include <QByteArray>
#include <QObject>
#include <QTcpSocket>
#include <QTimer>
#include <array>
#include <atomic>
#include <cstdint>
#include <deque>

namespace nyandesk {

enum class TransportKind {
    DirectTcp = 0,
    RelayTcp  = 1,
    P2pUdp    = 2,
};

// Framing + AES-256-GCM encrypted connection with 3-tier priority scheduler (Critical > Media > Bulk)
// Flush-time encryption guarantees Critical (input/ping) overtakes Bulk (file transfer) without breaking GCM sequence order.
class SecureConnection : public QObject {
    Q_OBJECT
public:
    static constexpr qint64 kBulkBackpressureBytes = 64 * 1024;
    static constexpr qint64 kMediaBackpressureBytes = 512 * 1024;

    explicit SecureConnection(QTcpSocket* socket,
                              TransportKind kind = TransportKind::DirectTcp,
                              QObject* parent = nullptr);
    explicit SecureConnection(ReliableUdpChannel* udpChannel, QObject* parent = nullptr);
    ~SecureConnection() override;

    bool enableEncryption(const QByteArray& sendKey32,
                          const QByteArray& sendSalt4,
                          const QByteArray& recvKey32,
                          const QByteArray& recvSalt4);

    bool isEncrypted() const { return m_encrypted; }
    bool isOpen() const;
    TransportKind transportKind() const { return m_transportKind; }
    QString transportLabel() const;

    bool sendMessage(MsgType type, const QByteArray& payload = {});
    void closeConnection();

    QString peerAddress() const;
    uint16_t peerPort() const;
    qint64 pendingBytesToWrite() const;
    int estimatedRttMs() const;
    uint64_t totalBytesSent() const { return m_bytesSent.load(); }
    uint64_t totalBytesReceived() const { return m_bytesReceived.load(); }

signals:
    void messageReceived(nyandesk::MsgType type, const QByteArray& payload);
    void connected();
    void disconnected();
    void errorOccurred(const QString& message);

private slots:
    void onTcpReadyRead();
    void onUdpDataReceived(const QByteArray& chunk);
    void flushOutgoingQueues();

private:
    struct PendingFrame {
        MsgType type;
        QByteArray payload;
    };

    void initFlushTimer();
    qint64 transportPendingBytes() const;
    bool writeEncodedFrame(MsgType type, const QByteArray& payload);
    void updateQueuedBytesAtomic();
    void processIncomingBytes(const QByteArray& chunk);
    static QByteArray buildAad(uint16_t msgType, uint64_t seq);

    TransportKind m_transportKind = TransportKind::DirectTcp;
    QTcpSocket* m_socket = nullptr;
    ReliableUdpChannel* m_udp = nullptr;
    QByteArray m_recvBuffer;

    std::array<std::deque<PendingFrame>, 3> m_queues;
    QTimer* m_flushTimer = nullptr;

    bool m_encrypted = false;
    crypto::AesGcmCipher m_sendCipher;
    crypto::AesGcmCipher m_recvCipher;
    uint64_t m_sendSeq = 0;
    uint64_t m_recvSeq = 0;

    std::atomic<uint64_t> m_bytesSent{0};
    std::atomic<uint64_t> m_bytesReceived{0};
    std::atomic<qint64> m_transportPending{0};
    std::atomic<qint64> m_queuedBytes{0};
};

} // namespace nyandesk
