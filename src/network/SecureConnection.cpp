#include "network/SecureConnection.h"
#include "core/Logger.h"

#include <QHostAddress>
#include <QtEndian>
#include <cstring>

namespace nyandesk {

namespace {

constexpr uint32_t kFrameMagic = 0x4E59414EU; // "NYAN"
constexpr qsizetype kFrameHeaderSize = 10;    // 4 magic + 2 type + 4 length

} // namespace

SecureConnection::SecureConnection(QTcpSocket* socket, QObject* parent)
    : QObject(parent), m_socket(socket) {
    if (m_socket) {
        m_socket->setParent(this);
        m_socket->setSocketOption(QAbstractSocket::LowDelayOption, 1);
        m_socket->setSocketOption(QAbstractSocket::KeepAliveOption, 1);

        connect(m_socket, &QTcpSocket::readyRead, this, &SecureConnection::onReadyRead);
        connect(m_socket, &QTcpSocket::bytesWritten, this, [this](qint64) {
            if (m_socket) {
                m_pendingBytes.store(m_socket->bytesToWrite());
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
    }
}

SecureConnection::~SecureConnection() {
    closeConnection();
}

bool SecureConnection::enableEncryption(const QByteArray& sendKey32,
                                        const QByteArray& sendSalt4,
                                        const QByteArray& recvKey32,
                                        const QByteArray& recvSalt4) {
    if (!m_sendCipher.init(sendKey32, sendSalt4) || !m_recvCipher.init(recvKey32, recvSalt4)) {
        return false;
    }
    m_sendSeq = 0;
    m_recvSeq = 0;
    m_encrypted = true;
    return true;
}

bool SecureConnection::isOpen() const {
    return m_socket && m_socket->state() == QAbstractSocket::ConnectedState;
}

QByteArray SecureConnection::buildAad(uint16_t msgType, uint64_t seq) {
    QByteArray aad(10, Qt::Uninitialized);
    const uint16_t typeBE = qToBigEndian(msgType);
    const uint64_t seqBE = qToBigEndian(seq);
    std::memcpy(aad.data(), &typeBE, 2);
    std::memcpy(aad.data() + 2, &seqBE, 8);
    return aad;
}

bool SecureConnection::sendMessage(MsgType type, const QByteArray& payload) {
    if (!isOpen()) {
        return false;
    }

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

    const qint64 written = m_socket->write(frame);
    if (written > 0) {
        m_bytesSent.fetch_add(static_cast<uint64_t>(written));
        m_pendingBytes.store(m_socket->bytesToWrite());
        return true;
    }
    return false;
}

void SecureConnection::closeConnection() {
    m_pendingBytes.store(0);
    if (m_socket) {
        m_socket->disconnectFromHost();
        if (m_socket->state() != QAbstractSocket::UnconnectedState) {
            m_socket->abort();
        }
    }
}

QString SecureConnection::peerAddress() const {
    if (!m_socket) return {};
    QHostAddress addr = m_socket->peerAddress();
    bool ok = false;
    const quint32 ipv4 = addr.toIPv4Address(&ok);
    if (ok) {
        return QHostAddress(ipv4).toString();
    }
    return addr.toString();
}

uint16_t SecureConnection::peerPort() const {
    return m_socket ? m_socket->peerPort() : 0;
}

void SecureConnection::onReadyRead() {
    if (!m_socket) return;

    const QByteArray chunk = m_socket->readAll();
    if (chunk.isEmpty()) return;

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
            break; // Wait for more TCP bytes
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
