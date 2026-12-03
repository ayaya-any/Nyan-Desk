#include "capture/ScreenCapture.h"
#include "codec/AudioCodec.h"
#include "codec/MfH264Codec.h"
#include "codec/TileDeltaCodec.h"
#include "core/AppSettings.h"
#include "core/Crypto.h"
#include "core/Protocol.h"
#include "network/RemoteClientSession.h"
#include "network/RemoteHostServer.h"
#include "ui/MainWindow.h"
#include "ui/fluent/FluentTheme.h"

#include <QDir>
#include <QFile>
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

    void testProtocolRoundTrip() {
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
};

QTEST_MAIN(CoreTests)
#include "CoreTests.moc"
