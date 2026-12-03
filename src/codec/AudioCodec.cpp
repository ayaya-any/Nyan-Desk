#include "codec/AudioCodec.h"

#include <algorithm>
#include <cstring>

namespace nyandesk {

namespace {

constexpr int kIndexTable[16] = {
    -1, -1, -1, -1, 2, 4, 6, 8,
    -1, -1, -1, -1, 2, 4, 6, 8
};

constexpr int kStepTable[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17,
    19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
    50, 55, 60, 66, 73, 80, 88, 97, 107, 118,
    130, 143, 157, 173, 190, 209, 230, 253, 279, 307,
    337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
    876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
    2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358,
    5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899,
    15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767
};

struct AdpcmState {
    int predictor = 0;
    int index = 0;
};

uint8_t encodeSample(int16_t sample, AdpcmState& st) {
    int diff = static_cast<int>(sample) - st.predictor;
    uint8_t code = 0;
    if (diff < 0) {
        code = 8;
        diff = -diff;
    }

    int step = kStepTable[st.index];
    int vpdiff = step >> 3;

    if (diff >= step) {
        code |= 4;
        diff -= step;
        vpdiff += step;
    }
    step >>= 1;
    if (diff >= step) {
        code |= 2;
        diff -= step;
        vpdiff += step;
    }
    step >>= 1;
    if (diff >= step) {
        code |= 1;
        vpdiff += step;
    }

    if (code & 8) {
        st.predictor -= vpdiff;
    } else {
        st.predictor += vpdiff;
    }
    st.predictor = std::clamp(st.predictor, -32768, 32767);
    st.index = std::clamp(st.index + kIndexTable[code], 0, 88);
    return code;
}

int16_t decodeSample(uint8_t code, AdpcmState& st) {
    int step = kStepTable[st.index];
    int vpdiff = step >> 3;
    if (code & 4) vpdiff += step;
    if (code & 2) vpdiff += (step >> 1);
    if (code & 1) vpdiff += (step >> 2);

    if (code & 8) {
        st.predictor -= vpdiff;
    } else {
        st.predictor += vpdiff;
    }
    st.predictor = std::clamp(st.predictor, -32768, 32767);
    st.index = std::clamp(st.index + kIndexTable[code & 0x0F], 0, 88);
    return static_cast<int16_t>(st.predictor);
}

struct PacketHeader {
    uint32_t frameCount;
    int16_t predL;
    int16_t predR;
    uint8_t indexL;
    uint8_t indexR;
};

} // namespace

QByteArray ImaAdpcmStereoCodec::encode(const int16_t* interleavedStereo, size_t frames) {
    if (!interleavedStereo || frames == 0) {
        return {};
    }

    AdpcmState stL{interleavedStereo[0], 0};
    AdpcmState stR{interleavedStereo[1], 0};

    PacketHeader hdr{};
    hdr.frameCount = static_cast<uint32_t>(frames);
    hdr.predL = interleavedStereo[0];
    hdr.predR = interleavedStereo[1];
    hdr.indexL = 0;
    hdr.indexR = 0;

    // 1 byte holds 1 stereo frame: low nibble = L, high nibble = R
    const size_t bodyFrames = frames > 1 ? (frames - 1) : 0;
    QByteArray out(static_cast<qsizetype>(sizeof(PacketHeader) + bodyFrames), Qt::Uninitialized);
    std::memcpy(out.data(), &hdr, sizeof(PacketHeader));

    auto* dst = reinterpret_cast<uint8_t*>(out.data() + sizeof(PacketHeader));
    for (size_t i = 1; i < frames; ++i) {
        const uint8_t nL = encodeSample(interleavedStereo[i * 2 + 0], stL);
        const uint8_t nR = encodeSample(interleavedStereo[i * 2 + 1], stR);
        dst[i - 1] = static_cast<uint8_t>((nL & 0x0F) | ((nR & 0x0F) << 4));
    }
    return out;
}

bool ImaAdpcmStereoCodec::decode(const QByteArray& packet, std::vector<int16_t>& outInterleavedStereo) {
    if (packet.size() < static_cast<qsizetype>(sizeof(PacketHeader))) {
        return false;
    }

    PacketHeader hdr{};
    std::memcpy(&hdr, packet.constData(), sizeof(PacketHeader));
    if (hdr.frameCount == 0 || hdr.frameCount > 48000) {
        return false;
    }

    const size_t bodyFrames = hdr.frameCount > 1 ? (hdr.frameCount - 1) : 0;
    if (packet.size() < static_cast<qsizetype>(sizeof(PacketHeader) + bodyFrames)) {
        return false;
    }

    outInterleavedStereo.resize(static_cast<size_t>(hdr.frameCount) * 2);
    outInterleavedStereo[0] = hdr.predL;
    outInterleavedStereo[1] = hdr.predR;

    AdpcmState stL{hdr.predL, std::clamp<int>(hdr.indexL, 0, 88)};
    AdpcmState stR{hdr.predR, std::clamp<int>(hdr.indexR, 0, 88)};

    const auto* src = reinterpret_cast<const uint8_t*>(packet.constData() + sizeof(PacketHeader));
    for (size_t i = 1; i < hdr.frameCount; ++i) {
        const uint8_t packed = src[i - 1];
        outInterleavedStereo[i * 2 + 0] = decodeSample(packed & 0x0F, stL);
        outInterleavedStereo[i * 2 + 1] = decodeSample((packed >> 4) & 0x0F, stR);
    }
    return true;
}

} // namespace nyandesk
