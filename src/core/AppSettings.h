#pragma once

#include "core/Crypto.h"
#include "core/Protocol.h"

#include <QDateTime>
#include <QMap>
#include <QObject>
#include <QString>
#include <QVector>

namespace nyandesk {

enum class ThemeMode {
    System = 0,
    Light  = 1,
    Dark   = 2,
};

enum class BackdropMode {
    Mica    = 0,
    MicaAlt = 1,
    Acrylic = 2,
    None    = 3,
};

enum class CaptureBackend {
    AutoDxgi = 0,
    ForceGdi = 1,
};

struct ConnectionRecord {
    QString id; // Unique key: host:port
    QString alias;
    QString host;
    uint16_t port = kDefaultListenPort;
    QString deviceId;
    bool favorite = false;
    int64_t lastConnectedSecs = 0;
};

class AppSettings : public QObject {
    Q_OBJECT
public:
    static AppSettings& instance();

    void load();
    void save();

    // Device identity & ECDSA-P256 long-term signing key (anti-MITM TOFU)
    QString deviceId() const { return m_deviceId; }
    QString formattedDeviceId() const;
    QString hostName() const;
    QByteArray hostIdentityPublicKey() const { return m_identityKey.publicKey(); }
    QString hostIdentityFingerprint() const { return m_identityKey.fingerprint(); }
    QByteArray signHostIdentityChallenge(const QByteArray& hash32) const { return m_identityKey.signHash(hash32); }

    // TOFU trusted host identity fingerprints (deviceId -> SHA-256 fingerprint)
    QString trustedHostFingerprint(const QString& remoteDeviceId) const;
    void trustHostFingerprint(const QString& remoteDeviceId, const QString& fingerprint);
    void clearTrustedHosts();

    // Host listening & security
    bool hostEnabled() const { return m_hostEnabled; }
    void setHostEnabled(bool enabled);

    uint16_t listenPort() const { return m_listenPort; }
    void setListenPort(uint16_t port);

    QString tempPassword() const { return m_tempPassword; }
    QString regenerateTempPassword();

    bool hasUnattendedPassword() const { return !m_unattendedHash.isEmpty(); }
    QByteArray unattendedSalt() const { return m_unattendedSalt; }
    QByteArray unattendedHash() const { return m_unattendedHash; }
    void setUnattendedPassword(const QString& plainPassword);
    void clearUnattendedPassword();

    bool requireApproval() const { return m_requireApproval; }
    void setRequireApproval(bool v);

    SessionPermissions defaultPermissions() const { return m_permissions; }
    void setDefaultPermissions(const SessionPermissions& perms);

    // Appearance
    ThemeMode themeMode() const { return m_themeMode; }
    void setThemeMode(ThemeMode mode);

    BackdropMode backdropMode() const { return m_backdropMode; }
    void setBackdropMode(BackdropMode mode);

    // Video / Audio / Peripherals
    CaptureBackend captureBackend() const { return m_captureBackend; }
    void setCaptureBackend(CaptureBackend backend);

    VideoCodecType preferredCodec() const { return m_preferredCodec; }
    void setPreferredCodec(VideoCodecType codec);

    QualityPreset defaultQuality() const { return m_defaultQuality; }
    void setDefaultQuality(QualityPreset quality);

    uint8_t targetFps() const { return m_targetFps; }
    void setTargetFps(uint8_t fps);

    bool audioEnabled() const { return m_audioEnabled; }
    void setAudioEnabled(bool enabled);

    AudioCodecType preferredAudioCodec() const { return m_preferredAudioCodec; }
    void setPreferredAudioCodec(AudioCodecType codec);

    bool clipboardSyncEnabled() const { return m_clipboardSyncEnabled; }
    void setClipboardSyncEnabled(bool enabled);

    bool lanDiscoveryEnabled() const { return m_lanDiscoveryEnabled; }
    void setLanDiscoveryEnabled(bool enabled);

    // Relay & Hole-Punching Service (Nyan-Desk-Service)
    bool serviceEnabled() const { return m_serviceEnabled; }
    void setServiceEnabled(bool enabled);

    QString serviceHost() const { return m_serviceHost; }
    void setServiceHost(const QString& host);

    uint16_t serviceSignalPort() const { return m_serviceSignalPort; }
    void setServiceSignalPort(uint16_t port);

    uint16_t serviceStunSecondaryPort() const { return m_serviceStunSecondaryPort; }
    void setServiceStunSecondaryPort(uint16_t port);

    uint16_t serviceRelayPort() const { return m_serviceRelayPort; }
    void setServiceRelayPort(uint16_t port);

    QString serviceAccessKey() const { return m_serviceAccessKey; }
    void setServiceAccessKey(const QString& key);

    bool serviceUseTls() const { return m_serviceUseTls; }
    void setServiceUseTls(bool enabled);

    QString serviceCertFingerprint() const { return m_serviceCertFingerprint; }
    void setServiceCertFingerprint(const QString& fp);

    bool preferP2pPunch() const { return m_preferP2pPunch; }
    void setPreferP2pPunch(bool prefer);

    bool hasRelayServiceConfigured() const { return m_serviceEnabled && !m_serviceHost.trimmed().isEmpty(); }

    // Relay Service Member Account session (only active when Relay Service is configured)
    QString serviceAccountToken() const { return m_serviceAccountToken; }
    QString serviceAccountUsername() const { return m_serviceAccountUsername; }
    QString serviceAccountDisplayName() const { return m_serviceAccountDisplayName; }
    bool hasServiceAccountSession() const { return !m_serviceAccountToken.isEmpty(); }
    void setServiceAccountSession(const QString& token, const QString& username, const QString& displayName);
    void clearServiceAccountSession();

    // Connection history & favorites
    QVector<ConnectionRecord> connections() const { return m_connections; }
    void upsertConnection(const QString& host, uint16_t port, const QString& alias = {}, const QString& deviceId = {});
    void toggleFavorite(const QString& host, uint16_t port);
    void renameConnection(const QString& host, uint16_t port, const QString& newAlias);
    void removeConnection(const QString& host, uint16_t port);

signals:
    void settingsChanged();
    void appearanceChanged();
    void connectionsChanged();
    void tempPasswordChanged(const QString& newPassword);
    void accountSessionChanged();

private:
    AppSettings();
    QString configFilePath() const;
    static QString generateDeviceId();
    static QString generateRandomPassword(int length = 6);

    QString m_deviceId;
    bool m_hostEnabled = true;
    uint16_t m_listenPort = kDefaultListenPort;
    QString m_tempPassword;
    QByteArray m_unattendedSalt;
    QByteArray m_unattendedHash;
    bool m_requireApproval = false;
    SessionPermissions m_permissions;

    ThemeMode m_themeMode = ThemeMode::System;
    BackdropMode m_backdropMode = BackdropMode::Mica;

    CaptureBackend m_captureBackend = CaptureBackend::AutoDxgi;
    VideoCodecType m_preferredCodec = VideoCodecType::H264;
    QualityPreset m_defaultQuality = QualityPreset::Balanced;
    uint8_t m_targetFps = 30;
    bool m_audioEnabled = true;
    AudioCodecType m_preferredAudioCodec = AudioCodecType::Opus;
    bool m_clipboardSyncEnabled = true;
    bool m_lanDiscoveryEnabled = true;

    bool m_serviceEnabled = false;
    QString m_serviceHost = QStringLiteral("127.0.0.1");
    uint16_t m_serviceSignalPort = 19528;
    uint16_t m_serviceStunSecondaryPort = 19529;
    uint16_t m_serviceRelayPort = 19530;
    QString m_serviceAccessKey;
    bool m_serviceUseTls = false;
    QString m_serviceCertFingerprint;
    bool m_preferP2pPunch = true;
    QString m_serviceAccountToken;
    QString m_serviceAccountUsername;
    QString m_serviceAccountDisplayName;

    crypto::EcdsaIdentityKeyPair m_identityKey;
    QMap<QString, QString> m_trustedHosts;
    QVector<ConnectionRecord> m_connections;
};

} // namespace nyandesk
