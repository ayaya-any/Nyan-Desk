#pragma once

#include "codec/VideoCodec.h"

#include <memory>
#include <vector>

namespace nyandesk {

// Color conversion helpers exposed for testing
void bgraToNv12(const uint8_t* bgra, int bgraStride, int width, int height, uint8_t* nv12Out, int nv12Stride);
void nv12ToBgra(const uint8_t* nv12, int nv12Stride, int planeHeight, int width, int height, uint8_t* bgraOut, int bgraStride);

class MfH264Encoder final : public IVideoEncoder {
public:
    MfH264Encoder();
    ~MfH264Encoder() override;

    bool configure(int width, int height, int fps, QualityPreset quality) override;
    bool encode(const CapturedFrame& frame, bool forceKeyFrame, EncodedVideoPacket& outPacket) override;
    void setDynamicBitrateScale(float scale01) override;
    void reset() override;
    VideoCodecType codecType() const override { return VideoCodecType::H264; }

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

class MfH264Decoder final : public IVideoDecoder {
public:
    MfH264Decoder();
    ~MfH264Decoder() override;

    bool decode(const VideoFrameMsg& frame, QImage& outImage) override;
    void reset() override;
    VideoCodecType codecType() const override { return VideoCodecType::H264; }

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace nyandesk
