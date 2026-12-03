#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <thread>

namespace nyandesk {

// Captures Windows system audio via WASAPI Loopback and emits 48kHz stereo S16LE 20ms frames
class WasapiCapture {
public:
    static constexpr uint32_t kTargetSampleRate = 48000;
    static constexpr uint8_t kTargetChannels = 2;
    static constexpr size_t kFrameSamplesPerChannel = 960; // 20ms @ 48kHz

    using AudioCallback = std::function<void(const int16_t* interleavedStereo, size_t frames)>;

    WasapiCapture() = default;
    ~WasapiCapture();

    bool start(AudioCallback cb);
    void stop();
    bool isRunning() const { return m_running.load(); }

private:
    void captureLoop();

    std::atomic<bool> m_running{false};
    AudioCallback m_callback;
    std::thread m_thread;
};

} // namespace nyandesk
