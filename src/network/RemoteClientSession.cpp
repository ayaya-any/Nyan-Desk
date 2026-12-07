#include "network/RemoteClientSession.h"
#include "core/AppSettings.h"
#include "core/Logger.h"

#include <QClipboard>
#include <QDateTime>
#include <QGuiApplication>
#include <QTcpSocket>
#include <algorithm>

namespace nyandesk {

RemoteClientSession::RemoteClientSession(QObject* parent) : QObject(parent) {
    m_pingTimer = new QTimer(this);
    m_pingTimer->setInterval(2000);
    connect(m_pingTimer, &QTimer::timeout, this, &RemoteClientSession::onPingTimer);

    m_statsTimer = new QTimer(this);
    m_statsTimer->setInterval(1000);
    connect(m_statsTimer, &QTimer::timeout, this, &RemoteClientSession::onStatsTimer);

    if (auto* clip = QGuiApplication::clipboard()) {
        connect(clip, &QClipboard::dataChanged, this, &RemoteClientSession::onLocalClipboardChanged);
    }
}

RemoteClientSession::~RemoteClientSession() {
    disconnectFromHost();
}

void RemoteClientSession::attachConnection(SecureConnection* conn) {
    m_conn = conn;
    m_fileTransfer = new FileTransferManager(
        [this](MsgType type, const QByteArray& payload) -> bool {
            return m_conn && m_conn->sendMessage(type, payload);
        },
        this);
    m_fileTransfer->setAllowIncomingOps(true);

    connect(m_conn, &SecureConnection::connected, this, [this]() {
        emit statusTextChanged(QStringLiteral("已建立 %1 通道，正在进行 ECDH/ECDSA-P256 安全握手...").arg(m_conn->transportLabel()));
    });
    connect(m_conn, &SecureConnection::messageReceived, this, &RemoteClientSession::onMessageReceived);
    connect(m_conn, &SecureConnection::disconnected, this, &RemoteClientSession::onDisconnected);
    connect(m_conn, &SecureConnection::errorOccurred, this, &RemoteClientSession::onSocketError);
}

void RemoteClientSession::detachRendezvousSignals() {
    m_waitingRendezvous = false;
    if (m_rendezvous) {
        disconnect(m_rendezvous, nullptr, this, nullptr);
        m_rendezvous.clear();
    }
}

void RemoteClientSession::connectToHost(const QString& host,
                                        uint16_t port,
                                        const QString& password,
                                        const SessionConfigMsg& initialConfig) {
    disconnectFromHost();
    m_manualDisconnect = false;
    m_authenticated = false;
    m_sameAccountAuthToken.clear();
    m_remoteIdentityFingerprint.clear();
    m_host = host.trimmed();
    m_port = port;
    m_password = password;
    m_config = initialConfig;

    auto* socket = new QTcpSocket();
    attachConnection(new SecureConnection(socket, TransportKind::DirectTcp, this));

    emit statusTextChanged(QStringLiteral("正在直连 %1 ...").arg(ReliableUdpChannel::formatEndpoint(m_host, m_port)));
    socket->connectToHost(m_host, m_port);
}

void RemoteClientSession::connectViaRendezvous(RendezvousClient* rendezvous,
                                               const QString& targetDeviceId,
                                               const QString& password,
                                               const SessionConfigMsg& initialConfig,
                                               bool preferP2p) {
    disconnectFromHost();
    m_manualDisconnect = false;
    m_authenticated = false;
    m_sameAccountAuthToken.clear();
    m_remoteIdentityFingerprint.clear();
    m_host = targetDeviceId.trimmed();
    m_port = 0;
    m_password = password;
    m_config = initialConfig;

    if (!rendezvous || !rendezvous->isRegistered()) {
        QTimer::singleShot(0, this, [this]() {
            emit authFailed(QStringLiteral("中继/打洞服务未在线，请先在设置中配置并启用 Nyan-Desk-Service"));
        });
        return;
    }

    m_rendezvous = rendezvous;
    m_waitingRendezvous = true;

    connect(rendezvous, &RendezvousClient::outgoingStatusUpdate, this, [this](const QString& txt) {
        if (m_waitingRendezvous) {
            emit statusTextChanged(txt);
        }
    });

    connect(rendezvous, &RendezvousClient::connectFailed, this, [this](const QString&, const QString& err) {
        if (!m_waitingRendezvous) return;
        detachRendezvousSignals();
        emit authFailed(err);
    });

    connect(rendezvous, &RendezvousClient::outgoingP2pConnected, this, [this](const QString&, ReliableUdpChannel* ch, const QString& sameAccountAuthToken) {
        if (!m_waitingRendezvous) {
            ch->closeChannel();
            ch->deleteLater();
            return;
        }
        detachRendezvousSignals();
        m_sameAccountAuthToken = sameAccountAuthToken;
        attachConnection(new SecureConnection(ch, this));
        emit statusTextChanged(sameAccountAuthToken.isEmpty()
                                   ? QStringLiteral("P2P UDP 打洞成功！正在校验主机身份与安全握手...")
                                   : QStringLiteral("P2P UDP 打洞成功！正在进行同账号免密安全握手..."));
    });

    connect(rendezvous, &RendezvousClient::outgoingRelayConnected, this, [this](const QString&, QTcpSocket* sock, const QString&, const QString& sameAccountAuthToken) {
        if (!m_waitingRendezvous) {
            sock->abort();
            sock->deleteLater();
            return;
        }
        detachRendezvousSignals();
        m_sameAccountAuthToken = sameAccountAuthToken;
        attachConnection(new SecureConnection(sock, TransportKind::RelayTcp, this));
        emit statusTextChanged(sameAccountAuthToken.isEmpty()
                                   ? QStringLiteral("已接入加密中继通道，正在校验主机身份与安全握手...")
                                   : QStringLiteral("已接入加密中继通道，正在进行同账号免密安全握手..."));
    });

    emit statusTextChanged(QStringLiteral("正在通过中继服务查找设备 %1 ...").arg(m_host));
    rendezvous->requestConnect(m_host, preferP2p);
}

void RemoteClientSession::disconnectFromHost() {
    m_manualDisconnect = true;
    detachRendezvousSignals();
    m_pingTimer->stop();
    m_statsTimer->stop();

    if (m_audioPlayer) {
        m_audioPlayer->stop();
        m_audioPlayer.reset();
    }
    m_opusDecoder.reset();
    m_decoder.reset();

    if (m_conn) {
        if (m_authenticated && m_conn->isOpen()) {
            m_conn->sendMessage(MsgType::Disconnect, {});
        }
        m_conn->disconnect(this);
        m_conn->closeConnection();
        m_conn->deleteLater();
        m_conn = nullptr;
    }
    if (m_fileTransfer) {
        m_fileTransfer->deleteLater();
        m_fileTransfer = nullptr;
    }
    m_sameAccountAuthToken.clear();
    m_authenticated = false;
}

void RemoteClientSession::handleServerHello(const QByteArray& payload) {
    ServerHelloMsg srv;
    if (!deserializeServerHello(payload, srv)) {
        emit authFailed(QStringLiteral("服务端握手消息损坏"));
        disconnectFromHost();
        return;
    }
    if (srv.protocolVersion != kProtocolVersion) {
        emit authFailed(QStringLiteral("远端协议版本不匹配 (本地 NyanWire v%1, 远端 v%2)")
                            .arg(kProtocolVersion)
                            .arg(srv.protocolVersion));
        disconnectFromHost();
        return;
    }

    // 1. Verify Host long-term ECDSA-P256 identity signature over ephemeral ECDH pubkey + nonce + deviceId
    if (srv.identityPubKey.size() != 64 || srv.identitySignature.size() != 64) {
        emit authFailed(QStringLiteral("远端未提供有效的 ECDSA-P256 主机身份签名"));
        disconnectFromHost();
        return;
    }
    const QByteArray challengeHash = crypto::buildIdentityChallengeHash(
        srv.serverEcdhPubKey, srv.serverNonce, srv.deviceId);
    if (!crypto::verifyEcdsaP256Signature(srv.identityPubKey, challengeHash, srv.identitySignature)) {
        NYAN_LOG_ERROR("Client", QStringLiteral("Host ECDSA-P256 identity signature verification FAILED for %1").arg(srv.deviceId));
        emit authFailed(QStringLiteral("远端主机身份签名校验失败，疑似中间人攻击 (MITM)！"));
        disconnectFromHost();
        return;
    }

    // 2. Enforce TOFU (Trust On First Use) fingerprint pinning per remote deviceId
    const QString fp = crypto::formatSha256Fingerprint(srv.identityPubKey);
    const QString trustKey = srv.deviceId.isEmpty() ? m_host : srv.deviceId;
    const QString trustedFp = AppSettings::instance().trustedHostFingerprint(trustKey);
    if (!trustedFp.isEmpty() && trustedFp != fp) {
        NYAN_LOG_ERROR("Client", QStringLiteral("TOFU fingerprint mismatch for %1! expected=%2 got=%3")
                                     .arg(trustKey, trustedFp, fp));
        emit authFailed(QStringLiteral("警告：主机 %1 的长期身份指纹已变更，疑似中间人攻击！\n已信任: %2\n当前: %3\n（若目标主机已重装，请在设置中清除受信任主机指纹后重试）")
                            .arg(trustKey, trustedFp.left(23), fp.left(23)));
        disconnectFromHost();
        return;
    }
    if (trustedFp.isEmpty()) {
        AppSettings::instance().trustHostFingerprint(trustKey, fp);
        NYAN_LOG_INFO("Client", QStringLiteral("TOFU pinned host %1 fingerprint %2").arg(trustKey, fp.left(23)));
    }
    m_remoteIdentityFingerprint = fp;
    m_remoteHostName = srv.hostName;
    m_remoteDeviceId = srv.deviceId;

    if (!m_ecdh.generate()) {
        emit authFailed(QStringLiteral("本地 ECDH 密钥初始化失败"));
        disconnectFromHost();
        return;
    }

    const QByteArray sharedSecret = m_ecdh.deriveSharedSecret(srv.serverEcdhPubKey);
    const QByteArray clientNonce = crypto::randomBytes(32);
    if (sharedSecret.size() != 32 || clientNonce.size() != 32) {
        emit authFailed(QStringLiteral("ECDH 密钥协商失败"));
        disconnectFromHost();
        return;
    }

    m_pendingKeys = crypto::deriveSessionKeys(sharedSecret, srv.serverNonce, clientNonce);

    ClientHelloMsg cli;
    cli.protocolVersion = kProtocolVersion;
    cli.clientName = AppSettings::instance().hostName();
    cli.deviceId = AppSettings::instance().deviceId();
    cli.clientEcdhPubKey = m_ecdh.publicKey();
    cli.clientNonce = clientNonce;

    // Same-account passwordless direct proof (server-attested per-session secret)
    if (!m_sameAccountAuthToken.isEmpty()) {
        const QByteArray tokDigest = crypto::hashSameAccountToken(m_sameAccountAuthToken);
        cli.sameAccountProof = crypto::computeAuthProof(m_pendingKeys.authKey, tokDigest, srv.serverNonce, clientNonce);
    }

    // PBKDF2-HMAC-SHA256 (10,000 iterations) proofs when password is provided (or when not using same-account trust)
    if (!m_password.isEmpty() || m_sameAccountAuthToken.isEmpty()) {
        const QByteArray tempDigest = crypto::hashTempPassword(m_password, srv.deviceId);
        cli.tempPasswordProof = crypto::computeAuthProof(m_pendingKeys.authKey, tempDigest, srv.serverNonce, clientNonce);

        if (srv.hasUnattendedPassword && !srv.unattendedSalt.isEmpty()) {
            const QByteArray unattDigest = crypto::hashPassword(m_password, srv.unattendedSalt);
            cli.unattendedProof = crypto::computeAuthProof(m_pendingKeys.authKey, unattDigest, srv.serverNonce, clientNonce);
        }
    }

    emit statusTextChanged(m_sameAccountAuthToken.isEmpty()
                               ? QStringLiteral("主机身份已验证 (TOFU)，正在校验访问凭据...")
                               : QStringLiteral("主机身份已验证 (TOFU)，正在完成同账号免密直连..."));
    m_conn->sendMessage(MsgType::ClientHello, serializeClientHello(cli));
}

void RemoteClientSession::handleAuthResult(const QByteArray& payload) {
    AuthResultMsg res;
    if (!deserializeAuthResult(payload, res)) {
        emit authFailed(QStringLiteral("鉴权响应解析失败"));
        disconnectFromHost();
        return;
    }
    if (!res.accepted) {
        const QString err = res.errorMessage.isEmpty() ? QStringLiteral("鉴权被拒绝") : res.errorMessage;
        emit authFailed(err);
        disconnectFromHost();
        return;
    }

    if (!m_conn->enableEncryption(m_pendingKeys.c2sKey, m_pendingKeys.c2sSalt, m_pendingKeys.s2cKey, m_pendingKeys.s2cSalt)) {
        emit authFailed(QStringLiteral("无法启用 AES-256-GCM 会话加密"));
        disconnectFromHost();
        return;
    }

    m_authenticated = true;
    m_permissions = res.permissions;
    m_monitors = res.monitors;
    m_activeMonitor = res.activeMonitor;
    m_lastRxBytes = m_conn->totalBytesReceived();

    if (m_config.audioEnabled && m_permissions.allowAudio) {
        m_audioPlayer = std::make_unique<WasapiPlayer>();
        m_audioPlayer->start();
    }

    // Send initial session configuration immediately over encrypted channel
    m_conn->sendMessage(MsgType::SessionConfig, serializeSessionConfig(m_config));
    m_pingTimer->start();
    m_statsTimer->start();
    onPingTimer();

    emit connectedAndAuthenticated(m_remoteHostName, m_monitors);
}

void RemoteClientSession::handleVideoFrame(const QByteArray& payload) {
    VideoFrameMsg vf;
    if (!deserializeVideoFrame(payload, vf)) {
        return;
    }

    if (!m_decoder || m_decoder->codecType() != vf.codec) {
        m_decoder = createVideoDecoder(vf.codec);
    }

    QImage img;
    if (m_decoder->decode(vf, img) && !img.isNull()) {
        ++m_framesThisSecond;
        m_lastVideoW = img.width();
        m_lastVideoH = img.height();
        m_lastCodecName = (vf.codec == VideoCodecType::H264) ? QStringLiteral("H.264") : QStringLiteral("Tile-Delta");
        emit frameReady(img);
    }
}

void RemoteClientSession::handleAudioFrame(const QByteArray& payload) {
    if (!m_config.audioEnabled || !m_audioPlayer) return;
    AudioFrameMsg af;
    if (!deserializeAudioFrame(payload, af)) return;

    if (af.codec == static_cast<uint8_t>(AudioCodecType::Opus)) {
        if (!m_opusDecoder) {
            auto dec = std::make_unique<OpusStereoCodec>();
            if (dec->initDecoder()) {
                m_opusDecoder = std::move(dec);
            }
        }
        if (m_opusDecoder) {
            std::vector<int16_t> pcm;
            if (m_opusDecoder->decodePacket(af.payload, pcm) && !pcm.empty()) {
                m_lastAudioCodecName = QStringLiteral("Opus");
                m_audioPlayer->pushSamples(pcm.data(), pcm.size() / 2);
            }
        }
    } else if (af.codec == static_cast<uint8_t>(AudioCodecType::ImaAdpcm)) {
        std::vector<int16_t> pcm;
        if (ImaAdpcmStereoCodec::decode(af.payload, pcm) && !pcm.empty()) {
            m_lastAudioCodecName = QStringLiteral("ADPCM");
            m_audioPlayer->pushSamples(pcm.data(), pcm.size() / 2);
        }
    } else if (af.codec == static_cast<uint8_t>(AudioCodecType::PcmS16) && af.payload.size() >= 4) {
        m_lastAudioCodecName = QStringLiteral("PCM");
        const auto* samples = reinterpret_cast<const int16_t*>(af.payload.constData());
        m_audioPlayer->pushSamples(samples, static_cast<size_t>(af.payload.size()) / 4);
    }
}

void RemoteClientSession::onMessageReceived(MsgType type, const QByteArray& payload) {
    if (!m_authenticated) {
        if (type == MsgType::ServerHello) {
            handleServerHello(payload);
        } else if (type == MsgType::AuthResult) {
            handleAuthResult(payload);
        }
        return;
    }

    switch (type) {
        case MsgType::Pong: {
            int64_t sentMs = 0;
            uint32_t echoedRtt = 0;
            if (deserializePingPayload(payload, sentMs, echoedRtt)) {
                m_lastRttMs = static_cast<int>(std::max<int64_t>(0, QDateTime::currentMSecsSinceEpoch() - sentMs));
            }
            break;
        }
        case MsgType::VideoFrame:
            handleVideoFrame(payload);
            break;
        case MsgType::AudioFrame:
            handleAudioFrame(payload);
            break;
        case MsgType::MonitorList: {
            QVector<MonitorInfo> mons;
            int32_t actIdx = 0;
            if (deserializeMonitorList(payload, mons, actIdx)) {
                m_monitors = mons;
                m_activeMonitor = actIdx;
                emit monitorsChanged(m_monitors, m_activeMonitor);
            }
            break;
        }
        case MsgType::ClipboardText: {
            if (!m_config.clipboardEnabled) break;
            const QString text = QString::fromUtf8(payload);
            if (auto* clip = QGuiApplication::clipboard()) {
                m_lastClipboardHash = crypto::sha256(payload);
                clip->setText(text);
            }
            break;
        }
        case MsgType::Disconnect: {
            const QString reason = QString::fromUtf8(payload);
            m_manualDisconnect = true;
            disconnectFromHost();
            emit disconnected(reason.isEmpty() ? QStringLiteral("远端已断开连接") : reason);
            break;
        }
        case MsgType::FileListRequest:
        case MsgType::FileListResponse:
        case MsgType::FileMkdirRequest:
        case MsgType::FileMkdirResponse:
        case MsgType::FileTransferOffer:
        case MsgType::FileTransferAccept:
        case MsgType::FileTransferChunk:
        case MsgType::FileTransferComplete:
        case MsgType::FileTransferCancel:
            if (m_fileTransfer) {
                m_fileTransfer->handleMessage(type, payload);
            }
            break;
        default:
            break;
    }
}

void RemoteClientSession::onDisconnected() {
    m_pingTimer->stop();
    m_statsTimer->stop();
    if (m_audioPlayer) {
        m_audioPlayer->stop();
    }
    const bool wasAuth = m_authenticated;
    m_authenticated = false;
    if (!m_manualDisconnect) {
        emit disconnected(wasAuth ? QStringLiteral("与远端主机的连接已断开") : QStringLiteral("连接在握手完成前断开"));
    }
}

void RemoteClientSession::onSocketError(const QString& error) {
    if (!m_authenticated && !m_manualDisconnect) {
        emit authFailed(QStringLiteral("网络连接失败: %1").arg(error));
    }
}

void RemoteClientSession::onPingTimer() {
    if (!m_authenticated || !m_conn) return;
    const QByteArray payload = serializePingPayload(
        QDateTime::currentMSecsSinceEpoch(),
        static_cast<uint32_t>(std::max(0, m_lastRttMs)));
    m_conn->sendMessage(MsgType::Ping, payload);
}

void RemoteClientSession::onStatsTimer() {
    if (!m_authenticated || !m_conn) return;
    const uint64_t rxNow = m_conn->totalBytesReceived();
    const uint64_t deltaBytes = rxNow >= m_lastRxBytes ? (rxNow - m_lastRxBytes) : 0;
    m_lastRxBytes = rxNow;

    SessionStats st;
    st.rttMs = m_lastRttMs;
    st.fps = static_cast<double>(m_framesThisSecond);
    st.mbps = (static_cast<double>(deltaBytes) * 8.0) / 1'000'000.0;
    st.codecName = m_lastCodecName.isEmpty() ? QStringLiteral("准备中") : m_lastCodecName;
    st.audioCodecName = m_lastAudioCodecName;
    st.transportLabel = m_conn ? m_conn->transportLabel() : QStringLiteral("TCP");
    st.hostFingerprint = m_remoteIdentityFingerprint;
    st.videoWidth = m_lastVideoW;
    st.videoHeight = m_lastVideoH;
    m_framesThisSecond = 0;

    emit statsUpdated(st);
}

void RemoteClientSession::onLocalClipboardChanged() {
    if (!m_authenticated || !m_config.clipboardEnabled || !m_permissions.allowClipboard) return;
    auto* clip = QGuiApplication::clipboard();
    if (!clip) return;
    const QString text = clip->text();
    if (text.isEmpty() || text.size() > 1024 * 1024) return;
    const QByteArray utf8 = text.toUtf8();
    const QByteArray hash = crypto::sha256(utf8);
    if (hash == m_lastClipboardHash) {
        return;
    }
    m_lastClipboardHash = hash;
    sendClipboardText(text);
}

void RemoteClientSession::updateConfig(const SessionConfigMsg& cfg) {
    m_config = cfg;
    if (m_config.audioEnabled && m_permissions.allowAudio) {
        if (!m_audioPlayer) {
            m_audioPlayer = std::make_unique<WasapiPlayer>();
        }
        if (!m_audioPlayer->isRunning()) {
            m_audioPlayer->start();
        }
    } else if (m_audioPlayer) {
        m_audioPlayer->stop();
    }

    if (m_authenticated && m_conn) {
        m_conn->sendMessage(MsgType::SessionConfig, serializeSessionConfig(m_config));
    }
}

void RemoteClientSession::switchMonitor(int monitorIndex) {
    if (!m_authenticated || !m_conn) return;
    m_activeMonitor = monitorIndex;
    m_conn->sendMessage(MsgType::SwitchMonitor, serializeSwitchMonitor(monitorIndex));
}

void RemoteClientSession::requestKeyframe() {
    if (m_authenticated && m_conn) {
        m_conn->sendMessage(MsgType::RequestKeyframe, {});
    }
}

void RemoteClientSession::sendMouseEvent(const MouseEventMsg& msg) {
    if (m_authenticated && m_conn && m_permissions.allowInput) {
        m_conn->sendMessage(MsgType::MouseEvent, serializeMouseEvent(msg));
    }
}

void RemoteClientSession::sendKeyEvent(const KeyEventMsg& msg) {
    if (m_authenticated && m_conn && m_permissions.allowInput) {
        m_conn->sendMessage(MsgType::KeyEvent, serializeKeyEvent(msg));
    }
}

void RemoteClientSession::sendSpecialAction(SpecialKeyAction action) {
    if (m_authenticated && m_conn && m_permissions.allowInput) {
        QByteArray b(1, static_cast<char>(static_cast<uint8_t>(action)));
        m_conn->sendMessage(MsgType::SpecialAction, b);
    }
}

void RemoteClientSession::sendClipboardText(const QString& text) {
    if (m_authenticated && m_conn && m_permissions.allowClipboard) {
        m_conn->sendMessage(MsgType::ClipboardText, text.toUtf8());
    }
}

void RemoteClientSession::setAudioVolume(float volume01) {
    if (m_audioPlayer) {
        m_audioPlayer->setVolume(volume01);
    }
}

void RemoteClientSession::setAudioMuted(bool muted) {
    if (m_audioPlayer) {
        m_audioPlayer->setMuted(muted);
    }
}

bool RemoteClientSession::isAudioMuted() const {
    return m_audioPlayer ? m_audioPlayer->isMuted() : true;
}

float RemoteClientSession::audioVolume() const {
    return m_audioPlayer ? m_audioPlayer->volume() : 1.0f;
}

} // namespace nyandesk
