#pragma once

#include "transfer/FileTransferManager.h"
#include "ui/fluent/FluentWidgets.h"

#include <QDialog>
#include <QHash>
#include <QLabel>
#include <QProgressBar>
#include <QTableWidget>

namespace nyandesk::ui {

class FileTransferDialog : public QDialog {
    Q_OBJECT
public:
    explicit FileTransferDialog(FileTransferManager* manager, const QString& remoteHostName, QWidget* parent = nullptr);

    void refreshRemote();
    void queueLocalUploads(const QStringList& localPaths);

protected:
    void paintEvent(QPaintEvent* event) override;
    void showEvent(QShowEvent* event) override;
    void dragEnterEvent(QDragEnterEvent* event) override;
    void dropEvent(QDropEvent* event) override;

private slots:
    void onRemoteListReceived(const nyandesk::FileListResponseMsg& resp);
    void onTransferUpdated(const nyandesk::TransferTaskInfo& info);
    void onTransferFinished(uint32_t transferId, bool ok, const QString& message);

private:
    void loadLocalDir(const QString& path);
    void populateTable(QTableWidget* table, const QVector<RemoteFileEntry>& entries);
    void uploadSelectedLocal();
    void downloadSelectedRemote();
    void createRemoteFolder();
    static QString formatBytes(int64_t bytes);

    FileTransferManager* m_manager = nullptr;
    QString m_localPath;
    QString m_localParent;
    QString m_remotePath;
    QString m_remoteParent;

    FluentLineEdit* m_localPathEdit = nullptr;
    FluentLineEdit* m_remotePathEdit = nullptr;
    QTableWidget* m_localTable = nullptr;
    QTableWidget* m_remoteTable = nullptr;
    QTableWidget* m_transferTable = nullptr;
    QHash<uint32_t, int> m_transferRows;
};

} // namespace nyandesk::ui
