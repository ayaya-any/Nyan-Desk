#include "core/Protocol.h"
#include "core/WireCodec.h"

namespace nyandesk {

namespace {

void writeMonitor(WireWriter& w, const MonitorInfo& m) {
    w.writeI32(m.index)
        .writeString(m.name)
        .writeI32(m.x)
        .writeI32(m.y)
        .writeI32(m.width)
        .writeI32(m.height)
        .writeBool(m.isPrimary)
        .writeF32(m.dpiScale);
}

MonitorInfo readMonitor(WireReader& r) {
    MonitorInfo m;
    m.index = r.readI32();
    m.name = r.readString();
    m.x = r.readI32();
    m.y = r.readI32();
    m.width = r.readI32();
    m.height = r.readI32();
    m.isPrimary = r.readBool();
    m.dpiScale = r.readF32();
    return m;
}

} // namespace

QByteArray serializeServerHello(const ServerHelloMsg& msg) {
    WireWriter w(320);
    w.writeU32(msg.protocolVersion)
        .writeString(msg.hostName)
        .writeString(msg.deviceId)
        .writeBytes(msg.serverEcdhPubKey)
        .writeBytes(msg.serverNonce)
        .writeBytes(msg.unattendedSalt)
        .writeBool(msg.hasUnattendedPassword)
        .writeBytes(msg.identityPubKey)
        .writeBytes(msg.identitySignature);
    return w.finish();
}

bool deserializeServerHello(const QByteArray& data, ServerHelloMsg& out) {
    WireReader r(data);
    out.protocolVersion = r.readU32();
    out.hostName = r.readString();
    out.deviceId = r.readString();
    out.serverEcdhPubKey = r.readBytes(128);
    out.serverNonce = r.readBytes(128);
    out.unattendedSalt = r.readBytes(128);
    out.hasUnattendedPassword = r.readBool();
    out.identityPubKey = r.readBytes(128);
    out.identitySignature = r.readBytes(128);
    return r.ok();
}

QByteArray serializeClientHello(const ClientHelloMsg& msg) {
    WireWriter w(296);
    w.writeU32(msg.protocolVersion)
        .writeString(msg.clientName)
        .writeString(msg.deviceId)
        .writeBytes(msg.clientEcdhPubKey)
        .writeBytes(msg.clientNonce)
        .writeBytes(msg.tempPasswordProof)
        .writeBytes(msg.unattendedProof);
    if (!msg.sameAccountProof.isEmpty()) {
        w.writeBytes(msg.sameAccountProof);
    }
    return w.finish();
}

bool deserializeClientHello(const QByteArray& data, ClientHelloMsg& out) {
    WireReader r(data);
    out.protocolVersion = r.readU32();
    out.clientName = r.readString();
    out.deviceId = r.readString();
    out.clientEcdhPubKey = r.readBytes(128);
    out.clientNonce = r.readBytes(128);
    out.tempPasswordProof = r.readBytes(128);
    out.unattendedProof = r.readBytes(128);
    if (r.remaining() >= 4) {
        out.sameAccountProof = r.readBytes(128);
    } else {
        out.sameAccountProof.clear();
    }
    return r.ok();
}

QByteArray serializeAuthResult(const AuthResultMsg& msg) {
    WireWriter w(128 + msg.monitors.size() * 64);
    w.writeBool(msg.accepted)
        .writeString(msg.errorMessage)
        .writeBool(msg.permissions.allowInput)
        .writeBool(msg.permissions.allowClipboard)
        .writeBool(msg.permissions.allowFileTransfer)
        .writeBool(msg.permissions.allowAudio)
        .writeI32(msg.activeMonitor)
        .writeU32(static_cast<uint32_t>(msg.monitors.size()));
    for (const auto& m : msg.monitors) {
        writeMonitor(w, m);
    }
    return w.finish();
}

bool deserializeAuthResult(const QByteArray& data, AuthResultMsg& out) {
    WireReader r(data);
    out.accepted = r.readBool();
    out.errorMessage = r.readString();
    out.permissions.allowInput = r.readBool();
    out.permissions.allowClipboard = r.readBool();
    out.permissions.allowFileTransfer = r.readBool();
    out.permissions.allowAudio = r.readBool();
    out.activeMonitor = r.readI32();
    const uint32_t count = r.readU32();
    if (!r.ok() || count > 32) {
        return false;
    }
    out.monitors.clear();
    out.monitors.reserve(static_cast<qsizetype>(count));
    for (uint32_t i = 0; i < count; ++i) {
        out.monitors.push_back(readMonitor(r));
    }
    return r.ok();
}

QByteArray serializeSessionConfig(const SessionConfigMsg& msg) {
    WireWriter w(16);
    w.writeU8(static_cast<uint8_t>(msg.preferredCodec))
        .writeU8(static_cast<uint8_t>(msg.quality))
        .writeU8(msg.targetFps)
        .writeBool(msg.audioEnabled)
        .writeBool(msg.clipboardEnabled)
        .writeU8(static_cast<uint8_t>(msg.preferredAudioCodec));
    return w.finish();
}

bool deserializeSessionConfig(const QByteArray& data, SessionConfigMsg& out) {
    WireReader r(data);
    out.preferredCodec = static_cast<VideoCodecType>(r.readU8());
    out.quality = static_cast<QualityPreset>(r.readU8());
    out.targetFps = r.readU8();
    out.audioEnabled = r.readBool();
    out.clipboardEnabled = r.readBool();
    if (r.remaining() >= 1) {
        out.preferredAudioCodec = static_cast<AudioCodecType>(r.readU8());
    } else {
        out.preferredAudioCodec = AudioCodecType::ImaAdpcm;
    }
    return r.ok();
}

QByteArray serializeMonitorList(const QVector<MonitorInfo>& monitors, int32_t activeIndex) {
    WireWriter w(32 + monitors.size() * 64);
    w.writeI32(activeIndex).writeU32(static_cast<uint32_t>(monitors.size()));
    for (const auto& m : monitors) {
        writeMonitor(w, m);
    }
    return w.finish();
}

bool deserializeMonitorList(const QByteArray& data, QVector<MonitorInfo>& outMonitors, int32_t& outActiveIndex) {
    WireReader r(data);
    outActiveIndex = r.readI32();
    const uint32_t count = r.readU32();
    if (!r.ok() || count > 32) {
        return false;
    }
    outMonitors.clear();
    outMonitors.reserve(static_cast<qsizetype>(count));
    for (uint32_t i = 0; i < count; ++i) {
        outMonitors.push_back(readMonitor(r));
    }
    return r.ok();
}

QByteArray serializeVideoFrame(const VideoFrameMsg& msg) {
    WireWriter w(32 + msg.payload.size());
    w.writeU64(msg.frameId)
        .writeI64(msg.timestampMs)
        .writeU8(static_cast<uint8_t>(msg.codec))
        .writeU16(msg.width)
        .writeU16(msg.height)
        .writeI32(msg.monitorIndex)
        .writeBool(msg.isKeyFrame)
        .writeBytes(msg.payload);
    return w.finish();
}

bool deserializeVideoFrame(const QByteArray& data, VideoFrameMsg& out) {
    WireReader r(data);
    out.frameId = r.readU64();
    out.timestampMs = r.readI64();
    out.codec = static_cast<VideoCodecType>(r.readU8());
    out.width = r.readU16();
    out.height = r.readU16();
    out.monitorIndex = r.readI32();
    out.isKeyFrame = r.readBool();
    out.payload = r.readBytes();
    return r.ok();
}

QByteArray serializeAudioFrame(const AudioFrameMsg& msg) {
    WireWriter w(24 + msg.payload.size());
    w.writeU64(msg.seq)
        .writeU32(msg.sampleRate)
        .writeU8(msg.channels)
        .writeU8(msg.codec)
        .writeBytes(msg.payload);
    return w.finish();
}

bool deserializeAudioFrame(const QByteArray& data, AudioFrameMsg& out) {
    WireReader r(data);
    out.seq = r.readU64();
    out.sampleRate = r.readU32();
    out.channels = r.readU8();
    out.codec = r.readU8();
    out.payload = r.readBytes(2 * 1024 * 1024);
    return r.ok();
}

QByteArray serializeMouseEvent(const MouseEventMsg& msg) {
    WireWriter w(24);
    w.writeU8(static_cast<uint8_t>(msg.action))
        .writeF64(msg.normX)
        .writeF64(msg.normY)
        .writeI32(msg.wheelDelta);
    return w.finish();
}

bool deserializeMouseEvent(const QByteArray& data, MouseEventMsg& out) {
    WireReader r(data);
    out.action = static_cast<MouseAction>(r.readU8());
    out.normX = r.readF64();
    out.normY = r.readF64();
    out.wheelDelta = r.readI32();
    return r.ok();
}

QByteArray serializeKeyEvent(const KeyEventMsg& msg) {
    WireWriter w(12);
    w.writeU32(msg.virtualKey)
        .writeU16(msg.scanCode)
        .writeBool(msg.isDown)
        .writeBool(msg.isExtended);
    return w.finish();
}

bool deserializeKeyEvent(const QByteArray& data, KeyEventMsg& out) {
    WireReader r(data);
    out.virtualKey = r.readU32();
    out.scanCode = r.readU16();
    out.isDown = r.readBool();
    out.isExtended = r.readBool();
    return r.ok();
}

QByteArray serializePingPayload(int64_t timestampMs, uint32_t lastRttMs) {
    WireWriter w(12);
    w.writeI64(timestampMs).writeU32(lastRttMs);
    return w.finish();
}

bool deserializePingPayload(const QByteArray& data, int64_t& outTimestampMs, uint32_t& outLastRttMs) {
    WireReader r(data);
    outTimestampMs = r.readI64();
    outLastRttMs = r.remaining() >= 4 ? r.readU32() : 0;
    return r.ok();
}

QByteArray serializeSwitchMonitor(int32_t monitorIndex) {
    return WireWriter(4).writeI32(monitorIndex).finish();
}

bool deserializeSwitchMonitor(const QByteArray& data, int32_t& outMonitorIndex) {
    WireReader r(data);
    outMonitorIndex = r.readI32();
    return r.ok();
}

QByteArray serializeFileListRequest(uint32_t requestId, const QString& remotePath) {
    return WireWriter(64).writeU32(requestId).writeString(remotePath).finish();
}

bool deserializeFileListRequest(const QByteArray& data, uint32_t& outRequestId, QString& outRemotePath) {
    WireReader r(data);
    outRequestId = r.readU32();
    outRemotePath = r.readString();
    return r.ok();
}

QByteArray serializeFileListResponse(const FileListResponseMsg& msg) {
    WireWriter w(128 + msg.entries.size() * 64);
    w.writeU32(msg.requestId)
        .writeString(msg.currentPath)
        .writeString(msg.parentPath)
        .writeBool(msg.ok)
        .writeString(msg.error)
        .writeU32(static_cast<uint32_t>(msg.entries.size()));
    for (const auto& e : msg.entries) {
        w.writeString(e.name)
            .writeString(e.fullPath)
            .writeBool(e.isDir)
            .writeI64(e.size)
            .writeI64(e.modifiedSecs);
    }
    return w.finish();
}

bool deserializeFileListResponse(const QByteArray& data, FileListResponseMsg& out) {
    WireReader r(data);
    out.requestId = r.readU32();
    out.currentPath = r.readString();
    out.parentPath = r.readString();
    out.ok = r.readBool();
    out.error = r.readString();
    const uint32_t count = r.readU32();
    if (!r.ok() || count > 200000) {
        return false;
    }
    out.entries.clear();
    out.entries.reserve(static_cast<qsizetype>(count));
    for (uint32_t i = 0; i < count; ++i) {
        RemoteFileEntry e;
        e.name = r.readString();
        e.fullPath = r.readString();
        e.isDir = r.readBool();
        e.size = r.readI64();
        e.modifiedSecs = r.readI64();
        out.entries.push_back(std::move(e));
    }
    return r.ok();
}

QByteArray serializeFileMkdirRequest(uint32_t requestId, const QString& parentPath, const QString& folderName) {
    return WireWriter(64).writeU32(requestId).writeString(parentPath).writeString(folderName).finish();
}

bool deserializeFileMkdirRequest(const QByteArray& data, uint32_t& outRequestId, QString& outParentPath, QString& outFolderName) {
    WireReader r(data);
    outRequestId = r.readU32();
    outParentPath = r.readString();
    outFolderName = r.readString();
    return r.ok();
}

QByteArray serializeFileMkdirResponse(uint32_t requestId, bool ok, const QString& error) {
    return WireWriter(64).writeU32(requestId).writeBool(ok).writeString(error).finish();
}

bool deserializeFileMkdirResponse(const QByteArray& data, uint32_t& outRequestId, bool& outOk, QString& outError) {
    WireReader r(data);
    outRequestId = r.readU32();
    outOk = r.readBool();
    outError = r.readString();
    return r.ok();
}

QByteArray serializeFileTransferOffer(const FileTransferOfferMsg& msg) {
    return WireWriter(128)
        .writeU32(msg.transferId)
        .writeBool(msg.isDownloadRequest)
        .writeString(msg.remotePath)
        .writeString(msg.fileName)
        .writeI64(msg.fileSize)
        .finish();
}

bool deserializeFileTransferOffer(const QByteArray& data, FileTransferOfferMsg& out) {
    WireReader r(data);
    out.transferId = r.readU32();
    out.isDownloadRequest = r.readBool();
    out.remotePath = r.readString();
    out.fileName = r.readString();
    out.fileSize = r.readI64();
    return r.ok();
}

QByteArray serializeFileTransferAccept(const FileTransferAcceptMsg& msg) {
    return WireWriter(128)
        .writeU32(msg.transferId)
        .writeBool(msg.accepted)
        .writeString(msg.resolvedPath)
        .writeI64(msg.fileSize)
        .writeString(msg.error)
        .finish();
}

bool deserializeFileTransferAccept(const QByteArray& data, FileTransferAcceptMsg& out) {
    WireReader r(data);
    out.transferId = r.readU32();
    out.accepted = r.readBool();
    out.resolvedPath = r.readString();
    out.fileSize = r.readI64();
    out.error = r.readString();
    return r.ok();
}

QByteArray serializeFileTransferChunk(const FileTransferChunkMsg& msg) {
    return WireWriter(24 + msg.data.size())
        .writeU32(msg.transferId)
        .writeI64(msg.offset)
        .writeBytes(msg.data)
        .finish();
}

bool deserializeFileTransferChunk(const QByteArray& data, FileTransferChunkMsg& out) {
    WireReader r(data);
    out.transferId = r.readU32();
    out.offset = r.readI64();
    out.data = r.readBytes();
    return r.ok();
}

QByteArray serializeFileTransferComplete(const FileTransferCompleteMsg& msg) {
    return WireWriter(128)
        .writeU32(msg.transferId)
        .writeBool(msg.ok)
        .writeBytes(msg.sha256)
        .writeString(msg.error)
        .finish();
}

bool deserializeFileTransferComplete(const QByteArray& data, FileTransferCompleteMsg& out) {
    WireReader r(data);
    out.transferId = r.readU32();
    out.ok = r.readBool();
    out.sha256 = r.readBytes(128);
    out.error = r.readString();
    return r.ok();
}

QByteArray serializeFileTransferCancel(const FileTransferCancelMsg& msg) {
    return WireWriter(64)
        .writeU32(msg.transferId)
        .writeString(msg.reason)
        .finish();
}

bool deserializeFileTransferCancel(const QByteArray& data, FileTransferCancelMsg& out) {
    WireReader r(data);
    out.transferId = r.readU32();
    out.reason = r.readString();
    return r.ok();
}

} // namespace nyandesk
