#pragma once

#include "core/Crypto.h"
#include "core/Protocol.h"

#include <QByteArray>
#include <QObject>
#include <QTcpSocket>
#include <atomic>
#include <cstdint>

namespace nyandesk {

class SecureConnection : public QObject {
    Q_OBJECT
public:
    explicit SecureConnection(QTcpSocket* socket, QObject* parent = nullptr);
    ~SecureConnection() override;

    bool enableEncryption(const QByteArray& sendKey32,
                          const QByteArray& sendSalt4,
                          const QByteArray& recvKey32,
                          const QByteArray& recvSalt4);

    bool isEncrypted() const { return m_encrypted; }
    bool isOpen() const;

    bool sendMessage(MsgType type, const QByteArray& payload = {});
    void closeConnection();

    QString peerAddress() const;
    uint16_t peerPort() const;
    qint64 pendingBytesToWrite() const { return m_pendingBytes.load(); }
    uint64_t totalBytesSent() const { return m_bytesSent.load(); }
    uint64_t totalBytesReceived() const { return m_bytesReceived.load(); }

signals:
    void messageReceived(nyandesk::MsgType type, const QByteArray& payload);
    void connected();
    void disconnected();
    void errorOccurred(const QString& message);

private slots:
    void onReadyRead();

private:
    static QByteArray buildAad(uint16_t msgType, uint64_t seq);

    QTcpSocket* m_socket = nullptr;
    QByteArray m_recvBuffer;

    bool m_encrypted = false;
    crypto::AesGcmCipher m_sendCipher;
    crypto::AesGcmCipher m_recvCipher;
    uint64_t m_sendSeq = 0;
    uint64_t m_recvSeq = 0;

    std::atomic<uint64_t> m_bytesSent{0};
    std::atomic<uint64_t> m_bytesReceived{0};
    std::atomic<qint64> m_pendingBytes{0};
};

} // namespace nyandesk
