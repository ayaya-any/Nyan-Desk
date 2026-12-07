#include "core/AppSettings.h"
#include "core/Crypto.h"

#include <QDir>
#include <QFile>
#include <QHostInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStandardPaths>
#include <algorithm>

namespace nyandesk {

AppSettings& AppSettings::instance() {
    static AppSettings inst;
    return inst;
}

AppSettings::AppSettings() {
    m_deviceId = generateDeviceId();
    m_tempPassword = generateRandomPassword(6);
    m_identityKey.generate();
}

QString AppSettings::configFilePath() const {
    const QString dir = QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation);
    QDir().mkpath(dir);
    return dir + QStringLiteral("/nyandesk_config.json");
}

QString AppSettings::generateDeviceId() {
    const QByteArray bytes = crypto::randomBytes(8);
    uint64_t val = 0;
    for (int i = 0; i < bytes.size(); ++i) {
        val = (val << 8) | static_cast<uint8_t>(bytes[i]);
    }
    const uint64_t idNum = 100000000ULL + (val % 900000000ULL);
    return QString::number(idNum);
}

QString AppSettings::generateRandomPassword(int length) {
    static constexpr char kCharset[] = "23456789ABCDEFGHJKLMNPQRSTUVWXYZ";
    constexpr int kCharsetLen = sizeof(kCharset) - 1;
    const QByteArray bytes = crypto::randomBytes(length);
    QString pwd;
    pwd.reserve(length);
    for (int i = 0; i < length; ++i) {
        const uint8_t b = static_cast<uint8_t>(bytes.at(i));
        pwd.append(QLatin1Char(kCharset[b % kCharsetLen]));
    }
    return pwd;
}

QString AppSettings::formattedDeviceId() const {
    if (m_deviceId.size() == 9) {
        return QStringLiteral("%1 %2 %3")
            .arg(m_deviceId.mid(0, 3), m_deviceId.mid(3, 3), m_deviceId.mid(6, 3));
    }
    return m_deviceId;
}

QString AppSettings::hostName() const {
    const QString h = QHostInfo::localHostName();
    return h.isEmpty() ? QStringLiteral("Windows-PC") : h;
}

void AppSettings::load() {
    QFile file(configFilePath());
    if (!file.exists() || !file.open(QIODevice::ReadOnly)) {
        save();
        return;
    }

    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll());
    if (!doc.isObject()) {
        return;
    }

    const QJsonObject root = doc.object();
    if (root.contains(QStringLiteral("deviceId"))) {
        const QString id = root.value(QStringLiteral("deviceId")).toString();
        if (id.size() >= 6) {
            m_deviceId = id;
        }
    }

    m_hostEnabled = root.value(QStringLiteral("hostEnabled")).toBool(true);
    m_listenPort = static_cast<uint16_t>(root.value(QStringLiteral("listenPort")).toInt(kDefaultListenPort));
    m_requireApproval = root.value(QStringLiteral("requireApproval")).toBool(false);

    m_unattendedSalt = QByteArray::fromHex(root.value(QStringLiteral("unattendedSalt")).toString().toLatin1());
    m_unattendedHash = QByteArray::fromHex(root.value(QStringLiteral("unattendedHash")).toString().toLatin1());

    const QJsonObject perms = root.value(QStringLiteral("permissions")).toObject();
    m_permissions.allowInput = perms.value(QStringLiteral("allowInput")).toBool(true);
    m_permissions.allowClipboard = perms.value(QStringLiteral("allowClipboard")).toBool(true);
    m_permissions.allowFileTransfer = perms.value(QStringLiteral("allowFileTransfer")).toBool(true);
    m_permissions.allowAudio = perms.value(QStringLiteral("allowAudio")).toBool(true);

    m_themeMode = static_cast<ThemeMode>(root.value(QStringLiteral("themeMode")).toInt(0));
    m_backdropMode = static_cast<BackdropMode>(root.value(QStringLiteral("backdropMode")).toInt(0));
    m_captureBackend = static_cast<CaptureBackend>(root.value(QStringLiteral("captureBackend")).toInt(0));
    m_preferredCodec = static_cast<VideoCodecType>(root.value(QStringLiteral("preferredCodec")).toInt(1));
    m_defaultQuality = static_cast<QualityPreset>(root.value(QStringLiteral("defaultQuality")).toInt(1));
    m_targetFps = static_cast<uint8_t>(std::clamp(root.value(QStringLiteral("targetFps")).toInt(30), 10, 60));
    m_audioEnabled = root.value(QStringLiteral("audioEnabled")).toBool(true);
    m_preferredAudioCodec = static_cast<AudioCodecType>(
        root.value(QStringLiteral("preferredAudioCodec")).toInt(static_cast<int>(AudioCodecType::Opus)));
    m_clipboardSyncEnabled = root.value(QStringLiteral("clipboardSyncEnabled")).toBool(true);
    m_lanDiscoveryEnabled = root.value(QStringLiteral("lanDiscoveryEnabled")).toBool(true);

    m_serviceEnabled = root.value(QStringLiteral("serviceEnabled")).toBool(false);
    m_serviceHost = root.value(QStringLiteral("serviceHost")).toString(QStringLiteral("127.0.0.1"));
    m_serviceSignalPort = static_cast<uint16_t>(root.value(QStringLiteral("serviceSignalPort")).toInt(19528));
    m_serviceStunSecondaryPort = static_cast<uint16_t>(root.value(QStringLiteral("serviceStunSecondaryPort")).toInt(19529));
    m_serviceRelayPort = static_cast<uint16_t>(root.value(QStringLiteral("serviceRelayPort")).toInt(19530));
    m_serviceAccessKey = root.value(QStringLiteral("serviceAccessKey")).toString();
    m_serviceUseTls = root.value(QStringLiteral("serviceUseTls")).toBool(false);
    m_serviceCertFingerprint = root.value(QStringLiteral("serviceCertFingerprint")).toString();
    m_preferP2pPunch = root.value(QStringLiteral("preferP2pPunch")).toBool(true);
    m_serviceAccountToken = root.value(QStringLiteral("serviceAccountToken")).toString();
    m_serviceAccountUsername = root.value(QStringLiteral("serviceAccountUsername")).toString();
    m_serviceAccountDisplayName = root.value(QStringLiteral("serviceAccountDisplayName")).toString();

    const QByteArray idBlob = QByteArray::fromHex(root.value(QStringLiteral("identityKeyBlob")).toString().toLatin1());
    if (idBlob.isEmpty() || !m_identityKey.importPrivateBlob(idBlob)) {
        m_identityKey.generate();
    }

    m_trustedHosts.clear();
    const QJsonObject trustObj = root.value(QStringLiteral("trustedHosts")).toObject();
    for (auto it = trustObj.begin(); it != trustObj.end(); ++it) {
        m_trustedHosts.insert(it.key(), it.value().toString());
    }

    m_connections.clear();
    const QJsonArray arr = root.value(QStringLiteral("connections")).toArray();
    for (const auto& v : arr) {
        const QJsonObject obj = v.toObject();
        ConnectionRecord rec;
        rec.host = obj.value(QStringLiteral("host")).toString();
        rec.port = static_cast<uint16_t>(obj.value(QStringLiteral("port")).toInt(kDefaultListenPort));
        rec.id = QStringLiteral("%1:%2").arg(rec.host).arg(rec.port);
        rec.alias = obj.value(QStringLiteral("alias")).toString();
        rec.deviceId = obj.value(QStringLiteral("deviceId")).toString();
        rec.favorite = obj.value(QStringLiteral("favorite")).toBool(false);
        rec.lastConnectedSecs = obj.value(QStringLiteral("lastConnectedSecs")).toInteger(0);
        if (!rec.host.isEmpty()) {
            m_connections.push_back(std::move(rec));
        }
    }
}

void AppSettings::save() {
    QJsonObject root;
    root[QStringLiteral("deviceId")] = m_deviceId;
    root[QStringLiteral("hostEnabled")] = m_hostEnabled;
    root[QStringLiteral("listenPort")] = static_cast<int>(m_listenPort);
    root[QStringLiteral("requireApproval")] = m_requireApproval;
    root[QStringLiteral("unattendedSalt")] = QString::fromLatin1(m_unattendedSalt.toHex());
    root[QStringLiteral("unattendedHash")] = QString::fromLatin1(m_unattendedHash.toHex());

    QJsonObject perms;
    perms[QStringLiteral("allowInput")] = m_permissions.allowInput;
    perms[QStringLiteral("allowClipboard")] = m_permissions.allowClipboard;
    perms[QStringLiteral("allowFileTransfer")] = m_permissions.allowFileTransfer;
    perms[QStringLiteral("allowAudio")] = m_permissions.allowAudio;
    root[QStringLiteral("permissions")] = perms;

    root[QStringLiteral("themeMode")] = static_cast<int>(m_themeMode);
    root[QStringLiteral("backdropMode")] = static_cast<int>(m_backdropMode);
    root[QStringLiteral("captureBackend")] = static_cast<int>(m_captureBackend);
    root[QStringLiteral("preferredCodec")] = static_cast<int>(m_preferredCodec);
    root[QStringLiteral("defaultQuality")] = static_cast<int>(m_defaultQuality);
    root[QStringLiteral("targetFps")] = static_cast<int>(m_targetFps);
    root[QStringLiteral("audioEnabled")] = m_audioEnabled;
    root[QStringLiteral("preferredAudioCodec")] = static_cast<int>(m_preferredAudioCodec);
    root[QStringLiteral("clipboardSyncEnabled")] = m_clipboardSyncEnabled;
    root[QStringLiteral("lanDiscoveryEnabled")] = m_lanDiscoveryEnabled;

    root[QStringLiteral("serviceEnabled")] = m_serviceEnabled;
    root[QStringLiteral("serviceHost")] = m_serviceHost;
    root[QStringLiteral("serviceSignalPort")] = static_cast<int>(m_serviceSignalPort);
    root[QStringLiteral("serviceStunSecondaryPort")] = static_cast<int>(m_serviceStunSecondaryPort);
    root[QStringLiteral("serviceRelayPort")] = static_cast<int>(m_serviceRelayPort);
    root[QStringLiteral("serviceAccessKey")] = m_serviceAccessKey;
    root[QStringLiteral("serviceUseTls")] = m_serviceUseTls;
    root[QStringLiteral("serviceCertFingerprint")] = m_serviceCertFingerprint;
    root[QStringLiteral("preferP2pPunch")] = m_preferP2pPunch;
    root[QStringLiteral("serviceAccountToken")] = m_serviceAccountToken;
    root[QStringLiteral("serviceAccountUsername")] = m_serviceAccountUsername;
    root[QStringLiteral("serviceAccountDisplayName")] = m_serviceAccountDisplayName;
    if (m_identityKey.isValid()) {
        root[QStringLiteral("identityKeyBlob")] = QString::fromLatin1(m_identityKey.exportPrivateBlob().toHex());
    }
    QJsonObject trustObj;
    for (auto it = m_trustedHosts.begin(); it != m_trustedHosts.end(); ++it) {
        trustObj[it.key()] = it.value();
    }
    root[QStringLiteral("trustedHosts")] = trustObj;

    QJsonArray arr;
    for (const auto& rec : m_connections) {
        QJsonObject obj;
        obj[QStringLiteral("host")] = rec.host;
        obj[QStringLiteral("port")] = static_cast<int>(rec.port);
        obj[QStringLiteral("alias")] = rec.alias;
        obj[QStringLiteral("deviceId")] = rec.deviceId;
        obj[QStringLiteral("favorite")] = rec.favorite;
        obj[QStringLiteral("lastConnectedSecs")] = static_cast<qint64>(rec.lastConnectedSecs);
        arr.append(obj);
    }
    root[QStringLiteral("connections")] = arr;

    QFile file(configFilePath());
    if (file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        file.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
    }
}

void AppSettings::setHostEnabled(bool enabled) {
    if (m_hostEnabled == enabled) return;
    m_hostEnabled = enabled;
    save();
    emit settingsChanged();
}

void AppSettings::setListenPort(uint16_t port) {
    if (m_listenPort == port || port == 0) return;
    m_listenPort = port;
    save();
    emit settingsChanged();
}

QString AppSettings::regenerateTempPassword() {
    m_tempPassword = generateRandomPassword(6);
    emit tempPasswordChanged(m_tempPassword);
    return m_tempPassword;
}

void AppSettings::setUnattendedPassword(const QString& plainPassword) {
    if (plainPassword.isEmpty()) {
        clearUnattendedPassword();
        return;
    }
    m_unattendedSalt = crypto::randomBytes(16);
    m_unattendedHash = crypto::hashPassword(plainPassword, m_unattendedSalt);
    save();
    emit settingsChanged();
}

void AppSettings::clearUnattendedPassword() {
    m_unattendedSalt.clear();
    m_unattendedHash.clear();
    save();
    emit settingsChanged();
}

void AppSettings::setRequireApproval(bool v) {
    if (m_requireApproval == v) return;
    m_requireApproval = v;
    save();
    emit settingsChanged();
}

void AppSettings::setDefaultPermissions(const SessionPermissions& perms) {
    m_permissions = perms;
    save();
    emit settingsChanged();
}

void AppSettings::setThemeMode(ThemeMode mode) {
    if (m_themeMode == mode) return;
    m_themeMode = mode;
    save();
    emit appearanceChanged();
}

void AppSettings::setBackdropMode(BackdropMode mode) {
    if (m_backdropMode == mode) return;
    m_backdropMode = mode;
    save();
    emit appearanceChanged();
}

void AppSettings::setCaptureBackend(CaptureBackend backend) {
    if (m_captureBackend == backend) return;
    m_captureBackend = backend;
    save();
    emit settingsChanged();
}

void AppSettings::setPreferredCodec(VideoCodecType codec) {
    if (m_preferredCodec == codec) return;
    m_preferredCodec = codec;
    save();
    emit settingsChanged();
}

void AppSettings::setDefaultQuality(QualityPreset quality) {
    if (m_defaultQuality == quality) return;
    m_defaultQuality = quality;
    save();
    emit settingsChanged();
}

void AppSettings::setTargetFps(uint8_t fps) {
    fps = static_cast<uint8_t>(std::clamp<int>(fps, 10, 60));
    if (m_targetFps == fps) return;
    m_targetFps = fps;
    save();
    emit settingsChanged();
}

void AppSettings::setAudioEnabled(bool enabled) {
    if (m_audioEnabled == enabled) return;
    m_audioEnabled = enabled;
    save();
    emit settingsChanged();
}

void AppSettings::setClipboardSyncEnabled(bool enabled) {
    if (m_clipboardSyncEnabled == enabled) return;
    m_clipboardSyncEnabled = enabled;
    save();
    emit settingsChanged();
}

void AppSettings::setLanDiscoveryEnabled(bool enabled) {
    if (m_lanDiscoveryEnabled == enabled) return;
    m_lanDiscoveryEnabled = enabled;
    save();
    emit settingsChanged();
}

void AppSettings::setServiceEnabled(bool enabled) {
    if (m_serviceEnabled == enabled) return;
    m_serviceEnabled = enabled;
    save();
    emit settingsChanged();
}

void AppSettings::setServiceHost(const QString& host) {
    const QString trimmed = host.trimmed();
    if (m_serviceHost == trimmed) return;
    m_serviceHost = trimmed;
    const bool cleared = !m_serviceAccountToken.isEmpty() || !m_serviceAccountUsername.isEmpty();
    m_serviceAccountToken.clear();
    m_serviceAccountUsername.clear();
    m_serviceAccountDisplayName.clear();
    save();
    if (cleared) emit accountSessionChanged();
    emit settingsChanged();
}

void AppSettings::setServiceSignalPort(uint16_t port) {
    if (m_serviceSignalPort == port || port == 0) return;
    m_serviceSignalPort = port;
    const bool cleared = !m_serviceAccountToken.isEmpty() || !m_serviceAccountUsername.isEmpty();
    m_serviceAccountToken.clear();
    m_serviceAccountUsername.clear();
    m_serviceAccountDisplayName.clear();
    save();
    if (cleared) emit accountSessionChanged();
    emit settingsChanged();
}

void AppSettings::setServiceStunSecondaryPort(uint16_t port) {
    if (m_serviceStunSecondaryPort == port) return;
    m_serviceStunSecondaryPort = port;
    save();
    emit settingsChanged();
}

void AppSettings::setServiceRelayPort(uint16_t port) {
    if (m_serviceRelayPort == port || port == 0) return;
    m_serviceRelayPort = port;
    save();
    emit settingsChanged();
}

void AppSettings::setServiceAccessKey(const QString& key) {
    if (m_serviceAccessKey == key) return;
    m_serviceAccessKey = key;
    save();
    emit settingsChanged();
}

void AppSettings::setPreferP2pPunch(bool prefer) {
    if (m_preferP2pPunch == prefer) return;
    m_preferP2pPunch = prefer;
    save();
    emit settingsChanged();
}

void AppSettings::setPreferredAudioCodec(AudioCodecType codec) {
    if (m_preferredAudioCodec == codec) return;
    m_preferredAudioCodec = codec;
    save();
    emit settingsChanged();
}

void AppSettings::setServiceUseTls(bool enabled) {
    if (m_serviceUseTls == enabled) return;
    m_serviceUseTls = enabled;
    save();
    emit settingsChanged();
}

void AppSettings::setServiceCertFingerprint(const QString& fp) {
    const QString norm = fp.trimmed().toUpper();
    if (m_serviceCertFingerprint == norm) return;
    m_serviceCertFingerprint = norm;
    save();
    emit settingsChanged();
}

void AppSettings::setServiceAccountSession(const QString& token, const QString& username, const QString& displayName) {
    const QString t = token.trimmed();
    const QString u = username.trimmed();
    const QString d = displayName.trimmed().isEmpty() ? u : displayName.trimmed();
    if (m_serviceAccountToken == t && m_serviceAccountUsername == u && m_serviceAccountDisplayName == d) {
        return;
    }
    m_serviceAccountToken = t;
    m_serviceAccountUsername = u;
    m_serviceAccountDisplayName = d;
    save();
    emit accountSessionChanged();
}

void AppSettings::clearServiceAccountSession() {
    if (m_serviceAccountToken.isEmpty() && m_serviceAccountUsername.isEmpty() && m_serviceAccountDisplayName.isEmpty()) {
        return;
    }
    m_serviceAccountToken.clear();
    m_serviceAccountUsername.clear();
    m_serviceAccountDisplayName.clear();
    save();
    emit accountSessionChanged();
}

QString AppSettings::trustedHostFingerprint(const QString& remoteDeviceId) const {
    return m_trustedHosts.value(remoteDeviceId.trimmed());
}

void AppSettings::trustHostFingerprint(const QString& remoteDeviceId, const QString& fingerprint) {
    const QString id = remoteDeviceId.trimmed();
    if (id.isEmpty() || fingerprint.isEmpty()) return;
    m_trustedHosts.insert(id, fingerprint);
    save();
}

void AppSettings::clearTrustedHosts() {
    m_trustedHosts.clear();
    save();
}

void AppSettings::upsertConnection(const QString& host, uint16_t port, const QString& alias, const QString& deviceId) {
    const QString key = QStringLiteral("%1:%2").arg(host.trimmed()).arg(port);
    const int64_t now = QDateTime::currentSecsSinceEpoch();

    for (auto& rec : m_connections) {
        if (rec.id == key) {
            rec.lastConnectedSecs = now;
            if (!alias.isEmpty() && rec.alias.isEmpty()) {
                rec.alias = alias;
            }
            if (!deviceId.isEmpty()) {
                rec.deviceId = deviceId;
            }
            std::sort(m_connections.begin(), m_connections.end(), [](const auto& a, const auto& b) {
                if (a.favorite != b.favorite) return a.favorite > b.favorite;
                return a.lastConnectedSecs > b.lastConnectedSecs;
            });
            save();
            emit connectionsChanged();
            return;
        }
    }

    ConnectionRecord rec;
    rec.id = key;
    rec.host = host.trimmed();
    rec.port = port;
    rec.alias = alias.isEmpty() ? rec.host : alias;
    rec.deviceId = deviceId;
    rec.lastConnectedSecs = now;
    m_connections.prepend(std::move(rec));

    if (m_connections.size() > 30) {
        m_connections.resize(30);
    }

    std::sort(m_connections.begin(), m_connections.end(), [](const auto& a, const auto& b) {
        if (a.favorite != b.favorite) return a.favorite > b.favorite;
        return a.lastConnectedSecs > b.lastConnectedSecs;
    });
    save();
    emit connectionsChanged();
}

void AppSettings::toggleFavorite(const QString& host, uint16_t port) {
    const QString key = QStringLiteral("%1:%2").arg(host.trimmed()).arg(port);
    for (auto& rec : m_connections) {
        if (rec.id == key) {
            rec.favorite = !rec.favorite;
            break;
        }
    }
    std::sort(m_connections.begin(), m_connections.end(), [](const auto& a, const auto& b) {
        if (a.favorite != b.favorite) return a.favorite > b.favorite;
        return a.lastConnectedSecs > b.lastConnectedSecs;
    });
    save();
    emit connectionsChanged();
}

void AppSettings::renameConnection(const QString& host, uint16_t port, const QString& newAlias) {
    const QString key = QStringLiteral("%1:%2").arg(host.trimmed()).arg(port);
    for (auto& rec : m_connections) {
        if (rec.id == key) {
            rec.alias = newAlias.trimmed();
            break;
        }
    }
    save();
    emit connectionsChanged();
}

void AppSettings::removeConnection(const QString& host, uint16_t port) {
    const QString key = QStringLiteral("%1:%2").arg(host.trimmed()).arg(port);
    m_connections.erase(std::remove_if(m_connections.begin(), m_connections.end(), [&](const auto& r) {
        return r.id == key;
    }), m_connections.end());
    save();
    emit connectionsChanged();
}

} // namespace nyandesk
