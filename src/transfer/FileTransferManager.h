#pragma once

#include "core/Protocol.h"

#include <QCryptographicHash>
#include <QFile>
#include <QHash>
#include <QObject>
#include <QTimer>
#include <functional>
#include <memory>

namespace nyandesk {

enum class TransferDirection {
    Upload,   // Local -> Remote
    Download, // Remote -> Local
};

enum class TransferState {
    Pending,
    Active,
    Completed,
    Failed,
    Cancelled,
};

struct TransferTaskInfo {
    uint32_t transferId = 0;
    TransferDirection direction = TransferDirection::Upload;
    TransferState state = TransferState::Pending;
    QString fileName;
    QString localPath;
    QString remotePath;
    int64_t totalBytes = 0;
    int64_t transferredBytes = 0;
    double speedBytesPerSec = 0.0;
    QString message;
};

class FileTransferManager : public QObject {
    Q_OBJECT
public:
    using SendCallback = std::function<bool(MsgType, const QByteArray&)>;

    explicit FileTransferManager(SendCallback sendCb, QObject* parent = nullptr);
    ~FileTransferManager() override;

    void setAllowIncomingOps(bool allow) { m_allowIncomingOps = allow; }
    void setDefaultIncomingDir(const QString& dir) { m_defaultIncomingDir = dir; }

    // Client-side commands
    uint32_t requestRemoteList(const QString& remotePath);
    uint32_t requestRemoteMkdir(const QString& parentPath, const QString& folderName);
    uint32_t startUpload(const QString& localFilePath, const QString& remoteDir);
    uint32_t startDownload(const QString& remoteFilePath, const QString& localSaveDir);
    void cancelTransfer(uint32_t transferId);

    // Handle any incoming File* protocol message
    void handleMessage(MsgType type, const QByteArray& payload);

    // Local filesystem listing helper
    static FileListResponseMsg listLocalDirectory(const QString& path, uint32_t requestId = 0);

    QVector<TransferTaskInfo> tasks() const;

signals:
    void remoteListReceived(const nyandesk::FileListResponseMsg& resp);
    void remoteMkdirResult(uint32_t requestId, bool ok, const QString& error);
    void transferUpdated(const nyandesk::TransferTaskInfo& info);
    void transferFinished(uint32_t transferId, bool ok, const QString& message);

private slots:
    void pumpOutgoingChunks();

private:
    struct OutgoingTransfer {
        TransferTaskInfo info;
        std::unique_ptr<QFile> file;
        std::unique_ptr<QCryptographicHash> hasher;
        int64_t startMs = 0;
        bool readyToSend = false;
    };

    struct IncomingTransfer {
        TransferTaskInfo info;
        QString tempPath;
        QString finalPath;
        std::unique_ptr<QFile> file;
        std::unique_ptr<QCryptographicHash> hasher;
        int64_t startMs = 0;
    };

    void handleFileListRequest(const QByteArray& payload);
    void handleFileMkdirRequest(const QByteArray& payload);
    void handleOffer(const QByteArray& payload);
    void handleAccept(const QByteArray& payload);
    void handleChunk(const QByteArray& payload);
    void handleComplete(const QByteArray& payload);
    void handleCancel(const QByteArray& payload);

    QString uniqueTargetPath(const QString& dir, const QString& fileName) const;

    SendCallback m_send;
    bool m_allowIncomingOps = true;
    QString m_defaultIncomingDir;
    uint32_t m_nextRequestId = 1;
    uint32_t m_nextTransferId = 1;

    QHash<uint32_t, std::shared_ptr<OutgoingTransfer>> m_outgoing;
    QHash<uint32_t, std::shared_ptr<IncomingTransfer>> m_incoming;
    QHash<uint32_t, TransferTaskInfo> m_finishedTasks;
    QTimer* m_pumpTimer = nullptr;
};

} // namespace nyandesk
