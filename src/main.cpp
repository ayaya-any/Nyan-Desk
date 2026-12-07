#include "core/AppSettings.h"
#include "core/Logger.h"
#include "core/Protocol.h"
#include "network/LanDiscovery.h"
#include "network/RemoteClientSession.h"
#include "network/RendezvousClient.h"
#include "transfer/FileTransferManager.h"
#include "ui/MainWindow.h"
#include "ui/fluent/FluentTheme.h"

#include <QApplication>
#include <QDir>
#include <QStandardPaths>

int main(int argc, char* argv[]) {
    QGuiApplication::setHighDpiScaleFactorRoundingPolicy(Qt::HighDpiScaleFactorRoundingPolicy::PassThrough);

    QApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("Nyan-Desk"));
    app.setOrganizationName(QStringLiteral("NyanDesk"));
    app.setApplicationVersion(QStringLiteral(NYANDESK_VERSION_STRING));

    qRegisterMetaType<nyandesk::MsgType>("nyandesk::MsgType");
    qRegisterMetaType<nyandesk::NatType>("nyandesk::NatType");
    qRegisterMetaType<nyandesk::MonitorInfo>("nyandesk::MonitorInfo");
    qRegisterMetaType<QVector<nyandesk::MonitorInfo>>("QVector<nyandesk::MonitorInfo>");
    qRegisterMetaType<nyandesk::DiscoveredPeer>("nyandesk::DiscoveredPeer");
    qRegisterMetaType<QVector<nyandesk::DiscoveredPeer>>("QVector<nyandesk::DiscoveredPeer>");
    qRegisterMetaType<nyandesk::SessionStats>("nyandesk::SessionStats");
    qRegisterMetaType<nyandesk::FileListResponseMsg>("nyandesk::FileListResponseMsg");
    qRegisterMetaType<nyandesk::TransferTaskInfo>("nyandesk::TransferTaskInfo");

    const QString logPath = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) + QStringLiteral("/nyandesk.log");
    nyandesk::Logger::instance().init(logPath);
    NYAN_LOG_INFO("App", QStringLiteral("Starting Nyan-Desk v%1").arg(QStringLiteral(NYANDESK_VERSION_STRING)));

    nyandesk::AppSettings::instance().load();
    nyandesk::ui::FluentTheme::instance().refresh();
    app.setWindowIcon(nyandesk::ui::FluentTheme::brandIcon());

    nyandesk::ui::MainWindow mainWindow;
    mainWindow.show();

    return app.exec();
}
