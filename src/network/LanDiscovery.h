#pragma once

#include "core/Protocol.h"

#include <QHash>
#include <QObject>
#include <QTimer>
#include <QUdpSocket>
#include <QVector>

namespace nyandesk {

struct DiscoveredPeer {
    QString deviceId;
    QString hostName;
    QString ipAddress;
    uint16_t listenPort = kDefaultListenPort;
    bool hostEnabled = true;
    int monitorCount = 1;
    int64_t lastSeenMs = 0;
    bool isSelf = false;
};

class LanDiscovery : public QObject {
    Q_OBJECT
public:
    explicit LanDiscovery(QObject* parent = nullptr);
    ~LanDiscovery() override;

    void start();
    void stop();
    void broadcastNow();

    QVector<DiscoveredPeer> peers() const;
    static QStringList localIpv4Addresses();
    // Global unicast IPv6 (2000::/3) listed first, followed by local IPv4 addresses
    static QStringList localIpAddresses();

signals:
    void peersUpdated(const QVector<nyandesk::DiscoveredPeer>& peers);

private slots:
    void onReadyRead();
    void onBroadcastTick();

private:
    QUdpSocket* m_socket = nullptr;
    QTimer* m_timer = nullptr;
    QHash<QString, DiscoveredPeer> m_peers;
    bool m_running = false;
};

} // namespace nyandesk
