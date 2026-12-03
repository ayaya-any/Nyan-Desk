#include "network/ReliableUdpChannel.h"
#include "core/Logger.h"

#include <QDateTime>
#include <QtEndian>
#include <algorithm>
#include <cmath>
#include <cstring>

namespace nyandesk {

namespace {

QHostAddress normalizeAddress(const QHostAddress& addr) {
    bool ok = false;
    const quint32 ipv4 = addr.toIPv4Address(&ok);
    return ok ? QHostAddress(ipv4) : addr;
}

int endpointPriorityBucket(const QHostAddress& addr) {
    if (ReliableUdpChannel::isGlobalUnicastIpv6(addr)) return 0; // Global IPv6 first
    if (addr.protocol() == QAbstractSocket::IPv6Protocol) return 1; // Loopback / ULA IPv6 second
    return 2; // IPv4 third
}

int countBits32(uint32_t v) {
    int count = 0;
    while (v != 0) {
        v &= (v - 1);
        ++count;
    }
    return count;
}

} // namespace

ReliableUdpChannel::ReliableUdpChannel(QUdpSocket* existingSocket, QObject* parent)
    : QObject(parent), m_socket(existingSocket) {
    if (!m_socket) {
        m_socket = new QUdpSocket(this);
        // Prefer dual-stack IPv6+IPv4 bind; gracefully fall back to IPv4-only if IPv6 is disabled
        if (!m_socket->bind(QHostAddress::Any, 0)) {
            m_socket->bind(QHostAddress::AnyIPv4, 0);
        }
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
    return m_peerAddr.isNull() ? QString{} : normalizeAddress(m_peerAddr).toString();
}

bool ReliableUdpChannel::isGlobalUnicastIpv6(const QHostAddress& addr) {
    if (addr.protocol() != QAbstractSocket::IPv6Protocol) return false;
    if (addr.isNull() || addr.isLoopback() || addr.isLinkLocal() || addr.isMulticast() || addr.isUniqueLocalUnicast()) {
        return false;
    }
    bool isMappedV4 = false;
    (void)addr.toIPv4Address(&isMappedV4);
    if (isMappedV4) return false;

    const Q_IPV6ADDR b = addr.toIPv6Address();
    // 2000::/3 global unicast range
    return (b[0] & 0xE0) == 0x20;
}

QString ReliableUdpChannel::formatEndpoint(const QString& ip, uint16_t port) {
    const QString trimmed = ip.trimmed();
    if (trimmed.contains(QLatin1Char(':')) && !trimmed.startsWith(QLatin1Char('['))) {
        return QStringLiteral("[%1]:%2").arg(trimmed).arg(port);
    }
    return QStringLiteral("%1:%2").arg(trimmed).arg(port);
}

QVector<UdpEndpoint> ReliableUdpChannel::parseEndpoints(const QStringList& addrStrings) {
    QVector<UdpEndpoint> out;
    for (const QString& raw : addrStrings) {
        const QString s = raw.trimmed();
        if (s.isEmpty()) continue;

        QString hostPart;
        QString portPart;
        if (s.startsWith(QLatin1Char('['))) {
            const int closeBracket = s.indexOf(QLatin1Char(']'));
            if (closeBracket <= 1 || closeBracket + 2 >= s.size() || s[closeBracket + 1] != QLatin1Char(':')) {
                continue;
            }
            hostPart = s.mid(1, closeBracket - 1);
            portPart = s.mid(closeBracket + 2);
        } else {
            const int colon = s.lastIndexOf(QLatin1Char(':'));
            if (colon <= 0) continue;
            // Reject unbracketed IPv6 strings without port delimiters
            if (s.indexOf(QLatin1Char(':')) != colon) continue;
            hostPart = s.left(colon);
            portPart = s.mid(colon + 1);
        }

        bool ok = false;
        const int port = portPart.toInt(&ok);
        if (!ok || port <= 0 || port > 65535) continue;

        QHostAddress addr(hostPart);
        if (addr.isNull()) continue;
        addr = normalizeAddress(addr);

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

    // Prioritize Global IPv6 candidates first while keeping relative order within each address family
    std::stable_sort(out.begin(), out.end(), [](const UdpEndpoint& a, const UdpEndpoint& b) {
        return endpointPriorityBucket(a.address) < endpointPriorityBucket(b.address);
    });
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
    const uint32_t effectiveCwnd = std::clamp<uint32_t>(
        static_cast<uint32_t>(m_cwnd),
        static_cast<uint32_t>(kMinCwnd),
        static_cast<uint32_t>(kMaxCwnd));

    while (!m_sendPending.empty() &&
           m_inFlight.size() < effectiveCwnd &&
           (m_nextSendSeq - m_sendUnackedBase) < 256u) {
        QByteArray chunk = std::move(m_sendPending.front());
        m_sendPending.pop_front();

        const uint32_t seq = m_nextSendSeq++;
        QByteArray dgram = buildPacket(PktData, seq, m_expectedRecvSeq, sack, chunk);
        sendRawTo(dgram, m_peerAddr, m_peerPort);

        InFlightPacket inflight;
        inflight.seq = seq;
        inflight.rawDatagram = std::move(dgram);
        inflight.firstSentMs = now;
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

void ReliableUdpChannel::updateRttSample(int64_t sampleMs) {
    const double rtt = std::clamp<double>(static_cast<double>(sampleMs), 1.0, 2000.0);
    if (!m_hasRttSample) {
        m_srttMs = rtt;
        m_rttvarMs = rtt * 0.5;
        m_hasRttSample = true;
    } else {
        m_rttvarMs = 0.75 * m_rttvarMs + 0.25 * std::abs(m_srttMs - rtt);
        m_srttMs = 0.875 * m_srttMs + 0.125 * rtt;
    }
    m_rtoMs = std::clamp(m_srttMs + std::max(15.0, 4.0 * m_rttvarMs), kMinRtoMs, kMaxRtoMs);
    m_estimatedRttMs.store(static_cast<int>(std::lround(m_srttMs)));
}

void ReliableUdpChannel::onCongestionEvent(int64_t nowMs) {
    const int64_t minEpochMs = std::max<int64_t>(50, static_cast<int64_t>(m_srttMs));
    if (nowMs - m_lastCongestionEpochMs < minEpochMs) {
        return;
    }
    m_lastCongestionEpochMs = nowMs;
    m_ssthresh = std::max(kMinCwnd, m_cwnd * 0.5);
    m_cwnd = std::max(kMinCwnd, m_cwnd * 0.7);
    m_cwndAtomic.store(static_cast<uint32_t>(m_cwnd));
}

void ReliableUdpChannel::handleAckInfo(uint32_t cumAck, uint32_t sackMask) {
    const int64_t now = QDateTime::currentMSecsSinceEpoch();
    int newlyAcked = 0;

    if (cumAck > m_sendUnackedBase) {
        m_sendUnackedBase = cumAck;
        auto it = m_inFlight.begin();
        while (it != m_inFlight.end() && it->first < cumAck) {
            if (it->second.retries == 0 && it->second.firstSentMs > 0) {
                updateRttSample(now - it->second.firstSentMs);
            }
            it = m_inFlight.erase(it);
            ++newlyAcked;
        }
    }

    if (sackMask != 0) {
        for (uint32_t bit = 0; bit < 32; ++bit) {
            if (sackMask & (1u << bit)) {
                auto it = m_inFlight.find(cumAck + 1 + bit);
                if (it != m_inFlight.end()) {
                    if (it->second.retries == 0 && it->second.firstSentMs > 0) {
                        updateRttSample(now - it->second.firstSentMs);
                    }
                    m_inFlight.erase(it);
                    ++newlyAcked;
                }
            }
        }

        // Fast retransmit: if >= 2 packets beyond cumAck have been selectively ACKed,
        // the gap packet at cumAck is very likely lost — retransmit immediately without waiting for RTO!
        if (countBits32(sackMask) >= 2) {
            auto holeIt = m_inFlight.find(cumAck);
            if (holeIt != m_inFlight.end()) {
                const int64_t minGapMs = std::max<int64_t>(15, static_cast<int64_t>(m_srttMs * 0.5));
                if (now - holeIt->second.lastSentMs >= minGapMs) {
                    sendRawTo(holeIt->second.rawDatagram, m_peerAddr, m_peerPort);
                    holeIt->second.lastSentMs = now;
                    ++holeIt->second.retries;
                    onCongestionEvent(now);
                }
            }
        }
    }

    // AIMD cwnd growth (Slow Start -> Congestion Avoidance)
    if (newlyAcked > 0) {
        for (int i = 0; i < newlyAcked; ++i) {
            if (m_cwnd < m_ssthresh) {
                m_cwnd += 1.0;
            } else {
                m_cwnd += 1.0 / std::max(1.0, m_cwnd);
            }
        }
        m_cwnd = std::clamp(m_cwnd, kMinCwnd, kMaxCwnd);
        m_cwndAtomic.store(static_cast<uint32_t>(m_cwnd));
    }

    flushSendWindow();
    updatePendingAtomic();
}

void ReliableUdpChannel::onArqTick() {
    if (!m_established || m_closed) return;
    const int64_t now = QDateTime::currentMSecsSinceEpoch();
    int resent = 0;
    bool hadTimeoutLoss = false;

    for (auto& [seq, pkt] : m_inFlight) {
        const double backoff = std::pow(1.5, std::min(pkt.retries, 4));
        const int64_t rto = std::min<int64_t>(static_cast<int64_t>(m_rtoMs * backoff), 1200);
        if (now - pkt.lastSentMs >= rto) {
            sendRawTo(pkt.rawDatagram, m_peerAddr, m_peerPort);
            pkt.lastSentMs = now;
            ++pkt.retries;
            hadTimeoutLoss = true;
            if (++resent >= 16) break;
        }
    }

    if (hadTimeoutLoss) {
        onCongestionEvent(now);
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
        const QHostAddress normSender = normalizeAddress(sender);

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
                NYAN_LOG_INFO("P2P", QStringLiteral("UDP hole punch SUCCEEDED! Direct peer %1")
                                         .arg(formatEndpoint(m_peerAddr.toString(), m_peerPort)));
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
