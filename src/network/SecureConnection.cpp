#include "network/SecureConnection.h"
#include "core/Logger.h"

#include <QHostAddress>
#include <QMetaObject>
#include <QtEndian>
#include <cstring>

namespace nyandesk {

namespace {

constexpr uint32_t kFrameMagic = 0x4E59414EU; // "NYAN"
constexpr qsizetype kFrameHeaderSize = 10;    // 4 magic + 2 type + 4 length

} // namespace

SecureConnection::SecureConnection(QTcpSocket* socket, TransportKind kind, QObject* parent)
    : QObject(parent), m_transportKind(kind), m_socket(socket) {
    initFlushTimer();
    if (m_socket) {
        m_socket->setParent(this);
        m_socket->setSocketOption(QAbstractSocket::LowDelayOption, 1);
        m_socket->setSocketOption(QAbstractSocket::KeepAliveOption, 1);

        connect(m_socket, &QTcpSocket::readyRead, this, &SecureConnection::onTcpReadyRead);
        connect(m_socket, &QTcpSocket::bytesWritten, this, [this](qint64) {
            if (m_socket) {
                m_transportPending.store(m_socket->bytesToWrite());
                flushOutgoingQueues();
            }
        });
        connect(m_socket, &QTcpSocket::connected, this, [this]() {
            m_socket->setSocketOption(QAbstractSocket::LowDelayOption, 1);
            emit connected();
        });
        connect(m_socket, &QTcpSocket::disconnected, this, &SecureConnection::disconnected);
        connect(m_socket, &QTcpSocket::errorOccurred, this, [this](QAbstractSocket::SocketError) {
            if (m_socket) {
                emit errorOccurred(m_socket->errorString());
            }
        });

        // Drain any already-buffered bytes (e.g., ServerHello arriving immediately after relay OK ack)
        if (m_socket->bytesAvailable() > 0) {
            QMetaObject::invokeMethod(this, &SecureConnection::onTcpReadyRead, Qt::QueuedConnection);
        }
    }
}

SecureConnection::SecureConnection(ReliableUdpChannel* udpChannel, QObject* parent)
    : QObject(parent), m_transportKind(TransportKind::P2pUdp), m_udp(udpChannel) {
    initFlushTimer();
    if (m_udp) {
        m_udp->setParent(this);
        connect(m_udp, &ReliableUdpChannel::dataReceived, this, &SecureConnection::onUdpDataReceived);
        connect(m_udp, &ReliableUdpChannel::disconnected, this, &SecureConnection::disconnected);
    }
}

SecureConnection::~SecureConnection() {
    closeConnection();
}

void SecureConnection::initFlushTimer() {
    m_flushTimer = new QTimer(this);
    m_flushTimer->setInterval(10);
    connect(m_flushTimer, &QTimer::timeout, this, &SecureConnection::flushOutgoingQueues);
}

QString SecureConnection::transportLabel() const {
    switch (m_transportKind) {
        case TransportKind::DirectTcp: return QStringLiteral("直连 TCP");
        case TransportKind::RelayTcp:  return QStringLiteral("中继转发");
        case TransportKind::P2pUdp:    return QStringLiteral("P2P 打洞");
    }
    return QStringLiteral("TCP");
}

bool SecureConnection::enableEncryption(const QByteArray& sendKey32,
                                        const QByteArray& sendSalt4,
                                        const QByteArray& recvKey32,
                                        const QByteArray& recvSalt4) {
    // Ensure all prior handshake frames have been flushed in plaintext before switching keys
    flushOutgoingQueues();

    if (!m_sendCipher.init(sendKey32, sendSalt4) || !m_recvCipher.init(recvKey32, recvSalt4)) {
        return false;
    }
    m_sendSeq = 0;
    m_recvSeq = 0;
    m_encrypted = true;
    return true;
}

bool SecureConnection::isOpen() const {
    if (m_socket) {
        return m_socket->state() == QAbstractSocket::ConnectedState;
    }
    if (m_udp) {
        return m_udp->isEstablished();
    }
    return false;
}

qint64 SecureConnection::transportPendingBytes() const {
    if (m_udp) {
        return m_udp->pendingBytesToWrite();
    }
    if (m_socket) {
        return m_socket->bytesToWrite();
    }
    return m_transportPending.load();
}

qint64 SecureConnection::pendingBytesToWrite() const {
    return transportPendingBytes() + m_queuedBytes.load();
}

int SecureConnection::estimatedRttMs() const {
    return m_udp ? m_udp->estimatedRttMs() : -1;
}

QByteArray SecureConnection::buildAad(uint16_t msgType, uint64_t seq) {
    QByteArray aad(10, Qt::Uninitialized);
    const uint16_t typeBE = qToBigEndian(msgType);
    const uint64_t seqBE = qToBigEndian(seq);
    std::memcpy(aad.data(), &typeBE, 2);
    std::memcpy(aad.data() + 2, &seqBE, 8);
    return aad;
}

bool SecureConnection::writeEncodedFrame(MsgType type, const QByteArray& payload) {
    const uint16_t rawType = static_cast<uint16_t>(type);
    QByteArray body;
    if (m_encrypted) {
        const uint64_t seq = m_sendSeq++;
        if (!m_sendCipher.encrypt(seq, buildAad(rawType, seq), payload, body)) {
            NYAN_LOG_ERROR("Net", QStringLiteral("AES-GCM encryption failed"));
            return false;
        }
    } else {
        body = payload;
    }

    if (static_cast<uint32_t>(body.size()) > kMaxPacketPayloadSize) {
        NYAN_LOG_ERROR("Net", QStringLiteral("Outgoing packet exceeded max size (%1)").arg(body.size()));
        return false;
    }

    QByteArray frame(kFrameHeaderSize + body.size(), Qt::Uninitialized);
    const uint32_t magicBE = qToBigEndian(kFrameMagic);
    const uint16_t typeBE = qToBigEndian(rawType);
    const uint32_t lenBE = qToBigEndian(static_cast<uint32_t>(body.size()));
    std::memcpy(frame.data(), &magicBE, 4);
    std::memcpy(frame.data() + 4, &typeBE, 2);
    std::memcpy(frame.data() + 6, &lenBE, 4);
    if (!body.isEmpty()) {
        std::memcpy(frame.data() + kFrameHeaderSize, body.constData(), static_cast<size_t>(body.size()));
    }

    if (m_socket) {
        const qint64 written = m_socket->write(frame);
        if (written > 0) {
            m_bytesSent.fetch_add(static_cast<uint64_t>(written));
            m_transportPending.store(m_socket->bytesToWrite());
            return true;
        }
        return false;
    }
    if (m_udp) {
        if (m_udp->writeBytes(frame)) {
            m_bytesSent.fetch_add(static_cast<uint64_t>(frame.size()));
            return true;
        }
        return false;
    }
    return false;
}

void SecureConnection::updateQueuedBytesAtomic() {
    qint64 total = 0;
    for (const auto& q : m_queues) {
        for (const auto& item : q) {
            total += item.payload.size() + kFrameHeaderSize;
        }
    }
    m_queuedBytes.store(total);
}

void SecureConnection::flushOutgoingQueues() {
    if (!isOpen()) {
        if (m_flushTimer && m_flushTimer->isActive()) {
            m_flushTimer->stop();
        }
        return;
    }

    auto& criticalQ = m_queues[static_cast<size_t>(PacketPriority::Critical)];
    auto& mediaQ    = m_queues[static_cast<size_t>(PacketPriority::Media)];
    auto& bulkQ     = m_queues[static_cast<size_t>(PacketPriority::Bulk)];

    // 1. Always drain Critical queue immediately (Handshake, Input, Ping/Pong, Control)
    while (!criticalQ.empty()) {
        PendingFrame item = std::move(criticalQ.front());
        criticalQ.pop_front();
        if (!writeEncodedFrame(item.type, item.payload)) {
            break;
        }
    }

    // 2. Drain Media queue (Audio/Video/Config/Clipboard) while transport backlog < 512 KB
    while (!mediaQ.empty() && transportPendingBytes() < kMediaBackpressureBytes) {
        PendingFrame item = std::move(mediaQ.front());
        mediaQ.pop_front();
        if (!writeEncodedFrame(item.type, item.payload)) {
            break;
        }
    }

    // 3. Drain Bulk queue (File transfer) ONLY when Critical & Media are empty AND transport backlog < 64 KB
    while (criticalQ.empty() && mediaQ.empty() && !bulkQ.empty() &&
           transportPendingBytes() < kBulkBackpressureBytes) {
        PendingFrame item = std::move(bulkQ.front());
        bulkQ.pop_front();
        if (!writeEncodedFrame(item.type, item.payload)) {
            break;
        }
    }

    updateQueuedBytesAtomic();

    const bool hasPending = !criticalQ.empty() || !mediaQ.empty() || !bulkQ.empty();
    if (m_flushTimer) {
        if (hasPending && !m_flushTimer->isActive()) {
            m_flushTimer->start();
        } else if (!hasPending && m_flushTimer->isActive()) {
            m_flushTimer->stop();
        }
    }
}

bool SecureConnection::sendMessage(MsgType type, const QByteArray& payload) {
    if (!isOpen()) {
        return false;
    }
    if (static_cast<uint32_t>(payload.size()) > kMaxPacketPayloadSize) {
        NYAN_LOG_ERROR("Net", QStringLiteral("Outgoing payload exceeded max size (%1)").arg(payload.size()));
        return false;
    }

    const size_t idx = static_cast<size_t>(priorityForMsgType(type));
    m_queues[idx].push_back(PendingFrame{type, payload});
    flushOutgoingQueues();
    return true;
}

void SecureConnection::closeConnection() {
    if (m_flushTimer) {
        m_flushTimer->stop();
    }
    for (auto& q : m_queues) {
        q.clear();
    }
    m_transportPending.store(0);
    m_queuedBytes.store(0);
    if (m_socket) {
        m_socket->disconnectFromHost();
        if (m_socket->state() != QAbstractSocket::UnconnectedState) {
            m_socket->abort();
        }
    }
    if (m_udp) {
        m_udp->closeChannel();
    }
}

QString SecureConnection::peerAddress() const {
    if (m_socket) {
        QHostAddress addr = m_socket->peerAddress();
        bool ok = false;
        const quint32 ipv4 = addr.toIPv4Address(&ok);
        return ok ? QHostAddress(ipv4).toString() : addr.toString();
    }
    if (m_udp) {
        return m_udp->peerAddress();
    }
    return {};
}

uint16_t SecureConnection::peerPort() const {
    if (m_socket) return m_socket->peerPort();
    if (m_udp) return m_udp->peerPort();
    return 0;
}

void SecureConnection::onTcpReadyRead() {
    if (!m_socket) return;
    const QByteArray chunk = m_socket->readAll();
    if (!chunk.isEmpty()) {
        processIncomingBytes(chunk);
    }
}

void SecureConnection::onUdpDataReceived(const QByteArray& chunk) {
    if (!chunk.isEmpty()) {
        processIncomingBytes(chunk);
    }
}

void SecureConnection::processIncomingBytes(const QByteArray& chunk) {
    m_bytesReceived.fetch_add(static_cast<uint64_t>(chunk.size()));
    m_recvBuffer.append(chunk);

    while (m_recvBuffer.size() >= kFrameHeaderSize) {
        uint32_t magicBE = 0;
        uint16_t typeBE = 0;
        uint32_t lenBE = 0;
        std::memcpy(&magicBE, m_recvBuffer.constData(), 4);
        std::memcpy(&typeBE, m_recvBuffer.constData() + 4, 2);
        std::memcpy(&lenBE, m_recvBuffer.constData() + 6, 4);

        const uint32_t magic = qFromBigEndian(magicBE);
        const uint16_t rawType = qFromBigEndian(typeBE);
        const uint32_t bodyLen = qFromBigEndian(lenBE);

        if (magic != kFrameMagic || bodyLen > kMaxPacketPayloadSize) {
            NYAN_LOG_ERROR("Net", QStringLiteral("Invalid frame header (magic=0x%1 len=%2), closing connection")
                                      .arg(magic, 8, 16, QLatin1Char('0'))
                                      .arg(bodyLen));
            emit errorOccurred(QStringLiteral("协议帧头校验失败"));
            closeConnection();
            return;
        }

        const qsizetype totalLen = kFrameHeaderSize + static_cast<qsizetype>(bodyLen);
        if (m_recvBuffer.size() < totalLen) {
            break;
        }

        QByteArray body = m_recvBuffer.mid(kFrameHeaderSize, static_cast<qsizetype>(bodyLen));
        m_recvBuffer.remove(0, totalLen);

        QByteArray plaintext;
        if (m_encrypted) {
            const uint64_t seq = m_recvSeq++;
            if (!m_recvCipher.decrypt(seq, buildAad(rawType, seq), body, plaintext)) {
                NYAN_LOG_ERROR("Net", QStringLiteral("AES-GCM authentication failed on packet type 0x%1").arg(rawType, 4, 16, QLatin1Char('0')));
                emit errorOccurred(QStringLiteral("加密校验失败，连接已终止"));
                closeConnection();
                return;
            }
        } else {
            plaintext = std::move(body);
        }

        emit messageReceived(static_cast<MsgType>(rawType), plaintext);
        if (!isOpen()) {
            return;
        }
    }
}

} // namespace nyandesk
