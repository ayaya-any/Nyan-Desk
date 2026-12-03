#include "transfer/FileTransferManager.h"
#include "core/Logger.h"

#include <QDataStream>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QIODevice>
#include <QStandardPaths>
#include <algorithm>

namespace nyandesk {

FileTransferManager::FileTransferManager(SendCallback sendCb, QObject* parent)
    : QObject(parent), m_send(std::move(sendCb)) {
    m_defaultIncomingDir = QStandardPaths::writableLocation(QStandardPaths::DesktopLocation);
    if (m_defaultIncomingDir.isEmpty()) {
        m_defaultIncomingDir = QDir::homePath();
    }

    m_pumpTimer = new QTimer(this);
    m_pumpTimer->setInterval(8);
    connect(m_pumpTimer, &QTimer::timeout, this, &FileTransferManager::pumpOutgoingChunks);
}

FileTransferManager::~FileTransferManager() {
    m_pumpTimer->stop();
    m_outgoing.clear();
    for (auto& in : m_incoming) {
        if (in && in->file) {
            in->file->close();
        }
    }
    m_incoming.clear();
}

FileListResponseMsg FileTransferManager::listLocalDirectory(const QString& path, uint32_t requestId) {
    FileListResponseMsg resp;
    resp.requestId = requestId;
    const QString cleaned = QDir::cleanPath(path.trimmed());

    if (path.trimmed().isEmpty()) {
        resp.currentPath.clear();
        resp.parentPath.clear();
        const QFileInfoList drives = QDir::drives();
        for (const QFileInfo& d : drives) {
            RemoteFileEntry entry;
            entry.name = d.absoluteFilePath();
            entry.fullPath = d.absoluteFilePath();
            entry.isDir = true;
            entry.size = 0;
            entry.modifiedSecs = 0;
            resp.entries.push_back(std::move(entry));
        }
        resp.ok = true;
        return resp;
    }

    QDir dir(cleaned);
    if (!dir.exists()) {
        resp.ok = false;
        resp.error = QStringLiteral("目录不存在: %1").arg(cleaned);
        return resp;
    }

    resp.currentPath = QDir::toNativeSeparators(dir.absolutePath());
    QDir parentDir = dir;
    if (parentDir.cdUp()) {
        resp.parentPath = QDir::toNativeSeparators(parentDir.absolutePath());
    } else {
        resp.parentPath.clear(); // Go back to drive root list
    }

    const QFileInfoList list = dir.entryInfoList(QDir::Dirs | QDir::Files | QDir::NoDotAndDotDot,
                                                 QDir::DirsFirst | QDir::IgnoreCase | QDir::Name);
    resp.entries.reserve(list.size());
    for (const QFileInfo& fi : list) {
        RemoteFileEntry entry;
        entry.name = fi.fileName();
        entry.fullPath = QDir::toNativeSeparators(fi.absoluteFilePath());
        entry.isDir = fi.isDir();
        entry.size = fi.isDir() ? 0 : fi.size();
        entry.modifiedSecs = fi.lastModified().toSecsSinceEpoch();
        resp.entries.push_back(std::move(entry));
    }

    resp.ok = true;
    return resp;
}

uint32_t FileTransferManager::requestRemoteList(const QString& remotePath) {
    const uint32_t reqId = m_nextRequestId++;
    QByteArray buf;
    QDataStream ds(&buf, QIODevice::WriteOnly);
    ds.setVersion(QDataStream::Qt_6_0);
    ds.setByteOrder(QDataStream::BigEndian);
    ds << reqId << remotePath;
    if (m_send) {
        m_send(MsgType::FileListRequest, buf);
    }
    return reqId;
}

uint32_t FileTransferManager::requestRemoteMkdir(const QString& parentPath, const QString& folderName) {
    const uint32_t reqId = m_nextRequestId++;
    QByteArray buf;
    QDataStream ds(&buf, QIODevice::WriteOnly);
    ds.setVersion(QDataStream::Qt_6_0);
    ds.setByteOrder(QDataStream::BigEndian);
    ds << reqId << parentPath << folderName;
    if (m_send) {
        m_send(MsgType::FileMkdirRequest, buf);
    }
    return reqId;
}

uint32_t FileTransferManager::startUpload(const QString& localFilePath, const QString& remoteDir) {
    QFileInfo fi(localFilePath);
    if (!fi.exists() || !fi.isFile()) {
        return 0;
    }

    auto file = std::make_unique<QFile>(localFilePath);
    if (!file->open(QIODevice::ReadOnly)) {
        return 0;
    }

    const uint32_t tid = m_nextTransferId++;
    auto out = std::make_shared<OutgoingTransfer>();
    out->info.transferId = tid;
    out->info.direction = TransferDirection::Upload;
    out->info.state = TransferState::Pending;
    out->info.fileName = fi.fileName();
    out->info.localPath = QDir::toNativeSeparators(fi.absoluteFilePath());
    out->info.remotePath = remoteDir;
    out->info.totalBytes = fi.size();
    out->info.message = QStringLiteral("等待对方接收...");
    out->file = std::move(file);
    out->hasher = std::make_unique<QCryptographicHash>(QCryptographicHash::Sha256);
    out->startMs = QDateTime::currentMSecsSinceEpoch();
    m_outgoing.insert(tid, out);

    FileTransferOfferMsg offer;
    offer.transferId = tid;
    offer.isDownloadRequest = false;
    offer.remotePath = remoteDir;
    offer.fileName = fi.fileName();
    offer.fileSize = fi.size();
    if (m_send) {
        m_send(MsgType::FileTransferOffer, serializeFileTransferOffer(offer));
    }

    emit transferUpdated(out->info);
    return tid;
}

uint32_t FileTransferManager::startDownload(const QString& remoteFilePath, const QString& localSaveDir) {
    QFileInfo rfi(remoteFilePath);
    const QString fileName = rfi.fileName();
    if (fileName.isEmpty()) {
        return 0;
    }

    const QString saveDir = localSaveDir.isEmpty() ? m_defaultIncomingDir : localSaveDir;
    QDir().mkpath(saveDir);

    const uint32_t tid = m_nextTransferId++;
    auto in = std::make_shared<IncomingTransfer>();
    in->info.transferId = tid;
    in->info.direction = TransferDirection::Download;
    in->info.state = TransferState::Pending;
    in->info.fileName = fileName;
    in->info.remotePath = remoteFilePath;
    in->finalPath = uniqueTargetPath(saveDir, fileName);
    in->tempPath = in->finalPath + QStringLiteral(".nyanpart");
    in->info.localPath = QDir::toNativeSeparators(in->finalPath);
    in->info.message = QStringLiteral("正在请求下载...");
    in->hasher = std::make_unique<QCryptographicHash>(QCryptographicHash::Sha256);
    in->startMs = QDateTime::currentMSecsSinceEpoch();
    m_incoming.insert(tid, in);

    FileTransferOfferMsg offer;
    offer.transferId = tid;
    offer.isDownloadRequest = true;
    offer.remotePath = remoteFilePath;
    offer.fileName = fileName;
    offer.fileSize = 0;
    if (m_send) {
        m_send(MsgType::FileTransferOffer, serializeFileTransferOffer(offer));
    }

    emit transferUpdated(in->info);
    return tid;
}

void FileTransferManager::cancelTransfer(uint32_t transferId) {
    bool existed = false;
    if (auto it = m_outgoing.find(transferId); it != m_outgoing.end()) {
        auto task = it.value();
        if (task->file) task->file->close();
        task->info.state = TransferState::Cancelled;
        task->info.message = QStringLiteral("已取消");
        m_finishedTasks.insert(transferId, task->info);
        m_outgoing.erase(it);
        emit transferUpdated(task->info);
        emit transferFinished(transferId, false, task->info.message);
        existed = true;
    }
    if (auto it = m_incoming.find(transferId); it != m_incoming.end()) {
        auto task = it.value();
        if (task->file) task->file->close();
        QFile::remove(task->tempPath);
        task->info.state = TransferState::Cancelled;
        task->info.message = QStringLiteral("已取消");
        m_finishedTasks.insert(transferId, task->info);
        m_incoming.erase(it);
        emit transferUpdated(task->info);
        emit transferFinished(transferId, false, task->info.message);
        existed = true;
    }
    if (existed && m_send) {
        FileTransferCancelMsg msg;
        msg.transferId = transferId;
        msg.reason = QStringLiteral("用户取消传输");
        m_send(MsgType::FileTransferCancel, serializeFileTransferCancel(msg));
    }
}

void FileTransferManager::handleMessage(MsgType type, const QByteArray& payload) {
    switch (type) {
        case MsgType::FileListRequest:
            handleFileListRequest(payload);
            break;
        case MsgType::FileListResponse: {
            FileListResponseMsg resp;
            if (deserializeFileListResponse(payload, resp)) {
                emit remoteListReceived(resp);
            }
            break;
        }
        case MsgType::FileMkdirRequest:
            handleFileMkdirRequest(payload);
            break;
        case MsgType::FileMkdirResponse: {
            QDataStream ds(payload);
            ds.setVersion(QDataStream::Qt_6_0);
            ds.setByteOrder(QDataStream::BigEndian);
            uint32_t reqId = 0;
            bool ok = false;
            QString err;
            ds >> reqId >> ok >> err;
            if (ds.status() == QDataStream::Ok) {
                emit remoteMkdirResult(reqId, ok, err);
            }
            break;
        }
        case MsgType::FileTransferOffer:
            handleOffer(payload);
            break;
        case MsgType::FileTransferAccept:
            handleAccept(payload);
            break;
        case MsgType::FileTransferChunk:
            handleChunk(payload);
            break;
        case MsgType::FileTransferComplete:
            handleComplete(payload);
            break;
        case MsgType::FileTransferCancel:
            handleCancel(payload);
            break;
        default:
            break;
    }
}

void FileTransferManager::handleFileListRequest(const QByteArray& payload) {
    QDataStream ds(payload);
    ds.setVersion(QDataStream::Qt_6_0);
    ds.setByteOrder(QDataStream::BigEndian);
    uint32_t reqId = 0;
    QString path;
    ds >> reqId >> path;
    if (ds.status() != QDataStream::Ok) return;

    FileListResponseMsg resp;
    if (!m_allowIncomingOps) {
        resp.requestId = reqId;
        resp.ok = false;
        resp.error = QStringLiteral("被控端未开启文件传输权限");
    } else {
        resp = listLocalDirectory(path, reqId);
    }

    if (m_send) {
        m_send(MsgType::FileListResponse, serializeFileListResponse(resp));
    }
}

void FileTransferManager::handleFileMkdirRequest(const QByteArray& payload) {
    QDataStream ds(payload);
    ds.setVersion(QDataStream::Qt_6_0);
    ds.setByteOrder(QDataStream::BigEndian);
    uint32_t reqId = 0;
    QString parentPath, folderName;
    ds >> reqId >> parentPath >> folderName;
    if (ds.status() != QDataStream::Ok) return;

    bool ok = false;
    QString err;
    if (!m_allowIncomingOps) {
        err = QStringLiteral("被控端未开启文件传输权限");
    } else if (folderName.trimmed().isEmpty() || folderName.contains(QLatin1Char('/')) || folderName.contains(QLatin1Char('\\'))) {
        err = QStringLiteral("非法文件夹名称");
    } else {
        QDir dir(parentPath);
        ok = dir.exists() && dir.mkdir(folderName.trimmed());
        if (!ok) {
            err = QStringLiteral("无法创建文件夹");
        }
    }

    QByteArray out;
    QDataStream outDs(&out, QIODevice::WriteOnly);
    outDs.setVersion(QDataStream::Qt_6_0);
    outDs.setByteOrder(QDataStream::BigEndian);
    outDs << reqId << ok << err;
    if (m_send) {
        m_send(MsgType::FileMkdirResponse, out);
    }
}

void FileTransferManager::handleOffer(const QByteArray& payload) {
    FileTransferOfferMsg offer;
    if (!deserializeFileTransferOffer(payload, offer)) return;

    FileTransferAcceptMsg reply;
    reply.transferId = offer.transferId;

    if (!m_allowIncomingOps) {
        reply.accepted = false;
        reply.error = QStringLiteral("对方未允许文件传输");
        if (m_send) m_send(MsgType::FileTransferAccept, serializeFileTransferAccept(reply));
        return;
    }

    if (offer.isDownloadRequest) {
        // Peer wants to download a file from us -> prepare an OutgoingTransfer
        QFileInfo fi(offer.remotePath);
        if (!fi.exists() || !fi.isFile()) {
            reply.accepted = false;
            reply.error = QStringLiteral("文件不存在");
            if (m_send) m_send(MsgType::FileTransferAccept, serializeFileTransferAccept(reply));
            return;
        }
        auto file = std::make_unique<QFile>(fi.absoluteFilePath());
        if (!file->open(QIODevice::ReadOnly)) {
            reply.accepted = false;
            reply.error = QStringLiteral("无法读取文件");
            if (m_send) m_send(MsgType::FileTransferAccept, serializeFileTransferAccept(reply));
            return;
        }

        auto out = std::make_shared<OutgoingTransfer>();
        out->info.transferId = offer.transferId;
        out->info.direction = TransferDirection::Upload;
        out->info.state = TransferState::Active;
        out->info.fileName = fi.fileName();
        out->info.localPath = fi.absoluteFilePath();
        out->info.remotePath = offer.remotePath;
        out->info.totalBytes = fi.size();
        out->info.message = QStringLiteral("传输中...");
        out->file = std::move(file);
        out->hasher = std::make_unique<QCryptographicHash>(QCryptographicHash::Sha256);
        out->startMs = QDateTime::currentMSecsSinceEpoch();
        out->readyToSend = true;
        m_outgoing.insert(offer.transferId, out);

        reply.accepted = true;
        reply.resolvedPath = fi.absoluteFilePath();
        reply.fileSize = fi.size();
        if (m_send) m_send(MsgType::FileTransferAccept, serializeFileTransferAccept(reply));
        if (!m_pumpTimer->isActive()) m_pumpTimer->start();
        return;
    }

    // Peer wants to upload a file to us -> prepare an IncomingTransfer
    const QString targetDir = offer.remotePath.trimmed().isEmpty() ? m_defaultIncomingDir : offer.remotePath.trimmed();
    QDir().mkpath(targetDir);
    const QString cleanName = QFileInfo(offer.fileName).fileName();
    if (cleanName.isEmpty()) {
        reply.accepted = false;
        reply.error = QStringLiteral("无效文件名");
        if (m_send) m_send(MsgType::FileTransferAccept, serializeFileTransferAccept(reply));
        return;
    }

    const QString finalPath = uniqueTargetPath(targetDir, cleanName);
    const QString tempPath = finalPath + QStringLiteral(".nyanpart");
    auto file = std::make_unique<QFile>(tempPath);
    if (!file->open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        reply.accepted = false;
        reply.error = QStringLiteral("无法创建目标文件");
        if (m_send) m_send(MsgType::FileTransferAccept, serializeFileTransferAccept(reply));
        return;
    }

    auto in = std::make_shared<IncomingTransfer>();
    in->info.transferId = offer.transferId;
    in->info.direction = TransferDirection::Download;
    in->info.state = TransferState::Active;
    in->info.fileName = cleanName;
    in->finalPath = finalPath;
    in->tempPath = tempPath;
    in->info.localPath = QDir::toNativeSeparators(finalPath);
    in->info.totalBytes = offer.fileSize;
    in->info.message = QStringLiteral("正在接收...");
    in->file = std::move(file);
    in->hasher = std::make_unique<QCryptographicHash>(QCryptographicHash::Sha256);
    in->startMs = QDateTime::currentMSecsSinceEpoch();
    m_incoming.insert(offer.transferId, in);

    reply.accepted = true;
    reply.resolvedPath = QDir::toNativeSeparators(finalPath);
    reply.fileSize = offer.fileSize;
    if (m_send) m_send(MsgType::FileTransferAccept, serializeFileTransferAccept(reply));
    emit transferUpdated(in->info);
}

void FileTransferManager::handleAccept(const QByteArray& payload) {
    FileTransferAcceptMsg acc;
    if (!deserializeFileTransferAccept(payload, acc)) return;

    // Upload accepted?
    if (auto it = m_outgoing.find(acc.transferId); it != m_outgoing.end()) {
        auto out = it.value();
        if (!acc.accepted) {
            out->info.state = TransferState::Failed;
            out->info.message = acc.error.isEmpty() ? QStringLiteral("对方拒绝接收") : acc.error;
            if (out->file) out->file->close();
            m_finishedTasks.insert(acc.transferId, out->info);
            m_outgoing.erase(it);
            emit transferUpdated(out->info);
            emit transferFinished(acc.transferId, false, out->info.message);
            return;
        }
        out->info.remotePath = acc.resolvedPath;
        out->info.state = TransferState::Active;
        out->info.message = QStringLiteral("上传中...");
        out->startMs = QDateTime::currentMSecsSinceEpoch();
        out->readyToSend = true;
        emit transferUpdated(out->info);
        if (!m_pumpTimer->isActive()) m_pumpTimer->start();
        return;
    }

    // Download request accepted?
    if (auto it = m_incoming.find(acc.transferId); it != m_incoming.end()) {
        auto in = it.value();
        if (!acc.accepted) {
            in->info.state = TransferState::Failed;
            in->info.message = acc.error.isEmpty() ? QStringLiteral("无法下载文件") : acc.error;
            m_finishedTasks.insert(acc.transferId, in->info);
            m_incoming.erase(it);
            emit transferUpdated(in->info);
            emit transferFinished(acc.transferId, false, in->info.message);
            return;
        }
        in->info.totalBytes = acc.fileSize;
        in->file = std::make_unique<QFile>(in->tempPath);
        if (!in->file->open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            in->info.state = TransferState::Failed;
            in->info.message = QStringLiteral("本地无法写入文件");
            m_finishedTasks.insert(acc.transferId, in->info);
            m_incoming.erase(it);
            emit transferUpdated(in->info);
            emit transferFinished(acc.transferId, false, in->info.message);
            cancelTransfer(acc.transferId);
            return;
        }
        in->info.state = TransferState::Active;
        in->info.message = QStringLiteral("下载中...");
        in->startMs = QDateTime::currentMSecsSinceEpoch();
        emit transferUpdated(in->info);
    }
}

void FileTransferManager::handleChunk(const QByteArray& payload) {
    FileTransferChunkMsg chunk;
    if (!deserializeFileTransferChunk(payload, chunk)) return;

    auto it = m_incoming.find(chunk.transferId);
    if (it == m_incoming.end()) return;

    auto in = it.value();
    if (!in->file || !in->file->isOpen()) return;

    const qint64 written = in->file->write(chunk.data);
    if (written != chunk.data.size()) {
        in->file->close();
        QFile::remove(in->tempPath);
        in->info.state = TransferState::Failed;
        in->info.message = QStringLiteral("磁盘写入失败");
        m_finishedTasks.insert(chunk.transferId, in->info);
        m_incoming.erase(it);
        emit transferUpdated(in->info);
        emit transferFinished(chunk.transferId, false, in->info.message);
        return;
    }

    in->hasher->addData(chunk.data);
    in->info.transferredBytes += written;
    const double elapsed = std::max(0.05, static_cast<double>(QDateTime::currentMSecsSinceEpoch() - in->startMs) / 1000.0);
    in->info.speedBytesPerSec = static_cast<double>(in->info.transferredBytes) / elapsed;
    emit transferUpdated(in->info);
}

void FileTransferManager::handleComplete(const QByteArray& payload) {
    FileTransferCompleteMsg msg;
    if (!deserializeFileTransferComplete(payload, msg)) return;

    // 1. Incoming side receives sender's completion + SHA-256 -> verify, commit, and send ACK back
    if (auto it = m_incoming.find(msg.transferId); it != m_incoming.end()) {
        auto in = it.value();
        if (in->file) {
            in->file->flush();
            in->file->close();
        }

        const QByteArray computedHash = in->hasher->result();
        const bool hashOk = msg.ok && (msg.sha256.isEmpty() || msg.sha256 == computedHash);

        if (hashOk) {
            if (QFile::exists(in->finalPath)) {
                QFile::remove(in->finalPath);
            }
            if (QFile::rename(in->tempPath, in->finalPath)) {
                in->info.state = TransferState::Completed;
                in->info.transferredBytes = in->info.totalBytes;
                in->info.message = QStringLiteral("已完成 · %1").arg(in->info.localPath);
            } else {
                in->info.state = TransferState::Failed;
                in->info.message = QStringLiteral("重命名目标文件失败");
            }
        } else {
            QFile::remove(in->tempPath);
            in->info.state = TransferState::Failed;
            in->info.message = msg.error.isEmpty() ? QStringLiteral("SHA-256 校验失败") : msg.error;
        }

        const bool ok = (in->info.state == TransferState::Completed);
        const QString resultMsg = in->info.message;
        m_finishedTasks.insert(msg.transferId, in->info);
        m_incoming.erase(it);

        // Send end-to-end delivery ACK back to sender
        if (m_send) {
            FileTransferCompleteMsg ack;
            ack.transferId = msg.transferId;
            ack.ok = ok;
            ack.error = ok ? QString{} : resultMsg;
            m_send(MsgType::FileTransferComplete, serializeFileTransferComplete(ack));
        }

        emit transferUpdated(in->info);
        emit transferFinished(msg.transferId, ok, resultMsg);
        return;
    }

    // 2. Outgoing side receives receiver's persistence & SHA-256 ACK
    if (auto it = m_outgoing.find(msg.transferId); it != m_outgoing.end()) {
        auto out = it.value();
        if (out->file && out->file->isOpen()) {
            out->file->close();
        }
        out->info.state = msg.ok ? TransferState::Completed : TransferState::Failed;
        out->info.transferredBytes = msg.ok ? out->info.totalBytes : out->info.transferredBytes;
        out->info.message = msg.ok ? QStringLiteral("传输完成（已校验）")
                                   : (msg.error.isEmpty() ? QStringLiteral("远端校验失败") : msg.error);
        const QString resultMsg = out->info.message;
        m_finishedTasks.insert(msg.transferId, out->info);
        m_outgoing.erase(it);
        emit transferUpdated(out->info);
        emit transferFinished(msg.transferId, msg.ok, resultMsg);
    }
}

void FileTransferManager::handleCancel(const QByteArray& payload) {
    FileTransferCancelMsg msg;
    if (!deserializeFileTransferCancel(payload, msg)) return;

    if (auto it = m_outgoing.find(msg.transferId); it != m_outgoing.end()) {
        auto out = it.value();
        if (out->file) out->file->close();
        out->info.state = TransferState::Cancelled;
        out->info.message = msg.reason.isEmpty() ? QStringLiteral("对方取消传输") : msg.reason;
        m_finishedTasks.insert(msg.transferId, out->info);
        m_outgoing.erase(it);
        emit transferUpdated(out->info);
        emit transferFinished(msg.transferId, false, out->info.message);
    }
    if (auto it = m_incoming.find(msg.transferId); it != m_incoming.end()) {
        auto in = it.value();
        if (in->file) in->file->close();
        QFile::remove(in->tempPath);
        in->info.state = TransferState::Cancelled;
        in->info.message = msg.reason.isEmpty() ? QStringLiteral("对方取消传输") : msg.reason;
        m_finishedTasks.insert(msg.transferId, in->info);
        m_incoming.erase(it);
        emit transferUpdated(in->info);
        emit transferFinished(msg.transferId, false, in->info.message);
    }
}

void FileTransferManager::pumpOutgoingChunks() {
    if (m_outgoing.isEmpty()) {
        m_pumpTimer->stop();
        return;
    }

    const QList<uint32_t> ids = m_outgoing.keys();
    bool anyActive = false;

    for (uint32_t tid : ids) {
        auto it = m_outgoing.find(tid);
        if (it == m_outgoing.end()) continue;
        auto out = it.value();
        if (!out->readyToSend) continue;
        anyActive = true;

        // Send up to 4 chunks (256 KB) per tick per transfer so UI and video remain smooth
        for (int burst = 0; burst < 4; ++burst) {
            const int64_t offset = out->file->pos();
            QByteArray data = out->file->read(kFileChunkSize);
            if (!data.isEmpty()) {
                out->hasher->addData(data);
                FileTransferChunkMsg chunk;
                chunk.transferId = tid;
                chunk.offset = offset;
                chunk.data = std::move(data);
                if (!m_send || !m_send(MsgType::FileTransferChunk, serializeFileTransferChunk(chunk))) {
                    out->info.state = TransferState::Failed;
                    out->info.message = QStringLiteral("网络发送中断");
                    out->file->close();
                    m_finishedTasks.insert(tid, out->info);
                    m_outgoing.erase(it);
                    emit transferUpdated(out->info);
                    emit transferFinished(tid, false, out->info.message);
                    break;
                }

                out->info.transferredBytes = out->file->pos();
                const double elapsed = std::max(0.05, static_cast<double>(QDateTime::currentMSecsSinceEpoch() - out->startMs) / 1000.0);
                out->info.speedBytesPerSec = static_cast<double>(out->info.transferredBytes) / elapsed;
                emit transferUpdated(out->info);
            }

            if (out->file->atEnd()) {
                FileTransferCompleteMsg done;
                done.transferId = tid;
                done.ok = true;
                done.sha256 = out->hasher->result();
                if (m_send) {
                    m_send(MsgType::FileTransferComplete, serializeFileTransferComplete(done));
                }
                out->file->close();
                out->readyToSend = false; // Wait for receiver SHA-256 persistence ACK
                out->info.transferredBytes = out->info.totalBytes;
                out->info.message = QStringLiteral("等待远端校验落盘...");
                emit transferUpdated(out->info);
                break;
            }
        }
    }

    if (!anyActive && m_outgoing.isEmpty()) {
        m_pumpTimer->stop();
    }
}

QString FileTransferManager::uniqueTargetPath(const QString& dir, const QString& fileName) const {
    QDir d(dir);
    QString candidate = d.filePath(fileName);
    if (!QFileInfo::exists(candidate)) {
        return candidate;
    }
    QFileInfo fi(fileName);
    const QString base = fi.completeBaseName();
    const QString ext = fi.suffix();
    for (int i = 1; i < 1000; ++i) {
        const QString name = ext.isEmpty()
                                 ? QStringLiteral("%1 (%2)").arg(base).arg(i)
                                 : QStringLiteral("%1 (%2).%3").arg(base).arg(i).arg(ext);
        candidate = d.filePath(name);
        if (!QFileInfo::exists(candidate)) {
            return candidate;
        }
    }
    return d.filePath(fileName);
}

QVector<TransferTaskInfo> FileTransferManager::tasks() const {
    QVector<TransferTaskInfo> list;
    for (const auto& t : m_outgoing) list.push_back(t->info);
    for (const auto& t : m_incoming) list.push_back(t->info);
    for (const auto& t : m_finishedTasks) list.push_back(t);
    std::sort(list.begin(), list.end(), [](const auto& a, const auto& b) {
        return a.transferId > b.transferId;
    });
    return list;
}

} // namespace nyandesk
