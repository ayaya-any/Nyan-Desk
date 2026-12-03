#pragma once

#include <QByteArray>
#include <cstdint>
#include <vector>

namespace nyandesk {

// Packet-self-contained Stereo IMA-ADPCM 4:1 audio codec (zero external deps, ultra low latency)
class ImaAdpcmStereoCodec {
public:
    static QByteArray encode(const int16_t* interleavedStereo, size_t frames);
    static bool decode(const QByteArray& packet, std::vector<int16_t>& outInterleavedStereo);
};

} // namespace nyandesk
