#pragma once

#include <QByteArray>
#include <QRect>
#include <QString>
#include <QVector>
#include <cstdint>

namespace nyandesk {

inline constexpr uint32_t kProtocolVersion = 1;
inline constexpr uint16_t kDefaultListenPort = 19527;
inline constexpr uint16_t kLanDiscoveryPort = 45819;
inline constexpr uint32_t kMaxPacketPayloadSize = 32 * 1024 * 1024; // 32 MB safety cap
inline constexpr uint32_t kFileChunkSize = 64 * 1024;               // 64 KB streaming chunks

enum class MsgType : uint16_t {
    // Handshake (unencrypted, authenticated via ECDH + HMAC)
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

enum class VideoCodecType : uint8_t {
    TileDelta = 0, // Adaptive dirty-tile JPEG/zlib
    H264      = 1, // Windows Media Foundation H.264
};

enum class QualityPreset : uint8_t {
    Smooth   = 0, // Low bandwidth, 50% JPEG / 1.5 Mbps
    Balanced = 1, // Balanced, 72% JPEG / 4 Mbps
    High     = 2, // High clarity, 85% JPEG / 8 Mbps
    Ultra    = 3, // Crisp text/native, 95% JPEG / 15 Mbps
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
    QByteArray serverEcdhPubKey; // 64 bytes (X || Y)
    QByteArray serverNonce;      // 32 bytes
    QByteArray unattendedSalt;   // Optional salt if unattended password is set
    bool hasUnattendedPassword = false;
};

struct ClientHelloMsg {
    uint32_t protocolVersion = kProtocolVersion;
    QString clientName;
    QString deviceId;
    QByteArray clientEcdhPubKey;   // 64 bytes (X || Y)
    QByteArray clientNonce;        // 32 bytes
    QByteArray tempPasswordProof;  // 32-byte HMAC-SHA256
    QByteArray unattendedProof;    // 32-byte HMAC-SHA256 (empty if not used)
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
    uint8_t codec = 1; // 0 = PCM S16LE, 1 = Stereo IMA-ADPCM
    QByteArray payload;
};

struct MouseEventMsg {
    MouseAction action = MouseAction::Move;
    double normX = 0.0; // [0.0, 1.0] within active monitor
    double normY = 0.0; // [0.0, 1.0] within active monitor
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
    bool isDownloadRequest = false; // false: sender uploads to receiver; true: sender asks receiver to send remotePath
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

// Serialization helpers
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

QByteArray serializeFileListResponse(const FileListResponseMsg& msg);
bool deserializeFileListResponse(const QByteArray& data, FileListResponseMsg& out);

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
