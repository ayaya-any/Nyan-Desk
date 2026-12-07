#pragma once

#include <QByteArray>
#include <QRect>
#include <QString>
#include <QVector>
#include <cstdint>

namespace nyandesk {

// NyanWire v2: Explicit little-endian UTF-8 binary protocol (zero QDataStream dependency)
inline constexpr uint32_t kProtocolVersion = 2;
inline constexpr uint16_t kDefaultListenPort = 19527;
inline constexpr uint16_t kLanDiscoveryPort = 45819;
inline constexpr uint32_t kMaxPacketPayloadSize = 32 * 1024 * 1024; // 32 MB safety cap
inline constexpr uint32_t kFileChunkSize = 64 * 1024;               // 64 KB streaming chunks

enum class MsgType : uint16_t {
    // Handshake (unencrypted, authenticated via ECDH + ECDSA identity + PBKDF2/HMAC)
    ServerHello = 0x0001,
    ClientHello = 0x0002,
    AuthResult  = 0x0003,

    // Session Control (AES-256-GCM encrypted)
    Ping            = 0x0100,
    Pong            = 0x0101,
    SessionConfig   = 0x0102,
    MonitorList     = 0x0103,
    SwitchMonitor   = 0x0104,
    RequestKeyframe = 0x0105,
    Disconnect      = 0x0106,

    // Media Streams
    VideoFrame = 0x0200,
    AudioFrame = 0x0201,

    // Remote Input & Clipboard
    MouseEvent    = 0x0300,
    KeyEvent      = 0x0301,
    SpecialAction = 0x0302,
    ClipboardText = 0x0303,

    // Bidirectional File Transfer & Remote FS
    FileListRequest      = 0x0400,
    FileListResponse     = 0x0401,
    FileMkdirRequest     = 0x0402,
    FileMkdirResponse    = 0x0403,
    FileTransferOffer    = 0x0410,
    FileTransferAccept   = 0x0411,
    FileTransferChunk    = 0x0412,
    FileTransferComplete = 0x0413,
    FileTransferCancel   = 0x0414,
};

enum class PacketPriority : uint8_t {
    Critical = 0, // Handshake, Ping/Pong, Input, Control
    Media    = 1, // Audio, Video, Config, Clipboard
    Bulk     = 2, // File browsing & streaming chunks
};

inline PacketPriority priorityForMsgType(MsgType type) {
    switch (type) {
        case MsgType::ServerHello:
        case MsgType::ClientHello:
        case MsgType::AuthResult:
        case MsgType::Ping:
        case MsgType::Pong:
        case MsgType::SwitchMonitor:
        case MsgType::RequestKeyframe:
        case MsgType::Disconnect:
        case MsgType::MouseEvent:
        case MsgType::KeyEvent:
        case MsgType::SpecialAction:
            return PacketPriority::Critical;

        case MsgType::FileListRequest:
        case MsgType::FileListResponse:
        case MsgType::FileMkdirRequest:
        case MsgType::FileMkdirResponse:
        case MsgType::FileTransferOffer:
        case MsgType::FileTransferAccept:
        case MsgType::FileTransferChunk:
        case MsgType::FileTransferComplete:
        case MsgType::FileTransferCancel:
            return PacketPriority::Bulk;

        default:
            return PacketPriority::Media;
    }
}

enum class VideoCodecType : uint8_t {
    TileDelta = 0, // Adaptive dirty-tile JPEG/zlib
    H264      = 1, // Hardware/MFT H.264 Annex-B
};

enum class AudioCodecType : uint8_t {
    PcmS16   = 0, // Raw PCM S16LE
    ImaAdpcm = 1, // Stereo IMA-ADPCM (~384 kbps fallback)
    Opus     = 2, // Stereo Opus 48 kHz (~48 kbps + in-band FEC)
};

enum class QualityPreset : uint8_t {
    Smooth   = 0,
    Balanced = 1,
    High     = 2,
    Ultra    = 3,
};

enum class MouseAction : uint8_t {
    Move = 0,
    LeftDown,
    LeftUp,
    RightDown,
    RightUp,
    MiddleDown,
    MiddleUp,
    X1Down,
    X1Up,
    X2Down,
    X2Up,
    WheelVertical,
    WheelHorizontal,
};

enum class SpecialKeyAction : uint8_t {
    CtrlAltDel = 0,
    TaskManager,
    LockWorkstation,
    ShowDesktop,
    AltTab,
};

struct MonitorInfo {
    int32_t index = 0;
    QString name;
    int32_t x = 0;
    int32_t y = 0;
    int32_t width = 0;
    int32_t height = 0;
    bool isPrimary = false;
    float dpiScale = 1.0f;
};

struct SessionPermissions {
    bool allowInput = true;
    bool allowClipboard = true;
    bool allowFileTransfer = true;
    bool allowAudio = true;
};

struct ServerHelloMsg {
    uint32_t protocolVersion = kProtocolVersion;
    QString hostName;
    QString deviceId;
    QByteArray serverEcdhPubKey;  // 64 bytes (X || Y)
    QByteArray serverNonce;       // 32 bytes
    QByteArray unattendedSalt;    // Optional salt if unattended password is set
    bool hasUnattendedPassword = false;
    QByteArray identityPubKey;    // 64 bytes ECDSA-P256 long-term identity public key (TOFU)
    QByteArray identitySignature; // 64 bytes IEEE P1363 (R || S) signature over challenge
};

struct ClientHelloMsg {
    uint32_t protocolVersion = kProtocolVersion;
    QString clientName;
    QString deviceId;
    QByteArray clientEcdhPubKey;  // 64 bytes (X || Y)
    QByteArray clientNonce;       // 32 bytes
    QByteArray tempPasswordProof; // 32-byte HMAC-SHA256
    QByteArray unattendedProof;   // 32-byte HMAC-SHA256
    QByteArray sameAccountProof;  // Optional trailing 32-byte HMAC-SHA256 for passwordless same-account connect
};

struct AuthResultMsg {
    bool accepted = false;
    QString errorMessage;
    SessionPermissions permissions;
    QVector<MonitorInfo> monitors;
    int32_t activeMonitor = 0;
};

struct SessionConfigMsg {
    VideoCodecType preferredCodec = VideoCodecType::H264;
    QualityPreset quality = QualityPreset::Balanced;
    uint8_t targetFps = 30;
    bool audioEnabled = true;
    bool clipboardEnabled = true;
    AudioCodecType preferredAudioCodec = AudioCodecType::Opus;
};

struct VideoFrameMsg {
    uint64_t frameId = 0;
    int64_t timestampMs = 0;
    VideoCodecType codec = VideoCodecType::TileDelta;
    uint16_t width = 0;
    uint16_t height = 0;
    int32_t monitorIndex = 0;
    bool isKeyFrame = false;
    QByteArray payload;
};

struct AudioFrameMsg {
    uint64_t seq = 0;
    uint32_t sampleRate = 48000;
    uint8_t channels = 2;
    uint8_t codec = static_cast<uint8_t>(AudioCodecType::Opus);
    QByteArray payload;
};

struct MouseEventMsg {
    MouseAction action = MouseAction::Move;
    double normX = 0.0;
    double normY = 0.0;
    int32_t wheelDelta = 0;
};

struct KeyEventMsg {
    uint32_t virtualKey = 0;
    uint16_t scanCode = 0;
    bool isDown = false;
    bool isExtended = false;
};

struct RemoteFileEntry {
    QString name;
    QString fullPath;
    bool isDir = false;
    int64_t size = 0;
    int64_t modifiedSecs = 0;
};

struct FileListResponseMsg {
    uint32_t requestId = 0;
    QString currentPath;
    QString parentPath;
    bool ok = true;
    QString error;
    QVector<RemoteFileEntry> entries;
};

struct FileTransferOfferMsg {
    uint32_t transferId = 0;
    bool isDownloadRequest = false;
    QString remotePath;
    QString fileName;
    int64_t fileSize = 0;
};

struct FileTransferAcceptMsg {
    uint32_t transferId = 0;
    bool accepted = false;
    QString resolvedPath;
    int64_t fileSize = 0;
    QString error;
};

struct FileTransferChunkMsg {
    uint32_t transferId = 0;
    int64_t offset = 0;
    QByteArray data;
};

struct FileTransferCompleteMsg {
    uint32_t transferId = 0;
    bool ok = true;
    QByteArray sha256;
    QString error;
};

struct FileTransferCancelMsg {
    uint32_t transferId = 0;
    QString reason;
};

// Serialization helpers (NyanWire v2 explicit little-endian UTF-8)
QByteArray serializeServerHello(const ServerHelloMsg& msg);
bool deserializeServerHello(const QByteArray& data, ServerHelloMsg& out);

QByteArray serializeClientHello(const ClientHelloMsg& msg);
bool deserializeClientHello(const QByteArray& data, ClientHelloMsg& out);

QByteArray serializeAuthResult(const AuthResultMsg& msg);
bool deserializeAuthResult(const QByteArray& data, AuthResultMsg& out);

QByteArray serializeSessionConfig(const SessionConfigMsg& msg);
bool deserializeSessionConfig(const QByteArray& data, SessionConfigMsg& out);

QByteArray serializeMonitorList(const QVector<MonitorInfo>& monitors, int32_t activeIndex);
bool deserializeMonitorList(const QByteArray& data, QVector<MonitorInfo>& outMonitors, int32_t& outActiveIndex);

QByteArray serializeVideoFrame(const VideoFrameMsg& msg);
bool deserializeVideoFrame(const QByteArray& data, VideoFrameMsg& out);

QByteArray serializeAudioFrame(const AudioFrameMsg& msg);
bool deserializeAudioFrame(const QByteArray& data, AudioFrameMsg& out);

QByteArray serializeMouseEvent(const MouseEventMsg& msg);
bool deserializeMouseEvent(const QByteArray& data, MouseEventMsg& out);

QByteArray serializeKeyEvent(const KeyEventMsg& msg);
bool deserializeKeyEvent(const QByteArray& data, KeyEventMsg& out);

QByteArray serializePingPayload(int64_t timestampMs, uint32_t lastRttMs = 0);
bool deserializePingPayload(const QByteArray& data, int64_t& outTimestampMs, uint32_t& outLastRttMs);

QByteArray serializeSwitchMonitor(int32_t monitorIndex);
bool deserializeSwitchMonitor(const QByteArray& data, int32_t& outMonitorIndex);

QByteArray serializeFileListRequest(uint32_t requestId, const QString& remotePath);
bool deserializeFileListRequest(const QByteArray& data, uint32_t& outRequestId, QString& outRemotePath);

QByteArray serializeFileListResponse(const FileListResponseMsg& msg);
bool deserializeFileListResponse(const QByteArray& data, FileListResponseMsg& out);

QByteArray serializeFileMkdirRequest(uint32_t requestId, const QString& parentPath, const QString& folderName);
bool deserializeFileMkdirRequest(const QByteArray& data, uint32_t& outRequestId, QString& outParentPath, QString& outFolderName);

QByteArray serializeFileMkdirResponse(uint32_t requestId, bool ok, const QString& error);
bool deserializeFileMkdirResponse(const QByteArray& data, uint32_t& outRequestId, bool& outOk, QString& outError);

QByteArray serializeFileTransferOffer(const FileTransferOfferMsg& msg);
bool deserializeFileTransferOffer(const QByteArray& data, FileTransferOfferMsg& out);

QByteArray serializeFileTransferAccept(const FileTransferAcceptMsg& msg);
bool deserializeFileTransferAccept(const QByteArray& data, FileTransferAcceptMsg& out);

QByteArray serializeFileTransferChunk(const FileTransferChunkMsg& msg);
bool deserializeFileTransferChunk(const QByteArray& data, FileTransferChunkMsg& out);

QByteArray serializeFileTransferComplete(const FileTransferCompleteMsg& msg);
bool deserializeFileTransferComplete(const QByteArray& data, FileTransferCompleteMsg& out);

QByteArray serializeFileTransferCancel(const FileTransferCancelMsg& msg);
bool deserializeFileTransferCancel(const QByteArray& data, FileTransferCancelMsg& out);

} // namespace nyandesk
