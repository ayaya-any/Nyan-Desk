#include "network/LanDiscovery.h"
#include "capture/ScreenCapture.h"
#include "core/AppSettings.h"
#include "network/ReliableUdpChannel.h"

#include <QDateTime>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkInterface>
#include <algorithm>

namespace nyandesk {

LanDiscovery::LanDiscovery(QObject* parent) : QObject(parent) {
    m_socket = new QUdpSocket(this);
    m_timer = new QTimer(this);
    m_timer->setInterval(3000);
    connect(m_socket, &QUdpSocket::readyRead, this, &LanDiscovery::onReadyRead);
    connect(m_timer, &QTimer::timeout, this, &LanDiscovery::onBroadcastTick);
}

LanDiscovery::~LanDiscovery() {
    blockSignals(true);
    stop();
}

void LanDiscovery::start() {
    if (m_running) return;
    if (!m_socket->bind(QHostAddress::AnyIPv4,
                        kLanDiscoveryPort,
                        QAbstractSocket::ShareAddress | QAbstractSocket::ReuseAddressHint)) {
        // Fallback: bind ephemeral port so we can still broadcast
        m_socket->bind(QHostAddress::AnyIPv4, 0);
    }
    m_running = true;
    m_timer->start();
    broadcastNow();
}

void LanDiscovery::stop() {
    if (!m_running) return;
    m_running = false;
    m_timer->stop();
    m_socket->close();
    m_peers.clear();
    emit peersUpdated({});
}

QStringList LanDiscovery::localIpv4Addresses() {
    QStringList result;
    const auto interfaces = QNetworkInterface::allInterfaces();
    for (const QNetworkInterface& iface : interfaces) {
        if (!(iface.flags() & QNetworkInterface::IsUp) ||
            !(iface.flags() & QNetworkInterface::IsRunning) ||
            (iface.flags() & QNetworkInterface::IsLoopBack)) {
            continue;
        }
        for (const QNetworkAddressEntry& entry : iface.addressEntries()) {
            const QHostAddress ip = entry.ip();
            if (ip.protocol() == QAbstractSocket::IPv4Protocol && !ip.isLoopback()) {
                const QString s = ip.toString();
                if (!s.startsWith(QStringLiteral("169.254."))) {
                    result.push_back(s);
                }
            }
        }
    }
    if (result.isEmpty()) {
        result.push_back(QStringLiteral("127.0.0.1"));
    }
    return result;
}

QStringList LanDiscovery::localIpAddresses() {
    QStringList ipv6List;
    QStringList ipv4List;
    const auto interfaces = QNetworkInterface::allInterfaces();
    for (const QNetworkInterface& iface : interfaces) {
        if (!(iface.flags() & QNetworkInterface::IsUp) ||
            !(iface.flags() & QNetworkInterface::IsRunning) ||
            (iface.flags() & QNetworkInterface::IsLoopBack)) {
            continue;
        }
        for (const QNetworkAddressEntry& entry : iface.addressEntries()) {
            const QHostAddress ip = entry.ip();
            if (ReliableUdpChannel::isGlobalUnicastIpv6(ip)) {
                const QString s = ip.toString();
                if (!ipv6List.contains(s)) {
                    ipv6List.push_back(s);
                }
            } else if (ip.protocol() == QAbstractSocket::IPv4Protocol && !ip.isLoopback()) {
                const QString s = ip.toString();
                if (!s.startsWith(QStringLiteral("169.254.")) && !ipv4List.contains(s)) {
                    ipv4List.push_back(s);
                }
            }
        }
    }

    QStringList result;
    result.append(ipv6List);
    result.append(ipv4List);
    if (result.isEmpty()) {
        result.push_back(QStringLiteral("127.0.0.1"));
    }
    return result;
}

void LanDiscovery::broadcastNow() {
    if (!m_running) return;
    auto& cfg = AppSettings::instance();

    QJsonObject obj;
    obj[QStringLiteral("magic")] = QStringLiteral("NyanDesk-LAN-v1");
    obj[QStringLiteral("deviceId")] = cfg.deviceId();
    obj[QStringLiteral("hostName")] = cfg.hostName();
    obj[QStringLiteral("listenPort")] = static_cast<int>(cfg.listenPort());
    obj[QStringLiteral("hostEnabled")] = cfg.hostEnabled();
    obj[QStringLiteral("monitorCount")] = static_cast<int>(enumerateMonitors().size());

    const QByteArray datagram = QJsonDocument(obj).toJson(QJsonDocument::Compact);

    m_socket->writeDatagram(datagram, QHostAddress::Broadcast, kLanDiscoveryPort);

    const auto interfaces = QNetworkInterface::allInterfaces();
    for (const QNetworkInterface& iface : interfaces) {
        if (!(iface.flags() & QNetworkInterface::IsUp) ||
            !(iface.flags() & QNetworkInterface::IsRunning) ||
            (iface.flags() & QNetworkInterface::IsLoopBack)) {
            continue;
        }
        for (const QNetworkAddressEntry& entry : iface.addressEntries()) {
            if (entry.ip().protocol() == QAbstractSocket::IPv4Protocol && !entry.broadcast().isNull()) {
                m_socket->writeDatagram(datagram, entry.broadcast(), kLanDiscoveryPort);
            }
        }
    }
}

void LanDiscovery::onBroadcastTick() {
    broadcastNow();

    // Prune stale peers older than 12 seconds
    const int64_t now = QDateTime::currentMSecsSinceEpoch();
    bool removed = false;
    for (auto it = m_peers.begin(); it != m_peers.end(); ) {
        if (now - it->lastSeenMs > 12000) {
            it = m_peers.erase(it);
            removed = true;
        } else {
            ++it;
        }
    }
    if (removed) {
        emit peersUpdated(peers());
    }
}

void LanDiscovery::onReadyRead() {
    const QString selfId = AppSettings::instance().deviceId();
    bool changed = false;

    while (m_socket->hasPendingDatagrams()) {
        QByteArray data;
        data.resize(static_cast<qsizetype>(m_socket->pendingDatagramSize()));
        QHostAddress sender;
        quint16 senderPort = 0;
        m_socket->readDatagram(data.data(), data.size(), &sender, &senderPort);

        const QJsonDocument doc = QJsonDocument::fromJson(data);
        if (!doc.isObject()) continue;
        const QJsonObject obj = doc.object();
        if (obj.value(QStringLiteral("magic")).toString() != QStringLiteral("NyanDesk-LAN-v1")) {
            continue;
        }

        const QString devId = obj.value(QStringLiteral("deviceId")).toString();
        if (devId.isEmpty()) continue;

        bool ok = false;
        const quint32 ipv4 = sender.toIPv4Address(&ok);
        const QString ipStr = ok ? QHostAddress(ipv4).toString() : sender.toString();

        DiscoveredPeer peer;
        peer.deviceId = devId;
        peer.hostName = obj.value(QStringLiteral("hostName")).toString(ipStr);
        peer.ipAddress = ipStr;
        peer.listenPort = static_cast<uint16_t>(obj.value(QStringLiteral("listenPort")).toInt(kDefaultListenPort));
        peer.hostEnabled = obj.value(QStringLiteral("hostEnabled")).toBool(true);
        peer.monitorCount = obj.value(QStringLiteral("monitorCount")).toInt(1);
        peer.lastSeenMs = QDateTime::currentMSecsSinceEpoch();
        peer.isSelf = (devId == selfId);

        const auto prev = m_peers.find(devId);
        if (prev == m_peers.end() ||
            prev->ipAddress != peer.ipAddress ||
            prev->listenPort != peer.listenPort ||
            prev->hostEnabled != peer.hostEnabled ||
            prev->hostName != peer.hostName) {
            changed = true;
        }
        m_peers.insert(devId, peer);
    }

    if (changed) {
        emit peersUpdated(peers());
    }
}

QVector<DiscoveredPeer> LanDiscovery::peers() const {
    QVector<DiscoveredPeer> list;
    list.reserve(m_peers.size());
    for (const auto& p : m_peers) {
        list.push_back(p);
    }
    std::sort(list.begin(), list.end(), [](const auto& a, const auto& b) {
        if (a.isSelf != b.isSelf) return a.isSelf < b.isSelf; // Remote peers first, self last
        return a.hostName.compare(b.hostName, Qt::CaseInsensitive) < 0;
    });
    return list;
}

} // namespace nyandesk
