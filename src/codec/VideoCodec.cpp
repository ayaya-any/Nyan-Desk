#include "codec/VideoCodec.h"
#include "codec/MfH264Codec.h"
#include "codec/TileDeltaCodec.h"

#include <algorithm>

namespace nyandesk {

std::unique_ptr<IVideoEncoder> createVideoEncoder(VideoCodecType type) {
    if (type == VideoCodecType::H264) {
        return std::make_unique<MfH264Encoder>();
    }
    return std::make_unique<TileDeltaEncoder>();
}

std::unique_ptr<IVideoDecoder> createVideoDecoder(VideoCodecType type) {
    if (type == VideoCodecType::H264) {
        return std::make_unique<MfH264Decoder>();
    }
    return std::make_unique<TileDeltaDecoder>();
}

int jpegQualityForPreset(QualityPreset preset) {
    switch (preset) {
        case QualityPreset::Smooth:   return 52;
        case QualityPreset::Balanced: return 74;
        case QualityPreset::High:     return 86;
        case QualityPreset::Ultra:    return 95;
    }
    return 74;
}

uint32_t h264BitrateForPreset(QualityPreset preset, int width, int height, int fps) {
    const double pixels = static_cast<double>(std::max(1, width)) * static_cast<double>(std::max(1, height));
    const double refScale = std::clamp(pixels / (1920.0 * 1080.0), 0.35, 3.0);
    const double fpsScale = std::clamp(static_cast<double>(fps) / 30.0, 0.5, 2.0);

    double baseBps = 4'000'000.0;
    switch (preset) {
        case QualityPreset::Smooth:   baseBps = 1'600'000.0; break;
        case QualityPreset::Balanced: baseBps = 4'000'000.0; break;
        case QualityPreset::High:     baseBps = 8'000'000.0; break;
        case QualityPreset::Ultra:    baseBps = 15'000'000.0; break;
    }
    return static_cast<uint32_t>(std::clamp(baseBps * refScale * fpsScale, 600'000.0, 35'000'000.0));
}

} // namespace nyandesk
