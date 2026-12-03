#include "codec/AudioCodec.h"

#include <opus.h>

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

void writeU32LE(uint8_t* dst, uint32_t v) {
    dst[0] = static_cast<uint8_t>(v & 0xFF);
    dst[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    dst[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
    dst[3] = static_cast<uint8_t>((v >> 24) & 0xFF);
}

void writeI16LE(uint8_t* dst, int16_t v) {
    const uint16_t u = static_cast<uint16_t>(v);
    dst[0] = static_cast<uint8_t>(u & 0xFF);
    dst[1] = static_cast<uint8_t>((u >> 8) & 0xFF);
}

uint32_t readU32LE(const uint8_t* src) {
    return static_cast<uint32_t>(src[0]) |
           (static_cast<uint32_t>(src[1]) << 8) |
           (static_cast<uint32_t>(src[2]) << 16) |
           (static_cast<uint32_t>(src[3]) << 24);
}

int16_t readI16LE(const uint8_t* src) {
    const uint16_t u = static_cast<uint16_t>(src[0]) | (static_cast<uint16_t>(src[1]) << 8);
    return static_cast<int16_t>(u);
}

} // namespace

// ==================== ImaAdpcmStereoCodec (explicit 10-byte packed header) ====================

QByteArray ImaAdpcmStereoCodec::encode(const int16_t* interleavedStereo, size_t frames) {
    if (!interleavedStereo || frames == 0) {
        return {};
    }

    AdpcmState stL{interleavedStereo[0], 0};
    AdpcmState stR{interleavedStereo[1], 0};

    const size_t bodyFrames = frames > 1 ? (frames - 1) : 0;
    QByteArray out(static_cast<qsizetype>(kHeaderSize + bodyFrames), Qt::Uninitialized);
    auto* raw = reinterpret_cast<uint8_t*>(out.data());
    writeU32LE(raw + 0, static_cast<uint32_t>(frames));
    writeI16LE(raw + 4, interleavedStereo[0]);
    writeI16LE(raw + 6, interleavedStereo[1]);
    raw[8] = 0;
    raw[9] = 0;

    uint8_t* dst = raw + kHeaderSize;
    for (size_t i = 1; i < frames; ++i) {
        const uint8_t nL = encodeSample(interleavedStereo[i * 2 + 0], stL);
        const uint8_t nR = encodeSample(interleavedStereo[i * 2 + 1], stR);
        dst[i - 1] = static_cast<uint8_t>((nL & 0x0F) | ((nR & 0x0F) << 4));
    }
    return out;
}

bool ImaAdpcmStereoCodec::decode(const QByteArray& packet, std::vector<int16_t>& outInterleavedStereo) {
    if (packet.size() < kHeaderSize) {
        return false;
    }

    const auto* raw = reinterpret_cast<const uint8_t*>(packet.constData());
    const uint32_t frameCount = readU32LE(raw + 0);
    if (frameCount == 0 || frameCount > 48000) {
        return false;
    }

    const size_t bodyFrames = frameCount > 1 ? (frameCount - 1) : 0;
    if (packet.size() < static_cast<qsizetype>(kHeaderSize + bodyFrames)) {
        return false;
    }

    const int16_t predL = readI16LE(raw + 4);
    const int16_t predR = readI16LE(raw + 6);
    const int indexL = std::clamp<int>(raw[8], 0, 88);
    const int indexR = std::clamp<int>(raw[9], 0, 88);

    outInterleavedStereo.resize(static_cast<size_t>(frameCount) * 2);
    outInterleavedStereo[0] = predL;
    outInterleavedStereo[1] = predR;

    AdpcmState stL{predL, indexL};
    AdpcmState stR{predR, indexR};

    const uint8_t* src = raw + kHeaderSize;
    for (size_t i = 1; i < frameCount; ++i) {
        const uint8_t packed = src[i - 1];
        outInterleavedStereo[i * 2 + 0] = decodeSample(packed & 0x0F, stL);
        outInterleavedStereo[i * 2 + 1] = decodeSample((packed >> 4) & 0x0F, stR);
    }
    return true;
}

// ==================== OpusStereoCodec (RFC 6716 @ 48 kHz Stereo) ====================

struct OpusStereoCodec::Impl {
    OpusEncoder* enc = nullptr;
    OpusDecoder* dec = nullptr;
    std::vector<int16_t> pcmAccum;

    ~Impl() {
        cleanup();
    }

    void cleanup() {
        if (enc) {
            opus_encoder_destroy(enc);
            enc = nullptr;
        }
        if (dec) {
            opus_decoder_destroy(dec);
            dec = nullptr;
        }
        pcmAccum.clear();
    }
};

OpusStereoCodec::OpusStereoCodec() : m_impl(std::make_unique<Impl>()) {}
OpusStereoCodec::~OpusStereoCodec() = default;

bool OpusStereoCodec::initEncoder(int bitrateBps) {
    if (m_impl->enc) {
        opus_encoder_destroy(m_impl->enc);
        m_impl->enc = nullptr;
    }
    m_impl->pcmAccum.clear();

    int err = OPUS_OK;
    m_impl->enc = opus_encoder_create(kSampleRate, kChannels, OPUS_APPLICATION_RESTRICTED_LOWDELAY, &err);
    if (err != OPUS_OK || !m_impl->enc) {
        m_impl->enc = nullptr;
        return false;
    }
    opus_encoder_ctl(m_impl->enc, OPUS_SET_BITRATE(std::clamp(bitrateBps, 16000, 192000)));
    opus_encoder_ctl(m_impl->enc, OPUS_SET_COMPLEXITY(5));
    opus_encoder_ctl(m_impl->enc, OPUS_SET_INBAND_FEC(1));
    opus_encoder_ctl(m_impl->enc, OPUS_SET_PACKET_LOSS_PERC(5));
    opus_encoder_ctl(m_impl->enc, OPUS_SET_DTX(1));
    opus_encoder_ctl(m_impl->enc, OPUS_SET_SIGNAL(OPUS_SIGNAL_MUSIC));
    return true;
}

bool OpusStereoCodec::initDecoder() {
    if (m_impl->dec) {
        opus_decoder_destroy(m_impl->dec);
        m_impl->dec = nullptr;
    }
    int err = OPUS_OK;
    m_impl->dec = opus_decoder_create(kSampleRate, kChannels, &err);
    if (err != OPUS_OK || !m_impl->dec) {
        m_impl->dec = nullptr;
        return false;
    }
    return true;
}

void OpusStereoCodec::reset() {
    m_impl->pcmAccum.clear();
    if (m_impl->enc) opus_encoder_ctl(m_impl->enc, OPUS_RESET_STATE);
    if (m_impl->dec) opus_decoder_ctl(m_impl->dec, OPUS_RESET_STATE);
}

std::vector<QByteArray> OpusStereoCodec::encodePcm(const int16_t* interleavedStereo, size_t frames) {
    std::vector<QByteArray> packets;
    if (!m_impl->enc || !interleavedStereo || frames == 0) {
        return packets;
    }

    const size_t totalSamples = frames * kChannels;
    m_impl->pcmAccum.insert(m_impl->pcmAccum.end(), interleavedStereo, interleavedStereo + totalSamples);

    const size_t frameInterleaved = static_cast<size_t>(kFrameSamples) * kChannels;
    uint8_t outBuf[1500];
    size_t consumed = 0;

    while (m_impl->pcmAccum.size() - consumed >= frameInterleaved) {
        const int encodedBytes = opus_encode(
            m_impl->enc,
            m_impl->pcmAccum.data() + consumed,
            kFrameSamples,
            outBuf,
            sizeof(outBuf));
        consumed += frameInterleaved;
        if (encodedBytes > 1) { // DTX 1-byte comfort packet can be skipped or forwarded; >1 carries audio
            packets.emplace_back(reinterpret_cast<const char*>(outBuf), encodedBytes);
        }
    }

    if (consumed > 0) {
        m_impl->pcmAccum.erase(m_impl->pcmAccum.begin(), m_impl->pcmAccum.begin() + static_cast<ptrdiff_t>(consumed));
    }
    return packets;
}

bool OpusStereoCodec::decodePacket(const QByteArray& opusPacket, std::vector<int16_t>& outInterleavedStereo) {
    if (!m_impl->dec) {
        return false;
    }
    const int maxSamplesPerCh = opusPacket.isEmpty() ? kFrameSamples : (kFrameSamples * 3);
    outInterleavedStereo.resize(static_cast<size_t>(maxSamplesPerCh) * kChannels);
    const int decodedFrames = opus_decode(
        m_impl->dec,
        opusPacket.isEmpty() ? nullptr : reinterpret_cast<const unsigned char*>(opusPacket.constData()),
        static_cast<opus_int32>(opusPacket.size()),
        outInterleavedStereo.data(),
        maxSamplesPerCh,
        0);
    if (decodedFrames <= 0) {
        outInterleavedStereo.clear();
        return false;
    }
    outInterleavedStereo.resize(static_cast<size_t>(decodedFrames) * kChannels);
    return true;
}

} // namespace nyandesk
