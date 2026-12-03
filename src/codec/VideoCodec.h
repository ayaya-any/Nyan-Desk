#pragma once

#include "capture/ScreenCapture.h"
#include "core/Protocol.h"

#include <QByteArray>
#include <QImage>
#include <memory>

namespace nyandesk {

struct EncodedVideoPacket {
    VideoCodecType codec = VideoCodecType::TileDelta;
    int width = 0;
    int height = 0;
    bool isKeyFrame = false;
    QByteArray payload;
};

class IVideoEncoder {
public:
    virtual ~IVideoEncoder() = default;
    virtual bool configure(int width, int height, int fps, QualityPreset quality) = 0;
    virtual bool encode(const CapturedFrame& frame, bool forceKeyFrame, EncodedVideoPacket& outPacket) = 0;
    virtual void setDynamicBitrateScale(float scale01) { (void)scale01; }
    virtual void reset() = 0;
    virtual VideoCodecType codecType() const = 0;
};

class IVideoDecoder {
public:
    virtual ~IVideoDecoder() = default;
    virtual bool decode(const VideoFrameMsg& frame, QImage& outImage) = 0;
    virtual void reset() = 0;
    virtual VideoCodecType codecType() const = 0;
};

std::unique_ptr<IVideoEncoder> createVideoEncoder(VideoCodecType type);
std::unique_ptr<IVideoDecoder> createVideoDecoder(VideoCodecType type);

int jpegQualityForPreset(QualityPreset preset);
uint32_t h264BitrateForPreset(QualityPreset preset, int width, int height, int fps);

} // namespace nyandesk
