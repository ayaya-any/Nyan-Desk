#pragma once

#include "codec/VideoCodec.h"

#include <QImage>
#include <vector>

namespace nyandesk {

class TileDeltaEncoder final : public IVideoEncoder {
public:
    static constexpr int kTileSize = 64;

    bool configure(int width, int height, int fps, QualityPreset quality) override;
    bool encode(const CapturedFrame& frame, bool forceKeyFrame, EncodedVideoPacket& outPacket) override;
    void setDynamicBitrateScale(float scale01) override;
    void reset() override;
    VideoCodecType codecType() const override { return VideoCodecType::TileDelta; }

private:
    int m_width = 0;
    int m_height = 0;
    int m_fps = 30;
    QualityPreset m_quality = QualityPreset::Balanced;
    float m_abrScale = 1.0f;
    std::vector<uint8_t> m_prevBgra;
    bool m_hasPrev = false;
};

class TileDeltaDecoder final : public IVideoDecoder {
public:
    bool decode(const VideoFrameMsg& frame, QImage& outImage) override;
    void reset() override;
    VideoCodecType codecType() const override { return VideoCodecType::TileDelta; }

private:
    QImage m_canvas;
};

} // namespace nyandesk
