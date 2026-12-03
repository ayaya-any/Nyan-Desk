#include "network/ReliableUdpChannel.h"
#include "core/Logger.h"

#include <QDateTime>
#include <QtEndian>
#include <algorithm>
#include <cstring>

namespace nyandesk {

namespace {

QHostAddress normalizeIpv4(const QHostAddress& addr) {
    bool ok = false;
    const quint32 ipv4 = addr.toIPv4Address(&ok);
    return ok ? QHostAddress(ipv4) : addr;
}

} // namespace

ReliableUdpChannel::ReliableUdpChannel(QUdpSocket* existingSocket, QObject* parent)
    : QObject(parent), m_socket(existingSocket) {
    if (!m_socket) {
        m_socket = new QUdpSocket(this);
        m_socket->bind(QHostAddress::AnyIPv4, 0);
    } else {
        m_socket->setParent(this);
        m_socket->disconnect();
    }

    connect(m_socket, &QUdpSocket::readyRead, this, &ReliableUdpChannel::onReadyRead);

    m_punchTimer = new QTimer(this);
    m_punchTimer->setInterval(60);
    connect(m_punchTimer, &QTimer::timeout, this, &ReliableUdpChannel::onPunchTick);

    m_punchTimeoutTimer = new QTimer(this);
    m_punchTimeoutTimer->setSingleShot(true);
    connect(m_punchTimeoutTimer, &QTimer::timeout, this, &ReliableUdpChannel::onPunchTimeout);

    m_arqTimer = new QTimer(this);
    m_arqTimer->setInterval(12);
    connect(m_arqTimer, &QTimer::timeout, this, &ReliableUdpChannel::onArqTick);

    m_keepAliveTimer = new QTimer(this);
    m_keepAliveTimer->setInterval(3000);
    connect(m_keepAliveTimer, &QTimer::timeout, this, &ReliableUdpChannel::onKeepAliveTick);
}

ReliableUdpChannel::~ReliableUdpChannel() {
    closeChannel();
}

uint16_t ReliableUdpChannel::localPort() const {
    return m_socket ? m_socket->localPort() : 0;
}

QString ReliableUdpChannel::peerAddress() const {
    return m_peerAddr.isNull() ? QString{} : normalizeIpv4(m_peerAddr).toString();
}

QVector<UdpEndpoint> ReliableUdpChannel::parseEndpoints(const QStringList& addrStrings) {
    QVector<UdpEndpoint> out;
    for (const QString& raw : addrStrings) {
        const QString s = raw.trimmed();
        const int colon = s.lastIndexOf(QLatin1Char(':'));
        if (colon <= 0) continue;
        bool ok = false;
        const int port = s.mid(colon + 1).toInt(&ok);
        if (!ok || port <= 0 || port > 65535) continue;
        QHostAddress addr(s.left(colon));
        if (addr.isNull()) continue;
        addr = normalizeIpv4(addr);

        bool dup = false;
        for (const auto& e : out) {
            if (e.address == addr && e.port == static_cast<uint16_t>(port)) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            out.push_back({addr, static_cast<uint16_t>(port)});
        }
    }
    return out;
}

QByteArray ReliableUdpChannel::buildPacket(PacketType type,
                                           uint32_t seq,
                                           uint32_t ack,
                                           uint32_t sackMask,
                                           const QByteArray& payload) {
    QByteArray pkt(kHeaderSize + payload.size(), Qt::Uninitialized);
    const uint16_t magicBE = qToBigEndian(kMagic);
    const uint32_t seqBE = qToBigEndian(seq);
    const uint32_t ackBE = qToBigEndian(ack);
    const uint32_t sackBE = qToBigEndian(sackMask);
    const uint16_t lenBE = qToBigEndian(static_cast<uint16_t>(payload.size()));

    std::memcpy(pkt.data() + 0, &magicBE, 2);
    pkt[2] = static_cast<char>(type);
    pkt[3] = 0;
    std::memcpy(pkt.data() + 4, &seqBE, 4);
    std::memcpy(pkt.data() + 8, &ackBE, 4);
    std::memcpy(pkt.data() + 12, &sackBE, 4);
    std::memcpy(pkt.data() + 16, &lenBE, 2);
    if (!payload.isEmpty()) {
        std::memcpy(pkt.data() + kHeaderSize, payload.constData(), static_cast<size_t>(payload.size()));
    }
    return pkt;
}

void ReliableUdpChannel::sendRawTo(const QByteArray& datagram, const QHostAddress& addr, uint16_t port) {
    if (m_socket && !m_closed && !addr.isNull() && port > 0) {
        m_socket->writeDatagram(datagram, addr, port);
    }
}

void ReliableUdpChannel::startPunching(const QString& sessionToken,
                                       const QVector<UdpEndpoint>& candidates,
                                       int timeoutMs) {
    m_tokenBytes = sessionToken.toLatin1();
    m_candidates = candidates;
    m_gotPeerPunch = false;
    m_gotPeerAck = false;
    m_established = false;
    m_closed = false;

    if (m_candidates.isEmpty()) {
        QTimer::singleShot(0, this, [this]() {
            emit punchFailed(QStringLiteral("无可用 UDP 打洞候选地址"));
        });
        return;
    }

    NYAN_LOG_INFO("P2P", QStringLiteral("Starting UDP hole punch from local port %1 against %2 candidates (timeout %3ms)")
                             .arg(localPort())
                             .arg(m_candidates.size())
                             .arg(timeoutMs));

    onPunchTick();
    m_punchTimer->start();
    m_punchTimeoutTimer->start(std::max(500, timeoutMs));
}

void ReliableUdpChannel::onPunchTick() {
    if (m_closed || m_established) {
        m_punchTimer->stop();
        return;
    }
    const QByteArray punchPkt = buildPacket(PktPunch, 0, 0, 0, m_tokenBytes);
    for (const auto& ep : m_candidates) {
        sendRawTo(punchPkt, ep.address, ep.port);
    }
    if (m_gotPeerPunch && !m_peerAddr.isNull()) {
        const QByteArray ackPkt = buildPacket(PktPunchAck, 0, 0, 0, m_tokenBytes);
        sendRawTo(ackPkt, m_peerAddr, m_peerPort);
    }
}

void ReliableUdpChannel::onPunchTimeout() {
    if (m_established || m_closed) return;
    m_punchTimer->stop();
    NYAN_LOG_WARN("P2P", QStringLiteral("UDP hole punching timed out"));
    emit punchFailed(QStringLiteral("UDP NAT 打洞超时"));
}

bool ReliableUdpChannel::writeBytes(const QByteArray& data) {
    if (!m_established || m_closed || data.isEmpty()) {
        return false;
    }

    qsizetype offset = 0;
    while (offset < data.size()) {
        const qsizetype len = std::min<qsizetype>(kMaxChunkSize, data.size() - offset);
        m_sendPending.push_back(data.mid(offset, len));
        offset += len;
    }

    flushSendWindow();
    updatePendingAtomic();
    return true;
}

void ReliableUdpChannel::flushSendWindow() {
    if (!m_established || m_closed) return;
    const int64_t now = QDateTime::currentMSecsSinceEpoch();
    const uint32_t sack = computeSackMask();

    while (!m_sendPending.empty() && (m_nextSendSeq - m_sendUnackedBase) < kWindowSize) {
        QByteArray chunk = std::move(m_sendPending.front());
        m_sendPending.pop_front();

        const uint32_t seq = m_nextSendSeq++;
        QByteArray dgram = buildPacket(PktData, seq, m_expectedRecvSeq, sack, chunk);
        sendRawTo(dgram, m_peerAddr, m_peerPort);

        InFlightPacket inflight;
        inflight.seq = seq;
        inflight.rawDatagram = std::move(dgram);
        inflight.lastSentMs = now;
        inflight.retries = 0;
        m_inFlight.emplace(seq, std::move(inflight));
    }
}

uint32_t ReliableUdpChannel::computeSackMask() const {
    uint32_t mask = 0;
    for (const auto& [seq, _] : m_recvReorder) {
        if (seq > m_expectedRecvSeq && seq <= m_expectedRecvSeq + 32) {
            mask |= (1u << (seq - m_expectedRecvSeq - 1));
        }
    }
    return mask;
}

void ReliableUdpChannel::sendAck() {
    if (!m_established || m_closed) return;
    const QByteArray pkt = buildPacket(PktAck, 0, m_expectedRecvSeq, computeSackMask());
    sendRawTo(pkt, m_peerAddr, m_peerPort);
}

void ReliableUdpChannel::handleAckInfo(uint32_t cumAck, uint32_t sackMask) {
    if (cumAck > m_sendUnackedBase) {
        m_sendUnackedBase = cumAck;
        auto it = m_inFlight.begin();
        while (it != m_inFlight.end() && it->first < cumAck) {
            it = m_inFlight.erase(it);
        }
    }
    if (sackMask != 0) {
        for (uint32_t bit = 0; bit < 32; ++bit) {
            if (sackMask & (1u << bit)) {
                m_inFlight.erase(cumAck + 1 + bit);
            }
        }
    }
    flushSendWindow();
    updatePendingAtomic();
}

void ReliableUdpChannel::onArqTick() {
    if (!m_established || m_closed) return;
    const int64_t now = QDateTime::currentMSecsSinceEpoch();
    int resent = 0;

    for (auto& [seq, pkt] : m_inFlight) {
        const int64_t rto = std::min<int64_t>(40 + pkt.retries * 35, 300);
        if (now - pkt.lastSentMs >= rto) {
            sendRawTo(pkt.rawDatagram, m_peerAddr, m_peerPort);
            pkt.lastSentMs = now;
            ++pkt.retries;
            if (++resent >= 16) break;
        }
    }

    flushSendWindow();
}

void ReliableUdpChannel::onKeepAliveTick() {
    if (!m_established || m_closed) return;
    const int64_t now = QDateTime::currentMSecsSinceEpoch();
    if (m_lastPeerActivityMs > 0 && (now - m_lastPeerActivityMs) > 20000) {
        NYAN_LOG_WARN("P2P", QStringLiteral("P2P UDP peer keepalive timeout (20s)"));
        closeChannel();
        return;
    }
    const QByteArray ka = buildPacket(PktKeepAlive, 0, m_expectedRecvSeq, computeSackMask());
    sendRawTo(ka, m_peerAddr, m_peerPort);
}

void ReliableUdpChannel::onReadyRead() {
    if (!m_socket || m_closed) return;

    while (!m_closed && m_socket && m_socket->state() == QAbstractSocket::BoundState && m_socket->hasPendingDatagrams()) {
        QByteArray dgram;
        dgram.resize(static_cast<qsizetype>(m_socket->pendingDatagramSize()));
        QHostAddress sender;
        quint16 senderPort = 0;
        const qint64 n = m_socket->readDatagram(dgram.data(), dgram.size(), &sender, &senderPort);
        if (n < kHeaderSize) continue;

        uint16_t magicBE = 0;
        uint32_t seqBE = 0, ackBE = 0, sackBE = 0;
        uint16_t lenBE = 0;
        std::memcpy(&magicBE, dgram.constData() + 0, 2);
        const auto pktType = static_cast<PacketType>(static_cast<uint8_t>(dgram[2]));
        std::memcpy(&seqBE, dgram.constData() + 4, 4);
        std::memcpy(&ackBE, dgram.constData() + 8, 4);
        std::memcpy(&sackBE, dgram.constData() + 12, 4);
        std::memcpy(&lenBE, dgram.constData() + 16, 2);

        if (qFromBigEndian(magicBE) != kMagic) continue;
        const uint32_t seq = qFromBigEndian(seqBE);
        const uint32_t ack = qFromBigEndian(ackBE);
        const uint32_t sack = qFromBigEndian(sackBE);
        const uint16_t payloadLen = qFromBigEndian(lenBE);
        if (kHeaderSize + payloadLen > dgram.size()) continue;

        const QByteArray payload = dgram.mid(kHeaderSize, payloadLen);
        const QHostAddress normSender = normalizeIpv4(sender);

        if (!m_established) {
            if (pktType == PktPunch && payload == m_tokenBytes) {
                m_peerAddr = normSender;
                m_peerPort = senderPort;
                m_gotPeerPunch = true;
                const QByteArray ackPkt = buildPacket(PktPunchAck, 0, 0, 0, m_tokenBytes);
                sendRawTo(ackPkt, m_peerAddr, m_peerPort);
                sendRawTo(ackPkt, m_peerAddr, m_peerPort);
            } else if (pktType == PktPunchAck && payload == m_tokenBytes) {
                m_peerAddr = normSender;
                m_peerPort = senderPort;
                m_gotPeerAck = true;
                // Reply with a PUNCH_ACK as well so peer also sees bidirectional confirmation
                const QByteArray ackPkt = buildPacket(PktPunchAck, 0, 0, 0, m_tokenBytes);
                sendRawTo(ackPkt, m_peerAddr, m_peerPort);
            }

            if (m_gotPeerAck && !m_established) {
                m_established = true;
                m_lastPeerActivityMs = QDateTime::currentMSecsSinceEpoch();
                m_punchTimer->stop();
                m_punchTimeoutTimer->stop();
                m_arqTimer->start();
                m_keepAliveTimer->start();
                NYAN_LOG_INFO("P2P", QStringLiteral("UDP hole punch SUCCEEDED! Direct peer %1:%2")
                                         .arg(m_peerAddr.toString())
                                         .arg(m_peerPort));
                emit punchSucceeded(m_peerAddr.toString(), m_peerPort);
            }
            continue;
        }

        // Established: verify packet comes from our punched peer
        if (normSender != m_peerAddr || senderPort != m_peerPort) {
            continue;
        }
        m_lastPeerActivityMs = QDateTime::currentMSecsSinceEpoch();

        switch (pktType) {
            case PktPunch: {
                // Peer may still be finishing its punch handshake; re-confirm
                if (payload == m_tokenBytes) {
                    sendRawTo(buildPacket(PktPunchAck, 0, 0, 0, m_tokenBytes), m_peerAddr, m_peerPort);
                }
                break;
            }
            case PktPunchAck:
                break;

            case PktData: {
                handleAckInfo(ack, sack);
                if (seq == m_expectedRecvSeq) {
                    QByteArray ready = payload;
                    ++m_expectedRecvSeq;
                    while (true) {
                        auto it = m_recvReorder.find(m_expectedRecvSeq);
                        if (it == m_recvReorder.end()) break;
                        ready.append(it->second);
                        m_recvReorder.erase(it);
                        ++m_expectedRecvSeq;
                    }
                    sendAck();
                    if (!ready.isEmpty()) {
                        emit dataReceived(ready);
                    }
                } else if (seq > m_expectedRecvSeq && seq < m_expectedRecvSeq + 256) {
                    m_recvReorder.try_emplace(seq, payload);
                    sendAck();
                } else {
                    // Duplicate old packet -> re-send ACK so peer stops retransmitting
                    sendAck();
                }
                break;
            }

            case PktAck:
            case PktKeepAlive:
                handleAckInfo(ack, sack);
                break;

            case PktClose:
                closeChannel();
                return;
        }
    }
}

void ReliableUdpChannel::updatePendingAtomic() {
    qint64 total = 0;
    for (const auto& c : m_sendPending) {
        total += c.size();
    }
    for (const auto& [_, p] : m_inFlight) {
        total += p.rawDatagram.size();
    }
    m_pendingBytes.store(total);
}

void ReliableUdpChannel::closeChannel() {
    if (m_closed) return;
    if (m_established && m_socket) {
        const QByteArray bye = buildPacket(PktClose, 0, m_expectedRecvSeq, 0);
        sendRawTo(bye, m_peerAddr, m_peerPort);
        sendRawTo(bye, m_peerAddr, m_peerPort);
    }
    m_closed = true;
    m_established = false;
    m_punchTimer->stop();
    m_punchTimeoutTimer->stop();
    m_arqTimer->stop();
    m_keepAliveTimer->stop();
    m_sendPending.clear();
    m_inFlight.clear();
    m_recvReorder.clear();
    m_pendingBytes.store(0);
    if (m_socket) {
        m_socket->close();
    }
    emit disconnected();
}

} // namespace nyandesk
