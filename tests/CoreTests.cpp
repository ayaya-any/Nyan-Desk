#include "capture/ScreenCapture.h"
#include "codec/AudioCodec.h"
#include "codec/MfH264Codec.h"
#include "codec/TileDeltaCodec.h"
#include "core/AppSettings.h"
#include "core/Crypto.h"
#include "core/Protocol.h"
#include "network/ReliableUdpChannel.h"
#include "network/RemoteClientSession.h"
#include "network/RemoteHostServer.h"
#include "network/RendezvousClient.h"
#include "ui/MainWindow.h"
#include "ui/fluent/FluentTheme.h"

#include <QDir>
#include <QFile>
#include <QProcess>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest/QtTest>

#include <cmath>

using namespace nyandesk;

class CoreTests : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() {
        qRegisterMetaType<MsgType>("nyandesk::MsgType");
        qRegisterMetaType<NatType>("nyandesk::NatType");
        qRegisterMetaType<MonitorInfo>("nyandesk::MonitorInfo");
        qRegisterMetaType<QVector<MonitorInfo>>("QVector<nyandesk::MonitorInfo>");
        qRegisterMetaType<SessionStats>("nyandesk::SessionStats");
        qRegisterMetaType<FileListResponseMsg>("nyandesk::FileListResponseMsg");
        qRegisterMetaType<TransferTaskInfo>("nyandesk::TransferTaskInfo");
    }

    void testCryptoEcdhAndAesGcm() {
        crypto::EcdhKeyPair alice, bob;
        QVERIFY(alice.generate());
        QVERIFY(bob.generate());
        QCOMPARE(alice.publicKey().size(), 64);
        QCOMPARE(bob.publicKey().size(), 64);

        const QByteArray sA = alice.deriveSharedSecret(bob.publicKey());
        const QByteArray sB = bob.deriveSharedSecret(alice.publicKey());
        QCOMPARE(sA.size(), 32);
        QCOMPARE(sA, sB);

        const QByteArray sNonce = crypto::randomBytes(32);
        const QByteArray cNonce = crypto::randomBytes(32);
        const auto keys = crypto::deriveSessionKeys(sA, sNonce, cNonce);
        QCOMPARE(keys.c2sKey.size(), 32);
        QCOMPARE(keys.c2sSalt.size(), 4);
        QCOMPARE(keys.s2cKey.size(), 32);
        QCOMPARE(keys.authKey.size(), 32);
        QVERIFY(keys.c2sKey != keys.s2cKey);

        crypto::AesGcmCipher enc, dec;
        QVERIFY(enc.init(keys.c2sKey, keys.c2sSalt));
        QVERIFY(dec.init(keys.c2sKey, keys.c2sSalt));

        const QByteArray aad = QByteArrayLiteral("hdr-01");
        const QByteArray plain = QByteArrayLiteral("Hello Nyan-Desk Windows 11 Remote Desktop!");
        QByteArray cipher;
        QVERIFY(enc.encrypt(1, aad, plain, cipher));
        QCOMPARE(cipher.size(), plain.size() + 16);

        QByteArray decrypted;
        QVERIFY(dec.decrypt(1, aad, cipher, decrypted));
        QCOMPARE(decrypted, plain);

        // Tamper detection
        QByteArray tampered = cipher;
        tampered[5] = static_cast<char>(tampered[5] ^ 0xFF);
        QVERIFY(!dec.decrypt(1, aad, tampered, decrypted));
        // Wrong sequence detection
        QVERIFY(!dec.decrypt(2, aad, cipher, decrypted));

        // Empty payload round-trip
        QByteArray emptyCipher, emptyDec;
        QVERIFY(enc.encrypt(99, aad, QByteArray{}, emptyCipher));
        QVERIFY(dec.decrypt(99, aad, emptyCipher, emptyDec));
        QVERIFY(emptyDec.isEmpty());
    }

    void testEcdsaIdentityAndPbkdf2() {
        crypto::EcdsaIdentityKeyPair idKey;
        QVERIFY(idKey.generate());
        QCOMPARE(idKey.publicKey().size(), 64);
        QVERIFY(idKey.fingerprint().contains(QLatin1Char(':')));

        // Export & re-import persistence round-trip
        const QByteArray blob = idKey.exportPrivateBlob();
        QVERIFY(!blob.isEmpty());
        crypto::EcdsaIdentityKeyPair reloaded;
        QVERIFY(reloaded.importPrivateBlob(blob));
        QCOMPARE(reloaded.publicKey(), idKey.publicKey());
        QCOMPARE(reloaded.fingerprint(), idKey.fingerprint());

        // Sign challenge hash -> 64-byte IEEE P1363 (R || S)
        const QByteArray ecdhPub = crypto::randomBytes(64);
        const QByteArray nonce = crypto::randomBytes(32);
        const QByteArray challenge = crypto::buildIdentityChallengeHash(ecdhPub, nonce, QStringLiteral("123456789"));
        QCOMPARE(challenge.size(), 32);

        const QByteArray sig = reloaded.signHash(challenge);
        QCOMPARE(sig.size(), 64);
        QVERIFY(crypto::verifyEcdsaP256Signature(idKey.publicKey(), challenge, sig));

        // Tampered signature & tampered challenge must fail
        QByteArray badSig = sig;
        badSig[10] = static_cast<char>(badSig[10] ^ 0x55);
        QVERIFY(!crypto::verifyEcdsaP256Signature(idKey.publicKey(), challenge, badSig));

        QByteArray badChallenge = challenge;
        badChallenge[0] = static_cast<char>(badChallenge[0] ^ 0x01);
        QVERIFY(!crypto::verifyEcdsaP256Signature(idKey.publicKey(), badChallenge, sig));

        // PBKDF2-HMAC-SHA256 10,000 iterations deterministic & device-bound
        const QByteArray d1 = crypto::hashTempPassword(QStringLiteral("Nyan99"), QStringLiteral("111222333"));
        const QByteArray d2 = crypto::hashTempPassword(QStringLiteral("Nyan99"), QStringLiteral("111222333"));
        const QByteArray d3 = crypto::hashTempPassword(QStringLiteral("Nyan99"), QStringLiteral("999888777"));
        QCOMPARE(d1.size(), 32);
        QCOMPARE(d1, d2);
        QVERIFY(d1 != d3);
    }

    void testProtocolRoundTrip() {
        ServerHelloMsg sh;
        sh.hostName = QStringLiteral("测试主机-Win11");
        sh.deviceId = QStringLiteral("123456789");
        sh.serverEcdhPubKey = crypto::randomBytes(64);
        sh.serverNonce = crypto::randomBytes(32);
        sh.hasUnattendedPassword = true;
        sh.unattendedSalt = crypto::randomBytes(16);
        sh.identityPubKey = crypto::randomBytes(64);
        sh.identitySignature = crypto::randomBytes(64);

        ServerHelloMsg shOut;
        QVERIFY(deserializeServerHello(serializeServerHello(sh), shOut));
        QCOMPARE(shOut.protocolVersion, kProtocolVersion);
        QCOMPARE(shOut.hostName, sh.hostName);
        QCOMPARE(shOut.deviceId, sh.deviceId);
        QCOMPARE(shOut.identityPubKey, sh.identityPubKey);
        QCOMPARE(shOut.identitySignature, sh.identitySignature);

        SessionConfigMsg sc;
        sc.preferredCodec = VideoCodecType::H264;
        sc.quality = QualityPreset::High;
        sc.targetFps = 60;
        sc.audioEnabled = true;
        sc.clipboardEnabled = false;
        sc.preferredAudioCodec = AudioCodecType::Opus;
        SessionConfigMsg scOut;
        QVERIFY(deserializeSessionConfig(serializeSessionConfig(sc), scOut));
        QCOMPARE(scOut.preferredAudioCodec, AudioCodecType::Opus);
        QCOMPARE(scOut.targetFps, static_cast<uint8_t>(60));

        int64_t tsOut = 0;
        uint32_t rttOut = 0;
        QVERIFY(deserializePingPayload(serializePingPayload(1700000000123LL, 37), tsOut, rttOut));
        QCOMPARE(tsOut, 1700000000123LL);
        QCOMPARE(rttOut, 37u);

        int32_t monOut = -1;
        QVERIFY(deserializeSwitchMonitor(serializeSwitchMonitor(2), monOut));
        QCOMPARE(monOut, 2);

        AuthResultMsg ar;
        ar.accepted = true;
        ar.activeMonitor = 1;
        ar.permissions = {true, false, true, true};
        MonitorInfo m0{0, QStringLiteral("Primary"), 0, 0, 1920, 1080, true, 1.25f};
        MonitorInfo m1{1, QStringLiteral("Secondary"), 1920, 0, 2560, 1440, false, 1.5f};
        ar.monitors = {m0, m1};

        AuthResultMsg arOut;
        QVERIFY(deserializeAuthResult(serializeAuthResult(ar), arOut));
        QCOMPARE(arOut.accepted, true);
        QCOMPARE(arOut.activeMonitor, 1);
        QCOMPARE(arOut.permissions.allowClipboard, false);
        QCOMPARE(arOut.monitors.size(), 2);
        QCOMPARE(arOut.monitors[1].width, 2560);
        QVERIFY(std::abs(arOut.monitors[1].dpiScale - 1.5f) < 1e-5f);

        MouseEventMsg mv{MouseAction::WheelVertical, 0.42, 0.73, 120};
        MouseEventMsg mvOut;
        QVERIFY(deserializeMouseEvent(serializeMouseEvent(mv), mvOut));
        QCOMPARE(mvOut.action, MouseAction::WheelVertical);
        QVERIFY(std::abs(mvOut.normX - 0.42) < 1e-6);
        QCOMPARE(mvOut.wheelDelta, 120);
    }

    void testTileDeltaCodec() {
        const int w = 320, h = 240;
        CapturedFrame f;
        f.width = w;
        f.height = h;
        f.stride = w * 4;
        f.bgra.assign(static_cast<size_t>(w) * h * 4, 40);

        TileDeltaEncoder enc;
        TileDeltaDecoder dec;
        QVERIFY(enc.configure(w, h, 30, QualityPreset::High));

        EncodedVideoPacket pkt1;
        QVERIFY(enc.encode(f, true, pkt1));
        QVERIFY(pkt1.isKeyFrame);

        VideoFrameMsg vf1;
        vf1.codec = VideoCodecType::TileDelta;
        vf1.width = w;
        vf1.height = h;
        vf1.payload = pkt1.payload;

        QImage img1;
        QVERIFY(dec.decode(vf1, img1));
        QCOMPARE(img1.width(), w);
        QCOMPARE(img1.height(), h);

        // Identical frame should produce no update
        EncodedVideoPacket pktNoChange;
        QVERIFY(!enc.encode(f, false, pktNoChange));

        // Paint a bright red square in top-left tile
        for (int y = 10; y < 50; ++y) {
            for (int x = 10; x < 50; ++x) {
                const size_t off = (static_cast<size_t>(y) * w + x) * 4;
                f.bgra[off + 0] = 20;  // B
                f.bgra[off + 1] = 20;  // G
                f.bgra[off + 2] = 230; // R
                f.bgra[off + 3] = 255;
            }
        }

        EncodedVideoPacket pkt2;
        QVERIFY(enc.encode(f, false, pkt2));
        QVERIFY(!pkt2.isKeyFrame);

        VideoFrameMsg vf2;
        vf2.codec = VideoCodecType::TileDelta;
        vf2.width = w;
        vf2.height = h;
        vf2.payload = pkt2.payload;

        QImage img2;
        QVERIFY(dec.decode(vf2, img2));
        const QColor px = img2.pixelColor(25, 25);
        QVERIFY(px.red() > 190 && px.blue() < 60);
    }

    void testMfH264Codec() {
        const int w = 640, h = 360;
        CapturedFrame f;
        f.width = w;
        f.height = h;
        f.stride = w * 4;
        f.bgra.resize(static_cast<size_t>(w) * h * 4);

        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const size_t off = (static_cast<size_t>(y) * w + x) * 4;
                f.bgra[off + 0] = static_cast<uint8_t>((x * 255) / w);
                f.bgra[off + 1] = static_cast<uint8_t>((y * 255) / h);
                f.bgra[off + 2] = 180;
                f.bgra[off + 3] = 255;
            }
        }

        MfH264Encoder enc;
        MfH264Decoder dec;
        if (!enc.configure(w, h, 30, QualityPreset::Balanced)) {
            QSKIP("Windows Media Foundation H.264 encoder MFT unavailable in this environment");
        }

        bool gotDecoded = false;
        int encodedCount = 0;
        for (int i = 0; i < 16; ++i) {
            EncodedVideoPacket pkt;
            if (enc.encode(f, i == 0, pkt)) {
                ++encodedCount;
                qDebug() << "H264 encoded frame" << i << "bytes=" << pkt.payload.size() << "key=" << pkt.isKeyFrame;
                VideoFrameMsg vf;
                vf.codec = VideoCodecType::H264;
                vf.width = static_cast<uint16_t>(pkt.width);
                vf.height = static_cast<uint16_t>(pkt.height);
                vf.isKeyFrame = pkt.isKeyFrame;
                vf.payload = pkt.payload;

                QImage outImg;
                if (dec.decode(vf, outImg)) {
                    QCOMPARE(outImg.width(), w);
                    QCOMPARE(outImg.height(), h);
                    gotDecoded = true;
                    break;
                }
            }
        }
        qDebug() << "H264 total encoded=" << encodedCount << "gotDecoded=" << gotDecoded;
        QVERIFY(gotDecoded);
    }

    void testAudioImaAdpcmCodec() {
        constexpr size_t frames = 960;
        std::vector<int16_t> pcm(frames * 2);
        for (size_t i = 0; i < frames; ++i) {
            const double t = static_cast<double>(i) / 48000.0;
            pcm[i * 2 + 0] = static_cast<int16_t>(std::sin(2.0 * 3.14159265 * 440.0 * t) * 20000.0);
            pcm[i * 2 + 1] = static_cast<int16_t>(std::cos(2.0 * 3.14159265 * 880.0 * t) * 18000.0);
        }

        const QByteArray compressed = ImaAdpcmStereoCodec::encode(pcm.data(), frames);
        // Verify exact 10-byte packed header (no struct tail padding)
        QCOMPARE(compressed.size(), static_cast<qsizetype>(ImaAdpcmStereoCodec::kHeaderSize + (frames - 1)));
        QVERIFY(compressed.size() < static_cast<qsizetype>(pcm.size() * sizeof(int16_t) / 3));

        std::vector<int16_t> decoded;
        QVERIFY(ImaAdpcmStereoCodec::decode(compressed, decoded));
        QCOMPARE(decoded.size(), pcm.size());

        double errSum = 0.0;
        for (size_t i = 0; i < pcm.size(); ++i) {
            errSum += std::abs(static_cast<double>(pcm[i]) - static_cast<double>(decoded[i]));
        }
        const double meanErr = errSum / static_cast<double>(pcm.size());
        QVERIFY2(meanErr < 400.0, qPrintable(QStringLiteral("ADPCM mean error too high: %1").arg(meanErr)));
    }

    void testAudioOpusCodec() {
        OpusStereoCodec enc, dec;
        QVERIFY(enc.initEncoder(48000));
        QVERIFY(dec.initDecoder());

        constexpr size_t frames = OpusStereoCodec::kFrameSamples; // 960 = 20ms @ 48 kHz
        std::vector<int16_t> pcm(frames * 2);
        for (size_t i = 0; i < frames; ++i) {
            const double t = static_cast<double>(i) / 48000.0;
            pcm[i * 2 + 0] = static_cast<int16_t>(std::sin(2.0 * 3.14159265 * 440.0 * t) * 18000.0);
            pcm[i * 2 + 1] = static_cast<int16_t>(std::cos(2.0 * 3.14159265 * 660.0 * t) * 16000.0);
        }

        const auto packets = enc.encodePcm(pcm.data(), frames);
        QCOMPARE(packets.size(), static_cast<size_t>(1));
        QVERIFY2(packets[0].size() > 10 && packets[0].size() < 260,
                 qPrintable(QStringLiteral("Unexpected Opus 48kbps packet size: %1").arg(packets[0].size())));

        std::vector<int16_t> decoded;
        QVERIFY(dec.decodePacket(packets[0], decoded));
        QCOMPARE(decoded.size(), frames * 2);

        // Verify PLC (packet loss concealment) on empty packet
        std::vector<int16_t> plc;
        QVERIFY(dec.decodePacket({}, plc));
        QCOMPARE(plc.size(), frames * 2);
    }

    void testIpv6EndpointParsingAndPriority() {
        const auto eps = ReliableUdpChannel::parseEndpoints({
            QStringLiteral("192.168.1.20:19528"),
            QStringLiteral("[fe80::1]:19528"),
            QStringLiteral("[2001:db8:abcd::42]:19528"),
            QStringLiteral("127.0.0.1:19528"),
            QStringLiteral("[2001:db8:abcd::42]:19528"), // duplicate
            QStringLiteral("invalid-no-port"),
        });
        QCOMPARE(eps.size(), 4);
        // Global unicast IPv6 (2000::/3) must be sorted FIRST!
        QVERIFY(ReliableUdpChannel::isGlobalUnicastIpv6(eps[0].address));
        QCOMPARE(eps[0].port, static_cast<uint16_t>(19528));
        QCOMPARE(ReliableUdpChannel::formatEndpoint(QStringLiteral("2001:db8::1"), 19528),
                 QStringLiteral("[2001:db8::1]:19528"));
    }

    void testSecureConnectionPriorityPreemption() {
        QTcpServer srv;
        QVERIFY(srv.listen(QHostAddress::LocalHost, 0));

        auto* cliSock = new QTcpSocket();
        cliSock->connectToHost(QHostAddress::LocalHost, srv.serverPort());
        QVERIFY(srv.waitForNewConnection(3000));
        QVERIFY(cliSock->waitForConnected(3000));
        QTcpSocket* srvSock = srv.nextPendingConnection();
        QVERIFY(srvSock != nullptr);

        SecureConnection sender(cliSock, TransportKind::DirectTcp);
        SecureConnection receiver(srvSock, TransportKind::DirectTcp);

        const QByteArray key = crypto::randomBytes(32);
        const QByteArray salt = crypto::randomBytes(4);
        QVERIFY(sender.enableEncryption(key, salt, key, salt));
        QVERIFY(receiver.enableEncryption(key, salt, key, salt));

        QVector<MsgType> receivedOrder;
        connect(&receiver, &SecureConnection::messageReceived, this,
                [&receivedOrder](MsgType t, const QByteArray&) { receivedOrder.push_back(t); });

        // Burst 4 x 64 KB Bulk chunks (> 64 KB backpressure threshold), then immediately send Critical MouseEvent
        const QByteArray bulkPayload = crypto::randomBytes(64 * 1024);
        for (int i = 0; i < 4; ++i) {
            QVERIFY(sender.sendMessage(MsgType::FileTransferChunk, bulkPayload));
        }
        QVERIFY(sender.sendMessage(MsgType::MouseEvent, serializeMouseEvent({MouseAction::Move, 0.5, 0.5, 0})));

        QTRY_COMPARE_WITH_TIMEOUT(receivedOrder.size(), 5, 5000);
        const int mouseIdx = receivedOrder.indexOf(MsgType::MouseEvent);
        QVERIFY2(mouseIdx >= 0 && mouseIdx < 4,
                 qPrintable(QStringLiteral("Expected Critical MouseEvent to preempt queued Bulk chunks, got index %1").arg(mouseIdx)));
    }

    void testScreenCapture() {
        const auto mons = enumerateMonitors();
        QVERIFY(!mons.isEmpty());
        QVERIFY(mons[0].width > 0 && mons[0].height > 0);

        ScreenCaptureManager mgr;
        QVERIFY(mgr.setMonitor(0, CaptureBackend::ForceGdi));
        CapturedFrame frame;
        QCOMPARE(mgr.capture(frame, 100), CaptureStatus::Ok);
        QCOMPARE(frame.width, mons[0].width);
        QCOMPARE(frame.height, mons[0].height);
        QVERIFY(!frame.bgra.empty());
    }

    void testEndToEndLoopbackAndFileTransfer() {
        auto& cfg = AppSettings::instance();
        cfg.setRequireApproval(false);
        cfg.setCaptureBackend(CaptureBackend::ForceGdi);
        const QString pwd = cfg.regenerateTempPassword();

        RemoteHostServer server;
        QVERIFY(server.startListening(0)); // Ephemeral localhost port
        const uint16_t port = server.listeningPort();
        QVERIFY(port > 0);

        // 1. Verify wrong password is rejected
        {
            RemoteClientSession badClient;
            QSignalSpy failSpy(&badClient, &RemoteClientSession::authFailed);
            SessionConfigMsg sc;
            sc.audioEnabled = false;
            badClient.connectToHost(QStringLiteral("127.0.0.1"), port, QStringLiteral("WRONG1"), sc);
            QVERIFY(failSpy.wait(4000));
            QCOMPARE(failSpy.count(), 1);
        }

        // 2. Verify valid connection receives encrypted video frames + file transfer succeeds
        RemoteClientSession client;
        QSignalSpy authSpy(&client, &RemoteClientSession::connectedAndAuthenticated);
        QSignalSpy frameSpy(&client, &RemoteClientSession::frameReady);

        SessionConfigMsg sc;
        sc.preferredCodec = VideoCodecType::TileDelta;
        sc.quality = QualityPreset::Smooth;
        sc.targetFps = 15;
        sc.audioEnabled = false;
        sc.clipboardEnabled = false;

        client.connectToHost(QStringLiteral("127.0.0.1"), port, pwd, sc);
        QVERIFY(authSpy.wait(5000));
        QVERIFY(client.isAuthenticated());
        QCOMPARE(client.remoteIdentityFingerprint(), cfg.hostIdentityFingerprint());
        QVERIFY(frameSpy.wait(5000));
        QVERIFY(frameSpy.count() >= 1);

        // 3. Test bidirectional file upload + SHA-256 verification over encrypted session
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        const QString srcFile = tempDir.filePath(QStringLiteral("sample_payload.bin"));
        const QString dstDir = tempDir.filePath(QStringLiteral("uploaded"));
        QDir().mkpath(dstDir);

        QByteArray fileContent = crypto::randomBytes(200 * 1024); // 200 KB (multi-chunk!)
        {
            QFile f(srcFile);
            QVERIFY(f.open(QIODevice::WriteOnly));
            QCOMPARE(f.write(fileContent), fileContent.size());
        }

        QSignalSpy doneSpy(client.fileTransfer(), &FileTransferManager::transferFinished);
        const uint32_t tid = client.fileTransfer()->startUpload(srcFile, dstDir);
        QVERIFY(tid != 0);
        QVERIFY(doneSpy.wait(6000));
        QCOMPARE(doneSpy.at(0).at(1).toBool(), true);

        const QString uploadedPath = QDir(dstDir).filePath(QStringLiteral("sample_payload.bin"));
        QVERIFY(QFile::exists(uploadedPath));
        QFile verifyFile(uploadedPath);
        QVERIFY(verifyFile.open(QIODevice::ReadOnly));
        QCOMPARE(verifyFile.readAll(), fileContent);

        // 4. Test remote directory listing and file download back to client
        QSignalSpy listSpy(client.fileTransfer(), &FileTransferManager::remoteListReceived);
        client.fileTransfer()->requestRemoteList(dstDir);
        QVERIFY(listSpy.wait(4000));
        const auto listResp = listSpy.at(0).at(0).value<FileListResponseMsg>();
        QVERIFY(listResp.ok);
        QCOMPARE(listResp.entries.size(), 1);
        QCOMPARE(listResp.entries[0].name, QStringLiteral("sample_payload.bin"));

        const QString dlDir = tempDir.filePath(QStringLiteral("downloaded"));
        QDir().mkpath(dlDir);
        QSignalSpy dlSpy(client.fileTransfer(), &FileTransferManager::transferFinished);
        const uint32_t dlTid = client.fileTransfer()->startDownload(uploadedPath, dlDir);
        QVERIFY(dlTid != 0);
        QVERIFY(dlSpy.wait(6000));
        QCOMPARE(dlSpy.at(0).at(1).toBool(), true);

        const QString dlPath = QDir(dlDir).filePath(QStringLiteral("sample_payload.bin"));
        QVERIFY(QFile::exists(dlPath));
        QFile dlVerify(dlPath);
        QVERIFY(dlVerify.open(QIODevice::ReadOnly));
        QCOMPARE(dlVerify.readAll(), fileContent);

        client.disconnectFromHost();

        // 5. Verify TOFU MITM detection rejects changed host identity fingerprint
        {
            cfg.trustHostFingerprint(cfg.deviceId(), QStringLiteral("00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF"));
            RemoteClientSession mitmClient;
            QSignalSpy mitmFailSpy(&mitmClient, &RemoteClientSession::authFailed);
            mitmClient.connectToHost(QStringLiteral("127.0.0.1"), port, pwd, sc);
            QVERIFY(mitmFailSpy.wait(4000));
            QVERIFY(mitmFailSpy.at(0).at(0).toString().contains(QStringLiteral("指纹已变更")));
            // Restore valid TOFU trust
            cfg.clearTrustedHosts();
        }

        server.stopListening();
    }

    void testMainWindowUiSmoke() {
        auto& cfg = AppSettings::instance();
        cfg.setHostEnabled(false); // Don't bind default port during UI smoke test
        cfg.setLanDiscoveryEnabled(false);
        cfg.setBackdropMode(BackdropMode::None); // Solid mode for crisp offscreen screenshot capture

        cfg.setThemeMode(ThemeMode::Dark);
        ui::FluentTheme::instance().refresh();

        ui::MainWindow win;
        win.resize(1120, 720);
        win.show();
        QTest::qWait(50);

        const QString snapDir = qEnvironmentVariable("NYANDESK_UI_SNAP_DIR");
        if (!snapDir.isEmpty()) {
            QDir().mkpath(snapDir);
            win.grab().save(snapDir + QStringLiteral("/home_dark.png"));

            win.selectPage(2); // Settings page
            QTest::qWait(30);
            win.grab().save(snapDir + QStringLiteral("/settings_dark.png"));

            cfg.setThemeMode(ThemeMode::Light);
            ui::FluentTheme::instance().refresh();
            win.selectPage(0); // Home light
            QTest::qWait(30);
            win.grab().save(snapDir + QStringLiteral("/home_light.png"));
        }

        // Verify all navigation pages render without error
        for (int p = 0; p < 4; ++p) {
            win.selectPage(p);
            QTest::qWait(15);
            QVERIFY(!win.grab().isNull());
        }

        // Restore sensible defaults
        cfg.setHostEnabled(true);
        cfg.setLanDiscoveryEnabled(true);
        cfg.setThemeMode(ThemeMode::System);
        cfg.setBackdropMode(BackdropMode::Mica);
    }

    void testReliableUdpHolePunchAndStream() {
        ReliableUdpChannel peerA, peerB;
        const uint16_t portA = peerA.localPort();
        const uint16_t portB = peerB.localPort();
        QVERIFY(portA > 0 && portB > 0);

        QSignalSpy spyA(&peerA, &ReliableUdpChannel::punchSucceeded);
        QSignalSpy spyB(&peerB, &ReliableUdpChannel::punchSucceeded);

        const QString token = QStringLiteral("0123456789abcdef0123456789abcdef");
        peerA.startPunching(token, ReliableUdpChannel::parseEndpoints({QStringLiteral("127.0.0.1:%1").arg(portB)}), 3000);
        peerB.startPunching(token, ReliableUdpChannel::parseEndpoints({QStringLiteral("127.0.0.1:%1").arg(portA)}), 3000);

        QTRY_VERIFY_WITH_TIMEOUT(spyA.count() >= 1 && spyB.count() >= 1, 3000);
        QVERIFY(peerA.isEstablished());
        QVERIFY(peerB.isEstablished());

        // Transfer 120 KB random payload bidirectionally over reliable ARQ UDP stream
        const QByteArray dataA2B = crypto::randomBytes(120 * 1024);
        const QByteArray dataB2A = crypto::randomBytes(120 * 1024);
        QByteArray recvAtB, recvAtA;
        connect(&peerB, &ReliableUdpChannel::dataReceived, this, [&recvAtB](const QByteArray& b) { recvAtB.append(b); });
        connect(&peerA, &ReliableUdpChannel::dataReceived, this, [&recvAtA](const QByteArray& b) { recvAtA.append(b); });

        QVERIFY(peerA.writeBytes(dataA2B));
        QVERIFY(peerB.writeBytes(dataB2A));

        QTRY_VERIFY_WITH_TIMEOUT(recvAtB.size() == dataA2B.size() && recvAtA.size() == dataB2A.size(), 6000);
        QCOMPARE(recvAtB, dataA2B);
        QCOMPARE(recvAtA, dataB2A);
        QVERIFY(peerA.cwnd() >= static_cast<uint32_t>(ReliableUdpChannel::kMinCwnd));
        QVERIFY(peerA.estimatedRttMs() >= 0);

        peerA.closeChannel();
        peerB.closeChannel();
    }

    static QByteArray testAdminHttpRequest(uint16_t adminPort,
                                           bool useTls,
                                           const QByteArray& method,
                                           const QByteArray& path,
                                           const QByteArray& bearer,
                                           const QByteArray& body) {
        QSslSocket s;
        if (useTls) {
            QObject::connect(&s, &QSslSocket::sslErrors, &s, [&s](const QList<QSslError>& errs) {
                s.ignoreSslErrors(errs);
            });
            s.connectToHostEncrypted(QStringLiteral("127.0.0.1"), adminPort);
            if (!s.waitForEncrypted(3000)) return {};
        } else {
            s.connectToHost(QStringLiteral("127.0.0.1"), adminPort);
            if (!s.waitForConnected(2000)) return {};
        }
        QByteArray req = method + " " + path + " HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n";
        if (!bearer.isEmpty()) req += "Authorization: Bearer " + bearer + "\r\n";
        if (!body.isEmpty()) {
            req += "Content-Type: application/json\r\nContent-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body;
        } else {
            req += "\r\n";
        }
        s.write(req);
        s.flush();
        QByteArray raw;
        while (s.waitForReadyRead(2000)) {
            raw += s.readAll();
        }
        const int idx = raw.indexOf("\r\n\r\n");
        return idx >= 0 ? raw.mid(idx + 4) : raw;
    }

    void testLiveRustServiceP2pAndRelayEndToEnd() {
        const QString rustExe = QStringLiteral("E:/Tools/Nyan-Desk/Nyan-Desk-Service/target/release/nyan-desk-service.exe");
        if (!QFile::exists(rustExe)) {
            QSKIP("Nyan-Desk-Service release binary not found");
        }

        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        const QString accountsPath = tempDir.filePath(QStringLiteral("accounts_e2e.json"));
        const uint16_t sigPort = 29528;
        const uint16_t stun2Port = 29529;
        const uint16_t relayPort = 29530;
        const uint16_t adminPort = 29531;

        QProcess serviceProc;
        serviceProc.start(rustExe, {
            QStringLiteral("--bind-addr"), QStringLiteral("127.0.0.1"),
            QStringLiteral("--signal-port"), QString::number(sigPort),
            QStringLiteral("--stun-primary-port"), QString::number(sigPort),
            QStringLiteral("--stun-secondary-port"), QString::number(stun2Port),
            QStringLiteral("--relay-port"), QString::number(relayPort),
            QStringLiteral("--metrics-bind"), QStringLiteral("127.0.0.1:%1").arg(adminPort),
            QStringLiteral("--accounts-file"), accountsPath,
            QStringLiteral("--admin-username"), QStringLiteral("rootadmin"),
            QStringLiteral("--admin-password"), QStringLiteral("AdminPass123")
        });
        QVERIFY2(serviceProc.waitForStarted(3000), "Failed to launch Rust nyan-desk-service.exe");
        auto stopService = qScopeGuard([&serviceProc]() {
            serviceProc.kill();
            serviceProc.waitForFinished(2000);
        });
        QTest::qWait(350);

        const QByteArray loginResp = testAdminHttpRequest(adminPort, false, "POST", "/api/admin/auth/login", {},
                                                          R"({"username":"rootadmin","password":"AdminPass123"})");
        const QByteArray adminToken = QJsonDocument::fromJson(loginResp).object().value(QStringLiteral("token")).toString().toUtf8();
        QVERIFY(!adminToken.isEmpty());
        QVERIFY(testAdminHttpRequest(adminPort, false, "POST", "/api/admin/accounts", adminToken,
                                     R"({"username":"e2euser","display_name":"E2E","password":"MemberPass123","enabled":true})")
                    .contains("\"ok\":true"));

        auto& cfg = AppSettings::instance();
        cfg.setHostEnabled(true);
        cfg.setRequireApproval(false);
        cfg.setCaptureBackend(CaptureBackend::ForceGdi);
        const QString pwd = cfg.regenerateTempPassword();

        RemoteHostServer hostServer;
        RendezvousClient hostRendezvous;
        hostRendezvous.setDeviceIdOverride(QStringLiteral("888111222"));
        hostRendezvous.configure(QStringLiteral("127.0.0.1"), sigPort, sigPort, stun2Port, relayPort);
        connect(&hostRendezvous, &RendezvousClient::incomingHostP2pChannel, &hostServer, &RemoteHostServer::attachIncomingP2pChannel);
        connect(&hostRendezvous, &RendezvousClient::incomingHostRelaySocket, &hostServer, &RemoteHostServer::attachIncomingRelaySocket);

        RendezvousClient clientRendezvous;
        clientRendezvous.setDeviceIdOverride(QStringLiteral("888333444"));
        clientRendezvous.configure(QStringLiteral("127.0.0.1"), sigPort, sigPort, stun2Port, relayPort);

        hostRendezvous.loginAccount(QStringLiteral("e2euser"), QStringLiteral("MemberPass123"));
        clientRendezvous.loginAccount(QStringLiteral("e2euser"), QStringLiteral("MemberPass123"));

        QTRY_VERIFY_WITH_TIMEOUT(hostRendezvous.isRegistered() && clientRendezvous.isRegistered(), 4000);
        QTRY_VERIFY_WITH_TIMEOUT(hostRendezvous.natType() == NatType::OpenOrCone && clientRendezvous.natType() == NatType::OpenOrCone, 3000);
        // Ensure both have reported STUN public UDP addr to Rust service
        hostRendezvous.sendHeartbeatNow();
        clientRendezvous.sendHeartbeatNow();
        QTest::qWait(150);

        SessionConfigMsg sc;
        sc.preferredCodec = VideoCodecType::TileDelta;
        sc.quality = QualityPreset::Smooth;
        sc.targetFps = 15;
        sc.audioEnabled = false;
        sc.clipboardEnabled = false;

        // 1. Real P2P UDP Hole Punching via Rust Service!
        {
            RemoteClientSession p2pClient;
            QSignalSpy authSpy(&p2pClient, &RemoteClientSession::connectedAndAuthenticated);
            QSignalSpy frameSpy(&p2pClient, &RemoteClientSession::frameReady);
            p2pClient.connectViaRendezvous(&clientRendezvous, QStringLiteral("888111222"), pwd, sc, true);

            QVERIFY2(authSpy.wait(6000), "P2P hole punch session failed to authenticate");
            QCOMPARE(p2pClient.transportLabel(), QStringLiteral("P2P 打洞"));
            QVERIFY2(frameSpy.wait(6000), "No video frame received over P2P UDP tunnel");
            p2pClient.disconnectFromHost();
        }

        // 2. Real TCP Relay Forwarding via Rust Service!
        {
            RemoteClientSession relayClient;
            QSignalSpy authSpy(&relayClient, &RemoteClientSession::connectedAndAuthenticated);
            QSignalSpy frameSpy(&relayClient, &RemoteClientSession::frameReady);
            relayClient.connectViaRendezvous(&clientRendezvous, QStringLiteral("888111222"), pwd, sc, false);

            QVERIFY2(authSpy.wait(6000), "Relay session failed to authenticate");
            QCOMPARE(relayClient.transportLabel(), QStringLiteral("中继转发"));
            QVERIFY2(frameSpy.wait(6000), "No video frame received over Rust TCP Relay");
            relayClient.disconnectFromHost();
        }

        clientRendezvous.stop();
        hostRendezvous.stop();
        hostServer.stopListening();
    }

    void testLiveRustServiceTlsSignaling() {
        const QString rustExe = QStringLiteral("E:/Tools/Nyan-Desk/Nyan-Desk-Service/target/release/nyan-desk-service.exe");
        if (!QFile::exists(rustExe)) {
            QSKIP("Nyan-Desk-Service release binary not found");
        }

        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        const QString accountsPath = tempDir.filePath(QStringLiteral("accounts_tls.json"));
        const uint16_t sigPort = 29628;
        const uint16_t stun2Port = 29629;
        const uint16_t relayPort = 29630;
        const uint16_t adminPort = 29631;

        QProcess serviceProc;
        serviceProc.start(rustExe, {
            QStringLiteral("--bind-addr"), QStringLiteral("127.0.0.1"),
            QStringLiteral("--signal-port"), QString::number(sigPort),
            QStringLiteral("--stun-primary-port"), QString::number(sigPort),
            QStringLiteral("--stun-secondary-port"), QString::number(stun2Port),
            QStringLiteral("--relay-port"), QString::number(relayPort),
            QStringLiteral("--metrics-bind"), QStringLiteral("127.0.0.1:%1").arg(adminPort),
            QStringLiteral("--accounts-file"), accountsPath,
            QStringLiteral("--admin-username"), QStringLiteral("rootadmin"),
            QStringLiteral("--admin-password"), QStringLiteral("AdminPass123"),
            QStringLiteral("--tls-self-signed")
        });
        QVERIFY2(serviceProc.waitForStarted(3000), "Failed to launch TLS Rust nyan-desk-service.exe");
        auto stopService = qScopeGuard([&serviceProc]() {
            serviceProc.kill();
            serviceProc.waitForFinished(2000);
        });
        QTest::qWait(400);

        const QByteArray loginResp = testAdminHttpRequest(adminPort, true, "POST", "/api/admin/auth/login", {},
                                                          R"({"username":"rootadmin","password":"AdminPass123"})");
        const QByteArray adminToken = QJsonDocument::fromJson(loginResp).object().value(QStringLiteral("token")).toString().toUtf8();
        QVERIFY2(!adminToken.isEmpty(), qPrintable(QString::fromUtf8(loginResp)));
        QVERIFY(testAdminHttpRequest(adminPort, true, "POST", "/api/admin/accounts", adminToken,
                                     R"({"username":"tlsuser","display_name":"TLS","password":"MemberPass123","enabled":true})")
                    .contains("\"ok\":true"));

        // 1. Connect via TLS (unpinned self-signed allowed) -> log in member & obtain server cert SHA-256 fingerprint
        RendezvousClient tlsClient;
        tlsClient.setDeviceIdOverride(QStringLiteral("777111222"));
        tlsClient.configure(QStringLiteral("127.0.0.1"), sigPort, sigPort, stun2Port, relayPort, true, {});
        QSignalSpy tokSpy(&tlsClient, &RendezvousClient::accountLoginResult);
        tlsClient.loginAccount(QStringLiteral("tlsuser"), QStringLiteral("MemberPass123"));
        QVERIFY2(tokSpy.wait(5000), "TLS member login failed");
        QCOMPARE(tokSpy.last().at(0).toBool(), true);
        const QString memberToken = tokSpy.last().at(3).toString();
        QTRY_VERIFY_WITH_TIMEOUT(tlsClient.isRegistered(), 5000);
        const QString serverFp = tlsClient.peerTlsFingerprint();
        QVERIFY2(serverFp.size() > 40, qPrintable(QStringLiteral("Expected SHA-256 TLS cert fingerprint, got: %1").arg(serverFp)));
        tlsClient.stop();

        // 2. Connect with exact pinned SHA-256 fingerprint + member token -> MUST succeed
        RendezvousClient pinnedOk;
        pinnedOk.setDeviceIdOverride(QStringLiteral("777333444"));
        pinnedOk.configure(QStringLiteral("127.0.0.1"), sigPort, sigPort, stun2Port, relayPort, true, serverFp, memberToken);
        pinnedOk.start();
        QTRY_VERIFY_WITH_TIMEOUT(pinnedOk.isRegistered(), 5000);
        pinnedOk.stop();

        // 3. Connect with wrong pinned SHA-256 fingerprint -> MUST be rejected
        RendezvousClient pinnedBad;
        pinnedBad.setDeviceIdOverride(QStringLiteral("777555666"));
        pinnedBad.configure(QStringLiteral("127.0.0.1"), sigPort, sigPort, stun2Port, relayPort, true,
                            QStringLiteral("00:00:00:00:00:00:00:00:00:00:00:00:00:00:00:00:00:00:00:00:00:00:00:00:00:00:00:00:00:00:00:00"),
                            memberToken);
        pinnedBad.start();
        QTest::qWait(800);
        QVERIFY(!pinnedBad.isRegistered());
        pinnedBad.stop();
    }

    void testAccountEntryVisibilityFollowsRelayConfig() {
        auto& cfg = AppSettings::instance();
        const bool origEnabled = cfg.serviceEnabled();
        const QString origHost = cfg.serviceHost();
        auto restore = qScopeGuard([&]() {
            cfg.setServiceEnabled(origEnabled);
            cfg.setServiceHost(origHost);
        });

        cfg.setServiceEnabled(false);
        cfg.setServiceHost(QStringLiteral("127.0.0.1"));

        ui::MainWindow win;
        // 1. Relay service disabled -> account entry MUST be hidden
        QVERIFY(!win.isAccountEntryVisible());

        // 2. Relay service enabled but host empty -> MUST stay hidden
        cfg.setServiceHost(QString());
        cfg.setServiceEnabled(true);
        QVERIFY(!win.isAccountEntryVisible());

        // 3. Relay service enabled AND host configured -> account entry MUST be visible
        cfg.setServiceHost(QStringLiteral("127.0.0.1"));
        QVERIFY(win.isAccountEntryVisible());

        // 4. Disable relay service again -> account entry MUST hide immediately
        cfg.setServiceEnabled(false);
        QVERIFY(!win.isAccountEntryVisible());
    }

    void testLiveRustServiceAccountLoginEnforcement() {
        const QString rustExe = QStringLiteral("E:/Tools/Nyan-Desk/Nyan-Desk-Service/target/release/nyan-desk-service.exe");
        if (!QFile::exists(rustExe)) {
            QSKIP("Nyan-Desk-Service release binary not found");
        }

        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        const QString accountsPath = tempDir.filePath(QStringLiteral("accounts.json"));
        const uint16_t sigPort = 29728;
        const uint16_t stun2Port = 29729;
        const uint16_t relayPort = 29730;
        const uint16_t adminPort = 29731;

        QProcess serviceProc;
        serviceProc.start(rustExe, {
            QStringLiteral("--bind-addr"), QStringLiteral("127.0.0.1"),
            QStringLiteral("--signal-port"), QString::number(sigPort),
            QStringLiteral("--stun-primary-port"), QString::number(sigPort),
            QStringLiteral("--stun-secondary-port"), QString::number(stun2Port),
            QStringLiteral("--relay-port"), QString::number(relayPort),
            QStringLiteral("--metrics-bind"), QStringLiteral("127.0.0.1:%1").arg(adminPort),
            QStringLiteral("--accounts-file"), accountsPath,
            QStringLiteral("--admin-username"), QStringLiteral("rootadmin"),
            QStringLiteral("--admin-password"), QStringLiteral("AdminPass123")
        });
        QVERIFY2(serviceProc.waitForStarted(3000), "Failed to launch Rust nyan-desk-service.exe");
        auto stopService = qScopeGuard([&serviceProc]() {
            serviceProc.kill();
            serviceProc.waitForFinished(2000);
        });
        QTest::qWait(400);

        // Admin logs in via Web API and creates member 'alice'
        const QByteArray loginResp = testAdminHttpRequest(adminPort, false, "POST", "/api/admin/auth/login", {},
                                                          R"({"username":"rootadmin","password":"AdminPass123"})");
        const QJsonObject loginObj = QJsonDocument::fromJson(loginResp).object();
        const QByteArray adminToken = loginObj.value(QStringLiteral("token")).toString().toUtf8();
        QVERIFY2(!adminToken.isEmpty(), qPrintable(QString::fromUtf8(loginResp)));

        const QByteArray createResp = testAdminHttpRequest(adminPort, false, "POST", "/api/admin/accounts", adminToken,
                                                           R"({"username":"alice","display_name":"爱丽丝","password":"AlicePass123","enabled":true})");
        QVERIFY2(createResp.contains("\"ok\":true"), qPrintable(QString::fromUtf8(createResp)));

        // 1. Client without login stays unregistered and prompts to sign in
        RendezvousClient client;
        client.setDeviceIdOverride(QStringLiteral("666111222"));
        client.configure(QStringLiteral("127.0.0.1"), sigPort, sigPort, stun2Port, relayPort);
        client.start();
        QVERIFY(!client.isRegistered());
        QVERIFY(client.statusText().contains(QStringLiteral("登录")));

        // 2. Admin account login on client MUST be rejected
        QSignalSpy loginSpy(&client, &RendezvousClient::accountLoginResult);
        client.loginAccount(QStringLiteral("rootadmin"), QStringLiteral("AdminPass123"));
        QVERIFY2(loginSpy.wait(4000), "Expected AccountLoginAck for admin attempt");
        QCOMPARE(loginSpy.last().at(0).toBool(), false);
        QVERIFY(loginSpy.last().at(4).toString().contains(QStringLiteral("管理员")));
        QVERIFY(!client.isRegistered());

        // 3. Member account login on client MUST succeed and auto-register device
        loginSpy.clear();
        client.loginAccount(QStringLiteral("alice"), QStringLiteral("AlicePass123"));
        QVERIFY2(loginSpy.wait(4000), "Expected AccountLoginAck for member alice");
        QCOMPARE(loginSpy.last().at(0).toBool(), true);
        QCOMPARE(loginSpy.last().at(1).toString(), QStringLiteral("alice"));
        QTRY_VERIFY_WITH_TIMEOUT(client.isRegistered(), 4000);
        QCOMPARE(client.loggedInUsername(), QStringLiteral("alice"));

        client.stop();
    }

    void testClientHelloSameAccountProofWireCompat() {
        ClientHelloMsg legacyMsg;
        legacyMsg.protocolVersion = kProtocolVersion;
        legacyMsg.clientName = QStringLiteral("LegacyClient");
        legacyMsg.deviceId = QStringLiteral("111222333");
        legacyMsg.clientEcdhPubKey = QByteArray(64, 'A');
        legacyMsg.clientNonce = QByteArray(32, 'B');
        legacyMsg.tempPasswordProof = QByteArray(32, 'C');
        legacyMsg.unattendedProof = QByteArray();

        const QByteArray legacyBytes = serializeClientHello(legacyMsg);
        ClientHelloMsg decodedLegacy;
        QVERIFY(deserializeClientHello(legacyBytes, decodedLegacy));
        QCOMPARE(decodedLegacy.clientName, legacyMsg.clientName);
        QVERIFY(decodedLegacy.sameAccountProof.isEmpty());

        ClientHelloMsg sameAcctMsg = legacyMsg;
        sameAcctMsg.tempPasswordProof.clear();
        sameAcctMsg.sameAccountProof = crypto::hashSameAccountToken(QStringLiteral("0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"));
        QCOMPARE(sameAcctMsg.sameAccountProof.size(), 32);

        const QByteArray sameAcctBytes = serializeClientHello(sameAcctMsg);
        ClientHelloMsg decodedSameAcct;
        QVERIFY(deserializeClientHello(sameAcctBytes, decodedSameAcct));
        QCOMPARE(decodedSameAcct.sameAccountProof, sameAcctMsg.sameAccountProof);
        QVERIFY(decodedSameAcct.tempPasswordProof.isEmpty());
    }

    void testLiveRustServiceSameAccountDiscoveryAndZeroAuthConnect() {
        const QString rustExe = QStringLiteral("E:/Tools/Nyan-Desk/Nyan-Desk-Service/target/release/nyan-desk-service.exe");
        if (!QFile::exists(rustExe)) {
            QSKIP("Nyan-Desk-Service release binary not found");
        }

        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        const QString accountsPath = tempDir.filePath(QStringLiteral("accounts_same_acct.json"));
        const uint16_t sigPort = 29828;
        const uint16_t stun2Port = 29829;
        const uint16_t relayPort = 29830;
        const uint16_t adminPort = 29831;

        QProcess serviceProc;
        serviceProc.start(rustExe, {
            QStringLiteral("--bind-addr"), QStringLiteral("127.0.0.1"),
            QStringLiteral("--signal-port"), QString::number(sigPort),
            QStringLiteral("--stun-primary-port"), QString::number(sigPort),
            QStringLiteral("--stun-secondary-port"), QString::number(stun2Port),
            QStringLiteral("--relay-port"), QString::number(relayPort),
            QStringLiteral("--metrics-bind"), QStringLiteral("127.0.0.1:%1").arg(adminPort),
            QStringLiteral("--accounts-file"), accountsPath,
            QStringLiteral("--admin-username"), QStringLiteral("rootadmin"),
            QStringLiteral("--admin-password"), QStringLiteral("AdminPass123")
        });
        QVERIFY2(serviceProc.waitForStarted(3000), "Failed to launch Rust nyan-desk-service.exe");
        auto stopService = qScopeGuard([&serviceProc]() {
            serviceProc.kill();
            serviceProc.waitForFinished(2000);
        });
        QTest::qWait(400);

        const QByteArray loginResp = testAdminHttpRequest(adminPort, false, "POST", "/api/admin/auth/login", {},
                                                          R"({"username":"rootadmin","password":"AdminPass123"})");
        const QByteArray adminToken = QJsonDocument::fromJson(loginResp).object().value(QStringLiteral("token")).toString().toUtf8();
        QVERIFY(!adminToken.isEmpty());
        QVERIFY(testAdminHttpRequest(adminPort, false, "POST", "/api/admin/accounts", adminToken,
                                     R"({"username":"same_alice","display_name":"Alice","password":"AlicePass123","enabled":true})")
                    .contains("\"ok\":true"));
        QVERIFY(testAdminHttpRequest(adminPort, false, "POST", "/api/admin/accounts", adminToken,
                                     R"({"username":"other_bob","display_name":"Bob","password":"BobPass123","enabled":true})")
                    .contains("\"ok\":true"));

        auto& cfg = AppSettings::instance();
        const bool origApproval = cfg.requireApproval();
        auto restoreApproval = qScopeGuard([&]() {
            cfg.setRequireApproval(origApproval);
        });
        cfg.setHostEnabled(true);
        // Enable manual approval to prove same-account direct connect bypasses BOTH password and approval popup!
        cfg.setRequireApproval(true);
        cfg.setCaptureBackend(CaptureBackend::ForceGdi);
        cfg.regenerateTempPassword();

        RemoteHostServer hostServer;
        QSignalSpy approvalSpy(&hostServer, &RemoteHostServer::approvalRequested);

        RendezvousClient hostRendezvous;
        hostRendezvous.setDeviceIdOverride(QStringLiteral("901111111"));
        hostRendezvous.configure(QStringLiteral("127.0.0.1"), sigPort, sigPort, stun2Port, relayPort);
        connect(&hostRendezvous, &RendezvousClient::incomingHostP2pChannel, &hostServer, &RemoteHostServer::attachIncomingP2pChannel);
        connect(&hostRendezvous, &RendezvousClient::incomingHostRelaySocket, &hostServer, &RemoteHostServer::attachIncomingRelaySocket);

        RendezvousClient aliceClient;
        aliceClient.setDeviceIdOverride(QStringLiteral("901222222"));
        aliceClient.configure(QStringLiteral("127.0.0.1"), sigPort, sigPort, stun2Port, relayPort);

        RendezvousClient bobClient;
        bobClient.setDeviceIdOverride(QStringLiteral("902333333"));
        bobClient.configure(QStringLiteral("127.0.0.1"), sigPort, sigPort, stun2Port, relayPort);

        hostRendezvous.loginAccount(QStringLiteral("same_alice"), QStringLiteral("AlicePass123"));
        QTRY_VERIFY_WITH_TIMEOUT(hostRendezvous.isRegistered(), 4000);

        aliceClient.loginAccount(QStringLiteral("same_alice"), QStringLiteral("AlicePass123"));
        QTRY_VERIFY_WITH_TIMEOUT(aliceClient.isRegistered(), 4000);

        bobClient.loginAccount(QStringLiteral("other_bob"), QStringLiteral("BobPass123"));
        QTRY_VERIFY_WITH_TIMEOUT(bobClient.isRegistered(), 4000);

        // 1. Verify account peer discovery & cross-account isolation
        QTRY_VERIFY_WITH_TIMEOUT(aliceClient.accountPeers().size() == 1, 3000);
        QCOMPARE(aliceClient.accountPeers().first().deviceId, QStringLiteral("901111111"));
        QVERIFY(aliceClient.accountPeers().first().hostEnabled);
        QVERIFY(aliceClient.isSameAccountPeer(QStringLiteral("901 111 111")));

        QTRY_VERIFY_WITH_TIMEOUT(hostRendezvous.accountPeers().size() == 1, 3000);
        QCOMPARE(hostRendezvous.accountPeers().first().deviceId, QStringLiteral("901222222"));
        QVERIFY(bobClient.accountPeers().isEmpty());
        QVERIFY(!bobClient.isSameAccountPeer(QStringLiteral("901111111")));

        QTRY_VERIFY_WITH_TIMEOUT(hostRendezvous.natType() == NatType::OpenOrCone && aliceClient.natType() == NatType::OpenOrCone, 3000);
        hostRendezvous.sendHeartbeatNow();
        aliceClient.sendHeartbeatNow();
        QTest::qWait(150);

        SessionConfigMsg sc;
        sc.preferredCodec = VideoCodecType::TileDelta;
        sc.quality = QualityPreset::Smooth;
        sc.targetFps = 15;
        sc.audioEnabled = false;
        sc.clipboardEnabled = false;

        // 2. Same-account P2P connect with EMPTY password -> MUST authenticate with zero approval prompts!
        {
            RemoteClientSession p2pSess;
            QSignalSpy authSpy(&p2pSess, &RemoteClientSession::connectedAndAuthenticated);
            p2pSess.connectViaRendezvous(&aliceClient, QStringLiteral("901111111"), QString{}, sc, true);
            QVERIFY2(authSpy.wait(6000), "Same-account passwordless P2P session failed to authenticate");
            QCOMPARE(p2pSess.transportLabel(), QStringLiteral("P2P 打洞"));
            QCOMPARE(approvalSpy.count(), 0);
            QSignalSpy listSpy(p2pSess.fileTransfer(), &FileTransferManager::remoteListReceived);
            p2pSess.fileTransfer()->requestRemoteList(tempDir.path());
            QVERIFY2(listSpy.wait(4000), "No encrypted RPC response received over same-account P2P tunnel");
            QVERIFY(listSpy.at(0).at(0).value<FileListResponseMsg>().ok);
            p2pSess.disconnectFromHost();
        }

        // 3. Same-account Relay connect with EMPTY password -> MUST authenticate with zero approval prompts!
        {
            RemoteClientSession relaySess;
            QSignalSpy authSpy(&relaySess, &RemoteClientSession::connectedAndAuthenticated);
            relaySess.connectViaRendezvous(&aliceClient, QStringLiteral("901111111"), QString{}, sc, false);
            QVERIFY2(authSpy.wait(6000), "Same-account passwordless Relay session failed to authenticate");
            QCOMPARE(relaySess.transportLabel(), QStringLiteral("中继转发"));
            QCOMPARE(approvalSpy.count(), 0);
            QSignalSpy listSpy(relaySess.fileTransfer(), &FileTransferManager::remoteListReceived);
            relaySess.fileTransfer()->requestRemoteList(tempDir.path());
            QVERIFY2(listSpy.wait(4000), "No encrypted RPC response received over same-account Relay tunnel");
            QVERIFY(listSpy.at(0).at(0).value<FileListResponseMsg>().ok);
            relaySess.disconnectFromHost();
        }

        // 4. Different-account (Bob -> Alice Host) with EMPTY password -> MUST be rejected!
        {
            RemoteClientSession bobSess;
            QSignalSpy failSpy(&bobSess, &RemoteClientSession::authFailed);
            QSignalSpy okSpy(&bobSess, &RemoteClientSession::connectedAndAuthenticated);
            bobSess.connectViaRendezvous(&bobClient, QStringLiteral("901111111"), QString{}, sc, false);
            QVERIFY2(failSpy.wait(6000), "Cross-account passwordless connect MUST be rejected");
            QCOMPARE(okSpy.count(), 0);
            QCOMPARE(approvalSpy.count(), 0);
            QVERIFY(failSpy.last().at(0).toString().contains(QStringLiteral("密码")));
            bobSess.disconnectFromHost();
        }

        // 5. Different-account (Bob -> Alice Host) with valid password still triggers manual approval!
        {
            RemoteClientSession bobPwdSess;
            QSignalSpy okSpy(&bobPwdSess, &RemoteClientSession::connectedAndAuthenticated);
            bobPwdSess.connectViaRendezvous(&bobClient, QStringLiteral("901111111"), cfg.tempPassword(), sc, false);
            QVERIFY2(approvalSpy.wait(6000), "Cross-account connect MUST still request manual approval when requireApproval=true");
            const uint64_t sid = approvalSpy.last().at(0).toULongLong();
            hostServer.respondToApproval(sid, true, cfg.defaultPermissions());
            QVERIFY2(okSpy.wait(4000), "Approved cross-account session should finish authenticating");
            bobPwdSess.disconnectFromHost();
        }

        bobClient.stop();
        aliceClient.stop();
        hostRendezvous.stop();
        hostServer.stopListening();
    }
};

QTEST_MAIN(CoreTests)
#include "CoreTests.moc"
