#include "network/RemoteHostServer.h"
#include "core/AppSettings.h"
#include "core/Logger.h"
#include "input/InputInjector.h"

#include <QClipboard>
#include <QDateTime>
#include <QGuiApplication>
#include <QMetaObject>
#include <algorithm>
#include <chrono>
#include <cmath>

namespace nyandesk {

// ==================== HostClientSession ====================

HostClientSession::HostClientSession(uint64_t sessionId,
                                     QTcpSocket* socket,
                                     TransportKind transportKind,
                                     const QString& sameAccountAuthToken,
                                     QObject* parent)
    : QObject(parent), m_sessionId(sessionId), m_sameAccountAuthToken(sameAccountAuthToken) {
    m_conn = new SecureConnection(socket, transportKind, this);
    initSession();
}

HostClientSession::HostClientSession(uint64_t sessionId,
                                     ReliableUdpChannel* udpChannel,
                                     const QString& sameAccountAuthToken,
                                     QObject* parent)
    : QObject(parent), m_sessionId(sessionId), m_sameAccountAuthToken(sameAccountAuthToken) {
    m_conn = new SecureConnection(udpChannel, this);
    initSession();
}

void HostClientSession::initSession() {
    m_peerIp = m_conn->peerAddress();
    m_connectedAtSecs = QDateTime::currentSecsSinceEpoch();

    m_fileTransfer = new FileTransferManager(
        [this](MsgType type, const QByteArray& data) -> bool {
            return m_conn && m_conn->sendMessage(type, data);
        },
        this);

    connect(m_conn, &SecureConnection::messageReceived, this, &HostClientSession::onMessageReceived);
    connect(m_conn, &SecureConnection::disconnected, this, &HostClientSession::onDisconnected);

    sendServerHello();
}

HostClientSession::~HostClientSession() {
    stopMediaWorkers();
}

ActiveHostSessionInfo HostClientSession::info() const {
    ActiveHostSessionInfo st;
    st.sessionId = m_sessionId;
    st.clientName = m_clientName.isEmpty() ? m_peerIp : m_clientName;
    st.peerIp = m_peerIp;
    st.connectedAtSecs = m_connectedAtSecs;
    st.bytesSent = m_conn ? m_conn->totalBytesSent() : 0;
    st.bytesReceived = m_conn ? m_conn->totalBytesReceived() : 0;
    st.permissions = m_permissions;
    st.activeBackend = m_activeBackendName;
    st.activeCodec = m_activeCodec;
    st.transportLabel = m_conn ? m_conn->transportLabel() : QStringLiteral("TCP");
    return st;
}

void HostClientSession::sendServerHello() {
    if (!m_ecdh.generate()) {
        NYAN_LOG_ERROR("Host", QStringLiteral("Failed to generate ECDH key pair"));
        m_conn->closeConnection();
        return;
    }
    m_serverNonce = crypto::randomBytes(32);

    auto& cfg = AppSettings::instance();
    ServerHelloMsg hello;
    hello.protocolVersion = kProtocolVersion;
    hello.hostName = cfg.hostName();
    hello.deviceId = cfg.deviceId();
    hello.serverEcdhPubKey = m_ecdh.publicKey();
    hello.serverNonce = m_serverNonce;
    hello.hasUnattendedPassword = cfg.hasUnattendedPassword();
    hello.unattendedSalt = cfg.unattendedSalt();

    // Sign ephemeral ECDH public key + nonce + deviceId with host's long-term ECDSA-P256 identity key (anti-MITM TOFU)
    hello.identityPubKey = cfg.hostIdentityPublicKey();
    const QByteArray challengeHash = crypto::buildIdentityChallengeHash(
        hello.serverEcdhPubKey, hello.serverNonce, hello.deviceId);
    hello.identitySignature = cfg.signHostIdentityChallenge(challengeHash);

    m_conn->sendMessage(MsgType::ServerHello, serializeServerHello(hello));
}

void HostClientSession::handleClientHello(const QByteArray& payload) {
    ClientHelloMsg cli;
    if (!deserializeClientHello(payload, cli)) {
        finalizeAuth(false, {}, QStringLiteral("握手报文解析失败"));
        return;
    }
    if (cli.protocolVersion != kProtocolVersion) {
        finalizeAuth(false, {}, QStringLiteral("协议版本不兼容 (需要 NyanWire v%1)").arg(kProtocolVersion));
        return;
    }

    m_clientName = cli.clientName.isEmpty() ? m_peerIp : cli.clientName;

    const QByteArray sharedSecret = m_ecdh.deriveSharedSecret(cli.clientEcdhPubKey);
    if (sharedSecret.size() != 32 || cli.clientNonce.size() != 32) {
        finalizeAuth(false, {}, QStringLiteral("密钥协商失败"));
        return;
    }

    m_pendingKeys = crypto::deriveSessionKeys(sharedSecret, m_serverNonce, cli.clientNonce);
    if (m_pendingKeys.authKey.size() != 32) {
        finalizeAuth(false, {}, QStringLiteral("会话密钥派生失败"));
        return;
    }

    auto& cfg = AppSettings::instance();

    // 0. Same-account passwordless direct trust (cryptographically proven via per-session server token)
    if (!m_sameAccountAuthToken.isEmpty() && !cli.sameAccountProof.isEmpty()) {
        const QByteArray tokenDigest = crypto::hashSameAccountToken(m_sameAccountAuthToken);
        const QByteArray expectedSameAccount = crypto::computeAuthProof(
            m_pendingKeys.authKey, tokenDigest, m_serverNonce, cli.clientNonce);
        if (crypto::constantTimeEqual(cli.sameAccountProof, expectedSameAccount)) {
            NYAN_LOG_INFO("Host", QStringLiteral("Session %1 trusted via same-account zero-auth handshake from %2 (%3)")
                                      .arg(m_sessionId)
                                      .arg(m_clientName, m_peerIp));
            finalizeAuth(true, cfg.defaultPermissions(), {});
            return;
        }
    }

    bool pwdOk = false;

    // 1. Check temporary session password (PBKDF2-HMAC-SHA256 10,000 iterations bound to host deviceId)
    if (!cli.tempPasswordProof.isEmpty()) {
        const QByteArray tempDigest = crypto::hashTempPassword(cfg.tempPassword(), cfg.deviceId());
        const QByteArray expectedTempProof = crypto::computeAuthProof(m_pendingKeys.authKey, tempDigest, m_serverNonce, cli.clientNonce);
        if (crypto::constantTimeEqual(cli.tempPasswordProof, expectedTempProof)) {
            pwdOk = true;
        }
    }

    // 2. Check optional unattended access password (PBKDF2-HMAC-SHA256 10,000 iterations)
    if (!pwdOk && cfg.hasUnattendedPassword() && !cli.unattendedProof.isEmpty()) {
        const QByteArray expectedUnattended = crypto::computeAuthProof(m_pendingKeys.authKey, cfg.unattendedHash(), m_serverNonce, cli.clientNonce);
        if (crypto::constantTimeEqual(cli.unattendedProof, expectedUnattended)) {
            pwdOk = true;
        }
    }

    if (!pwdOk) {
        NYAN_LOG_WARN("Host", QStringLiteral("Rejected client %1 (%2): invalid password").arg(m_clientName, m_peerIp));
        finalizeAuth(false, {}, QStringLiteral("访问密码错误"));
        return;
    }

    if (cfg.requireApproval()) {
        m_awaitingApproval = true;
        emit approvalNeeded(m_sessionId, m_clientName, m_peerIp);
    } else {
        finalizeAuth(true, cfg.defaultPermissions(), {});
    }
}

void HostClientSession::completeApproval(bool accepted, const SessionPermissions& perms, const QString& rejectReason) {
    if (!m_awaitingApproval) return;
    m_awaitingApproval = false;
    finalizeAuth(accepted, perms, accepted ? QString{} : (rejectReason.isEmpty() ? QStringLiteral("被控端拒绝了连接请求") : rejectReason));
}

void HostClientSession::finalizeAuth(bool accepted, const SessionPermissions& perms, const QString& errorMsg) {
    AuthResultMsg res;
    res.accepted = accepted;
    res.errorMessage = errorMsg;
    res.permissions = perms;
    if (accepted) {
        res.monitors = enumerateMonitors();
        res.activeMonitor = 0;
        m_permissions = perms;
        m_fileTransfer->setAllowIncomingOps(perms.allowFileTransfer);
    }

    m_conn->sendMessage(MsgType::AuthResult, serializeAuthResult(res));

    if (!accepted) {
        QTimer::singleShot(150, this, [this]() {
            if (m_conn) m_conn->closeConnection();
        });
        return;
    }

    // Upgrade connection to AES-256-GCM immediately after AuthResult
    if (!m_conn->enableEncryption(m_pendingKeys.s2cKey, m_pendingKeys.s2cSalt, m_pendingKeys.c2sKey, m_pendingKeys.c2sSalt)) {
        m_conn->closeConnection();
        return;
    }

    m_authenticated = true;
    NYAN_LOG_INFO("Host", QStringLiteral("Session %1 authenticated from %2 (%3) with AES-256-GCM (NyanWire v2)")
                              .arg(m_sessionId)
                              .arg(m_clientName, m_peerIp));
    emit authenticated(m_sessionId);
    startMediaWorkers();
}

void HostClientSession::updatePermissions(const SessionPermissions& perms) {
    m_permissions = perms;
    m_fileTransfer->setAllowIncomingOps(perms.allowFileTransfer);
    if (!perms.allowAudio && m_audioCapture) {
        m_audioCapture->stop();
    }
}

void HostClientSession::sendClipboardText(const QString& text) {
    if (!m_authenticated || !m_permissions.allowClipboard) return;
    bool clipEnabled = true;
    {
        std::lock_guard<std::mutex> lock(m_cfgMutex);
        clipEnabled = m_config.clipboardEnabled;
    }
    if (clipEnabled && m_conn) {
        m_conn->sendMessage(MsgType::ClipboardText, text.toUtf8());
    }
}

void HostClientSession::disconnectClient(const QString& reason) {
    if (m_conn && m_conn->isOpen() && m_authenticated) {
        m_conn->sendMessage(MsgType::Disconnect, reason.toUtf8());
    }
    stopMediaWorkers();
    if (m_conn) {
        m_conn->closeConnection();
    }
}

void HostClientSession::onMessageReceived(MsgType type, const QByteArray& payload) {
    if (!m_authenticated) {
        if (type == MsgType::ClientHello) {
            handleClientHello(payload);
        }
        return;
    }

    switch (type) {
        case MsgType::Ping: {
            int64_t ts = 0;
            uint32_t reportedRtt = 0;
            if (deserializePingPayload(payload, ts, reportedRtt) && reportedRtt > 0) {
                m_clientRttMs.store(static_cast<int>(reportedRtt));
            }
            m_conn->sendMessage(MsgType::Pong, payload);
            break;
        }

        case MsgType::SessionConfig: {
            SessionConfigMsg cfg;
            if (deserializeSessionConfig(payload, cfg)) {
                bool startAudio = false;
                {
                    std::lock_guard<std::mutex> lock(m_cfgMutex);
                    m_config = cfg;
                    m_forceKeyFrame = true;
                    startAudio = cfg.audioEnabled && m_permissions.allowAudio;
                }
                if (startAudio) {
                    if (!m_audioCapture) {
                        m_audioCapture = std::make_unique<WasapiCapture>();
                    }
                    if (!m_audioCapture->isRunning()) {
                        m_audioCapture->start([this](const int16_t* samples, size_t frames) {
                            if (!m_streaming.load()) return;

                            AudioCodecType wantedAudio = AudioCodecType::Opus;
                            {
                                std::lock_guard<std::mutex> lock(m_cfgMutex);
                                wantedAudio = m_config.preferredAudioCodec;
                            }

                            auto dispatchAudioFrame = [this](uint8_t codecId, QByteArray&& encodedPayload) {
                                if (encodedPayload.isEmpty()) return;
                                AudioFrameMsg af;
                                af.seq = m_audioSeq.fetch_add(1);
                                af.sampleRate = WasapiCapture::kTargetSampleRate;
                                af.channels = WasapiCapture::kTargetChannels;
                                af.codec = codecId;
                                af.payload = std::move(encodedPayload);
                                QByteArray serialized = serializeAudioFrame(af);
                                QMetaObject::invokeMethod(this, [this, data = std::move(serialized)]() {
                                    if (m_conn && m_conn->isOpen() && m_conn->pendingBytesToWrite() < 512 * 1024) {
                                        m_conn->sendMessage(MsgType::AudioFrame, data);
                                    }
                                }, Qt::QueuedConnection);
                            };

                            if (wantedAudio == AudioCodecType::Opus) {
                                std::lock_guard<std::mutex> audioLock(m_audioMutex);
                                if (!m_opusEncoder) {
                                    auto enc = std::make_unique<OpusStereoCodec>();
                                    if (enc->initEncoder(48000)) {
                                        m_opusEncoder = std::move(enc);
                                    }
                                }
                                if (m_opusEncoder) {
                                    auto packets = m_opusEncoder->encodePcm(samples, frames);
                                    for (auto& pkt : packets) {
                                        dispatchAudioFrame(static_cast<uint8_t>(AudioCodecType::Opus), std::move(pkt));
                                    }
                                    return;
                                }
                            }

                            // Automatic fallback to packed 10-byte IMA-ADPCM (~384 kbps)
                            dispatchAudioFrame(static_cast<uint8_t>(AudioCodecType::ImaAdpcm),
                                               ImaAdpcmStereoCodec::encode(samples, frames));
                        });
                    }
                } else if (m_audioCapture && m_audioCapture->isRunning()) {
                    m_audioCapture->stop();
                    std::lock_guard<std::mutex> audioLock(m_audioMutex);
                    if (m_opusEncoder) m_opusEncoder->reset();
                }
            }
            break;
        }

        case MsgType::SwitchMonitor: {
            int32_t idx = 0;
            if (deserializeSwitchMonitor(payload, idx)) {
                std::lock_guard<std::mutex> lock(m_cfgMutex);
                m_targetMonitorIndex = idx;
                m_monitorChanged = true;
                m_forceKeyFrame = true;
            }
            break;
        }

        case MsgType::RequestKeyframe: {
            std::lock_guard<std::mutex> lock(m_cfgMutex);
            m_forceKeyFrame = true;
            break;
        }

        case MsgType::MouseEvent: {
            if (!m_permissions.allowInput) break;
            MouseEventMsg ev;
            if (deserializeMouseEvent(payload, ev)) {
                MonitorInfo mon;
                {
                    std::lock_guard<std::mutex> lock(m_cfgMutex);
                    mon = m_activeMonitor;
                }
                if (mon.width > 0 && mon.height > 0) {
                    InputInjector::injectMouse(ev, mon);
                }
            }
            break;
        }

        case MsgType::KeyEvent: {
            if (!m_permissions.allowInput) break;
            KeyEventMsg ev;
            if (deserializeKeyEvent(payload, ev)) {
                InputInjector::injectKey(ev);
            }
            break;
        }

        case MsgType::SpecialAction: {
            if (!m_permissions.allowInput || payload.isEmpty()) break;
            const auto act = static_cast<SpecialKeyAction>(static_cast<uint8_t>(payload.at(0)));
            InputInjector::injectSpecialAction(act);
            break;
        }

        case MsgType::ClipboardText: {
            if (!m_permissions.allowClipboard) break;
            emit clipboardReceivedFromClient(QString::fromUtf8(payload));
            break;
        }

        case MsgType::Disconnect:
            disconnectClient();
            break;

        case MsgType::FileListRequest:
        case MsgType::FileListResponse:
        case MsgType::FileMkdirRequest:
        case MsgType::FileMkdirResponse:
        case MsgType::FileTransferOffer:
        case MsgType::FileTransferAccept:
        case MsgType::FileTransferChunk:
        case MsgType::FileTransferComplete:
        case MsgType::FileTransferCancel:
            m_fileTransfer->handleMessage(type, payload);
            break;

        default:
            break;
    }
}

void HostClientSession::onDisconnected() {
    stopMediaWorkers();
    emit sessionClosed(m_sessionId);
}

void HostClientSession::startMediaWorkers() {
    if (m_streaming.exchange(true)) {
        return;
    }
    m_videoThread = std::thread(&HostClientSession::videoCaptureLoop, this);
}

void HostClientSession::stopMediaWorkers() {
    m_streaming.store(false);
    if (m_audioCapture) {
        m_audioCapture->stop();
        m_audioCapture.reset();
    }
    {
        std::lock_guard<std::mutex> audioLock(m_audioMutex);
        m_opusEncoder.reset();
    }
    if (m_videoThread.joinable()) {
        m_videoThread.join();
    }
}

void HostClientSession::videoCaptureLoop() {
    ScreenCaptureManager capMgr;
    const CaptureBackend backendPref = AppSettings::instance().captureBackend();
    capMgr.setMonitor(0, backendPref);

    {
        std::lock_guard<std::mutex> lock(m_cfgMutex);
        m_activeMonitor = capMgr.activeMonitor();
        m_activeBackendName = capMgr.activeBackendName();
    }

    std::unique_ptr<IVideoEncoder> encoder;
    VideoCodecType currentCodec = VideoCodecType::TileDelta;
    QualityPreset currentQuality = QualityPreset::Balanced;
    int currentFps = 30;
    uint64_t frameId = 0;
    bool h264FailedPermanently = false;

    // Adaptive Bitrate (ABR) & congestion drop/recovery controller state
    float abrScale = 1.0f;
    float appliedAbrScale = 1.0f;
    bool droppedDueToCongestion = false;
    auto lastAbrUpdate = std::chrono::steady_clock::now();

    CapturedFrame frame;

    while (m_streaming.load()) {
        SessionConfigMsg desiredCfg;
        int desiredMon = 0;
        bool needSwitchMon = false;
        bool needKey = false;
        {
            std::lock_guard<std::mutex> lock(m_cfgMutex);
            desiredCfg = m_config;
            desiredMon = m_targetMonitorIndex;
            needSwitchMon = m_monitorChanged;
            m_monitorChanged = false;
            needKey = m_forceKeyFrame;
            m_forceKeyFrame = false;
        }

        const int targetFps = std::clamp<int>(desiredCfg.targetFps, 10, 60);
        const auto loopStart = std::chrono::steady_clock::now();

        if (needSwitchMon) {
            capMgr.setMonitor(desiredMon, AppSettings::instance().captureBackend());
            {
                std::lock_guard<std::mutex> lock(m_cfgMutex);
                m_activeMonitor = capMgr.activeMonitor();
                m_activeBackendName = capMgr.activeBackendName();
            }
            const auto monList = capMgr.monitors();
            const int actIdx = capMgr.activeMonitorIndex();
            QByteArray monPayload = serializeMonitorList(monList, actIdx);
            QMetaObject::invokeMethod(this, [this, data = std::move(monPayload)]() {
                if (m_conn && m_conn->isOpen()) {
                    m_conn->sendMessage(MsgType::MonitorList, data);
                }
            }, Qt::QueuedConnection);
            if (encoder) encoder->reset();
            needKey = true;
        }

        // Real-time ABR congestion check using transport pending backlog + RTT telemetry
        const qint64 pendingBytes = m_conn ? m_conn->pendingBytesToWrite() : 0;
        const int udpRtt = m_conn ? m_conn->estimatedRttMs() : -1;
        const int rttMs = (udpRtt > 0) ? udpRtt : m_clientRttMs.load();

        const auto sinceAbr = std::chrono::duration_cast<std::chrono::milliseconds>(loopStart - lastAbrUpdate).count();
        if (sinceAbr >= 250) {
            lastAbrUpdate = loopStart;
            if (pendingBytes > 320 * 1024) {
                abrScale = std::max(0.25f, abrScale * 0.75f);
            } else if (pendingBytes > 128 * 1024 || rttMs > 120) {
                abrScale = std::max(0.25f, abrScale * 0.85f);
            } else if (pendingBytes < 64 * 1024 && (rttMs <= 0 || rttMs < 60)) {
                abrScale = std::min(1.0f, abrScale + 0.05f);
            }
            m_abrScale.store(abrScale);
        }

        // Severe congestion (> 320 KB backlog): skip encoding non-keyframes to drain bufferbloat
        if (pendingBytes > 320 * 1024) {
            droppedDueToCongestion = true;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            continue;
        }

        // Once queue drains below 96 KB after a congestion drop, force a clean IDR keyframe
        if (droppedDueToCongestion && pendingBytes < 96 * 1024) {
            droppedDueToCongestion = false;
            needKey = true;
        }

        // Moderate congestion (> 128 KB or RTT > 120ms): halve effective capture FPS
        const int effectiveFps = (pendingBytes > 128 * 1024 || rttMs > 120)
                                     ? std::max(10, targetFps / 2)
                                     : targetFps;
        const auto frameInterval = std::chrono::milliseconds(1000 / effectiveFps);

        const CaptureStatus capStatus = capMgr.capture(frame, std::min(30, 1000 / effectiveFps));
        if (capStatus == CaptureStatus::Ok && frame.width > 0 && frame.height > 0) {
            VideoCodecType wantedCodec = desiredCfg.preferredCodec;
            if (wantedCodec == VideoCodecType::H264 && h264FailedPermanently) {
                wantedCodec = VideoCodecType::TileDelta;
            }

            if (!encoder || currentCodec != wantedCodec ||
                currentQuality != desiredCfg.quality || currentFps != targetFps) {
                encoder = createVideoEncoder(wantedCodec);
                if (!encoder->configure(frame.width, frame.height, targetFps, desiredCfg.quality)) {
                    if (wantedCodec == VideoCodecType::H264) {
                        NYAN_LOG_WARN("Host", QStringLiteral("H.264 encoder unavailable, falling back to TileDelta codec"));
                        h264FailedPermanently = true;
                        wantedCodec = VideoCodecType::TileDelta;
                        encoder = createVideoEncoder(wantedCodec);
                        encoder->configure(frame.width, frame.height, targetFps, desiredCfg.quality);
                    }
                }
                currentCodec = wantedCodec;
                currentQuality = desiredCfg.quality;
                currentFps = targetFps;
                appliedAbrScale = 1.0f;
                needKey = true;
                {
                    std::lock_guard<std::mutex> lock(m_cfgMutex);
                    m_activeCodec = currentCodec;
                    m_activeBackendName = capMgr.activeBackendName();
                }
            }

            if (encoder && std::abs(abrScale - appliedAbrScale) >= 0.04f) {
                encoder->setDynamicBitrateScale(abrScale);
                appliedAbrScale = abrScale;
            }

            EncodedVideoPacket packet;
            if (encoder->encode(frame, needKey, packet)) {
                VideoFrameMsg vf;
                vf.frameId = ++frameId;
                vf.timestampMs = frame.timestampMs;
                vf.codec = packet.codec;
                vf.width = static_cast<uint16_t>(packet.width);
                vf.height = static_cast<uint16_t>(packet.height);
                vf.monitorIndex = frame.monitorIndex;
                vf.isKeyFrame = packet.isKeyFrame;
                vf.payload = std::move(packet.payload);

                QByteArray serialized = serializeVideoFrame(vf);
                QMetaObject::invokeMethod(this, [this, data = std::move(serialized)]() {
                    if (m_conn && m_conn->isOpen()) {
                        m_conn->sendMessage(MsgType::VideoFrame, data);
                    }
                }, Qt::QueuedConnection);
            }
        } else if (capStatus == CaptureStatus::Failed) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }

        const auto elapsed = std::chrono::steady_clock::now() - loopStart;
        if (elapsed < frameInterval) {
            std::this_thread::sleep_for(frameInterval - elapsed);
        }
    }

    capMgr.shutdown();
}

// ==================== RemoteHostServer ====================

RemoteHostServer::RemoteHostServer(QObject* parent) : QObject(parent) {
    m_server = new QTcpServer(this);
    connect(m_server, &QTcpServer::newConnection, this, &RemoteHostServer::onNewConnection);

    if (auto* clip = QGuiApplication::clipboard()) {
        connect(clip, &QClipboard::dataChanged, this, &RemoteHostServer::onLocalClipboardChanged);
    }
}

RemoteHostServer::~RemoteHostServer() {
    blockSignals(true);
    stopListening();
}

bool RemoteHostServer::startListening(uint16_t port) {
    if (m_server->isListening() && m_server->serverPort() == port) {
        return true;
    }
    if (m_server->isListening()) {
        m_server->close();
    }

    // Prefer dual-stack IPv6+IPv4 listen so both IPv6 direct and IPv4 LAN connections work seamlessly
    if (!m_server->listen(QHostAddress::Any, port) &&
        !m_server->listen(QHostAddress::AnyIPv4, port)) {
        m_lastError = m_server->errorString();
        NYAN_LOG_ERROR("Host", QStringLiteral("Failed to listen on port %1: %2").arg(port).arg(m_lastError));
        emit listeningStateChanged(false, port);
        return false;
    }

    m_lastError.clear();
    NYAN_LOG_INFO("Host", QStringLiteral("RemoteHostServer listening on dual-stack TCP port %1").arg(m_server->serverPort()));
    emit listeningStateChanged(true, m_server->serverPort());
    return true;
}

void RemoteHostServer::stopListening() {
    if (m_server->isListening()) {
        m_server->close();
    }
    const auto ids = m_sessions.keys();
    for (uint64_t id : ids) {
        if (auto* s = m_sessions.take(id)) {
            s->disconnectClient(QStringLiteral("被控端停止监听"));
            s->deleteLater();
        }
    }
    emit listeningStateChanged(false, 0);
    emit sessionsChanged();
}

bool RemoteHostServer::isListening() const {
    return m_server && m_server->isListening();
}

uint16_t RemoteHostServer::listeningPort() const {
    return m_server ? m_server->serverPort() : 0;
}

void RemoteHostServer::onNewConnection() {
    while (m_server->hasPendingConnections()) {
        QTcpSocket* sock = m_server->nextPendingConnection();
        const uint64_t sid = m_nextSessionId++;
        registerSession(new HostClientSession(sid, sock, TransportKind::DirectTcp, {}, this));
    }
}

void RemoteHostServer::attachIncomingRelaySocket(QTcpSocket* socket, const QString& sameAccountAuthToken) {
    if (!socket) return;
    if (!AppSettings::instance().hostEnabled()) {
        socket->abort();
        socket->deleteLater();
        return;
    }
    const uint64_t sid = m_nextSessionId++;
    registerSession(new HostClientSession(sid, socket, TransportKind::RelayTcp, sameAccountAuthToken, this));
}

void RemoteHostServer::attachIncomingP2pChannel(ReliableUdpChannel* channel, const QString& sameAccountAuthToken) {
    if (!channel) return;
    if (!AppSettings::instance().hostEnabled()) {
        channel->closeChannel();
        channel->deleteLater();
        return;
    }
    const uint64_t sid = m_nextSessionId++;
    registerSession(new HostClientSession(sid, channel, sameAccountAuthToken, this));
}

void RemoteHostServer::registerSession(HostClientSession* session) {
    const uint64_t sid = session->sessionId();
    m_sessions.insert(sid, session);

    connect(session, &HostClientSession::approvalNeeded, this, &RemoteHostServer::approvalRequested);
    connect(session, &HostClientSession::authenticated, this, [this](uint64_t) {
        emit sessionsChanged();
    });
    connect(session, &HostClientSession::clipboardReceivedFromClient, this, [this](const QString& text) {
        if (auto* clip = QGuiApplication::clipboard()) {
            m_lastAppliedClipboardHash = crypto::sha256(text.toUtf8());
            clip->setText(text);
        }
    });
    connect(session, &HostClientSession::sessionClosed, this, [this](uint64_t closedId) {
        if (auto* s = m_sessions.take(closedId)) {
            s->deleteLater();
        }
        emit sessionsChanged();
    });
}

void RemoteHostServer::respondToApproval(uint64_t sessionId, bool accepted, const SessionPermissions& perms) {
    if (auto* s = m_sessions.value(sessionId, nullptr)) {
        s->completeApproval(accepted, perms);
    }
}

void RemoteHostServer::disconnectSession(uint64_t sessionId) {
    if (auto* s = m_sessions.value(sessionId, nullptr)) {
        s->disconnectClient(QStringLiteral("主机端主动断开连接"));
    }
}

void RemoteHostServer::updateSessionPermissions(uint64_t sessionId, const SessionPermissions& perms) {
    if (auto* s = m_sessions.value(sessionId, nullptr)) {
        s->updatePermissions(perms);
        emit sessionsChanged();
    }
}

QVector<ActiveHostSessionInfo> RemoteHostServer::activeSessions() const {
    QVector<ActiveHostSessionInfo> list;
    for (auto* s : m_sessions) {
        if (s && s->isAuthenticated()) {
            list.push_back(s->info());
        }
    }
    return list;
}

void RemoteHostServer::onLocalClipboardChanged() {
    if (m_sessions.isEmpty()) return;
    auto* clip = QGuiApplication::clipboard();
    if (!clip) return;
    const QString text = clip->text();
    if (text.isEmpty() || text.size() > 1024 * 1024) return;

    const QByteArray hash = crypto::sha256(text.toUtf8());
    if (hash == m_lastAppliedClipboardHash) {
        return; // Prevent echo loop
    }
    m_lastAppliedClipboardHash = hash;

    for (auto* s : m_sessions) {
        if (s && s->isAuthenticated()) {
            s->sendClipboardText(text);
        }
    }
}

} // namespace nyandesk
