#include "core/Protocol.h"

#include <QDataStream>
#include <QIODevice>

namespace nyandesk {

namespace {

void initStream(QDataStream& ds) {
    ds.setVersion(QDataStream::Qt_6_0);
    ds.setByteOrder(QDataStream::BigEndian);
}

void writeMonitor(QDataStream& ds, const MonitorInfo& m) {
    ds << m.index << m.name << m.x << m.y << m.width << m.height << m.isPrimary << m.dpiScale;
}

void readMonitor(QDataStream& ds, MonitorInfo& m) {
    ds >> m.index >> m.name >> m.x >> m.y >> m.width >> m.height >> m.isPrimary >> m.dpiScale;
}

} // namespace

QByteArray serializeServerHello(const ServerHelloMsg& msg) {
    QByteArray buf;
    QDataStream ds(&buf, QIODevice::WriteOnly); initStream(ds);
    ds << msg.protocolVersion << msg.hostName << msg.deviceId
       << msg.serverEcdhPubKey << msg.serverNonce
       << msg.unattendedSalt << msg.hasUnattendedPassword;
    return buf;
}

bool deserializeServerHello(const QByteArray& data, ServerHelloMsg& out) {
    QDataStream ds(data); initStream(ds);
    ds >> out.protocolVersion >> out.hostName >> out.deviceId
       >> out.serverEcdhPubKey >> out.serverNonce
       >> out.unattendedSalt >> out.hasUnattendedPassword;
    return ds.status() == QDataStream::Ok;
}

QByteArray serializeClientHello(const ClientHelloMsg& msg) {
    QByteArray buf;
    QDataStream ds(&buf, QIODevice::WriteOnly); initStream(ds);
    ds << msg.protocolVersion << msg.clientName << msg.deviceId
       << msg.clientEcdhPubKey << msg.clientNonce
       << msg.tempPasswordProof << msg.unattendedProof;
    return buf;
}

bool deserializeClientHello(const QByteArray& data, ClientHelloMsg& out) {
    QDataStream ds(data); initStream(ds);
    ds >> out.protocolVersion >> out.clientName >> out.deviceId
       >> out.clientEcdhPubKey >> out.clientNonce
       >> out.tempPasswordProof >> out.unattendedProof;
    return ds.status() == QDataStream::Ok;
}

QByteArray serializeAuthResult(const AuthResultMsg& msg) {
    QByteArray buf;
    QDataStream ds(&buf, QIODevice::WriteOnly); initStream(ds);
    ds << msg.accepted << msg.errorMessage
       << msg.permissions.allowInput
       << msg.permissions.allowClipboard
       << msg.permissions.allowFileTransfer
       << msg.permissions.allowAudio
       << msg.activeMonitor
       << static_cast<uint32_t>(msg.monitors.size());
    for (const auto& m : msg.monitors) {
        writeMonitor(ds, m);
    }
    return buf;
}

bool deserializeAuthResult(const QByteArray& data, AuthResultMsg& out) {
    QDataStream ds(data); initStream(ds);
    uint32_t count = 0;
    ds >> out.accepted >> out.errorMessage
       >> out.permissions.allowInput
       >> out.permissions.allowClipboard
       >> out.permissions.allowFileTransfer
       >> out.permissions.allowAudio
       >> out.activeMonitor
       >> count;
    if (ds.status() != QDataStream::Ok || count > 32) {
        return false;
    }
    out.monitors.clear();
    out.monitors.reserve(static_cast<qsizetype>(count));
    for (uint32_t i = 0; i < count; ++i) {
        MonitorInfo m;
        readMonitor(ds, m);
        out.monitors.push_back(m);
    }
    return ds.status() == QDataStream::Ok;
}

QByteArray serializeSessionConfig(const SessionConfigMsg& msg) {
    QByteArray buf;
    QDataStream ds(&buf, QIODevice::WriteOnly); initStream(ds);
    ds << static_cast<uint8_t>(msg.preferredCodec)
       << static_cast<uint8_t>(msg.quality)
       << msg.targetFps
       << msg.audioEnabled
       << msg.clipboardEnabled;
    return buf;
}

bool deserializeSessionConfig(const QByteArray& data, SessionConfigMsg& out) {
    QDataStream ds(data); initStream(ds);
    uint8_t codec = 0;
    uint8_t quality = 0;
    ds >> codec >> quality >> out.targetFps >> out.audioEnabled >> out.clipboardEnabled;
    if (ds.status() != QDataStream::Ok) {
        return false;
    }
    out.preferredCodec = static_cast<VideoCodecType>(codec);
    out.quality = static_cast<QualityPreset>(quality);
    return true;
}

QByteArray serializeMonitorList(const QVector<MonitorInfo>& monitors, int32_t activeIndex) {
    QByteArray buf;
    QDataStream ds(&buf, QIODevice::WriteOnly); initStream(ds);
    ds << activeIndex << static_cast<uint32_t>(monitors.size());
    for (const auto& m : monitors) {
        writeMonitor(ds, m);
    }
    return buf;
}

bool deserializeMonitorList(const QByteArray& data, QVector<MonitorInfo>& outMonitors, int32_t& outActiveIndex) {
    QDataStream ds(data); initStream(ds);
    uint32_t count = 0;
    ds >> outActiveIndex >> count;
    if (ds.status() != QDataStream::Ok || count > 32) {
        return false;
    }
    outMonitors.clear();
    outMonitors.reserve(static_cast<qsizetype>(count));
    for (uint32_t i = 0; i < count; ++i) {
        MonitorInfo m;
        readMonitor(ds, m);
        outMonitors.push_back(m);
    }
    return ds.status() == QDataStream::Ok;
}

QByteArray serializeVideoFrame(const VideoFrameMsg& msg) {
    QByteArray buf;
    buf.reserve(32 + msg.payload.size());
    QDataStream ds(&buf, QIODevice::WriteOnly); initStream(ds);
    ds << msg.frameId << msg.timestampMs
       << static_cast<uint8_t>(msg.codec)
       << msg.width << msg.height
       << msg.monitorIndex << msg.isKeyFrame
       << msg.payload;
    return buf;
}

bool deserializeVideoFrame(const QByteArray& data, VideoFrameMsg& out) {
    QDataStream ds(data); initStream(ds);
    uint8_t codec = 0;
    ds >> out.frameId >> out.timestampMs
       >> codec
       >> out.width >> out.height
       >> out.monitorIndex >> out.isKeyFrame
       >> out.payload;
    if (ds.status() != QDataStream::Ok) {
        return false;
    }
    out.codec = static_cast<VideoCodecType>(codec);
    return true;
}

QByteArray serializeAudioFrame(const AudioFrameMsg& msg) {
    QByteArray buf;
    buf.reserve(24 + msg.payload.size());
    QDataStream ds(&buf, QIODevice::WriteOnly); initStream(ds);
    ds << msg.seq << msg.sampleRate << msg.channels << msg.codec << msg.payload;
    return buf;
}

bool deserializeAudioFrame(const QByteArray& data, AudioFrameMsg& out) {
    QDataStream ds(data); initStream(ds);
    ds >> out.seq >> out.sampleRate >> out.channels >> out.codec >> out.payload;
    return ds.status() == QDataStream::Ok;
}

QByteArray serializeMouseEvent(const MouseEventMsg& msg) {
    QByteArray buf;
    QDataStream ds(&buf, QIODevice::WriteOnly); initStream(ds);
    ds << static_cast<uint8_t>(msg.action) << msg.normX << msg.normY << msg.wheelDelta;
    return buf;
}

bool deserializeMouseEvent(const QByteArray& data, MouseEventMsg& out) {
    QDataStream ds(data); initStream(ds);
    uint8_t action = 0;
    ds >> action >> out.normX >> out.normY >> out.wheelDelta;
    if (ds.status() != QDataStream::Ok) {
        return false;
    }
    out.action = static_cast<MouseAction>(action);
    return true;
}

QByteArray serializeKeyEvent(const KeyEventMsg& msg) {
    QByteArray buf;
    QDataStream ds(&buf, QIODevice::WriteOnly); initStream(ds);
    ds << msg.virtualKey << msg.scanCode << msg.isDown << msg.isExtended;
    return buf;
}

bool deserializeKeyEvent(const QByteArray& data, KeyEventMsg& out) {
    QDataStream ds(data); initStream(ds);
    ds >> out.virtualKey >> out.scanCode >> out.isDown >> out.isExtended;
    return ds.status() == QDataStream::Ok;
}

QByteArray serializeFileListResponse(const FileListResponseMsg& msg) {
    QByteArray buf;
    QDataStream ds(&buf, QIODevice::WriteOnly); initStream(ds);
    ds << msg.requestId << msg.currentPath << msg.parentPath
       << msg.ok << msg.error
       << static_cast<uint32_t>(msg.entries.size());
    for (const auto& e : msg.entries) {
        ds << e.name << e.fullPath << e.isDir << e.size << e.modifiedSecs;
    }
    return buf;
}

bool deserializeFileListResponse(const QByteArray& data, FileListResponseMsg& out) {
    QDataStream ds(data); initStream(ds);
    uint32_t count = 0;
    ds >> out.requestId >> out.currentPath >> out.parentPath
       >> out.ok >> out.error >> count;
    if (ds.status() != QDataStream::Ok || count > 200000) {
        return false;
    }
    out.entries.clear();
    out.entries.reserve(static_cast<qsizetype>(count));
    for (uint32_t i = 0; i < count; ++i) {
        RemoteFileEntry e;
        ds >> e.name >> e.fullPath >> e.isDir >> e.size >> e.modifiedSecs;
        out.entries.push_back(std::move(e));
    }
    return ds.status() == QDataStream::Ok;
}

QByteArray serializeFileTransferOffer(const FileTransferOfferMsg& msg) {
    QByteArray buf;
    QDataStream ds(&buf, QIODevice::WriteOnly); initStream(ds);
    ds << msg.transferId << msg.isDownloadRequest << msg.remotePath << msg.fileName << msg.fileSize;
    return buf;
}

bool deserializeFileTransferOffer(const QByteArray& data, FileTransferOfferMsg& out) {
    QDataStream ds(data); initStream(ds);
    ds >> out.transferId >> out.isDownloadRequest >> out.remotePath >> out.fileName >> out.fileSize;
    return ds.status() == QDataStream::Ok;
}

QByteArray serializeFileTransferAccept(const FileTransferAcceptMsg& msg) {
    QByteArray buf;
    QDataStream ds(&buf, QIODevice::WriteOnly); initStream(ds);
    ds << msg.transferId << msg.accepted << msg.resolvedPath << msg.fileSize << msg.error;
    return buf;
}

bool deserializeFileTransferAccept(const QByteArray& data, FileTransferAcceptMsg& out) {
    QDataStream ds(data); initStream(ds);
    ds >> out.transferId >> out.accepted >> out.resolvedPath >> out.fileSize >> out.error;
    return ds.status() == QDataStream::Ok;
}

QByteArray serializeFileTransferChunk(const FileTransferChunkMsg& msg) {
    QByteArray buf;
    buf.reserve(24 + msg.data.size());
    QDataStream ds(&buf, QIODevice::WriteOnly); initStream(ds);
    ds << msg.transferId << msg.offset << msg.data;
    return buf;
}

bool deserializeFileTransferChunk(const QByteArray& data, FileTransferChunkMsg& out) {
    QDataStream ds(data); initStream(ds);
    ds >> out.transferId >> out.offset >> out.data;
    return ds.status() == QDataStream::Ok;
}

QByteArray serializeFileTransferComplete(const FileTransferCompleteMsg& msg) {
    QByteArray buf;
    QDataStream ds(&buf, QIODevice::WriteOnly); initStream(ds);
    ds << msg.transferId << msg.ok << msg.sha256 << msg.error;
    return buf;
}

bool deserializeFileTransferComplete(const QByteArray& data, FileTransferCompleteMsg& out) {
    QDataStream ds(data); initStream(ds);
    ds >> out.transferId >> out.ok >> out.sha256 >> out.error;
    return ds.status() == QDataStream::Ok;
}

QByteArray serializeFileTransferCancel(const FileTransferCancelMsg& msg) {
    QByteArray buf;
    QDataStream ds(&buf, QIODevice::WriteOnly); initStream(ds);
    ds << msg.transferId << msg.reason;
    return buf;
}

bool deserializeFileTransferCancel(const QByteArray& data, FileTransferCancelMsg& out) {
    QDataStream ds(data); initStream(ds);
    ds >> out.transferId >> out.reason;
    return ds.status() == QDataStream::Ok;
}

} // namespace nyandesk
