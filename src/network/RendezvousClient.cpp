#include "network/RendezvousClient.h"
#include "core/AppSettings.h"
#include "core/Crypto.h"
#include "core/Logger.h"
#include "network/LanDiscovery.h"

#include <QHostInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSslCertificate>
#include <QSslConfiguration>
#include <QtEndian>
#include <algorithm>
#include <cstring>

namespace nyandesk {

namespace {

QString natTypeToWire(NatType t) {
    switch (t) {
        case NatType::OpenOrCone: return QStringLiteral("open_or_cone");
        case NatType::Symmetric:  return QStringLiteral("symmetric");
        case NatType::Unknown:
        default:                  return QStringLiteral("unknown");
    }
}

NatType natTypeFromWire(const QString& s) {
    if (s == QStringLiteral("open_or_cone")) return NatType::OpenOrCone;
    if (s == QStringLiteral("symmetric")) return NatType::Symmetric;
    return NatType::Unknown;
}

QString normalizeDigits(const QString& raw) {
    QString out;
    out.reserve(raw.size());
    for (QChar ch : raw) {
        if (ch.isLetterOrNumber()) {
            out.append(ch);
        }
    }
    return out;
}

QString normalizeFingerprint(const QString& fp) {
    QString cleaned;
    cleaned.reserve(fp.size());
    for (const QChar c : fp.trimmed().toUpper()) {
        if ((c >= QLatin1Char('0') && c <= QLatin1Char('9')) ||
            (c >= QLatin1Char('A') && c <= QLatin1Char('F')) ||
            c == QLatin1Char(':')) {
            cleaned.append(c);
        }
    }
    return cleaned;
}

} // namespace

RendezvousClient::RendezvousClient(QObject* parent) : QObject(parent) {
    m_statusText = QStringLiteral("未启用中继服务");

    m_signalSocket = new QSslSocket(this);
    m_signalSocket->setSocketOption(QAbstractSocket::LowDelayOption, 1);
    m_signalSocket->setSocketOption(QAbstractSocket::KeepAliveOption, 1);
    connect(m_signalSocket, &QSslSocket::connected, this, &RendezvousClient::onSignalConnected);
    connect(m_signalSocket, &QSslSocket::encrypted, this, &RendezvousClient::onSignalEncrypted);
    connect(m_signalSocket, &QSslSocket::sslErrors, this, &RendezvousClient::onSignalSslErrors);
    connect(m_signalSocket, &QSslSocket::readyRead, this, &RendezvousClient::onSignalReadyRead);
    connect(m_signalSocket, &QSslSocket::disconnected, this, &RendezvousClient::onSignalDisconnected);
    connect(m_signalSocket, &QSslSocket::errorOccurred, this, &RendezvousClient::onSignalError);

    m_reconnectTimer = new QTimer(this);
    m_reconnectTimer->setInterval(5000);
    connect(m_reconnectTimer, &QTimer::timeout, this, &RendezvousClient::onReconnectTick);

    m_heartbeatTimer = new QTimer(this);
    m_heartbeatTimer->setInterval(15000);
    connect(m_heartbeatTimer, &QTimer::timeout, this, &RendezvousClient::onHeartbeatTick);

    m_loginTimeoutTimer = new QTimer(this);
    m_loginTimeoutTimer->setSingleShot(true);
    m_loginTimeoutTimer->setInterval(10000);
    connect(m_loginTimeoutTimer, &QTimer::timeout, this, [this]() {
        if (!m_hasPendingLogin) return;
        m_hasPendingLogin = false;
        m_pendingLoginUser.clear();
        m_pendingLoginPass.clear();
        emit accountLoginResult(false, {}, {}, {}, QStringLiteral("登录超时，请检查中继服务器连接状态"));
    });
}

RendezvousClient::~RendezvousClient() {
    blockSignals(true);
    stop();
}

void RendezvousClient::configure(const QString& serverHost,
                                 uint16_t signalPort,
                                 uint16_t stunPrimaryPort,
                                 uint16_t stunSecondaryPort,
                                 uint16_t relayPort,
                                 bool useTls,
                                 const QString& certFingerprint,
                                 const QString& accountToken) {
    m_serverHost = serverHost.trimmed();
    m_signalPort = signalPort;
    m_stunPrimaryPort = stunPrimaryPort;
    m_stunSecondaryPort = stunSecondaryPort;
    m_relayPort = relayPort;
    m_useTls = useTls;
    m_certFingerprint = normalizeFingerprint(certFingerprint);
    m_accountToken = accountToken.trimmed();
    m_peerTlsFingerprint.clear();
    m_resolvedServerIp = QHostAddress();
}

void RendezvousClient::setAccountToken(const QString& accountToken) {
    m_accountToken = accountToken.trimmed();
    if (m_accountToken.isEmpty()) {
        m_loggedInUsername.clear();
        m_loggedInDisplayName.clear();
    }
}

void RendezvousClient::loginAccount(const QString& username, const QString& password) {
    if (m_serverHost.isEmpty()) {
        emit accountLoginResult(false, {}, {}, {}, QStringLiteral("请先在设置中配置并启用中继服务器"));
        return;
    }
    const QString user = username.trimmed();
    if (user.isEmpty() || password.isEmpty()) {
        emit accountLoginResult(false, {}, {}, {}, QStringLiteral("请输入用户名和密码"));
        return;
    }

    m_hasPendingLogin = true;
    m_pendingLoginUser = user;
    m_pendingLoginPass = password;
    m_loginTimeoutTimer->start();

    const bool readyToSend = m_signalSocket
                             && m_signalSocket->state() == QAbstractSocket::ConnectedState
                             && (!m_useTls || m_signalSocket->isEncrypted());
    if (readyToSend) {
        sendPendingAccountLogin();
    } else {
        if (m_signalSocket->state() == QAbstractSocket::UnconnectedState) {
            connectSignalSocket();
        }
    }
}

void RendezvousClient::sendPendingAccountLogin() {
    if (!m_hasPendingLogin) return;
    QJsonObject req;
    req[QStringLiteral("type")] = QStringLiteral("account_login");
    req[QStringLiteral("username")] = m_pendingLoginUser;
    req[QStringLiteral("password")] = m_pendingLoginPass;
    sendSignalJson(req);
}

void RendezvousClient::logoutAccount() {
    const QString prevTok = m_accountToken;
    m_accountToken.clear();
    m_loggedInUsername.clear();
    m_loggedInDisplayName.clear();
    m_running = false;
    m_registered = false;
    m_reconnectTimer->stop();
    m_heartbeatTimer->stop();

    const bool readyToSend = m_signalSocket
                             && m_signalSocket->state() == QAbstractSocket::ConnectedState
                             && (!m_useTls || m_signalSocket->isEncrypted());
    if (readyToSend) {
        QJsonObject req;
        req[QStringLiteral("type")] = QStringLiteral("account_logout");
        if (!prevTok.isEmpty()) {
            req[QStringLiteral("account_token")] = prevTok;
        }
        sendSignalJson(req);
        m_signalSocket->disconnectFromHost();
    } else if (m_signalSocket && m_signalSocket->state() != QAbstractSocket::UnconnectedState) {
        m_signalSocket->abort();
    }

    m_statusText = QStringLiteral("已退出账号，请登录普通成员账号以连接中继服务");
    clearAccountPeers();
    emit accountStateChanged(false, {}, {});
    emit registrationChanged(false, m_statusText, m_natType);
}

QByteArray RendezvousClient::buildRelayHandshake(bool isClientRole, const QString& sessionToken) {
    QByteArray buf(40, '\0');
    buf[0] = 'N';
    buf[1] = 'Y';
    buf[2] = 'R';
    buf[3] = 'L';
    buf[4] = 1; // version
    buf[5] = isClientRole ? 1 : 0;
    const QByteArray tok = sessionToken.toLatin1();
    const qsizetype copyLen = std::min<qsizetype>(tok.size(), 32);
    std::memcpy(buf.data() + 8, tok.constData(), static_cast<size_t>(copyLen));
    return buf;
}

QString RendezvousClient::natTypeLabel() const {
    switch (m_natType) {
        case NatType::OpenOrCone: return QStringLiteral("Cone NAT (支持打洞)");
        case NatType::Symmetric:  return QStringLiteral("Symmetric NAT (中继)");
        case NatType::Unknown:
        default:                  return QStringLiteral("NAT 探测中");
    }
}

void RendezvousClient::connectSignalSocket() {
    if (!m_signalSocket || m_serverHost.isEmpty()) return;
    if (m_useTls) {
        QSslConfiguration sslCfg = QSslConfiguration::defaultConfiguration();
        sslCfg.setProtocol(QSsl::TlsV1_2OrLater);
        m_signalSocket->setSslConfiguration(sslCfg);
        m_signalSocket->connectToHostEncrypted(m_serverHost, m_signalPort);
    } else {
        m_signalSocket->connectToHost(m_serverHost, m_signalPort);
    }
}

void RendezvousClient::start() {
    stop();
    if (m_serverHost.isEmpty()) {
        m_statusText = QStringLiteral("未配置中继服务器");
        emit registrationChanged(false, m_statusText, m_natType);
        return;
    }

    if (m_accountToken.isEmpty()) {
        m_statusText = QStringLiteral("请登录普通成员账号以连接中继服务");
        emit registrationChanged(false, m_statusText, m_natType);
        return;
    }

    m_running = true;
    ensureWarmUdpSocket();
    m_statusText = QStringLiteral("正在%1连接服务 %2:%3 ...")
                       .arg(m_useTls ? QStringLiteral(" TLS ") : QStringLiteral(" "))
                       .arg(m_serverHost)
                       .arg(m_signalPort);
    emit registrationChanged(false, m_statusText, m_natType);

    connectSignalSocket();
    m_reconnectTimer->start();
}

void RendezvousClient::stop() {
    m_running = false;
    m_registered = false;
    m_reconnectTimer->stop();
    m_heartbeatTimer->stop();
    if (m_loginTimeoutTimer) m_loginTimeoutTimer->stop();
    m_hasPendingLogin = false;
    m_pendingLoginUser.clear();
    m_pendingLoginPass.clear();
    m_loggedInUsername.clear();
    m_loggedInDisplayName.clear();
    m_signalRecvBuf.clear();

    if (m_signalSocket && m_signalSocket->state() != QAbstractSocket::UnconnectedState) {
        m_signalSocket->abort();
    }
    for (auto* ch : m_pendingPunches) {
        if (ch) {
            ch->closeChannel();
            ch->deleteLater();
        }
    }
    m_pendingPunches.clear();

    if (m_warmUdp) {
        m_warmUdp->close();
        m_warmUdp->deleteLater();
        m_warmUdp = nullptr;
    }
    m_publicUdpAddr.clear();
    m_primaryMappedAddr.clear();
    m_secondaryMappedAddr.clear();
    m_peerTlsFingerprint.clear();
    m_natType = NatType::Unknown;
    m_statusText = QStringLiteral("未连接中继服务");
    clearAccountPeers();
    emit registrationChanged(false, m_statusText, m_natType);
}

bool RendezvousClient::isSameAccountPeer(const QString& deviceId) const {
    const QString norm = normalizeDigits(deviceId);
    if (norm.isEmpty()) return false;
    for (const auto& p : m_accountPeers) {
        if (p.deviceId == norm) {
            return true;
        }
    }
    return false;
}

void RendezvousClient::requestAccountPeers() {
    if (!m_registered) return;
    QJsonObject req;
    req[QStringLiteral("type")] = QStringLiteral("list_account_peers");
    sendSignalJson(req);
}

void RendezvousClient::updateAccountPeersFromJson(const QJsonArray& arr) {
    QVector<AccountPeerInfo> parsed;
    parsed.reserve(arr.size());
    for (const auto& val : arr) {
        if (!val.isObject()) continue;
        const QJsonObject item = val.toObject();
        AccountPeerInfo info;
        info.deviceId = item.value(QStringLiteral("device_id")).toString();
        info.hostName = item.value(QStringLiteral("host_name")).toString();
        info.hostEnabled = item.value(QStringLiteral("host_enabled")).toBool(false);
        info.natType = natTypeFromWire(item.value(QStringLiteral("nat_type")).toString());
        info.observedIp = item.value(QStringLiteral("observed_ip")).toString();
        info.tcpListenPort = static_cast<uint16_t>(item.value(QStringLiteral("tcp_listen_port")).toInt(0));
        info.connectedAtMs = static_cast<int64_t>(item.value(QStringLiteral("connected_at_ms")).toInteger(0));
        if (!info.deviceId.isEmpty()) {
            parsed.push_back(std::move(info));
        }
    }
    m_accountPeers = std::move(parsed);
    emit accountPeersUpdated(m_accountPeers);
}

void RendezvousClient::clearAccountPeers() {
    if (m_accountPeers.isEmpty()) return;
    m_accountPeers.clear();
    emit accountPeersUpdated(m_accountPeers);
}

void RendezvousClient::ensureWarmUdpSocket() {
    if (m_warmUdp && m_warmUdp->state() == QAbstractSocket::BoundState) {
        return;
    }
    if (m_warmUdp) {
        m_warmUdp->deleteLater();
    }
    m_warmUdp = new QUdpSocket(this);
    // Prefer dual-stack IPv6+IPv4 bind so a single warm UDP port punches both IPv6 & IPv4 candidates
    if (!m_warmUdp->bind(QHostAddress::Any, 0)) {
        m_warmUdp->bind(QHostAddress::AnyIPv4, 0);
    }
    connect(m_warmUdp, &QUdpSocket::readyRead, this, &RendezvousClient::onStunReadyRead);
    m_primaryMappedAddr.clear();
    m_secondaryMappedAddr.clear();
}

QUdpSocket* RendezvousClient::takeWarmUdpSocket() {
    ensureWarmUdpSocket();
    QUdpSocket* taken = m_warmUdp;
    m_warmUdp = nullptr;
    if (taken) {
        taken->disconnect(this);
        taken->setParent(nullptr);
    }
    ensureWarmUdpSocket();
    probeStun();
    return taken;
}

void RendezvousClient::probeStun() {
    if (!m_running || m_serverHost.isEmpty()) return;
    ensureWarmUdpSocket();

    if (m_resolvedServerIp.isNull()) {
        if (m_signalSocket && !m_signalSocket->peerAddress().isNull()) {
            bool ok = false;
            const quint32 ipv4 = m_signalSocket->peerAddress().toIPv4Address(&ok);
            m_resolvedServerIp = ok ? QHostAddress(ipv4) : m_signalSocket->peerAddress();
        } else {
            QHostAddress direct(m_serverHost);
            if (!direct.isNull()) {
                m_resolvedServerIp = direct;
            } else {
                const QHostInfo hi = QHostInfo::fromName(m_serverHost);
                for (const auto& a : hi.addresses()) {
                    if (a.protocol() == QAbstractSocket::IPv4Protocol ||
                        ReliableUdpChannel::isGlobalUnicastIpv6(a)) {
                        m_resolvedServerIp = a;
                        break;
                    }
                }
            }
        }
    }

    if (m_resolvedServerIp.isNull() || !m_warmUdp) return;

    auto sendProbe = [this](uint16_t port, uint64_t txId) {
        if (port == 0) return;
        QByteArray pkt(12, Qt::Uninitialized);
        pkt[0] = 'N';
        pkt[1] = 'Y';
        pkt[2] = 'S';
        pkt[3] = 'T';
        const uint64_t txBE = qToBigEndian(txId);
        std::memcpy(pkt.data() + 4, &txBE, 8);
        m_warmUdp->writeDatagram(pkt, m_resolvedServerIp, port);
    };

    m_stunTxPrimary = m_nextTxId++;
    sendProbe(m_stunPrimaryPort, m_stunTxPrimary);

    if (m_stunSecondaryPort > 0 && m_stunSecondaryPort != m_stunPrimaryPort) {
        m_stunTxSecondary = m_nextTxId++;
        sendProbe(m_stunSecondaryPort, m_stunTxSecondary);
    }
}

void RendezvousClient::onStunReadyRead() {
    if (!m_warmUdp) return;
    while (m_warmUdp->hasPendingDatagrams()) {
        QByteArray data;
        data.resize(static_cast<qsizetype>(m_warmUdp->pendingDatagramSize()));
        m_warmUdp->readDatagram(data.data(), data.size());
        if (data.size() < 6 || !data.startsWith("NYST")) continue;

        const QJsonDocument doc = QJsonDocument::fromJson(data.mid(4));
        if (!doc.isObject()) continue;
        const QJsonObject obj = doc.object();
        const uint64_t txId = static_cast<uint64_t>(obj.value(QStringLiteral("tx_id")).toInteger());
        const QString pubIp = obj.value(QStringLiteral("public_ip")).toString();
        const int pubPort = obj.value(QStringLiteral("public_port")).toInt();
        if (pubIp.isEmpty() || pubPort <= 0) continue;

        const QString mapped = ReliableUdpChannel::formatEndpoint(pubIp, static_cast<uint16_t>(pubPort));
        if (txId == m_stunTxPrimary) {
            m_primaryMappedAddr = mapped;
            m_publicUdpAddr = mapped;
        } else if (txId == m_stunTxSecondary) {
            m_secondaryMappedAddr = mapped;
        }

        const NatType prevNat = m_natType;
        if (!m_primaryMappedAddr.isEmpty() && !m_secondaryMappedAddr.isEmpty()) {
            m_natType = (m_primaryMappedAddr == m_secondaryMappedAddr) ? NatType::OpenOrCone : NatType::Symmetric;
        } else if (!m_primaryMappedAddr.isEmpty()) {
            m_natType = NatType::OpenOrCone;
        }

        if (m_registered && (m_natType != prevNat)) {
            m_statusText = QStringLiteral("已上线%1 · %2")
                               .arg(m_useTls ? QStringLiteral(" (TLS)") : QString{})
                               .arg(natTypeLabel());
            emit registrationChanged(true, m_statusText, m_natType);
            sendHeartbeatNow();
        }
    }
}

void RendezvousClient::sendSignalJson(const QJsonObject& obj) {
    if (!m_signalSocket || m_signalSocket->state() != QAbstractSocket::ConnectedState) {
        return;
    }
    if (m_useTls && !m_signalSocket->isEncrypted()) {
        return;
    }
    const QByteArray body = QJsonDocument(obj).toJson(QJsonDocument::Compact);
    QByteArray frame(4 + body.size(), Qt::Uninitialized);
    const uint32_t lenBE = qToBigEndian(static_cast<uint32_t>(body.size()));
    std::memcpy(frame.data(), &lenBE, 4);
    std::memcpy(frame.data() + 4, body.constData(), static_cast<size_t>(body.size()));
    m_signalSocket->write(frame);
}

void RendezvousClient::onSignalConnected() {
    if (m_useTls) {
        // Wait for TLS handshake completion (onSignalEncrypted) before transmitting signaling JSON
        return;
    }
    NYAN_LOG_INFO("Rendezvous", QStringLiteral("Connected to Nyan-Desk-Service %1:%2 (plaintext)")
                                    .arg(m_serverHost)
                                    .arg(m_signalPort));
    if (m_hasPendingLogin) {
        sendPendingAccountLogin();
    } else if (!m_accountToken.isEmpty()) {
        sendRegistration();
    }
}

void RendezvousClient::onSignalSslErrors(const QList<QSslError>& errors) {
    const QSslCertificate cert = m_signalSocket->peerCertificate();
    const QString peerFp = cert.isNull() ? QString{} : crypto::formatSha256Fingerprint(cert.toDer());
    m_peerTlsFingerprint = peerFp;

    if (!m_certFingerprint.isEmpty()) {
        if (!peerFp.isEmpty() && peerFp.compare(m_certFingerprint, Qt::CaseInsensitive) == 0) {
            NYAN_LOG_INFO("Rendezvous", QStringLiteral("TLS peer certificate matched pinned SHA-256 fingerprint"));
            m_signalSocket->ignoreSslErrors(errors);
            return;
        }
        NYAN_LOG_ERROR("Rendezvous", QStringLiteral("TLS certificate fingerprint mismatch! expected=%1 got=%2")
                                         .arg(m_certFingerprint, peerFp));
        m_statusText = QStringLiteral("TLS 证书指纹不匹配（已拒绝连接）");
        m_signalSocket->abort();
        emit registrationChanged(false, m_statusText, m_natType);
        return;
    }

    // No explicit pin configured: allow self-signed / IP-address private certs while logging fingerprint
    bool onlySelfSignedOrHost = !errors.isEmpty();
    for (const QSslError& e : errors) {
        switch (e.error()) {
            case QSslError::SelfSignedCertificate:
            case QSslError::SelfSignedCertificateInChain:
            case QSslError::CertificateUntrusted:
            case QSslError::UnableToGetLocalIssuerCertificate:
            case QSslError::UnableToVerifyFirstCertificate:
            case QSslError::HostNameMismatch:
                break;
            default:
                onlySelfSignedOrHost = false;
                break;
        }
    }
    if (onlySelfSignedOrHost) {
        NYAN_LOG_WARN("Rendezvous", QStringLiteral("Accepting unpinned self-signed TLS signaling cert (SHA-256=%1)").arg(peerFp));
        m_signalSocket->ignoreSslErrors(errors);
    }
}

void RendezvousClient::onSignalEncrypted() {
    const QSslCertificate cert = m_signalSocket->peerCertificate();
    const QString peerFp = cert.isNull() ? QString{} : crypto::formatSha256Fingerprint(cert.toDer());
    m_peerTlsFingerprint = peerFp;

    // Enforce strict pin even if the cert was signed by a system CA
    if (!m_certFingerprint.isEmpty() && peerFp.compare(m_certFingerprint, Qt::CaseInsensitive) != 0) {
        NYAN_LOG_ERROR("Rendezvous", QStringLiteral("TLS pinned fingerprint mismatch after handshake! expected=%1 got=%2")
                                         .arg(m_certFingerprint, peerFp));
        m_statusText = QStringLiteral("TLS 证书指纹校验失败");
        m_signalSocket->abort();
        emit registrationChanged(false, m_statusText, m_natType);
        return;
    }

    NYAN_LOG_INFO("Rendezvous", QStringLiteral("Connected to Nyan-Desk-Service %1:%2 (TLS encrypted, SHA-256=%3)")
                                    .arg(m_serverHost)
                                    .arg(m_signalPort)
                                    .arg(peerFp.left(23)));
    if (m_hasPendingLogin) {
        sendPendingAccountLogin();
    } else if (!m_accountToken.isEmpty()) {
        sendRegistration();
    }
}

void RendezvousClient::sendRegistration() {
    m_signalRecvBuf.clear();
    probeStun();

    auto& cfg = AppSettings::instance();
    QJsonArray ips;
    for (const QString& ip : LanDiscovery::localIpAddresses()) {
        ips.append(ip);
    }

    QJsonObject reg;
    reg[QStringLiteral("type")] = QStringLiteral("register");
    reg[QStringLiteral("device_id")] = m_deviceIdOverride.isEmpty() ? cfg.deviceId() : m_deviceIdOverride;
    reg[QStringLiteral("host_name")] = cfg.hostName();
    reg[QStringLiteral("host_enabled")] = cfg.hostEnabled();
    reg[QStringLiteral("tcp_listen_port")] = static_cast<int>(cfg.listenPort());
    reg[QStringLiteral("local_ips")] = ips;
    reg[QStringLiteral("udp_local_port")] = static_cast<int>(m_warmUdp ? m_warmUdp->localPort() : 0);
    if (!m_publicUdpAddr.isEmpty()) {
        reg[QStringLiteral("public_udp_addr")] = m_publicUdpAddr;
    }
    reg[QStringLiteral("nat_type")] = natTypeToWire(m_natType);
    if (!m_accountToken.isEmpty()) {
        reg[QStringLiteral("account_token")] = m_accountToken;
    }
    sendSignalJson(reg);
}

void RendezvousClient::onSignalReadyRead() {
    m_signalRecvBuf.append(m_signalSocket->readAll());
    while (m_signalRecvBuf.size() >= 4) {
        uint32_t lenBE = 0;
        std::memcpy(&lenBE, m_signalRecvBuf.constData(), 4);
        const uint32_t len = qFromBigEndian(lenBE);
        if (len == 0 || len > 512 * 1024) {
            m_signalSocket->abort();
            return;
        }
        if (m_signalRecvBuf.size() < static_cast<qsizetype>(4 + len)) {
            break;
        }
        const QByteArray body = m_signalRecvBuf.mid(4, static_cast<qsizetype>(len));
        m_signalRecvBuf.remove(0, static_cast<qsizetype>(4 + len));

        const QJsonDocument doc = QJsonDocument::fromJson(body);
        if (doc.isObject()) {
            handleServerSignal(doc.object());
        }
    }
}

void RendezvousClient::handleServerSignal(const QJsonObject& obj) {
    const QString type = obj.value(QStringLiteral("type")).toString();

    if (type == QStringLiteral("account_login_ack")) {
        if (m_loginTimeoutTimer) m_loginTimeoutTimer->stop();
        m_hasPendingLogin = false;
        m_pendingLoginUser.clear();
        m_pendingLoginPass.clear();

        const bool ok = obj.value(QStringLiteral("ok")).toBool(false);
        if (ok) {
            const QString tok = obj.value(QStringLiteral("session_token")).toString();
            const QString uname = obj.value(QStringLiteral("username")).toString();
            const QString dname = obj.value(QStringLiteral("display_name")).toString(uname);
            m_accountToken = tok;
            m_loggedInUsername = uname;
            m_loggedInDisplayName = dname;
            m_running = true;
            ensureWarmUdpSocket();
            m_reconnectTimer->start();
            emit accountLoginResult(true, uname, dname, tok, QStringLiteral("普通成员账号登录成功"));
            emit accountStateChanged(true, uname, dname);
            sendRegistration();
        } else {
            const QString err = obj.value(QStringLiteral("error")).toString(QStringLiteral("账号登录失败"));
            emit accountLoginResult(false, {}, {}, {}, err);
            if (m_accountToken.isEmpty() && m_signalSocket && m_signalSocket->state() != QAbstractSocket::UnconnectedState) {
                m_signalSocket->disconnectFromHost();
            }
        }
        return;
    }

    if (type == QStringLiteral("account_logout_ack")) {
        return;
    }

    if (type == QStringLiteral("register_ack")) {
        const bool ok = obj.value(QStringLiteral("ok")).toBool(false);
        const bool accountInvalid = obj.value(QStringLiteral("account_invalid")).toBool(false);

        if (ok) {
            m_registered = true;
            m_observedIp = obj.value(QStringLiteral("observed_ip")).toString();
            const int rPort = obj.value(QStringLiteral("relay_port")).toInt();
            const int s1Port = obj.value(QStringLiteral("stun_primary_port")).toInt();
            const int s2Port = obj.value(QStringLiteral("stun_secondary_port")).toInt();
            if (rPort > 0) m_relayPort = static_cast<uint16_t>(rPort);
            if (s1Port > 0) m_stunPrimaryPort = static_cast<uint16_t>(s1Port);
            if (s2Port > 0) m_stunSecondaryPort = static_cast<uint16_t>(s2Port);

            const QString accUser = obj.value(QStringLiteral("account_username")).toString();
            const QString accDisplay = obj.value(QStringLiteral("account_display_name")).toString(accUser);
            m_loggedInUsername = accUser;
            m_loggedInDisplayName = accDisplay;
            emit accountStateChanged(!accUser.isEmpty(), accUser, accDisplay);

            updateAccountPeersFromJson(obj.value(QStringLiteral("account_peers")).toArray());

            probeStun();
            m_heartbeatTimer->start();
            const QString userTag = accUser.isEmpty() ? QString{} : QStringLiteral(" · @%1").arg(accUser);
            m_statusText = QStringLiteral("已上线%1%2 · %3")
                               .arg(m_useTls ? QStringLiteral(" (TLS)") : QString{})
                               .arg(userTag)
                               .arg(natTypeLabel());
            emit registrationChanged(true, m_statusText, m_natType);
            QTimer::singleShot(450, this, &RendezvousClient::sendHeartbeatNow);
        } else {
            m_registered = false;
            m_statusText = obj.value(QStringLiteral("error")).toString(QStringLiteral("服务注册失败"));
            if (accountInvalid) {
                m_running = false;
                m_reconnectTimer->stop();
                m_heartbeatTimer->stop();
                m_accountToken.clear();
                m_loggedInUsername.clear();
                m_loggedInDisplayName.clear();
                clearAccountPeers();
                if (m_signalSocket && m_signalSocket->state() != QAbstractSocket::UnconnectedState) {
                    m_signalSocket->disconnectFromHost();
                }
                emit accountSessionInvalidated(m_statusText);
                emit accountStateChanged(false, {}, {});
            } else {
                emit accountStateChanged(!m_loggedInUsername.isEmpty(), m_loggedInUsername, m_loggedInDisplayName);
            }
            emit registrationChanged(false, m_statusText, m_natType);
        }
        return;
    }

    if (type == QStringLiteral("account_peers_updated")) {
        updateAccountPeersFromJson(obj.value(QStringLiteral("peers")).toArray());
        return;
    }

    if (type == QStringLiteral("connect_error")) {
        const QString target = obj.value(QStringLiteral("target_device_id")).toString();
        const QString err = obj.value(QStringLiteral("error")).toString(QStringLiteral("连接目标设备失败"));
        emit connectFailed(target, err);
        return;
    }

    if (type == QStringLiteral("punch_coordinate")) {
        const QString token = obj.value(QStringLiteral("session_token")).toString();
        const bool isHost = (obj.value(QStringLiteral("role")).toString() == QStringLiteral("host"));
        const QString peerPub = obj.value(QStringLiteral("peer_public_udp_addr")).toString();
        const int timeoutMs = obj.value(QStringLiteral("punch_timeout_ms")).toInt(2800);
        const int rPort = obj.value(QStringLiteral("relay_port")).toInt();
        const bool sameAccount = obj.value(QStringLiteral("same_account")).toBool(false);
        const QString authTok = sameAccount ? obj.value(QStringLiteral("account_auth_token")).toString() : QString{};
        if (rPort > 0) m_relayPort = static_cast<uint16_t>(rPort);

        QStringList localUdps;
        for (const auto& v : obj.value(QStringLiteral("peer_local_udp_addrs")).toArray()) {
            localUdps.push_back(v.toString());
        }

        if (!isHost) {
            emit outgoingStatusUpdate(sameAccount
                                          ? QStringLiteral("同账号免密直连：正在尝试 IPv6/IPv4 P2P UDP 打洞...")
                                          : QStringLiteral("正在尝试 IPv6/IPv4 P2P UDP NAT 打洞直连..."));
        }
        startPunchSession(token, isHost, peerPub, localUdps, timeoutMs, authTok);
        return;
    }

    if (type == QStringLiteral("relay_ready")) {
        const QString token = obj.value(QStringLiteral("session_token")).toString();
        const bool isHost = (obj.value(QStringLiteral("role")).toString() == QStringLiteral("host"));
        const uint16_t rPort = static_cast<uint16_t>(obj.value(QStringLiteral("relay_port")).toInt(m_relayPort));
        const QString reason = obj.value(QStringLiteral("reason")).toString();
        const bool sameAccount = obj.value(QStringLiteral("same_account")).toBool(false);
        const QString authTok = sameAccount ? obj.value(QStringLiteral("account_auth_token")).toString() : QString{};

        if (auto* ch = m_pendingPunches.take(token)) {
            ch->disconnect(this);
            ch->closeChannel();
            ch->deleteLater();
        }

        if (!isHost) {
            emit outgoingStatusUpdate(sameAccount
                                          ? QStringLiteral("同账号免密直连：正在建立加密中继通道 (%1)...").arg(reason)
                                          : QStringLiteral("正在建立加密中继转发通道 (%1)...").arg(reason));
        }
        startRelayPairing(token, isHost, rPort, reason, authTok);
    }
}

void RendezvousClient::startPunchSession(const QString& sessionToken,
                                         bool isHostRole,
                                         const QString& peerPublicUdp,
                                         const QStringList& peerLocalUdps,
                                         int timeoutMs,
                                         const QString& sameAccountAuthToken) {
    QStringList allAddrs;
    for (const QString& a : peerLocalUdps) {
        if (!a.isEmpty()) allAddrs.push_back(a);
    }
    if (!peerPublicUdp.isEmpty()) allAddrs.push_back(peerPublicUdp);
    // parseEndpoints automatically sorts Global IPv6 candidates FIRST!
    const auto candidates = ReliableUdpChannel::parseEndpoints(allAddrs);

    QUdpSocket* sock = takeWarmUdpSocket();
    auto* channel = new ReliableUdpChannel(sock, this);
    m_pendingPunches.insert(sessionToken, channel);

    connect(channel, &ReliableUdpChannel::punchSucceeded, this, [this, sessionToken, isHostRole, channel, sameAccountAuthToken](const QString&, uint16_t) {
        m_pendingPunches.remove(sessionToken);
        channel->disconnect(this);
        channel->setParent(nullptr);

        if (!isHostRole) {
            QJsonObject res;
            res[QStringLiteral("type")] = QStringLiteral("punch_result");
            res[QStringLiteral("session_token")] = sessionToken;
            res[QStringLiteral("succeeded")] = true;
            sendSignalJson(res);
            emit outgoingP2pConnected(sessionToken, channel, sameAccountAuthToken);
        } else {
            emit incomingHostP2pChannel(channel, sameAccountAuthToken);
        }
    });

    connect(channel, &ReliableUdpChannel::punchFailed, this, [this, sessionToken, isHostRole, channel](const QString&) {
        m_pendingPunches.remove(sessionToken);
        channel->closeChannel();
        channel->deleteLater();

        if (!isHostRole) {
            NYAN_LOG_INFO("Rendezvous", QStringLiteral("P2P punch failed for %1; requesting TCP Relay fallback").arg(sessionToken));
            emit outgoingStatusUpdate(QStringLiteral("NAT 打洞未成功，正在自动切换至中继转发..."));
            QJsonObject fb;
            fb[QStringLiteral("type")] = QStringLiteral("fallback_to_relay");
            fb[QStringLiteral("session_token")] = sessionToken;
            sendSignalJson(fb);
        }
    });

    channel->startPunching(sessionToken, candidates, timeoutMs);
}

void RendezvousClient::startRelayPairing(const QString& sessionToken,
                                         bool isHostRole,
                                         uint16_t relayPort,
                                         const QString& reason,
                                         const QString& sameAccountAuthToken) {
    auto* sock = new QTcpSocket(this);
    sock->setSocketOption(QAbstractSocket::LowDelayOption, 1);
    sock->setSocketOption(QAbstractSocket::KeepAliveOption, 1);

    auto handshakeDone = std::make_shared<bool>(false);

    connect(sock, &QTcpSocket::connected, this, [sock, isHostRole, sessionToken]() {
        const QByteArray hs = buildRelayHandshake(!isHostRole, sessionToken);
        sock->write(hs);
    });

    connect(sock, &QTcpSocket::readyRead, this, [this, sock, handshakeDone, isHostRole, sessionToken, reason, sameAccountAuthToken]() {
        if (*handshakeDone) return;
        if (sock->bytesAvailable() < 4) return;
        const QByteArray ack = sock->read(4);
        *handshakeDone = true;

        if (ack.size() == 4 && ack[0] == 'O' && ack[1] == 'K') {
            sock->disconnect(this);
            sock->setParent(nullptr);
            NYAN_LOG_INFO("Rendezvous", QStringLiteral("Relay pairing OK (role=%1, token=%2)")
                                            .arg(isHostRole ? QStringLiteral("host") : QStringLiteral("client"), sessionToken));
            if (isHostRole) {
                emit incomingHostRelaySocket(sock, sameAccountAuthToken);
            } else {
                emit outgoingRelayConnected(sessionToken, sock, reason, sameAccountAuthToken);
            }
        } else {
            NYAN_LOG_WARN("Rendezvous", QStringLiteral("Relay server rejected pairing (token=%1)").arg(sessionToken));
            sock->abort();
            sock->deleteLater();
            if (!isHostRole) {
                emit connectFailed(sessionToken, QStringLiteral("中继转发配对失败或会话已过期"));
            }
        }
    });

    connect(sock, &QTcpSocket::errorOccurred, this, [this, sock, handshakeDone, isHostRole, sessionToken](QAbstractSocket::SocketError) {
        if (*handshakeDone) return;
        *handshakeDone = true;
        const QString err = sock->errorString();
        sock->deleteLater();
        if (!isHostRole) {
            emit connectFailed(sessionToken, QStringLiteral("连接中继端口失败: %1").arg(err));
        }
    });

    sock->connectToHost(m_serverHost, relayPort);
}

void RendezvousClient::requestConnect(const QString& targetDeviceId, bool preferP2p) {
    if (!m_registered) {
        emit connectFailed(targetDeviceId, QStringLiteral("尚未连接到中继/打洞服务器，请先在设置中配置并启用 Nyan-Desk-Service"));
        return;
    }

    ensureWarmUdpSocket();
    probeStun();

    auto& cfg = AppSettings::instance();
    QJsonArray ips;
    for (const QString& ip : LanDiscovery::localIpAddresses()) {
        ips.append(ip);
    }

    QJsonObject req;
    req[QStringLiteral("type")] = QStringLiteral("connect_request");
    req[QStringLiteral("target_device_id")] = targetDeviceId;
    req[QStringLiteral("client_name")] = cfg.hostName();
    req[QStringLiteral("local_ips")] = ips;
    req[QStringLiteral("udp_local_port")] = static_cast<int>(m_warmUdp ? m_warmUdp->localPort() : 0);
    if (!m_publicUdpAddr.isEmpty()) {
        req[QStringLiteral("public_udp_addr")] = m_publicUdpAddr;
    }
    req[QStringLiteral("nat_type")] = natTypeToWire(m_natType);
    req[QStringLiteral("prefer_p2p")] = preferP2p;

    emit outgoingStatusUpdate(QStringLiteral("正在向服务器查询设备 %1 ...").arg(targetDeviceId));
    sendSignalJson(req);
}

void RendezvousClient::sendHeartbeatNow() {
    if (!m_registered) return;
    auto& cfg = AppSettings::instance();
    QJsonObject hb;
    hb[QStringLiteral("type")] = QStringLiteral("heartbeat");
    hb[QStringLiteral("host_enabled")] = cfg.hostEnabled();
    hb[QStringLiteral("udp_local_port")] = static_cast<int>(m_warmUdp ? m_warmUdp->localPort() : 0);
    if (!m_publicUdpAddr.isEmpty()) {
        hb[QStringLiteral("public_udp_addr")] = m_publicUdpAddr;
    }
    hb[QStringLiteral("nat_type")] = natTypeToWire(m_natType);
    sendSignalJson(hb);
}

void RendezvousClient::onHeartbeatTick() {
    probeStun();
    sendHeartbeatNow();
}

void RendezvousClient::onSignalDisconnected() {
    m_heartbeatTimer->stop();
    const bool wasReg = m_registered;
    m_registered = false;
    clearAccountPeers();
    if (m_running) {
        m_statusText = QStringLiteral("中继服务已断开，正在重连...");
        if (wasReg) {
            emit registrationChanged(false, m_statusText, m_natType);
        }
    }
}

void RendezvousClient::onSignalError(QAbstractSocket::SocketError) {
    if (m_hasPendingLogin) {
        if (m_loginTimeoutTimer) m_loginTimeoutTimer->stop();
        m_hasPendingLogin = false;
        m_pendingLoginUser.clear();
        m_pendingLoginPass.clear();
        emit accountLoginResult(false, {}, {}, {}, QStringLiteral("无法连接中继服务器: %1").arg(m_signalSocket->errorString()));
    }
    if (!m_running) return;
    m_registered = false;
    m_statusText = QStringLiteral("服务离线: %1").arg(m_signalSocket->errorString());
    emit registrationChanged(false, m_statusText, m_natType);
}

void RendezvousClient::onReconnectTick() {
    if (!m_running || m_serverHost.isEmpty() || m_accountToken.isEmpty()) return;
    if (m_signalSocket->state() == QAbstractSocket::UnconnectedState) {
        connectSignalSocket();
    }
}

} // namespace nyandesk
