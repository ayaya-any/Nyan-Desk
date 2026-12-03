#pragma once

#include <QByteArray>
#include <cstdint>
#include <memory>
#include <vector>

namespace nyandesk {

// Packet-self-contained Stereo IMA-ADPCM 4:1 audio codec (explicit 10-byte little-endian header, zero struct padding)
class ImaAdpcmStereoCodec {
public:
    static constexpr int kHeaderSize = 10; // u32 frameCount LE + i16 predL LE + i16 predR LE + u8 indexL + u8 indexR

    static QByteArray encode(const int16_t* interleavedStereo, size_t frames);
    static bool decode(const QByteArray& packet, std::vector<int16_t>& outInterleavedStereo);
};

// RFC 6716 Opus 48 kHz Stereo ultra-low-latency audio codec (~48 kbps + In-Band FEC + PLC)
class OpusStereoCodec {
public:
    static constexpr int kSampleRate = 48000;
    static constexpr int kChannels = 2;
    static constexpr int kFrameSamples = 960; // 20 ms @ 48 kHz

    OpusStereoCodec();
    ~OpusStereoCodec();

    OpusStereoCodec(const OpusStereoCodec&) = delete;
    OpusStereoCodec& operator=(const OpusStereoCodec&) = delete;

    bool initEncoder(int bitrateBps = 48000);
    bool initDecoder();
    void reset();

    // Feeds arbitrary-length interleaved stereo PCM and produces 0..N exact 20ms Opus packets
    std::vector<QByteArray> encodePcm(const int16_t* interleavedStereo, size_t frames);

    // Decodes a single Opus packet into interleaved stereo S16 PCM (pass empty packet for PLC concealment)
    bool decodePacket(const QByteArray& opusPacket, std::vector<int16_t>& outInterleavedStereo);

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace nyandesk
